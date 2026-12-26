/* ============================================================================
 * extra2.c — 计算器与进程检索类 applet
 *
 * 包含：bc、iconv、killall、pgrep、pidof、pkill。
 *
 * 注意点
 *   - bc 是 long double 实现，scale 只影响输出小数位，不是任意精度；
 *   - iconv 只做 UTF-8/UTF-16/ANSI/GBK 之间的转换，未知编码明确报错；
 *   - pgrep/pkill 的模式匹配用 ERE，-f 匹配完整命令行，-x 要求全串匹配；
 *     结束进程前先 OpenProcess，被拒时按统一规则提示 sudo。
 * ==========================================================================*/
#include "shell.h"
#include "elevate.h"
#include "regex.h"
#include <ctype.h>
#include <tlhelp32.h> /* WIN32_LEAN_AND_MEAN leaves the process snapshot out */

/* --------------------------------------------------------------------- bc */

#define BC_VARS 26

typedef struct {
    const char *p;
    int err;
    int scale;
    int ibase, obase;
    long double var[BC_VARS];
    int is_set[BC_VARS];
} bcstate;

/* bc 的数字按当前 ibase 读：0-9 与 A-Z，大写小写都行 */
static long double bc_number(bcstate *b) {
    int base = (b->ibase >= 2 && b->ibase <= 36) ? b->ibase : 10;
    long double v = 0;
    int digits = 0;
    while (isalnum((unsigned char)*b->p)) {
        int c = toupper((unsigned char)*b->p);
        int d = (c >= '0' && c <= '9') ? c - '0' : (c >= 'A' && c <= 'Z') ? c - 'A' + 10 : -1;
        if (d < 0 || d >= base) break;
        v = v * base + d;
        b->p++;
        digits++;
    }
    if (digits == 0) {
        b->err = 1;
        return 0;
    }
    if (*b->p == '.') {
        b->p++;
        long double frac = 1;
        while (isalnum((unsigned char)*b->p)) {
            int c = toupper((unsigned char)*b->p);
            int d = (c >= '0' && c <= '9') ? c - '0' : (c >= 'A' && c <= 'Z') ? c - 'A' + 10 : -1;
            if (d < 0 || d >= base) break;
            frac /= base;
            v += d * frac;
            b->p++;
        }
    }
    return v;
}

static void bc_skip(bcstate *b) {
    while (*b->p == ' ' || *b->p == '\t' || *b->p == '\r') b->p++;
}

static long double bc_trunc(long double v, int scale) {
    long double f = 1;
    for (int i = 0; i < scale; i++) f *= 10;
    long double x = v * f;
    /* beyond 64-bit there is no fractional part left to cut off */
    if (x > 9.0e18L || x < -9.0e18L) return v;
    /* truncate toward zero the way bc does */
    if (x < 0) return -((long double)(long long)(-x)) / f;
    return ((long double)(long long)x) / f;
}

static long double bc_expr(bcstate *b);

static long double bc_primary(bcstate *b) {
    bc_skip(b);
    if (*b->p == '(') {
        b->p++;
        long double v = bc_expr(b);
        bc_skip(b);
        if (*b->p == ')') b->p++;
        else b->err = 1;
        return v;
    }
    if (*b->p == '-') {
        b->p++;
        return -bc_primary(b);
    }
    /* bc 里变量只有单个小写字母；大写字母与多字符串都是数字（FF、ff 都是 255） */
    if (isalpha((unsigned char)*b->p) &&
        (!islower((unsigned char)*b->p) || isalnum((unsigned char)b->p[1]) ||
         b->p[1] == '.')) {
        return bc_number(b);
    }
    if (islower((unsigned char)*b->p)) {
        int idx = *b->p - 'a';
        b->p++;
        if (idx < 0 || idx >= BC_VARS) return 0;
        if (b->is_set[idx]) return b->var[idx];
        return 0;
    }
    if (isalnum((unsigned char)*b->p) || *b->p == '.') return bc_number(b);
    b->err = 1;
    return 0;
}

static long double bc_power(bcstate *b) {
    long double base = bc_primary(b);
    bc_skip(b);
    if (*b->p == '^') {
        b->p++;
        long double e = bc_power(b);
        if (e != (long double)(long long)e) {
            b->err = 1; /* bc only takes integer exponents */
            return 0;
        }
        long double r = 1;
        long long n = (long long)e;
        int neg = n < 0;
        if (neg) n = -n;
        for (long long i = 0; i < n && r != 0; i++) r *= base;
        if (neg && r != 0) r = 1 / r;
        return bc_trunc(r, b->scale);
    }
    return base;
}

static long double bc_term(bcstate *b) {
    long double v = bc_power(b);
    for (;;) {
        bc_skip(b);
        char op = *b->p;
        if (op != '*' && op != '/' && op != '%') return v;
        b->p++;
        long double rhs = bc_power(b);
        if (op == '*') {
            v = v * rhs;
        } else if (rhs == 0) {
            b->err = 2;
            return 0;
        } else if (op == '/') {
            v = bc_trunc(v / rhs, b->scale);
        } else {
            long double q = bc_trunc(v / rhs, 0);
            v = v - q * rhs;
        }
    }
}

static long double bc_expr(bcstate *b) {
    long double v = bc_term(b);
    for (;;) {
        bc_skip(b);
        char op = *b->p;
        if (op != '+' && op != '-') return v;
        b->p++;
        long double rhs = bc_term(b);
        v = (op == '+') ? v + rhs : v - rhs;
    }
}

static void bc_put_base(long long v, int base, strbuf *b) {
    static const char digits[] = "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZ";
    if (base < 2 || base > 36) base = 10;
    char tmp[80];
    int n = 0;
    unsigned long long u = (v < 0) ? 0ULL - (unsigned long long)v : (unsigned long long)v;
    do {
        tmp[n++] = digits[u % (unsigned)base];
        u /= (unsigned)base;
    } while (u && n < (int)sizeof tmp);
    if (v < 0) sb_addc(b, '-');
    while (n > 0) sb_addc(b, tmp[--n]);
}

static void bc_print(long double v, const bcstate *st) {
    long long iv = (long long)v;
    int exact = (v == (long double)iv);
    strbuf b;
    sb_init(&b);
    if (st->obase == 10) {
        if (exact && st->scale == 0) {
            sb_printf(&b, "%lld", iv);
        } else {
            /* 不把 long double 交给 CRT 的 %Lf：MinGW/UCRT 上它的 long double
               ABI 与格式化实现不一致，会把小数输出成 0.000。这里按 scale 手工
               截断并逐位展开，与 bc 的“向零截断”语义一致。 */
            long double av = v < 0 ? -v : v;
            long double t = bc_trunc(av, st->scale);
            long long whole = (long long)t;
            if (v < 0) sb_addc(&b, '-');
            /* GNU bc 对 |x|<1 的小数省略前导 0，输出 .125 而不是 0.125 */
            if (whole != 0 || st->scale == 0) sb_printf(&b, "%lld", whole);
            if (st->scale > 0) {
                sb_addc(&b, '.');
                long double f = 1;
                for (int k = 0; k < st->scale; k++) f *= 10;
                long long frac = (long long)((t - (long double)whole) * f + 0.5L);
                if (frac < 0) frac = 0;
                if (frac >= (long long)f) frac = (long long)f - 1;
                for (int k = st->scale - 1; k >= 0; k--) {
                    long long div = 1;
                    for (int j = 0; j < k; j++) div *= 10;
                    sb_addc(&b, (char)('0' + (frac / div) % 10));
                }
            }
        }
    } else {
        bc_put_base(iv, st->obase, &b);
        if (!exact && st->scale > 0) {
            /* 小数部分按 obase 逐位展开，位数取 scale */
            sb_addc(&b, '.');
            long double frac = v - (long double)iv;
            if (frac < 0) frac = -frac;
            for (int k = 0; k < st->scale; k++) {
                frac *= st->obase;
                int d = (int)frac;
                if (d < 0) d = 0;
                if (d >= st->obase) d = st->obase - 1;
                sb_addc(&b, "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZ"[d]);
                frac -= d;
            }
        }
    }
    out(sb_cstr(&b));
    out("\n");
    sb_free(&b);
}

/* `ibase=`, `obase=`, `scale=` 必须整词匹配，否则 `i=1` 之类的赋值会被误吞 */
static int bc_kw_assign(const char *s, const char *kw, const char **rest) {
    size_t n = strlen(kw);
    if (strncmp(s, kw, n) != 0) return 0;
    const char *q = s + n;
    while (*q == ' ' || *q == '\t') q++;
    if (*q != '=') return 0;
    *rest = q + 1;
    return 1;
}

/* one statement: `scale=N`, `name=expr` (silent) or `expr` (printed) */
static int bc_statement(bcstate *b, const char *stmt) {
    b->p = stmt;
    b->err = 0;
    bc_skip(b);
    if (!*b->p) return 0;
    const char *rest = NULL;
    if (bc_kw_assign(b->p, "scale", &rest)) {
        int v = atoi(rest);
        b->scale = v < 0 ? 0 : v;
        return 0;
    }
    if (bc_kw_assign(b->p, "ibase", &rest)) {
        int v = atoi(rest);
        if (v < 2 || v > 36) {
            errf("bc: ibase must be between 2 and 36\n");
            return -1;
        }
        b->ibase = v;
        return 0;
    }
    if (bc_kw_assign(b->p, "obase", &rest)) {
        int v = atoi(rest);
        if (v < 2 || v > 36) {
            errf("bc: obase must be between 2 and 36\n");
            return -1;
        }
        b->obase = v;
        return 0;
    }
    if (isalpha((unsigned char)*b->p) && b->p[1] == '=') {
        int idx = tolower((unsigned char)*b->p) - 'a';
        b->p += 2;
        long double v = bc_expr(b);
        b->is_set[idx] = 1;
        b->var[idx] = v;
        return b->err ? -1 : 0;
    }
    long double v = bc_expr(b);
    if (b->err) return -1;
    bc_print(v, b);
    return 0;
}

/* bc — 表达式计算器。
 * 用法：bc [-l] [文件]
 * 要点：内部用 long double，scale 只控制输出小数位，不是任意精度。
 */
int applet_bc(int argc, char **argv) {
    int i = 1;
    if (i < argc && argv[i][0] == '-' && argv[i][1]) {
        errf("bc: invalid option -- '%c'\n", argv[i][1]);
        return 2;
    }
    strbuf in;
    sb_init(&in);
    if (i >= argc) {
        if (read_stdin_all(&in) < 0) {
            sb_free(&in);
            return 1;
        }
    } else {
        for (int k = i; k < argc; k++) {
            size_t len = 0;
            char *data = read_file_all("bc", argv[k], &len);
            if (!data) {
                sb_free(&in);
                return 1;
            }
            sb_add(&in, data, len);
            xfree(data);
        }
    }
    bcstate b;
    memset(&b, 0, sizeof(b));
    b.ibase = 10;
    b.obase = 10;
    b.scale = 0;
    strvec stmts;
    sv_init(&stmts);
    /* statements are separated by ';' or newline */
    char *text = sb_steal(&in);
    char *start = text;
    for (char *p = text;; p++) {
        if (*p == ';' || *p == '\n' || *p == 0) {
            char save = *p;
            *p = 0;
            sv_push(&stmts, start);
            *p = save;
            if (!save) break;
            start = p + 1;
        }
    }
    int rc = 0;
    for (size_t k = 0; k < stmts.count && !rc; k++) {
        if (strcmp(ws_trim(stmts.items[k]), "quit") == 0) break;
        if (bc_statement(&b, stmts.items[k]) < 0) {
            if (b.err == 2) errf("bc: divide by zero\n");
            else errf("bc: syntax error\n");
            rc = 1;
        }
    }
    sv_free(&stmts);
    xfree(text);
    return rc;
}

/* ---------------------------------------------------------- process table */

typedef int (*proc_visit)(DWORD pid, const char *name, void *ctx);

static int proc_each(proc_visit cb, void *ctx) {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return -1;
    PROCESSENTRY32W pe;
    pe.dwSize = sizeof(pe);
    int rc = 0;
    if (Process32FirstW(snap, &pe)) {
        do {
            char *name = w_to_u8(pe.szExeFile);
            if (name && cb(pe.th32ProcessID, name, ctx) != 0) rc = 1;
            xfree(name);
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    return rc;
}

static char *proc_path(DWORD pid) {
    char *result = NULL;
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) return NULL;
    wchar_t buf[1024];
    DWORD n = (DWORD)(sizeof(buf) / sizeof(buf[0]));
    if (QueryFullProcessImageNameW(h, 0, buf, &n)) result = w_to_u8(buf);
    CloseHandle(h);
    return result;
}

/* 读取进程的完整命令行（NtQueryInformationProcess + ProcessCommandLineInformation）。
   Win8.1 起可用；失败时返回 NULL，让调用者退回进程名/映像路径。 */
typedef struct {
    USHORT Length;
    USHORT MaximumLength;
    wchar_t *Buffer;
} ws_ustr;
typedef LONG(WINAPI *ws_ntqip_fn)(HANDLE, ULONG, PVOID, ULONG, PULONG);

static char *proc_cmdline(DWORD pid) {
    static ws_ntqip_fn fn = NULL;
    static int probed = 0;
    if (!probed) {
        probed = 1;
        HMODULE nt = GetModuleHandleW(L"ntdll.dll");
        if (nt) fn = (ws_ntqip_fn)(void *)GetProcAddress(nt, "NtQueryInformationProcess");
    }
    if (!fn) return NULL;
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) return NULL;
    ULONG size = 4096;
    char *buf = (char *)xmalloc(size);
    LONG st = -1;
    for (;;) {
        ULONG ret = 0;
        st = fn(h, 60 /* ProcessCommandLineInformation */, buf, size, &ret);
        if ((ULONG)st == 0xC0000004UL || (ULONG)st == 0x80000005UL) { /* length mismatch / overflow */
            size = (ret > size ? ret : size * 2) + 256;
            buf = (char *)xrealloc(buf, size);
            continue;
        }
        break;
    }
    CloseHandle(h);
    char *result = NULL;
    if (st >= 0 && size >= sizeof(ws_ustr)) {
        ws_ustr *u = (ws_ustr *)buf;
        if (u->Length && u->Buffer) {
            size_t wlen = u->Length / sizeof(wchar_t);
            wchar_t *tmp = (wchar_t *)xmalloc((wlen + 1) * sizeof(wchar_t));
            memcpy(tmp, u->Buffer, wlen * sizeof(wchar_t));
            tmp[wlen] = 0;
            result = w_to_u8(tmp);
            xfree(tmp);
        }
    }
    xfree(buf);
    return result;
}

typedef struct {
    const char *pattern;
    regex *re;
    int match_full;
    int exact;
    int list_name;
    int list_args; /* pgrep -a: 输出 PID 与完整命令行 */
    int terminate;
    int quiet;     /* collect only, print nothing (used by -0 probes) */
    int skip_self;
    int space_sep; /* pidof prints one space separated line */
    strvec *sink;
    int sig;
    int home;
    int found;
    int failed;
} procmatch;

static int proc_try_kill(DWORD pid, int sig) {
    HANDLE h = OpenProcess(PROCESS_TERMINATE, FALSE, pid);
    if (!h) return -1;
    int ok = TerminateProcess(h, (UINT)(sig > 0 ? 128 + sig : 0)) ? 0 : -1;
    CloseHandle(h);
    return ok;
}

static int procmatch_one(DWORD pid, const char *name, void *ctx) {
    procmatch *m = (procmatch *)ctx;
    if (m->skip_self && (int)pid == m->home) return 0;
    char *full = NULL;
    const char *subject = name;
    if (m->match_full || m->list_args) {
        full = proc_cmdline(pid);
        if (!full) full = proc_path(pid);
        if (m->match_full && full) subject = full;
    }
    int hit = 0;
    if (m->exact) {
        hit = ws_strcasecmp(subject, m->pattern) == 0;
        if (!hit && !m->match_full) {
            /* accept `sleep` for `sleep.exe` */
            size_t n = strlen(name), pn = strlen(m->pattern);
            if (n > 4 && ws_strcasecmp(name + n - 4, ".exe") == 0 && pn == n - 4 &&
                ws_strncasecmp(name, m->pattern, pn) == 0)
                hit = 1;
        }
    } else if (m->re) {
        hit = re_search(m->re, subject, strlen(subject), 0, NULL, 0);
    }
    if (hit) {
        m->found = 1;
        if (m->terminate) {
            if (proc_try_kill(pid, m->sig) != 0) m->failed = 1;
        } else if (m->sink) {
            strbuf id;
            sb_init(&id);
            sb_printf(&id, "%lu", (unsigned long)pid);
            sv_push(m->sink, sb_cstr(&id));
            sb_free(&id);
        } else if (m->quiet) {
            /* nothing to print */
        } else if (m->list_args) {
            outf("%lu %s\n", (unsigned long)pid, full ? full : name);
        } else if (m->list_name) {
            outf("%lu %s\n", (unsigned long)pid, name);
        } else {
            outf("%lu\n", (unsigned long)pid);
        }
    }
    xfree(full);
    return 0;
}

static int procmatch_run(procmatch *m) {
    m->home = (int)GetCurrentProcessId();
    m->skip_self = 1;
    m->re = m->exact ? NULL : re_compile(m->pattern, 1, 0);
    if (!m->exact && !m->re) {
        errf("%s: %s: invalid pattern\n", m->terminate ? "pkill" : "pgrep", m->pattern);
        return 2;
    }
    proc_each(procmatch_one, m);
    if (m->re) re_free(m->re);
    if (m->failed) return 1;
    return m->found ? 0 : 1;
}

/* pgrep — 按名称或命令行查找进程。
 * 用法：pgrep [-f] [-x] 模式
 * 要点：输出 pid；未命中返回 1。
 */
int applet_pgrep(int argc, char **argv) {
    procmatch m;
    memset(&m, 0, sizeof(m));
    int i = 1;
    for (; i < argc; i++) {
        const char *a = argv[i];
        if (strcmp(a, "--") == 0) {
            i++;
            break;
        }
        if (a[0] != '-' || !a[1]) break;
        for (const char *p = a + 1; *p; p++) {
            switch (*p) {
            case 'l': m.list_name = 1; break;
            case 'a': m.list_args = 1; break;
            case 'f': m.match_full = 1; break;
            case 'x': m.exact = 1; break;
            default:
                errf("pgrep: invalid option -- '%c'\n", *p);
                return 2;
            }
        }
    }
    if (i >= argc) {
        errf("pgrep: no matching criteria specified\n");
        return 2;
    }
    m.pattern = argv[i];
    return procmatch_run(&m);
}

static int kill_common(const char *prog, int argc, char **argv, int exact, int list_name) {
    procmatch m;
    memset(&m, 0, sizeof(m));
    m.terminate = 1;
    m.sig = 15;
    m.exact = exact;
    m.list_name = list_name;
    int i = 1;
    for (; i < argc; i++) {
        const char *a = argv[i];
        if (strcmp(a, "-9") == 0 || strcmp(a, "-KILL") == 0 || strcmp(a, "--signal=KILL") == 0) {
            m.sig = 9;
            continue;
        }
        if (strcmp(a, "-TERM") == 0 || strcmp(a, "-15") == 0 || strcmp(a, "--signal=TERM") == 0) {
            m.sig = 15;
            continue;
        }
        if (strcmp(a, "-0") == 0) {
            m.sig = 0;
            continue;
        }
        if (a[0] == '-' && a[1] && strspn(a + 1, "fx") == strlen(a + 1)) {
            for (const char *p = a + 1; *p; p++) {
                if (*p == 'f') m.match_full = 1;
                else if (*p == 'x') m.exact = 1;
            }
            continue;
        }
        if (a[0] == '-' && a[1]) {
            errf("%s: invalid option -- '%c'\n", prog, a[1]);
            return 2;
        }
        break;
    }
    if (i >= argc) {
        errf("%s: no process name specified\n", prog);
        return 2;
    }
    int rc = 0;
    for (; i < argc; i++) {
        m.pattern = argv[i];
        m.found = 0;
        if (m.sig == 0) {
            /* `pkill -0` only probes: match, print nothing, kill nothing */
            procmatch probe = m;
            probe.terminate = 0;
            probe.quiet = 1;
            probe.list_name = 0;
            if (procmatch_run(&probe) != 0) rc = 1;
            continue;
        }
        int st = procmatch_run(&m);
        if (m.failed) {
            /* some matches belonged to another account or a service: with a
               cached sudo session the whole command can run as SYSTEM */
            int frc = 1;
            if (ws_elevate_forward(argc, argv, &frc)) return frc;
            errf("%s: %s: operation not permitted\n", prog, argv[i]);
            rc = 1;
            continue;
        }
        if (st == 1 && !m.found) {
            if (prog) errf("%s: %s: no process found\n", prog, argv[i]);
            rc = 1;
        } else if (st) {
            rc = 1;
        }
    }
    return rc;
}

/* pkill — 按模式结束进程。
 * 用法：pkill [-信号] 模式
 * 要点：先匹配再逐个打开，被拒时提示 sudo。
 */
int applet_pkill(int argc, char **argv) { return kill_common("pkill", argc, argv, 0, 0); }

/* killall — 按名称结束进程。
 * 用法：killall [-9] 名称...
 * 要点：名称不区分大小写，可省略 .exe。
 */
int applet_killall(int argc, char **argv) { return kill_common("killall", argc, argv, 1, 0); }

/* pidof — 按程序名查找 pid。
 * 用法：pidof 名称...
 * 要点：名称匹配不区分大小写。
 */
int applet_pidof(int argc, char **argv) {
    if (argc < 2) {
        errf("pidof: missing operand\n");
        return 1;
    }
    strvec pids;
    sv_init(&pids);
    for (int i = 1; i < argc; i++) {
        procmatch m;
        memset(&m, 0, sizeof(m));
        m.exact = 1;
        m.pattern = argv[i];
        m.home = (int)GetCurrentProcessId();
        m.sink = &pids;
        proc_each(procmatch_one, &m);
    }
    for (size_t k = 0; k < pids.count; k++) {
        if (k) out(" ");
        out(pids.items[k]);
    }
    if (pids.count) out("\n");
    int rc = pids.count ? 0 : 1;
    sv_free(&pids);
    return rc;
}

/* ------------------------------------------------------------------ iconv */

typedef struct {
    const char *name;
    UINT cp;
} encdef;

static const encdef g_enc[] = {
    {"UTF-8", CP_UTF8},     {"UTF8", CP_UTF8},        {"ASCII", 20127},
    {"US-ASCII", 20127},    {"ISO-8859-1", 28591},    {"LATIN1", 28591},
    {"ISO-8859-15", 28605}, {"CP1252", 1252},         {"WINDOWS-1252", 1252},
    {"CP1251", 1251},       {"WINDOWS-1251", 1251},   {"CP437", 437},
    {"CP850", 850},         {"CP936", 936},           {"GBK", 936},
    {"GB2312", 936},        {"GB18030", 54936},       {"CP950", 950},
    {"BIG5", 950},          {"CP932", 932},           {"SHIFT_JIS", 932},
    {"SJIS", 932},          {"CP949", 949},           {"EUC-KR", 949},
    {"UTF-16", 1200},       {"UTF-16LE", 1200},       {"UTF-16BE", 1201},
    {"UCS-2", 1200},        {NULL, 0}};

static int enc_cp(const char *name, UINT *cp) {
    for (int i = 0; g_enc[i].name; i++)
        if (ws_strcasecmp(g_enc[i].name, name) == 0) {
            *cp = g_enc[i].cp;
            return 0;
        }
    return -1;
}

static int iconv_decode(UINT from, const char *data, size_t len, int lossy, wchar_t **out,
                        int *outlen) {
    if (from == 1200 || from == 1201) {
        /* UTF-16 input already is the wide form: just copy (and fix the byte order) */
        int n = (int)(len / 2);
        wchar_t *w = (wchar_t *)xmalloc(((size_t)n + 1) * sizeof(wchar_t));
        memcpy(w, data, (size_t)n * 2);
        if (from == 1201)
            for (int k = 0; k < n; k++) w[k] = (wchar_t)((w[k] >> 8) | (w[k] << 8));
        *out = w;
        *outlen = n;
        return 0;
    }
    DWORD flags = lossy ? 0 : MB_ERR_INVALID_CHARS;
    int wlen = MultiByteToWideChar(from, flags, data, (int)len, NULL, 0);
    if (wlen <= 0) {
        errf("iconv: illegal input sequence\n");
        return -1;
    }
    wchar_t *w = (wchar_t *)xmalloc(((size_t)wlen + 1) * sizeof(wchar_t));
    if (MultiByteToWideChar(from, flags, data, (int)len, w, wlen) <= 0) {
        xfree(w);
        errf("iconv: illegal input sequence\n");
        return -1;
    }
    *out = w;
    *outlen = wlen;
    return 0;
}

static int iconv_encode(UINT to, const wchar_t *w, int wlen, strbuf *out) {
    if (to == 1200 || to == 1201) {
        for (int k = 0; k < wlen; k++) {
            wchar_t c = w[k];
            if (to == 1201) c = (wchar_t)((c >> 8) | (c << 8));
            sb_add(out, (const char *)&c, 2);
        }
        return 0;
    }
    int need = WideCharToMultiByte(to, 0, w, wlen, NULL, 0, NULL, NULL);
    if (need <= 0) {
        errf("iconv: cannot convert to the target encoding\n");
        return -1;
    }
    char *dst = (char *)xmalloc((size_t)need);
    int wrote = WideCharToMultiByte(to, 0, w, wlen, dst, need, NULL, NULL);
    if (wrote <= 0) {
        xfree(dst);
        errf("iconv: cannot convert to the target encoding\n");
        return -1;
    }
    sb_add(out, dst, (size_t)wrote);
    xfree(dst);
    return 0;
}

static int iconv_convert(UINT from, UINT to, const char *data, size_t len, int lossy, strbuf *out) {
    wchar_t *w = NULL;
    int wlen = 0;
    if (iconv_decode(from, data, len, lossy, &w, &wlen) != 0) return -1;
    int rc = iconv_encode(to, w, wlen, out);
    xfree(w);
    return rc;
}

static int iconv_strip_invalid_utf8(const char *data, size_t len, strbuf *out) {
    size_t i = 0;
    int bad = 0;
    while (i < len) {
        unsigned char c = (unsigned char)data[i];
        if (c < 0x80) {
            sb_addc(out, (char)c);
            i++;
            continue;
        }
        size_t need = 0;
        if (c >= 0xC2 && c <= 0xDF) need = 1;
        else if (c >= 0xE0 && c <= 0xEF) need = 2;
        else if (c >= 0xF0 && c <= 0xF4) need = 3;
        if (!need || i + need >= len) { bad = 1; i++; continue; }
        int ok = 1;
        for (size_t k = 1; k <= need; k++) {
            unsigned char cc = (unsigned char)data[i + k];
            if ((cc & 0xC0) != 0x80) { ok = 0; break; }
        }
        if (ok) {
            unsigned char c1 = (unsigned char)data[i + 1];
            if (c == 0xE0 && c1 < 0xA0) ok = 0;
            if (c == 0xED && c1 >= 0xA0) ok = 0;
            if (c == 0xF0 && c1 < 0x90) ok = 0;
            if (c == 0xF4 && c1 >= 0x90) ok = 0;
        }
        if (ok) {
            sb_add(out, data + i, need + 1);
            i += need + 1;
        } else {
            bad = 1;
            i++;
        }
    }
    return bad;
}

/* iconv — 编码转换。
 * 用法：iconv -f 源 -t 目标 [文件...]
 * 要点：支持 UTF-8/UTF-16/ANSI/GBK，未知编码明确报错。
 */
int applet_iconv(int argc, char **argv) {
    const char *from = NULL, *to = NULL, *file = NULL;
    int lossy = 0, ignore = 0, i = 1;
    for (; i < argc; i++) {
        const char *a = argv[i];
        if (strncmp(a, "-f", 2) == 0) {
            from = a[2] ? a + 2 : (i + 1 < argc ? argv[++i] : NULL);
            if (!from) {
                errf("iconv: option requires an argument -- 'f'\n");
                return 2;
            }
            continue;
        }
        if (strncmp(a, "-t", 2) == 0) {
            to = a[2] ? a + 2 : (i + 1 < argc ? argv[++i] : NULL);
            if (!to) {
                errf("iconv: option requires an argument -- 't'\n");
                return 2;
            }
            continue;
        }
        if (strcmp(a, "-c") == 0) {
            lossy = 1;
            continue;
        }
        if (a[0] == '-' && a[1]) {
            errf("iconv: invalid option -- '%c'\n", a[1]);
            return 2;
        }
        break;
    }
    if (!to) {
        if (from) {
            errf("iconv: missing target encoding (use -t)\n");
            return 2;
        }
        /* with no encodings at all GNU iconv copies the input to the output */
        from = "UTF-8";
        to = "UTF-8";
    }
    if (!from) from = "UTF-8";
    if (i < argc) file = argv[i];
    /* 处理 //IGNORE 与 //TRANSLIT 后缀 */
    char frombuf[64], tobuf[64];
    const char *slash = strstr(to, "//");
    if (slash) {
        const char *suf = slash + 2;
        if (ws_strcasecmp(suf, "IGNORE") == 0) ignore = 1;
        else if (ws_strcasecmp(suf, "TRANSLIT") == 0) lossy = 1;
        size_t bl = (size_t)(slash - to);
        if (bl >= sizeof(tobuf)) bl = sizeof(tobuf) - 1;
        memcpy(tobuf, to, bl);
        tobuf[bl] = '\0';
        to = tobuf;
    }
    slash = strstr(from, "//");
    if (slash) {
        const char *suf = slash + 2;
        if (ws_strcasecmp(suf, "IGNORE") == 0) ignore = 1;
        else if (ws_strcasecmp(suf, "TRANSLIT") == 0) lossy = 1;
        size_t bl = (size_t)(slash - from);
        if (bl >= sizeof(frombuf)) bl = sizeof(frombuf) - 1;
        memcpy(frombuf, from, bl);
        frombuf[bl] = '\0';
        from = frombuf;
    }
    UINT cf, ct;
    if (enc_cp(from, &cf) != 0) {
        errf("iconv: conversion from '%s' is not supported\n", from);
        return 1;
    }
    if (enc_cp(to, &ct) != 0) {
        errf("iconv: conversion to '%s' is not supported\n", to);
        return 1;
    }
    strbuf in;
    sb_init(&in);
    if (file) {
        size_t len = 0;
        char *data = read_file_all("iconv", file, &len);
        if (!data) {
            sb_free(&in);
            return 1;
        }
        sb_add(&in, data, len);
        xfree(data);
    } else if (read_stdin_all(&in) < 0) {
        sb_free(&in);
        return 1;
    }
    strbuf outb;
    sb_init(&outb);
    int rc;
    int lossy_bad = 0;
    if ((ignore || lossy) && cf == CP_UTF8) {
        strbuf clean;
        sb_init(&clean);
        int stripped = iconv_strip_invalid_utf8(in.data ? in.data : "", in.len, &clean);
        /* GNU iconv -c 丢弃非法序列后仍以状态 1 报告“输入不完整/非法”，
           但输出已转换出的合法部分；//IGNORE 则按 0 返回。 */
        if (lossy && stripped) lossy_bad = 1;
        rc = iconv_convert(cf, ct, clean.data ? clean.data : "", clean.len, lossy || ignore, &outb);
        sb_free(&clean);
    } else {
        if (lossy && cf != CP_UTF8) {
            int probe = MultiByteToWideChar(cf, MB_ERR_INVALID_CHARS, in.data ? in.data : "",
                                            (int)in.len, NULL, 0);
            if (probe <= 0) lossy_bad = 1;
        }
        rc = iconv_convert(cf, ct, in.data ? in.data : "", in.len, lossy || ignore, &outb);
    }
    if (rc == 0 && ws_io) io_write(ws_io, 0, outb.data, outb.len);
    sb_free(&outb);
    sb_free(&in);
    return rc == 0 && !lossy_bad ? 0 : 1;
}
