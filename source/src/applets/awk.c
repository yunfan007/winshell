/* ============================================================================
 * awk.c — 一个够用的 AWK 子集
 *
 * 目标不是复刻 POSIX awk，而是让日常一行流在 WinShell 里能直接跑：
 *   awk '{print $1}' file
 *   awk -F: '{print $1, $3}' /etc/passwd
 *   awk '$3 > 100 {print $1}' data
 *   awk '{sum += $1} END {print sum}' data
 *   awk 'BEGIN {print "start"} /error/ {print NR ":" $0}'
 *
 * 支持：BEGIN/END、模式-动作、字段 $0..$NF、NF/NR/FNR/FS/OFS/ORS、
 * 字符串/数字、算术与比较、&& || !、正则 /re/ 与 ~ !~、print/printf、
 * 变量赋值与复合赋值、数组（count[$1]++ 这类）、if/else、while、for、
 * next/exit、sub/gsub 与 split；以及 getline（主输入、< file、cmd | getline）、
 * print/printf 输出重定向（>、>>、|）与 close()、自定义函数（递归、
 * 额外形参作局部变量、数组按名传递）。多文件间 FNR 之外的复杂重定向语义
 * 仍按日常脚本需要做了简化，但所有列出的路径都是真实现而非占位。
 * ==========================================================================*/
#include "shell.h"
#include "regex.h"
#include <ctype.h>
#include <errno.h>
#include <math.h>
#include <stdarg.h>
#include <time.h>

typedef struct {
    int is_str;
    double num;
    char *str; /* owned when is_str */
} aval;

typedef struct {
    char *name;
    aval v;
} avar;

typedef struct {
    char *key;
    aval v;
} aentry;

typedef struct {
    char *name;
    aentry *items;
    size_t count, cap;
} aarray;

typedef struct {
    int kind; /* 0 main, 1 BEGIN, 2 END */
    char *pattern;
    char *action;
} arule;

/* 自定义函数：形参表里超出实参的项就是 awk 惯用的局部变量；body 保存原文，
   调用时由通用语句执行器解释运行。 */
typedef struct {
    char *name;
    char **params;
    size_t nparams;
    char *body;
} afunc;

/* awk 自己的流式记录读取器：保留尚未消费的字节，从而支持多字符/正则 RS
   跨 64 KiB 块匹配、动态更换 RS 后继续读取剩余输入，并在换行模式下沿用
   text_reader 的行尾 \r 处理。 */
typedef struct {
    HANDLE h;
    strbuf buf;
    int eof;
    int has_nul;
    int at_start;      /* 还没从当前输入源消费任何字节（用于 ^ 锚点） */
    char *re_src;      /* 当前缓存的正则 RS 源码 */
    regex *re;         /* 编译好的正则 RS，NULL 表示无缓存 */
} awk_reader;

/* 主输入惰性读取器：按 ARGV[1..ARGC-1] 动态遍历文件与 var=value 赋值，
   没有实际文件时退回标准输入一次；BEGIN 里的 getline 也能提前拉记录。 */
typedef struct {
    long arg_index;
    int saw_file;
    int stdin_done;
    int active;
    int owned;
    HANDLE h;
    awk_reader r;
} main_input;

/* getline < file 的输入流表，按文件名复用并可由 close() 关闭重开。 */
typedef struct {
    char *name;
    HANDLE h;
    awk_reader r;
    int eof;
} ain_file;

/* cmd | getline 的输入管道：子进程写管道，awk 逐条记录读。 */
typedef struct {
    char *name;
    HANDLE h;
    HANDLE proc;
    awk_reader r;
    int eof;
} ain_pipe;

/* print/printf 重定向目标：普通文件（> 或 >>）或管道（|）。 */
typedef struct {
    char *name;
    int is_pipe;
    HANDLE h;
    HANDLE proc;
} aout;

/* 函数调用栈的数组别名：函数形参 a 绑定到调用方的实际数组名。 */
typedef struct aalias {
    char *name;
    char *target;
    struct aalias *next;
} aalias;

static arule *g_rules;
static size_t g_nrules;
static avar *g_vars;
static size_t g_nvars;
static aarray *g_arrays;
static size_t g_narrays;
static afunc *g_funcs;
static size_t g_nfuncs;
static aalias *g_aliases;
static ain_file *g_infiles;
static size_t g_ninfiles;
static ain_pipe *g_inpipes;
static size_t g_ninpipes;
static aout *g_aouts;
static size_t g_naouts;
static main_input g_main;
static char **g_fields;
static int g_nf;
static char *g_record;
static long g_nr, g_fnr;
static char *g_filename;
static int g_syntax_error;
static int g_fatal;
static int g_exit_code;
static int g_next, g_nextfile, g_exit, g_break, g_continue, g_return;
static aval g_return_val;
static int g_call_depth;
static unsigned long long g_rand_state = 1;
static double g_rand_prev_seed = 1.0;
static aval aval_str(const char *s);
static aval awk_get_var(const char *name);
static void awk_format_printf(const char *fmt, const aval *args, size_t nargs, strbuf *b);
static double awk_rand_next(void);
static int is_ident_start(int c);
static int is_ident_char(int c);
static char *awk_decode_escapes(const char *s);

static void aval_free(aval *v) {
    if (v->str) xfree(v->str);
    v->str = NULL;
    v->is_str = 0;
    v->num = 0;
}

static aval aval_num(double n) {
    aval v = {0, n, NULL};
    return v;
}

static aval aval_str(const char *s) {
    aval v = {1, 0, xstrdup(s ? s : "")};
    return v;
}

static aval aval_copy(const aval *v) {
    aval r = *v;
    r.str = v->is_str ? xstrdup(v->str ? v->str : "") : NULL;
    return r;
}

/* awk 的字符串转数字只接受十进制（可带空白/符号/小数/指数），不像 C99
   strtod 那样接受 0x 十六进制和 inf/nan。 */
static double awk_strtod(const char *s, char **endptr) {
    const char *p = s ? s : "";
    while (*p && isspace((unsigned char)*p)) p++;
    const char *start = p;
    if (*p == '+' || *p == '-') p++;
    int digits = 0;
    while (isdigit((unsigned char)*p)) {
        p++;
        digits++;
    }
    if (*p == '.') {
        p++;
        while (isdigit((unsigned char)*p)) {
            p++;
            digits++;
        }
    }
    if (digits == 0) {
        if (endptr) *endptr = (char *)s;
        return 0.0;
    }
    if (*p == 'e' || *p == 'E') {
        const char *e = p + 1;
        if (*e == '+' || *e == '-') e++;
        const char *d = e;
        while (isdigit((unsigned char)*d)) d++;
        if (d > e) p = d;
    }
    size_t len = (size_t)(p - start);
    if (len >= 256) len = 255;
    char tmp[256];
    memcpy(tmp, start, len);
    tmp[len] = 0;
    double v = strtod(tmp, NULL);
    if (endptr) *endptr = (char *)p;
    return v;
}

static double aval_to_num(const aval *v) {
    if (!v->is_str) return v->num;
    return awk_strtod(v->str ? v->str : "", NULL);
}

/* 数值转文本：整数按十进制原样输出（避免 %.6g 把 1250025000 变成 1.25002e+09），
 * 非整数保持 %.6g；-0 规范成 0，与 GNU awk 的 print 结果一致。 */
static void awk_format_num(double n, char *buf, size_t cap) {
    if (n == 0) {
        snprintf(buf, cap, "0");
    } else if (isfinite(n) && n == trunc(n) && fabs(n) < 1e60) {
        snprintf(buf, cap, "%.0f", n);
    } else {
        snprintf(buf, cap, "%.6g", n);
    }
}

/* 返回新分配的字符串；调用方负责 xfree。 */
static char *aval_to_str(const aval *v) {
    if (v->is_str) return xstrdup(v->str ? v->str : "");
    char buf[64];
    awk_format_num(v->num, buf, sizeof(buf));
    return xstrdup(buf);
}

static int aval_truth(const aval *v) {
    if (v->is_str) return v->str && v->str[0] != 0;
    return v->num != 0;
}

/* awk 的比较规则：两个操作数都“看起来是数字”时按数值比，否则按字符串比。
   从输入读到的字段总是字符串，所以 `$3 > 100` 必须走数值路径。 */
static int aval_is_numeric(const aval *v) {
    if (!v->is_str) return 1;
    if (!v->str || !*v->str) return 0;
    char *end = NULL;
    (void)awk_strtod(v->str, &end);
    return end && *end == 0;
}

static const char *awk_get_var_text(const char *name) {
    /* 先看用户/内建变量表：-F、-v FS=...、脚本里的 FS=... 都要生效 */
    for (size_t i = 0; i < g_nvars; i++) {
        if (strcmp(g_vars[i].name, name) == 0) {
            static char numbuf[64];
            if (g_vars[i].v.is_str) return g_vars[i].v.str ? g_vars[i].v.str : "";
            awk_format_num(g_vars[i].v.num, numbuf, sizeof(numbuf));
            return numbuf;
        }
    }
    if (strcmp(name, "FS") == 0) return " ";
    if (strcmp(name, "OFS") == 0) return " ";
    if (strcmp(name, "ORS") == 0) return "\n";
    if (strcmp(name, "SUBSEP") == 0) return "\034";
    if (strcmp(name, "FILENAME") == 0) return g_filename ? g_filename : "";
    return "";
}

/* 多维下标 a[i,j] 的键按 awk 约定用当前 SUBSEP 文本拼接。 */
static void awk_key_add(strbuf *b, int *count, const char *part) {
    if ((*count)++) sb_adds(b, awk_get_var_text("SUBSEP"));
    sb_adds(b, part ? part : "");
}

/* 构造 arr[idx] 或 arr[idx, suffix] 的字符串键；调用方负责 xfree。 */
static char *awk_index_key(int idx, const char *suffix) {
    strbuf b;
    sb_init(&b);
    char num[32];
    snprintf(num, sizeof(num), "%d", idx);
    sb_adds(&b, num);
    if (suffix) {
        sb_adds(&b, awk_get_var_text("SUBSEP"));
        sb_adds(&b, suffix);
    }
    char *r = xstrdup(sb_cstr(&b));
    sb_free(&b);
    return r;
}

static aval awk_get_var(const char *name) {
    if (strcmp(name, "NR") == 0) return aval_num((double)g_nr);
    if (strcmp(name, "FNR") == 0) return aval_num((double)g_fnr);
    if (strcmp(name, "NF") == 0) return aval_num((double)g_nf);
    for (size_t i = 0; i < g_nvars; i++)
        if (strcmp(g_vars[i].name, name) == 0) return aval_copy(&g_vars[i].v);
    if (strcmp(name, "FS") == 0 || strcmp(name, "OFS") == 0 || strcmp(name, "ORS") == 0 ||
        strcmp(name, "FILENAME") == 0)
        return aval_str(awk_get_var_text(name));
    /* awk 里从未赋值的变量既不是数字 0 也不是字符串 "0"：用作字符串时为空串，
       参与算术时 strtod("") 自然得 0，print 时才与 gawk 的 [] 一致。 */
    return aval_str("");
}

static void awk_set_var(const char *name, aval v) {
    if (strcmp(name, "NR") == 0) { g_nr = (long)aval_to_num(&v); aval_free(&v); return; }
    if (strcmp(name, "FNR") == 0) { g_fnr = (long)aval_to_num(&v); aval_free(&v); return; }
    if (strcmp(name, "NF") == 0) { aval_free(&v); return; } /* NF 只读 */
    for (size_t i = 0; i < g_nvars; i++) {
        if (strcmp(g_vars[i].name, name) == 0) {
            aval_free(&g_vars[i].v);
            g_vars[i].v = v;
            return;
        }
    }
    g_vars = (avar *)xrealloc(g_vars, (g_nvars + 1) * sizeof(avar));
    g_vars[g_nvars].name = xstrdup(name);
    g_vars[g_nvars].v = v;
    g_nvars++;
}

static int awk_has_var(const char *name) {
    for (size_t i = 0; i < g_nvars; i++)
        if (strcmp(g_vars[i].name, name) == 0) return 1;
    return 0;
}

/* 取出并移除同名变量，返回它原来的值；供函数调用保存/恢复局部形参。 */
static int awk_take_var(const char *name, aval *out) {
    for (size_t i = 0; i < g_nvars; i++) {
        if (strcmp(g_vars[i].name, name) == 0) {
            *out = g_vars[i].v;
            xfree(g_vars[i].name);
            g_vars[i] = g_vars[--g_nvars];
            return 1;
        }
    }
    return 0;
}

/* 形参是数组时，把名字逐层解析到最外层真实的数组名；别名链有环时停止。 */
static const char *awk_alias_resolve(const char *name) {
    const char *cur = name;
    for (int depth = 0; depth < 32; depth++) {
        const char *next = NULL;
        for (aalias *a = g_aliases; a; a = a->next) {
            if (strcmp(a->name, cur) == 0) {
                next = a->target;
                break;
            }
        }
        if (!next || strcmp(next, cur) == 0) break;
        cur = next;
    }
    return cur;
}

static aarray *awk_array(const char *name, int create) {
    name = awk_alias_resolve(name);
    for (size_t i = 0; i < g_narrays; i++)
        if (strcmp(g_arrays[i].name, name) == 0) return &g_arrays[i];
    if (!create) return NULL;
    g_arrays = (aarray *)xrealloc(g_arrays, (g_narrays + 1) * sizeof(aarray));
    aarray *a = &g_arrays[g_narrays++];
    memset(a, 0, sizeof(*a));
    a->name = xstrdup(name);
    return a;
}

static aval *awk_array_slot(const char *name, const char *key, int create) {
    aarray *a = awk_array(name, create);
    if (!a) return NULL;
    for (size_t i = 0; i < a->count; i++)
        if (strcmp(a->items[i].key, key) == 0) return &a->items[i].v;
    if (!create) return NULL;
    if (a->count == a->cap) {
        a->cap = a->cap ? a->cap * 2 : 8;
        a->items = (aentry *)xrealloc(a->items, a->cap * sizeof(aentry));
    }
    a->items[a->count].key = xstrdup(key);
    /* 新建元素是未初始化值：打印为空串，算术/比较按 0 处理。 */
    a->items[a->count].v = aval_str("");
    return &a->items[a->count++].v;
}

/* --------------------------------------------------------------- lexer/expr */

typedef struct {
    const char *p;
} aparse;

static void askip(aparse *ps) {
    while (*ps->p && isspace((unsigned char)*ps->p)) ps->p++;
}

static int apeek(aparse *ps, const char *op) {
    askip(ps);
    size_t n = strlen(op);
    return strncmp(ps->p, op, n) == 0;
}

static int atake(aparse *ps, const char *op) {
    if (!apeek(ps, op)) return 0;
    ps->p += strlen(op);
    return 1;
}

static aval aexpr(aparse *ps, int minprec);
static void aexec_block(const char *body);
static char *trim_dup(const char *s, size_t n);
static void lvalue_set(const char *name, const char *keytext, aval v);
static aval call_user_func(afunc *fn, aparse *ps);

/* ------------------------------------------------------------ streams/io */

static const char *awk_errno_text(void) {
    const char *s = strerror(errno);
    return s ? s : "I/O error";
}

static void awk_set_errno_var(void) {
    awk_set_var("ERRNO", aval_str(awk_errno_text()));
}

static char *awk_self_path(void) {
    wchar_t buf[32768];
    wchar_t *heap = NULL;
    DWORD cap = (DWORD)(sizeof(buf) / sizeof(buf[0]));
    DWORD n = GetModuleFileNameW(NULL, buf, cap);
    while (n >= cap) {
        DWORD ncap = cap * 2;
        if (ncap <= cap) break;
        wchar_t *nb = (wchar_t *)xmalloc((size_t)ncap * sizeof(wchar_t));
        DWORD got = GetModuleFileNameW(NULL, nb, ncap);
        if (got < ncap) {
            heap = nb;
            n = got;
            break;
        }
        xfree(nb);
        if (ncap >= 32768) break;
        cap = ncap;
    }
    if (heap) {
        char *u = w_to_u8_n(heap, n);
        xfree(heap);
        return u;
    }
    if (n > 0 && n < cap) return w_to_u8_n(buf, n);
    return xstrdup("winshell.exe");
}

/* 用当前 winshell 解释执行一条命令作为 awk 的管道子进程。
   stdin/stdout 由调用方给出，stderr 沿用当前 awk 的 stderr；返回新进程句柄，
   失败时返回 NULL 并设置 errno 文本。 */
static HANDLE awk_spawn_pipe_child(const char *cmd, HANDLE in, HANDLE out, int *status) {
    char *self = awk_self_path();
    char *argv[4];
    argv[0] = self;
    argv[1] = "-c";
    argv[2] = (char *)cmd;
    argv[3] = NULL;
    HANDLE proc = NULL;
    int st = spawn_external(g_shell, argv, in, out, ws_io ? ws_io->errh : GetStdHandle(STD_ERROR_HANDLE),
                            0, NULL, &proc);
    xfree(self);
    if (st != 0 || !proc) {
        if (proc) CloseHandle(proc);
        if (status) *status = st ? st : 1;
        return NULL;
    }
    if (status) *status = 0;
    return proc;
}

static int awk_write_handle(HANDLE h, const char *data, size_t len) {
    if (!len) return 0;
    if (fs_write_all(h, data, len) == 0) return 0;
    return -1;
}

/* 流式记录读取器的底层缓冲：从输入句柄补一块数据追加到 pending 缓冲。 */
static int awk_reader_fill(awk_reader *r) {
    if (r->eof) return 0;
    char chunk[65536];
    size_t got = 0;
    int rc = fs_read_chunk(r->h, chunk, sizeof(chunk), &got);
    if (rc < 0) return -1;
    if (rc == 0) {
        r->eof = 1;
        return 0;
    }
    if (memchr(chunk, '\0', got)) r->has_nul = 1;
    sb_add(&r->buf, chunk, got);
    return 1;
}

static void awk_reader_init(awk_reader *r, HANDLE h) {
    memset(r, 0, sizeof(*r));
    r->h = h;
    sb_init(&r->buf);
    r->at_start = 1;
}

static void awk_reader_free(awk_reader *r) {
    sb_free(&r->buf);
    if (r->re_src) xfree(r->re_src);
    if (r->re) re_free(r->re);
    memset(r, 0, sizeof(*r));
}

/* 消费 pending 缓冲开头的 n 个字节，保留剩余数据供后续记录/RS 切换使用。 */
static void awk_reader_consume(awk_reader *r, size_t n) {
    if (n == 0) return;
    if (n >= r->buf.len) {
        sb_reset(&r->buf);
    } else {
        memmove(r->buf.data, r->buf.data + n, r->buf.len - n);
        r->buf.len -= n;
        r->buf.data[r->buf.len] = 0;
    }
    r->at_start = 0;
}

/* 与 text_reader_line 完全相同的换行切分：去掉行尾一个 \r，had_nl 报告是否
   真有换行（用于 RT）。 */
static int awk_reader_nl_line(awk_reader *r, strbuf *line, int *had_nl) {
    sb_reset(line);
    if (had_nl) *had_nl = 0;
    for (;;) {
        const char *nl = r->buf.len
            ? (const char *)memchr(r->buf.data, '\n', r->buf.len)
            : NULL;
        if (nl) {
            size_t n = (size_t)(nl - r->buf.data);
            size_t rec = n;
            if (rec && r->buf.data[rec - 1] == '\r') rec--;
            sb_add(line, r->buf.data, rec);
            awk_reader_consume(r, n + 1);
            if (had_nl) *had_nl = 1;
            return 1;
        }
        if (r->eof) {
            if (r->buf.len == 0) return 0;
            size_t rec = r->buf.len;
            if (rec && r->buf.data[rec - 1] == '\r') rec--;
            sb_add(line, r->buf.data, rec);
            sb_reset(&r->buf);
            return 1;
        }
        int fr = awk_reader_fill(r);
        if (fr < 0) return -1;
    }
}

/* 单字节 RS 的记录读取：不按行剥离 \r，原样保留记录内容；RT 为分隔符本身，
   文件末尾无分隔符的末记录 RT 为空串。 */
static int awk_reader_delim(awk_reader *r, strbuf *line, unsigned char sep) {
    sb_reset(line);
    for (;;) {
        const char *hit = r->buf.len
            ? (const char *)memchr(r->buf.data, sep, r->buf.len)
            : NULL;
        if (hit) {
            size_t n = (size_t)(hit - r->buf.data);
            sb_add(line, r->buf.data, n);
            awk_reader_consume(r, n + 1);
            char term[2] = {(char)sep, 0};
            awk_set_var("RT", aval_str(term));
            return 1;
        }
        if (r->eof) {
            if (r->buf.len == 0) return 0;
            sb_add(line, r->buf.data, r->buf.len);
            sb_reset(&r->buf);
            awk_set_var("RT", aval_str(""));
            return 1;
        }
        int fr = awk_reader_fill(r);
        if (fr < 0) return -1;
    }
}

/* 段落结束后的收尾：只消费后续连续空行，不碰下一个非空段落的开头。
   每个空行的换行都追加到 term（RT），与 gawk 的段落模式 RT 一致。 */
static int awk_reader_skip_blank_tail(awk_reader *r, strbuf *term) {
    for (;;) {
        const char *nl = r->buf.len
            ? (const char *)memchr(r->buf.data, '\n', r->buf.len)
            : NULL;
        if (!nl) {
            if (r->eof) break;
            int fr = awk_reader_fill(r);
            if (fr < 0) return -1;
            continue;
        }
        size_t n = (size_t)(nl - r->buf.data);
        size_t content = n;
        if (content && r->buf.data[content - 1] == '\r') content--;
        if (content != 0) break;
        sb_addc(term, '\n');
        awk_reader_consume(r, n + 1);
    }
    /* 文件末尾孤立的 \r 在按行读取时也算空行；没有换行可记入 RT。 */
    if (r->eof && r->buf.len == 1 && r->buf.data[0] == '\r') sb_reset(&r->buf);
    return 0;
}

/* RS="" 段落模式：忽略开头的空行，一个或多个空行分隔记录，记录内保留单个换行；
   RT 包含记录末行换行及随后所有空行的换行（末尾无换行则为空串）。 */
static int awk_reader_para(awk_reader *r, strbuf *line) {
    sb_reset(line);
    strbuf tmp;
    sb_init(&tmp);
    int have = 0;
    int last_nl = 0;
    for (;;) {
        int had = 0;
        int rr = awk_reader_nl_line(r, &tmp, &had);
        if (rr < 0) {
            sb_free(&tmp);
            return -1;
        }
        if (rr == 0) break;
        if (tmp.len == 0) {
            if (!have) continue;
            /* 段落以当前空行结束：RT 从上一内容行的换行开始，包含所有连续空行。 */
            strbuf term;
            sb_init(&term);
            sb_addc(&term, '\n');
            if (had) sb_addc(&term, '\n');
            if (awk_reader_skip_blank_tail(r, &term) < 0) {
                sb_free(&term);
                sb_free(&tmp);
                return -1;
            }
            awk_set_var("RT", aval_str(sb_cstr(&term)));
            sb_free(&term);
            sb_free(&tmp);
            return 1;
        }
        if (have) sb_addc(line, '\n');
        sb_add(line, tmp.data, tmp.len);
        have = 1;
        last_nl = had;
    }
    sb_free(&tmp);
    if (!have) return 0;
    awk_set_var("RT", aval_str(last_nl ? "\n" : ""));
    return 1;
}

/* 判断正则 RS 是否含括号字符类之外、未转义的 ^ 锚点（用于跨记录时不重复
   把新缓冲区开头当成输入开头）。 */
static int awk_rs_has_caret(const char *s) {
    int in_bracket = 0;
    for (const char *p = s; p && *p; p++) {
        if (*p == '\\' && p[1]) {
            p++;
            continue;
        }
        if (in_bracket) {
            if (*p == ']') in_bracket = 0;
            continue;
        }
        if (*p == '[') {
            in_bracket = 1;
            continue;
        }
        if (*p == '^') return 1;
    }
    return 0;
}

static regex *awk_reader_rs_regex(awk_reader *r, const char *rs) {
    if (r->re_src && strcmp(r->re_src, rs) == 0) return r->re;
    if (r->re_src) {
        xfree(r->re_src);
        r->re_src = NULL;
    }
    if (r->re) {
        re_free(r->re);
        r->re = NULL;
    }
    regex *re = re_compile(rs, 1, 0);
    if (!re) return NULL;
    r->re = re;
    r->re_src = xstrdup(rs);
    return re;
}

/* 在 pending 缓冲里找最靠左的非空匹配；零长匹配被忽略（与 gawk 对 RS="()"
   的处理一致），避免空匹配导致死循环。 */
static int awk_reader_regex_find(awk_reader *r, regex *re, int caret, re_match *out) {
    size_t len = r->buf.len;
    const char *base = r->buf.data ? r->buf.data : "";
    int use_sentinel = caret && !r->at_start;
    char *tmp = NULL;
    size_t blen = len + (use_sentinel ? 1u : 0u);
    if (use_sentinel) {
        /* 在真实数据前放一个哨兵字节，让 ^ 只在输入源真正开头匹配。 */
        tmp = (char *)xmalloc(blen + 1);
        tmp[0] = '\0';
        if (len) memcpy(tmp + 1, base, len);
        tmp[blen] = 0;
        base = tmp;
    }
    size_t pos = use_sentinel ? 1 : 0;
    int found = 0;
    re_match m;
    while (pos <= blen && re_search(re, base, blen, pos, &m, 1)) {
        if (m.start < (int)pos) break;
        if (m.end > m.start) {
            if (use_sentinel) {
                m.start--;
                m.end--;
            }
            *out = m;
            found = 1;
            break;
        }
        if ((size_t)m.start >= blen) break;
        pos = (size_t)m.start + 1;
    }
    if (tmp) xfree(tmp);
    return found;
}

/* 多字符/正则 RS：RS 作为 ERE 匹配记录分隔符，跨块保留未消费数据；
   RT 为实际匹配到的分隔文本。匹配恰好吃满当前块时继续读下一块再判定，
   以便 [0-9]+、b$ 等模式在块边界上仍得到完整匹配。 */
static int awk_reader_regex(awk_reader *r, strbuf *line, const char *rs) {
    regex *re = awk_reader_rs_regex(r, rs);
    if (!re) {
        errf("awk: invalid regexp in RS: /%s/\n", rs);
        g_fatal = 1;
        g_exit_code = 2;
        return -1;
    }
    int caret = awk_rs_has_caret(rs);
    for (;;) {
        re_match m;
        if (awk_reader_regex_find(r, re, caret, &m)) {
            if ((size_t)m.end == r->buf.len && !r->eof) {
                int fr = awk_reader_fill(r);
                if (fr < 0) return -1;
                if (fr > 0) continue;
            }
            sb_reset(line);
            if (m.start > 0) sb_add(line, r->buf.data, (size_t)m.start);
            char *rt = xstrndup(r->buf.data + m.start, (size_t)(m.end - m.start));
            awk_set_var("RT", aval_str(rt));
            xfree(rt);
            awk_reader_consume(r, (size_t)m.end);
            return 1;
        }
        if (r->eof) {
            if (r->buf.len == 0) return 0;
            sb_reset(line);
            sb_add(line, r->buf.data, r->buf.len);
            sb_reset(&r->buf);
            awk_set_var("RT", aval_str(""));
            return 1;
        }
        int fr = awk_reader_fill(r);
        if (fr < 0) return -1;
    }
}

/* 按当前 RS 读一条记录到 line；1 有记录，0 EOF，-1 错误。 */
static int awk_reader_line(awk_reader *r, strbuf *line) {
    const char *rs = awk_get_var_text("RS");
    if (!rs) rs = "\n";
    if (!*rs) return awk_reader_para(r, line);
    if (strcmp(rs, "\n") == 0) {
        int had = 0;
        int rr = awk_reader_nl_line(r, line, &had);
        if (rr > 0) awk_set_var("RT", aval_str(had ? "\n" : ""));
        return rr;
    }
    if (rs[1] != '\0') return awk_reader_regex(r, line, rs);
    return awk_reader_delim(r, line, (unsigned char)rs[0]);
}

/* 解析 -v、-F 与命令行 var=value 里的反斜杠转义（与 gawk 的常见转义一致）。 */
static char *awk_decode_escapes(const char *s) {
    strbuf b;
    sb_init(&b);
    for (const char *p = s ? s : ""; *p;) {
        if (*p != '\\' || !p[1]) {
            sb_addc(&b, *p++);
            continue;
        }
        p++;
        switch (*p) {
        case 'n': sb_addc(&b, '\n'); p++; break;
        case 't': sb_addc(&b, '\t'); p++; break;
        case 'r': sb_addc(&b, '\r'); p++; break;
        case 'a': sb_addc(&b, '\a'); p++; break;
        case 'b': sb_addc(&b, '\b'); p++; break;
        case 'f': sb_addc(&b, '\f'); p++; break;
        case 'v': sb_addc(&b, '\v'); p++; break;
        case '\\': sb_addc(&b, '\\'); p++; break;
        case '"': sb_addc(&b, '"'); p++; break;
        case '/': sb_addc(&b, '/'); p++; break;
        case 'x': {
            p++;
            int v = 0, nd = 0;
            while (nd < 2 && isxdigit((unsigned char)*p)) {
                v = v * 16 + (isdigit((unsigned char)*p) ? *p - '0' : tolower((unsigned char)*p) - 'a' + 10);
                p++;
                nd++;
            }
            if (nd) sb_addc(&b, (char)v);
            else sb_addc(&b, 'x');
            break;
        }
        default:
            if (*p >= '0' && *p <= '7') {
                int v = 0, nd = 0;
                while (nd < 3 && *p >= '0' && *p <= '7') {
                    v = v * 8 + (*p - '0');
                    p++;
                    nd++;
                }
                sb_addc(&b, (char)v);
            } else {
                sb_addc(&b, *p++);
            }
            break;
        }
    }
    char *r = sb_steal(&b);
    return r;
}

static void awk_array_set_str(const char *arrname, const char *key, const char *val) {
    aval *slot = awk_array_slot(arrname, key, 1);
    if (!slot) return;
    aval_free(slot);
    *slot = aval_str(val ? val : "");
}

/* 命令行/ARGV 操作数是否是合法的 var=value 赋值；value 已做转义解码。 */
static int awk_parse_assignment(const char *s, char **name, char **value) {
    *name = NULL;
    *value = NULL;
    if (!s || !*s || !is_ident_start((unsigned char)*s)) return 0;
    const char *eq = strchr(s, '=');
    if (!eq || eq == s) return 0;
    for (const char *p = s; p < eq; p++)
        if (!is_ident_char((unsigned char)*p)) return 0;
    *name = xstrndup(s, (size_t)(eq - s));
    *value = awk_decode_escapes(eq + 1);
    return 1;
}

static long awk_argc_value(void) {
    aval v = awk_get_var("ARGC");
    long n = (long)aval_to_num(&v);
    aval_free(&v);
    return n;
}

/* 取 ARGV[idx] 的字符串副本；不存在返回 NULL。 */
static char *awk_argv_get(long idx) {
    char key[32];
    snprintf(key, sizeof(key), "%ld", idx);
    aval *slot = awk_array_slot("ARGV", key, 0);
    if (!slot) return NULL;
    return aval_to_str(slot);
}

static void awk_set_filename(const char *path) {
    if (g_filename) xfree(g_filename);
    g_filename = xstrdup(path ? path : "");
}

/* system(cmd)：先刷新自己的输出缓冲，再用当前 winshell -c 同步执行命令。 */
static int awk_system_cmd(const char *cmd) {
    if (ws_io) io_flush(ws_io);
    char *self = awk_self_path();
    char *argv[4];
    argv[0] = self;
    argv[1] = "-c";
    argv[2] = (char *)(cmd ? cmd : "");
    argv[3] = NULL;
    HANDLE in = ws_io ? ws_io->in : GetStdHandle(STD_INPUT_HANDLE);
    HANDLE out = ws_io ? ws_io->outh : GetStdHandle(STD_OUTPUT_HANDLE);
    HANDLE err = ws_io ? ws_io->errh : GetStdHandle(STD_ERROR_HANDLE);
    int st = spawn_external(g_shell, argv, in, out, err, 1, NULL, NULL);
    xfree(self);
    return st;
}

/* ---------------------------------------------------------------- inputs */

static const char *g_main_owner_prog = "awk";

/* 打开主输入的下一个来源：动态遍历 ARGV[1..ARGC-1]，遇到赋值操作数就立即
   应用，遇到文件就打开；没有任何实际文件时退回标准输入一次。 */
static int main_open_next(void) {
    if (g_main.active) return 1;
    for (;;) {
        long argc = awk_argc_value();
        if (g_main.arg_index < argc) {
            long idx = g_main.arg_index++;
            char *arg = awk_argv_get(idx);
            if (!arg) continue;
            if (!arg[0]) {
                xfree(arg);
                continue;
            }
            char *name = NULL, *val = NULL;
            if (awk_parse_assignment(arg, &name, &val)) {
                awk_set_var(name, aval_str(val));
                xfree(name);
                xfree(val);
                xfree(arg);
                continue;
            }
            HANDLE h = NULL;
            if (open_input(g_main_owner_prog, arg, &h) < 0) {
                xfree(arg);
                return -1;
            }
            g_main.h = h;
            g_main.owned = 1;
            g_main.active = 1;
            g_main.saw_file = 1;
            awk_set_filename(arg);
            xfree(arg);
            g_fnr = 0;
            awk_reader_init(&g_main.r, h);
            return 1;
        }
        /* 已经处理过实际文件参数就到此结束；否则标准输入只读一次。 */
        if (g_main.saw_file || g_main.stdin_done) return 0;
        g_main.stdin_done = 1;
        HANDLE h = ws_io ? ws_io->in : GetStdHandle(STD_INPUT_HANDLE);
        g_main.h = h;
        g_main.owned = 0;
        g_main.active = 1;
        awk_set_filename("-");
        g_fnr = 0;
        awk_reader_init(&g_main.r, h);
        return 1;
    }
}

static void main_close_current(void) {
    if (!g_main.active) return;
    if (g_main.owned && g_main.h) fs_close(g_main.h);
    awk_reader_free(&g_main.r);
    g_main.active = 0;
    g_main.owned = 0;
    g_main.h = NULL;
}

/* nextfile：丢弃当前文件剩余内容；对标准输入来说等价于结束本次输入。 */
static void main_skip_current(void) {
    if (!g_main.active) return;
    if (!g_main.owned) g_main.stdin_done = 1;
    main_close_current();
}

/* 从主输入读下一条记录；到输入尾会自动切到下一个文件。 */
static int main_read_line(strbuf *line) {
    for (;;) {
        int op = main_open_next();
        if (op < 0) return -1;
        if (op == 0) return 0;
        int rr = awk_reader_line(&g_main.r, line);
        if (rr > 0) return 1;
        if (rr < 0) return -1;
        main_close_current();
    }
}

static ain_file *ain_file_get(const char *name, int create) {
    for (size_t i = 0; i < g_ninfiles; i++)
        if (strcmp(g_infiles[i].name, name) == 0) return &g_infiles[i];
    if (!create) return NULL;
    HANDLE h = NULL;
    if (fs_open_read(name, &h) < 0) return NULL;
    g_infiles = (ain_file *)xrealloc(g_infiles, (g_ninfiles + 1) * sizeof(ain_file));
    ain_file *f = &g_infiles[g_ninfiles++];
    memset(f, 0, sizeof(*f));
    f->name = xstrdup(name);
    f->h = h;
    awk_reader_init(&f->r, h);
    return f;
}

static void ain_file_drop(size_t idx) {
    if (idx >= g_ninfiles) return;
    ain_file *f = &g_infiles[idx];
    awk_reader_free(&f->r);
    if (f->h) fs_close(f->h);
    xfree(f->name);
    g_infiles[idx] = g_infiles[--g_ninfiles];
}

static int awk_read_file_line(const char *name, strbuf *line) {
    ain_file *f = ain_file_get(name, 1);
    if (!f) {
        awk_set_errno_var();
        return -1;
    }
    if (f->eof) return 0;
    int rr = awk_reader_line(&f->r, line);
    if (rr > 0) return 1;
    if (rr == 0) f->eof = 1;
    else awk_set_errno_var();
    return rr;
}

static ain_pipe *ain_pipe_get(const char *name, int create, int *status) {
    for (size_t i = 0; i < g_ninpipes; i++)
        if (strcmp(g_inpipes[i].name, name) == 0) return &g_inpipes[i];
    if (!create) return NULL;
    SECURITY_ATTRIBUTES sa;
    memset(&sa, 0, sizeof(sa));
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;
    HANDLE rd = NULL, wr = NULL;
    if (!CreatePipe(&rd, &wr, &sa, 0)) {
        if (status) *status = 1;
        return NULL;
    }
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
    HANDLE child_in = ws_io ? ws_io->in : GetStdHandle(STD_INPUT_HANDLE);
    HANDLE proc = awk_spawn_pipe_child(name, child_in, wr, status);
    CloseHandle(wr);
    if (!proc) {
        CloseHandle(rd);
        return NULL;
    }
    g_inpipes = (ain_pipe *)xrealloc(g_inpipes, (g_ninpipes + 1) * sizeof(ain_pipe));
    ain_pipe *p = &g_inpipes[g_ninpipes++];
    memset(p, 0, sizeof(*p));
    p->name = xstrdup(name);
    p->h = rd;
    p->proc = proc;
    awk_reader_init(&p->r, rd);
    return p;
}

static void ain_pipe_close_at(size_t idx, int wait_child) {
    if (idx >= g_ninpipes) return;
    ain_pipe *p = &g_inpipes[idx];
    awk_reader_free(&p->r);
    if (p->h) CloseHandle(p->h);
    if (p->proc) {
        if (wait_child) WaitForSingleObject(p->proc, INFINITE);
        CloseHandle(p->proc);
    }
    xfree(p->name);
    g_inpipes[idx] = g_inpipes[--g_ninpipes];
}

static int awk_read_pipe_line(const char *cmd, strbuf *line, int *status) {
    ain_pipe *p = ain_pipe_get(cmd, 1, status);
    if (!p) {
        if (status) *status = 1;
        return -1;
    }
    if (p->eof) return 0;
    int rr = awk_reader_line(&p->r, line);
    if (rr > 0) return 1;
    if (rr == 0) p->eof = 1;
    return rr;
}

/* --------------------------------------------------------------- outputs */

static aout *aout_get(const char *name, int is_pipe, int append, int *status) {
    for (size_t i = 0; i < g_naouts; i++) {
        if (strcmp(g_aouts[i].name, name) == 0 && g_aouts[i].is_pipe == is_pipe)
            return &g_aouts[i];
    }
    aout *o = NULL;
    if (!is_pipe) {
        HANDLE h = NULL;
        if (fs_open_write(name, append, &h) < 0) {
            awk_set_errno_var();
            if (status) *status = -1;
            return NULL;
        }
        g_aouts = (aout *)xrealloc(g_aouts, (g_naouts + 1) * sizeof(aout));
        o = &g_aouts[g_naouts++];
        o->name = xstrdup(name);
        o->is_pipe = 0;
        o->h = h;
        o->proc = NULL;
        return o;
    }
    SECURITY_ATTRIBUTES sa;
    memset(&sa, 0, sizeof(sa));
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;
    HANDLE rd = NULL, wr = NULL;
    if (!CreatePipe(&rd, &wr, &sa, 0)) {
        if (status) *status = -1;
        return NULL;
    }
    SetHandleInformation(wr, HANDLE_FLAG_INHERIT, 0);
    int sp = 0;
    HANDLE proc = awk_spawn_pipe_child(name, rd, ws_io ? ws_io->outh : GetStdHandle(STD_OUTPUT_HANDLE), &sp);
    CloseHandle(rd);
    if (!proc) {
        CloseHandle(wr);
        if (status) *status = -1;
        return NULL;
    }
    g_aouts = (aout *)xrealloc(g_aouts, (g_naouts + 1) * sizeof(aout));
    o = &g_aouts[g_naouts++];
    o->name = xstrdup(name);
    o->is_pipe = 1;
    o->h = wr;
    o->proc = proc;
    if (status) *status = 0;
    return o;
}

/* 关闭一个输出流的写端并回收管道子进程；idx 处的槽位由调用方删除。 */
static int aout_shutdown(aout *o, int wait_child) {
    int ok = 1;
    if (o->h) {
        if (o->is_pipe) ok = CloseHandle(o->h) ? 1 : 0;
        else fs_close(o->h);
        o->h = NULL;
    }
    if (o->proc) {
        if (wait_child) WaitForSingleObject(o->proc, INFINITE);
        CloseHandle(o->proc);
        o->proc = NULL;
    }
    return ok;
}

static void aout_drop(size_t idx, int wait_child) {
    if (idx >= g_naouts) return;
    aout_shutdown(&g_aouts[idx], wait_child);
    xfree(g_aouts[idx].name);
    g_aouts[idx] = g_aouts[--g_naouts];
}

/* 关闭所有输出：先关全部写端，再等所有管道子进程，避免大输出时互相等待。 */
static void awk_close_all_outputs(void) {
    for (size_t i = 0; i < g_naouts; i++) {
        aout *o = &g_aouts[i];
        if (o->h) {
            if (o->is_pipe) CloseHandle(o->h);
            else fs_close(o->h);
            o->h = NULL;
        }
    }
    for (size_t i = 0; i < g_naouts; i++) {
        if (g_aouts[i].proc) {
            WaitForSingleObject(g_aouts[i].proc, INFINITE);
            CloseHandle(g_aouts[i].proc);
            g_aouts[i].proc = NULL;
        }
    }
    for (size_t i = 0; i < g_naouts; i++) xfree(g_aouts[i].name);
    xfree(g_aouts);
    g_aouts = NULL;
    g_naouts = 0;
}

static void awk_close_all_inputs(void) {
    while (g_ninfiles > 0) ain_file_drop(g_ninfiles - 1);
    xfree(g_infiles);
    g_infiles = NULL;
    g_ninfiles = 0;
    while (g_ninpipes > 0) ain_pipe_close_at(g_ninpipes - 1, 1);
    xfree(g_inpipes);
    g_inpipes = NULL;
    g_ninpipes = 0;
    main_close_current();
}

/* close(expr)：同时能关输出文件/管道和 getline 输入文件/管道；无匹配返回 -1。 */
static int awk_close_name(const char *name) {
    int found = 0;
    size_t i = 0;
    while (i < g_naouts) {
        if (strcmp(g_aouts[i].name, name) == 0) {
            aout_drop(i, 1);
            found = 1;
        } else {
            i++;
        }
    }
    i = 0;
    while (i < g_ninfiles) {
        if (strcmp(g_infiles[i].name, name) == 0) {
            ain_file_drop(i);
            found = 1;
        } else {
            i++;
        }
    }
    i = 0;
    while (i < g_ninpipes) {
        if (strcmp(g_inpipes[i].name, name) == 0) {
            ain_pipe_close_at(i, 1);
            found = 1;
        } else {
            i++;
        }
    }
    return found ? 0 : -1;
}

static void awk_flush_output(const char *data, size_t len) {
    outn(data, len);
}

static char *parse_string_lit(const char **pp) {
    const char *p = *pp;
    if (*p != '"') return NULL;
    p++;
    strbuf b;
    sb_init(&b);
    while (*p && *p != '"') {
        if (*p == '\\' && p[1]) {
            p++;
            switch (*p) {
            case 'n': sb_addc(&b, '\n'); break;
            case 't': sb_addc(&b, '\t'); break;
            case 'r': sb_addc(&b, '\r'); break;
            case '\\': sb_addc(&b, '\\'); break;
            case '"': sb_addc(&b, '"'); break;
            default: sb_addc(&b, *p); break;
            }
            p++;
        } else {
            sb_addc(&b, *p++);
        }
    }
    if (*p == '"') p++;
    *pp = p;
    char *r = xstrdup(sb_cstr(&b));
    sb_free(&b);
    return r;
}

static char *parse_number_text(const char **pp) {
    const char *s = *pp;
    const char *p = s;
    if (*p == '+' || *p == '-') p++;
    while (isdigit((unsigned char)*p)) p++;
    if (*p == '.') {
        p++;
        while (isdigit((unsigned char)*p)) p++;
    }
    if (*p == 'e' || *p == 'E') {
        p++;
        if (*p == '+' || *p == '-') p++;
        while (isdigit((unsigned char)*p)) p++;
    }
    if (p == s) return NULL;
    char *r = xstrndup(s, (size_t)(p - s));
    *pp = p;
    return r;
}

static char *parse_regex_lit(const char **pp) {
    const char *p = *pp;
    if (*p != '/') return NULL;
    p++;
    strbuf b;
    sb_init(&b);
    int esc = 0;
    while (*p) {
        if (!esc && *p == '/') break;
        if (!esc && *p == '\\') {
            esc = 1;
            sb_addc(&b, *p++);
            continue;
        }
        sb_addc(&b, *p++);
        esc = 0;
    }
    if (*p != '/') {
        sb_free(&b);
        return NULL;
    }
    p++;
    *pp = p;
    char *r = xstrdup(sb_cstr(&b));
    sb_free(&b);
    return r;
}

static int regex_test(const char *pat, const char *text) {
    regex *re = re_compile(pat, 1, 0);
    if (!re) return 0;
    re_match m;
    int ok = re_search(re, text ? text : "", strlen(text ? text : ""), 0, &m, 1);
    re_free(re);
    return ok;
}

static char *field_text(int n) {
    if (n == 0) return xstrdup(g_record ? g_record : "");
    if (n < 0 || n > g_nf) return xstrdup("");
    return xstrdup(g_fields[n - 1] ? g_fields[n - 1] : "");
}

static aval field_value(int n) {
    char *s = field_text(n);
    aval v = aval_str(s);
    xfree(s);
    return v;
}

static int is_ident_start(int c) { return isalpha(c) || c == '_'; }
static int is_ident_char(int c) { return isalnum(c) || c == '_'; }

enum { ALV_NONE, ALV_VAR, ALV_ARRAY };
typedef struct {
    int kind;
    char *name;
    char *key;
} alval;

static void alval_free(alval *lv) {
    if (lv->name) xfree(lv->name);
    if (lv->key) xfree(lv->key);
    lv->name = lv->key = NULL;
    lv->kind = ALV_NONE;
}

static void alval_store(const alval *lv, aval v) {
    if (lv->kind == ALV_VAR) {
        awk_set_var(lv->name, v);
    } else if (lv->kind == ALV_ARRAY) {
        aval *slot = awk_array_slot(lv->name, lv->key, 1);
        aval_free(slot);
        *slot = v;
    } else {
        aval_free(&v);
    }
}

static aval aexpr(aparse *ps, int minprec);
static void split_record(const char *fs);

/* sub/gsub 的替换文本：& 表示整个匹配，\& 表示字面 &，\\ 表示反斜杠 */
static void awk_append_repl(strbuf *b, const char *rep, const char *src, re_match *m) {
    for (const char *p = rep; *p; p++) {
        if (*p == '&') {
            if (m->end > m->start) sb_add(b, src + m->start, (size_t)(m->end - m->start));
        } else if (*p == '\\' && p[1]) {
            p++;
            if (*p == '&' || *p == '\\') sb_addc(b, *p);
            else { sb_addc(b, '\\'); sb_addc(b, *p); }
        } else {
            sb_addc(b, *p);
        }
    }
}

static int awk_substitute(const char *pat, const char *rep, char **target, int global) {
    regex *re = re_compile(pat ? pat : "", 1, 0);
    if (!re) return 0;
    const char *src = *target ? *target : "";
    size_t len = strlen(src), pos = 0;
    strbuf out;
    sb_init(&out);
    int n = 0;
    re_match m;
    while (pos <= len && re_search(re, src, len, pos, &m, 1)) {
        if (m.start < (int)pos) break;
        sb_add(&out, src + pos, (size_t)(m.start - (int)pos));
        n++;
        awk_append_repl(&out, rep ? rep : "", src, &m);
        if (m.end == m.start) {
            if (pos < len) sb_addc(&out, src[pos]);
            pos++;
        } else {
            pos = (size_t)m.end;
        }
        if (!global) break;
    }
    if (n > 0) {
        sb_add(&out, src + pos, len - pos);
        xfree(*target);
        *target = xstrdup(sb_cstr(&out));
    }
    sb_free(&out);
    re_free(re);
    return n;
}

static int awk_array_delete(const char *name, const char *key) {
    aarray *a = awk_array(name, 0);
    if (!a) return 0;
    if (!key) {
        for (size_t i = 0; i < a->count; i++) {
            xfree(a->items[i].key);
            aval_free(&a->items[i].v);
        }
        a->count = 0;
        return 1;
    }
    for (size_t i = 0; i < a->count; i++) {
        if (strcmp(a->items[i].key, key) == 0) {
            xfree(a->items[i].key);
            aval_free(&a->items[i].v);
            a->items[i] = a->items[a->count - 1];
            a->count--;
            return 1;
        }
    }
    return 0;
}

static void awk_split_store(const char *arrname, int idx, const char *s, size_t len) {
    char key[32];
    snprintf(key, sizeof(key), "%d", idx);
    aval *slot = awk_array_slot(arrname, key, 1);
    if (!slot) return;
    aval_free(slot);
    char *tok = xstrndup(s, len);
    *slot = aval_str(tok);
    xfree(tok);
}

/* split(str, arr, sep)：按 sep（默认 FS）切分字符串写入数组，返回字段数。 */
static int awk_split_into(const char *src, const char *fs, const char *arrname) {
    if (!src || !*src) return 0;
    int n = 0;
    if (!fs || !*fs || strcmp(fs, " ") == 0) {
        const char *p = src;
        while (*p) {
            while (*p && isspace((unsigned char)*p)) p++;
            if (!*p) break;
            const char *st = p;
            while (*p && !isspace((unsigned char)*p)) p++;
            awk_split_store(arrname, ++n, st, (size_t)(p - st));
        }
        return n;
    }
    if (strlen(fs) > 1) {
        regex *re = re_compile(fs, 1, 0);
        if (re) {
            size_t len = strlen(src), pos = 0;
            re_match m;
            while (pos <= len && re_search(re, src, len, pos, &m, 1)) {
                if (m.start < (int)pos) break;
                awk_split_store(arrname, ++n, src + pos, (size_t)(m.start - (int)pos));
                if (m.end == m.start) {
                    if (pos < len) pos++;
                    else break;
                } else {
                    pos = (size_t)m.end;
                }
            }
            if (pos <= len) awk_split_store(arrname, ++n, src + pos, len - pos);
            re_free(re);
            return n;
        }
    }
    char sep = fs[0];
    const char *st = src;
    for (const char *p = src;; p++) {
        if (*p == sep || !*p) {
            awk_split_store(arrname, ++n, st, (size_t)(p - st));
            if (!*p) break;
            st = p + 1;
        }
    }
    return n;
}

/* getline 的可选左值：变量名或数组元素 name[keytext]（key 延后到求值时再算）。 */
static void getline_parse_target(aparse *ps, char **var_out, char **key_out) {
    *var_out = NULL;
    *key_out = NULL;
    askip(ps);
    if (!is_ident_start((unsigned char)*ps->p)) return;
    const char *st = ps->p;
    while (is_ident_char((unsigned char)*ps->p)) ps->p++;
    *var_out = xstrndup(st, (size_t)(ps->p - st));
    askip(ps);
    if (*ps->p == '[') {
        ps->p++;
        const char *ks = ps->p;
        int depth = 1, quote = 0;
        for (; *ps->p; ps->p++) {
            if (quote) {
                if (*ps->p == '\\' && ps->p[1]) ps->p++;
                else if (*ps->p == '"') quote = 0;
                continue;
            }
            if (*ps->p == '"') quote = 1;
            else if (*ps->p == '[') depth++;
            else if (*ps->p == ']' && --depth == 0) break;
        }
        *key_out = trim_dup(ks, (size_t)(ps->p - ks));
        if (*ps->p == ']') ps->p++;
    }
}

/* 把 getline 读到的行写入目标：无左值则替换 $0 并重切字段，有左值则只写变量/数组元素。 */
static void getline_assign(const char *var, const char *key, const char *line) {
    if (!var) {
        xfree(g_record);
        g_record = xstrdup(line ? line : "");
        split_record(awk_get_var_text("FS"));
    } else {
        lvalue_set(var, key, aval_str(line ? line : ""));
    }
}

static aval getline_from_main(aparse *ps) {
    char *var = NULL, *key = NULL;
    getline_parse_target(ps, &var, &key);
    strbuf line;
    sb_init(&line);
    int rr = main_read_line(&line);
    if (rr == 1) {
        g_nr++;
        g_fnr++;
        getline_assign(var, key, sb_cstr(&line));
    } else if (rr < 0) {
        g_fatal = 1;
        g_exit_code = 2;
        awk_set_errno_var();
    }
    sb_free(&line);
    xfree(var);
    xfree(key);
    return aval_num(rr < 0 ? -1 : rr);
}

/* getline 读取当前动作执行的流：无目标读主输入或 < file，也供 cmd | getline 使用。 */
static aval awk_getline_primary(aparse *ps) {
    askip(ps);
    if (*ps->p == '<' && ps->p[1] != '=') {
        char *var = NULL, *key = NULL;
        /* 行首是 < 时没有左值；先读文件再看有无左值会混淆，因此这里先解析目标：
           getline var < file 在 a_primary 的 ident 分支中由这个函数统一处理。 */
        ps->p++;
        aval fv = aexpr(ps, 4);
        char *file = aval_to_str(&fv);
        aval_free(&fv);
        strbuf line;
        sb_init(&line);
        int rr = awk_read_file_line(file, &line);
        if (rr == 1) getline_assign(var, key, sb_cstr(&line));
        else if (rr < 0) awk_set_errno_var();
        sb_free(&line);
        xfree(var);
        xfree(key);
        xfree(file);
        return aval_num(rr < 0 ? -1 : rr);
    }
    /* getline var < file：先看可选左值，再判断是否跟 < 文件重定向。 */
    const char *save = ps->p;
    char *var = NULL, *key = NULL;
    getline_parse_target(ps, &var, &key);
    askip(ps);
    if (*ps->p == '<' && ps->p[1] != '=') {
        ps->p++;
        aval fv = aexpr(ps, 4);
        char *file = aval_to_str(&fv);
        aval_free(&fv);
        strbuf line;
        sb_init(&line);
        int rr = awk_read_file_line(file, &line);
        if (rr == 1) getline_assign(var, key, sb_cstr(&line));
        else if (rr < 0) awk_set_errno_var();
        sb_free(&line);
        xfree(var);
        xfree(key);
        xfree(file);
        return aval_num(rr < 0 ? -1 : rr);
    }
    /* 没有 < 文件：target 已消费，按主输入读取；若无目标则恢复指针以便 main 读取。 */
    (void)save;
    if (var) {
        strbuf line;
        sb_init(&line);
        int rr = main_read_line(&line);
        if (rr == 1) {
            g_nr++;
            g_fnr++;
            getline_assign(var, key, sb_cstr(&line));
        } else if (rr < 0) {
            g_fatal = 1;
            g_exit_code = 2;
            awk_set_errno_var();
        }
        sb_free(&line);
        xfree(var);
        xfree(key);
        return aval_num(rr < 0 ? -1 : rr);
    }
    xfree(key);
    return getline_from_main(ps);
}

/* cmd | getline [var]，ps 指向 getline 关键字之后。 */
static aval awk_getline_from_cmd(const char *cmd, aparse *ps) {
    char *var = NULL, *key = NULL;
    getline_parse_target(ps, &var, &key);
    strbuf line;
    sb_init(&line);
    int st = 0;
    int rr = awk_read_pipe_line(cmd, &line, &st);
    if (rr == 1) getline_assign(var, key, sb_cstr(&line));
    else if (rr < 0) awk_set_errno_var();
    sb_free(&line);
    xfree(var);
    xfree(key);
    return aval_num(rr < 0 ? -1 : rr);
}

/* Parse a regex literal /re/ or an arbitrary string expression as a pattern. */
static char *awk_pattern_arg(aparse *ps) {
    askip(ps);
    if (*ps->p == '/') return parse_regex_lit(&ps->p);
    aval pv = aexpr(ps, 0);
    char *s = aval_to_str(&pv);
    aval_free(&pv);
    return s;
}

static aval call_builtin(const char *name, aparse *ps) {
    if (!atake(ps, "(")) return aval_num(0);
    if (strcmp(name, "close") == 0) {
        aval a = aexpr(ps, 0);
        char *s = aval_to_str(&a);
        aval_free(&a);
        atake(ps, ")");
        int r = awk_close_name(s);
        xfree(s);
        return aval_num(r);
    }
    if (strcmp(name, "system") == 0) {
        aval a = aexpr(ps, 0);
        char *s = aval_to_str(&a);
        aval_free(&a);
        atake(ps, ")");
        int st = awk_system_cmd(s);
        xfree(s);
        return aval_num(st);
    }
    if (strcmp(name, "sprintf") == 0) {
        aval fv = aexpr(ps, 0);
        char *fmt = aval_to_str(&fv);
        aval_free(&fv);
        size_t cap = 4, n = 0;
        aval *vals = (aval *)xmalloc(cap * sizeof(aval));
        while (!g_syntax_error && atake(ps, ",")) {
            askip(ps);
            if (*ps->p == ')' || *ps->p == ',' || !*ps->p) {
                g_syntax_error = 1;
                break;
            }
            aval v = aexpr(ps, 0);
            if (g_syntax_error) {
                aval_free(&v);
                break;
            }
            if (n == cap) {
                cap *= 2;
                vals = (aval *)xrealloc(vals, cap * sizeof(aval));
            }
            vals[n++] = v;
        }
        askip(ps);
        atake(ps, ")");
        strbuf b;
        sb_init(&b);
        if (!g_syntax_error) awk_format_printf(fmt, vals, n, &b);
        for (size_t i = 0; i < n; i++) aval_free(&vals[i]);
        xfree(vals);
        xfree(fmt);
        char *out = xstrdup(sb_cstr(&b));
        sb_free(&b);
        aval r = aval_str(out);
        xfree(out);
        return r;
    }
    if (strcmp(name, "match") == 0) {
        aval sv = aexpr(ps, 0);
        char *str = aval_to_str(&sv);
        aval_free(&sv);
        atake(ps, ",");
        char *pat = awk_pattern_arg(ps);
        char *arrname = NULL;
        if (atake(ps, ",")) {
            askip(ps);
            if (!is_ident_start((unsigned char)*ps->p)) {
                g_syntax_error = 1;
            } else {
                const char *st = ps->p;
                while (is_ident_char((unsigned char)*ps->p)) ps->p++;
                arrname = xstrndup(st, (size_t)(ps->p - st));
            }
        }
        askip(ps);
        atake(ps, ")");
        int pos = 0, len = -1, matched = 0;
        re_match spans[10];
        memset(spans, 0, sizeof(spans));
        regex *re = g_syntax_error ? NULL : re_compile(pat ? pat : "", 1, 0);
        if (re) {
            if (re_search(re, str, strlen(str), 0, spans, 10)) {
                matched = 1;
                pos = spans[0].start + 1;
                len = spans[0].end - spans[0].start;
            }
            re_free(re);
        }
        if (arrname) {
            awk_array(arrname, 1);
            awk_array_delete(arrname, NULL);
            if (matched && !g_syntax_error) {
                size_t slen = strlen(str);
                int ng = 9; /* 正则引擎最多记录 9 个捕获组 */
                for (int i = 0; i <= ng; i++) {
                    if (i > 0 && spans[i].start == 0 && spans[i].end == 0) continue;
                    int gs = spans[i].start, ge = spans[i].end;
                    if (gs < 0 || ge < gs || (size_t)ge > slen) continue;
                    char key[32];
                    snprintf(key, sizeof(key), "%d", i);
                    char *sub = xstrndup(str + gs, (size_t)(ge - gs));
                    char *ktext = awk_index_key(i, NULL);
                    aval *slot = awk_array_slot(arrname, ktext, 1);
                    xfree(ktext);
                    aval_free(slot);
                    *slot = aval_str(sub);
                    xfree(sub);
                    /* gawk 5.x 扩展：arr[i,"start"] 为 1 起偏移，arr[i,"length"] 为长度。 */
                    char *kstart = awk_index_key(i, "start");
                    slot = awk_array_slot(arrname, kstart, 1);
                    xfree(kstart);
                    aval_free(slot);
                    *slot = aval_num(gs + 1);
                    char *klen = awk_index_key(i, "length");
                    slot = awk_array_slot(arrname, klen, 1);
                    xfree(klen);
                    aval_free(slot);
                    *slot = aval_num(ge - gs);
                }
            }
            xfree(arrname);
        }
        xfree(str);
        xfree(pat);
        if (g_syntax_error) return aval_num(0);
        awk_set_var("RSTART", aval_num(pos));
        awk_set_var("RLENGTH", aval_num(len));
        return aval_num(pos);
    }
    if (strcmp(name, "rand") == 0) {
        atake(ps, ")");
        return aval_num(awk_rand_next());
    }
    if (strcmp(name, "srand") == 0) {
        double old = g_rand_prev_seed;
        askip(ps);
        unsigned long long seed;
        long long signed_seed;
        if (atake(ps, ")")) {
            signed_seed = (long long)time(NULL);
            seed = (unsigned long long)signed_seed;
        } else {
            aval v = aexpr(ps, 0);
            signed_seed = (long long)aval_to_num(&v);
            seed = (unsigned long long)signed_seed;
            aval_free(&v);
            askip(ps);
            atake(ps, ")");
        }
        g_rand_prev_seed = (double)signed_seed;
        g_rand_state = seed ? seed : 1;
        return aval_num(old);
    }
    if (strcmp(name, "length") == 0) {
        if (atake(ps, ")")) return aval_num((double)strlen(g_record ? g_record : ""));
        /* length(数组)：awk 返回数组元素个数 */
        const char *save = ps->p;
        askip(ps);
        if (is_ident_start((unsigned char)*ps->p)) {
            const char *st = ps->p;
            while (is_ident_char((unsigned char)*ps->p)) ps->p++;
            char *an = xstrndup(st, (size_t)(ps->p - st));
            askip(ps);
            if (atake(ps, ")")) {
                aarray *arr = awk_array(an, 0);
                if (arr) {
                    size_t cnt = arr->count;
                    xfree(an);
                    return aval_num((double)cnt);
                }
            }
            xfree(an);
            ps->p = save;
        } else {
            ps->p = save;
        }
        aval a = aexpr(ps, 0);
        char *s = aval_to_str(&a);
        double n = (double)strlen(s);
        xfree(s);
        aval_free(&a);
        atake(ps, ")");
        return aval_num(n);
    }
    if (strcmp(name, "sub") == 0 || strcmp(name, "gsub") == 0) {
        int global = name[0] == 'g';
        askip(ps);
        char *pat;
        if (*ps->p == '/') {
            pat = parse_regex_lit(&ps->p);
        } else {
            aval pv = aexpr(ps, 0);
            pat = aval_to_str(&pv);
            aval_free(&pv);
        }
        atake(ps, ",");
        aval rv = aexpr(ps, 0);
        char *rep = aval_to_str(&rv);
        aval_free(&rv);
        alval lv;
        lv.kind = ALV_NONE;
        lv.name = lv.key = NULL;
        int use_record = 1;
        if (atake(ps, ",")) {
            askip(ps);
            if (*ps->p != ')') {
                use_record = 0;
                if (is_ident_start((unsigned char)*ps->p)) {
                    const char *st = ps->p;
                    while (is_ident_char((unsigned char)*ps->p)) ps->p++;
                    lv.name = xstrndup(st, (size_t)(ps->p - st));
                    askip(ps);
                    if (atake(ps, "[")) {
                        aval kv = aexpr(ps, 0);
                        lv.key = aval_to_str(&kv);
                        aval_free(&kv);
                        atake(ps, "]");
                        lv.kind = ALV_ARRAY;
                    } else {
                        lv.kind = ALV_VAR;
                    }
                }
            }
        }
        atake(ps, ")");
        int n = 0;
        if (use_record) {
            char *cur = xstrdup(g_record ? g_record : "");
            n = awk_substitute(pat, rep, &cur, global);
            if (n > 0) {
                xfree(g_record);
                g_record = cur;
                split_record(awk_get_var_text("FS"));
                /* split_record 在上面声明之前，这里用前置声明避免顺序问题 */
            } else {
                xfree(cur);
            }
        } else if (lv.kind == ALV_VAR) {
            aval cv = awk_get_var(lv.name);
            char *cur = aval_to_str(&cv);
            aval_free(&cv);
            n = awk_substitute(pat, rep, &cur, global);
            if (n > 0) awk_set_var(lv.name, aval_str(cur));
            xfree(cur);
        } else if (lv.kind == ALV_ARRAY) {
            aval *slotp = awk_array_slot(lv.name, lv.key, 1);
            aval cv = slotp ? aval_copy(slotp) : aval_str("");
            char *cur = aval_to_str(&cv);
            aval_free(&cv);
            n = awk_substitute(pat, rep, &cur, global);
            if (n > 0) {
                aval *slot = awk_array_slot(lv.name, lv.key, 1);
                aval_free(slot);
                *slot = aval_str(cur);
            }
            xfree(cur);
        }
        alval_free(&lv);
        xfree(pat);
        xfree(rep);
        return aval_num(n);
    }
    if (strcmp(name, "split") == 0) {
        aval sv = aexpr(ps, 0);
        atake(ps, ",");
        askip(ps);
        const char *st = ps->p;
        if (is_ident_start((unsigned char)*ps->p))
            while (is_ident_char((unsigned char)*ps->p)) ps->p++;
        char *an = xstrndup(st, (size_t)(ps->p - st));
        askip(ps);
        char *sep = NULL;
        if (atake(ps, ",")) {
            aval sp = aexpr(ps, 0);
            sep = aval_to_str(&sp);
            aval_free(&sp);
        }
        askip(ps);
        atake(ps, ")");
        int n = 0;
        if (*an) {
            awk_array_delete(an, NULL);
            char *ss = aval_to_str(&sv);
            const char *use_sep = sep ? sep : awk_get_var_text("FS");
            n = awk_split_into(ss, use_sep, an);
            xfree(ss);
        }
        xfree(sep);
        xfree(an);
        aval_free(&sv);
        return aval_num(n);
    }
    if (strcmp(name, "substr") == 0) {
        aval s = aexpr(ps, 0);
        atake(ps, ",");
        aval start = aexpr(ps, 0);
        long from = (long)aval_to_num(&start);
        long len = -1;
        if (atake(ps, ",")) {
            aval l = aexpr(ps, 0);
            len = (long)aval_to_num(&l);
            aval_free(&l);
        }
        char *str = aval_to_str(&s);
        long n = (long)strlen(str);
        if (from < 1) from = 1;
        if (from > n) from = n + 1;
        long avail = n - from + 1;
        if (len < 0 || len > avail) len = avail;
        char *r = xstrndup(str + from - 1, (size_t)(len > 0 ? len : 0));
        aval outv = aval_str(r);
        xfree(r);
        xfree(str);
        aval_free(&s);
        aval_free(&start);
        atake(ps, ")");
        return outv;
    }
    if (strcmp(name, "index") == 0) {
        aval s = aexpr(ps, 0);
        atake(ps, ",");
        aval t = aexpr(ps, 0);
        char *ss = aval_to_str(&s), *tt = aval_to_str(&t);
        char *at = strstr(ss, tt);
        double pos = at ? (double)(at - ss + 1) : 0.0;
        xfree(ss);
        xfree(tt);
        aval_free(&s);
        aval_free(&t);
        atake(ps, ")");
        return aval_num(pos);
    }
    if (strcmp(name, "toupper") == 0 || strcmp(name, "tolower") == 0) {
        aval s = aexpr(ps, 0);
        char *str = aval_to_str(&s);
        for (char *q = str; *q; q++)
            *q = (char)(name[2] == 'u' ? toupper((unsigned char)*q) : tolower((unsigned char)*q));
        aval r = aval_str(str);
        xfree(str);
        aval_free(&s);
        atake(ps, ")");
        return r;
    }
    if (strcmp(name, "int") == 0) {
        aval s = aexpr(ps, 0);
        double d = aval_to_num(&s);
        aval_free(&s);
        atake(ps, ")");
        return aval_num((double)(long long)d);
    }
    if (strcmp(name, "atan2") == 0) {
        aval yv = aexpr(ps, 0);
        atake(ps, ",");
        aval xv = aexpr(ps, 0);
        double dv = atan2(aval_to_num(&yv), aval_to_num(&xv));
        aval_free(&yv);
        aval_free(&xv);
        askip(ps);
        atake(ps, ")");
        return aval_num(dv);
    }
    if (strcmp(name, "sqrt") == 0 || strcmp(name, "exp") == 0 || strcmp(name, "log") == 0 ||
        strcmp(name, "sin") == 0 || strcmp(name, "cos") == 0) {
        aval s = aexpr(ps, 0);
        double d = aval_to_num(&s);
        aval_free(&s);
        atake(ps, ")");
        if (strcmp(name, "sqrt") == 0) return aval_num(sqrt(d));
        if (strcmp(name, "exp") == 0) return aval_num(exp(d));
        if (strcmp(name, "log") == 0) return aval_num(log(d));
        if (strcmp(name, "sin") == 0) return aval_num(sin(d));
        return aval_num(cos(d));
    }
    /* 未知函数：吞掉参数，返回 0，避免整条命令崩掉 */
    int depth = 1;
    while (*ps->p && depth) {
        if (*ps->p == '(') depth++;
        else if (*ps->p == ')') depth--;
        ps->p++;
    }
    return aval_num(0);
}

/* 解析 primary，同时记录它是否是变量/数组元素左值，供 ++/-- 使用 */
static aval a_primary(aparse *ps, alval *lv) {
    lv->kind = ALV_NONE;
    lv->name = lv->key = NULL;
    askip(ps);
    if (atake(ps, "(")) {
        aval v = aexpr(ps, 0);
        askip(ps);
        if (*ps->p == ',') {
            /* 经典 awk 多维键：`(i,j) in arr` 里的括号列表用 SUBSEP 拼接。 */
            strbuf kb;
            sb_init(&kb);
            int cnt = 0;
            char *ks = aval_to_str(&v);
            aval_free(&v);
            awk_key_add(&kb, &cnt, ks);
            xfree(ks);
            while (atake(ps, ",")) {
                aval nv = aexpr(ps, 0);
                char *ns = aval_to_str(&nv);
                aval_free(&nv);
                awk_key_add(&kb, &cnt, ns);
                xfree(ns);
            }
            v = aval_str(sb_cstr(&kb));
            sb_free(&kb);
        }
        atake(ps, ")");
        return v;
    }
    if (*ps->p == '"') {
        char *s = parse_string_lit(&ps->p);
        aval v = aval_str(s ? s : "");
        xfree(s);
        return v;
    }
    if (*ps->p == '$') {
        ps->p++;
        aval idx = aexpr(ps, 8);
        int n = (int)aval_to_num(&idx);
        aval_free(&idx);
        return field_value(n);
    }
    if (*ps->p == '/') {
        char *pat = parse_regex_lit(&ps->p);
        aval v = aval_num(pat && regex_test(pat, g_record ? g_record : "") ? 1 : 0);
        xfree(pat);
        return v;
    }
    if (isdigit((unsigned char)*ps->p)) {
        char *num = parse_number_text(&ps->p);
        aval v = aval_num(num ? strtod(num, NULL) : 0);
        xfree(num);
        return v;
    }
    if (is_ident_start((unsigned char)*ps->p)) {
        const char *s = ps->p;
        while (is_ident_char((unsigned char)*ps->p)) ps->p++;
        char *name = xstrndup(s, (size_t)(ps->p - s));
        if (strcmp(name, "getline") == 0) {
            xfree(name);
            return awk_getline_primary(ps);
        }
        askip(ps);
        aval v;
        if (*ps->p == '(') {
            /* 先查内建函数再查用户函数，内建名保持原有语义。 */
            afunc *uf = NULL;
            for (size_t fi = 0; fi < g_nfuncs; fi++)
                if (strcmp(g_funcs[fi].name, name) == 0) {
                    uf = &g_funcs[fi];
                    break;
                }
            int is_builtin = strcmp(name, "length") == 0 || strcmp(name, "substr") == 0 ||
                             strcmp(name, "index") == 0 || strcmp(name, "split") == 0 ||
                             strcmp(name, "sub") == 0 || strcmp(name, "gsub") == 0 ||
                             strcmp(name, "toupper") == 0 || strcmp(name, "tolower") == 0 ||
                             strcmp(name, "int") == 0 || strcmp(name, "sqrt") == 0 ||
                             strcmp(name, "exp") == 0 || strcmp(name, "log") == 0 ||
                             strcmp(name, "sin") == 0 || strcmp(name, "cos") == 0 ||
                             strcmp(name, "atan2") == 0 || strcmp(name, "sprintf") == 0 ||
                             strcmp(name, "match") == 0 || strcmp(name, "rand") == 0 ||
                             strcmp(name, "srand") == 0 ||
                             strcmp(name, "close") == 0 || strcmp(name, "system") == 0;
            if (uf && !is_builtin) v = call_user_func(uf, ps);
            else v = call_builtin(name, ps);
        } else if (*ps->p == '[') {
            ps->p++;
            strbuf kb;
            sb_init(&kb);
            int cnt = 0;
            for (;;) {
                aval keyv = aexpr(ps, 0);
                char *ks = aval_to_str(&keyv);
                aval_free(&keyv);
                awk_key_add(&kb, &cnt, ks);
                xfree(ks);
                askip(ps);
                if (atake(ps, ",")) continue;
                break;
            }
            atake(ps, "]");
            char *key = xstrdup(sb_cstr(&kb));
            sb_free(&kb);
            /* 与 gawk 一致：读取不存在的数组元素会创建空元素，之后 `in`/length 可见。 */
            aval *slot = awk_array_slot(name, key, 1);
            v = slot ? aval_copy(slot) : aval_str("");
            lv->kind = ALV_ARRAY;
            lv->name = name; /* 转移所有权 */
            lv->key = key;
            name = NULL;
        } else {
            v = awk_get_var(name);
            lv->kind = ALV_VAR;
            lv->name = name; /* 转移所有权 */
            name = NULL;
        }
        xfree(name);
        return v;
    }
    if (*ps->p && *ps->p != ')' && *ps->p != ']' && *ps->p != '}' && *ps->p != ';' &&
        *ps->p != '\n' && *ps->p != ',' && *ps->p != ':') {
        /* 未识别字符（如反斜杠）：标记语法错误并至少前进一字节，绝不让解析器原地打转 */
        g_syntax_error = 1;
        ps->p++;
    }
    return aval_num(0);
}

static aval aexpr(aparse *ps, int minprec) {
    askip(ps);
    aval left;
    int pre_inc = 0, pre_dec = 0;
    if (ps->p[0] == '+' && ps->p[1] == '+') {
        pre_inc = 1;
        ps->p += 2;
    } else if (ps->p[0] == '-' && ps->p[1] == '-' && ps->p[2] != '-') {
        pre_dec = 1;
        ps->p += 2;
    }
    if (pre_inc || pre_dec) {
        alval lv;
        aval old = a_primary(ps, &lv);
        double nv = aval_to_num(&old) + (pre_inc ? 1 : -1);
        aval_free(&old);
        alval_store(&lv, aval_num(nv));
        alval_free(&lv);
        left = aval_num(nv);
    } else if (atake(ps, "!")) {
        aval a = aexpr(ps, 8);
        left = aval_num(!aval_truth(&a));
        aval_free(&a);
    } else if (atake(ps, "-")) {
        aval a = aexpr(ps, 8);
        left = aval_num(-aval_to_num(&a));
        aval_free(&a);
    } else if (atake(ps, "+")) {
        left = aexpr(ps, 8);
    } else {
        alval lv;
        left = a_primary(ps, &lv);
        askip(ps);
        if (lv.kind != ALV_NONE && ps->p[0] == '+' && ps->p[1] == '+') {
            ps->p += 2;
            double old = aval_to_num(&left);
            alval_store(&lv, aval_num(old + 1));
            aval_free(&left);
            left = aval_num(old);
        } else if (lv.kind != ALV_NONE && ps->p[0] == '-' && ps->p[1] == '-' &&
                   ps->p[2] != '-') {
            ps->p += 2;
            double old = aval_to_num(&left);
            alval_store(&lv, aval_num(old - 1));
            aval_free(&left);
            left = aval_num(old);
        }
        alval_free(&lv);
    }

    for (;;) {
        if (g_syntax_error) break;
        askip(ps);
        if (*ps->p == '?' && minprec == 0) {
            ps->p++;
            aval tv = aexpr(ps, 0);
            atake(ps, ":");
            aval fv = aexpr(ps, 0);
            int cond = aval_truth(&left);
            aval res = cond ? tv : fv;
            if (cond) aval_free(&fv);
            else aval_free(&tv);
            aval_free(&left);
            left = res;
            continue;
        }
        /* `expr in array`：检查关联数组是否存在该键 */
        askip(ps);
        if (minprec <= 3 && strncmp(ps->p, "in", 2) == 0 && !is_ident_char((unsigned char)ps->p[2])) {
            ps->p += 2;
            askip(ps);
            const char *as = ps->p;
            if (is_ident_start((unsigned char)*ps->p)) {
                while (is_ident_char((unsigned char)*ps->p)) ps->p++;
                char *an = xstrndup(as, (size_t)(ps->p - as));
                char *key = aval_to_str(&left);
                int exists = awk_array_slot(an, key, 0) != NULL;
                xfree(an);
                xfree(key);
                aval_free(&left);
                left = aval_num(exists);
            }
            continue;
        }
        const char *save = ps->p;
        /* cmd | getline [var]：管道把左侧表达式的字符串当命令执行。 */
        if (*ps->p == '|' && ps->p[1] != '|') {
            const char *bar = ps->p;
            ps->p++;
            askip(ps);
            if (strncmp(ps->p, "getline", 7) == 0 &&
                !is_ident_char((unsigned char)ps->p[7])) {
                char *cmd = aval_to_str(&left);
                aval_free(&left);
                ps->p += 7;
                left = awk_getline_from_cmd(cmd, ps);
                xfree(cmd);
                continue;
            }
            ps->p = bar;
            break;
        }
        int op = 0;
        if (atake(ps, "||")) op = 1;
        else if (atake(ps, "&&")) op = 2;
        else if (atake(ps, "!~")) op = 3;
        else if (atake(ps, "==")) op = 4;
        else if (atake(ps, "!=")) op = 5;
        else if (atake(ps, ">=")) op = 6;
        else if (atake(ps, "<=")) op = 7;
        else if (atake(ps, "~")) op = 8;
        else if (atake(ps, ">")) op = 9;
        else if (atake(ps, "<")) op = 10;
        else if (atake(ps, "+")) op = 11;
        else if (atake(ps, "-")) op = 12;
        else if (atake(ps, "*")) op = 13;
        else if (atake(ps, "/")) op = 14;
        else if (atake(ps, "%")) op = 15;
        else if (*ps->p == '?' || *ps->p == ':' || *ps->p == ')' || *ps->p == ',' ||
                 *ps->p == ']' || *ps->p == '}' || *ps->p == ';' || *ps->p == 0 ||
                 *ps->p == '\n') {
            break;
        } else {
            /* 相邻的两个 primary 是 awk 的字符串连接，优先级低于 +、高于比较 */
            op = 16;
            ps->p = save;
        }

        int prec;
        switch (op) {
        case 1: prec = 1; break;
        case 2: prec = 2; break;
        case 3: case 4: case 5: case 6: case 7: case 8: case 9: case 10: prec = 3; break;
        case 11: case 12: prec = 5; break;
        case 13: case 14: case 15: prec = 6; break;
        default: prec = 4; break; /* concat */
        }
        if (prec < minprec) {
            ps->p = save;
            break;
        }

        /* `left ~ /re/`：正则字面量直接匹配左值，不能先把它当 `$0` 求成 0/1 */
        if ((op == 3 || op == 8) && (askip(ps), *ps->p == '/')) {
            char *pat = parse_regex_lit(&ps->p);
            char *txt = aval_to_str(&left);
            int hit = regex_test(pat ? pat : "", txt);
            xfree(pat);
            xfree(txt);
            aval_free(&left);
            left = aval_num(op == 3 ? !hit : hit);
            continue;
        }

        aval right;
        if (op == 16) {
            right = aexpr(ps, 7);
        } else {
            right = aexpr(ps, prec + 1);
        }
        aval res;
        double ln = aval_to_num(&left), rn = aval_to_num(&right);
        switch (op) {
        case 1: res = aval_num(aval_truth(&left) || aval_truth(&right)); break;
        case 2: res = aval_num(aval_truth(&left) && aval_truth(&right)); break;
        case 3: case 8: {
            char *pat = aval_to_str(&right);
            char *txt = aval_to_str(&left);
            int hit = regex_test(pat, txt);
            res = aval_num(op == 3 ? !hit : hit);
            xfree(pat);
            xfree(txt);
            break;
        }
        case 4: case 5: case 6: case 7: case 9: case 10: {
            int both_num = aval_is_numeric(&left) && aval_is_numeric(&right);
            int cmp;
            if (both_num) cmp = (ln < rn) ? -1 : (ln > rn ? 1 : 0);
            else {
                char *ls = aval_to_str(&left), *rs = aval_to_str(&right);
                cmp = strcmp(ls, rs);
                xfree(ls);
                xfree(rs);
            }
            int ok = 0;
            if (op == 4) ok = cmp == 0;
            else if (op == 5) ok = cmp != 0;
            else if (op == 6) ok = cmp >= 0;
            else if (op == 7) ok = cmp <= 0;
            else if (op == 9) ok = cmp > 0;
            else ok = cmp < 0;
            res = aval_num(ok);
            break;
        }
        case 11: res = aval_num(ln + rn); break;
        case 12: res = aval_num(ln - rn); break;
        case 13: res = aval_num(ln * rn); break;
        case 14: res = aval_num(rn == 0 ? 0 : ln / rn); break;
        case 15: res = aval_num(rn == 0 ? 0 : fmod(ln, rn)); break;
        default: { /* concat */
            char *ls = aval_to_str(&left), *rs = aval_to_str(&right);
            strbuf b;
            sb_init(&b);
            sb_adds(&b, ls);
            sb_adds(&b, rs);
            res = aval_str(sb_cstr(&b));
            sb_free(&b);
            xfree(ls);
            xfree(rs);
            break;
        }
        }
        aval_free(&left);
        aval_free(&right);
        left = res;
    }
    return left;
}

/* --------------------------------------------------------------- actions */

static char *trim_dup(const char *s, size_t n) {
    while (n && isspace((unsigned char)*s)) {
        s++;
        n--;
    }
    while (n && isspace((unsigned char)s[n - 1])) n--;
    return xstrndup(s, n);
}

static const char *find_top(const char *s, char want) {
    int depth = 0;
    int quote = 0;
    for (const char *p = s; *p; p++) {
        if (quote) {
            if (*p == '\\' && p[1]) p++;
            else if (*p == '"') quote = 0;
            continue;
        }
        if (*p == '"') { quote = 1; continue; }
        if (*p == '(' || *p == '[' || *p == '{') depth++;
        else if (*p == ')' || *p == ']' || *p == '}') depth--;
        else if (depth == 0 && *p == want) return p;
    }
    return NULL;
}

static void aexec_stmt(const char *stmt);

static void aexec_block(const char *body) {
    const char *p = body;
    while (*p) {
        while (*p == ';' || *p == '\n' || *p == ' ' || *p == '\t') p++;
        if (!*p) break;
        const char *start = p;
        int depth = 0, quote = 0;
        for (; *p; p++) {
            if (quote) {
                if (*p == '\\' && p[1]) p++;
                else if (*p == '"') quote = 0;
                continue;
            }
            if (*p == '"') { quote = 1; continue; }
            if (*p == '(' || *p == '[' || *p == '{') {
                depth++;
            } else if (*p == ')' || *p == ']') {
                depth--;
            } else if (*p == '}') {
                depth--;
                /* 顶层块结束：若后面紧跟 else（中间允许分号/换行），仍属于同一条
                   if-else；否则在右花括号处切句，支持 `while(...){...} return x`
                   这种无分号的一行写法。 */
                if (depth == 0) {
                    const char *q = p + 1;
                    while (*q && (isspace((unsigned char)*q) || *q == ';')) q++;
                    int next_stmt = !*q || is_ident_start((unsigned char)*q) ||
                                    isdigit((unsigned char)*q) || *q == '$' || *q == '"';
                    if (next_stmt &&
                        !(strncmp(q, "else", 4) == 0 && !is_ident_char((unsigned char)q[4]))) {
                        p++;
                        break;
                    }
                }
            } else if (depth == 0 && (*p == ';' || *p == '\n')) {
                break;
            }
        }
        char *one = trim_dup(start, (size_t)(p - start));
        /* `if (...) print ...; else print ...` 的 else 与 then 之间用分号隔开，
           不能在这里把 else 拆成独立语句；把整条 if-else 作为一个单元交给
           aexec_stmt。 */
        if (strncmp(start, "if", 2) == 0 && !is_ident_char((unsigned char)start[2])) {
            const char *r = p;
            while (*r == ';' || isspace((unsigned char)*r)) r++;
            if (strncmp(r, "else", 4) == 0 && (!r[4] || isspace((unsigned char)r[4]) || r[4] == '{')) {
                const char *e = r + 4;
                while (*e && isspace((unsigned char)*e)) e++;
                if (*e == '{') {
                    int d = 1;
                    for (e++; *e && d; e++) {
                        if (*e == '{') d++;
                        else if (*e == '}') d--;
                    }
                } else {
                    while (*e && *e != ';' && *e != '\n') e++;
                }
                p = e;
                xfree(one);
                one = trim_dup(start, (size_t)(p - start));
            }
        }
        aexec_stmt(one);
        xfree(one);
        if (g_break || g_continue || g_next || g_nextfile || g_exit || g_return || g_fatal) return;
    }
}

static void aexec_single(const char *s) {
    const char *p = s;
    while (*p && isspace((unsigned char)*p)) p++;
    if (*p == '{') {
        const char *end = p + strlen(p);
        while (end > p && end[-1] != '}') end--;
        char *body = xstrndup(p + 1, (size_t)((end - 1) - (p + 1)));
        aexec_block(body);
        xfree(body);
    } else {
        aexec_stmt(p);
    }
}

static int split_args(const char *s, strvec *out) {
    int depth = 0, quote = 0;
    const char *start = s;
    for (const char *p = s;; p++) {
        if (*p) {
            if (quote) {
                if (*p == '\\' && p[1]) p++;
                else if (*p == '"') quote = 0;
                continue;
            }
            if (*p == '"') { quote = 1; continue; }
            if (*p == '(' || *p == '[' || *p == '{') depth++;
            else if (*p == ')' || *p == ']' || *p == '}') depth--;
            if (*p != ',' || depth != 0) continue;
        }
        char *one = trim_dup(start, (size_t)(p - start));
        if (*one) sv_push_own(out, one);
        else xfree(one);
        if (!*p) break;
        start = p + 1;
    }
    return (int)out->count;
}

static void awk_print_to(const char *args, int newline, strbuf *b) {
    strvec av;
    sv_init(&av);
    split_args(args, &av);
    const char *ofs = awk_get_var_text("OFS");
    if (av.count == 0) {
        sb_adds(b, g_record ? g_record : "");
        if (newline) sb_adds(b, awk_get_var_text("ORS"));
    } else {
        /* 先求值全部参数；任一参数语法错误则不输出半截行 */
        strvec vals;
        sv_init(&vals);
        for (size_t i = 0; i < av.count && !g_syntax_error; i++) {
            aparse ps = {av.items[i]};
            aval v = aexpr(&ps, 0);
            if (g_syntax_error) {
                aval_free(&v);
                break;
            }
            sv_push_own(&vals, aval_to_str(&v));
            aval_free(&v);
        }
        if (!g_syntax_error) {
            for (size_t i = 0; i < vals.count; i++) {
                if (i) sb_adds(b, ofs);
                sb_adds(b, vals.items[i]);
            }
            if (newline) sb_adds(b, awk_get_var_text("ORS"));
        }
        sv_free(&vals);
    }
    sv_free(&av);
}

/* ---- printf/sprintf shared formatting ---------------------------------- */
/* Growable formatting: ask vsnprintf for the required size instead of
   truncating into a fixed 512-byte stack buffer. */
static void awk_append_vprintf(strbuf *b, const char *fmt, ...) {
    va_list ap, copy;
    va_start(ap, fmt);
    va_copy(copy, ap);
    int need = vsnprintf(NULL, 0, fmt, copy);
    va_end(copy);
    if (need < 0) {
        va_end(ap);
        return;
    }
    char *tmp = (char *)xmalloc((size_t)need + 1);
    vsnprintf(tmp, (size_t)need + 1, fmt, ap);
    va_end(ap);
    sb_add(b, tmp, (size_t)need);
    xfree(tmp);
}

static void awk_format_printf(const char *fmt, const aval *args, size_t nargs, strbuf *b) {
    size_t argi = 0;
    for (const char *p = fmt; *p; p++) {
        if (*p != '%') {
            sb_addc(b, *p);
            continue;
        }
        if (p[1] == '%') {
            sb_addc(b, '%');
            p++;
            continue;
        }
        const char *spec = p;
        p++;
        char flags[16];
        size_t fn = 0;
        while (*p && strchr("-+ #0", *p)) {
            if (fn + 1 < sizeof(flags)) flags[fn++] = *p;
            p++;
        }
        flags[fn] = 0;
        char width[40] = "";
        int width_star = 0;
        if (*p == '*') {
            width_star = 1;
            p++;
        } else {
            size_t wn = 0;
            while (*p && isdigit((unsigned char)*p)) {
                if (wn + 1 < sizeof(width)) width[wn++] = *p;
                p++;
            }
            width[wn] = 0;
        }
        char prec[40] = "";
        int has_prec = 0, prec_star = 0;
        if (*p == '.') {
            has_prec = 1;
            p++;
            if (*p == '*') {
                prec_star = 1;
                p++;
            } else {
                size_t pn = 0;
                while (*p && isdigit((unsigned char)*p)) {
                    if (pn + 1 < sizeof(prec)) prec[pn++] = *p;
                    p++;
                }
                prec[pn] = 0;
            }
        }
        while (*p && strchr("hljztL", *p)) p++; /* accept and normalize length modifiers */
        char conv = *p;
        if (!conv) {
            sb_add(b, spec, (size_t)(p - spec));
            break;
        }
        if (!strchr("diouxXscfeEgGaAF", conv)) {
            sb_add(b, spec, (size_t)(p - spec + 1));
            continue;
        }
        if (width_star) {
            long long w = argi < nargs ? (long long)aval_to_num(&args[argi++]) : 0;
            if (w < 0) {
                w = -w;
                if (!strchr(flags, '-') && fn + 1 < sizeof(flags)) {
                    flags[fn++] = '-';
                    flags[fn] = 0;
                }
            }
            snprintf(width, sizeof(width), "%lld", w);
        }
        if (prec_star) {
            long long pr = argi < nargs ? (long long)aval_to_num(&args[argi++]) : 0;
            if (pr < 0) {
                has_prec = 0;
            } else {
                snprintf(prec, sizeof(prec), "%lld", pr);
            }
        }
        char fmtone[160];
        size_t k = 0;
        fmtone[k++] = '%';
        for (size_t i = 0; i < fn && k + 20 < sizeof(fmtone); i++) fmtone[k++] = flags[i];
        for (size_t i = 0; width[i] && k + 12 < sizeof(fmtone); i++) fmtone[k++] = width[i];
        if (has_prec) {
            fmtone[k++] = '.';
            for (size_t i = 0; prec[i] && k + 8 < sizeof(fmtone); i++) fmtone[k++] = prec[i];
        }
        int is_int = conv == 'd' || conv == 'i' || conv == 'o' || conv == 'x' || conv == 'X' ||
                     conv == 'u';
        if (is_int && k + 4 < sizeof(fmtone)) {
            fmtone[k++] = 'l';
            fmtone[k++] = 'l';
        }
        fmtone[k++] = conv;
        fmtone[k] = 0;

        aval zero = aval_num(0);
        int has_arg = argi < nargs;
        const aval *a = has_arg ? &args[argi++] : &zero;
        if (conv == 's') {
            if (!has_arg) {
                awk_append_vprintf(b, fmtone, "");
            } else {
                char *s = aval_to_str(a);
                awk_append_vprintf(b, fmtone, s);
                xfree(s);
            }
        } else if (conv == 'c') {
            int ch = 0;
            if (has_arg) {
                if (a->is_str && !aval_is_numeric(a)) {
                    char *s = aval_to_str(a);
                    ch = (unsigned char)(s && s[0] ? s[0] : 0);
                    xfree(s);
                } else {
                    ch = (int)aval_to_num(a);
                }
            }
            awk_append_vprintf(b, fmtone, ch);
        } else if (is_int) {
            if (conv == 'u')
                awk_append_vprintf(b, fmtone, (unsigned long long)aval_to_num(a));
            else
                awk_append_vprintf(b, fmtone, (long long)aval_to_num(a));
        } else {
            awk_append_vprintf(b, fmtone, aval_to_num(a));
        }
    }
}

static void awk_printf_to(const char *args, strbuf *b) {
    strvec av;
    sv_init(&av);
    split_args(args, &av);
    if (av.count == 0) {
        sv_free(&av);
        return;
    }
    aval *vals = (aval *)xcalloc(av.count, sizeof(aval));
    size_t n = 0;
    for (size_t i = 0; i < av.count && !g_syntax_error; i++) {
        aparse ps = {av.items[i]};
        aval v = aexpr(&ps, 0);
        if (g_syntax_error) {
            aval_free(&v);
            break;
        }
        vals[n++] = v;
    }
    if (!g_syntax_error && n > 0) {
        char *fmt = aval_to_str(&vals[0]);
        awk_format_printf(fmt, vals + 1, n - 1, b);
        xfree(fmt);
    }
    for (size_t i = 0; i < n; i++) aval_free(&vals[i]);
    xfree(vals);
    sv_free(&av);
}

/* ---- rand/srand --------------------------------------------------------- */
/* POSIX leaves the exact sequence unspecified.  A 64-bit LCG keeps rand()
   deterministic for a given seed across runs and platforms. */
static double awk_rand_next(void) {
    g_rand_state = g_rand_state * 6364136223846793005ULL + 1442695040888963407ULL;
    unsigned int bits = (unsigned int)(g_rand_state >> 32) & 0x7fffffffU;
    return (double)bits / 2147483648.0;
}

/* print/printf 的重定向解析：在顶层找 >、>> 或单个 |（括号内与字符串里的不算）。
   `>`/`<` 在 print 参数顶层就是重定向；要打印比较结果必须写 print (a > b)。 */
typedef struct {
    int kind; /* 0 无, 1 >, 2 >>, 3 | */
    char *args;
    char *target;
} aredir;

static void parse_print_redir(const char *s, aredir *r) {
    memset(r, 0, sizeof(*r));
    const char *cut = NULL;
    int kind = 0;
    int depth = 0, quote = 0;
    for (const char *p = s; *p; p++) {
        if (quote) {
            if (*p == '\\' && p[1]) p++;
            else if (*p == '"') quote = 0;
            continue;
        }
        if (*p == '"') { quote = 1; continue; }
        if (*p == '(' || *p == '[' || *p == '{') depth++;
        else if (*p == ')' || *p == ']' || *p == '}') depth--;
        if (depth) continue;
        if (*p == '|' && p[1] != '|') {
            cut = p;
            kind = 3;
            break;
        }
        if (*p == '>') {
            if (p[1] == '=') continue; /* >= 是比较，不是重定向 */
            cut = p;
            kind = p[1] == '>' ? 2 : 1;
            break;
        }
    }
    if (!cut) {
        r->args = xstrdup(s);
    } else {
        r->args = trim_dup(s, (size_t)(cut - s));
        const char *t = cut + (kind == 2 ? 2 : 1);
        r->target = trim_dup(t, strlen(t));
    }
    r->kind = kind;
}

static void awk_do_print(const char *rest, int newline) {
    aredir r;
    parse_print_redir(rest, &r);
    char *target = NULL;
    if (r.kind) {
        aparse tp = {r.target ? r.target : ""};
        aval tv = aexpr(&tp, 0);
        if (!g_syntax_error) target = aval_to_str(&tv);
        aval_free(&tv);
    }
    strbuf b;
    sb_init(&b);
    if (newline) awk_print_to(r.args, 1, &b);
    else awk_printf_to(r.args, &b);
    if (!g_syntax_error && !g_fatal) {
        if (r.kind == 0) {
            if (b.len) awk_flush_output(b.data, b.len);
        } else {
            int st = 0;
            aout *o = aout_get(target ? target : "", r.kind == 3, r.kind == 2, &st);
            if (!o) {
                errf("awk: fatal: cannot redirect to `%s': %s\n", target ? target : "",
                     awk_errno_text());
                g_fatal = 1;
                g_exit_code = 2;
            } else if (b.len && awk_write_handle(o->h, b.data, b.len) < 0) {
                errf("awk: fatal: write error on `%s': %s\n", target ? target : "",
                     awk_errno_text());
                g_fatal = 1;
                g_exit_code = 2;
            }
        }
    }
    sb_free(&b);
    xfree(target);
    xfree(r.args);
    xfree(r.target);
}

static int valid_lvalue(const char *s, char **name, char **key) {
    *name = *key = NULL;
    const char *p = s;
    while (*p && isspace((unsigned char)*p)) p++;
    if (*p == '$') {
        /* 字段左值：$0..$N（整数下标）。以 "$<数字>" 形式作为 name 返回。 */
        const char *d = p + 1;
        while (*d && isspace((unsigned char)*d)) d++;
        if (!isdigit((unsigned char)*d)) return 0;
        const char *ds = d;
        while (isdigit((unsigned char)*d)) d++;
        const char *de = d;
        while (*d && isspace((unsigned char)*d)) d++;
        if (*d) return 0;
        size_t dl = (size_t)(de - ds);
        *name = (char *)xmalloc(dl + 2);
        (*name)[0] = '$';
        memcpy(*name + 1, ds, dl);
        (*name)[dl + 1] = 0;
        return 1;
    }
    if (!is_ident_start((unsigned char)*p)) return 0;
    const char *st = p;
    while (is_ident_char((unsigned char)*p)) p++;
    *name = xstrndup(st, (size_t)(p - st));
    while (*p && isspace((unsigned char)*p)) p++;
    if (*p == '[') {
        p++;
        const char *ks = p;
        int depth = 1;
        while (*p && depth) {
            if (*p == '[') depth++;
            else if (*p == ']') depth--;
            if (depth) p++;
        }
        *key = trim_dup(ks, (size_t)(p - ks));
    }
    return 1;
}

static char *eval_key_text(const char *keytext) {
    aparse kp = {keytext};
    strbuf kb;
    sb_init(&kb);
    int cnt = 0;
    for (;;) {
        aval kv = aexpr(&kp, 0);
        if (g_syntax_error) {
            aval_free(&kv);
            break;
        }
        char *ks = aval_to_str(&kv);
        aval_free(&kv);
        awk_key_add(&kb, &cnt, ks);
        xfree(ks);
        askip(&kp);
        if (atake(&kp, ",")) continue;
        break;
    }
    char *out = xstrdup(sb_cstr(&kb));
    sb_free(&kb);
    return out;
}

static aval lvalue_get(const char *name, const char *keytext) {
    if (name[0] == '$') return field_value(atoi(name + 1));
    if (keytext) {
        char *ks = eval_key_text(keytext);
        aval *slot = awk_array_slot(name, ks, 1);
        /* 不存在的数组元素是未初始化值：作字符串为空，作数字为 0。 */
        aval v = slot ? aval_copy(slot) : aval_str("");
        xfree(ks);
        return v;
    }
    return awk_get_var(name);
}

static void awk_rebuild_record(void) {
    const char *ofs = awk_get_var_text("OFS");
    strbuf b;
    sb_init(&b);
    for (int i = 0; i < g_nf; i++) {
        if (i) sb_adds(&b, ofs ? ofs : " ");
        if (g_fields[i]) sb_adds(&b, g_fields[i]);
    }
    xfree(g_record);
    g_record = xstrdup(sb_cstr(&b));
    sb_free(&b);
}

/* 给字段赋值：$0 替换整条记录并重新切分；$N 改单字段后用 OFS 重建 $0 */
static void awk_set_field(int n, const char *val) {
    if (n < 0) return;
    const char *s = val ? val : "";
    if (n == 0) {
        xfree(g_record);
        g_record = xstrdup(s);
        split_record(awk_get_var_text("FS"));
        return;
    }
    if (n > g_nf) {
        g_fields = (char **)xrealloc(g_fields, (size_t)n * sizeof(char *));
        for (int i = g_nf; i < n; i++) g_fields[i] = xstrdup("");
        g_nf = n;
    }
    xfree(g_fields[n - 1]);
    g_fields[n - 1] = xstrdup(s);
    awk_rebuild_record();
}

static void lvalue_set(const char *name, const char *keytext, aval v) {
    if (name[0] == '$') {
        char *s = aval_to_str(&v);
        awk_set_field(atoi(name + 1), s);
        xfree(s);
        aval_free(&v);
        return;
    }
    if (keytext) {
        char *ks = eval_key_text(keytext);
        aval *slot = awk_array_slot(name, ks, 1);
        aval_free(slot);
        *slot = v;
        xfree(ks);
    } else {
        awk_set_var(name, v);
    }
}

/* 抓取调用括号内的实参原文（顶层逗号分隔），字符串与嵌套括号里的逗号不拆。 */
static void capture_call_args(aparse *ps, strvec *out) {
    askip(ps);
    if (*ps->p != '(') {
        g_syntax_error = 1;
        return;
    }
    ps->p++;
    const char *start = ps->p;
    int depth = 1, quote = 0;
    for (const char *p = ps->p; *p; p++) {
        if (quote) {
            if (*p == '\\' && p[1]) p++;
            else if (*p == '"') quote = 0;
            continue;
        }
        if (*p == '"') { quote = 1; continue; }
        if (*p == '(' || *p == '[' || *p == '{') depth++;
        else if (*p == ')' || *p == ']' || *p == '}') {
            depth--;
            if (depth == 0) {
                char *one = trim_dup(start, (size_t)(p - start));
                if (*one) sv_push_own(out, one);
                else xfree(one);
                ps->p = p + 1;
                return;
            }
        } else if (*p == ',' && depth == 1) {
            char *one = trim_dup(start, (size_t)(p - start));
            if (*one) sv_push_own(out, one);
            else xfree(one);
            start = p + 1;
        }
    }
    g_syntax_error = 1;
}

typedef struct {
    char *name;
    int existed;
    aval old;
} avarsave;

/* 把数组槽移出全局表并返回原结构；用于函数形参遮蔽同名全局数组。
   数组元素里的键和值随结构体一起移交，不在这里释放。 */
static int awk_take_array(const char *name, aarray *out) {
    for (size_t i = 0; i < g_narrays; i++) {
        if (strcmp(g_arrays[i].name, name) == 0) {
            *out = g_arrays[i];
            g_arrays[i] = g_arrays[--g_narrays];
            return 1;
        }
    }
    return 0;
}

static void awk_array_free_slot(aarray *a) {
    xfree(a->name);
    for (size_t k = 0; k < a->count; k++) {
        xfree(a->items[k].key);
        aval_free(&a->items[k].v);
    }
    xfree(a->items);
}

static void awk_remove_array(const char *name) {
    for (size_t i = 0; i < g_narrays; i++) {
        if (strcmp(g_arrays[i].name, name) == 0) {
            aarray dead = g_arrays[i];
            g_arrays[i] = g_arrays[--g_narrays];
            awk_array_free_slot(&dead);
            return;
        }
    }
}

static void awk_put_array(aarray saved) {
    g_arrays = (aarray *)xrealloc(g_arrays, (g_narrays + 1) * sizeof(aarray));
    g_arrays[g_narrays++] = saved;
}

/* 调用用户函数：所有形参先当作局部变量压栈保存，实参多于形参的忽略，
   少于形参的置空串；裸标识符且当前存在同名数组时按引用传递（别名指向真实数组）。
   return 用 g_return/g_return_val 传出，递归调用各自恢复上一层状态。 */
static aval call_user_func(afunc *fn, aparse *ps) {
    if (g_call_depth > 200) {
        errf("awk: call nesting too deep\n");
        g_fatal = 1;
        g_exit_code = 2;
        return aval_num(0);
    }
    strvec args;
    sv_init(&args);
    capture_call_args(ps, &args);
    if (g_syntax_error) {
        sv_free(&args);
        return aval_num(0);
    }
    size_t np = fn->nparams;
    avarsave *saves = (avarsave *)xcalloc(np ? np : 1, sizeof(avarsave));
    int *arrsaved = (int *)xcalloc(np ? np : 1, sizeof(int));
    aarray *arrs = (aarray *)xcalloc(np ? np : 1, sizeof(aarray));
    aval *prep = (aval *)xcalloc(np ? np : 1, sizeof(aval));
    char **aliases = (char **)xcalloc(np ? np : 1, sizeof(char *));
    /* 关键顺序：实参表达式必须先求值，因为形参名可能与调用方同名，
       提前取走形参变量会让 fact(n-1) 里的 n 变成未初始化。 */
    for (size_t i = 0; i < np && !g_syntax_error; i++) {
        if (i >= args.count) {
            prep[i] = aval_str("");
            continue;
        }
        const char *raw = args.items[i];
        const char *q = raw;
        while (*q && isspace((unsigned char)*q)) q++;
        char *alias_target = NULL;
        if (is_ident_start((unsigned char)*q)) {
            const char *st = q;
            while (is_ident_char((unsigned char)*q)) q++;
            const char *e = q;
            while (*e && isspace((unsigned char)*e)) e++;
            if (!*e) {
                char *an = xstrndup(st, (size_t)(q - st));
                /* 已存在的数组按引用传；未初始化的裸名也可能是调用方稍后才建的数组，
                   而标量形参按值传递，所以只有已有标量变量时才按值求值。 */
                if (awk_array(an, 0) || !awk_has_var(an))
                    alias_target = xstrdup(awk_alias_resolve(an));
                xfree(an);
            }
        }
        if (alias_target) {
            aliases[i] = alias_target;
        } else {
            aparse ap = {args.items[i]};
            prep[i] = aexpr(&ap, 0);
        }
    }
    for (size_t i = 0; i < np; i++) {
        saves[i].name = xstrdup(fn->params[i]);
        saves[i].existed = awk_take_var(fn->params[i], &saves[i].old);
        if (!aliases[i]) arrsaved[i] = awk_take_array(fn->params[i], &arrs[i]);
    }
    size_t naliases = 0;
    for (size_t i = 0; i < np && !g_syntax_error; i++) {
        if (aliases[i]) {
            aalias *a = (aalias *)xmalloc(sizeof(aalias));
            a->name = xstrdup(fn->params[i]);
            a->target = xstrdup(aliases[i]);
            a->next = g_aliases;
            g_aliases = a;
            naliases++;
        } else {
            awk_set_var(fn->params[i], prep[i]);
            prep[i] = aval_num(0); /* 所有权已转移 */
        }
    }
    int prev_return = g_return;
    aval prev_retval = g_return_val;
    g_return_val = aval_num(0);
    g_return = 0;
    g_call_depth++;
    if (!g_syntax_error) aexec_block(fn->body);
    aval result;
    if (g_return) {
        result = g_return_val;
        g_return_val = aval_num(0);
        g_return = 0;
    } else {
        result = aval_num(0);
    }
    g_call_depth--;
    g_return_val = prev_retval;
    g_return = prev_return;
    for (size_t k = 0; k < naliases; k++) {
        aalias *a = g_aliases;
        g_aliases = a->next;
        xfree(a->name);
        xfree(a->target);
        xfree(a);
    }
    for (size_t i = np; i-- > 0;) {
        aval dummy;
        if (awk_take_var(saves[i].name, &dummy)) aval_free(&dummy);
        if (saves[i].existed) awk_set_var(saves[i].name, saves[i].old);
        if (!aliases[i]) {
            awk_remove_array(saves[i].name);
            if (arrsaved[i]) awk_put_array(arrs[i]);
        }
        xfree(saves[i].name);
        xfree(aliases[i]);
        aval_free(&prep[i]);
    }
    xfree(aliases);
    xfree(prep);
    xfree(arrs);
    xfree(arrsaved);
    xfree(saves);
    sv_free(&args);
    return result;
}

static void aexec_stmt(const char *stmt) {
    const char *p = stmt;
    while (*p && isspace((unsigned char)*p)) p++;
    if (!*p) return;

    if (strncmp(p, "print", 5) == 0 &&
        (!p[5] || isspace((unsigned char)p[5]) || p[5] == '(')) {
        awk_do_print(p + 5, 1);
        return;
    }
    if (strncmp(p, "printf", 6) == 0 &&
        (!p[6] || isspace((unsigned char)p[6]) || p[6] == '(')) {
        awk_do_print(p + 6, 0);
        return;
    }
    if (strncmp(p, "return", 6) == 0 &&
        (!p[6] || isspace((unsigned char)p[6]) || p[6] == ';' || p[6] == '}')) {
        aval rv = aval_str("");
        const char *r = p + 6;
        while (*r && isspace((unsigned char)*r)) r++;
        if (*r) {
            aparse rp = {r};
            aval_free(&rv);
            rv = aexpr(&rp, 0);
        }
        aval_free(&g_return_val);
        g_return_val = rv;
        g_return = 1;
        return;
    }
    if (strncmp(p, "nextfile", 8) == 0 &&
        (!p[8] || isspace((unsigned char)p[8]) || p[8] == ';' || p[8] == '}')) {
        g_nextfile = 1;
        return;
    }
    if (strcmp(p, "next") == 0) { g_next = 1; return; }
    if (strncmp(p, "exit", 4) == 0 && (!p[4] || isspace((unsigned char)p[4]))) {
        if (p[4]) {
            aparse ps = {p + 4};
            aval v = aexpr(&ps, 0);
            g_exit_code = (int)aval_to_num(&v);
            aval_free(&v);
        }
        g_exit = 1;
        return;
    }
    if (strcmp(p, "break") == 0) { g_break = 1; return; }
    if (strcmp(p, "continue") == 0) { g_continue = 1; return; }
    if (strncmp(p, "delete", 6) == 0 &&
        (!p[6] || isspace((unsigned char)p[6]) || p[6] == '[')) {
        const char *q = p + 6;
        while (*q && isspace((unsigned char)*q)) q++;
        if (!is_ident_start((unsigned char)*q)) return;
        const char *ns = q;
        while (is_ident_char((unsigned char)*q)) q++;
        char *an = xstrndup(ns, (size_t)(q - ns));
        while (*q && isspace((unsigned char)*q)) q++;
        if (*q == '[') {
            q++;
            const char *ks = q;
            int depth = 1, quote = 0;
            for (; *q; q++) {
                if (quote) {
                    if (*q == '\\' && q[1]) q++;
                    else if (*q == '"') quote = 0;
                    continue;
                }
                if (*q == '"') quote = 1;
                else if (*q == '[') depth++;
                else if (*q == ']' && --depth == 0) break;
            }
            char *keytext = trim_dup(ks, (size_t)(q - ks));
            char *key = eval_key_text(keytext);
            xfree(keytext);
            awk_array_delete(an, key);
            xfree(key);
        } else {
            awk_array_delete(an, NULL); /* delete arr：清空整个数组 */
        }
        xfree(an);
        return;
    }

    if (strncmp(p, "if", 2) == 0 &&
        (!p[2] || isspace((unsigned char)p[2]) || p[2] == '(')) {
        const char *q = p + 2;
        while (*q && isspace((unsigned char)*q)) q++;
        if (*q != '(') return;
        const char *close = q;
        int depth = 0;
        for (; *close; close++) {
            if (*close == '(') depth++;
            else if (*close == ')' && --depth == 0) break;
        }
        char *cond = xstrndup(q + 1, (size_t)(close - q - 1));
        aparse ps = {cond};
        aval cv = aexpr(&ps, 0);
        int truth = aval_truth(&cv);
        aval_free(&cv);
        xfree(cond);

        const char *body = close + 1;
        while (*body && isspace((unsigned char)*body)) body++;
        const char *end = body;
        if (*body == '{') {
            depth = 1;
            for (end = body + 1; *end && depth; end++) {
                if (*end == '{') depth++;
                else if (*end == '}') depth--;
            }
        } else {
            while (*end && *end != ';' && *end != '\n') end++;
        }
        char *then_s = trim_dup(body, (size_t)(end - body));
        if (truth) aexec_single(then_s);
        xfree(then_s);

        const char *rest = end;
        while (*rest && (isspace((unsigned char)*rest) || *rest == ';')) rest++;
        if (strncmp(rest, "else", 4) == 0 && (!rest[4] || isspace((unsigned char)rest[4]) || rest[4] == '{')) {
            rest += 4;
            while (*rest && isspace((unsigned char)*rest)) rest++;
            if (!truth) aexec_single(rest);
        }
        return;
    }

    if (strncmp(p, "while", 5) == 0 &&
        (!p[5] || isspace((unsigned char)p[5]) || p[5] == '(')) {
        const char *q = p + 5;
        while (*q && isspace((unsigned char)*q)) q++;
        if (*q != '(') return;
        const char *close = q;
        int depth = 0;
        for (; *close; close++) {
            if (*close == '(') depth++;
            else if (*close == ')' && --depth == 0) break;
        }
        char *cond = xstrndup(q + 1, (size_t)(close - q - 1));
        const char *body = close + 1;
        while (*body && isspace((unsigned char)*body)) body++;
        size_t blen = strlen(body);
        char *body_s = trim_dup(body, blen);
        int guard = 0;
        for (;;) {
            aparse ps = {cond};
            aval cv = aexpr(&ps, 0);
            int truth = aval_truth(&cv);
            aval_free(&cv);
            if (!truth || ++guard > 1000000) break;
            aexec_single(body_s);
            if (g_break) { g_break = 0; break; }
            if (g_continue) g_continue = 0;
            if (g_next || g_nextfile || g_exit || g_return || g_fatal) break;
        }
        xfree(cond);
        xfree(body_s);
        return;
    }

    if (strncmp(p, "for", 3) == 0 &&
        (!p[3] || isspace((unsigned char)p[3]) || p[3] == '(')) {
        const char *q = p + 3;
        while (*q && isspace((unsigned char)*q)) q++;
        if (*q != '(') return;
        const char *close = q;
        int depth = 0;
        for (; *close; close++) {
            if (*close == '(') depth++;
            else if (*close == ')' && --depth == 0) break;
        }
        char *head = xstrndup(q + 1, (size_t)(close - q - 1));
        const char *body = close + 1;
        while (*body && isspace((unsigned char)*body)) body++;
        size_t blen = strlen(body);
        char *body_s = trim_dup(body, blen);

        /* `for (k in arr)`：遍历关联数组的键 */
        const char *inp = find_top(head, ' ');
        int is_in = 0;
        if (!strchr(head, ';')) {
            char *h = xstrdup(head);
            char *save = NULL;
            char *w1 = ws_strtok(h, " \t", &save);
            char *w2 = ws_strtok(NULL, " \t", &save);
            char *w3 = ws_strtok(NULL, " \t", &save);
            if (w1 && w2 && w3 && strcmp(w2, "in") == 0) {
                aarray *a = awk_array(w3, 0);
                if (a) {
                    is_in = 1;
                    for (size_t k = 0; k < a->count && !g_exit; k++) {
                        awk_set_var(w1, aval_str(a->items[k].key));
                        aexec_single(body_s);
                        if (g_break) { g_break = 0; break; }
                        if (g_continue) g_continue = 0;
                        if (g_next || g_nextfile || g_exit || g_return || g_fatal) break;
                    }
                }
            }
            xfree(h);
        }
        if (!is_in) {
            /* C 风格：init; cond; incr */
            char *s1 = (char *)find_top(head, ';');
            if (s1) {
                char *init = trim_dup(head, (size_t)(s1 - head));
                char *s2 = (char *)find_top(s1 + 1, ';');
                if (s2) {
                    char *cond = trim_dup(s1 + 1, (size_t)(s2 - (s1 + 1)));
                    char *incr = trim_dup(s2 + 1, strlen(s2 + 1));
                    aexec_stmt(init);
                    int guard = 0;
                    for (;;) {
                        aparse cp = {cond};
                        aval cv = aexpr(&cp, 0);
                        int truth = aval_truth(&cv);
                        aval_free(&cv);
                        if (!truth || ++guard > 1000000) break;
                        aexec_single(body_s);
                        if (g_break) { g_break = 0; break; }
                        if (g_continue) g_continue = 0;
                        if (g_next || g_nextfile || g_exit || g_return || g_fatal) break;
                        aexec_stmt(incr);
                    }
                    xfree(cond);
                    xfree(incr);
                }
                xfree(init);
            }
        }
        xfree(head);
        xfree(body_s);
        (void)inp;
        return;
    }

    /* 赋值：先找顶层赋值运算符，避免把 ==、>= 当成赋值 */
    int depth = 0, quote = 0;
    const char *as = NULL;
    int aoplen = 0;
    for (const char *q = p; *q; q++) {
        if (quote) {
            if (*q == '\\' && q[1]) q++;
            else if (*q == '"') quote = 0;
            continue;
        }
        if (*q == '"') { quote = 1; continue; }
        if (*q == '(' || *q == '[' || *q == '{') depth++;
        else if (*q == ')' || *q == ']' || *q == '}') depth--;
        if (depth) continue;
        if ((*q == '=' && q[1] != '=') || ((*q == '+' || *q == '-' || *q == '*' || *q == '/' ||
                                           *q == '%') && q[1] == '=')) {
            as = q;
            aoplen = (*q == '=') ? 1 : 2;
            break;
        }
    }
    if (as) {
        char *lhs = trim_dup(p, (size_t)(as - p));
        char *name = NULL, *key = NULL;
        if (!valid_lvalue(lhs, &name, &key)) {
            xfree(lhs);
            return;
        }
        xfree(lhs);
        const char *rhs = as + aoplen;
        aparse ps = {rhs};
        aval rv = aexpr(&ps, 0);
        if (aoplen == 1) {
            lvalue_set(name, key, rv);
            xfree(name);
            xfree(key);
            return;
        }
        aval old = lvalue_get(name, key);
        char op = as[0];
        double a = aval_to_num(&old), b = aval_to_num(&rv);
        double r = (op == '+') ? a + b : (op == '-') ? a - b : (op == '*') ? a * b
                 : (op == '/') ? (b == 0 ? 0 : a / b) : (b == 0 ? 0 : fmod(a, b));
        aval_free(&old);
        aval_free(&rv);
        lvalue_set(name, key, aval_num(r));
        xfree(name);
        xfree(key);
        return;
    }

    /* 后缀 ++/--：count[$1]++、i++ */
    size_t slen = strlen(p);
    if (slen > 2 && p[slen - 2] == '+' && p[slen - 1] == '+') {
        char *lhs = trim_dup(p, slen - 2);
        char *name = NULL, *key = NULL;
        if (valid_lvalue(lhs, &name, &key)) {
            aval old = lvalue_get(name, key);
            double v = aval_to_num(&old) + 1;
            aval_free(&old);
            lvalue_set(name, key, aval_num(v));
        }
        xfree(name);
        xfree(key);
        xfree(lhs);
        return;
    }

    aparse ps = {p};
    aval v = aexpr(&ps, 0);
    aval_free(&v);
}

/* ---------------------------------------------------------------- program */

static const char *skip_ws(const char *p) {
    while (*p && isspace((unsigned char)*p)) p++;
    return p;
}

/* 抓取 {...} 动作块；若看到了 { 却到程序尾仍未闭合，标记语法错误并返回 NULL。
   没看到 { 时正常返回 NULL 交由调用方按“只有模式”处理。 */
static char *capture_block(const char **pp) {
    const char *p = *pp;
    p = skip_ws(p);
    if (*p != '{') return NULL;
    int depth = 1;
    int quote = 0;
    const char *start = ++p;
    for (; *p; p++) {
        if (quote) {
            if (*p == '\\' && p[1]) p++;
            else if (*p == '"') quote = 0;
            continue;
        }
        if (*p == '"') { quote = 1; continue; }
        if (*p == '{') depth++;
        else if (*p == '}') {
            depth--;
            if (!depth) break;
        }
    }
    if (depth != 0) {
        g_syntax_error = 1;
        *pp = p;
        return NULL;
    }
    char *body = xstrndup(start, (size_t)(p - start));
    if (*p == '}') p++;
    *pp = p;
    return body;
}

static void add_rule(int kind, const char *pat, const char *action) {
    g_rules = (arule *)xrealloc(g_rules, (g_nrules + 1) * sizeof(arule));
    g_rules[g_nrules].kind = kind;
    g_rules[g_nrules].pattern = pat ? xstrdup(pat) : NULL;
    g_rules[g_nrules].action = action ? xstrdup(action) : NULL;
    g_nrules++;
}

/* 顶层 function/func 定义：收集函数名、形参表（含声明为局部变量的额外形参）
   和函数体原文；定义不加入规则链，只登记在函数表里供表达式调用。 */
static int parse_function_def(const char *prog, const char **nextp) {
    const char *p = prog;
    size_t kw = 0;
    if (strncmp(p, "function", 8) == 0 && !is_ident_char((unsigned char)p[8])) kw = 8;
    else if (strncmp(p, "func", 4) == 0 && !is_ident_char((unsigned char)p[4])) kw = 4;
    else return 0;
    p = skip_ws(p + kw);
    if (!is_ident_start((unsigned char)*p)) return -1;
    const char *ns = p;
    while (is_ident_char((unsigned char)*p)) p++;
    char *fname = xstrndup(ns, (size_t)(p - ns));
    p = skip_ws(p);
    if (*p != '(') { xfree(fname); return -1; }
    p++;
    char **params = NULL;
    size_t nparams = 0;
    for (;;) {
        p = skip_ws(p);
        if (*p == ')') { p++; break; }
        if (!is_ident_start((unsigned char)*p)) {
            for (size_t i = 0; i < nparams; i++) xfree(params[i]);
            xfree(params);
            xfree(fname);
            return -1;
        }
        const char *ps = p;
        while (is_ident_char((unsigned char)*p)) p++;
        params = (char **)xrealloc(params, (nparams + 1) * sizeof(char *));
        params[nparams++] = xstrndup(ps, (size_t)(p - ps));
        p = skip_ws(p);
        if (*p == ',') { p++; continue; }
        if (*p == ')') { p++; break; }
        for (size_t i = 0; i < nparams; i++) xfree(params[i]);
        xfree(params);
        xfree(fname);
        return -1;
    }
    p = skip_ws(p);
    char *body = capture_block(&p);
    if (!body) {
        for (size_t i = 0; i < nparams; i++) xfree(params[i]);
        xfree(params);
        xfree(fname);
        return -1;
    }
    /* 重名定义以后出现的为准（与常见 awk 一致），避免保留两份函数体。 */
    for (size_t i = 0; i < g_nfuncs; i++) {
        if (strcmp(g_funcs[i].name, fname) == 0) {
            xfree(g_funcs[i].body);
            for (size_t k = 0; k < g_funcs[i].nparams; k++) xfree(g_funcs[i].params[k]);
            xfree(g_funcs[i].params);
            g_funcs[i].body = body;
            g_funcs[i].params = params;
            g_funcs[i].nparams = nparams;
            xfree(fname);
            *nextp = p;
            return 1;
        }
    }
    g_funcs = (afunc *)xrealloc(g_funcs, (g_nfuncs + 1) * sizeof(afunc));
    g_funcs[g_nfuncs].name = fname;
    g_funcs[g_nfuncs].params = params;
    g_funcs[g_nfuncs].nparams = nparams;
    g_funcs[g_nfuncs].body = body;
    g_nfuncs++;
    *nextp = p;
    return 1;
}

static int compile_program(const char *prog) {
    const char *p = prog;
    while (*p) {
        p = skip_ws(p);
        while (*p == ';') p = skip_ws(p + 1);
        if (!*p) break;
        int fd = parse_function_def(p, &p);
        if (fd < 0) return -1;
        if (fd > 0) continue;
        int kind = 0;
        if (strncmp(p, "BEGIN", 5) == 0 && (isspace((unsigned char)p[5]) || p[5] == '{')) {
            kind = 1;
            p = skip_ws(p + 5);
        } else if (strncmp(p, "END", 3) == 0 && (isspace((unsigned char)p[3]) || p[3] == '{')) {
            kind = 2;
            p = skip_ws(p + 3);
        }
        char *block = capture_block(&p);
        if (g_syntax_error) return -1;
        if (block) {
            add_rule(kind, NULL, block);
            xfree(block);
            continue;
        }
        if (kind) return -1; /* BEGIN/END 后面必须有动作块 */
        /* 模式：读到顶层 { 或分号/行尾 */
        const char *st = p;
        int depth = 0, quote = 0;
        for (; *p; p++) {
            if (quote) {
                if (*p == '\\' && p[1]) p++;
                else if (*p == '"') quote = 0;
                continue;
            }
            if (*p == '"') { quote = 1; continue; }
            if (*p == '(' || *p == '[') depth++;
            else if (*p == ')' || *p == ']') depth--;
            else if (depth == 0 && (*p == '{' || *p == ';' || *p == '\n')) break;
        }
        char *pat = trim_dup(st, (size_t)(p - st));
        block = capture_block(&p);
        if (g_syntax_error) {
            xfree(pat);
            return -1;
        }
        if (!block) {
            /* 只有模式没有动作：awk 默认 print $0 */
            if (*pat) add_rule(0, pat, "print $0");
            xfree(pat);
            if (*p == ';' || *p == '\n') p++;
            continue;
        }
        add_rule(0, *pat ? pat : NULL, block);
        xfree(pat);
        xfree(block);
        if (*p == ';' || *p == '\n') p++;
    }
    return 0;
}

/* 按 FS 切分当前记录。FS 只支持单字符或空白，覆盖绝大多数命令行用法。 */
static void split_record(const char *fs) {
    for (int i = 0; i < g_nf; i++) xfree(g_fields[i]);
    xfree(g_fields);
    g_fields = NULL;
    g_nf = 0;
    if (!g_record) return;
    /* 段落模式下（RS=""），换行在 FS 之外也始终作为字段分隔符。 */
    int para = (awk_get_var_text("RS")[0] == '\0');
    if (!fs || !*fs || strcmp(fs, " ") == 0) {
        const char *p = g_record;
        /* GNU awk 的默认 FS 只把空格、制表符、换行当分隔符，不把 \r/\v/\f 当空白 */
        while (*p) {
            while (*p == ' ' || *p == '\t' || *p == '\n') p++;
            if (!*p) break;
            const char *st = p;
            while (*p && *p != ' ' && *p != '\t' && *p != '\n') p++;
            g_fields = (char **)xrealloc(g_fields, (g_nf + 1) * sizeof(char *));
            g_fields[g_nf++] = xstrndup(st, (size_t)(p - st));
        }
    } else if (strlen(fs) > 1) {
        /* 多字符 FS 按正则表达式切分（如 -F '[0-9]'） */
        regex *re = re_compile(fs, 1, 0);
        if (re) {
            size_t len = strlen(g_record), pos = 0;
            re_match m;
            while (pos <= len) {
                int has_re = re_search(re, g_record, len, pos, &m, 1) && m.start >= (int)pos;
                const char *nl = para ? strchr(g_record + pos, '\n') : NULL;
                int nl_pos = nl ? (int)(nl - g_record) : -1;
                if (!has_re && nl_pos < 0) break;
                int use_nl = (nl_pos >= 0 && (!has_re || nl_pos <= m.start));
                int sep_start = use_nl ? nl_pos : m.start;
                int sep_end = use_nl ? nl_pos + 1 : (m.end > m.start ? m.end : m.start + 1);
                g_fields = (char **)xrealloc(g_fields, (g_nf + 1) * sizeof(char *));
                g_fields[g_nf++] = xstrndup(g_record + pos, (size_t)(sep_start - (int)pos));
                if (!use_nl && m.end == m.start) {
                    if (pos < len) pos++;
                    else break;
                } else {
                    pos = (size_t)sep_end;
                }
            }
            if (pos <= len) {
                g_fields = (char **)xrealloc(g_fields, (g_nf + 1) * sizeof(char *));
                g_fields[g_nf++] = xstrndup(g_record + pos, len - pos);
            }
            re_free(re);
            return;
        }
        /* 正则编译失败则退回单字符分隔 */
        char sep = fs[0];
        const char *st = g_record;
        for (const char *p = g_record;; p++) {
            if (*p == sep || (para && *p == '\n') || !*p) {
                g_fields = (char **)xrealloc(g_fields, (g_nf + 1) * sizeof(char *));
                g_fields[g_nf++] = xstrndup(st, (size_t)(p - st));
                if (!*p) break;
                st = p + 1;
            }
        }
    } else {
        char sep = fs[0];
        const char *st = g_record;
        for (const char *p = g_record;; p++) {
            if (*p == sep || (para && *p == '\n') || !*p) {
                g_fields = (char **)xrealloc(g_fields, (g_nf + 1) * sizeof(char *));
                g_fields[g_nf++] = xstrndup(st, (size_t)(p - st));
                if (!*p) break;
                st = p + 1;
            }
        }
    }
}

static int run_action(const char *action) {
    g_break = g_continue = g_return = 0;
    aexec_block(action);
    if (g_return) {
        g_return = 0;
        aval_free(&g_return_val);
        g_return_val = aval_num(0);
    }
    int stop = g_next || g_nextfile || g_exit || g_fatal;
    g_next = 0;
    return stop;
}

static int rule_match(const char *pat) {
    if (!pat || !*pat) return 1;
    aparse ps = {pat};
    aval v = aexpr(&ps, 0);
    if (g_syntax_error) {
        aval_free(&v);
        return 0;
    }
    int ok = aval_truth(&v);
    aval_free(&v);
    return ok;
}

/* 逐条记录处理主输入：awk_reader 按 64 KiB 分块流式读取，不再整读文件；
 * 主输入由惰性读取器按文件流式读入，NR/FNR 在成功读到一条记录时递增；
 * 行尾 \r 由读取器去掉，exit 后立即停止读取。 */
static int awk_process_main(void) {
    strbuf line;
    sb_init(&line);
    int rc = 0;
    for (;;) {
        int rr = main_read_line(&line);
        if (rr < 0) {
            rc = -1;
            break;
        }
        if (rr == 0) break;
        xfree(g_record);
        g_record = xstrdup(sb_cstr(&line));
        g_nr++;
        g_fnr++;
        split_record(awk_get_var_text("FS"));
        for (size_t ri = 0; ri < g_nrules; ri++) {
            if (g_rules[ri].kind != 0) continue;
            if (!rule_match(g_rules[ri].pattern)) {
                if (g_syntax_error) break;
                continue;
            }
            if (run_action(g_rules[ri].action)) {
                if (g_nextfile) {
                    g_nextfile = 0;
                    main_skip_current();
                }
                break;
            }
            if (g_syntax_error || g_fatal) break;
        }
        if (g_exit || g_syntax_error || g_fatal) break;
    }
    sb_free(&line);
    return rc;
}

/* 把进程环境装入 ENVIRON 关联数组（跳过 Windows 隐藏的 =C:=... 条目）。 */
static void awk_init_environ(void) {
    wchar_t *block = GetEnvironmentStringsW();
    if (!block) return;
    for (wchar_t *p = block; *p; p += wcslen(p) + 1) {
        char *u = w_to_u8(p);
        if (!u) continue;
        char *eq = strchr(u, '=');
        if (eq && eq != u) {
            *eq = '\0';
            /* Windows 环境变量名不区分大小写；统一用大写键名，与类 Unix 环境
               下的 gawk 脚本（PATH、HOME 等）保持一致。 */
            for (char *q = u; *q; q++) *q = (char)toupper((unsigned char)*q);
            awk_array_set_str("ENVIRON", u, eq + 1);
        }
        xfree(u);
    }
    FreeEnvironmentStringsW(block);
}

/* awk — 按模式处理文本。
 * 用法：awk [-F 分隔符] [-v 变量=值] [-f 程序文件]... [-e '程序'] ['程序'] [文件/赋值...]
 */
int applet_awk(int argc, char **argv) {
    const char *fs_raw = " ";
    const char *prog_text = NULL;
    int has_source = 0;
    int op_start = argc;
    strbuf progsrc;
    sb_init(&progsrc);
    strvec vset;
    sv_init(&vset);
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (strcmp(a, "--") == 0) {
            if (!has_source && i + 1 < argc) {
                prog_text = argv[++i];
                op_start = i + 1;
            } else {
                op_start = i + 1;
            }
            break;
        }
        if (a[0] != '-' || !a[1]) {
            if (!has_source) {
                prog_text = a;
                op_start = i + 1;
            } else {
                op_start = i;
            }
            break;
        }
        if (strcmp(a, "--file") == 0 || strncmp(a, "--file=", 7) == 0 ||
            strcmp(a, "--source") == 0 || strncmp(a, "--source=", 9) == 0 ||
            strcmp(a, "--assign") == 0 || strncmp(a, "--assign=", 9) == 0 ||
            strcmp(a, "--field-separator") == 0 || strncmp(a, "--field-separator=", 18) == 0) {
            const char *eq = strchr(a, '=');
            const char *val = eq ? eq + 1 : (i + 1 < argc ? argv[++i] : NULL);
            if (!val) {
                errf("awk: option `%s' requires an argument\n", a);
                sb_free(&progsrc);
                sv_free(&vset);
                return 2;
            }
            if (strncmp(a, "--file", 6) == 0) {
                char *content = read_file_all("awk", val, NULL);
                if (!content) { sb_free(&progsrc); sv_free(&vset); return 2; }
                sb_add(&progsrc, content, strlen(content));
                sb_addc(&progsrc, '\n');
                has_source = 1;
                xfree(content);
            } else if (strncmp(a, "--source", 8) == 0) {
                sb_add(&progsrc, val, strlen(val));
                sb_addc(&progsrc, '\n');
                has_source = 1;
            } else if (strncmp(a, "--assign", 8) == 0) {
                sv_push(&vset, val);
            } else {
                fs_raw = val;
            }
            continue;
        }
        if (a[1] == 'F') {
            const char *val = a[2] ? a + 2 : (i + 1 < argc ? argv[++i] : NULL);
            if (!val) {
                errf("awk: option requires an argument -- 'F'\n");
                sb_free(&progsrc);
                sv_free(&vset);
                return 2;
            }
            fs_raw = val;
            continue;
        }
        if (a[1] == 'v') {
            const char *val = a[2] ? a + 2 : (i + 1 < argc ? argv[++i] : NULL);
            if (!val) {
                errf("awk: option requires an argument -- 'v'\n");
                sb_free(&progsrc);
                sv_free(&vset);
                return 2;
            }
            sv_push(&vset, val);
            continue;
        }
        if (a[1] == 'f') {
            const char *path = a[2] ? a + 2 : (i + 1 < argc ? argv[++i] : NULL);
            if (!path) {
                errf("awk: option requires an argument -- 'f'\n");
                sb_free(&progsrc);
                sv_free(&vset);
                return 2;
            }
            char *content = read_file_all("awk", path, NULL);
            if (!content) {
                sb_free(&progsrc);
                sv_free(&vset);
                return 2;
            }
            sb_add(&progsrc, content, strlen(content));
            sb_addc(&progsrc, '\n');
            has_source = 1;
            xfree(content);
            continue;
        }
        if (a[1] == 'e') {
            const char *val = a[2] ? a + 2 : (i + 1 < argc ? argv[++i] : NULL);
            if (!val) {
                errf("awk: option requires an argument -- 'e'\n");
                sb_free(&progsrc);
                sv_free(&vset);
                return 2;
            }
            sb_add(&progsrc, val, strlen(val));
            sb_addc(&progsrc, '\n');
            has_source = 1;
            continue;
        }
        errf("awk: invalid option -- '%c'\n", a[1]);
        sb_free(&progsrc);
        sv_free(&vset);
        return 2;
    }
    if (!has_source) {
        if (!prog_text) {
            errf("awk: missing program\n");
            sb_free(&progsrc);
            sv_free(&vset);
            return 2;
        }
        sb_add(&progsrc, prog_text, strlen(prog_text));
    }
    for (size_t i = 0; i < vset.count; i++) {
        char *vn = NULL, *vv = NULL;
        if (!awk_parse_assignment(vset.items[i], &vn, &vv)) {
            errf("awk: `%s' argument to `-v' not in `var=value' form\n", vset.items[i]);
            sb_free(&progsrc);
            sv_free(&vset);
            return 1;
        }
        xfree(vn);
        xfree(vv);
    }
    char *fs_val = awk_decode_escapes(fs_raw);
    const char *prog = sb_cstr(&progsrc);

    g_rules = NULL;
    g_nrules = 0;
    g_vars = NULL;
    g_nvars = 0;
    g_arrays = NULL;
    g_narrays = 0;
    g_fields = NULL;
    g_nf = 0;
    g_record = NULL;
    g_nr = g_fnr = 0;
    g_filename = NULL;
    g_exit_code = 0;
    g_next = g_nextfile = g_exit = g_break = g_continue = g_return = 0;
    g_syntax_error = 0;
    g_fatal = 0;
    g_call_depth = 0;
    g_return_val = aval_num(0);
    g_funcs = NULL;
    g_nfuncs = 0;
    g_aliases = NULL;
    g_infiles = NULL;
    g_ninfiles = 0;
    g_inpipes = NULL;
    g_ninpipes = 0;
    g_aouts = NULL;
    g_naouts = 0;
    memset(&g_main, 0, sizeof(g_main));
    g_main.arg_index = 1;

    g_rand_state = 1;
    g_rand_prev_seed = 1.0;
    awk_set_var("RSTART", aval_num(0));
    awk_set_var("RLENGTH", aval_num(0));
    awk_set_var("FS", aval_str(fs_val));
    xfree(fs_val);
    awk_set_var("OFS", aval_str(" "));
    awk_set_var("ORS", aval_str("\n"));
    awk_set_var("RS", aval_str("\n"));
    awk_set_var("RT", aval_str(""));
    awk_set_var("SUBSEP", aval_str("\034"));
    for (size_t i = 0; i < vset.count; i++) {
        char *name = NULL, *val = NULL;
        if (awk_parse_assignment(vset.items[i], &name, &val)) {
            awk_set_var(name, aval_str(val));
            xfree(name);
            xfree(val);
        }
    }
    sv_free(&vset);

    /* ARGV[0]="awk"，其余为选项之后的操作数（文件与 var=value 赋值）；ARGC 可被脚本修改。 */
    awk_array_set_str("ARGV", "0", "awk");
    int nops = argc > op_start ? argc - op_start : 0;
    for (int k = 0; k < nops; k++) {
        char key[32];
        snprintf(key, sizeof(key), "%d", k + 1);
        awk_array_set_str("ARGV", key, argv[op_start + k]);
    }
    awk_set_var("ARGC", aval_num((double)(nops + 1)));
    awk_init_environ();

    int compile_rc = compile_program(prog);
    sb_free(&progsrc);
    if (compile_rc < 0) {
        errf("awk: syntax error in program\n");
        g_fatal = 1;
        g_exit_code = 2;
    }

    g_main.saw_file = 0;
    g_main.stdin_done = 0;
    g_main.active = 0;
    g_main.owned = 0;
    g_main.h = NULL;

    for (size_t i = 0; i < g_nrules && !g_syntax_error && !g_fatal && !g_exit; i++) {
        if (g_rules[i].kind == 1) {
            run_action(g_rules[i].action);
            g_nextfile = 0;
        }
    }

    int status = 0;
    int fatal = g_fatal;
    int need_input = 0;
    for (size_t i = 0; i < g_nrules; i++)
        if (g_rules[i].kind != 1) need_input = 1;
    if (need_input && !g_exit && !g_syntax_error && !g_fatal) {
        if (awk_process_main() < 0) {
            errf("awk: %s: %s\n", g_filename ? g_filename : "-", ws_strerror());
            status = 2;
            fatal = 1;
        }
    }
    if (g_fatal) {
        status = g_exit_code ? g_exit_code : 2;
        fatal = 1;
    }

    if (!fatal && !g_syntax_error) {
        for (size_t i = 0; i < g_nrules && !g_fatal; i++) {
            if (g_rules[i].kind == 2) {
                run_action(g_rules[i].action);
                g_nextfile = 0;
            }
        }
        if (g_fatal) status = g_exit_code ? g_exit_code : 2;
    }
    if (g_syntax_error) {
        errf("awk: syntax error in program\n");
        status = 2;
    }

    /* 先关所有流（结束管道子进程、刷新文件句柄），再释放解释器状态。 */
    awk_close_all_outputs();
    awk_close_all_inputs();
    for (size_t i = 0; i < g_nfuncs; i++) {
        xfree(g_funcs[i].name);
        for (size_t k = 0; k < g_funcs[i].nparams; k++) xfree(g_funcs[i].params[k]);
        xfree(g_funcs[i].params);
        xfree(g_funcs[i].body);
    }
    xfree(g_funcs);
    while (g_aliases) {
        aalias *a = g_aliases;
        g_aliases = a->next;
        xfree(a->name);
        xfree(a->target);
        xfree(a);
    }
    aval_free(&g_return_val);
    for (size_t i = 0; i < g_nrules; i++) {
        xfree(g_rules[i].pattern);
        xfree(g_rules[i].action);
    }
    xfree(g_rules);
    for (size_t i = 0; i < g_nvars; i++) {
        xfree(g_vars[i].name);
        aval_free(&g_vars[i].v);
    }
    xfree(g_vars);
    for (size_t i = 0; i < g_narrays; i++) {
        xfree(g_arrays[i].name);
        for (size_t k = 0; k < g_arrays[i].count; k++) {
            xfree(g_arrays[i].items[k].key);
            aval_free(&g_arrays[i].items[k].v);
        }
        xfree(g_arrays[i].items);
    }
    xfree(g_arrays);
    for (int i = 0; i < g_nf; i++) xfree(g_fields[i]);
    xfree(g_fields);
    xfree(g_record);
    xfree(g_filename);
    g_filename = NULL;
    return g_syntax_error ? 2 : (g_exit_code ? g_exit_code : status);
}
