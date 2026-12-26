/* ============================================================================
 * fs.c — 文件系统类 applet（本项目最大的 applet 文件）
 *
 * 包含：basename、cat、chmod、cp、df、dirname、du、file、ln、ls、mkdir、
 *       mktemp、mv、readlink、realpath、rm、rmdir、stat、touch、tree、
 *       truncate。
 *
 * 关键设计
 *   - 路径统一先经 path_norm 转成 /c/... 形式，再转 Win32 路径；错误文案
 *     用保存下来的 Win32 码，不能在别的 API 调用之后重新 GetLastError()。
 *   - 权限相关操作遇到 ERROR_ACCESS_DENIED 时，若处于 root 上下文才允许
 *     整条命令转发给守护进程；普通 shell 只提示一次并报 Permission denied。
 *   - cp/mv 不保留 ACL，模式位落在 NTFS 备用数据流；符号链接需要开发者
 *     模式或管理员，失败时按规则降级为硬链接并告警。
 *   - 递归删除/遍历必须防重解析点成环，目录深度与条目数都有上限。
 * ==========================================================================*/
#include "shell.h"
#include "elevate.h"
#include <aclapi.h>
#include <ctype.h>
#include <time.h>
#include <winioctl.h> /* FSCTL_GET_REPARSE_POINT：readlink 要读链接自己存的目标 */

int ws_remove_tree(const char *path);

/* 权限被拒时的统一出口：有任意 sudo/su 令牌就整条命令转发给守护进程重试；
 * 没有令牌时 ws_elevate_forward 只打印一次“请使用 sudo”并返回 0，本地保持
 * 失败。这样脚本漏写 sudo 会明确失败，而不是在管理员控制台里“碰巧成功”，
 * 从而保证同一份脚本在不同机器上的行为一致。
 * 转发前会重放原始 argv，因此命令里的相对路径按当前目录解析。
 */
static int forward_denied(int argc, char **argv, int *status) {
    int rc = 1;
    if (!ws_elevate_forward(argc, argv, &rc)) return 0;
    *status = rc;
    return 1;
}

static void human_size(unsigned long long v, strbuf *out) {
    static const char *units[] = {"B", "K", "M", "G", "T", "P"};
    int u = 0;
    double d = (double)v;
    while (d >= 1024.0 && u < 5) {
        d /= 1024.0;
        u++;
    }
    if (u == 0) sb_printf(out, "%llu", v);
    else if (d < 10) sb_printf(out, "%.1f%s", d, units[u]);
    else sb_printf(out, "%.0f%s", d, units[u]);
}

/* ------------------------------------------------------------------- ls */

typedef struct {
    char *name;
    direntry e;
} lsent;

static int ls_cmp_name(const void *a, const void *b) {
    const lsent *x = (const lsent *)a, *y = (const lsent *)b;
    return strcmp(x->name, y->name);
}

static unsigned long long ls_ft64(FILETIME t) {
    return ((unsigned long long)t.dwHighDateTime << 32) | (unsigned long long)t.dwLowDateTime;
}

static int ls_cmp_time(const void *a, const void *b) {
    const lsent *x = (const lsent *)a, *y = (const lsent *)b;
    /* 100ns 精度的 FILETIME 直接比，秒级截断会让同一秒内建的文件排错 */
    unsigned long long tx = ls_ft64(x->e.mtime), ty = ls_ft64(y->e.mtime);
    if (tx != ty) return tx < ty ? 1 : -1;
    return strcmp(x->name, y->name);
}

static int ls_cmp_size(const void *a, const void *b) {
    const lsent *x = (const lsent *)a, *y = (const lsent *)b;
    if (x->e.size != y->e.size) return x->e.size < y->e.size ? 1 : -1;
    return strcmp(x->name, y->name);
}

/* Windows 没有 POSIX mode 位，只有只读/可执行这类粗粒度信息。为了 `chmod 640 f`
   之后 `stat -c %a f`、`ls -l` 能看见 640，把 chmod 的结果存进 NTFS 备用数据流
   `file:winshell.mode`（4 位八进制文本）。ADS 随文件一起重命名/删除，FAT、网络盘
   等不支持 ADS 的卷上写入会失败，此时安静退化为只读位映射。 */
#define WS_MODE_STREAM L":winshell.mode"

static wchar_t *mode_stream_path(const char *path) {
    wchar_t *w = path_to_win(path);
    if (!w) return NULL;
    /* 必须先转成绝对路径再拼数据流名：否则 "a" 这种单字母目录会变成
       "a:winshell.mode"，Windows 把 "a:" 当成盘符相对路径，写入就丢了 */
    DWORD need = GetFullPathNameW(w, 0, NULL, NULL);
    if (need == 0) {
        xfree(w);
        return NULL;
    }
    wchar_t *abs = (wchar_t *)xmalloc(((size_t)need + 16) * sizeof(wchar_t));
    if (GetFullPathNameW(w, need + 16, abs, NULL) == 0) {
        xfree(w);
        xfree(abs);
        return NULL;
    }
    xfree(w);
    ws_wcscat(abs, (size_t)need + 16, WS_MODE_STREAM);
    return abs;
}

static int mode_store_read(const char *path, unsigned *bits) {
    if (!path || !*path) return 0;
    wchar_t *full = mode_stream_path(path);
    if (!full) return 0;
    HANDLE h = CreateFileW(full, GENERIC_READ,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                           OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
    xfree(full);
    if (h == INVALID_HANDLE_VALUE) return 0;
    char buf[16];
    DWORD got = 0;
    int ok = ReadFile(h, buf, sizeof(buf) - 1, &got, NULL) != 0 && got > 0;
    CloseHandle(h);
    if (!ok) return 0;
    buf[got] = 0;
    char *end = NULL;
    unsigned long v = strtoul(buf, &end, 8);
    if (end == buf || v > 07777UL) return 0;
    *bits = (unsigned)v;
    return 1;
}

static int mode_store_write(const char *path, unsigned bits) {
    if (!path || !*path) return 0;
    wchar_t *full = mode_stream_path(path);
    if (!full) return 0;
    /* 刚建出来的目录偶尔正被索引/杀毒扫，共享冲突会持续几毫秒，重试几次即可 */
    HANDLE h = INVALID_HANDLE_VALUE;
    for (int attempt = 0; attempt < 5; attempt++) {
        h = CreateFileW(full, GENERIC_WRITE,
                        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                        CREATE_ALWAYS, FILE_FLAG_BACKUP_SEMANTICS, NULL);
        if (h != INVALID_HANDLE_VALUE) break;
        Sleep(2);
    }
    xfree(full);
    if (h == INVALID_HANDLE_VALUE) return 0;
    char buf[8];
    int n = snprintf(buf, sizeof(buf), "%04o\n", bits & 07777u);
    DWORD wrote = 0;
    int ok = n > 0 && WriteFile(h, buf, (DWORD)n, &wrote, NULL) != 0;
    CloseHandle(h);
    return ok;
}

/* the one source of truth for permission bits: ls -l, stat and chmod must agree */
static unsigned long mode_bits_of(const char *path, const direntry *e) {
    unsigned stored = 0;
    if (mode_store_read(path, &stored)) return stored & 07777UL;
    int ro = (e->attrs & FILE_ATTRIBUTE_READONLY) ? 1 : 0;
    int exe = 0;
    if (e->name) {
        const char *dot = strrchr(e->name, '.');
        if (dot && (ws_strcasecmp(dot, ".exe") == 0 || ws_strcasecmp(dot, ".bat") == 0 ||
                    ws_strcasecmp(dot, ".cmd") == 0 || ws_strcasecmp(dot, ".com") == 0))
            exe = 1;
    }
    /* 没有 ADS 记录（目录不支持 ADS，或卷不支持）时按创建默认值 + umask 推算，
       文件恒可读，可执行由扩展名或目录推断 */
    unsigned long base = e->is_dir ? (0777u & ~ws_umask_get()) : (0666u & ~ws_umask_get());
    if (ro) base &= ~0222UL;
    /* 主体总得能读（目录还要能进），其余位老老实实按 umask 推导 */
    base |= e->is_dir ? 0500UL : 0400UL;
    if (exe || e->is_dir) {
        if (base & 0400) base |= 0100;
        if (base & 0040) base |= 0010;
        if (base & 0004) base |= 0001;
    }
    return base;
}

static void mode_str(const char *path, const direntry *e, char out[12]) {
    static const char rwx[] = "rwx";
    unsigned long bits = mode_bits_of(path, e);
    out[0] = e->is_dir ? 'd' : (e->is_link ? 'l' : '-');
    for (int k = 0; k < 9; k++) out[1 + k] = (bits & (1UL << (8 - k))) ? rwx[k % 3] : '-';
    out[10] = 0;
}

static void ls_time_str(FILETIME ft, strbuf *out) {
    static const char *mon[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
    time_t t = (time_t)filetime_to_unix(ft);
    struct tm tmv;
    if (ws_localtime(&tmv, &t) != 0 || t == 0) {
        sb_adds(out, "??? ?? ??:??");
        return;
    }
    time_t now = time(NULL);
    if (t <= now && now - t < 15552000)
        sb_printf(out, "%s %2d %02d:%02d", mon[tmv.tm_mon], tmv.tm_mday, tmv.tm_hour, tmv.tm_min);
    else
        sb_printf(out, "%s %2d  %d", mon[tmv.tm_mon], tmv.tm_mday, tmv.tm_year + 1900);
}

typedef struct {
    int all, almost_all, long_fmt, one, human, recursive, dir_self, reverse, by_time,
        by_size, classify, slash, inode;
} lsopts;

static char *readlink_raw(const char *path);

static unsigned long long ls_nlink_of(const char *path) {
    wchar_t *w = path_to_win(path);
    if (!w) return 1;
    HANDLE h = CreateFileW(w, 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                           OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
    xfree(w);
    if (h == INVALID_HANDLE_VALUE) return 1;
    BY_HANDLE_FILE_INFORMATION bi;
    unsigned long long n = 1;
    if (GetFileInformationByHandle(h, &bi) && bi.nNumberOfLinks > 0)
        n = (unsigned long long)bi.nNumberOfLinks;
    CloseHandle(h);
    return n;
}

/* -F/-p 的类型后缀；与 stat / chmod 共用同一套权限位来源，避免 chmod 755
   之后 ls -F 不认可执行位的分叉。 */
static char ls_mark(const lsopts *o, const char *path, const direntry *e) {
    if (o->classify) {
        if (e->is_link) return '@';
        if (e->is_dir) return '/';
        if (mode_bits_of(path, e) & 0111UL) return '*';
        return 0;
    }
    if (o->slash && e->is_dir) return '/';
    return 0;
}

static void ls_display_name(strbuf *b, const char *name, const char *path, const direntry *e,
                            const lsopts *o, int long_fmt) {
    sb_adds(b, name);
    char m = ls_mark(o, path, e);
    if (m) sb_addc(b, m);
    if (long_fmt && e->is_link) {
        char *t = readlink_raw(path);
        if (t) {
            sb_adds(b, " -> ");
            sb_adds(b, t);
            xfree(t);
        }
    }
}

/* `ls -i` 要一个“inode 号”：Windows 没有 inode，用卷序列号 + 文件索引拼一个
   在单机上稳定且唯一的 64 位数字，语义上等价于 (dev, ino)。 */
static unsigned long long ls_file_id(const char *full) {
    wchar_t *w = path_to_win(full);
    HANDLE h = CreateFileW(w, 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                           OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
    xfree(w);
    if (h == INVALID_HANDLE_VALUE) return 0;
    BY_HANDLE_FILE_INFORMATION bi;
    unsigned long long id = 0;
    if (GetFileInformationByHandle(h, &bi)) {
        id = ((unsigned long long)bi.nFileIndexHigh << 32) | bi.nFileIndexLow;
        id ^= (unsigned long long)bi.dwVolumeSerialNumber * 1000003ULL;
    }
    CloseHandle(h);
    return id;
}

/* multi-column output should fill the real window, not a guessed 80 columns */
static size_t ls_term_width(void) {
    CONSOLE_SCREEN_BUFFER_INFO info;
    if (!ws_io) return 80;
    if (GetConsoleScreenBufferInfo(ws_io->outh, &info)) {
        int w = info.srWindow.Right - info.srWindow.Left + 1;
        if (w >= 20) return (size_t)w;
    }
    return 80;
}

static int ls_one_dir(const char *path, lsopts *o, int header) {
    diriter it;
    if (dir_open(&it, path) < 0) {
        errf("ls: cannot access '%s': %s\n", path, ws_strerror());
        return 1;
    }
    lsent *ents = NULL;
    size_t n = 0, cap = 0;
    direntry e;
    while (dir_next(&it, &e) > 0) {
        if (!o->all && !o->almost_all) {
            if (e.name[0] == '.') {
                xfree(e.name);
                continue;
            }
        }
        if (n == cap) {
            cap = cap ? cap * 2 : 64;
            ents = (lsent *)xrealloc(ents, cap * sizeof(lsent));
        }
        ents[n].name = e.name;
        ents[n].e = e;
        n++;
    }
    dir_close(&it);

    if (o->all) {
        /* add . and .. as synthetic entries */
        for (int k = 0; k < 2; k++) {
            if (n == cap) {
                cap = cap ? cap * 2 : 64;
                ents = (lsent *)xrealloc(ents, cap * sizeof(lsent));
            }
            direntry de;
            memset(&de, 0, sizeof(de));
            /* 合成条目也要带真实元数据：GNU ls 的 . 和 .. 显示目录自己的
               大小/时间，而不是 `??? ?? ??:??`。这里分别查询当前目录和父
               目录；查询失败时保留零值，由 ls_time_str 打印占位符。 */
            char *dotpath = (k == 0) ? xstrdup(path) : path_join(path, "..");
            if (dotpath && ws_entry_info(dotpath, &de) < 0) {
                memset(&de, 0, sizeof(de));
                de.is_dir = 1;
                de.attrs = FILE_ATTRIBUTE_DIRECTORY;
            }
            xfree(dotpath);
            de.name = xstrdup(k == 0 ? "." : "..");
            de.is_dir = 1;
            /* 目录的“大小”在 Windows 上是目录索引的字节数（常见 8192、
               数 MB），与 GNU ls 显示的 4096/0 差异很大；合成条目只借时间，
               大小归零，避免 `total` 被目录元数据撑大。 */
            de.size = 0;
            ents[n].name = de.name;
            ents[n].e = de;
            n++;
        }
    }

    if (o->by_time) qsort(ents, n, sizeof(lsent), ls_cmp_time);
    else if (o->by_size) qsort(ents, n, sizeof(lsent), ls_cmp_size);
    else qsort(ents, n, sizeof(lsent), ls_cmp_name);
    if (o->reverse) {
        for (size_t i = 0; i < n / 2; i++) {
            lsent tmp = ents[i];
            ents[i] = ents[n - 1 - i];
            ents[n - 1 - i] = tmp;
        }
    }

    if (header) outf("%s:\n", path);

    if (o->long_fmt) {
        /* GNU "total" counts allocated 1 KiB blocks, i.e. the same 4 KiB cluster
           rounding that stat reports through st_blocks */
        unsigned long long total_k = 0;
        for (size_t i = 0; i < n; i++) total_k += ((ents[i].e.size + 4095) / 4096) * 4;
        outf("total %llu\n", total_k);
        /* 列宽取本目录里最长的 owner/group/size，GNU ls 就是这么排的 */
        size_t uw = strlen(ws_user_name()), gw = strlen(ws_group_name()), sw = 0;
        for (size_t i = 0; i < n; i++) {
            char buf[32];
            if (o->human) {
                strbuf h;
                sb_init(&h);
                human_size(ents[i].e.size, &h);
                if (h.len > sw) sw = h.len;
                sb_free(&h);
            } else {
                int l = snprintf(buf, sizeof buf, "%llu", ents[i].e.size);
                if ((size_t)l > sw) sw = (size_t)l;
            }
        }
        if (sw < 1) sw = 1;
        for (size_t i = 0; i < n; i++) {
            char mode[12];
            char *full = path_join(path, ents[i].name);
            mode_str(full, &ents[i].e, mode);
            unsigned long long nlink = ls_nlink_of(full);
            strbuf disp;
            sb_init(&disp);
            ls_display_name(&disp, ents[i].name, full, &ents[i].e, o, 1);
            strbuf t;
            sb_init(&t);
            ls_time_str(ents[i].e.mtime, &t);
            strbuf sz;
            sb_init(&sz);
            if (o->human) human_size(ents[i].e.size, &sz);
            else sb_printf(&sz, "%llu", ents[i].e.size);
            if (o->inode) {
                outf("%9llu ", ls_file_id(full));
            }
            outf("%s %llu %-*s %-*s %*s %s %s\n", mode, nlink, (int)uw, ws_user_name(), (int)gw,
                 ws_group_name(), (int)sw, sb_cstr(&sz), sb_cstr(&t), sb_cstr(&disp));
            xfree(full);
            sb_free(&t);
            sb_free(&sz);
            sb_free(&disp);
        }
    } else if (o->one || !fs_is_stdout_console()) {
        for (size_t i = 0; i < n; i++) {
            char *full = path_join(path, ents[i].name);
            if (o->inode) outf("%9llu ", ls_file_id(full));
            out(ents[i].name);
            char m = ls_mark(o, full, &ents[i].e);
            if (m) {
                char mb[2] = {m, 0};
                out(mb);
            }
            xfree(full);
            out("\n");
        }
    } else {
        size_t width = 0;
        for (size_t i = 0; i < n; i++) {
            size_t l = strlen(ents[i].name) + 2;
            if (l > width) width = l;
        }
        size_t term = ls_term_width();
        size_t cols = width ? (term / width) : 1;
        if (cols < 1) cols = 1;
        size_t rows = (n + cols - 1) / cols;
        for (size_t r = 0; r < rows; r++) {
            for (size_t c = 0; c < cols; c++) {
                size_t idx = c * rows + r;
                if (idx >= n) continue;
                const char *nm = ents[idx].name;
                size_t l = strlen(nm);
                char *full = path_join(path, nm);
                char m = ls_mark(o, full, &ents[idx].e);
                xfree(full);
                out(nm);
                if (m) {
                    char mb[2] = {m, 0};
                    out(mb);
                    l++;
                }
                if (c + 1 < cols && idx + rows < n) {
                    for (size_t k = l; k < width; k++) out(" ");
                } else {
                    out("\n");
                }
            }
        }
    }

    int status = 0;
    if (o->recursive) {
        for (size_t i = 0; i < n; i++) {
            if (!ents[i].e.is_dir || ents[i].e.is_link) continue;
            if (strcmp(ents[i].name, ".") == 0 || strcmp(ents[i].name, "..") == 0) continue;
            char *sub = path_join(path, ents[i].name);
            out("\n");
            status |= ls_one_dir(sub, o, header);
            xfree(sub);
        }
    }
    for (size_t i = 0; i < n; i++) xfree(ents[i].name);
    if (ents) xfree(ents);
    return status;
}

/* ls — 列出目录内容。
 * 用法：ls [-alhRt] [路径...]
 * 要点：不显示 ACL；符号链接以 -> 标注目标。
 */
static const lsopts *g_ls_operand_opts;
static int ls_operand_cmp(const void *a, const void *b) {
    const char *pa = *(const char *const *)a;
    const char *pb = *(const char *const *)b;
    const lsopts *o = g_ls_operand_opts;
    if (o && (o->by_time || o->by_size)) {
        direntry ea, eb;
        memset(&ea, 0, sizeof ea);
        memset(&eb, 0, sizeof eb);
        int ha = ws_entry_info(pa, &ea) == 0;
        int hb = ws_entry_info(pb, &eb) == 0;
        if (ha && hb) {
            int c = 0;
            if (o->by_time) {
                unsigned long long ta = ls_ft64(ea.mtime), tb = ls_ft64(eb.mtime);
                if (ta != tb) c = ta < tb ? 1 : -1;
            } else if (ea.size != eb.size) {
                c = ea.size < eb.size ? 1 : -1;
            }
            if (c != 0) return c;
        }
    }
    return strcmp(pa, pb);
}

int applet_ls(int argc, char **argv) {
    lsopts o;
    memset(&o, 0, sizeof(o));
    int i = 1;
    for (; i < argc; i++) {
        if (argv[i][0] != '-' || !argv[i][1]) break;
        if (strcmp(argv[i], "--") == 0) {
            i++;
            break;
        }
        if (strncmp(argv[i], "--color", 7) == 0) continue; /* 本实现无着色，忽略 */
        for (const char *p = argv[i] + 1; *p; p++) {
            switch (*p) {
            case 'a': o.all = 1; break;
            case 'A': o.almost_all = 1; break;
            case 'l': o.long_fmt = 1; break;
            case '1': o.one = 1; break;
            case 'h': o.human = 1; break;
            case 'R': o.recursive = 1; break;
            case 'd': o.dir_self = 1; break;
            case 'r': o.reverse = 1; break;
            case 't': o.by_time = 1; break;
            case 'i': o.inode = 1; break;
            case 'S': o.by_size = 1; break;
            case 'F': o.classify = 1; break;
            case 'p': o.slash = 1; break;
            case 'C': o.one = 0; break;
            default:
                errf("ls: invalid option -- '%c'\n", *p);
                return 2;
            }
        }
    }
    int status = 0;
    if (i >= argc) {
        return ls_one_dir(".", &o, o.recursive);
    }
    int multi = (argc - i) > 1;
    /* GNU 在 -R 时给每个目录都打一行 "dir:" 头，即使只给了一个目录 */
    int header = multi || o.recursive;
    int printed = 0;
    int nops = argc - i;
    char **ord = (char **)xmalloc((size_t)nops * sizeof(char *));
    for (int k = 0; k < nops; k++) ord[k] = argv[i + k];
    if (nops > 1) {
        g_ls_operand_opts = &o;
        qsort(ord, (size_t)nops, sizeof(char *), ls_operand_cmp);
        g_ls_operand_opts = NULL;
    }
    if (o.reverse) {
        for (int a = 0, b = nops - 1; a < b; a++, b--) {
            char *tmp = ord[a];
            ord[a] = ord[b];
            ord[b] = tmp;
        }
    }
    /* GNU ls：多个操作数时先列普通文件，再列目录（目录各自带 "dir:" 头） */
    for (int phase = 0; phase < 2; phase++) {
        if (o.dir_self && phase) break;
        for (int k = 0; k < nops; k++) {
            const char *path = ord[k];
            direntry probe;
            int have = (ws_entry_info(path, &probe) == 0);
            if (!o.dir_self) {
                if (phase == 0 && !(have && !probe.is_dir)) continue;
                if (phase == 1 && have && !probe.is_dir) continue;
            }
        if (o.dir_self) {
            if (!have) {
                errf("ls: cannot access '%s': No such file or directory\n", path);
                status = 2;
                continue;
            }
            if (o.long_fmt) {
                char mode[12];
                probe.name = path_basename(path);
                mode_str(path, &probe, mode);
                strbuf t, sz, disp;
                sb_init(&t);
                sb_init(&sz);
                sb_init(&disp);
                ls_time_str(probe.mtime, &t);
                if (o.human) human_size(probe.size, &sz);
                else sb_printf(&sz, "%llu", probe.size);
                ls_display_name(&disp, path, path, &probe, &o, 1);
                outf("%s %llu %s %s %s %s %s\n", mode, ls_nlink_of(path), ws_user_name(),
                     ws_group_name(), sb_cstr(&sz), sb_cstr(&t), sb_cstr(&disp));
                sb_free(&t);
                sb_free(&sz);
                sb_free(&disp);
                xfree(probe.name);
            } else {
                out(path);
                char m = ls_mark(&o, path, &probe);
                if (m) {
                    char mb[2] = {m, 0};
                    out(mb);
                }
                out("\n");
            }
            printed = 1;
            continue;
        }
        if (have && !probe.is_dir) {
            /* a plain file argument is listed on its own, like GNU ls */
            if (o.inode) outf("%9llu ", ls_file_id(path));
            if (o.long_fmt) {
                char mode[12];
                probe.name = path_basename(path);
                mode_str(path, &probe, mode);
                strbuf t, sz, disp;
                sb_init(&t);
                sb_init(&sz);
                sb_init(&disp);
                ls_time_str(probe.mtime, &t);
                if (o.human) human_size(probe.size, &sz);
                else sb_printf(&sz, "%llu", probe.size);
                ls_display_name(&disp, path, path, &probe, &o, 1);
                outf("%s %llu %s %s %s %s %s\n", mode, ls_nlink_of(path), ws_user_name(),
                     ws_group_name(), sb_cstr(&sz), sb_cstr(&t), sb_cstr(&disp));
                sb_free(&t);
                sb_free(&sz);
                sb_free(&disp);
                xfree(probe.name);
            } else {
                out(path);
                char m = ls_mark(&o, path, &probe);
                if (m) {
                    char mb[2] = {m, 0};
                    out(mb);
                }
                out("\n");
            }
            printed = 1;
            continue;
        }
        /* a missing operand (an unmatched glob arrives here literally too) is
           "serious trouble" for GNU ls: exit status 2, not 1 */
        if (!have) {
            errf("ls: cannot access '%s': No such file or directory\n", path);
            status = 2;
            continue;
        }
        if (printed) out("\n");
        status |= ls_one_dir(path, &o, header);
        printed = 1;
        }
    }
    xfree(ord);
    return status;
}

/* cat — 把文件连接到标准输出。
 * 用法：cat [文件...]
 * 要点：无文件或 - 读标准输入；二进制安全，不做 CRLF 转换。
 */

int applet_cat(int argc, char **argv) {
    int number = 0, nonblank = 0, squeeze = 0, show_ends = 0, show_tabs = 0;
    int show_nonprint = 0;
    int i = 1;
    for (; i < argc; i++) {
        if (argv[i][0] != '-' || !argv[i][1]) break;
        if (strcmp(argv[i], "--") == 0) {
            i++;
            break;
        }
        for (const char *p = argv[i] + 1; *p; p++) {
            switch (*p) {
            case 'n': number = 1; break;
            case 'b': nonblank = 1; number = 1; break;
            case 's': squeeze = 1; break;
            case 'E': show_ends = 1; break;
            case 'T': show_tabs = 1; break;
            case 'v': show_nonprint = 1; break;
            case 'e': show_ends = 1; show_nonprint = 1; break;
            case 't': show_tabs = 1; show_nonprint = 1; break;
            case 'A': show_ends = 1; show_tabs = 1; show_nonprint = 1; break;
            case 'u': break; /* unbuffered: this build writes straight through */
            default:
                errf("cat: invalid option -- '%c'\n", *p);
                return 1;
            }
        }
    }
    int status = 0;
    int line_no = 1;
    int prev_blank = 0;
    int at_line_start = 1;
    do {
        HANDLE h;
        const char *path = (i < argc) ? argv[i] : "-";
        if (fs_open_read(path, &h) < 0) {
            errf("cat: %s: %s\n", path, ws_strerror());
            status = 1;
            i++;
            continue;
        }
        {
            BY_HANDLE_FILE_INFORMATION in_bi, out_bi;
            if (GetFileInformationByHandle(h, &in_bi) &&
                GetFileInformationByHandle(ws_io->outh, &out_bi) &&
                in_bi.dwVolumeSerialNumber == out_bi.dwVolumeSerialNumber &&
                in_bi.nFileIndexHigh == out_bi.nFileIndexHigh &&
                in_bi.nFileIndexLow == out_bi.nFileIndexLow) {
                errf("cat: %s: input file is output file\n", path);
                if (h != ws_io->in) fs_close(h);
                status = 1;
                i++;
                continue;
            }
        }
        /* Stream instead of slurping: `cat huge | head -n 1` must notice that
           its reader is gone (and Windows reports that as a failed write, so
           the only way to see it is to write while reading). */
        char *chunk = (char *)xmalloc(65536);
        strbuf o;
        sb_init(&o);
        for (;;) {
            size_t got = 0;
            int rc = fs_read_chunk(h, chunk, 65536, &got);
            if (rc < 0) {
                if (!ws_cancel_requested()) {
                    errf("cat: %s: %s\n", path, ws_strerror());
                    status = 1;
                }
                break;
            }
            if (rc == 0) break;
            for (size_t k = 0; k < got; k++) {
                char c = chunk[k];
                if (at_line_start) {
                    int blank = (c == '\n');
                    if (squeeze && blank && prev_blank) {
                        at_line_start = 1;
                        continue;
                    }
                    prev_blank = blank;
                    if (number && (!nonblank || !blank)) sb_printf(&o, "%6d\t", line_no++);
                    at_line_start = 0;
                }
                if (c == '\n') {
                    if (show_ends) sb_addc(&o, '$');
                    sb_addc(&o, '\n');
                    at_line_start = 1;
                } else if (c == '\t' && show_tabs) {
                    sb_adds(&o, "^I");
                } else if (show_nonprint && c != '\t' && c != '\n' &&
                           ((unsigned char)c < 32 || c == 127 || (unsigned char)c >= 128)) {
                    /* -v: control bytes as ^X, high bytes as M-X */
                    unsigned char uc = (unsigned char)c;
                    if (uc >= 128) {
                        sb_adds(&o, "M-");
                        uc = (unsigned char)(uc - 128);
                    }
                    if (uc < 32) {
                        sb_addc(&o, '^');
                        sb_addc(&o, (char)(uc + 64));
                    } else if (uc == 127) {
                        sb_adds(&o, "^?");
                    } else {
                        sb_addc(&o, (char)uc);
                    }
                } else {
                    sb_addc(&o, c);
                }
            }
            if (o.len) io_write(ws_io, 0, o.data, o.len);
            o.len = 0;
            if (ws_pipe_broken() || ws_cancel_requested()) break;
        }
        sb_free(&o);
        xfree(chunk);
        if (h != ws_io->in) fs_close(h);
        /* 141 = 128 + SIGPIPE, 130 = 128 + SIGINT: the statuses a Linux
           `cat` would have died with */
        if (ws_pipe_broken()) {
            status = 141;
            i = argc;
            break;
        }
        if (ws_cancel_requested()) {
            status = 130;
            i = argc;
            break;
        }
        i++;
    } while (i < argc);
    return status;
}

/* ------------------------------------------------------------------- cp */

static char *readlink_raw(const char *path);

/* -P/-d：复制符号链接本身，而不是跟随它把目标内容写成普通文件 */
static int copy_symlink_file(const char *src, const char *dst, int verbose) {
    char *target = readlink_raw(src);
    if (!target) {
        errf("cp: cannot read symbolic link '%s'\n", src);
        return -1;
    }
    wchar_t *wt = path_to_win(target);
    wchar_t *wd = path_to_win(dst);
    if (!wt || !wd) {
        xfree(target);
        xfree(wt);
        xfree(wd);
        errf("cp: invalid path\n");
        return -1;
    }
    if (GetFileAttributesW(wd) != INVALID_FILE_ATTRIBUTES) DeleteFileW(wd);
    BOOL ok = CreateSymbolicLinkW(wd, wt, 0x2 /* ALLOW_UNPRIVILEGED_CREATE */);
    if (!ok) {
        DWORD attr = GetFileAttributesW(wd);
        if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_REPARSE_POINT)) ok = TRUE;
    }
    DWORD err = GetLastError();
    xfree(target);
    xfree(wt);
    xfree(wd);
    if (!ok) {
        errf("cp: cannot create symbolic link '%s': %s\n", dst,
             err == 1314 ? "Operation not permitted" : ws_strerror());
        return -1;
    }
    if (verbose) outf("'%s' -> '%s'\n", src, dst);
    return 0;
}

static int copy_file(const char *src, const char *dst, int force, int preserve, int verbose,
                     int update) {
    wchar_t *ws = path_to_win(src);
    wchar_t *wd = path_to_win(dst);
    if (!ws || !wd) {
        xfree(ws);
        xfree(wd);
        errf("cp: invalid path\n");
        return -1;
    }
    int fresh = GetFileAttributesW(wd) == INVALID_FILE_ATTRIBUTES;
    if (update && !fresh) {
        /* -u：目标不比源旧就不动它 */
        HANDLE hs = CreateFileW(ws, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                NULL, OPEN_EXISTING, 0, NULL);
        HANDLE hd = CreateFileW(wd, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                NULL, OPEN_EXISTING, 0, NULL);
        int skip = 0;
        if (hs != INVALID_HANDLE_VALUE && hd != INVALID_HANDLE_VALUE) {
            FILETIME sc, sa, sw, dc, da, dw;
            if (GetFileTime(hs, &sc, &sa, &sw) && GetFileTime(hd, &dc, &da, &dw) &&
                CompareFileTime(&sw, &dw) <= 0)
                skip = 1;
        }
        if (hs != INVALID_HANDLE_VALUE) CloseHandle(hs);
        if (hd != INVALID_HANDLE_VALUE) CloseHandle(hd);
        if (skip) {
            xfree(ws);
            xfree(wd);
            return 0;
        }
    }
    BOOL ok = CopyFileW(ws, wd, FALSE);
    DWORD err = GetLastError();
    if (!ok && (err == ERROR_ALREADY_EXISTS || err == ERROR_ACCESS_DENIED)) {
        SetFileAttributesW(wd, FILE_ATTRIBUTE_NORMAL);
        ok = CopyFileW(ws, wd, FALSE);
        err = GetLastError();
    }
    if (!ok) {
        xfree(ws);
        xfree(wd);
        errf("cp: cannot create regular file '%s': %s\n", dst, err == ERROR_ACCESS_DENIED
                                                                  ? "Permission denied"
                                                                  : "No such file or directory");
        return -1;
    }
    if (!preserve && fresh) ws_umask_apply(dst);
    if (preserve) {
        HANDLE hs = CreateFileW(ws, GENERIC_READ,
                                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                NULL, OPEN_EXISTING, 0, NULL);
        HANDLE hd = CreateFileW(wd, FILE_WRITE_ATTRIBUTES,
                                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                NULL, OPEN_EXISTING, 0, NULL);
        if (hs != INVALID_HANDLE_VALUE && hd != INVALID_HANDLE_VALUE) {
            FILETIME ct, at, wt;
            if (GetFileTime(hs, &ct, &at, &wt)) SetFileTime(hd, &ct, &at, &wt);
        }
        if (hs != INVALID_HANDLE_VALUE) CloseHandle(hs);
        if (hd != INVALID_HANDLE_VALUE) CloseHandle(hd);
    }
    xfree(ws);
    xfree(wd);
    if (verbose) outf("'%s' -> '%s'\n", src, dst);
    return 0;
}

static int copy_tree(const char *src, const char *dst, int force, int preserve, int verbose, int update);

static int copy_into_dir(const char *src, const char *dir, int force, int preserve, int verbose, int update) {
    char *name = path_basename(src);
    char *target = path_join(dir, name);
    int rc;
    if (ws_is_dir(src)) rc = copy_tree(src, target, force, preserve, verbose, update);
    else rc = copy_file(src, target, force, preserve, verbose, update);
    xfree(name);
    xfree(target);
    return rc;
}

static int copy_tree(const char *src, const char *dst, int force, int preserve, int verbose, int update) {
    /* 目录联接/符号链接只复制链接本身（交给 CopyFileW，失败就报错），
       不跟进去递归：指回祖先的 junction 会造成无限递归和栈耗尽。 */
    wchar_t *wsrc = path_to_win(src);
    DWORD attrs = wsrc ? GetFileAttributesW(wsrc) : INVALID_FILE_ATTRIBUTES;
    xfree(wsrc);
    if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_REPARSE_POINT))
        return copy_file(src, dst, force, preserve, verbose, update);
    if (!ws_is_dir(src)) return copy_file(src, dst, force, preserve, verbose, update);
    wchar_t *wd = path_to_win(dst);
    if (!wd) {
        errf("cp: invalid path '%s'\n", dst);
        return -1;
    }
    if (!CreateDirectoryW(wd, NULL)) {
        DWORD err = GetLastError();
        if (err != ERROR_ALREADY_EXISTS) {
            xfree(wd);
            errf("cp: cannot create directory '%s': %s\n", dst, ws_strerror());
            return -1;
        }
    }
    xfree(wd);
    if (verbose) outf("'%s' -> '%s'\n", src, dst);
    diriter it;
    if (dir_open(&it, src) < 0) return -1;
    direntry e;
    int rc = 0;
    while (dir_next(&it, &e) > 0) {
        if (strcmp(e.name, ".") == 0 || strcmp(e.name, "..") == 0) {
            xfree(e.name);
            continue;
        }
        char *s = path_join(src, e.name);
        char *d = path_join(dst, e.name);
        if (e.is_dir && !e.is_link) rc |= copy_tree(s, d, force, preserve, verbose, update);
        else rc |= copy_file(s, d, force, preserve, verbose, update);
        xfree(s);
        xfree(d);
        xfree(e.name);
    }
    dir_close(&it);
    return rc ? -1 : 0;
}

/* cp — 复制文件或目录。
 * 用法：cp [-r] [-f] 源... 目标
 * 要点：不保留 ACL；目录需 -r。
 */
int applet_cp(int argc, char **argv) {
    int recursive = 0, force = 0, preserve = 0, verbose = 0, no_clobber = 0, update = 0;
    int deref = 1, no_target_dir = 0;
    const char *target_dir = NULL;
    int i = 1;
    for (; i < argc; i++) {
        const char *a = argv[i];
        if (a[0] != '-' || !a[1]) break;
        if (strcmp(a, "--") == 0) {
            i++;
            break;
        }
        if (strcmp(a, "--target-directory") == 0 && i + 1 < argc) {
            target_dir = argv[++i];
            continue;
        }
        if (strncmp(a, "--target-directory=", 19) == 0) {
            target_dir = a + 19;
            continue;
        }
        if (strcmp(a, "--no-dereference") == 0) { deref = 0; continue; }
        if (strcmp(a, "--dereference") == 0) { deref = 1; continue; }
        if (strcmp(a, "--no-target-directory") == 0) { no_target_dir = 1; continue; }
        if (a[0] == '-' && a[1] == 't' && a[2]) {
            target_dir = a + 2;
            continue;
        }
        if (a[0] == '-' && a[1] == 't' && !a[2]) {
            if (i + 1 >= argc) {
                errf("cp: option requires an argument -- 't'\n");
                return 1;
            }
            target_dir = argv[++i];
            continue;
        }
        for (const char *p = a + 1; *p; p++) {
            switch (*p) {
            case 'r':
            case 'R': recursive = 1; break;
            case 'a': recursive = 1; preserve = 1; deref = 0; break;
            case 'f': force = 1; break;
            case 'p': preserve = 1; break;
            case 'v': verbose = 1; break;
            case 'n': no_clobber = 1; break;
            case 'u': update = 1; break;
            case 'P': deref = 0; break;
            case 'L': deref = 1; break;
            case 'd': deref = 0; preserve = 1; break;
            case 'T': no_target_dir = 1; break;
            case 'i': break;
            default:
                errf("cp: invalid option -- '%c'\n", *p);
                return 1;
            }
        }
    }
    if (argc - i < 1) {
        errf("cp: missing file operand\n");
        return 1;
    }
    const char *dst;
    int src_begin = i, src_end;
    int dst_is_dir;
    if (target_dir) {
        dst = target_dir;
        src_end = argc;
        dst_is_dir = ws_is_dir(dst);
        if (!dst_is_dir) {
            errf("cp: target directory '%s': No such file or directory\n", dst);
            return 1;
        }
    } else {
        if (argc - i < 2) {
            errf("cp: missing destination file operand after '%s'\n", argv[i]);
            return 1;
        }
        dst = argv[argc - 1];
        src_end = argc - 1;
        dst_is_dir = no_target_dir ? 0 : ws_is_dir(dst);
        if (src_end - src_begin > 1 && !ws_is_dir(dst)) {
            errf("cp: target '%s' is not a directory\n", dst);
            return 1;
        }
    }
    int status = 0;
    for (int k = src_begin; k < src_end; k++) {
        const char *src = argv[k];
        char *lt = readlink_raw(src);
        int is_link = lt != NULL;
        xfree(lt);
        if (is_link && !deref) {
            int rc;
            if (dst_is_dir) {
                char *base = path_basename(src);
                char *target = path_join(dst, base);
                xfree(base);
                rc = copy_symlink_file(src, target, verbose);
                xfree(target);
            } else {
                rc = copy_symlink_file(src, dst, verbose);
            }
            if (rc < 0) status = 1;
            continue;
        }
        if (!ws_file_exists(src)) {
            errf("cp: cannot stat '%s': No such file or directory\n", src);
            status = 1;
            continue;
        }
        if (!recursive && ws_is_dir(src)) {
            errf("cp: -r not specified; omitting directory '%s'\n", src);
            status = 1;
            continue;
        }
        if (no_clobber) {
            char *base = dst_is_dir ? path_basename(src) : NULL;
            char *target = dst_is_dir ? path_join(dst, base) : xstrdup(dst);
            xfree(base);
            int exists = ws_file_exists(target);
            xfree(target);
            if (exists) continue;
        }
        int rc;
        if (dst_is_dir) rc = copy_into_dir(src, dst, !no_clobber, preserve, verbose, update);
        else if (ws_is_dir(src)) rc = copy_tree(src, dst, force, preserve, verbose, update);
        else rc = copy_file(src, dst, force, preserve, verbose, update);
        if (rc < 0) status = 1;
    }
    return status;
}

/* mv — 移动或改名。
 * 用法：mv 源... 目标
 * 要点：跨卷时退化为复制后删除。
 */

int applet_mv(int argc, char **argv) {
    int force = 0, verbose = 0, no_clobber = 0;
    const char *target_dir = NULL;
    int i = 1;
    for (; i < argc; i++) {
        const char *a = argv[i];
        if (a[0] != '-' || !a[1]) break;
        if (strcmp(a, "--") == 0) {
            i++;
            break;
        }
        if (strcmp(a, "--target-directory") == 0 && i + 1 < argc) {
            target_dir = argv[++i];
            continue;
        }
        if (strncmp(a, "--target-directory=", 19) == 0) {
            target_dir = a + 19;
            continue;
        }
        if (a[0] == '-' && a[1] == 't' && a[2]) {
            target_dir = a + 2;
            continue;
        }
        if (a[0] == '-' && a[1] == 't' && !a[2]) {
            if (i + 1 >= argc) {
                errf("mv: option requires an argument -- 't'\n");
                return 1;
            }
            target_dir = argv[++i];
            continue;
        }
        for (const char *p = a + 1; *p; p++) {
            switch (*p) {
            case 'f': force = 1; break;
            case 'v': verbose = 1; break;
            case 'n': no_clobber = 1; break;
            case 'i': break;
            default:
                errf("mv: invalid option -- '%c'\n", *p);
                return 1;
            }
        }
    }
    const char *dst;
    int src_begin = i, src_end;
    int dst_is_dir;
    if (target_dir) {
        dst = target_dir;
        src_end = argc;
    } else {
        if (argc - i < 2) {
            errf("mv: missing file operand\n");
            return 1;
        }
        dst = argv[argc - 1];
        src_end = argc - 1;
    }
    dst_is_dir = ws_is_dir(dst);
    if (target_dir && !dst_is_dir) {
        errf("mv: target directory '%s': No such file or directory\n", dst);
        return 1;
    }
    if (!target_dir && src_end - src_begin > 1 && !dst_is_dir) {
        errf("mv: target '%s' is not a directory\n", dst);
        return 1;
    }
    int status = 0;
    for (int k = src_begin; k < src_end; k++) {
        const char *src = argv[k];
        /* Same ownership rule as cp above: release the temporary basename. */
        char *base = dst_is_dir ? path_basename(src) : NULL;
        char *target = dst_is_dir ? path_join(dst, base) : xstrdup(dst);
        xfree(base);
        if (no_clobber && ws_file_exists(target)) {
            xfree(target);
            continue;
        }
        wchar_t *ws = path_to_win(src);
        wchar_t *wt = path_to_win(target);
        DWORD flags = force ? MOVEFILE_REPLACE_EXISTING : 0;
        BOOL ok = MoveFileExW(ws, wt, flags);
        if (!ok) {
            DWORD err = GetLastError();
            if (err == ERROR_ALREADY_EXISTS && !force) {
                errf("mv: cannot move '%s' to '%s': File exists\n", src, target);
                status = 1;
            } else if (err == ERROR_ACCESS_DENIED && forward_denied(argc, argv, &status)) {
                xfree(ws);
                xfree(wt);
                xfree(target);
                return status;
            } else {
                int rc = ws_is_dir(src) ? copy_tree(src, target, 1, 1, 0, 0)
                                        : copy_file(src, target, 1, 1, 0, 0);
                if (rc == 0) {
                    if (ws_is_dir(src)) {
                        ws_remove_tree(src);
                    } else {
                        DeleteFileW(ws);
                    }
                    ok = TRUE;
                } else {
                    status = 1;
                }
            }
        }
        xfree(ws);
        xfree(wt);
        if (ok && verbose) outf("'%s' -> '%s'\n", src, target);
        xfree(target);
    }
    return status;
}

/* ------------------------------------------------------------------- rm */

/* clear the read-only bit without dropping the directory attribute: passing
   FILE_ATTRIBUTE_NORMAL for a directory makes the call fail outright */
static void clear_readonly(const wchar_t *w) {
    DWORD attr = GetFileAttributesW(w);
    if (attr == INVALID_FILE_ATTRIBUTES) return;
    if (attr & FILE_ATTRIBUTE_READONLY) SetFileAttributesW(w, attr & ~FILE_ATTRIBUTE_READONLY);
}

int ws_remove_tree(const char *path) {
    wchar_t *wroot = path_to_win(path);
    DWORD root_attrs = wroot ? GetFileAttributesW(wroot) : INVALID_FILE_ATTRIBUTES;
    if (root_attrs != INVALID_FILE_ATTRIBUTES &&
        (root_attrs & FILE_ATTRIBUTE_REPARSE_POINT)) {
        BOOL ok = RemoveDirectoryW(wroot);
        if (!ok) {
            clear_readonly(wroot);
            ok = RemoveDirectoryW(wroot);
        }
        if (!ok) ok = DeleteFileW(wroot);
        xfree(wroot);
        return ok ? 0 : -1;
    }
    xfree(wroot);
    diriter it;
    if (dir_open(&it, path) < 0) return -1;
    direntry e;
    while (dir_next(&it, &e) > 0) {
        if (strcmp(e.name, ".") == 0 || strcmp(e.name, "..") == 0) {
            xfree(e.name);
            continue;
        }
        char *sub = path_join(path, e.name);
        if (e.is_dir && !e.is_link) ws_remove_tree(sub);
        else if (e.is_dir) {
            /* 目录链接：只删链接本身；DeleteFileW 对目录会失败 */
            wchar_t *w = path_to_win(sub);
            if (!RemoveDirectoryW(w)) {
                clear_readonly(w);
                RemoveDirectoryW(w);
            }
            xfree(w);
        } else {
            wchar_t *w = path_to_win(sub);
            if (!DeleteFileW(w)) {
                clear_readonly(w);
                DeleteFileW(w);
            }
            xfree(w);
        }
        xfree(sub);
        xfree(e.name);
    }
    dir_close(&it);
    wchar_t *w = path_to_win(path);
    BOOL ok = RemoveDirectoryW(w);
    if (!ok) {
        clear_readonly(w);
        ok = RemoveDirectoryW(w);
    }
    xfree(w);
    return ok ? 0 : -1;
}

/* -i：一次问一个文件，从 stdin 读一行（不预先吞掉后面的输入） */
static int rm_confirm(const char *kind, const char *path) {
    /* per-thread buffer: `rm -i` in two pipeline stages must not share a
       read-ahead cursor, and the applet may run on any stage thread */
    static WS_THREAD_LOCAL char buf[512];
    static WS_THREAD_LOCAL size_t len, pos;
    static WS_THREAD_LOCAL int eof;
    errf("rm: remove %s '%s'? ", kind, path);
    if (pos >= len && !eof) {
        size_t got = 0;
        if (fs_read_chunk(ws_io->in, buf, sizeof buf, &got) != 0 || got == 0) eof = 1;
        len = got;
        pos = 0;
    }
    while (pos < len && (buf[pos] == ' ' || buf[pos] == '\t')) pos++;
    if (pos >= len) return 0;
    int yes = (buf[pos] == 'y' || buf[pos] == 'Y');
    while (pos < len && buf[pos] != '\n') pos++;
    if (pos < len) pos++;
    return yes;
}

/* rm — 删除文件或目录。
 * 用法：rm [-rf] 路径...
 * 要点：-r 删除目录树，不进回收站。
 */
int applet_rm(int argc, char **argv) {
    int recursive = 0, force = 0, verbose = 0, dir_ok = 0, interactive = 0;
    int i = 1;
    for (; i < argc; i++) {
        if (argv[i][0] != '-' || !argv[i][1]) break;
        if (strcmp(argv[i], "--") == 0) {
            i++;
            break;
        }
        for (const char *p = argv[i] + 1; *p; p++) {
            switch (*p) {
            case 'r':
            case 'R': recursive = 1; break;
            case 'f': force = 1; break;
            case 'v': verbose = 1; break;
            case 'd': dir_ok = 1; break;
            case 'i': interactive = 1; break;
            default:
                errf("rm: invalid option -- '%c'\n", *p);
                return 1;
            }
        }
    }
    if (i >= argc) {
        if (!force) errf("rm: missing operand\n");
        return force ? 0 : 1;
    }
    int status = 0;
    for (; i < argc; i++) {
        const char *path = argv[i];
        wchar_t *w = path_to_win(path);
        DWORD attr = GetFileAttributesW(w);
        if (attr == INVALID_FILE_ATTRIBUTES) {
            /* A dangling symlink has no reachable target, so GetFileAttributesW
               fails even though the link itself still exists and must be
               removable by rm. */
            char *lt = readlink_raw(path);
            if (lt) {
                xfree(lt);
                attr = FILE_ATTRIBUTE_REPARSE_POINT;
            } else {
                if (!force) {
                    errf("rm: cannot remove '%s': No such file or directory\n", path);
                    status = 1;
                }
                xfree(w);
                continue;
            }
        }
        if (interactive && !force) {
            const char *kind = (attr & FILE_ATTRIBUTE_DIRECTORY) ? "directory"
                                                                : "regular file";
            if (!rm_confirm(kind, path)) {
                xfree(w);
                continue;
            }
        }
        if (attr & FILE_ATTRIBUTE_REPARSE_POINT) {
            /* 删除链接本身，绝不进入目标目录。否则 `rm -r junction` 会把
               junction 指向的真实目录内容整片删掉，这不是 POSIX 语义。 */
            BOOL ok = RemoveDirectoryW(w);
            if (!ok) ok = DeleteFileW(w);
            if (!ok) {
                DWORD err = GetLastError();
                if (err == ERROR_ACCESS_DENIED && forward_denied(argc, argv, &status)) {
                    xfree(w);
                    continue;
                }
                ws_seterr_from_win32(err);
                errf("rm: cannot remove '%s': %s\n", path, ws_strerror());
                status = 1;
            } else if (verbose) {
                outf("removed '%s'\n", path);
            }
            xfree(w);
            continue;
        }
        if (attr & FILE_ATTRIBUTE_DIRECTORY) {
            if (!recursive && !dir_ok) {
                errf("rm: cannot remove '%s': Is a directory\n", path);
                status = 1;
                xfree(w);
                continue;
            }
            if (dir_ok && !recursive) {
                if (!RemoveDirectoryW(w)) {
                    SetFileAttributesW(w, FILE_ATTRIBUTE_NORMAL);
                    if (!RemoveDirectoryW(w)) {
                        DWORD err = GetLastError();
                        if (err == ERROR_ACCESS_DENIED && forward_denied(argc, argv, &status)) {
                            xfree(w);
                            continue;
                        }
                        if (err == ERROR_DIR_NOT_EMPTY) errf("rm: cannot remove '%s': Directory not empty\n", path);
                        else {
                            ws_seterr_from_win32(err);
                            errf("rm: cannot remove '%s': %s\n", path, ws_strerror());
                        }
                        status = 1;
                    }
                }
            } else if (ws_remove_tree(path) < 0) {
                if (errno == EACCES && forward_denied(argc, argv, &status)) {
                    xfree(w);
                    continue;
                }
                errf("rm: cannot remove '%s': %s\n", path, ws_strerror());
                status = 1;
            }
        } else {
            if (!DeleteFileW(w)) {
                SetFileAttributesW(w, FILE_ATTRIBUTE_NORMAL);
                if (!DeleteFileW(w)) {
                    DWORD err = GetLastError();
                    if (err == ERROR_ACCESS_DENIED && forward_denied(argc, argv, &status)) {
                        xfree(w);
                        continue;
                    }
                    ws_seterr_from_win32(err);
                    errf("rm: cannot remove '%s': %s\n", path, ws_strerror());
                    status = 1;
                }
            }
        }
        if (verbose) outf("removed '%s'\n", path);
        xfree(w);
    }
    return status;
}

/* ---------------------------------------------------------------- mkdir */

/* mkdir 的失败措辞：Linux 在“某一级路径是普通文件”时报 Not a directory，
   Windows 只会给 ERROR_PATH_NOT_FOUND，这里自己判断一下 */
static const char *mkdir_err_text(const char *path, DWORD err) {
    if (err == ERROR_ALREADY_EXISTS || err == ERROR_FILE_EXISTS) return "File exists";
    if (err == ERROR_PATH_NOT_FOUND || err == ERROR_INVALID_NAME) {
        char buf[1024];
        size_t n = strlen(path);
        if (n < sizeof(buf)) {
            memcpy(buf, path, n + 1);
            char *slash = strrchr(buf, '/');
            if (slash) {
                *slash = 0;
                if (*buf && ws_file_exists(buf) && !ws_is_dir(buf)) return "Not a directory";
            }
        }
    }
    ws_seterr_from_win32(err);
    return ws_strerror();
}

/* mkdir — 创建目录。
 * 用法：mkdir [-p] 目录...
 * 要点：父目录不存在且未给 -p 时报错。
 */
int applet_mkdir(int argc, char **argv) {
    int parents = 0, verbose = 0;
    int dir_mode = -1;
    int i = 1;
    for (; i < argc; i++) {
        if (argv[i][0] != '-' || !argv[i][1]) break;
        if (strcmp(argv[i], "--") == 0) {
            i++;
            break;
        }
        if (strcmp(argv[i], "-m") == 0 || strncmp(argv[i], "-m", 2) == 0) {
            const char *v = argv[i][2] ? argv[i] + 2 : (i + 1 < argc ? argv[++i] : NULL);
            if (!v) {
                errf("mkdir: option requires an argument -- 'm'\n");
                return 1;
            }
            dir_mode = v[0] >= '0' && v[0] <= '7' ? (int)strtol(v, NULL, 8) : -1;
            continue;
        }
        for (const char *p = argv[i] + 1; *p; p++) {
            switch (*p) {
            case 'p': parents = 1; break;
            case 'v': verbose = 1; break;
            default:
                errf("mkdir: invalid option -- '%c'\n", *p);
                return 1;
            }
        }
    }
    if (i >= argc) {
        errf("mkdir: missing operand\n");
        return 1;
    }
    int status = 0;
    int want_mode = dir_mode >= 0 ? dir_mode : (int)(0777u & ~ws_umask_get());
    for (; i < argc; i++) {
        if (parents) {
            char *norm = path_norm(argv[i]);
            strbuf part;
            sb_init(&part);
            if (norm[0] == '/') sb_addc(&part, '/');
            char *copy = xstrdup(norm);
            char *save = NULL;
            for (char *tok = ws_strtok(copy, "/", &save); tok; tok = ws_strtok(NULL, "/", &save)) {
                if (part.len && part.data[part.len - 1] != '/') sb_addc(&part, '/');
                sb_adds(&part, tok);
                if (!ws_file_exists(sb_cstr(&part))) {
                    wchar_t *w = path_to_win(sb_cstr(&part));
                    if (!CreateDirectoryW(w, NULL)) {
                        DWORD err = GetLastError();
                        if (err != ERROR_ALREADY_EXISTS) {
                            const char *msg = mkdir_err_text(sb_cstr(&part), err);
                            errf("mkdir: cannot create directory '%s': %s\n", sb_cstr(&part), msg);
                            status = 1;
                            xfree(w);
                            break; /* 这一级建不出来，后面几级也没意义 */
                        }
                    } else if (verbose) {
                        outf("mkdir: created directory '%s'\n", sb_cstr(&part));
                    }
                    if (ws_is_dir(sb_cstr(&part))) mode_store_write(sb_cstr(&part), (unsigned)want_mode);
                    xfree(w);
                }
            }
            xfree(copy);
            sb_free(&part);
            xfree(norm);
        } else {
            wchar_t *w = path_to_win(argv[i]);
            if (!CreateDirectoryW(w, NULL)) {
                DWORD err = GetLastError();
                int frc = 1;
                if (err == ERROR_ACCESS_DENIED && ws_elevate_forward(argc, argv, &frc)) {
                    status |= frc;
                    xfree(w);
                    continue;
                }
                const char *msg = mkdir_err_text(argv[i], err);
                errf("mkdir: cannot create directory '%s': %s\n", argv[i], msg);
                status = 1;
            } else if (verbose) {
                outf("mkdir: created directory '%s'\n", argv[i]);
            }
            if (ws_is_dir(argv[i])) mode_store_write(argv[i], (unsigned)want_mode);
            xfree(w);
        }
    }
    return status;
}

/* rmdir — 删除空目录。
 * 用法：rmdir 目录...
 * 要点：目录非空时报错，不递归。
 */

int applet_rmdir(int argc, char **argv) {
    int parents = 0, verbose = 0, ignore_nonempty = 0;
    int i = 1;
    for (; i < argc; i++) {
        if (argv[i][0] != '-' || !argv[i][1]) break;
        if (strcmp(argv[i], "--") == 0) {
            i++;
            break;
        }
        if (strcmp(argv[i], "--ignore-fail-on-non-empty") == 0) {
            ignore_nonempty = 1;
            continue;
        }
        for (const char *p = argv[i] + 1; *p; p++) {
            switch (*p) {
            case 'p': parents = 1; break;
            case 'v': verbose = 1; break;
            default:
                errf("rmdir: invalid option -- '%c'\n", *p);
                return 1;
            }
        }
    }
    if (i >= argc) {
        errf("rmdir: missing operand\n");
        return 1;
    }
    int status = 0;
    for (; i < argc; i++) {
        char *cur = path_norm(argv[i]);
        for (;;) {
            wchar_t *w = path_to_win(cur);
            if (!RemoveDirectoryW(w)) {
                DWORD err = GetLastError();
                if (err == ERROR_ACCESS_DENIED && !ignore_nonempty &&
                    forward_denied(argc, argv, &status)) {
                    xfree(w);
                    xfree(cur);
                    return status;
                }
                if (!ignore_nonempty) {
                    errf("rmdir: failed to remove '%s': %s\n", cur,
                         err == ERROR_DIR_NOT_EMPTY ? "Directory not empty"
                                                    : (err == ERROR_FILE_NOT_FOUND
                                                           ? "No such file or directory"
                                                           : "Permission denied"));
                    status = 1;
                }
                xfree(w);
                break;
            }
            xfree(w);
            if (verbose) outf("rmdir: removing directory, '%s'\n", cur);
            if (!parents) break;
            char *parent = path_dirname(cur);
            if (strcmp(parent, cur) == 0) {
                xfree(parent);
                break;
            }
            xfree(cur);
            cur = parent;
        }
        xfree(cur);
    }
    return status;
}

/* ---------------------------------------------------------------- touch */

/* epoch 秒 → FILETIME（1601 起的 100ns 计数） */
static void epoch_to_ft(long long epoch, FILETIME *ft) {
    unsigned long long v = (unsigned long long)(epoch + 11644473600LL) * 10000000ULL;
    ft->dwLowDateTime = (DWORD)(v & 0xFFFFFFFFULL);
    ft->dwHighDateTime = (DWORD)(v >> 32);
}

/* 让 CRT 的 mktime 看到 shell 的 TZ（与 date 的 tz_take/tz_restore 一致）。 */
static char *touch_tz_begin(void) {
    const char *tz = g_shell ? var_get(&g_shell->vars, "TZ") : NULL;
    if (!tz || !*tz) tz = getenv("TZ");
    if (!tz || !*tz) return NULL;
    const char *cur = getenv("TZ");
    char *saved = cur ? xstrdup(cur) : NULL;
    ws_putenv("TZ", tz);
    ws_tzset();
    return saved;
}

static void touch_tz_end(char *saved) {
    if (saved) {
        ws_putenv("TZ", saved);
        xfree(saved);
    } else {
        ws_putenv("TZ", "");
    }
    ws_tzset();
}

/* touch -t [[CC]YY]MMDDhhmm[.ss]，按本地时间解释（与 GNU 相同） */
static int touch_parse_stamp(const char *s, FILETIME *out) {
    int len = (int)strlen(s);
    char digits[16];
    int nd = 0, sec = 0;
    const char *dot = strchr(s, '.');
    int main_len = dot ? (int)(dot - s) : len;
    for (int k = 0; k < main_len; k++) {
        if (!isdigit((unsigned char)s[k])) return -1;
        if (nd < 15) digits[nd++] = s[k];
    }
    if (dot) {
        if (!isdigit((unsigned char)dot[1]) || !isdigit((unsigned char)dot[2])) return -1;
        sec = (dot[1] - '0') * 10 + (dot[2] - '0');
        if (sec > 61) return -1;
    }
    if (nd != 8 && nd != 10 && nd != 12) return -1;
    int pos = 0, year;
    if (nd == 12) {
        year = (digits[0] - '0') * 1000 + (digits[1] - '0') * 100 + (digits[2] - '0') * 10 +
               (digits[3] - '0');
        pos = 4;
    } else if (nd == 10) {
        int yy = (digits[0] - '0') * 10 + (digits[1] - '0');
        year = yy + (yy >= 69 ? 1900 : 2000);
        pos = 2;
    } else {
        time_t now = time(NULL);
        struct tm cur;
        ws_localtime(&cur, &now);
        year = cur.tm_year + 1900;
    }
    int mo = (digits[pos] - '0') * 10 + (digits[pos + 1] - '0');
    int day = (digits[pos + 2] - '0') * 10 + (digits[pos + 3] - '0');
    int hh = (digits[pos + 4] - '0') * 10 + (digits[pos + 5] - '0');
    int mi = (digits[pos + 6] - '0') * 10 + (digits[pos + 7] - '0');
    if (mo < 1 || mo > 12 || day < 1 || day > 31 || hh > 23 || mi > 59) return -1;
    struct tm tmv;
    memset(&tmv, 0, sizeof(tmv));
    tmv.tm_year = year - 1900;
    tmv.tm_mon = mo - 1;
    tmv.tm_mday = day;
    tmv.tm_hour = hh;
    tmv.tm_min = mi;
    tmv.tm_sec = sec;
    tmv.tm_isdst = -1;
    time_t tt = mktime(&tmv);
    if (tt == (time_t)-1) return -1;
    epoch_to_ft((long long)tt, out);
    return 0;
}

/* touch -d：接受 @epoch 或 YYYY-MM-DD[ HH:MM[:SS]]（本地时间） */
static int touch_parse_iso(const char *s, FILETIME *out) {
    if (*s == '@') {
        epoch_to_ft(atoll(s + 1), out);
        return 0;
    }
    int y = 0, mo = 1, d = 1, hh = 0, mi = 0, se = 0;
    int got = sscanf(s, "%d-%d-%d%*1[ T]%d:%d:%d", &y, &mo, &d, &hh, &mi, &se);
    if (got < 3) {
        got = sscanf(s, "%d-%d-%d", &y, &mo, &d);
        if (got < 3) return -1;
        hh = mi = se = 0;
    }
    if (y < 1970 || mo < 1 || mo > 12 || d < 1 || d > 31 || hh > 23 || mi > 59 || se > 61) return -1;
    struct tm tmv;
    memset(&tmv, 0, sizeof(tmv));
    tmv.tm_year = y - 1900;
    tmv.tm_mon = mo - 1;
    tmv.tm_mday = d;
    tmv.tm_hour = hh;
    tmv.tm_min = mi;
    tmv.tm_sec = se;
    tmv.tm_isdst = -1;
    time_t tt = mktime(&tmv);
    if (tt == (time_t)-1) return -1;
    epoch_to_ft((long long)tt, out);
    return 0;
}

/* touch — 更新时间戳或创建空文件。
 * 用法：touch 文件...
 * 要点：文件不存在时创建，已存在时只改时间。
 */
int applet_touch(int argc, char **argv) {
    int no_create = 0, verbose = 0;
    int want_atime = 0, want_mtime = 0;
    int have_stamp = 0;
    FILETIME stamp = {0};
    const char *ref = NULL;
    int i = 1;
    for (; i < argc; i++) {
        if (argv[i][0] != '-' || !argv[i][1]) break;
        if (strcmp(argv[i], "--") == 0) {
            i++;
            break;
        }
        int option_done = 0; /* the option took the rest of this argument */
        for (const char *p = argv[i] + 1; *p && !option_done; p++) {
            switch (*p) {
            case 'c': no_create = 1; break;
            case 'v': verbose = 1; break;
            case 'a': want_atime = 1; break;
            case 'm': want_mtime = 1; break;
            case 't':
            case 'r':
            case 'd': {
                const char *v = p[1] ? p + 1 : (i + 1 < argc ? argv[++i] : NULL);
                if (!v) {
                    errf("touch: option requires an argument -- '%c'\n", *p);
                    return 1;
                }
                if (*p == 't') {
                    char *tzs = touch_tz_begin();
                    int prc = touch_parse_stamp(v, &stamp);
                    touch_tz_end(tzs);
                    if (prc < 0) {
                        errf("touch: invalid date format '%s'\n", v);
                        return 1;
                    }
                    have_stamp = 1;
                } else if (*p == 'r') {
                    ref = v;
                } else {
                    char *tzs = touch_tz_begin();
                    int prc = touch_parse_iso(v, &stamp);
                    touch_tz_end(tzs);
                    if (prc < 0) {
                        errf("touch: invalid date format '%s'\n", v);
                        return 1;
                    }
                    have_stamp = 1;
                }
                option_done = 1;
                break;
            }
            default:
                errf("touch: invalid option -- '%c'\n", *p);
                return 1;
            }
        }
    }
    if (ref) {
        HANDLE rh = INVALID_HANDLE_VALUE;
        wchar_t *rw = path_to_win(ref);
        rh = CreateFileW(rw, FILE_READ_ATTRIBUTES,
                         FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING,
                         FILE_FLAG_BACKUP_SEMANTICS, NULL);
        xfree(rw);
        if (rh == INVALID_HANDLE_VALUE) {
            errf("touch: failed to get attributes of '%s'\n", ref);
            return 1;
        }
        GetFileTime(rh, NULL, NULL, &stamp);
        CloseHandle(rh);
        have_stamp = 1;
    }
    int set_atime = want_atime || !want_mtime;
    int set_mtime = want_mtime || !want_atime;
    if (i >= argc) {
        errf("touch: missing file operand\n");
        return 1;
    }
    int status = 0;
    for (; i < argc; i++) {
        wchar_t *w = path_to_win(argv[i]);
        DWORD pattr = GetFileAttributesW(w);
        int fresh = pattr == INVALID_FILE_ATTRIBUTES;
        /* BACKUP_SEMANTICS lets an existing directory be opened, which is what
           GNU touch does when it stamps the times of a directory */
        HANDLE h = CreateFileW(w, FILE_WRITE_ATTRIBUTES | GENERIC_WRITE,
                               FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                               no_create ? OPEN_EXISTING : OPEN_ALWAYS,
                               FILE_ATTRIBUTE_NORMAL | FILE_FLAG_BACKUP_SEMANTICS, NULL);
        if (h == INVALID_HANDLE_VALUE) {
            DWORD err = GetLastError();
            if (no_create && (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND)) {
                xfree(w);
                continue;
            }
            if (err == ERROR_ACCESS_DENIED && forward_denied(argc, argv, &status)) {
                xfree(w);
                return status;
            }
            ws_seterr_from_win32(err);
            errf("touch: cannot touch '%s': %s\n", argv[i], ws_strerror());
            status = 1;
            xfree(w);
            continue;
        }
        if (fresh) ws_umask_apply(argv[i]);
        FILETIME ft;
        if (have_stamp) ft = stamp;
        else GetSystemTimeAsFileTime(&ft);
        SetFileTime(h, NULL, set_atime ? &ft : NULL, set_mtime ? &ft : NULL);
        CloseHandle(h);
        xfree(w);
        if (verbose) outf("touch '%s'\n", argv[i]);
    }
    return status;
}

/* ln — 创建链接。
 * 用法：ln [-s] 目标 链接名
 * 要点：符号链接需要开发者模式或管理员，失败时按规则降级并告警。
 */

int applet_ln(int argc, char **argv) {
    int symbolic = 0, force = 0, verbose = 0;
    int i = 1;
    for (; i < argc; i++) {
        if (argv[i][0] != '-' || !argv[i][1]) break;
        if (strcmp(argv[i], "--") == 0) {
            i++;
            break;
        }
        for (const char *p = argv[i] + 1; *p; p++) {
            switch (*p) {
            case 's': symbolic = 1; break;
            case 'f': force = 1; break;
            case 'v': verbose = 1; break;
            default:
                errf("ln: invalid option -- '%c'\n", *p);
                return 1;
            }
        }
    }
    if (argc - i < 1) {
        errf("ln: missing file operand\n");
        return 1;
    }
    const char *target = argv[i];
    char *linkname;
    if (argc - i >= 2) linkname = xstrdup(argv[i + 1]);
    else linkname = path_basename(target);
    if (force) {
        wchar_t *w = path_to_win(linkname);
        DeleteFileW(w);
        xfree(w);
    }
    int status = 0;
    if (symbolic) {
        wchar_t *wt = path_to_win(target);
        wchar_t *wl = path_to_win(linkname);
        DWORD flags = 0x2; /* SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE */
        if (!CreateSymbolicLinkW(wl, wt, flags)) {
            DWORD e = GetLastError();
            /* With the unprivileged flag, Windows can create the reparse point
               and *still* report ERROR_PRIVILEGE_NOT_HELD when Developer Mode is
               off. Trusting the error code alone would call a working link a
               failure, so look at the result as well. */
            DWORD lattr = GetFileAttributesW(wl);
            int linked = lattr != INVALID_FILE_ATTRIBUTES &&
                         (lattr & FILE_ATTRIBUTE_REPARSE_POINT);
            DWORD tattr = GetFileAttributesW(wt);
            int need_priv = (e == 1314 || e == 5 || e == 87);
            if (linked) {
                if (verbose)
                    outf("ln: created '%s' -> '%s'\n", linkname, target);
            } else if (need_priv) {
                /* A cached sudo session means the daemon can create a real
                   symlink as SYSTEM; that is always better than the hard-link
                   fallback below, which is a different object. */
                int frc = 1;
                if (ws_elevate_forward(argc, argv, &frc)) {
                    status = frc;
                    xfree(wt);
                    xfree(wl);
                    xfree(linkname);
                    return status;
                }
                if (tattr != INVALID_FILE_ATTRIBUTES &&
                    !(tattr & FILE_ATTRIBUTE_DIRECTORY) && CreateHardLinkW(wl, wt, NULL)) {
                    /* say it out loud: a hard link is not a symlink, and `ls -l`
                       will show a regular file, which surprises anyone who did not
                       know that Windows gates symlinks behind a privilege */
                    errf("ln: warning: '%s' is a hard link, not a symbolic link "
                         "(enable Developer Mode or run as administrator for real symlinks)\n",
                         linkname);
                    if (verbose) outf("ln: created '%s' -> '%s'\n", linkname, target);
                } else {
                    errf("ln: failed to create symbolic link '%s': Operation not permitted\n",
                         linkname);
                    errf("ln: symbolic links need Developer Mode or administrator rights"
                         " (or run `sudo ln -s ...`)\n");
                    status = 1;
                }
            } else {
                ws_seterr_from_win32(e);
                errf("ln: failed to create symbolic link '%s': %s\n", linkname, ws_strerror());
                status = 1;
            }
        }
        xfree(wt);
        xfree(wl);
    } else {
        wchar_t *wt = path_to_win(target);
        wchar_t *wl = path_to_win(linkname);
        if (!CreateHardLinkW(wl, wt, NULL)) {
            errf("ln: failed to create hard link '%s': %s\n", linkname, ws_strerror());
            status = 1;
        }
        xfree(wt);
        xfree(wl);
    }
    if (verbose && !status) outf("'%s' -> '%s'\n", linkname, target);
    xfree(linkname);
    return status;
}

/* ----------------------------------------------------------------- chmod */

/* 0 ok, 1 failure already reported, -1 denied: the caller may forward the whole
   command to the daemon instead of complaining about permissions */
static int apply_mode_bits(const char *path, int bits, int verbose) {
    wchar_t *w = path_to_win(path);
    DWORD attr = GetFileAttributesW(w);
    if (attr == INVALID_FILE_ATTRIBUTES) {
        errf("chmod: cannot access '%s': No such file or directory\n", path);
        xfree(w);
        return 1;
    }
    if (!(attr & FILE_ATTRIBUTE_DIRECTORY)) {
        /* 目录不设只读属性，否则里面的文件没法再增删 */
        if (bits & 0200) attr &= ~FILE_ATTRIBUTE_READONLY;
        else attr |= FILE_ATTRIBUTE_READONLY;
        if (!SetFileAttributesW(w, attr)) {
            DWORD err = GetLastError();
            xfree(w);
            if (err == ERROR_ACCESS_DENIED) return -1;
            errf("chmod: changing permissions of '%s': %s\n", path, ws_strerror());
            return 1;
        }
    }
    xfree(w);
    /* 完整 mode 存进 ADS，stat/ls 才看得见 640 这样的值 */
    mode_store_write(path, (unsigned)bits);
    if (verbose) outf("mode of '%s' changed to %04o\n", path, bits);
    return 0;
}

/* 取一个已存在路径当前的 mode（用于 u+x 这类相对改动） */
static int current_mode(const char *path) {
    direntry e;
    memset(&e, 0, sizeof(e));
    int isdir = ws_is_dir(path);
    if (ws_entry_info(path, &e) != 0) {
        e.is_dir = isdir;
        e.attrs = isdir ? FILE_ATTRIBUTE_DIRECTORY : 0;
    }
    unsigned long bits = mode_bits_of(path, &e);
    if (e.name) xfree(e.name);
    return isdir ? (int)(bits | 0111) : (int)bits;
}

/* 逐子句解析 u/g/o/a + - = 权限，who 每遇到逗号重置（GNU 语义）。
 * X 只在目录或当前已有任一执行位时才生效（所以对普通 644 文件 a+X 不加 x）。 */
static int symbolic_mode(int cur, const char *spec, int isdir) {
    int mode = cur;
    const char *p = spec;
    while (*p) {
        int who = 0;
        while (*p == 'u' || *p == 'g' || *p == 'o' || *p == 'a') {
            if (*p == 'u') who |= 1;
            else if (*p == 'g') who |= 2;
            else if (*p == 'o') who |= 4;
            else who |= 7;
            p++;
        }
        if (!who) who = 7;
        while (*p && *p != ',') {
            int op = *p++;
            int perm = 0, upper_x = 0;
            while (*p && *p != ',' && *p != '+' && *p != '-' && *p != '=') {
                if (*p == 'r') perm |= 4;
                else if (*p == 'w') perm |= 2;
                else if (*p == 'x') perm |= 1;
                else if (*p == 'X') upper_x = 1;
                p++;
            }
            if (upper_x && (isdir || (mode & 0111))) perm |= 1;
            if (op == '+') {
                if (who & 1) mode |= perm << 6;
                if (who & 2) mode |= perm << 3;
                if (who & 4) mode |= perm;
            } else if (op == '-') {
                if (who & 1) mode &= ~(perm << 6);
                if (who & 2) mode &= ~(perm << 3);
                if (who & 4) mode &= ~perm;
            } else if (op == '=') {
                if (who & 1) mode = (mode & ~0700) | (perm << 6);
                if (who & 2) mode = (mode & ~0070) | (perm << 3);
                if (who & 4) mode = (mode & ~0007) | perm;
            }
        }
        if (*p == ',') p++;
    }
    return mode;
}

static int chmod_tree(const char *dir, int bits, int verbose) {
    wchar_t *wroot = path_to_win(dir);
    DWORD root_attrs = wroot ? GetFileAttributesW(wroot) : INVALID_FILE_ATTRIBUTES;
    xfree(wroot);
    if (root_attrs != INVALID_FILE_ATTRIBUTES &&
        (root_attrs & FILE_ATTRIBUTE_REPARSE_POINT))
        return apply_mode_bits(dir, bits, verbose);
    diriter it;
    if (dir_open(&it, dir) < 0) return 1;
    int status = 0;
    direntry e;
    while (dir_next(&it, &e) > 0) {
        if (strcmp(e.name, ".") == 0 || strcmp(e.name, "..") == 0) {
            xfree(e.name);
            continue;
        }
        char *sub = path_join(dir, e.name);
        if (e.is_dir && !e.is_link) status |= chmod_tree(sub, bits, verbose);
        status |= apply_mode_bits(sub, bits, verbose);
        xfree(sub);
        xfree(e.name);
    }
    dir_close(&it);
    return status;
}

/* chmod — 修改权限位。
 * 用法：chmod 模式 文件...
 * 要点：支持 ugoa/rwx 与八进制；Windows 只能落地只读位，其余位记录在备用流。
 */
int applet_chmod(int argc, char **argv) {
    int recursive = 0, verbose = 0;
    int i = 1;
    for (; i < argc; i++) {
        const char *a = argv[i];
        if (a[0] != '-' || !a[1]) break;
        if (strcmp(a, "--") == 0) {
            i++;
            break;
        }
        if (a[1] == '-') break; /* 长选项按模式处理（GNU 也不支持 chmod --xxx） */
        /* -x / +w 这类是符号模式，不是选项：只有全是已知选项字母才当选项 */
        int optlike = 1;
        for (const char *p = a + 1; *p; p++)
            if (!strchr("Rvcf", *p)) {
                optlike = 0;
                break;
            }
        if (!optlike) break;
        for (const char *p = a + 1; *p; p++) {
            if (*p == 'R') recursive = 1;
            else if (*p == 'v') verbose = 1;
        }
    }
    if (argc - i < 2) {
        errf("chmod: missing operand\n");
        return 1;
    }
    const char *modestr = argv[i++];
    int fixed = -1;
    if (modestr[0] >= '0' && modestr[0] <= '7') fixed = (int)strtol(modestr, NULL, 8);
    int status = 0;
    for (; i < argc; i++) {
        if (!ws_file_exists(argv[i])) {
            errf("chmod: cannot access '%s': No such file or directory\n", argv[i]);
            status = 1;
            continue;
        }
        int isdir = ws_is_dir(argv[i]);
        int bits = fixed >= 0 ? fixed : symbolic_mode(current_mode(argv[i]), modestr, isdir);
        int st = 0;
        if (recursive && isdir) st = chmod_tree(argv[i], bits, verbose);
        int one = apply_mode_bits(argv[i], bits, verbose);
        if (one < 0 || st < 0) {
            /* a cached sudo session turns "permission denied" into the real
               thing: the daemon re-runs `chmod ...` as SYSTEM */
            int frc = 1;
            if (ws_elevate_forward(argc, argv, &frc)) return frc;
            errf("chmod: changing permissions of '%s': Permission denied\n", argv[i]);
            one = 1;
        }
        status |= one;
    }
    return status;
}

/* chown/chgrp share this: resolve a Windows account/group name to a SID and
   apply OWNER/GROUP_SECURITY_INFORMATION.  Windows has no POSIX uid/gid, but
   the owner and group SID are the real underlying objects. */
static int lookup_account_sid(const char *name, PSID *out) {
    wchar_t *wname = u8_to_w(name);
    if (!wname) return -1;
    DWORD sid_len = 0, dom_len = 0;
    SID_NAME_USE use;
    LookupAccountNameW(NULL, wname, NULL, &sid_len, NULL, &dom_len, &use);
    if (GetLastError() != ERROR_INSUFFICIENT_BUFFER || sid_len == 0) {
        xfree(wname);
        return -1;
    }
    PSID sid = LocalAlloc(LPTR, sid_len);
    wchar_t *domain = (wchar_t *)xmalloc((dom_len ? dom_len : 1) * sizeof(wchar_t));
    int ok = sid && LookupAccountNameW(NULL, wname, sid, &sid_len, domain, &dom_len, &use);
    xfree(wname);
    xfree(domain);
    if (!ok) {
        if (sid) LocalFree(sid);
        return -1;
    }
    *out = sid;
    return 0;
}

static int set_owner_group(const char *path, PSID owner, PSID group, int verbose) {
    wchar_t *w = path_to_win(path);
    if (!w) return -1;
    SECURITY_INFORMATION info = 0;
    if (owner) info |= OWNER_SECURITY_INFORMATION;
    if (group) info |= GROUP_SECURITY_INFORMATION;
    DWORD err = SetNamedSecurityInfoW(w, SE_FILE_OBJECT, info, owner, group, NULL, NULL);
    xfree(w);
    if (err != ERROR_SUCCESS) {
        SetLastError(err);
        return -1;
    }
    if (verbose) outf("changed owner/group of '%s'\n", path);
    return 0;
}

static int chown_tree(const char *path, PSID owner, PSID group, int verbose) {
    /* 重解析点（符号链接、junction）只改链接本身，绝不跟进去：否则一个指回
       父目录的 junction 会让 -R 无限递归，最终耗尽线程栈。 */
    wchar_t *wpath = path_to_win(path);
    DWORD attrs = wpath ? GetFileAttributesW(wpath) : INVALID_FILE_ATTRIBUTES;
    xfree(wpath);
    if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_REPARSE_POINT))
        return set_owner_group(path, owner, group, verbose);
    if (!ws_is_dir(path)) return set_owner_group(path, owner, group, verbose);
    diriter it;
    if (dir_open(&it, path) == 0) {
        direntry e;
        while (dir_next(&it, &e) > 0) {
            if (strcmp(e.name, ".") && strcmp(e.name, "..")) {
                char *sub = path_join(path, e.name);
                if (e.is_link) set_owner_group(sub, owner, group, verbose);
                else chown_tree(sub, owner, group, verbose);
                xfree(sub);
            }
            xfree(e.name);
        }
        dir_close(&it);
    }
    return set_owner_group(path, owner, group, verbose);
}

/* chown [-R] [user][:group] file... / chgrp [-R] group file... */
static int chown_common(int argc, char **argv, int group_only, const char *name) {
    int recursive = 0, verbose = 0, i = 1;
    for (; i < argc; i++) {
        if (strcmp(argv[i], "--") == 0) { i++; break; }
        if (argv[i][0] != '-' || !argv[i][1]) break;
        for (const char *p = argv[i] + 1; *p; p++) {
            if (*p == 'R') recursive = 1;
            else if (*p == 'v') verbose = 1;
            else {
                errf("%s: invalid option -- '%c'\n", name, *p);
                return 1;
            }
        }
    }
    if (argc - i < 2) {
        errf("%s: missing operand\n", name);
        return 1;
    }
    const char *spec = argv[i++];
    char *owner_name = NULL, *group_name = NULL;
    if (group_only) {
        group_name = xstrdup(spec);
    } else if (strchr(spec, ':')) {
        const char *colon = strchr(spec, ':');
        if (colon != spec) owner_name = xstrndup(spec, (size_t)(colon - spec));
        if (colon[1]) group_name = xstrdup(colon + 1);
    } else {
        owner_name = xstrdup(spec);
    }
    PSID owner = NULL, group = NULL;
    int bad = 0;
    if (owner_name && *owner_name && lookup_account_sid(owner_name, &owner) != 0) {
        errf("%s: invalid user: '%s'\n", name, owner_name);
        bad = 1;
    }
    if (group_name && *group_name && lookup_account_sid(group_name, &group) != 0) {
        errf("%s: invalid group: '%s'\n", name, group_name);
        bad = 1;
    }
    if (!owner && !group) bad = 1;
    int status = 0;
    if (!bad) {
        for (; i < argc; i++) {
            int rc = recursive && ws_is_dir(argv[i])
                         ? chown_tree(argv[i], owner, group, verbose)
                         : set_owner_group(argv[i], owner, group, verbose);
            if (rc != 0) {
                if (!ws_file_exists(argv[i])) {
                    errf("%s: cannot access '%s': No such file or directory\n", name, argv[i]);
                    status = 1;
                    continue;
                }
                int frc = 1;
                if (ws_elevate_forward(argc, argv, &frc)) {
                    status = frc;
                    break;
                }
                errf("%s: changing ownership of '%s': Permission denied\n", name, argv[i]);
                status = 1;
            }
        }
    } else status = 1;
    if (owner) LocalFree(owner);
    if (group) LocalFree(group);
    if (owner_name) xfree(owner_name);
    if (group_name) xfree(group_name);
    return status;
}

int applet_chown(int argc, char **argv) { return chown_common(argc, argv, 0, "chown"); }
int applet_chgrp(int argc, char **argv) { return chown_common(argc, argv, 1, "chgrp"); }

/* ------------------------------------------------------------------ stat */

/* Device/Inode are taken from the volume serial number and the NTFS file index;
   those are the closest thing Windows has to the POSIX dev/ino pair, so unlike
   the uid/gid fields they are not made up. */
static int stat_ids(const wchar_t *wpath, DWORD attrs, unsigned long long *dev,
                    unsigned long long *ino, unsigned long long *blocks,
                    unsigned long *nlink) {
    DWORD flags = FILE_FLAG_BACKUP_SEMANTICS;
    if (attrs & FILE_ATTRIBUTE_REPARSE_POINT) flags |= FILE_FLAG_OPEN_REPARSE_POINT;
    HANDLE h = CreateFileW(wpath, FILE_READ_ATTRIBUTES,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                           OPEN_EXISTING, flags, NULL);
    if (h == INVALID_HANDLE_VALUE) return -1;
    BY_HANDLE_FILE_INFORMATION bi;
    int ok = GetFileInformationByHandle(h, &bi);
    FILE_STANDARD_INFO si;
    *blocks = 0;
    if (ok && GetFileInformationByHandleEx(h, FileStandardInfo, &si, sizeof(si)))
        *blocks = (unsigned long long)(si.AllocationSize.QuadPart / 512);
    CloseHandle(h);
    if (!ok) return -1;
    *dev = bi.dwVolumeSerialNumber;
    *ino = ((unsigned long long)bi.nFileIndexHigh << 32) | bi.nFileIndexLow;
    /* NTFS 硬链接计数：ln 建出的多个目录项共用同一个 file index，链接数应为 2 */
    *nlink = bi.nNumberOfLinks ? (unsigned long)bi.nNumberOfLinks : 1;
    return 0;
}

typedef struct {
    const char *path;
    unsigned long long size, blocks, dev, ino;
    unsigned long nlink;
    unsigned long mode;
    int is_dir;
    time_t mtime, atime, ctime;
    char modestr[12];
    char owner[128];
    unsigned long uid, gid;
    char gname[128];
    int is_link;
    char link_target[1024];
} statinfo;

/* `deref` == 0 (stat's default) reports the symlink itself; -L follows it. */
static int stat_fill(const char *path, statinfo *st, int deref) {
    memset(st, 0, sizeof(*st));
    st->path = path;
    if (!deref) {
        char *lt = readlink_raw(path);
        if (lt) {
            st->is_link = 1;
            st->is_dir = 0;
            st->size = strlen(lt);
            ws_strcpy_trunc(st->link_target, sizeof(st->link_target), lt);
            xfree(lt);
            wchar_t *lw = path_to_win(path);
            unsigned long long blocks = 0;
            unsigned long nlink = 1;
            if (lw) {
                HANDLE lh = CreateFileW(lw, FILE_READ_ATTRIBUTES,
                                        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                        NULL, OPEN_EXISTING,
                                        FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT,
                                        NULL);
                xfree(lw);
                if (lh != INVALID_HANDLE_VALUE) {
                    BY_HANDLE_FILE_INFORMATION bi;
                    if (GetFileInformationByHandle(lh, &bi)) {
                        st->atime = (time_t)filetime_to_unix(bi.ftLastAccessTime);
                        st->mtime = (time_t)filetime_to_unix(bi.ftLastWriteTime);
                        st->ctime = (time_t)filetime_to_unix(bi.ftCreationTime);
                        st->dev = bi.dwVolumeSerialNumber;
                        st->ino = ((unsigned long long)bi.nFileIndexHigh << 32) | bi.nFileIndexLow;
                        nlink = bi.nNumberOfLinks ? (unsigned long)bi.nNumberOfLinks : 1;
                    }
                    FILE_STANDARD_INFO si;
                    if (GetFileInformationByHandleEx(lh, FileStandardInfo, &si, sizeof(si)))
                        blocks = (unsigned long long)(si.AllocationSize.QuadPart / 512);
                    CloseHandle(lh);
                }
            }
            st->nlink = nlink;
            st->blocks = blocks;
            unsigned long long aligned = ((st->size + 4095) / 4096) * 8;
            if (st->blocks < aligned) st->blocks = aligned;
            direntry e;
            memset(&e, 0, sizeof(e));
            e.name = path_basename(path);
            e.attrs = FILE_ATTRIBUTE_REPARSE_POINT;
            e.is_dir = 0;
            e.is_link = 1;
            st->mode = mode_bits_of(path, &e);
            mode_str(path, &e, st->modestr);
            xfree(e.name);
            ws_identity me;
            if (ws_ident(&me) == 0) {
                ws_strcpy_trunc(st->owner, sizeof(st->owner), me.user);
                ws_strcpy_trunc(st->gname, sizeof(st->gname), me.gname);
                st->uid = me.uid;
                st->gid = me.gid;
            }
            if (!st->owner[0]) ws_strcpy_trunc(st->owner, sizeof(st->owner), "unknown");
            if (!st->gname[0]) ws_strcpy_trunc(st->gname, sizeof(st->gname), "unknown");
            return 0;
        }
    }
    wchar_t *w = path_to_win(path);
    WIN32_FILE_ATTRIBUTE_DATA d;
    if (!GetFileAttributesExW(w, GetFileExInfoStandard, &d)) {
        xfree(w);
        return -1;
    }
    if (deref) {
        /* GetFileAttributesExW follows the link for the type bits but keeps the
           reparse point's zero size/timestamps; read the target handle for
           those fields so stat -L matches GNU stat. */
        char *lt = readlink_raw(path);
        if (lt) {
            xfree(lt);
            HANDLE th = CreateFileW(w, FILE_READ_ATTRIBUTES,
                                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                    NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
            if (th != INVALID_HANDLE_VALUE) {
                BY_HANDLE_FILE_INFORMATION bi;
                if (GetFileInformationByHandle(th, &bi)) {
                    d.dwFileAttributes = bi.dwFileAttributes;
                    d.nFileSizeHigh = bi.nFileSizeHigh;
                    d.nFileSizeLow = bi.nFileSizeLow;
                    d.ftLastAccessTime = bi.ftLastAccessTime;
                    d.ftLastWriteTime = bi.ftLastWriteTime;
                    d.ftCreationTime = bi.ftCreationTime;
                }
                CloseHandle(th);
            }
        }
    }
    direntry e;
    memset(&e, 0, sizeof(e));
    e.name = path_basename(path);
    e.attrs = d.dwFileAttributes;
    e.is_dir = (d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ? 1 : 0;
    e.is_link = (d.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) ? 1 : 0;
    st->mode = mode_bits_of(path, &e);
    mode_str(path, &e, st->modestr);
    xfree(e.name);
    st->is_dir = e.is_dir;
    st->size = ((unsigned long long)d.nFileSizeHigh << 32) | d.nFileSizeLow;
    st->nlink = 1;
    if (stat_ids(w, d.dwFileAttributes, &st->dev, &st->ino, &st->blocks, &st->nlink) != 0) {
        st->dev = 0;
        st->ino = 0;
        st->blocks = 0;
    }
    /* ReFS/ThinlyProvisioned volumes report AllocationSize == Size, so fall back
       to the 4 KiB cluster rounding every Linux tool expects */
    unsigned long long aligned = ((st->size + 4095) / 4096) * 8;
    if (st->blocks < aligned) st->blocks = aligned;
    xfree(w);
    st->atime = (time_t)filetime_to_unix(d.ftLastAccessTime);
    st->mtime = (time_t)filetime_to_unix(d.ftLastWriteTime);
    st->ctime = (time_t)filetime_to_unix(d.ftCreationTime);
    /* owner is the account that owns the token; uid is its SID's RID (see
       core/ident.c). Windows has no per-file owner field to read cheaply, and
       everything under this shell was created by this user anyway. */
    ws_identity me;
    if (ws_ident(&me) == 0) {
        ws_strcpy_trunc(st->owner, sizeof(st->owner), me.user);
        ws_strcpy_trunc(st->gname, sizeof(st->gname), me.gname);
        st->uid = me.uid;
        st->gid = me.gid;
    }
    if (!st->owner[0]) ws_strcpy_trunc(st->owner, sizeof(st->owner), "unknown");
    if (!st->gname[0]) ws_strcpy_trunc(st->gname, sizeof(st->gname), "unknown");
    return 0;
}

static void stat_time(time_t t, strbuf *out) {
    fmt_time(t, "%Y-%m-%d %H:%M:%S.000000000 %z", out);
}

/* `stat -c FORMAT`: the escapes and conversions scripts actually use */
static void stat_format(const char *fmt, const statinfo *st, strbuf *out) {
    strbuf tm;
    sb_init(&tm);
    for (const char *p = fmt; *p; p++) {
        if (*p == '\\' && p[1]) {
            p++;
            switch (*p) {
            case 'n': sb_addc(out, '\n'); break;
            case 't': sb_addc(out, '\t'); break;
            case '\\': sb_addc(out, '\\'); break;
            default: sb_addc(out, *p); break;
            }
            continue;
        }
        if (*p != '%' || !p[1]) {
            sb_addc(out, *p);
            continue;
        }
        p++;
        sb_reset(&tm);
        switch (*p) {
        case 'n': sb_adds(out, st->path); break;
        case 'N':
            if (st->is_link && st->link_target[0])
                sb_printf(out, "'%s' -> '%s'", st->path, st->link_target);
            else
                sb_printf(out, "'%s'", st->path);
            break;
        case 's': sb_printf(out, "%llu", st->size); break;
        case 'b': sb_printf(out, "%llu", st->blocks); break;
        case 'B': sb_adds(out, "512"); break;
        case 'f': sb_printf(out, "%lx", st->mode); break;
        case 'a': sb_printf(out, "%o", st->mode); break;
        case 'A': sb_adds(out, st->modestr); break;
        case 'F':
            sb_adds(out, st->is_link ? "symbolic link"
                                     : (st->is_dir ? "directory" : "regular file"));
            break;
        case 'i': sb_printf(out, "%llu", st->ino); break;
        case 'd': sb_printf(out, "%llu", st->dev); break;
        case 'D': sb_printf(out, "%llx", st->dev); break;
        case 'h': sb_printf(out, "%lu", st->nlink); break;
        case 'u': sb_printf(out, "%lu", st->uid); break;
        case 'g': sb_printf(out, "%lu", st->gid); break;
        case 'U': sb_adds(out, st->owner); break;
        case 'G': sb_adds(out, st->gname); break;
        case 'y': stat_time(st->mtime, &tm); sb_adds(out, sb_cstr(&tm)); break;
        case 'x': stat_time(st->atime, &tm); sb_adds(out, sb_cstr(&tm)); break;
        case 'z': stat_time(st->ctime, &tm); sb_adds(out, sb_cstr(&tm)); break;
        case 'Y': sb_printf(out, "%lld", (long long)st->mtime); break;
        case 'X': sb_printf(out, "%lld", (long long)st->atime); break;
        case 'Z': sb_printf(out, "%lld", (long long)st->ctime); break;
        case 'W': sb_printf(out, "%lld", (long long)st->ctime); break;
        case 't': sb_adds(out, "0"); break;
        case 'T': sb_adds(out, "0"); break;
        case 'o': sb_adds(out, "4096"); break;
        case '%': sb_addc(out, '%'); break;
        default: sb_addc(out, '%'); sb_addc(out, *p); break;
        }
    }
    sb_free(&tm);
}

static void stat_show(const statinfo *st) {
    strbuf at, mt, ct;
    sb_init(&at);
    sb_init(&mt);
    sb_init(&ct);
    stat_time(st->atime, &at);
    stat_time(st->mtime, &mt);
    stat_time(st->ctime, &ct);
    outf("  File: %s\n", st->path);
    outf("  Size: %-12llu\tBlocks: %-8llu IO Block: 4096   %s\n", st->size, st->blocks,
         st->is_link ? "symbolic link" : (st->is_dir ? "directory" : "regular file"));
    outf("Device: %lluh/%llud\tInode: %-10llu  Links: %lu\n", st->dev, st->dev, st->ino,
         st->nlink);
    outf("Access: (%04lo/%s)  Uid: (%5lu/%8s)   Gid: (%5lu/%8s)\n", st->mode, st->modestr,
         st->uid, st->owner, st->gid, st->gname);
    outf("Access: %s\nModify: %s\nChange: %s\n Birth: %s\n", sb_cstr(&at), sb_cstr(&mt),
         sb_cstr(&ct), sb_cstr(&ct));
    sb_free(&at);
    sb_free(&mt);
    sb_free(&ct);
}

/* stat — 显示文件元数据。
 * 用法：stat [-c 格式] 文件...
 * 要点：时间、大小、模式位齐全。
 */
int applet_stat(int argc, char **argv) {
    const char *fmt = NULL;
    int no_newline = 0, terse = 0, deref = 0;
    int i = 1;
    for (; i < argc; i++) {
        const char *a = argv[i];
        if (a[0] != '-' || !a[1]) break;
        if (strcmp(a, "--") == 0) {
            i++;
            break;
        }
        if (strncmp(a, "--format=", 9) == 0) {
            fmt = a + 9;
            no_newline = 0;
            continue;
        }
        if (strcmp(a, "--format") == 0 && i + 1 < argc) {
            fmt = argv[++i];
            no_newline = 0;
            continue;
        }
        if (strncmp(a, "--printf=", 9) == 0) {
            fmt = a + 9;
            no_newline = 1;
            continue;
        }
        if (strcmp(a, "--printf") == 0 && i + 1 < argc) {
            fmt = argv[++i];
            no_newline = 1;
            continue;
        }
        if (strcmp(a, "-c") == 0 && i + 1 < argc) {
            fmt = argv[++i];
            no_newline = 0;
            continue;
        }
        if (strcmp(a, "-t") == 0 || strcmp(a, "--terse") == 0) {
            terse = 1;
            continue;
        }
        if (strcmp(a, "-L") == 0 || strcmp(a, "--dereference") == 0) {
            deref = 1;
            continue;
        }
        if (strncmp(a, "-c", 2) == 0) {
            fmt = a + 2;
            no_newline = 0;
            continue;
        }
        errf("stat: invalid option -- '%c'\n", a[1]);
        return 2;
    }
    if (terse && !fmt)
        fmt = "%n %s %b %f %u %g %D %i %h %t %T %X %Y %Z %W %o";
    if (i >= argc) {
        errf("stat: missing operand\n");
        return 1;
    }
    int status = 0;
    for (; i < argc; i++) {
        statinfo st;
        if (stat_fill(argv[i], &st, deref) != 0) {
            errf("stat: cannot stat '%s': No such file or directory\n", argv[i]);
            status = 1;
            continue;
        }
        if (!fmt) {
            stat_show(&st);
            continue;
        }
        strbuf b;
        sb_init(&b);
        stat_format(fmt, &st, &b);
        out(sb_cstr(&b));
        if (!no_newline) out("\n");
        sb_free(&b);
    }
    return status;
}
/* file — 猜测文件类型。
 * 用法：file 文件...
 * 要点：按魔数与扩展名判断，不做完整 libmagic 匹配。
 */

int applet_file(int argc, char **argv) {
    int brief = 0;
    int i = 1;
    for (; i < argc; i++) {
        if (argv[i][0] != '-') break;
        if (strcmp(argv[i], "--") == 0) {
            i++;
            break;
        }
        for (const char *p = argv[i] + 1; *p; p++) {
            switch (*p) {
            case 'b':
            case 'N': brief = 1; break;
            case 'L':
            case 'h':
            case 'i':
            case 'z': break; /* no symlinks or compression probes on Windows */
            default:
                errf("file: invalid option -- '%c'\n", *p);
                return 1;
            }
        }
    }
    if (i >= argc) {
        errf("file: missing operand\n");
        return 1;
    }
    int status = 0;
    for (; i < argc; i++) {
        const char *path = argv[i];
        wchar_t *w = path_to_win(path);
        DWORD attr = GetFileAttributesW(w);
        xfree(w);
        if (attr == INVALID_FILE_ATTRIBUTES) {
            outf("%s: cannot open `%s' (No such file or directory)\n", path, path);
            status = 1;
            continue;
        }
        if (attr & FILE_ATTRIBUTE_DIRECTORY) {
            if (brief) out("directory\n");
            else outf("%s: directory\n", path);
            continue;
        }
        HANDLE h;
        if (fs_open_read(path, &h) < 0) {
            outf("%s: cannot open\n", path);
            status = 1;
            continue;
        }
        unsigned char buf[512];
        DWORD n = 0;
        if (!ReadFile(h, buf, sizeof(buf), &n, NULL)) n = 0;
        if (h != ws_io->in) fs_close(h);
        char descbuf[128];
        const char *desc = "data";
        if (n == 0) desc = "empty";
        else if (n >= 2 && buf[0] == 'M' && buf[1] == 'Z') desc = "PE32+ executable (console) x86-64";
        else if (n >= 4 && buf[0] == 0x7f && buf[1] == 'E' && buf[2] == 'L' && buf[3] == 'F') {
            /* 头不够长时 GNU 只报 "ELF"；够了就拼出位数/字节序/类型/机器 */
            if (n < 20) {
                desc = "ELF";
            } else {
                int cls = buf[4] == 2 ? 64 : 32;
                const char *end = buf[5] == 2 ? "MSB" : "LSB";
                unsigned type = (unsigned)buf[16] | ((unsigned)buf[17] << 8);
                unsigned mach = (unsigned)buf[18] | ((unsigned)buf[19] << 8);
                const char *tk = type == 2 ? "executable"
                                 : type == 3 ? "shared object"
                                 : type == 4 ? "core file"
                                             : "executable";
                const char *mk = mach == 62    ? ", x86-64"
                                 : mach == 3   ? ", Intel 80386"
                                 : mach == 183 ? ", ARM aarch64"
                                 : mach == 40  ? ", ARM"
                                               : "";
                snprintf(descbuf, sizeof(descbuf), "ELF %d-bit %s %s%s", cls, end, tk, mk);
                desc = descbuf;
            }
        }
        else if (n >= 8 && memcmp(buf, "\x89PNG\r\n\x1a\n", 8) == 0) desc = "PNG image data";
        else if (n >= 3 && buf[0] == 0xFF && buf[1] == 0xD8 && buf[2] == 0xFF)
            desc = "JPEG image data";
        else if (n >= 4 && memcmp(buf, "GIF8", 4) == 0) desc = "GIF image data";
        else if (n >= 5 && memcmp(buf, "%PDF-", 5) == 0) desc = "PDF document";
        else if (n >= 4 && buf[0] == 'P' && buf[1] == 'K' && buf[2] == 3 && buf[3] == 4)
            desc = "Zip archive data";
        else if (n >= 2 && buf[0] == 0x1f && buf[1] == 0x8b) desc = "gzip compressed data";
        else {
            int ascii = 1, utf8 = 1, binary = 0;
            for (DWORD k = 0; k < n; k++) {
                unsigned char c = (unsigned char)buf[k];
                /* NUL 和除 \t\n\r 之外的 C0 控制字符是二进制文件的强信号。
                   以前只看“能不能按 UTF-8 解码”，NUL 本身是合法 ASCII，
                   于是含 NUL 的数据被误判成 Unicode text。 */
                if (c == 0 || (c < 0x20 && c != '\t' && c != '\n' && c != '\r') ||
                    c == 0x7f)
                    binary = 1;
                if (c == 0 || c < 0x09 || c > 0x7e) ascii = 0;
            }
            if (binary) desc = "data";
            else if (ascii) desc = "ASCII text";
            else {
                /* crude UTF-8 validation */
                DWORD k = 0;
                utf8 = 1;
                while (k < n) {
                    unsigned char c = buf[k];
                    int extra = 0;
                    if (c < 0x80) extra = 0;
                    else if ((c & 0xE0) == 0xC0) extra = 1;
                    else if ((c & 0xF0) == 0xE0) extra = 2;
                    else if ((c & 0xF8) == 0xF0) extra = 3;
                    else {
                        utf8 = 0;
                        break;
                    }
                    for (int j = 1; j <= extra; j++) {
                        if (k + j >= n || (buf[k + j] & 0xC0) != 0x80) {
                            utf8 = 0;
                            break;
                        }
                    }
                    if (!utf8) break;
                    k += extra + 1;
                }
                desc = utf8 ? "Unicode text, UTF-8 text" : "data";
            }
        }
        if (brief) outf("%s\n", desc);
        else outf("%s: %s\n", path, desc);
    }
    return status;
}

/* -------------------------------------------------------------- readlink */

/* 符号链接自己保存的目标文本：GNU readlink 打印的就是这个，而不是解析后的路径。
   Windows 把链接目标存进重解析点，PrintName 是用户看到的那一份，
   相对链接（ln -s a b）在这里原样保留，所以能跟 Linux 对上。 */
static char *readlink_raw(const char *path) {
    wchar_t *w = path_to_win(path);
    HANDLE h = CreateFileW(w, 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                           OPEN_EXISTING,
                           FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, NULL);
    xfree(w);
    if (h == INVALID_HANDLE_VALUE) return NULL;
    /* heap, not a 16 KiB stack frame: readlink runs on pipeline threads too */
    char *buf = (char *)xmalloc(16 * 1024);
    DWORD got = 0;
    BOOL ok = DeviceIoControl(h, FSCTL_GET_REPARSE_POINT, NULL, 0, buf, 16 * 1024, &got, NULL);
    CloseHandle(h);
    if (!ok || got < 16) {
        xfree(buf);
        return NULL;
    }
    unsigned long tag = *(const unsigned long *)buf;
    if (tag != IO_REPARSE_TAG_SYMLINK && tag != IO_REPARSE_TAG_MOUNT_POINT) {
        xfree(buf);
        return NULL;
    }
    /* 布局：tag/len/reserved(8) + SubstituteName{Offset,Length} + PrintName{Offset,Length}
       [+ Flags(4) 仅符号链接] + PathBuffer。偏移以字节计，相对于 PathBuffer。 */
    const unsigned short *hdr = (const unsigned short *)(buf + 8);
    size_t base = (tag == IO_REPARSE_TAG_SYMLINK) ? 20 : 16;
    size_t sub_off = hdr[0], sub_len = hdr[1];
    size_t print_off = hdr[2], print_len = hdr[3];
    size_t off = (print_len > 0) ? print_off : sub_off;
    size_t len = (print_len > 0) ? print_len : sub_len;
    if (base + off + len > (size_t)got) {
        xfree(buf);
        return NULL;
    }
    const wchar_t *src = (const wchar_t *)(buf + base + off);
    size_t nchars = len / sizeof(wchar_t);
    wchar_t *tmp = (wchar_t *)xmalloc((nchars + 1) * sizeof(wchar_t));
    memcpy(tmp, src, nchars * sizeof(wchar_t));
    tmp[nchars] = 0;
    const wchar_t *use = tmp;
    if (wcsncmp(use, L"\\??\\", 4) == 0) use += 4;
    char *r = path_from_win(use);
    xfree(tmp);
    xfree(buf);
    return r;
}

static char *resolve_final(const char *path) {
    wchar_t *w = path_to_win(path);
    HANDLE h = CreateFileW(w, 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                           OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
    xfree(w);
    if (h == INVALID_HANDLE_VALUE) return NULL;
    DWORD cap = MAX_PATH * 2;
    wchar_t *buf = NULL;
    for (;;) {
        buf = (wchar_t *)xmalloc(cap * sizeof(wchar_t));
        DWORD n = GetFinalPathNameByHandleW(h, buf, cap, VOLUME_NAME_DOS);
        if (n == 0) {
            xfree(buf);
            CloseHandle(h);
            return NULL;
        }
        if (n < cap) break;
        xfree(buf);
        cap = n + 16;
    }
    CloseHandle(h);
    /* strip \\?\ prefix */
    wchar_t *start = buf;
    if (wcsncmp(start, L"\\\\?\\", 4) == 0) start += 4;
    char *r = path_from_win(start);
    xfree(buf);
    return r;
}

/* readlink — 读取链接目标。
 * 用法：readlink [-fn] 路径
 * 要点：-f 做规范化并返回绝对路径；-n 结尾不输出换行。
 */
int applet_readlink(int argc, char **argv) {
    int canonical = 0, no_newline = 0;
    int i = 1;
    for (; i < argc; i++) {
        if (argv[i][0] != '-' || !argv[i][1]) break;
        if (strcmp(argv[i], "--") == 0) {
            i++;
            break;
        }
        for (const char *p = argv[i] + 1; *p; p++) {
            if (*p == 'f' || *p == 'e' || *p == 'm') canonical = 1;
            else if (*p == 'n') no_newline = 1;
            else {
                errf("readlink: invalid option -- '%c'\n", *p);
                return 1;
            }
        }
    }
    if (i >= argc) {
        errf("readlink: missing operand\n");
        return 1;
    }
    if (i + 1 < argc) {
        errf("readlink: extra operand '%s'\n", argv[i + 1]);
        return 1;
    }
    char *r = canonical ? resolve_final(argv[i]) : readlink_raw(argv[i]);
    if (!r) return 1; /* GNU readlink 对非链接静默返回 1 */
    out(r);
    if (!no_newline) out("\n");
    xfree(r);
    return 0;
}

/* target expressed relative to base, the way `realpath --relative-to` does it:
 * both sides are canonical first, then the shared leading components are
 * dropped and one `..` is emitted for every component the base has left. */
static char *path_relative_to(const char *base, const char *target) {
    if (!base || !base[0]) return xstrdup(target);
    const char *bp[128], *tp[128];
    size_t bl[128], tl[128];
    size_t bn = 0, tn = 0;
    for (const char *p = base; *p && bn < 128;) {
        while (*p == '/') p++;
        if (!*p) break;
        bp[bn] = p;
        while (*p && *p != '/') p++;
        bl[bn] = (size_t)(p - bp[bn]);
        bn++;
    }
    for (const char *p = target; *p && tn < 128;) {
        while (*p == '/') p++;
        if (!*p) break;
        tp[tn] = p;
        while (*p && *p != '/') p++;
        tl[tn] = (size_t)(p - tp[tn]);
        tn++;
    }
    size_t common = 0;
    while (common < bn && common < tn && bl[common] == tl[common] &&
           !strncmp(bp[common], tp[common], bl[common]))
        common++;
    strbuf out;
    sb_init(&out);
    for (size_t k = common; k < bn; k++) {
        if (out.len) sb_addc(&out, '/');
        sb_adds(&out, "..");
    }
    for (size_t k = common; k < tn; k++) {
        if (out.len) sb_addc(&out, '/');
        sb_add(&out, tp[k], tl[k]);
    }
    if (!out.len) sb_addc(&out, '.');
    return sb_steal(&out);
}

/* realpath — 规范化路径。
 * 用法：realpath 路径...
 * 要点：解析 . 与 ..，不要求末尾存在。
 */
static char *realpath_missing(const char *path) {
    char *cwd = NULL;
    const char *src = path;
    char prefix[4] = "/";
    int has_drive = isalpha((unsigned char)path[0]) && path[1] == ':';
    strvec segs;
    sv_init(&segs);
    if (path[0] == '/') {
        src = path;
        snprintf(prefix, sizeof(prefix), "/");
    } else if (has_drive) {
        prefix[0] = path[0];
        prefix[1] = ':';
        prefix[2] = 0;
        src = path + 2;
    } else {
        cwd = ws_getcwd();
        if (cwd && cwd[0] == '/') {
            snprintf(prefix, sizeof(prefix), "/");
            src = cwd;
        } else if (cwd && isalpha((unsigned char)cwd[0]) && cwd[1] == ':') {
            prefix[0] = cwd[0];
            prefix[1] = ':';
            prefix[2] = 0;
        }
    }
    /* 先把 cwd（若相对路径）和用户路径依次压入规范化栈 */
    const char *parts[2] = {NULL, NULL};
    int np = 0;
    if (cwd) parts[np++] = cwd;
    parts[np++] = src;
    for (int pi = 0; pi < np; pi++) {
        const char *s = parts[pi];
        if (!s) continue;
        if (s == cwd) {
            if (s[0] == '/') s++;
            else if (isalpha((unsigned char)s[0]) && s[1] == ':') s += 2;
        }
        while (*s) {
            while (*s == '/' || *s == '\\') s++;
            const char *st = s;
            while (*s && *s != '/' && *s != '\\') s++;
            if (s == st) break;
            size_t n = (size_t)(s - st);
            if (n == 1 && st[0] == '.') continue;
            if (n == 2 && st[0] == '.' && st[1] == '.') {
                if (segs.count) {
                    xfree(segs.items[segs.count - 1]);
                    segs.count--;
                }
                continue;
            }
            sv_push_own(&segs, xstrndup(st, n));
        }
    }
    strbuf outb;
    sb_init(&outb);
    sb_adds(&outb, prefix);
    for (size_t k = 0; k < segs.count; k++) {
        if (outb.len && outb.data[outb.len - 1] != '/') sb_addc(&outb, '/');
        sb_adds(&outb, segs.items[k]);
    }
    if (outb.len == 0) sb_addc(&outb, '/');
    char *r = xstrdup(sb_cstr(&outb));
    sb_free(&outb);
    sv_free(&segs);
    xfree(cwd);
    return r;
}

int applet_realpath(int argc, char **argv) {
    const char *relative_to = NULL;
    int missing_ok = 0;
    int i = 1;
    for (; i < argc; i++) {
        if (strcmp(argv[i], "--") == 0) {
            i++;
            break;
        }
        if (strncmp(argv[i], "--relative-to=", 14) == 0) {
            relative_to = argv[i] + 14;
            continue;
        }
        if (strcmp(argv[i], "--relative-to") == 0 && i + 1 < argc) {
            relative_to = argv[++i];
            continue;
        }
        if (strcmp(argv[i], "--canonicalize-missing") == 0 || strcmp(argv[i], "-m") == 0) {
            missing_ok = 1;
            continue;
        }
        if (strcmp(argv[i], "--logical") == 0 || strcmp(argv[i], "-L") == 0 ||
            strcmp(argv[i], "-e") == 0 || strcmp(argv[i], "--canonicalize-existing") == 0 ||
            strcmp(argv[i], "-q") == 0 || strcmp(argv[i], "--quiet") == 0 ||
            strcmp(argv[i], "-s") == 0 || strcmp(argv[i], "--strip") == 0)
            continue;
        if (argv[i][0] == '-' && argv[i][1]) {
            for (const char *p = argv[i] + 1; *p; p++)
                if (*p == 'm') missing_ok = 1;
            continue;
        }
        break;
    }
    if (i >= argc) {
        errf("realpath: missing operand\n");
        return 1;
    }
    char *base = NULL;
    if (relative_to) {
        base = resolve_final(relative_to);
        if (!base) {
            errf("realpath: %s: No such file or directory\n", relative_to);
            return 1;
        }
    }
    int status = 0;
    for (; i < argc; i++) {
        char *r = missing_ok ? realpath_missing(argv[i]) : resolve_final(argv[i]);
        if (!r) {
            errf("realpath: %s: No such file or directory\n", argv[i]);
            status = 1;
            continue;
        }
        if (base) {
            char *rel = path_relative_to(base, r);
            out(rel);
            out("\n");
            xfree(rel);
        } else {
            out(r);
            out("\n");
        }
        xfree(r);
    }
    if (base) xfree(base);
    return status;
}

/* basename — 去掉目录前缀与可选后缀。
 * 用法：basename 路径 [后缀]
 * 要点：纯字符串处理，不访问磁盘。
 */

int applet_basename(int argc, char **argv) {
    int i = 1;
    const char *suffix = NULL;
    int multi_flag = 0;
    for (; i < argc; i++) {
        if (strcmp(argv[i], "--") == 0) {
            i++;
            break;
        }
        if (argv[i][0] == '-' && argv[i][1]) {
            if (argv[i][1] == 's' && argv[i][2]) suffix = argv[i] + 2;
            else if (strcmp(argv[i], "-s") == 0 && i + 1 < argc) suffix = argv[++i];
            if (strchr(argv[i] + 1, 'a')) multi_flag = 1;
            continue;
        }
        break;
    }
    if (i >= argc) {
        errf("basename: missing operand\n");
        return 1;
    }
    /* -a 或 -s 时每个操作数都算一个名字；否则第二个操作数是后缀（GNU 语义） */
    int multi = (suffix != NULL) || multi_flag;
    const char *suf = suffix;
    if (!multi && i + 1 < argc) suf = argv[i + 1];
    int status = 0;
    int nops = multi ? argc - i : 1;
    for (int k = 0; k < nops; k++) {
        if (!argv[i + k][0]) { /* GNU: basename "" prints an empty line */
            out("\n");
            continue;
        }
        char *b = path_basename(argv[i + k]);
        if (suf && *suf) {
            size_t lb = strlen(b), ls = strlen(suf);
            if (ls < lb && strcmp(b + lb - ls, suf) == 0) b[lb - ls] = 0;
        }
        out(b);
        out("\n");
        xfree(b);
    }
    return status;
}

/* dirname — 取路径的目录部分。
 * 用法：dirname 路径
 * 要点：纯字符串处理，不访问磁盘。
 */
int applet_dirname(int argc, char **argv) {
    int zero = 0;
    int i = 1;
    for (; i < argc; i++) {
        if (strcmp(argv[i], "--") == 0) {
            i++;
            break;
        }
        if (argv[i][0] == '-' && argv[i][1]) {
            for (const char *p = argv[i] + 1; *p; p++) {
                if (*p == 'z') {
                    zero = 1;
                    continue;
                }
                errf("dirname: invalid option -- '%c'\n", *p);
                return 1;
            }
            continue;
        }
        break;
    }
    if (i >= argc) {
        errf("dirname: missing operand\n");
        return 1;
    }
    for (; i < argc; i++) {
        char *d = path_dirname(argv[i]);
        out(d);
        if (zero) outn("\0", 1);
        else out("\n");
        xfree(d);
    }
    return 0;
}

/* -------------------------------------------------------------------- du */

/* one du output line: -h picks human units, -b raw bytes, otherwise 1K blocks */
static void du_line(unsigned long long sz, int human, int bytes, const char *path) {
    strbuf b;
    sb_init(&b);
    unsigned long long blocks = (sz + 1023) / 1024;
    if (human) human_size(blocks * 1024, &b); /* GNU 先折算成 1K 块再人性化 */
    else if (bytes) sb_printf(&b, "%llu", sz);
    else sb_printf(&b, "%llu", blocks);
    outf("%s\t%s\n", sb_cstr(&b), path);
    sb_free(&b);
}

static unsigned long long du_walk(const char *path, int all, int human, int bytes, int depth,
                                  int maxdepth, int print) {
    wchar_t *w = path_to_win(path);
    DWORD attr = GetFileAttributesW(w);
    xfree(w);
    if (attr == INVALID_FILE_ATTRIBUTES) {
        errf("du: cannot access '%s': No such file or directory\n", path);
        return 0;
    }
    if (!(attr & FILE_ATTRIBUTE_DIRECTORY) || (attr & FILE_ATTRIBUTE_REPARSE_POINT)) {
        unsigned long long sz = ws_file_size(path);
        /* a file named on the command line is always reported; deeper ones need -a */
        if (print && (all || depth <= 1)) du_line(sz, human, bytes, path);
        /* 每个文件单独向上取整到 1K，再累加：与 GNU 的块计数一致 */
        return bytes ? sz : ((sz + 1023) / 1024) * 1024;
    }
    unsigned long long total = 0;
    diriter it;
    if (dir_open(&it, path) == 0) {
        direntry e;
        while (dir_next(&it, &e) > 0) {
            if (strcmp(e.name, ".") == 0 || strcmp(e.name, "..") == 0) {
                xfree(e.name);
                continue;
            }
            char *sub = path_join(path, e.name);
            if (e.is_dir && !e.is_link && (maxdepth < 0 || depth + 1 <= maxdepth))
                total += du_walk(sub, all, human, bytes, depth + 1, maxdepth, print);
            else if (e.is_dir)
                total += ws_file_size(sub);
            else {
                total += bytes ? e.size : ((e.size + 1023) / 1024) * 1024;
                if (all) du_line(e.size, human, bytes, sub);
            }
            xfree(sub);
            xfree(e.name);
        }
        dir_close(&it);
    }
    if (print && (maxdepth < 0 || depth <= maxdepth)) du_line(total, human, bytes, path);
    return total;
}

/* du — 统计目录占用。
 * 用法：du [-s] [-h] [路径...]
 * 要点：按块大小累计，硬链接不重复计。
 */
int applet_du(int argc, char **argv) {
    int summary = 0, all = 0, human = 0, grand = 0, bytes = 0;
    int maxdepth = -1;
    int i = 1;
    for (; i < argc; i++) {
        if (argv[i][0] != '-' || !argv[i][1]) break;
        if (strcmp(argv[i], "--") == 0) {
            i++;
            break;
        }
        if (strncmp(argv[i], "--max-depth=", 12) == 0) {
            maxdepth = atoi(argv[i] + 12);
            continue;
        }
        if (strncmp(argv[i], "-d", 2) == 0) {
            const char *v = argv[i][2] ? argv[i] + 2 : (i + 1 < argc ? argv[++i] : NULL);
            if (!v) {
                errf("du: option requires an argument -- 'd'\n");
                return 1;
            }
            maxdepth = atoi(v);
            if (maxdepth < 0) maxdepth = 0;
            continue;
        }
        for (const char *p = argv[i] + 1; *p; p++) {
            switch (*p) {
            case 's': summary = 1; break;
            case 'a': all = 1; break;
            case 'h': human = 1; break;
            case 'c': grand = 1; break;
            case 'b': bytes = 1; break;
            case 'k': bytes = 0; break;
            default:
                errf("du: invalid option -- '%c'\n", *p);
                return 1;
            }
        }
    }
    if (i >= argc) {
        /* the summary of "." must not let the walk print a second ".\t" line */
        unsigned long long t = du_walk(".", all, human, bytes, 0, maxdepth, summary ? 0 : 1);
        if (summary) du_line(t, human, bytes, ".");
        return 0;
    }
    unsigned long long total = 0;
    for (; i < argc; i++) {
        unsigned long long t;
        if (summary) {
            wchar_t *w = path_to_win(argv[i]);
            DWORD attr = GetFileAttributesW(w);
            xfree(w);
            if (attr & FILE_ATTRIBUTE_DIRECTORY)
                t = du_walk(argv[i], 0, human, bytes, 0, -1, 0);
            else
                t = ws_file_size(argv[i]);
            du_line(t, human, bytes, argv[i]);
        } else {
            t = du_walk(argv[i], all, human, bytes, 0, maxdepth, 1);
        }
        total += t;
    }
    if (grand) du_line(total, human, bytes, "total");
    return 0;
}

/* df — 显示卷容量。
 * 用法：df [-h]
 * 要点：按盘符汇总，伪文件系统不单列。
 */

int applet_df(int argc, char **argv) {
    int human = 0, show_type = 0, meg = 0;
    char want[26];
    memset(want, 0, sizeof(want));
    int operands = 0;
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (a[0] == '-' && a[1]) {
            for (const char *p = a + 1; *p; p++) {
                if (*p == 'h') { human = 1; meg = 0; }
                else if (*p == 'T') show_type = 1;
                else if (*p == 'k') { human = 0; meg = 0; }
                else if (*p == 'm') { human = 0; meg = 1; }
            }
            continue;
        }
        int idx = -1;
        if (a[0] && a[1] == ':' && isalpha((unsigned char)a[0]))
            idx = tolower((unsigned char)a[0]) - 'a';
        else {
            wchar_t *w = path_to_win(a);
            wchar_t wfull[MAX_PATH];
            if (GetFullPathNameW(w, MAX_PATH, wfull, NULL) && wfull[1] == L':')
                idx = towlower(wfull[0]) - L'a';
            xfree(w);
        }
        if (idx >= 0 && idx < 26) want[idx] = 1;
        operands = 1;
    }
    if (show_type && meg)
        out("Filesystem     Type 1M-blocks   Used Available Use% Mounted on\n");
    else if (show_type)
        out("Filesystem     Type 1K-blocks      Used Available Use% Mounted on\n");
    else if (meg)
        out("Filesystem     1M-blocks   Used Available Use% Mounted on\n");
    else
        out("Filesystem     1K-blocks      Used Available Use% Mounted on\n");
    for (char letter = 'A'; letter <= 'Z'; letter++) {
        /* 给了操作数就只报它所在的文件系统，GNU df 也是这个语义 */
        if (operands && !want[tolower((unsigned char)letter) - 'a']) continue;
        wchar_t root[4] = {(wchar_t)letter, L':', L'\\', 0};
        UINT type = GetDriveTypeW(root);
        if (type == DRIVE_NO_ROOT_DIR || type == DRIVE_UNKNOWN) continue;
        ULARGE_INTEGER free_bytes, total_bytes, total_free_raw;
        if (!GetDiskFreeSpaceExW(root, &free_bytes, &total_bytes, &total_free_raw)) continue;
        unsigned long long total = total_bytes.QuadPart / 1024;
        unsigned long long avail = free_bytes.QuadPart / 1024;
        unsigned long long total_free = total_free_raw.QuadPart / 1024;
        /* used has to come from the free-for-everyone figure: `avail` is what
           this user may still write, so quota would inflate `used` */
        unsigned long long used = total > total_free ? total - total_free : 0;
        if (meg) {
            total /= 1024;
            avail /= 1024;
            used /= 1024;
        }
        int pct = total ? (int)(used * 100 / total) : 0;
        char fstype[32] = "unknown";
        if (show_type) {
            wchar_t wtype[32] = {0};
            if (GetVolumeInformationW(root, NULL, 0, NULL, NULL, NULL, wtype, 32) && wtype[0]) {
                char tmp[64];
                int n = WideCharToMultiByte(CP_UTF8, 0, wtype, -1, tmp, (int)sizeof tmp, NULL, NULL);
                if (n > 0) snprintf(fstype, sizeof fstype, "%s", tmp);
            }
        }
        if (human) {
            strbuf a, b, c;
            sb_init(&a);
            sb_init(&b);
            sb_init(&c);
            human_size(total * 1024, &a);
            human_size(used * 1024, &b);
            human_size(avail * 1024, &c);
            if (show_type)
                outf("/%c    %8s %8s %9s %9s %3d%% /%c\n", (char)tolower(letter), fstype,
                     sb_cstr(&a), sb_cstr(&b), sb_cstr(&c), pct, (char)tolower(letter));
            else
                outf("/%c              %8s %9s %9s %3d%% /%c\n", (char)tolower(letter),
                     sb_cstr(&a), sb_cstr(&b), sb_cstr(&c), pct, (char)tolower(letter));
            sb_free(&a);
            sb_free(&b);
            sb_free(&c);
        } else {
            if (show_type)
                outf("/%c    %8s %10llu %9llu %9llu %3d%% /%c\n", (char)tolower(letter), fstype,
                     total, used, avail, pct, (char)tolower(letter));
            else
                outf("/%c           %10llu %9llu %9llu %3d%% /%c\n", (char)tolower(letter), total,
                     used, avail, pct, (char)tolower(letter));
        }
    }
    return 0;
}

/* ------------------------------------------------------------------ tree */

static void tree_walk(const char *path, const char *prefix, int show_all, int dirs_only, int full,
                      int show_size, int maxdepth, int depth, unsigned *dirs, unsigned *files) {
    if (maxdepth > 0 && depth >= maxdepth) return;
    wchar_t *wroot = path_to_win(path);
    DWORD root_attrs = wroot ? GetFileAttributesW(wroot) : INVALID_FILE_ATTRIBUTES;
    xfree(wroot);
    if (root_attrs != INVALID_FILE_ATTRIBUTES &&
        (root_attrs & FILE_ATTRIBUTE_REPARSE_POINT))
        return; /* 目录联接不展开，避免环 */
    diriter it;
    if (dir_open(&it, path) < 0) return;
    strvec names;
    sv_init(&names);
    strvec dirflags;
    sv_init(&dirflags);
    direntry e;
    while (dir_next(&it, &e) > 0) {
        if (!show_all && e.name[0] == '.') {
            xfree(e.name);
            continue;
        }
        if (dirs_only && !e.is_dir) {
            xfree(e.name);
            continue;
        }
        sv_push(&names, e.name);
        sv_push(&dirflags, (e.is_dir && !e.is_link) ? "1" : "0");
        xfree(e.name);
    }
    dir_close(&it);
    for (size_t i = 0; i < names.count; i++) {
        int last = (i + 1 == names.count);
        char *shown = full ? path_join(path, names.items[i]) : xstrdup(names.items[i]);
        if (show_size) {
            char *ep = path_join(path, names.items[i]);
            statinfo st;
            unsigned long long sz = 0;
            if (stat_fill(ep, &st, 1) == 0) sz = st.size;
            xfree(ep);
            outf("%s%s%s[%6llu]  %s\n", prefix, last ? "\xe2\x94\x94\xe2\x94\x80\xe2\x94\x80 "
                                                       : "\xe2\x94\x9c\xe2\x94\x80\xe2\x94\x80 ",
                 "", sz, shown);
        } else {
            outf("%s%s%s\n", prefix, last ? "\xe2\x94\x94\xe2\x94\x80\xe2\x94\x80 "   /* └── */
                                          : "\xe2\x94\x9c\xe2\x94\x80\xe2\x94\x80 ", /* ├── */
                 shown);
        }
        xfree(shown);
        if (dirflags.items[i][0] == '1') {
            (*dirs)++;
            strbuf np;
            sb_init(&np);
            sb_adds(&np, prefix);
            sb_adds(&np, last ? "    "
                              : "\xe2\x94\x82   "); /* │   */
            char *sub = path_join(path, names.items[i]);
            tree_walk(sub, sb_cstr(&np), show_all, dirs_only, full, show_size, maxdepth, depth + 1, dirs, files);
            xfree(sub);
            sb_free(&np);
        } else {
            (*files)++;
        }
    }
    sv_free(&names);
    sv_free(&dirflags);
}

/* tree — 树形列出目录。
 * 用法：tree [-L 层数] [路径]
 * 要点：跳过重解析点，深度与条目数有上限。
 */
int applet_tree(int argc, char **argv) {
    int show_all = 0, dirs_only = 0, full = 0, show_size = 0, maxdepth = 0, noreport = 0;
    int i = 1;
    for (; i < argc; i++) {
        if (argv[i][0] != '-' || !argv[i][1]) break;
        if (strcmp(argv[i], "--") == 0) {
            i++;
            break;
        }
        if (strcmp(argv[i], "--noreport") == 0) {
            noreport = 1;
            continue;
        }
        if (strcmp(argv[i], "-L") == 0 && i + 1 < argc) {
            maxdepth = atoi(argv[++i]);
            continue;
        }
        for (const char *p = argv[i] + 1; *p; p++) {
            switch (*p) {
            case 'a': show_all = 1; break;
            case 'd': dirs_only = 1; break;
            case 'f': full = 1; break;
            case 's': show_size = 1; break;
            default:
                errf("tree: invalid option -- '%c'\n", *p);
                return 1;
            }
        }
    }
    const char *root = (i < argc) ? argv[i] : ".";
    out(root);
    out("\n");
    unsigned dirs = 0, files = 0;
    tree_walk(root, "", show_all, dirs_only, full, show_size, maxdepth, 0, &dirs, &files);
    if (!noreport) {
        if (dirs_only) outf("\n%u director%s\n", dirs, dirs == 1 ? "y" : "ies");
        else
            outf("\n%u director%s, %u file%s\n", dirs, dirs == 1 ? "y" : "ies", files,
                 files == 1 ? "" : "s");
    }
    return 0;
}

/* ---------------------------------------------------------------- mktemp */

/* 把模板末尾连续 3 个以上的 X 换成随机字符；没有足够的 X 就报错（GNU 行为） */
static int mktemp_fill_x(char *path) {
    size_t len = strlen(path), run = 0;
    while (run < len && path[len - 1 - run] == 'X') run++;
    if (run < 3) return -1;
    static const char cs[] = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789";
    LARGE_INTEGER li;
    QueryPerformanceCounter(&li);
    unsigned seed = (unsigned)li.QuadPart ^ (unsigned)GetCurrentProcessId();
    for (size_t k = 0; k < run; k++) {
        seed = seed * 1103515245u + 12345u;
        path[len - run + k] = cs[(seed >> 16) % (sizeof(cs) - 1)];
    }
    return 0;
}

/* mktemp — 创建临时文件或目录。
 * 用法：mktemp [-d] [模板]
 * 要点：模板必须含至少三个连续的 X。
 */
int applet_mktemp(int argc, char **argv) {
    int make_dir = 0, dry = 0;
    const char *pdir = NULL;
    const char *template = NULL;
    int i = 1;
    for (; i < argc; i++) {
        const char *a = argv[i];
        if (strcmp(a, "--") == 0) {
            i++;
            break;
        }
        if (strcmp(a, "-d") == 0 || strcmp(a, "--directory") == 0) {
            make_dir = 1;
            continue;
        }
        if (strcmp(a, "-u") == 0 || strcmp(a, "--dry-run") == 0) {
            dry = 1;
            continue;
        }
        if (strcmp(a, "-t") == 0 || strcmp(a, "--temporary") == 0) {
            if (!pdir) pdir = ""; /* 空串表示“用系统临时目录”；显式 -p 优先 */
            continue;
        }
        if (strncmp(a, "--tmpdir=", 9) == 0) {
            pdir = a + 9;
            continue;
        }
        if (strcmp(a, "--tmpdir") == 0) {
            pdir = (i + 1 < argc) ? argv[++i] : "";
            continue;
        }
        if (strncmp(a, "-p", 2) == 0) {
            const char *v = a[2] ? a + 2 : (i + 1 < argc ? argv[++i] : NULL);
            if (!v) {
                errf("mktemp: option requires an argument -- 'p'\n");
                return 1;
            }
            pdir = v;
            continue;
        }
        if (a[0] == '-' && a[1]) {
            errf("mktemp: invalid option -- '%c'\n", a[1]);
            return 1;
        }
        break;
    }
    if (i < argc) template = argv[i];
    if (!template) {
        /* 没有模板时 --tmpdir 隐含生效：GNU 的 mktemp 落在 /tmp 而不是当前目录 */
        template = "tmp.XXXXXXXXXX";
        if (!pdir) pdir = "";
    }

    strbuf path;
    sb_init(&path);
    if (pdir) {
        /* -p/-t：目录由选项给出，模板只取最后一段（GNU 也是这么拼的） */
        if (*pdir) {
            sb_adds(&path, pdir);
            if (path.len && path.data[path.len - 1] != '/') sb_addc(&path, '/');
        } else {
            wchar_t tmpdir[MAX_PATH + 1];
            DWORD n = GetTempPathW(MAX_PATH, tmpdir);
            if (!n) {
                errf("mktemp: cannot determine temporary directory\n");
                sb_free(&path);
                return 1;
            }
            char *u = w_to_u8(tmpdir);
            sb_adds(&path, u);
            xfree(u);
            if (path.len && path.data[path.len - 1] != '/' && path.data[path.len - 1] != '\\')
                sb_addc(&path, '/');
        }
        const char *base = template;
        for (const char *q = template; *q; q++)
            if (*q == '/' || *q == '\\') base = q + 1;
        sb_adds(&path, base);
    } else {
        sb_adds(&path, template);
    }

    for (int attempt = 0; attempt < 128; attempt++) {
        char *cand = xstrdup(sb_cstr(&path));
        if (mktemp_fill_x(cand) < 0) {
            errf("mktemp: too few X's in template '%s'\n", template);
            xfree(cand);
            sb_free(&path);
            return 1;
        }
        wchar_t *w = path_to_win(cand);
        int ok;
        if (dry) {
            ok = !ws_file_exists(cand);
        } else if (make_dir) {
            ok = CreateDirectoryW(w, NULL) ? 1 : 0;
        } else {
            HANDLE h = CreateFileW(w, GENERIC_WRITE, 0, NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
            ok = h != INVALID_HANDLE_VALUE;
            if (ok) CloseHandle(h);
        }
        xfree(w);
        if (ok) {
            out(cand);
            out("\n");
            xfree(cand);
            sb_free(&path);
            return 0;
        }
        xfree(cand);
    }
    errf("mktemp: failed to create %s via template '%s'\n", make_dir ? "directory" : "file", template);
    sb_free(&path);
    return 1;
}

/* --------------------------------------------------------------- truncate */

/* -s 的取值：可带 + / - 前缀表示相对当前尺寸，可带 K/M/G/T 之类的二进制后缀 */
static int truncate_size(const char *s, long long *out, int *rel) {
    *rel = 0;
    if (*s == '+') {
        *rel = 1;
        s++;
    } else if (*s == '-') {
        *rel = -1;
        s++;
    }
    char *end = NULL;
    long long v = _strtoi64(s, &end, 10);
    if (end == s) return -1;
    long long mul = 1;
    if (*end) {
        switch (*end) {
        case 'K': mul = 1024LL; break;
        case 'k': mul = 1000LL; break;
        case 'M': mul = 1024LL * 1024; break;
        case 'G': mul = 1024LL * 1024 * 1024; break;
        case 'T': mul = 1024LL * 1024 * 1024 * 1024; break;
        case 'B': mul = 1; break;
        default: return -1;
        }
        end++;
        if (*end == 'B' || *end == 'i' || *end == 'b') end++;
        if (*end) return -1;
    }
    *out = v * mul;
    return 0;
}

/* truncate — 调整文件长度。
 * 用法：truncate -s 大小 文件...
 * 要点：扩展部分填 0，收缩会直接截断。
 */
int applet_truncate(int argc, char **argv) {
    long long size = -1;
    int rel = 0, have_size = 0;
    const char *ref = NULL;
    int i = 1;
    for (; i < argc; i++) {
        if (strcmp(argv[i], "--") == 0) { i++; break; }
        if (strcmp(argv[i], "-s") == 0 && i + 1 < argc) {
            i++;
            if (truncate_size(argv[i], &size, &rel) < 0) {
                errf("truncate: invalid number: '%s'\n", argv[i]);
                return 1;
            }
            have_size = 1;
            continue;
        }
        if (strncmp(argv[i], "-s", 2) == 0 && argv[i][2]) {
            if (truncate_size(argv[i] + 2, &size, &rel) < 0) {
                errf("truncate: invalid number: '%s'\n", argv[i] + 2);
                return 1;
            }
            have_size = 1;
            continue;
        }
        if (strcmp(argv[i], "--reference") == 0 && i + 1 < argc) {
            ref = argv[++i];
            continue;
        }
        if (strncmp(argv[i], "--reference=", 12) == 0) {
            ref = argv[i] + 12;
            continue;
        }
        if (strncmp(argv[i], "-r", 2) == 0) {
            const char *v = argv[i][2] ? argv[i] + 2 : (i + 1 < argc ? argv[++i] : NULL);
            if (!v) {
                errf("truncate: option requires an argument -- 'r'\n");
                return 1;
            }
            ref = v;
            continue;
        }
        if (argv[i][0] == '-') continue;
        break;
    }
    if (ref) {
        wchar_t *rw = path_to_win(ref);
        WIN32_FILE_ATTRIBUTE_DATA fad;
        BOOL ok = rw && GetFileAttributesExW(rw, GetFileExInfoStandard, &fad);
        xfree(rw);
        if (!ok) {
            errf("truncate: failed to open '%s': No such file or directory\n", ref);
            return 1;
        }
        ULARGE_INTEGER u;
        u.LowPart = fad.nFileSizeLow;
        u.HighPart = fad.nFileSizeHigh;
        size = (long long)u.QuadPart;
        rel = 0;
        have_size = 1;
    }
    if (!have_size || i >= argc) {
        errf("truncate: missing operand\n");
        return 1;
    }
    int status = 0;
    for (; i < argc; i++) {
        wchar_t *w = path_to_win(argv[i]);
        HANDLE h = CreateFileW(w, GENERIC_WRITE | GENERIC_READ,
                               FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                               OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
        xfree(w);
        if (h == INVALID_HANDLE_VALUE) {
            DWORD err = GetLastError();
            if (err == ERROR_ACCESS_DENIED && forward_denied(argc, argv, &status)) return status;
            ws_seterr_from_win32(err);
            errf("truncate: cannot open '%s': %s\n", argv[i], ws_strerror());
            status = 1;
            continue;
        }
        long long target = size;
        if (rel) {
            /* GNU 允许 -s +N / -s -N / -s -N% 之类的相对尺寸 */
            LARGE_INTEGER cur;
            if (!GetFileSizeEx(h, &cur)) cur.QuadPart = 0;
            target = cur.QuadPart + rel * size;
            if (target < 0) target = 0;
        }
        LARGE_INTEGER li;
        li.QuadPart = target;
        SetFilePointerEx(h, li, NULL, FILE_BEGIN);
        SetEndOfFile(h);
        CloseHandle(h);
    }
    return status;
}
