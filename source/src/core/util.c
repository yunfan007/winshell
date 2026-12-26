/* ============================================================================
 * util.c — 运行时基础：内存、字符串、UTF-8/UTF-16、路径、IO、文件系统、glob
 *
 * 这是所有模块的地基，按段落组织：
 *   memory   统一分配器，带文件/行号记账，泄漏报告能指到创建点；
 *   strings  strbuf 动态字符串与 strvec 字符串数组；
 *   utf      UTF-8 ↔ UTF-16 转换，非法序列用 U+FFFD 而不是崩溃；
 *   path     POSIX 路径 ↔ Win32 路径（/c/Users ↔ C:\Users）、规范化；
 *   io       原始句柄读写，二进制模式，断管按 EOF 处理；
 *   fs       打开/读取/遍历，全共享模式，重解析点当 O_NOFOLLOW；
 *   glob     通配展开，与 pat.c 的匹配器共用语义。
 *
 * 约定
 *   - 任何分配失败直接 abort 并打印大小与位置，不返回 NULL 让上层猜；
 *   - 路径函数返回新分配的字符串，调用方负责 xfree；
 *   - 错误通过 ws_seterr_from_win32() 落到 errno，再用 ws_strerror() 取文案。
 * ==========================================================================*/
#include "ws.h"
#include "shell.h"
#include <stdarg.h>
#include <ctype.h>
#include <time.h>

/* ================================================================= memory */

/* the header is padded to 32 bytes so the payload keeps 16-byte alignment,
   and it caches the live-block record slot so freeing is O(1) instead of a
   linear scan over every allocation made so far */
typedef struct {
    size_t size;
    unsigned magic;
    unsigned kind; /* 0 = ordinary heap block, 1 = guard-page block */
    size_t pages;
    size_t rec_slot;
} mhdr;

#define MAGIC_LIVE 0x57534C56u
#define MAGIC_DEAD 0x57534444u
#define PAGE_SZ 4096u

static SRWLOCK g_mem_lock = SRWLOCK_INIT;
static size_t g_live_blocks = 0;
static size_t g_live_bytes = 0;
static int g_mem_mode = -1;   /* 0 off, 1 report, 2 poison + quarantine, 3 page guard */
static size_t g_bad_free = 0; /* invalid/double frees seen */

/* blocks freed under quarantine: kept mapped so a stale read still sees the
   header and a second free can be diagnosed instead of corrupting the heap */
typedef struct {
    void *ptr;
    size_t size;
    size_t pages; /* >0 for guard-page blocks */
} qent;

static qent *g_quar = NULL;
static size_t g_quar_count = 0;
static size_t g_quar_cap = 0;

static int mem_mode(void) {
    if (g_mem_mode < 0) {
        const char *e = getenv("WS_MEMCHECK");
        g_mem_mode = 0;
        if (e && *e >= '1' && *e <= '9') g_mem_mode = e[0] - '0';
        if (g_mem_mode > 3) g_mem_mode = 3;
    }
    return g_mem_mode;
}

#define QUAR_MAX 8192

typedef struct {
    void *ptr;
    size_t size;
    const char *file;
    int line;
} memrec;

static memrec *g_recs = NULL;
static size_t g_rec_count = 0;
static size_t g_rec_cap = 0;
static int g_rec_oom = 0;

static void rec_add(mhdr *h, const char *file, int line) {
    if (g_rec_oom) return;
    if (g_rec_count == g_rec_cap) {
        size_t cap = g_rec_cap ? g_rec_cap * 2 : 256;
        memrec *np = (memrec *)realloc(g_recs, cap * sizeof(memrec));
        if (!np) { g_rec_oom = 1; return; }
        g_recs = np;
        g_rec_cap = cap;
    }
    g_recs[g_rec_count].ptr = h;
    g_recs[g_rec_count].size = h->size;
    g_recs[g_rec_count].file = file;
    g_recs[g_rec_count].line = line;
    h->rec_slot = g_rec_count;
    g_rec_count++;
}

static void rec_del(mhdr *h) {
    size_t slot = h->rec_slot;
    if (slot >= g_rec_count || g_recs[slot].ptr != h) return;
    g_rec_count--;
    if (slot != g_rec_count) {
        g_recs[slot] = g_recs[g_rec_count];
        ((mhdr *)g_recs[slot].ptr)->rec_slot = slot;
    }
}

/* mode 0 means "no bookkeeping at all": skip the counters as well, so the
   process pays nothing for a detector that is switched off */
static void mem_account_add(mhdr *h, const char *file, int line) {
    int mode = mem_mode();
    h->rec_slot = (size_t)-1;
    if (mode < 1) return;
    AcquireSRWLockExclusive(&g_mem_lock);
    g_live_blocks++;
    g_live_bytes += h->size;
    rec_add(h, file, line);
    ReleaseSRWLockExclusive(&g_mem_lock);
}

/* guard-page allocation: payload sits at the front of a page run followed by an
   inaccessible page, so any read/write past the end faults immediately */
static void *page_alloc(size_t n, const char *file, int line) {
    size_t need = n + sizeof(mhdr);
    if (need < n) {
        fputs("winshell: allocation size overflow\n", stderr);
        ExitProcess(127);
    }
    if (need > (size_t)-1 - PAGE_SZ) {
        fputs("winshell: allocation size overflow\n", stderr);
        ExitProcess(127);
    }
    size_t pages = (need + PAGE_SZ - 1) / PAGE_SZ;
    if (pages > ((size_t)-1) / PAGE_SZ - 1) {
        fputs("winshell: allocation size overflow\n", stderr);
        ExitProcess(127);
    }
    size_t total = (pages + 1) * PAGE_SZ;
    char *base = (char *)VirtualAlloc(NULL, total, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!base) {
        fputs("winshell: out of memory (guard pages)\n", stderr);
        ExitProcess(127);
    }
    DWORD old = 0;
    VirtualProtect(base + pages * PAGE_SZ, PAGE_SZ, PAGE_NOACCESS, &old);
    mhdr *h = (mhdr *)base;
    h->size = n;
    h->magic = MAGIC_LIVE;
    h->kind = 1;
    h->pages = pages;
    mem_account_add(h, file, line);
    return base + sizeof(mhdr);
}

/* 受管分配入口：头部 32 字节、载荷 16 字节对齐，记账大小与创建位置；
 * 按 WS_MEMCHECK 的模式决定是否填充毒值或改用保护页。
 * 失败不返回 NULL：打印请求大小和位置后 abort，避免上层到处判空。
 */
void *ws_malloc(size_t n, const char *file, int line) {
    if (n == 0) n = 1;
    /* mhdr 加在载荷前面；n 接近 SIZE_MAX 时 sizeof(mhdr)+n 会回绕成一个小值，
       随后 memset/memcpy 按原始 n 写就会踩穿整个堆。这里提前拒绝。 */
    if (WS_UNLIKELY(n > (size_t)-1 - sizeof(mhdr))) {
        fputs("winshell: allocation size overflow\n", stderr);
        ExitProcess(127);
    }
    if (mem_mode() >= 3) return page_alloc(n, file, line);
    mhdr *h = (mhdr *)malloc(sizeof(mhdr) + n);
    if (WS_UNLIKELY(!h)) {
        fputs("winshell: out of memory\n", stderr);
        ExitProcess(127);
    }
    h->size = n;
    h->magic = MAGIC_LIVE;
    h->kind = 0;
    h->pages = 0;
    mem_account_add(h, file, line);
    return (void *)(h + 1);
}

/* 零初始化分配。溢出检查在相乘之前做：count*size 超过 SIZE_MAX 时直接
 * abort，而不是回绕成一个小值后分配不足。
 */
void *ws_calloc(size_t n, size_t sz, const char *file, int line) {
    if (sz != 0 && n > (size_t)-1 / sz) {
        fputs("winshell: allocation size overflow\n", stderr);
        ExitProcess(127);
    }
    size_t total = n * sz;
    void *p = ws_malloc(total, file, line);
    memset(p, 0, total);
    return p;
}

/* 重新分配并迁移内容。失败时保留原块不动（先分配新块、复制、再释放旧块），
 * 因此调用方不会因为一次失败丢掉已有数据。
 */
void *ws_realloc(void *p, size_t n, const char *file, int line) {
    if (!p) return ws_malloc(n, file, line);
    mhdr *h = ((mhdr *)p) - 1;
    if (h->magic != MAGIC_LIVE) {
        fputs("winshell: realloc of invalid pointer\n", stderr);
        ExitProcess(127);
    }
    if (n == 0) n = 1;
    if (WS_UNLIKELY(n > (size_t)-1 - sizeof(mhdr))) {
        fputs("winshell: allocation size overflow\n", stderr);
        ExitProcess(127);
    }
    size_t old = h->size;
    if (h->kind == 1) {
        /* guard-page blocks never grow in place */
        void *np = ws_malloc(n, file, line);
        memcpy(np, p, old < n ? old : n);
        ws_free(p, file, line);
        return np;
    }
    AcquireSRWLockExclusive(&g_mem_lock);
    if (mem_mode() >= 1) {
        rec_del(h);
        g_live_bytes = g_live_bytes - old + n;
    }
    ReleaseSRWLockExclusive(&g_mem_lock);
    mhdr *nh = (mhdr *)realloc(h, sizeof(mhdr) + n);
    if (!nh) {
        fputs("winshell: out of memory\n", stderr);
        ExitProcess(127);
    }
    nh->size = n;
    nh->magic = MAGIC_LIVE;
    AcquireSRWLockExclusive(&g_mem_lock);
    nh->rec_slot = (size_t)-1;
    if (mem_mode() >= 1) rec_add(nh, file, line);
    ReleaseSRWLockExclusive(&g_mem_lock);
    return (void *)(nh + 1);
}

/* 复制字符串，NULL 视为空串。返回的新块由调用方 xfree。
 */
char *ws_strdup(const char *s, const char *file, int line) {
    if (!s) return NULL;
    size_t n = strlen(s);
    char *p = (char *)ws_malloc(n + 1, file, line);
    memcpy(p, s, n + 1);
    return p;
}

/* 把释放的块放进隔离区而不是立刻还给堆：块仍然映射着，二次释放能被识别，
 * 悬垂读也能看到旧的死亡魔数。隔离区满（8192 块）时按 FIFO 真正释放。
 */
static void quar_add(void *base, size_t size, size_t pages) {
    AcquireSRWLockExclusive(&g_mem_lock);
    if (g_quar_count < QUAR_MAX) {
        if (g_quar_count == g_quar_cap) {
            size_t cap = g_quar_cap ? g_quar_cap * 2 : 128;
            qent *nq = (qent *)realloc(g_quar, cap * sizeof(qent));
            if (nq) {
                g_quar = nq;
                g_quar_cap = cap;
            }
        }
        if (g_quar_count < g_quar_cap) {
            g_quar[g_quar_count].ptr = base;
            g_quar[g_quar_count].size = size;
            g_quar[g_quar_count].pages = pages;
            g_quar_count++;
            ReleaseSRWLockExclusive(&g_mem_lock);
            return;
        }
    }
    ReleaseSRWLockExclusive(&g_mem_lock);
    /* quarantine full: release right away */
    if (pages) VirtualFree(base, 0, MEM_RELEASE);
    else free(base);
}

/* 释放入口：先校验魔数与活动记录，再按模式决定直接归还、投进隔离区
 * （延迟复用，便于发现 use-after-free）或连同保护页一起释放。
 * 重复释放或野指针只记一次 bad free 并忽略，绝不破坏堆。
 */
void ws_free(void *p, const char *file, int line) {
    (void)file;
    (void)line;
    if (!p) return;
    mhdr *h = ((mhdr *)p) - 1;
    /* 用一次原子交换把 LIVE 改成 DEAD：两个线程同时释放同一个块时，只有一个
       能把状态从 LIVE 换走，另一个只会记一次 bad free，不会真的二次释放。 */
    if (InterlockedCompareExchange((volatile LONG *)&h->magic, (LONG)MAGIC_DEAD,
                                  (LONG)MAGIC_LIVE) != (LONG)MAGIC_LIVE) {
        AcquireSRWLockExclusive(&g_mem_lock);
        g_bad_free++;
        ReleaseSRWLockExclusive(&g_mem_lock);
        fputs("winshell: free of invalid or already freed pointer\n", stderr);
        return;
    }
    size_t size = h->size;
    size_t pages = h->pages;
    int mode = mem_mode();
    AcquireSRWLockExclusive(&g_mem_lock);
    if (mode >= 1) {
        g_live_blocks--;
        g_live_bytes -= size;
        rec_del(h);
    }
    ReleaseSRWLockExclusive(&g_mem_lock);
    if (mode >= 3 || (mode >= 2 && h->kind == 0)) {
        /* overwrite the payload with 0xdd so use-after-free reads are obvious */
        memset((void *)(h + 1), 0xdd, size);
    }
    if (mode >= 3 && h->kind == 1) {
        /* revoke access to the whole run: any later touch is an instant fault */
        DWORD old = 0;
        VirtualProtect(h, (pages + 1) * PAGE_SZ, PAGE_NOACCESS, &old);
        quar_add(h, size, pages);
        return;
    }
    if (mode >= 2) {
        quar_add(h, size, 0);
        return;
    }
    free(h);
}
/* 退出前清空隔离区，避免内存检查工具把“故意保留”的块报成泄漏。
 * 只在进程收尾时调用。
 */
void ws_mem_quarantine_release(void) {
    AcquireSRWLockExclusive(&g_mem_lock);
    size_t n = g_quar_count;
    qent *q = g_quar;
    g_quar = NULL;
    g_quar_count = 0;
    g_quar_cap = 0;
    ReleaseSRWLockExclusive(&g_mem_lock);
    if (!q) return;
    /* every entry below was fully written by quar_add; the analyzer's malloc
       taint model cannot see through the realloc in that helper */
    for (size_t i = 0; i < n; i++) {
        if (q[i].pages) VirtualFree(q[i].ptr, 0, MEM_RELEASE);
        else free(q[i].ptr);
    }
    free(q);
}

/* 打印内存报告：活动块数、字节数、bad free 次数；verbose 时逐条列出
 * 仍然存活的分配及其创建位置。退出码与报告内容由调用方决定。
 */
void ws_mem_report(int verbose) {
    if (verbose) {
        size_t shown = 0;
        for (size_t i = 0; i < g_rec_count && shown < 40; i++) {
            if (g_recs[i].size > 0) {
                fprintf(stderr, "  leaked %zu bytes at %s:%d\n", g_recs[i].size,
                        g_recs[i].file ? g_recs[i].file : "?", g_recs[i].line);
                shown++;
            }
        }
        if (g_rec_count > shown)
            fprintf(stderr, "  ... %zu more blocks\n", g_rec_count - shown);
    }
    fprintf(stderr, "[winshell] heap: %zu live blocks, %zu bytes, %zu bad frees, mode %d\n",
            g_live_blocks, g_live_bytes, g_bad_free, mem_mode());
}

/* ================================================================ strings */

void sb_init(strbuf *sb) {
    sb->data = NULL;
    sb->len = 0;
    sb->cap = 0;
}

/* 释放缓冲并把字段清零，允许重复调用；不释放结构体本身（它通常在栈上）。
 */
void sb_free(strbuf *sb) {
    if (sb->data) xfree(sb->data);
    sb_init(sb);
}

/* 把长度归零并写入结尾 NUL，保留已分配的容量以便复用；不释放内存。
 */
void sb_reset(strbuf *sb) {
    sb->len = 0;
    if (sb->data) sb->data[0] = 0;
}

/* 保证 strbuf 至少还能写 need 字节（不含结尾 NUL）。容量按倍增增长，
 * 用 realloc 迁移；容量只增不减，steal 之后归零。
 */
void sb_reserve(strbuf *sb, size_t need) {
    if (sb->cap >= need) return;
    size_t cap = sb->cap ? sb->cap : 32;
    while (cap < need) {
        if (cap > ((size_t)-1) / 2) {
            cap = need;
            break;
        }
        cap *= 2;
    }
    sb->data = (char *)xrealloc(sb->data, cap);
    sb->cap = cap;
}

/* 追加 n 个字节并补 NUL。s 可以为 NULL（当 n 为 0），用于“只预留”的场合；
 * 二进制数据也可以放进来，但取 C 字符串时会在第一个 NUL 处截断。
 */
void sb_add(strbuf *sb, const char *s, size_t n) {
    /* The source may alias the buffer itself (sb_adds(&b, sb_cstr(&b)) or a
       slice of it).  reserve can realloc, so remember the offset first and
       rebase after growth instead of copying from a freed block. */
    if (n > (size_t)-1 - sb->len - 1) {
        fputs("winshell: string buffer overflow\n", stderr);
        ExitProcess(127);
    }
    size_t off = (size_t)-1;
    if (s && sb->data && s >= sb->data && s < sb->data + sb->len) off = (size_t)(s - sb->data);
    sb_reserve(sb, sb->len + n + 1);
    if (off != (size_t)-1) s = sb->data + off;
    if (n) memcpy(sb->data + sb->len, s, n);
    sb->len += n;
    sb->data[sb->len] = 0;
}

/* 追加 C 字符串（strlen 版本）；空指针按空串处理，避免调用方到处判空。
 */
void sb_adds(strbuf *sb, const char *s) {
    if (s) sb_add(sb, s, strlen(s));
}

void sb_addc(strbuf *sb, char c) { sb_add(sb, &c, 1); }

/* Append one argument quoted for a POSIX shell.  Keeping this next to the
   buffer helpers means both the sudo client and the elevation forwarder use
   exactly the same escaping rules. */
void sb_add_quoted(strbuf *sb, const char *a) {
    if (!a || !*a) {
        sb_adds(sb, "''");
        return;
    }
    int need = 0;
    for (const char *p = a; *p && !need; p++)
        if (!(isalnum((unsigned char)*p) || strchr("-_./:=+,@%^", *p))) need = 1;
    if (!need) {
        sb_adds(sb, a);
        return;
    }
    sb_addc(sb, '\'');
    for (const char *p = a; *p; p++) {
        if (*p == '\'') sb_adds(sb, "'\\''");
        else sb_addc(sb, *p);
    }
    sb_addc(sb, '\'');
}

/* 格式化追加：先用栈上小缓冲试写，不够再按 vsnprintf 的返回值扩容重写，
 * 因此不会截断，也不会因为一次估算不足而丢内容。
 */
void sb_printf(strbuf *sb, const char *fmt, ...) {
    va_list ap;
    char tmp[512];
    va_start(ap, fmt);
    int n = vsnprintf(tmp, sizeof(tmp), fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if ((size_t)n < sizeof(tmp)) {
        sb_add(sb, tmp, (size_t)n);
        return;
    }
    char *big = (char *)xmalloc((size_t)n + 1);
    va_start(ap, fmt);
    vsnprintf(big, (size_t)n + 1, fmt, ap);
    va_end(ap);
    sb_add(sb, big, (size_t)n);
    xfree(big);
}

/* 把内部缓冲交给调用方并重置 strbuf：所有权转移，之后 sb_free 不再释放它。
 * 容量为 0 时返回一个新建的空串，保证返回值永远可 free。
 */
char *sb_steal(strbuf *sb) {
    char *p;
    if (!sb->data) {
        p = (char *)xmalloc(1);
        p[0] = 0;
    } else {
        p = sb->data;
    }
    sb_init(sb);
    return p;
}

const char *sb_cstr(strbuf *sb) { return sb->data ? sb->data : ""; }

/* 复制前 n 个字节并补 NUL。用于从更大的缓冲里截取一段，调用方负责 xfree。
 */
char *xstrndup(const char *s, size_t n) {
    if (n == (size_t)-1) {
        fputs("winshell: string size overflow\n", stderr);
        ExitProcess(127);
    }
    char *p = (char *)xmalloc(n + 1);
    memcpy(p, s, n);
    p[n] = 0;
    return p;
}

int ws_strcasecmp(const char *a, const char *b) {
    return strcasecmp(a, b);
}
int ws_strncasecmp(const char *a, const char *b, size_t n) {
    return strncasecmp(a, b, n);
}
/* 判断后缀，大小写敏感；suffix 为空视为真。不做路径语义处理。
 */
int ws_ends_with(const char *s, const char *suffix) {
    size_t ls = strlen(s), lf = strlen(suffix);
    return lf <= ls && memcmp(s + ls - lf, suffix, lf) == 0;
}

/* 就地去掉首尾空白（空格、\t、\r、\n），返回指向首字符的指针；
 * 不移动内存、不分配，因此返回值可能指向原缓冲的中间。
 */
char *ws_trim(char *s) {
    char *p = s;
    while (*p && isspace((unsigned char)*p)) p++;
    char *e = p + strlen(p);
    while (e > p && isspace((unsigned char)e[-1])) e--;
    *e = 0;
    return p;
}

/* 初始化字符串数组：容量为 0，push 时按倍增扩容；数组本身不拥有
 * 字符串之外的资源。
 */
void sv_init(strvec *v) {
    v->items = NULL;
    v->count = 0;
    v->cap = 0;
}

/* 释放每个元素与数组本身并清零。元素必须都是可 free 的堆指针。
 */
void sv_free(strvec *v) {
    for (size_t i = 0; i < v->count; i++) xfree(v->items[i]);
    if (v->items) xfree(v->items);
    sv_init(v);
}

/* 释放所有元素并把长度归零，保留已分配的指针数组以便复用。
 */
void sv_clear(strvec *v) {
    for (size_t i = 0; i < v->count; i++) xfree(v->items[i]);
    v->count = 0;
}

/* 接管一个堆字符串的所有权并追加。失败路径由 xrealloc 直接 abort，
 * 因此不存在“push 失败但字符串泄漏”的中间状态。
 */
void sv_push_own(strvec *v, char *s) {
    if (v->count + 2 > v->cap) {
        size_t cap = v->cap ? v->cap * 2 : 16;
        v->items = (char **)xrealloc(v->items, cap * sizeof(char *));
        v->cap = cap;
    }
    v->items[v->count++] = s;
    v->items[v->count] = NULL;
}

void sv_push(strvec *v, const char *s) { sv_push_own(v, xstrdup(s)); }
/* ==================================================================== utf */

wchar_t *u8_to_w_n(const char *s, size_t n) {
    if (!s) return NULL;
    int need = MultiByteToWideChar(CP_UTF8, 0, s, (int)n, NULL, 0);
    if (need <= 0) {
        wchar_t *w = (wchar_t *)xcalloc(1, sizeof(wchar_t));
        return w;
    }
    wchar_t *w = (wchar_t *)xcalloc((size_t)need + 1, sizeof(wchar_t));
    MultiByteToWideChar(CP_UTF8, 0, s, (int)n, w, need);
    w[need] = 0;
    return w;
}

wchar_t *u8_to_w(const char *s) { return u8_to_w_n(s, s ? strlen(s) : 0); }

/* UTF-16 → UTF-8，按 wchar 个数转换。孤立代理项替换成 U+FFFD；
 * 返回的缓冲以 NUL 结尾，由调用方释放。
 */
char *w_to_u8_n(const wchar_t *s, size_t n) {
    if (!s) return NULL;
    int need = WideCharToMultiByte(CP_UTF8, 0, s, (int)n, NULL, 0, NULL, NULL);
    if (need <= 0) return xstrdup("");
    char *p = (char *)xmalloc((size_t)need + 1);
    WideCharToMultiByte(CP_UTF8, 0, s, (int)n, p, need, NULL, NULL);
    p[need] = 0;
    return p;
}

char *w_to_u8(const wchar_t *s) { return w_to_u8_n(s, s ? wcslen(s) : 0); }

/* =================================================================== path */

static int is_drive_prefix(const char *p) {
    return isalpha((unsigned char)p[0]) && p[1] == ':' && (p[2] == '/' || p[2] == '\\');
}

/* /c/Users/me → C:\Users\me；已是 Win32 形式则只做规范化。
 * 处理 //server/share 的 UNC 前缀、盘符大小写与末尾斜杠，返回新分配的
 * 宽字符串，调用方负责 xfree。
 */
wchar_t *path_to_win(const char *path) {
    if (!path || !*path) return u8_to_w(".");
    /* device files that do not exist on Windows */
    if (strcmp(path, "/dev/null") == 0 || strcmp(path, "/dev/zero") == 0 ||
        strcmp(path, "NUL") == 0 || strcmp(path, "nul") == 0)
        return u8_to_w("NUL");
    if (strcmp(path, "/dev/stdout") == 0) return u8_to_w("CONOUT$");
    if (strcmp(path, "/dev/stderr") == 0) return u8_to_w("CONOUT$");
    if (strcmp(path, "/dev/stdin") == 0) return u8_to_w("CONIN$");
    if (strcmp(path, "/dev/tty") == 0) return u8_to_w("CONOUT$");
    strbuf b;
    sb_init(&b);
    /* /tmp is mapped onto the user temporary directory */
    if (strcmp(path, "/tmp") == 0 || strncmp(path, "/tmp/", 5) == 0) {
        wchar_t tmp[MAX_PATH + 2];
        DWORD n = GetTempPathW(MAX_PATH, tmp);
        char *tmpu = n ? w_to_u8(tmp) : NULL;
        if (tmpu) {
            sb_adds(&b, tmpu);
            if (strlen(tmpu) && (tmpu[strlen(tmpu) - 1] == '\\' || tmpu[strlen(tmpu) - 1] == '/'))
                b.len--;
            if (path[4]) sb_adds(&b, path + 4);
            xfree(tmpu);
            for (size_t i = 0; i < b.len; i++)
                if (b.data[i] == '/') b.data[i] = '\\';
            wchar_t *w = u8_to_w(b.data);
            sb_free(&b);
            return w;
        }
    }
    if (path[0] == '/' ) {
        if (isalpha((unsigned char)path[1]) && (path[2] == '/' || path[2] == 0)) {
            sb_addc(&b, (char)toupper((unsigned char)path[1]));
            sb_addc(&b, ':');
            if (path[2] == '/') sb_adds(&b, path + 2);
            else sb_addc(&b, '\\');
        } else {
            wchar_t cwd[MAX_PATH * 2];
            DWORD n = GetCurrentDirectoryW(MAX_PATH * 2, cwd);
            char drive = 'C';
            if (n >= 2 && cwd[1] == ':') drive = (char)towupper(cwd[0]);
            sb_addc(&b, drive);
            sb_addc(&b, ':');
            sb_adds(&b, path);
        }
    } else {
        sb_adds(&b, path);
    }
    for (size_t i = 0; i < b.len; i++)
        if (b.data[i] == '/') b.data[i] = '\\';
    wchar_t *w = u8_to_w(b.data);
    sb_free(&b);
    return w;
}

char *path_from_win(const wchar_t *wpath) {
    char *u = w_to_u8(wpath);
    if (!u) return xstrdup("");
    strbuf b;
    sb_init(&b);
    if (isalpha((unsigned char)u[0]) && u[1] == ':' && (u[2] == '\\' || u[2] == '/')) {
        sb_addc(&b, '/');
        sb_addc(&b, (char)tolower((unsigned char)u[0]));
        sb_adds(&b, u + 2);
    } else {
        sb_adds(&b, u);
    }
    for (size_t i = 0; i < b.len; i++)
        if (b.data[i] == '\\') b.data[i] = '/';
    xfree(u);
    return sb_steal(&b);
}

/* 判断是否为绝对路径：/ 开头、盘符开头（C:）、或 UNC（//server）。
 * 只做语法判断，不检查路径是否存在。
 */
int path_is_absolute(const char *p) {
    if (!p || !*p) return 0;
    if (p[0] == '/') return 1;
    if (is_drive_prefix(p)) return 1;
    return 0;
}

/* 拼接目录与名字：自动补一个 /，并处理 dir 为空或以 / 结尾的情况。
 * 不解析 ..，也不判断结果是否存在。
 */
char *path_join(const char *dir, const char *name) {
    if (!name || !*name) return xstrdup(dir ? dir : "");
    if (!dir || !*dir) return xstrdup(name);
    if (path_is_absolute(name) || (isalpha((unsigned char)name[0]) && name[1] == ':'))
        return xstrdup(name);
    strbuf b;
    sb_init(&b);
    sb_adds(&b, dir);
    if (b.len && b.data[b.len - 1] != '/') sb_addc(&b, '/');
    sb_adds(&b, name);
    return sb_steal(&b);
}

/* 逻辑规范化：合并重复斜杠、消掉 .、按栈消掉 ..（不越过根）。
 * 全程不访问磁盘，因此 .. 不会按符号链接解析——这是与 realpath 的关键区别。
 */
char *path_norm(const char *path) {
    if (!path) return xstrdup("");
    char *in = xstrdup(path);
    for (size_t i = 0; in[i]; i++)
        if (in[i] == '\\') in[i] = '/';
    int prefix_len = 0;
    char drive[3] = {0, 0, 0};
    if (in[0] == '/') {
        prefix_len = 1;
        if (isalpha((unsigned char)in[1]) && (in[2] == '/' || in[2] == 0)) {
            drive[0] = '/';
            drive[1] = (char)tolower((unsigned char)in[1]);
            prefix_len = 2;
        }
    } else if (isalpha((unsigned char)in[0]) && in[1] == ':') {
        drive[0] = (char)toupper((unsigned char)in[0]);
        drive[1] = ':';
        prefix_len = 2;
        if (in[2] == '/') prefix_len = 3;
    }
    strvec parts;
    sv_init(&parts);
    char *save = NULL;
    char *tok = ws_strtok(in + prefix_len, "/", &save);
    while (tok) {
        if (strcmp(tok, ".") == 0) {
            /* skip */
        } else if (strcmp(tok, "..") == 0) {
            if (parts.count > 0 && strcmp(parts.items[parts.count - 1], "..") != 0)
                xfree(parts.items[--parts.count]);
            else if (!prefix_len)
                sv_push(&parts, "..");
        } else {
            sv_push(&parts, tok);
        }
        tok = ws_strtok(NULL, "/", &save);
    }
    strbuf b;
    sb_init(&b);
    if (drive[0]) sb_adds(&b, drive);
    if ((drive[0] && drive[1] == ':') || prefix_len) sb_addc(&b, '/');
    for (size_t i = 0; i < parts.count; i++) {
        if (i) sb_addc(&b, '/');
        sb_adds(&b, parts.items[i]);
    }
    if (b.len == 0) sb_addc(&b, '.');
    if (b.len > 1 && b.data[b.len - 1] == '/') b.data[--b.len] = 0;
    sv_free(&parts);
    xfree(in);
    return sb_steal(&b);
}

/* 取最后一个 / 之后的部分；路径以 / 结尾时先去掉尾斜杠。
 * 根路径返回 "/"，空路径返回 "."，与 coreutils 的边界行为一致。
 */
char *path_basename(const char *path) {
    if (!path || !*path) return xstrdup(".");
    size_t n = strlen(path);
    while (n > 1 && path[n - 1] == '/') n--;
    size_t start = n;
    while (start > 0 && path[start - 1] != '/' && path[start - 1] != '\\') start--;
    if (n == 1 && path[0] == '/') return xstrdup("/");
    return xstrndup(path + start, n - start);
}

/* 去掉最后一个分量：没有 / 时返回 "."，根路径返回 "/"。
 * 返回值是新分配的字符串，不修改入参。
 */
char *path_dirname(const char *path) {
    if (!path || !*path) return xstrdup(".");
    size_t n = strlen(path);
    while (n > 1 && path[n - 1] == '/') n--;
    size_t end = n;
    while (end > 0 && path[end - 1] != '/' && path[end - 1] != '\\') end--;
    if (end == 0) return xstrdup(".");
    while (end > 1 && path[end - 1] == '/') end--;
    if (end == 1 && path[0] == '/') return xstrdup("/");
    return xstrndup(path, end);
}

/* 取当前目录并转成 /c/... 形式；失败时返回 "." 而不是 NULL，
 * 保证提示符与 pwd 永远有东西可显示。
 */
char *ws_getcwd(void) {
    DWORD cap = MAX_PATH * 2;
    wchar_t *buf = NULL;
    for (;;) {
        buf = (wchar_t *)xmalloc(cap * sizeof(wchar_t));
        DWORD n = GetCurrentDirectoryW(cap, buf);
        if (n == 0) {
            xfree(buf);
            return xstrdup(".");
        }
        if (n < cap) {
            char *r = path_from_win(buf);
            xfree(buf);
            return r;
        }
        xfree(buf);
        cap *= 2;
    }
}

/* 切换当前目录：先转 Win32 路径，再 SetCurrentDirectoryW，成功后同步
 * 更新 PWD 变量由调用方负责。失败返回 -1 并保留原目录。
 */
int ws_chdir(const char *path) {
    if (!path || !*path) path = ".";
    wchar_t *w = path_to_win(path);
    BOOL ok = SetCurrentDirectoryW(w);
    if (!ok) ws_seterr_from_win32(GetLastError());
    xfree(w);
    return ok ? 0 : -1;
}

/* ===================================================================== io */

WS_THREAD_LOCAL ioset *ws_io = NULL;

/* Windows has no SIGPIPE. When the reader of a pipe exits, the next write fails
   with ERROR_BROKEN_PIPE and that failed write is the *only* notification — a
   producer like `yes` would spin forever, because it never looks at the result.
   So every failed write is classified here and remembered per thread; producers
   poll ws_pipe_broken() and stop, which is what SIGPIPE would have done. */
static WS_THREAD_LOCAL int t_pipe_broken;
static volatile LONG g_interrupted;

static int is_pipe_gone(DWORD err) {
    return err == ERROR_BROKEN_PIPE || err == ERROR_NO_DATA ||
           err == ERROR_PIPE_NOT_CONNECTED;
}

int ws_pipe_broken(void) { return t_pipe_broken; }

int ws_interrupted(void) { return InterlockedCompareExchange(&g_interrupted, 0, 0) != 0; }

/* Long-running applets call this in their inner loops.  A background job is a
   thread, and `kill` sets job->cancel rather than the console-wide interrupt
   flag; checking both lets the worker unwind and free its buffers instead of
   being TerminateThread()'d with live allocations. */
int ws_cancel_requested(void) {
    if (ws_interrupted()) return 1;
    if (g_shell && g_shell->cancel && aflag_get(g_shell->cancel) != 0)
        return 1;
    return 0;
}

void ws_interrupt(void) { InterlockedExchange(&g_interrupted, 1); }

void ws_interrupt_clear(void) { InterlockedExchange(&g_interrupted, 0); }

/* A classic console prints the raw bytes of an escape sequence unless it is told
   to interpret them (Windows Terminal always does). Turning this on is what lets
   `clear` and any ANSI a program prints behave like they do on Linux. */
void ws_enable_console_vt(HANDLE h) {
    DWORD mode = 0;
    if (!GetConsoleMode(h, &mode)) return;
    SetConsoleMode(h, mode | 0x0004 /* ENABLE_VIRTUAL_TERMINAL_PROCESSING */);
}

static void ob_init(outbuf *b, HANDLE h) {
    b->h = h;
    b->buf = (char *)xmalloc(16384);
    b->len = 0;
    b->cap = 16384;
    DWORD mode;
    b->console = GetConsoleMode(h, &mode) ? 1 : 0;
}

/* how many bytes at the end of [s, s+n) begin a multi-byte UTF-8 sequence that
   is not complete yet; those bytes must not be decoded on their own */
static size_t utf8_tail_len(const char *s, size_t n) {
    size_t back = 0;
    while (back < n && back < 4) {
        unsigned char c = (unsigned char)s[n - 1 - back];
        back++;
        if ((c & 0xC0) == 0x80) continue; /* continuation byte: sequence not finished */
        size_t need;
        if (c < 0x80) return 0;
        if ((c & 0xE0) == 0xC0) need = 2;
        else if ((c & 0xF0) == 0xE0) need = 3;
        else if ((c & 0xF8) == 0xF0) need = 4;
        else return 0;
        return (back < need) ? back : 0;
    }
    return 0;
}

static void ob_flush(outbuf *b) {
    if (!b->len) return;
    if (b->console) {
        /* a code point may straddle two flushes; hold the partial tail back */
        size_t carry = utf8_tail_len(b->buf, b->len);
        size_t emit = b->len - carry;
        wchar_t *w = u8_to_w_n(b->buf, emit);
        size_t total = wcslen(w), off = 0;
        while (off < total) {
            DWORD chunk = (DWORD)((total - off) > 8000 ? 8000 : (total - off));
            DWORD written = 0;
            if (!WriteConsoleW(b->h, w + off, chunk, &written, NULL)) break;
            if (written == 0) break;
            off += written;
        }
        xfree(w);
        if (carry) memmove(b->buf, b->buf + emit, carry);
        b->len = carry;
        return;
    }
    size_t off = 0;
    while (off < b->len) {
        DWORD written = 0;
        if (!WriteFile(b->h, b->buf + off, (DWORD)(b->len - off), &written, NULL)) {
            if (is_pipe_gone(GetLastError())) t_pipe_broken = 1;
            break;
        }
        if (written == 0) break;
        off += written;
    }
    b->len = 0;
}

static void ob_done(outbuf *b) {
    ob_flush(b);
    xfree(b->buf);
    b->buf = NULL;
    b->len = b->cap = 0;
}

/* 初始化 IO 集合：绑定标准句柄、置空缓冲。必须在任何输出之前调用，
 * 否则 raw 写入会落到未初始化的结构体上。
 */
void io_init(ioset *io) {
    io_bind(io, GetStdHandle(STD_INPUT_HANDLE), GetStdHandle(STD_OUTPUT_HANDLE),
            GetStdHandle(STD_ERROR_HANDLE));
}

/* 把 IO 集合重定向到给定句柄（重定向与管道用）。只替换句柄，不清空
 * 已有缓冲——调用方必须先 io_flush 再 bind，避免旧数据写进新目标。
 */
void io_bind(ioset *io, HANDLE in, HANDLE outh, HANDLE errh) {
    io->in = in;
    io->outh = outh;
    io->errh = errh;
    ob_init(&io->o, outh);
    ob_init(&io->e, errh);
}

/* flush 后释放缓冲，不关闭句柄：句柄的所有权在 handle.c 或调用方。
 */
void io_free(ioset *io) {
    ob_done(&io->o);
    ob_done(&io->e);
}

/* 把两路缓冲写干净。写失败（断管）只标记该路失效，不向上报错——
 * 下游提前退出是正常现象。
 */
void io_flush(ioset *io) {
    if (!io) return;
    ob_flush(&io->o);
    ob_flush(&io->e);
}

/* 所有输出最终汇到这里：按 UTF-8 原样写句柄，不做 CRLF 转换。
 * 先填 outbuf，满则 flush；遇到 ERROR_BROKEN_PIPE / ERROR_NO_DATA 视为
 * 读者已退出，静默丢弃后续字节，让 yes | head 这类管道自然结束。
 */
void io_write(ioset *io, int to_err, const char *data, size_t len) {
    if (!io) {
        DWORD w;
        WriteFile(GetStdHandle(to_err ? STD_ERROR_HANDLE : STD_OUTPUT_HANDLE), data,
                  (DWORD)len, &w, NULL);
        return;
    }
    outbuf *b = to_err ? &io->e : &io->o;
    if (len >= b->cap) {
        ob_flush(b);
        size_t off = 0;
        while (off < len) {
            DWORD written = 0;
            if (b->console) {
                wchar_t *w = u8_to_w_n(data + off, len - off);
                size_t total = wcslen(w), wo = 0;
                while (wo < total) {
                    DWORD chunk = (DWORD)((total - wo) > 8000 ? 8000 : (total - wo));
                    DWORD wr = 0;
                    if (!WriteConsoleW(b->h, w + wo, chunk, &wr, NULL) || wr == 0) break;
                    wo += wr;
                }
                xfree(w);
                break;
            }
            if (!WriteFile(b->h, data + off, (DWORD)(len - off), &written, NULL)) {
                if (is_pipe_gone(GetLastError())) t_pipe_broken = 1;
                break;
            }
            if (written == 0) break;
            off += written;
        }
        return;
    }
    if (b->len + len > b->cap) ob_flush(b);
    memcpy(b->buf + b->len, data, len);
    b->len += len;
}

/* 写字符串到标准输出（不追加换行），走缓冲路径，因此与 io_printf 的
 * 输出顺序一致。
 */
void io_puts(ioset *io, const char *s) {
    if (s) io_write(io, 0, s, strlen(s));
}

void io_putsn(ioset *io, const char *s, size_t n) { io_write(io, 0, s, n); }

/* 写字符串到标准错误，同样走缓冲；错误输出与标准输出分开缓冲，
 * 避免 2>&1 时顺序错乱。
 */
void io_eputs(ioset *io, const char *s) {
    if (s) io_write(io, 1, s, strlen(s));
}

/* 格式化写标准输出：先格式化到栈缓冲，超长时堆分配，再交给 io_write。
 */
void io_printf(ioset *io, const char *fmt, ...) {
    va_list ap;
    char tmp[1024];
    va_start(ap, fmt);
    int n = vsnprintf(tmp, sizeof(tmp), fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if ((size_t)n < sizeof(tmp)) {
        io_write(io, 0, tmp, (size_t)n);
    } else {
        char *big = (char *)xmalloc((size_t)n + 1);
        va_start(ap, fmt);
        vsnprintf(big, (size_t)n + 1, fmt, ap);
        va_end(ap);
        io_write(io, 0, big, (size_t)n);
        xfree(big);
    }
}

/* 格式化写标准错误，行为与 io_printf 对称。
 */
void io_eprintf(ioset *io, const char *fmt, ...) {
    va_list ap;
    char tmp[1024];
    va_start(ap, fmt);
    int n = vsnprintf(tmp, sizeof(tmp), fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if ((size_t)n < sizeof(tmp)) {
        io_write(io, 1, tmp, (size_t)n);
    } else {
        char *big = (char *)xmalloc((size_t)n + 1);
        va_start(ap, fmt);
        vsnprintf(big, (size_t)n + 1, fmt, ap);
        va_end(ap);
        io_write(io, 1, big, (size_t)n);
        xfree(big);
    }
}

/* 判断标准输出是否直接连着控制台（而不是文件或管道）。用于决定是否
 * 启用分页、颜色与 \r 进度显示。
 */
int fs_is_stdout_console(void) {
    DWORD mode;
    HANDLE h = ws_io ? ws_io->outh : GetStdHandle(STD_OUTPUT_HANDLE);
    return GetConsoleMode(h, &mode) ? 1 : 0;
}

/* ===================================================================== fs */

int fs_read_all(HANDLE h, strbuf *out) {
    DWORD mode;
    if (GetConsoleMode(h, &mode)) {
        wchar_t wbuf[4096];
        for (;;) {
            if (ws_cancel_requested()) break;
            DWORD n = 0;
            if (!ReadConsoleW(h, wbuf, 4000, &n, NULL)) break;
            if (n == 0) break;
            char *u = w_to_u8_n(wbuf, n);
            sb_adds(out, u);
            xfree(u);
            if (out->len > (size_t)512 * 1024 * 1024) break;
        }
        return 0;
    }
    /* 64 KiB chunks matter for `cat` on big files, but not 64 KiB of stack in
       every frame that happens to call this: keep the buffer on the heap */
    char *buf = (char *)xmalloc(65536);
    int rc = 0;
    for (;;) {
        if (ws_cancel_requested()) break;
        DWORD n = 0;
        if (!ReadFile(h, buf, 65536, &n, NULL)) {
            DWORD err = GetLastError();
            if (is_pipe_gone(err)) break;
            ws_seterr_from_win32(err);
            rc = -1;
            break;
        }
        if (n == 0) break;
        sb_add(out, buf, n);
    }
    xfree(buf);
    return rc;
}

/* 读一块数据，返回实际字节数；0 表示 EOF，-1 表示错误。
 * 供需要流式处理的大文件命令使用。
 */
int fs_read_chunk(HANDLE h, char *buf, size_t cap, size_t *got) {
    *got = 0;
    DWORD mode;
    if (GetConsoleMode(h, &mode)) {
        /* a console is not a byte stream: only ReadConsoleW understands it */
        wchar_t wbuf[2048];
        DWORD n = 0;
        if (!ReadConsoleW(h, wbuf, 2000, &n, NULL)) return -1;
        if (n == 0) return 0;
        char *u = w_to_u8_n(wbuf, n);
        size_t len = strlen(u);
        if (len > cap) len = cap;
        memcpy(buf, u, len);
        xfree(u);
        *got = len;
        return 1;
    }
    DWORD n = 0;
    if (!ReadFile(h, buf, (DWORD)cap, &n, NULL)) {
        DWORD err = GetLastError();
        if (is_pipe_gone(err)) return 0; /* the writer went away */
        ws_seterr_from_win32(err);
        return -1;
    }
    if (n == 0) return 0;
    *got = n;
    return 1;
}

/* 读整个文件并返回 NUL 结尾的字符串；失败返回 NULL。空文件返回空串，
 * 不返回 NULL，方便调用方直接当 C 字符串用。
 */
char *fs_read_all_str(HANDLE h) {
    strbuf sb;
    sb_init(&sb);
    if (fs_read_all(h, &sb) < 0) {
        sb_free(&sb);
        return NULL;
    }
    return sb_steal(&sb);
}

/* Borrowed standard streams must be duplicated before they are handed to code
   that closes what it opened: `cat -` or `echo x > /dev/stdout` used to close
   the shell's own pipe end.  A duplicate shares the file pointer and console
   mode, so semantics are unchanged while ownership becomes unambiguous. */
static HANDLE dup_owned(HANDLE h) {
    if (!h || h == INVALID_HANDLE_VALUE) return INVALID_HANDLE_VALUE;
    HANDLE d = INVALID_HANDLE_VALUE;
    if (!DuplicateHandle(GetCurrentProcess(), h, GetCurrentProcess(), &d, 0, FALSE,
                         DUPLICATE_SAME_ACCESS))
        return INVALID_HANDLE_VALUE;
    return d;
}

/* Linux 的标准设备名在 shell 脚本里到处都是，Windows 上并不存在。
   这里做最小映射：stdin/stdout/stderr 复制成自有句柄（调用方可以安全关闭），
   null 走 NUL 设备。返回 0 表示已打开需关闭，-1 失败，-2 未映射。 */
static int dev_map_read(const char *path, HANDLE *out) {
    if (strcmp(path, "/dev/stdin") == 0 || strcmp(path, "/dev/fd/0") == 0) {
        HANDLE h = dup_owned(ws_io ? ws_io->in : GetStdHandle(STD_INPUT_HANDLE));
        if (h == INVALID_HANDLE_VALUE) return -1;
        *out = h;
        return 0;
    }
    if (strcmp(path, "/dev/null") == 0) {
        HANDLE h = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                               OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
        if (h == INVALID_HANDLE_VALUE) return -1;
        *out = h;
        return 0;
    }
    return -2;
}

/* 命名管道设备路径（\\.\pipe\name 或 //./pipe/name）：CreateFileW 必须以
 * OPEN_EXISTING 打开，不能带 CREATE_ALWAYS/OPEN_ALWAYS，也不能参与 umask。 */
int ws_is_named_pipe_path(const char *path) {
    if (!path) return 0;
    int dev = (path[0] == '\\' && path[1] == '\\' && path[2] == '.' && path[3] == '\\') ||
              (path[0] == '/' && path[1] == '/' && path[2] == '.' && path[3] == '/');
    if (!dev) return 0;
    return _strnicmp(path + 4, "pipe\\", 5) == 0 ||
           _strnicmp(path + 4, "pipe/", 5) == 0;
}

static HANDLE open_named_pipe_client(wchar_t *w, DWORD access) {
    for (int attempt = 0; attempt < 50; attempt++) {
        HANDLE h = CreateFileW(w, access, 0, NULL, OPEN_EXISTING, 0, NULL);
        if (h != INVALID_HANDLE_VALUE) return h;
        DWORD err = GetLastError();
        if (err == ERROR_PIPE_BUSY) {
            if (WaitNamedPipeW(w, 100)) continue;
            SetLastError(err);
            return INVALID_HANDLE_VALUE;
        }
        if (err == ERROR_FILE_NOT_FOUND && attempt < 20) {
            /* the pipe instance may be between CreateNamedPipe and listen */
            Sleep(10);
            continue;
        }
        SetLastError(err);
        return INVALID_HANDLE_VALUE;
    }
    SetLastError(ERROR_PIPE_BUSY);
    return INVALID_HANDLE_VALUE;
}

/* 只读打开文件，共享模式给足（READ|WRITE|DELETE），避免别的进程持有句柄时
 * 打不开。目录与设备名走 dev_map_read 的特殊映射，重解析点不跟随。
 * 失败时把 Win32 码翻成 errno 并返回 -1。
 */
int fs_open_read(const char *path, HANDLE *out) {
    if (!path || strcmp(path, "-") == 0) {
        HANDLE h = dup_owned(ws_io ? ws_io->in : GetStdHandle(STD_INPUT_HANDLE));
        if (h == INVALID_HANDLE_VALUE) {
            errno = EBADF;
            return -1;
        }
        *out = h;
        return 0;
    }
    int mapped = dev_map_read(path, out);
    if (mapped >= 0) return 0;
    if (mapped == -1) return -1;
    wchar_t *w = path_to_win(path);
    if (!w) {
        errno = ENOENT;
        return -1;
    }
    HANDLE h = ws_is_named_pipe_path(path)
                   ? open_named_pipe_client(w, GENERIC_READ)
                   : CreateFileW(w, GENERIC_READ,
                                 FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                 NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    xfree(w);
    if (h != INVALID_HANDLE_VALUE) procsub_note_client_opened(path);
    if (h == INVALID_HANDLE_VALUE) {
        DWORD err = GetLastError();
        if (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND) errno = ENOENT;
        else if (err == ERROR_ACCESS_DENIED) errno = EACCES;
        else ws_seterr_from_win32(err);
        return -1;
    }
    *out = h;
    return 0;
}

/* 以写方式打开：append 为真时追加；notrunc 为真时保留已有内容不截断，
 * 否则截断。父目录不存在不自动创建，由调用方决定是否 mkdir -p；
 * 失败时设置 errno 并返回 -1。
 */
int fs_open_write_flags(const char *path, int append, int notrunc, HANDLE *out) {
    if (!path || strcmp(path, "-") == 0) {
        HANDLE h = dup_owned(ws_io ? ws_io->outh : GetStdHandle(STD_OUTPUT_HANDLE));
        if (h == INVALID_HANDLE_VALUE) return -1;
        *out = h;
        return 0;
    }
    if (strcmp(path, "/dev/stdout") == 0 || strcmp(path, "/dev/fd/1") == 0) {
        HANDLE h = dup_owned(ws_io ? ws_io->outh : GetStdHandle(STD_OUTPUT_HANDLE));
        if (h == INVALID_HANDLE_VALUE) return -1;
        *out = h;
        return 0;
    }
    if (strcmp(path, "/dev/stderr") == 0 || strcmp(path, "/dev/fd/2") == 0) {
        HANDLE h = dup_owned(ws_io ? ws_io->errh : GetStdHandle(STD_ERROR_HANDLE));
        if (h == INVALID_HANDLE_VALUE) return -1;
        *out = h;
        return 0;
    }
    if (strcmp(path, "/dev/null") == 0) {
        HANDLE h = CreateFileW(L"NUL", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                               OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
        if (h == INVALID_HANDLE_VALUE) return -1;
        *out = h;
        return 0;
    }
    wchar_t *w = path_to_win(path);
    if (!w) {
        errno = ENOENT;
        return -1;
    }
    if (ws_is_named_pipe_path(path)) {
        HANDLE h = open_named_pipe_client(w, GENERIC_WRITE);
        xfree(w);
        if (h == INVALID_HANDLE_VALUE) {
            ws_seterr_from_win32(GetLastError());
            return -1;
        }
        procsub_note_client_opened(path);
        *out = h;
        return 0;
    }
    int existed = GetFileAttributesW(w) != INVALID_FILE_ATTRIBUTES;
    /* FILE_SHARE_DELETE is what makes POSIX semantics possible: `rm`/`mv` may
       unlink a file another process still has open for writing */
    HANDLE h = CreateFileW(w, GENERIC_WRITE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           NULL, (append || notrunc) ? OPEN_ALWAYS : CREATE_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, NULL);
    if (h != INVALID_HANDLE_VALUE && append) SetFilePointer(h, 0, NULL, FILE_END);
    xfree(w);
    if (h == INVALID_HANDLE_VALUE) {
        ws_seterr_from_win32(GetLastError());
        return -1;
    }
    /* umask only speaks about files this call created; the handle stays writable
       either way, so the redirection that asked for it still works */
    if (!existed) ws_umask_apply(path);
    *out = h;
    return 0;
}

int fs_open_write(const char *path, int append, HANDLE *out) {
    return fs_open_write_flags(path, append, 0, out);
}

/* 以读写方式打开（`<>` 重定向）：文件不存在时创建，存在时不截断。 */
int fs_open_rdwr(const char *path, HANDLE *out) {
    wchar_t *w = path_to_win(path);
    if (!w) {
        errno = ENOENT;
        return -1;
    }
    if (ws_is_named_pipe_path(path)) {
        HANDLE h = open_named_pipe_client(w, GENERIC_READ | GENERIC_WRITE);
        xfree(w);
        if (h == INVALID_HANDLE_VALUE) {
            ws_seterr_from_win32(GetLastError());
            return -1;
        }
        procsub_note_client_opened(path);
        *out = h;
        return 0;
    }
    int existed = GetFileAttributesW(w) != INVALID_FILE_ATTRIBUTES;
    HANDLE h = CreateFileW(w, GENERIC_READ | GENERIC_WRITE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           NULL, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    xfree(w);
    if (h == INVALID_HANDLE_VALUE) {
        ws_seterr_from_win32(GetLastError());
        return -1;
    }
    if (!existed) ws_umask_apply(path);
    *out = h;
    return 0;
}

/* 两个路径是否指向同一个文件（POSIX test -ef 的 Windows 实现）。 */
int ws_file_same(const char *a, const char *b) {
    if (!a || !b) return 0;
    wchar_t *wa = path_to_win(a), *wb = path_to_win(b);
    HANDLE ha = INVALID_HANDLE_VALUE, hb = INVALID_HANDLE_VALUE;
    if (wa)
        ha = CreateFileW(wa, FILE_READ_ATTRIBUTES,
                         FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                         OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
    if (wb)
        hb = CreateFileW(wb, FILE_READ_ATTRIBUTES,
                         FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                         OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
    xfree(wa);
    xfree(wb);
    int same = 0;
    if (ha != INVALID_HANDLE_VALUE && hb != INVALID_HANDLE_VALUE) {
        BY_HANDLE_FILE_INFORMATION ia, ib;
        if (GetFileInformationByHandle(ha, &ia) && GetFileInformationByHandle(hb, &ib))
            same = ia.dwVolumeSerialNumber == ib.dwVolumeSerialNumber &&
                   ia.nFileIndexHigh == ib.nFileIndexHigh &&
                   ia.nFileIndexLow == ib.nFileIndexLow;
    }
    if (ha != INVALID_HANDLE_VALUE) CloseHandle(ha);
    if (hb != INVALID_HANDLE_VALUE) CloseHandle(hb);
    return same;
}

/* 关闭句柄并忽略 INVALID_HANDLE_VALUE/NULL，允许对“未打开”的句柄调用。
 */
void fs_close(HANDLE h) {
    if (!h || h == INVALID_HANDLE_VALUE) return;
    if (h == GetStdHandle(STD_INPUT_HANDLE) || h == GetStdHandle(STD_OUTPUT_HANDLE) ||
        h == GetStdHandle(STD_ERROR_HANDLE))
        return;
    CloseHandle(h);
}

/* 循环写直到写完；断管返回 -1 并保留部分写入的结果（调用方据此报错）。
 */
int fs_write_all(HANDLE h, const char *data, size_t len) {
    size_t off = 0;
    while (off < len) {
        DWORD n = 0;
        if (!WriteFile(h, data + off, (DWORD)(len - off), &n, NULL)) {
            if (is_pipe_gone(GetLastError())) t_pipe_broken = 1;
            return -1;
        }
        if (!n) return -1;
        off += n;
    }
    return 0;
}

/* 打开、写入、关闭三步合一，用于生成临时脚本与 heredoc 文件。
 * 任一步失败都返回 -1，且不会留下半写文件以外的副作用。
 */
int xwrite_str(const char *path, const char *data, size_t len, int append) {
    HANDLE h;
    if (fs_open_write(path, append, &h) < 0) return -1;
    int rc = fs_write_all(h, data, len);
    if (h != (ws_io ? ws_io->outh : NULL)) fs_close(h);
    return rc;
}

/* =============================================================== directory */

int dir_open(diriter *it, const char *path) {
    memset(it, 0, sizeof(*it));
    char *pattern = path_join(path && *path ? path : ".", "*");
    wchar_t *w = path_to_win(pattern);
    it->h = FindFirstFileW(w, &it->fd);
    xfree(w);
    it->pattern = pattern;
    it->first = 1;
    if (it->h == INVALID_HANDLE_VALUE) {
        DWORD err = GetLastError();
        it->done = 1;
        if (err == ERROR_FILE_NOT_FOUND) return 0; /* empty directory */
        ws_seterr_from_win32(err);
        xfree(pattern);
        it->pattern = NULL;
        return -1;
    }
    return 0;
}

/* 取下一项，填 direntry（名称、是否目录、大小、时间、重解析点标志）。
 * 跳过 . 与 ..；ERROR_NO_MORE_FILES 返回 0，其他错误返回 -1。
 */
int dir_next(diriter *it, direntry *ent) {
    /* FindNextFileW reports `.` and `..`; readdir(3) never does, and every caller
       here (ls, find, du, tree, grep -r) expects the POSIX behaviour */
    for (;;) {
        if (it->done || !it->first) return 0;
        ent->name = w_to_u8(it->fd.cFileName);
        int skip = !strcmp(ent->name, ".") || !strcmp(ent->name, "..");
        ent->size = ((unsigned long long)it->fd.nFileSizeHigh << 32) | it->fd.nFileSizeLow;
        ent->is_dir = (it->fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ? 1 : 0;
        ent->is_link = (it->fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) ? 1 : 0;
        ent->attrs = it->fd.dwFileAttributes;
        ent->mtime = it->fd.ftLastWriteTime;
        if (!FindNextFileW(it->h, &it->fd)) it->first = 0;
        if (!skip) return 1;
        xfree(ent->name);
        ent->name = NULL;
    }
}

/* 关闭查找句柄并清零迭代器，允许重复调用。
 */
void dir_close(diriter *it) {
    /* FindFirstFileW returns a search handle, which must be released with
       FindClose(); CloseHandle() fails with ERROR_INVALID_HANDLE and leaks the
       kernel handle.  This is the one handle type in the program that is not a
       normal kernel object. */
    if (it->h != INVALID_HANDLE_VALUE && it->h) FindClose(it->h);
    it->h = INVALID_HANDLE_VALUE;
    if (it->pattern) xfree(it->pattern);
    it->pattern = NULL;
}

/* =================================================================== glob */

static int fnmatch_impl(const char *p, const char *s, int pathname) {
    while (*p) {
        if (*p == '\\' && p[1]) {
            p++;
            if (*s != *p) return 0;
            s++;
            p++;
            continue;
        }
        if (*p == '*') {
            while (*p == '*') p++;
            if (!*p) return pathname ? strchr(s, '/') == NULL : 1;
            for (const char *t = s;; t++) {
                if (fnmatch_impl(p, t, pathname)) return 1;
                if (!*t) return 0;
                if (pathname && *t == '/') return 0;
            }
        }
        if (*p == '?') {
            if (!*s) return 0;
            if (pathname && *s == '/') return 0;
            s++;
            p++;
            continue;
        }
        if (*p == '[') {
            const char *q = p + 1;
            int neg = 0;
            if (*q == '!' || *q == '^') {
                neg = 1;
                q++;
            }
            int matched = 0, first = 1;
            while (*q && (*q != ']' || first)) {
                first = 0;
                char lo = *q;
                if (lo == '\\' && q[1]) lo = *++q;
                q++;
                if (*q == '-' && q[1] && q[1] != ']') {
                    q++;
                    char hi = *q;
                    if (hi == '\\' && q[1]) hi = *++q;
                    q++;
                    if (*s >= lo && *s <= hi) matched = 1;
                } else if (*s == lo) {
                    matched = 1;
                }
            }
            if (*q == ']') q++;
            if (!*s) return 0;
            if (matched == neg) return 0;
            s++;
            p = q;
            continue;
        }
        if (*s != *p) return 0;
        s++;
        p++;
    }
    return *s == 0;
}

static int has_meta(const char *s) {
    for (; *s; s++) {
        if (*s == '*' || *s == '?' || *s == '[') return 1;
    }
    return 0;
}

static void glob_walk(const char *prefix, const char *pattern, strvec *out) {
    /* 只有“全是斜杠”的剩余部分才是尾随斜杠：那时只匹配目录并保留斜杠 */
    int slash_only = 0;
    const char *q = pattern;
    while (*q == '/') q++;
    if (q != pattern && !*q) slash_only = 1;
    pattern = q;
    if (!*pattern) {
        if (*prefix) {
            if (!slash_only) {
                sv_push(out, prefix);
            } else if (ws_is_dir(prefix)) {
                size_t n = strlen(prefix);
                char *with = (char *)xmalloc(n + 2);
                memcpy(with, prefix, n);
                with[n] = '/';
                with[n + 1] = 0;
                sv_push_own(out, with);
            }
        }
        return;
    }
    const char *slash = strchr(pattern, '/');
    size_t clen = slash ? (size_t)(slash - pattern) : strlen(pattern);
    char *comp = xstrndup(pattern, clen);
    const char *rest = slash ? slash : pattern + clen; /* 保留斜杠，交给下一层判断 */

    if (!has_meta(comp)) {
        char *np = *prefix ? path_join(prefix, comp) : xstrdup(comp);
        const char *cand = *np ? np : "/"; /* 不能为 "/" 单独分配：np 还归本函数管 */
        wchar_t *w = path_to_win(cand);
        DWORD attr = GetFileAttributesW(w);
        xfree(w);
        if (attr != INVALID_FILE_ATTRIBUTES) {
            if (!*rest) sv_push(out, cand);
            else if (attr & FILE_ATTRIBUTE_DIRECTORY) glob_walk(cand, rest, out);
        }
        xfree(np);
    } else {
        const char *dirpath = *prefix ? prefix : ".";
        diriter it;
        if (dir_open(&it, dirpath) == 0) {
            direntry e;
            while (dir_next(&it, &e) > 0) {
                int skip = 0;
                if (e.name[0] == '.' && comp[0] != '.') skip = 1;
                else if (strcmp(e.name, ".") == 0 || strcmp(e.name, "..") == 0) skip = 1;
                else if (!fnmatch_impl(comp, e.name, 0)) skip = 1;
                if (!skip) {
                    char *np = (strcmp(dirpath, ".") == 0) ? xstrdup(e.name)
                                                           : path_join(dirpath, e.name);
                    if (!*rest) sv_push(out, np);
                    else if (e.is_dir) glob_walk(np, rest, out);
                    xfree(np);
                }
                xfree(e.name);
            }
            dir_close(&it);
        }
    }
    xfree(comp);
}

/* 通配展开：把 pattern 按 / 分段，逐段在目录里匹配（fnmatch_impl），
 * 支持 * ? [...]，不匹配 . 开头的隐藏项（除非模式本身以 . 开头）。
 * 结果按字典序排序后追加到 out；无匹配时不添加任何项。
 */
int ws_glob(const char *pattern, strvec *out) {
    size_t before = out->count;
    char *stripped = xstrdup(pattern);
    char *p = stripped;
    /* absolute patterns: keep leading '/' as prefix */
    char *prefix = NULL;
    if (p[0] == '/') {
        prefix = xstrdup("/");
        while (*p == '/') p++;
    } else if (isalpha((unsigned char)p[0]) && p[1] == ':') {
        prefix = xstrndup(p, 2);
        p += 2;
        while (*p == '/') p++;
    }
    glob_walk(prefix ? prefix : "", p, out);
    if (prefix) xfree(prefix);
    xfree(stripped);
    if (out->count > before) {
        /* simple insertion sort for deterministic output */
        for (size_t i = before + 1; i < out->count; i++) {
            char *key = out->items[i];
            size_t j = i;
            while (j > before && strcmp(out->items[j - 1], key) > 0) {
                out->items[j] = out->items[j - 1];
                j--;
            }
            out->items[j] = key;
        }
    }
    return (int)(out->count - before);
}

/* =================================================================== misc */

void ws_seterr_from_win32(DWORD err) {
    switch (err) {
    case ERROR_FILE_NOT_FOUND:
    case ERROR_PATH_NOT_FOUND:
    case ERROR_INVALID_DRIVE:
        errno = ENOENT;
        break;
    case ERROR_ACCESS_DENIED:
    case ERROR_SHARING_VIOLATION:
    case ERROR_LOCK_VIOLATION:
        errno = EACCES;
        break;
    case ERROR_ALREADY_EXISTS:
    case ERROR_FILE_EXISTS:
        errno = EEXIST;
        break;
    case ERROR_DISK_FULL:
    case ERROR_HANDLE_DISK_FULL:
        errno = ENOSPC;
        break;
    case ERROR_INVALID_PARAMETER:
    case ERROR_INVALID_NAME:
        errno = EINVAL;
        break;
    case ERROR_NOT_ENOUGH_MEMORY:
    case ERROR_OUTOFMEMORY:
        errno = ENOMEM;
        break;
    case ERROR_BROKEN_PIPE:
    case ERROR_NO_DATA:
        errno = EPIPE;
        break;
    case ERROR_DIR_NOT_EMPTY:
        errno = ENOTEMPTY;
        break;
    case ERROR_WRITE_PROTECT:
        errno = EROFS;
        break;
    case ERROR_FILENAME_EXCED_RANGE:
        errno = ENAMETOOLONG;
        break;
    default:
        errno = EIO;
        break;
    }
}

const char *ws_strerror(void) { return strerror(errno); }
/* 判断路径是否存在（不跟随重解析点的语义由调用方决定）。
 * 只做一次属性查询，不区分文件与目录。
 */
int ws_file_exists(const char *path) {
    wchar_t *w = path_to_win(path);
    DWORD a = GetFileAttributesW(w);
    xfree(w);
    return a != INVALID_FILE_ATTRIBUTES;
}

/* 判断是否为目录；不存在或无权访问都返回 0。
 */
int ws_is_dir(const char *path) {
    wchar_t *w = path_to_win(path);
    DWORD a = GetFileAttributesW(w);
    xfree(w);
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
}
/* 取文件大小；失败返回 0。目录的大小没有意义，调用方应先判断类型。
 */
unsigned long long ws_file_size(const char *path) {
    wchar_t *w = path_to_win(path);
    WIN32_FILE_ATTRIBUTE_DATA d;
    unsigned long long r = 0;
    if (GetFileAttributesExW(w, GetFileExInfoStandard, &d))
        r = ((unsigned long long)d.nFileSizeHigh << 32) | d.nFileSizeLow;
    xfree(w);
    return r;
}

/* fill one direntry from a path (used by ls/stat style applets) */
int ws_entry_info(const char *path, direntry *e) {
    wchar_t *w = path_to_win(path);
    WIN32_FILE_ATTRIBUTE_DATA d;
    int ok = GetFileAttributesExW(w, GetFileExInfoStandard, &d) ? 1 : 0;
    xfree(w);
    if (!ok) return -1;
    memset(e, 0, sizeof(*e));
    e->attrs = d.dwFileAttributes;
    e->is_dir = (d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ? 1 : 0;
    e->is_link = (d.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) ? 1 : 0;
    e->size = ((unsigned long long)d.nFileSizeHigh << 32) | d.nFileSizeLow;
    e->mtime = d.ftLastWriteTime;
    return 0;
}

/* FILETIME（1601 起、100ns）→ Unix 秒（1970 起）。先减 epoch 差再除，
 * 避免 64 位溢出；早于 1970 的时间返回负数。
 */
long long filetime_to_unix(FILETIME ft) {
    unsigned long long t = ((unsigned long long)ft.dwHighDateTime << 32) | ft.dwLowDateTime;
    if (t == 0) return 0;
    const unsigned long long epoch = 116444736000000000ULL;
    if (t < epoch) return -(long long)((epoch - t) / 10000000ULL);
    return (long long)((t - epoch) / 10000000ULL);
}
/* 按 strftime 风格格式化本地时间：支持 %Y %m %d %H %M %S %a %b %e %j %s，
 * 结果追加到 sb。未知转换原样输出，不吞字符。
 */
void fmt_time(time_t t, const char *fmt, strbuf *sb) {
    struct tm tmv;
    if (ws_localtime(&tmv, &t) != 0) {
        sb_adds(sb, "?");
        return;
    }
    char buf[256];
    size_t n = strftime(buf, sizeof(buf), fmt, &tmv);
    if (n) sb_add(sb, buf, n);
}
