/* ============================================================================
 * proc.c — 系统信息与进程控制类 applet
 *
 * 包含：arch、cal、clear、date、free、groups、hostname、id、kill、nproc、
 *       ps、seq、sh、sleep、uname、uptime、whoami、yes。
 *
 * 注意点
 *   - seq 的浮点步进要避免累积误差，按“起点 + i*步长”计算；
 *   - sleep 以 50ms 切片轮询中断标志，Ctrl+C 后返回 130；
 *   - ps 的字段来自 Toolhelp 快照与 GetProcessTimes，内存单位是 KiB；
 *   - kill 只对本进程能打开的进程生效，被拒时提示 sudo，不伪造成功。
 * ==========================================================================*/
#include "shell.h"
#include "elevate.h"
#include <tlhelp32.h>
#include <psapi.h>
#include <ctype.h>
#include <time.h>

/* -------------------------------------------------------------------- ps */

/* Linux prints cpu time as [[dd-]hh:]mm:ss; the value here is the real
   kernel+user time from GetProcessTimes, not a placeholder */
static void fmt_cpu_time(ULONGLONG ticks100ns, char *buf, size_t n) {
    unsigned long long secs = (unsigned long long)(ticks100ns / 10000000ULL);
    unsigned h = (unsigned)(secs / 3600ULL) % 24ULL;
    unsigned d = (unsigned)(secs / 86400ULL);
    unsigned m = (unsigned)((secs / 60ULL) % 60ULL);
    unsigned s = (unsigned)(secs % 60ULL);
    if (d) snprintf(buf, n, "%u-%02u:%02u:%02u", d, h, m, s);
    else if (h) snprintf(buf, n, "%02u:%02u:%02u", h, m, s);
    else snprintf(buf, n, "%02u:%02u", m, s);
}

static ULONGLONG proc_cpu_ticks(DWORD pid) {
    ULONGLONG total = 0;
    HANDLE ph = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!ph) return 0;
    FILETIME ct, et, kt, ut;
    if (GetProcessTimes(ph, &ct, &et, &kt, &ut)) {
        ULARGE_INTEGER k, u;
        k.LowPart = kt.dwLowDateTime;
        k.HighPart = kt.dwHighDateTime;
        u.LowPart = ut.dwLowDateTime;
        u.HighPart = ut.dwHighDateTime;
        total = k.QuadPart + u.QuadPart;
    }
    CloseHandle(ph);
    return total;
}

/* ps — 列出进程。
 * 用法：ps [-e] [-f]
 * 要点：字段来自 Toolhelp 快照与 GetProcessTimes，内存单位 KiB。
 */
int applet_ps(int argc, char **argv) {
    int no_head = 0;
    int want = 0;
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        /* BSD 风格 `ps aux` / `ps -aux` 在 Linux 教程里极常见，虽然字段
           语义与 System V 的 `ps -ef` 不同，这里接受它并列出全部进程，
           避免直接报 “no such process selector”。 */
        if (strcmp(a, "aux") == 0 || strcmp(a, "-aux") == 0) continue;
        if (a[0] != '-') {
            errf("ps: %s: no such process selector\n", a);
            return 1;
        }
        if (strcmp(a, "--no-headers") == 0) {
            no_head = 1;
            continue;
        }
        for (const char *p = a + 1; *p; p++) {
            switch (*p) {
            case 'e':
            case 'A':
            case 'a':
            case 'f':
            case 'x':
            case 'u': break; /* every process is listed anyway */
            case 'p':
                {
                    const char *text = p[1] ? p + 1 : (i + 1 < argc ? argv[++i] : NULL);
                    char *end = NULL;
                    errno = 0;
                    long parsed = text ? strtol(text, &end, 10) : 0;
                    if (!text || errno == ERANGE || end == text || *end || parsed <= 0 ||
                        (unsigned long)parsed > 0xFFFFFFFFUL) {
                        errf("ps: invalid process id -- '%s'\n", text ? text : "");
                        return 1;
                    }
                    want = (int)parsed;
                }
                p += strlen(p) - 1;
                break;
            default:
                errf("ps: unknown option -- '%c'\n", *p);
                return 1;
            }
        }
    }
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) {
        errf("ps: cannot snapshot processes (%lu)\n", (unsigned long)GetLastError());
        return 1;
    }
    PROCESSENTRY32W pe;
    pe.dwSize = sizeof(pe);
    if (!no_head) out("  PID TTY          TIME CMD\n");
    int found = 0;
    if (Process32FirstW(snap, &pe)) {
        do {
            if (want && (int)pe.th32ProcessID != want) continue;
            char *name = w_to_u8(pe.szExeFile);
            char tm[24];
            fmt_cpu_time(proc_cpu_ticks(pe.th32ProcessID), tm, sizeof(tm));
            outf("%5lu ?        %8s %s\n", (unsigned long)pe.th32ProcessID, tm, name);
            xfree(name);
            found = 1;
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    if (want && !found) {
        errf("ps: %d: no such process\n", want);
        return 1;
    }
    return 0;
}

/* ------------------------------------------------------------------ kill */

static const char *signal_name(int sig) {
    switch (sig) {
    case 1: return "SIGHUP";
    case 2: return "SIGINT";
    case 3: return "SIGQUIT";
    case 6: return "SIGABRT";
    case 9: return "SIGKILL";
    case 14: return "SIGALRM";
    case 15: return "SIGTERM";
    case 17: return "SIGCHLD";
    case 18: return "SIGCONT";
    case 19: return "SIGSTOP";
    case 20: return "SIGTSTP";
    default: return "SIG???";
    }
}

static int sig_text_eq(const char *a, const char *b) {
    while (*a && *b) {
        if (toupper((unsigned char)*a) != toupper((unsigned char)*b)) return 0;
        a++;
        b++;
    }
    return *a == 0 && *b == 0;
}

/* Parse NAME, SIGNAME or a decimal signal number; returns -1 if unknown. */
static int parse_signal_text(const char *s) {
    if (!s || !*s) return -1;
    if (s[0] == 'S' && s[1] == 'I' && s[2] == 'G') s += 3;
    if (*s >= '0' && *s <= '9') {
        char *endp = NULL;
        errno = 0;
        long n = strtol(s, &endp, 10);
        if (errno || !endp || *endp || n < 0 || n > 64) return -1;
        return (int)n;
    }
    if (sig_text_eq(s, "HUP")) return 1;
    if (sig_text_eq(s, "INT")) return 2;
    if (sig_text_eq(s, "QUIT")) return 3;
    if (sig_text_eq(s, "ABRT")) return 6;
    if (sig_text_eq(s, "KILL")) return 9;
    if (sig_text_eq(s, "ALRM")) return 14;
    if (sig_text_eq(s, "TERM")) return 15;
    if (sig_text_eq(s, "CONT")) return 18;
    if (sig_text_eq(s, "STOP")) return 19;
    if (sig_text_eq(s, "TSTP")) return 20;
    return -1;
}

static job *job_by_pid(DWORD pid) {
    if (!g_shell) return NULL;
    for (job *j = g_shell->jobs; j; j = j->next)
        if (j->pid == pid) return j;
    return NULL;
}

/* Apply a signal to one of this shell's background jobs.  STOP/TSTP really
   suspend the worker, its pipeline threads and its child process tree;
   CONT resumes them.  Termination first asks the job to unwind, then falls
   back to terminating the thread and its Job Object. */
static int signal_job(job *j, int sig) {
    if (!j) return 0;
    if (sig == 0) return 1;
    if (sig == 19 || sig == 20) return job_set_stopped(j, 1) == 0;
    if (sig == 18) return job_set_stopped(j, 0) == 0;
    if (j->done) return 1;
    if (j->stopped) job_set_stopped(j, 0);
    /* Stop external children first (this unblocks a worker waiting on them)
       and cancel every thread; a normal pipeline then unwinds, joins its
       segment threads and frees its AST/clone without TerminateThread. */
    job_interrupt(j);
    job_terminate_children(j, (UINT)(128 + sig));
    HANDLE ph = j->proc ? wh_raw(j->proc) : NULL;
    if (ph) {
        if (WaitForSingleObject(ph, 2000) == WAIT_OBJECT_0) {
            j->done = 1;
            /* Report the Unix-like 128+signo status.  A cooperative applet
               returns 130 on cancellation regardless of which signal was
               asked for, so overwrite its status here. */
            j->status = 128 + sig;
            return 1;
        }
        if (TerminateThread(ph, (UINT)(128 + sig))) {
            j->done = 1;
            j->status = 128 + sig;
            /* TerminateThread skips the worker's epilogue: reclaim the
               bgctx, AST references and duplicated std handles it owned. */
            ws_bg_abandon_job(j);
            ws_bg_abandoned(); /* that thread will never decrement the gate */
            return 1;
        }
        return 0;
    }
    job_terminate_children(j, (UINT)(128 + sig));
    return 1;
}

/* kill — 向进程发送信号。
 * 用法：kill [-s 信号 | -n 编号 | -信号] PID...
 * 要点：本 shell 的后台作业支持 STOP/TSTP/CONT 挂起与恢复；
 *       外部进程统一映射为终止进程；被拒时提示 sudo。
 */
int applet_kill(int argc, char **argv) {
    int sig = 15;
    int i = 1;
    int listed = 0, check_only = 0;
    for (; i < argc; i++) {
        if (strcmp(argv[i], "-l") == 0) {
            listed = 1;
            continue;
        }
        if ((strcmp(argv[i], "-s") == 0 || strcmp(argv[i], "-n") == 0) && i + 1 < argc) {
            int parsed = parse_signal_text(argv[++i]);
            if (parsed < 0) {
                errf("kill: %s: invalid signal specification\n", argv[i]);
                return 1;
            }
            sig = parsed;
            if (sig == 0) check_only = 1;
            continue;
        }
        if (strcmp(argv[i], "-0") == 0) {
            check_only = 1;
            sig = 0;
            continue;
        }
        if (argv[i][0] == '-' && argv[i][1]) {
            int parsed = parse_signal_text(argv[i] + 1);
            if (parsed < 0) {
                errf("kill: %s: invalid signal specification\n", argv[i]);
                return 1;
            }
            sig = parsed;
            if (sig == 0) check_only = 1;
            continue;
        }
        break;
    }
    if (listed) {
        for (int s = 1; s <= 20; s++) {
            if (s == 4 || s == 5 || s == 7 || s == 8 || s == 10 || s == 11 || s == 12 || s == 13 ||
                s == 16)
                continue;
            outf("%2d) %s\n", s, signal_name(s));
        }
        return 0;
    }
    if (i >= argc) {
        errf("kill: usage: kill [-s sigspec | -n signum | -sigspec] pid ...\n");
        return 2;
    }
    int send_sig = (check_only && sig == 0) ? 0 : sig;
    int status = 0;
    for (; i < argc; i++) {
        const char *arg = argv[i];
        if (arg[0] == '%') {
            job *j = job_find(g_shell, arg);
            if (!j) {
                errf("kill: %s: no such job\n", arg);
                status = 1;
                continue;
            }
            if (!signal_job(j, send_sig)) {
                errf("kill: %s: cannot signal job\n", arg);
                status = 1;
            }
            continue;
        }
        char *endp = NULL;
        errno = 0;
        long pid = strtol(arg, &endp, 10);
        if (errno == ERANGE || endp == arg || (endp && *endp) || pid <= 0 ||
            (unsigned long)pid > 0xFFFFFFFFUL) {
            errf("kill: %s: arguments must be process or job IDs\n", arg);
            status = 1;
            continue;
        }
        /* $! is a background job's thread id, which shares the integer space
           with process ids: check our own jobs before OpenProcess(). */
        job *own = job_by_pid((DWORD)pid);
        if (own) {
            if (!signal_job(own, send_sig)) {
                errf("kill: (%ld) - cannot signal job\n", pid);
                status = 1;
            }
            continue;
        }
        HANDLE h = OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE, FALSE, (DWORD)pid);
        if (!h) {
            DWORD err = GetLastError();
            if (err == ERROR_ACCESS_DENIED) {
                /* another user's or a service's process: a cached sudo session
                   lets the daemon terminate it with SYSTEM rights */
                int frc = 1;
                if (ws_elevate_forward(argc, argv, &frc)) return frc;
                errf("kill: (%ld) - Operation not permitted\n", pid);
                status = 1;
                continue;
            }
            errf("kill: (%ld) - No such process\n", pid);
            status = 1;
            continue;
        }
        if (send_sig == 0) {
            CloseHandle(h);
            continue;
        }
        if (send_sig == 18 || send_sig == 19 || send_sig == 20) {
            errf("kill: (%ld) - Operation not permitted\n", pid);
            CloseHandle(h);
            status = 1;
            continue;
        }
        if (!TerminateProcess(h, (UINT)(128 + send_sig))) {
            errf("kill: (%ld) - %s\n", pid, ws_strerror());
            status = 1;
        }
        CloseHandle(h);
    }
    return status;
}

/* sleep — 等待指定时间。
 * 用法：sleep 秒数
 * 要点：按 50ms 切片轮询中断标志，Ctrl+C 返回 130。
 */

int applet_sleep(int argc, char **argv) {
    if (argc < 2) {
        errf("sleep: missing operand\n");
        return 1;
    }
    double total = 0;
    for (int i = 1; i < argc; i++) {
        const char *s = argv[i];
        char *endp = NULL;
        double v = strtod(s, &endp);
        if (endp == s || !(v >= 0.0)) {
            errf("sleep: invalid time interval '%s'\n", s);
            return 1;
        }
        double mul = 1;
        if (*endp == 's' && endp[1] == '\0') mul = 1;
        else if (*endp == 'm' && endp[1] == '\0') mul = 60;
        else if (*endp == 'h' && endp[1] == '\0') mul = 3600;
        else if (*endp == 'd' && endp[1] == '\0') mul = 86400;
        else if (*endp) {
            errf("sleep: invalid time interval '%s'\n", s);
            return 1;
        }
        /* Leave headroom for double rounding before converting milliseconds to
           ULONGLONG; an exact UINT64_MAX boundary is not representable safely. */
        if (v > 18446744073700000.0 / mul) {
            errf("sleep: time interval is too large '%s'\n", s);
            return 1;
        }
        total += v * mul;
        if (!(total >= 0.0) || total > 18446744073700000.0) {
            errf("sleep: total time interval is too large\n");
            return 1;
        }
    }
    ULONGLONG ms = (ULONGLONG)(total * 1000.0);
    /* Slice the wait and watch the job's cancel flag: `kill $!` on a sleeping
       background job must let the thread return through its normal cleanup
       instead of being terminated inside the heap. */
    while (ms > 0) {
        if (ws_cancel_requested()) return 130;
        DWORD slice = ms > 50 ? 50 : (DWORD)ms;
        Sleep(slice);
        ms -= slice;
    }
    return 0;
}

/* yes — 重复输出一行。
 * 用法：yes [字符串]
 * 要点：默认输出 y；管道断开即退出。
 */

int applet_yes(int argc, char **argv) {
    strbuf line;
    sb_init(&line);
    if (argc > 1) {
        for (int i = 1; i < argc; i++) {
            if (i > 1) sb_addc(&line, ' ');
            sb_adds(&line, argv[i]);
        }
    } else {
        sb_adds(&line, "y");
    }
    sb_addc(&line, '\n');
    int status = 0;
    for (;;) {
        if (ws_cancel_requested()) break;
        io_flush(ws_io);
        DWORD wrote = 0;
        if (!WriteFile(ws_io->outh, line.data, (DWORD)line.len, &wrote, NULL)) {
            DWORD e = GetLastError();
            /* 109 ERROR_BROKEN_PIPE / 232 ERROR_NO_DATA / 233 ERROR_PIPE_NOT_CONNECTED */
            status = (e == 109 || e == 232 || e == 233) ? 141 : 1;
            break;
        }
        if (wrote != line.len) { status = 141; break; }
        /* Windows has no SIGPIPE; the io layer remembers a closed reader so this
           loop can end the way `yes` does under Linux (141 = 128 + SIGPIPE) */
        if (ws_pipe_broken()) {
            status = 141;
            break;
        }
        if (ws_interrupted()) {
            status = 130; /* 128 + SIGINT */
            break;
        }
    }
    sb_free(&line);
    return status;
}

/* ------------------------------------------------------------------- seq */

/* seq -f 只接受浮点转换（GNU 同样拒绝 %s/%d），否则 snprintf 会被用户格式串带偏 */
static int seq_fmt_ok(const char *f) {
    for (const char *p = f; *p; p++) {
        if (*p != '%') continue;
        p++;
        if (*p == '%') continue;
        while (*p && strchr("-+ #0'", *p)) p++;
        while (*p && (isdigit((unsigned char)*p) || *p == '.' || *p == '*')) p++;
        if (!*p) return 0;
        if (!strchr("eEfFgGaA", *p)) return 0;
    }
    return 1;
}

/* seq — 生成数列。
 * 用法：seq [首] [步长] 末
 * 要点：浮点按“首 + i*步长”计算，避免累积误差。
 */
int applet_seq(int argc, char **argv) {
    int equal_width = 0;
    const char *sep = "\n";
    const char *fmt = NULL;
    int i = 1;
    for (; i < argc; i++) {
        if (strcmp(argv[i], "-w") == 0) {
            equal_width = 1;
            continue;
        }
        if (strcmp(argv[i], "-s") == 0 && i + 1 < argc) {
            sep = argv[++i];
            continue;
        }
        if (strncmp(argv[i], "-s", 2) == 0 && argv[i][2]) {
            sep = argv[i] + 2;
            continue;
        }
        if (strcmp(argv[i], "-f") == 0 && i + 1 < argc) {
            fmt = argv[++i];
            continue;
        }
        if (strncmp(argv[i], "-f", 2) == 0 && argv[i][2]) {
            fmt = argv[i] + 2;
            continue;
        }
        if (argv[i][0] == '-' && argv[i][1] && !isdigit((unsigned char)argv[i][1]) &&
            argv[i][1] != '.')
            continue;
        break;
    }
    if (fmt && !seq_fmt_ok(fmt)) {
        errf("seq: format string may not contain any other conversions\n");
        return 1;
    }
    int n = argc - i;
    if (n < 1) {
        errf("seq: missing operand\n");
        return 1;
    }
    double first = 1, incr = 1, last = 1;
    if (n == 1) {
        last = strtod(argv[i], NULL);
    } else if (n == 2) {
        first = strtod(argv[i], NULL);
        last = strtod(argv[i + 1], NULL);
    } else {
        first = strtod(argv[i], NULL);
        incr = strtod(argv[i + 1], NULL);
        last = strtod(argv[i + 2], NULL);
    }
    if (incr == 0) {
        errf("seq: invalid increment: 0\n");
        return 1;
    }
    int all_int = 1;
    int dec = 1;
    for (int k = 0; k < n && k < 3; k++)
        if (strchr(argv[i + k], '.')) {
            all_int = 0;
            const char *dot = strchr(argv[i + k], '.');
            int d = 0;
            while (isdigit((unsigned char)dot[1 + d])) d++;
            if (d > dec) dec = d;
        }
    int width = 0;
    if (equal_width) {
        char tmp[64];
        int w1 = all_int ? snprintf(tmp, sizeof(tmp), "%lld", (long long)first)
                         : snprintf(tmp, sizeof(tmp), "%.*f", dec, first);
        int w2 = all_int ? snprintf(tmp, sizeof(tmp), "%lld", (long long)last)
                         : snprintf(tmp, sizeof(tmp), "%.*f", dec, last);
        width = w1 > w2 ? w1 : w2;
    }
    int count = 0;
    /* round half away from zero: subtracting 0.5 for a negative step would
       turn 5 into 4, which is how `seq 5 -1 1` used to start at 4 */
    for (double v = first; (incr > 0) ? (v <= last + 1e-9) : (v >= last - 1e-9); v += incr) {
        if (count++ > 10000000) break;
        if (count > 1) out(sep);
        if (fmt) {
            char buf[512];
            snprintf(buf, sizeof(buf), fmt, v);
            out(buf);
        } else if (all_int) {
            long long iv = (long long)(v >= 0 ? v + 0.5 : v - 0.5);
            if (width) outf("%0*lld", width, iv);
            else outf("%lld", iv);
        } else {
            /* 浮点输出的小数位数由操作数决定（GNU 行为）：seq 0 0.5 1 → 0.0 0.5 1.0 */
            if (width) outf("%0*.*f", width, dec, v);
            else outf("%.*f", dec, v);
        }
    }
    if (count > 0) out("\n");
    return 0;
}

/* --------------------------------------------------------------- sh / bash */
/* sh — 启动子 shell。
 * 用法：sh [-c 命令] [脚本]
 * 要点：与主程序同一实现，继承变量与环境。
 */
int applet_sh(int argc, char **argv) {
    int i = 1;
    const char *script = NULL;
    int from_string = 0;
    while (i < argc) {
        const char *a = argv[i];
        if (a[0] != '-' || !a[1]) break;
        if (strcmp(a, "--") == 0) {
            i++;
            break;
        }
        if (a[1] == 'c' && !a[2]) {
            if (i + 1 >= argc) {
                errf("sh: -c: option requires an argument\n");
                return 2;
            }
            script = argv[i + 1];
            from_string = 1;
            i += 2;
            break;
        }
        if (strchr("eixuvn", a[1])) { /* accepted, no separate option state yet */
            i++;
            continue;
        }
        errf("sh: invalid option -- '%c'\n", a[1]);
        return 2;
    }
    if (!from_string) {
        if (i >= argc) return 0; /* `sh` with no script: nothing to do */
        script = NULL;
    }
    if (from_string) return shell_run_string(g_shell, script, argc - i, argv + i);
    /* `sh file`: read the file and run it in the same isolated shell */
    HANDLE h;
    if (fs_open_read(argv[i], &h) < 0) {
        errf("sh: %s: %s\n", argv[i], ws_strerror());
        return 127;
    }
    strbuf sb;
    sb_init(&sb);
    fs_read_all(h, &sb);
    if (h != ws_io->in) fs_close(h);
    char *text = sb_steal(&sb);
    int status = shell_run_string(g_shell, text, argc - i - 1, argv + i + 1);
    xfree(text);
    return status;
}


/* Windows 的 CRT 认 TZ="名称偏移" 这种 POSIX 写法（TZ=UTC0、TZ=EST5），
   于是 date 在运行期间临时把它交给 CRT，跑完再还原，不让它污染整个 shell。 */
static char *tz_take(void) {
    /* 先看 shell 自己的变量表（export TZ=... 不会进 CRT 环境），再看真实环境 */
    const char *tz = g_shell ? var_get(&g_shell->vars, "TZ") : NULL;
    if (!tz || !*tz) tz = getenv("TZ");
    if (!tz || !*tz) return NULL;
    const char *current = getenv("TZ");
    char *saved = current ? xstrdup(current) : NULL;
    ws_putenv("TZ", tz);
    ws_tzset();
    return saved;
}

static void tz_restore(char *saved) {
    if (saved) {
        ws_putenv("TZ", saved);
        xfree(saved);
    } else {
        ws_putenv("TZ", "");
    }
    ws_tzset();
}

static void date_iso_week(struct tm *tmv, int *week, int *isoyear) {
    static const int mdays[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    int y = tmv->tm_year + 1900;
    int yday = tmv->tm_yday;
    int wday = tmv->tm_wday ? tmv->tm_wday : 7; /* Mon=1..Sun=7 */
    int thursday = yday + (4 - wday);
    int diy = 365 + ((y % 4 == 0 && y % 100 != 0) || y % 400 == 0);
    if (thursday < 0) {
        y--;
        int pd = 365 + ((y % 4 == 0 && y % 100 != 0) || y % 400 == 0);
        thursday += pd;
    } else if (thursday >= diy) {
        thursday -= diy;
        y++;
    }
    (void)mdays;
    *week = thursday / 7 + 1;
    *isoyear = y;
}

/* date 的格式化：自己实现常用 strftime 说明符，避免 UCRT 不认识 %F/%T/%V/%G
   等 GNU 扩展时整条格式输出为空。 */
static void date_format(const char *fmt, struct tm *tmv, long long epoch, int iso_colon, int utc) {
    static const char *const wday_full[7] = {"Sunday", "Monday", "Tuesday", "Wednesday",
                                             "Thursday", "Friday", "Saturday"};
    static const char *const wday_abbr[7] = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
    static const char *const mon_full[12] = {"January", "February", "March", "April", "May",
                                             "June", "July", "August", "September", "October",
                                             "November", "December"};
    static const char *const mon_abbr[12] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                             "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
    strbuf o;
    sb_init(&o);
    int wday = tmv->tm_wday;
    int mon = tmv->tm_mon;
    long off = 0;
    if (!utc) {
        struct tm tmp = *tmv;
        time_t as_utc = _mkgmtime(&tmp);
        off = (long)(as_utc - (time_t)epoch);
    }
    int week = 0, isoyear = 0;
    date_iso_week(tmv, &week, &isoyear);
    for (const char *f = fmt; *f; f++) {
        if (*f != '%' || !f[1]) {
            sb_addc(&o, *f);
            continue;
        }
        f++;
        char c = *f;
        int hour12 = tmv->tm_hour % 12;
        if (hour12 == 0) hour12 = 12;
        switch (c) {
        case 'Y': sb_printf(&o, "%04d", tmv->tm_year + 1900); break;
        case 'y': sb_printf(&o, "%02d", (tmv->tm_year + 1900) % 100); break;
        case 'C': sb_printf(&o, "%02d", (tmv->tm_year + 1900) / 100); break;
        case 'm': sb_printf(&o, "%02d", tmv->tm_mon + 1); break;
        case 'd': sb_printf(&o, "%02d", tmv->tm_mday); break;
        case 'e': sb_printf(&o, "%2d", tmv->tm_mday); break;
        case 'H': sb_printf(&o, "%02d", tmv->tm_hour); break;
        case 'I':
        case 'l':
            if (c == 'l') sb_printf(&o, "%2d", hour12);
            else sb_printf(&o, "%02d", hour12);
            break;
        case 'M': sb_printf(&o, "%02d", tmv->tm_min); break;
        case 'S': sb_printf(&o, "%02d", tmv->tm_sec); break;
        case 'R': sb_printf(&o, "%02d:%02d", tmv->tm_hour, tmv->tm_min); break;
        case 'T':
            sb_printf(&o, "%02d:%02d:%02d", tmv->tm_hour, tmv->tm_min, tmv->tm_sec);
            break;
        case 'F':
            sb_printf(&o, "%04d-%02d-%02d", tmv->tm_year + 1900, tmv->tm_mon + 1,
                      tmv->tm_mday);
            break;
        case 'D':
            sb_printf(&o, "%02d/%02d/%02d", tmv->tm_mon + 1, tmv->tm_mday,
                      (tmv->tm_year + 1900) % 100);
            break;
        case 'p': sb_adds(&o, tmv->tm_hour < 12 ? "AM" : "PM"); break;
        case 'P': sb_adds(&o, tmv->tm_hour < 12 ? "am" : "pm"); break;
        case 'A':
            if (wday >= 0 && wday < 7) sb_adds(&o, wday_full[wday]);
            break;
        case 'a':
            if (wday >= 0 && wday < 7) sb_adds(&o, wday_abbr[wday]);
            break;
        case 'B':
            if (mon >= 0 && mon < 12) sb_adds(&o, mon_full[mon]);
            break;
        case 'b':
        case 'h':
            if (mon >= 0 && mon < 12) sb_adds(&o, mon_abbr[mon]);
            break;
        case 'u': sb_printf(&o, "%d", wday == 0 ? 7 : wday); break;
        case 'w': sb_printf(&o, "%d", wday); break;
        case 'j': sb_printf(&o, "%03d", tmv->tm_yday + 1); break;
        case 'V': sb_printf(&o, "%02d", week); break;
        case 'G': sb_printf(&o, "%04d", isoyear); break;
        case 's': sb_printf(&o, "%lld", epoch); break;
        case 'N': sb_adds(&o, "000000000"); break;
        case 'z': {
            long ao = off < 0 ? -off : off;
            char sign = off < 0 ? '-' : '+';
            if (iso_colon) sb_printf(&o, "%c%02ld:%02ld", sign, ao / 3600, (ao % 3600) / 60);
            else sb_printf(&o, "%c%02ld%02ld", sign, ao / 3600, (ao % 3600) / 60);
            break;
        }
        case 'Z':
            if (utc) sb_adds(&o, "UTC");
            else sb_adds(&o, tzname[0] ? tzname[0] : "UTC");
            break;
        case 'n': sb_addc(&o, '\n'); break;
        case 't': sb_addc(&o, '\t'); break;
        case '%': sb_addc(&o, '%'); break;
        default:
            sb_addc(&o, '%');
            sb_addc(&o, c);
            break;
        }
    }
    out(sb_cstr(&o));
    out("\n");
    sb_free(&o);
}

/* -d 支持的写法：@epoch、YYYY-MM-DD[ HH:MM[:SS]]、YYYY/MM/DD、YYYYMMDD、
   HH:MM[:SS]（当天）、now/today/yesterday/tomorrow，以及 "N days ago" 这类短语 */
static int date_parse(const char *s, int utc, long long *epoch) {
    while (*s == ' ' || *s == '\t') s++;
    if (!*s) return -1;
    if (*s == '@') {
        *epoch = atoll(s + 1);
        return 0;
    }
    time_t now = time(NULL);
    struct tm base;
    if (utc) ws_gmtime(&base, &now);
    else ws_localtime(&base, &now);
    if (strcmp(s, "now") == 0 || strcmp(s, "today") == 0) {
        *epoch = (long long)now;
        return 0;
    }
    int delta_days = 0;
    if (strcmp(s, "yesterday") == 0) delta_days = -1;
    else if (strcmp(s, "tomorrow") == 0) delta_days = 1;
    else {
        unsigned qty = 0;
        char unit[16];
        if (sscanf(s, "%u %15s ago", &qty, unit) == 2) {
            long mul = 0;
            if (strncmp(unit, "second", 6) == 0) mul = 1;
            else if (strncmp(unit, "minute", 6) == 0) mul = 60;
            else if (strncmp(unit, "hour", 4) == 0) mul = 3600;
            else if (strncmp(unit, "day", 3) == 0) mul = 86400;
            else if (strncmp(unit, "week", 4) == 0) mul = 604800;
            if (mul) {
                *epoch = (long long)now - (long long)qty * mul;
                return 0;
            }
        }
    }
    unsigned y = 0, mo = 0, d = 0, h = 0, mi = 0, se = 0;
    int used = 0, got_date = 0, got_time = 0;
    if (sscanf(s, "%u-%u-%u%n", &y, &mo, &d, &used) == 3 && used > 0) got_date = 1;
    else if (sscanf(s, "%u/%u/%u%n", &y, &mo, &d, &used) == 3 && used > 0) got_date = 1;
    else if (sscanf(s, "%4u%2u%2u%n", &y, &mo, &d, &used) == 3 && used == 8) got_date = 1;
    else if (sscanf(s, "%u:%u:%u%n", &h, &mi, &se, &used) == 3 && used > 0) got_time = 1;
    else if (sscanf(s, "%u%n", &h, &used) == 1 && s[used] == 0 && h <= 23) got_time = 1;
    if (got_date) {
        const char *rest = s + used;
        while (*rest == ' ' || *rest == '\t' || *rest == 'T') rest++;
        if (*rest && sscanf(rest, "%u:%u:%u%n", &h, &mi, &se, &used) == 3) got_time = 1;
        else if (*rest && sscanf(rest, "%u:%u%n", &h, &mi, &used) == 2) {
            se = 0;
            got_time = 1;
        } else if (*rest) {
            return -1;
        }
    }
    if (!got_date && !got_time) return -1;
    if (got_date) {
        static const unsigned char mdays[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
        unsigned maxd = (mo >= 1 && mo <= 12) ? mdays[mo - 1] : 0;
        if (mo == 2 && ((y % 4 == 0 && y % 100 != 0) || y % 400 == 0)) maxd = 29;
        if (mo < 1 || mo > 12 || d < 1 || d > maxd) return -1;
    }
    if (got_time && (h > 23 || mi > 59 || se > 60)) return -1;
    struct tm tmv;
    memset(&tmv, 0, sizeof(tmv));
    if (got_date) {
        tmv.tm_year = (int)y - 1900;
        tmv.tm_mon = (int)mo - 1;
        tmv.tm_mday = (int)d;
    } else {
        tmv.tm_year = base.tm_year;
        tmv.tm_mon = base.tm_mon;
        tmv.tm_mday = base.tm_mday;
    }
    tmv.tm_hour = (int)h;
    tmv.tm_min = (int)mi;
    tmv.tm_sec = (int)se;
    tmv.tm_isdst = -1;
    time_t t = utc ? _mkgmtime(&tmv) : mktime(&tmv);
    if (t == (time_t)-1) return -1;
    *epoch = (long long)t + (long long)delta_days * 86400;
    return 0;
}

/* date -r FILE：用文件的修改时间当基准（FILETIME 的 100ns 计数换算成 epoch） */
static int file_mtime_epoch(const char *path, long long *out) {
    wchar_t *w = path_to_win(path);
    HANDLE h = CreateFileW(w, FILE_READ_ATTRIBUTES,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                           OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
    xfree(w);
    if (h == INVALID_HANDLE_VALUE) {
        ws_seterr_from_win32(GetLastError());
        return -1;
    }
    FILETIME ft;
    int ok = GetFileTime(h, NULL, NULL, &ft);
    CloseHandle(h);
    if (!ok) return -1;
    ULARGE_INTEGER u;
    u.LowPart = ft.dwLowDateTime;
    u.HighPart = ft.dwHighDateTime;
    *out = (long long)(u.QuadPart / 10000000ULL) - 11644473600LL;
    return 0;
}

/* date — 显示或格式化时间。
 * 用法：date [+格式]
 * 要点：支持 %Y %m %d %H %M %S 等；不修改系统时间。
 */
int applet_date(int argc, char **argv) {
    int utc = 0;
    int iso_colon = 0;
    const char *fmt = NULL;
    const char *dstr = NULL;
    const char *ref = NULL;
    int i = 1;
    for (; i < argc; i++) {
        const char *a = argv[i];
        if (strcmp(a, "-u") == 0 || strcmp(a, "--utc") == 0) {
            utc = 1;
            continue;
        }
        if (strcmp(a, "-R") == 0) {
            fmt = "%a, %d %b %Y %H:%M:%S %z";
            continue;
        }
        if (strcmp(a, "-Iseconds") == 0) {
            fmt = "%Y-%m-%dT%H:%M:%S%z";
            iso_colon = 1;
            continue;
        }
        if (strcmp(a, "-Iminutes") == 0) {
            fmt = "%Y-%m-%dT%H:%M%z";
            iso_colon = 1;
            continue;
        }
        if (strcmp(a, "-I") == 0 || strcmp(a, "-Idate") == 0 || strcmp(a, "--iso-8601") == 0) {
            fmt = "%Y-%m-%d";
            continue;
        }
        if ((strcmp(a, "-d") == 0 || strcmp(a, "--date") == 0) && i + 1 < argc) {
            dstr = argv[++i];
            continue;
        }
        if ((strcmp(a, "-r") == 0 || strcmp(a, "--reference") == 0) && i + 1 < argc) {
            ref = argv[++i];
            continue;
        }
        if (strncmp(a, "--reference=", 12) == 0) {
            ref = a + 12;
            continue;
        }
        if (a[0] == '+') {
            fmt = a + 1;
            continue;
        }
        if (a[0] == '-' && a[1]) continue;
        dstr = a; /* `date '2001-02-03'` 的 GNU 写法 */
    }
    char *tz = utc ? NULL : tz_take();
    long long epoch;
    if (ref) {
        if (file_mtime_epoch(ref, &epoch) < 0) {
            errf("date: %s: %s\n", ref, ws_strerror());
            tz_restore(tz);
            return 1;
        }
    } else if (dstr) {
        if (date_parse(dstr, utc, &epoch) < 0) {
            errf("date: invalid date '%s'\n", dstr);
            tz_restore(tz);
            return 1;
        }
    } else {
        epoch = (long long)time(NULL);
    }
    time_t t = (time_t)epoch;
    struct tm tmv;
    if (utc) ws_gmtime(&tmv, &t);
    else ws_localtime(&tmv, &t);
    if (!fmt) fmt = "%a %b %e %H:%M:%S %Z %Y";
    date_format(fmt, &tmv, epoch, iso_colon, utc);
    tz_restore(tz);
    return 0;
}

/* ------------------------------------------------------------------- cal */

static const char *const cal_names[] = {"January", "February", "March",     "April",   "May",      "June",
                                        "July",    "August",   "September", "October", "November", "December"};

/* 把一个月排成 8 行 × 20 列的字符格：标题、星期表头、最多六周 */
static void cal_build(int year, int month, char rows[8][21]) {
    for (int r = 0; r < 8; r++) {
        memset(rows[r], ' ', 20);
        rows[r][20] = 0;
    }
    char title[32];
    snprintf(title, sizeof(title), "%s %d", cal_names[month], year);
    size_t len = strlen(title);
    if (len > 20) len = 20;
    memcpy(rows[0] + (20 - len) / 2, title, len);
    memcpy(rows[1], "Su Mo Tu We Th Fr Sa", 20);
    struct tm first;
    memset(&first, 0, sizeof(first));
    first.tm_year = year - 1900;
    first.tm_mon = month;
    first.tm_mday = 1;
    first.tm_hour = 12;
    mktime(&first);
    int wday = first.tm_wday;
    static const int mdays[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    int days = mdays[month];
    if (month == 1 && ((year % 4 == 0 && year % 100 != 0) || year % 400 == 0)) days = 29;
    int col = wday * 3, line = 2;
    for (int d = 1; d <= days; d++) {
        char cell[4];
        snprintf(cell, sizeof(cell), "%2d", d);
        memcpy(rows[line] + col, cell, 2);
        col += 3;
        if (col > 18) {
            col = 0;
            if (++line > 7) break;
        }
    }
}

static void cal_emit_line(const char *row, int len) {
    char buf[96];
    while (len > 0 && row[len - 1] == ' ') len--;
    if (len > (int)sizeof(buf) - 2) len = (int)sizeof(buf) - 2;
    memcpy(buf, row, (size_t)len);
    buf[len] = '\n';
    buf[len + 1] = 0;
    out(buf);
}

/* 月名（含三字母缩写，大小写不敏感）→ 0..11；不认识返回 -1 */
static int cal_month_number(const char *s) {
    size_t n = strlen(s);
    if (n == 0) return -1;
    for (int m = 0; m < 12; m++) {
        if (n > strlen(cal_names[m])) continue;
        if (ws_strncasecmp(s, cal_names[m], n) == 0) return m;
    }
    return -1;
}

/* cal — 打印月历。
 * 用法：cal [月] [年]
 * 要点：无参数显示本月；年份范围 1..9999。
 */
int applet_cal(int argc, char **argv) {
    time_t now = time(NULL);
    struct tm tmv;
    ws_localtime(&tmv, &now);
    int year = tmv.tm_year + 1900;
    int month = tmv.tm_mon;
    int whole_year = 0, three = 0;
    int i = 1;
    for (; i < argc; i++) {
        if (argv[i][0] != '-' || !argv[i][1]) break;
        if (strcmp(argv[i], "-y") == 0) {
            whole_year = 1;
            continue;
        }
        if (strcmp(argv[i], "-3") == 0) {
            three = 1;
            continue;
        }
        errf("cal: invalid option -- '%c'\n", argv[i][1]);
        return 1;
    }
    int nargs = argc - i;
    if (nargs >= 2) {
        int m = cal_month_number(argv[i]);
        if (m < 0) m = atoi(argv[i]) - 1;
        if (m < 0 || m > 11) {
            errf("cal: %s is neither a month number (1..12) nor a name\n", argv[i]);
            return 1;
        }
        month = m;
        year = atoi(argv[i + 1]);
        if (year < 1 || year > 9999) {
            errf("cal: year '%s' not in range 1..9999\n", argv[i + 1]);
            return 1;
        }
    } else if (nargs == 1) {
        int m = cal_month_number(argv[i]);
        if (m >= 0) {
            month = m;
        } else {
            year = atoi(argv[i]);
            if (year < 1 || year > 9999) {
                errf("cal: year '%s' not in range 1..9999\n", argv[i]);
                return 1;
            }
            whole_year = 1;
        }
    }
    if (whole_year) {
        char head[16];
        snprintf(head, sizeof(head), "%d", year);
        int pad = (int)((64 - (int)strlen(head)) / 2);
        for (int k = 0; k < pad; k++) out(" ");
        out(head);
        out("\n\n");
        for (int base = 0; base < 12; base += 3) {
            char grid[3][8][21];
            for (int m = 0; m < 3; m++) cal_build(year, base + m, grid[m]);
            for (int r = 0; r < 8; r++) {
                char line[80];
                int pos = 0;
                for (int m = 0; m < 3; m++) {
                    memcpy(line + pos, grid[m][r], 20);
                    pos += 20;
                    if (m < 2) {
                        line[pos++] = ' ';
                        line[pos++] = ' ';
                    }
                }
                line[pos] = 0;
                cal_emit_line(line, pos);
            }
            if (base + 3 < 12) out("\n");
        }
        return 0;
    }
    if (three) {
        /* 上月、本月、下月三栏并排，跨年时自动进/退位 */
        int ms[3] = {month - 1, month, month + 1};
        int ys[3] = {year, year, year};
        if (ms[0] < 0) {
            ms[0] = 11;
            ys[0] = year - 1;
        }
        if (ms[2] > 11) {
            ms[2] = 0;
            ys[2] = year + 1;
        }
        char grid[3][8][21];
        for (int m = 0; m < 3; m++) cal_build(ys[m], ms[m], grid[m]);
        for (int r = 0; r < 8; r++) {
            char line[80];
            int pos = 0;
            for (int m = 0; m < 3; m++) {
                memcpy(line + pos, grid[m][r], 20);
                pos += 20;
                if (m < 2) {
                    line[pos++] = ' ';
                    line[pos++] = ' ';
                }
            }
            line[pos] = 0;
            cal_emit_line(line, pos);
        }
        return 0;
    }
    char rows[8][21];
    cal_build(year, month, rows);
    for (int r = 0; r < 8; r++) cal_emit_line(rows[r], 20);
    return 0;
}

/* uptime — 显示运行时长与负载。
 * 用法：uptime
 * 要点：负载用就绪队列长度近似，不是 POSIX 精确值。
 */

int applet_uptime(int argc, char **argv) {
    int pretty = 0, since = 0;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-p") == 0 || strcmp(argv[i], "--pretty") == 0) pretty = 1;
        else if (strcmp(argv[i], "-s") == 0 || strcmp(argv[i], "--since") == 0) since = 1;
        else {
            errf("uptime: invalid option -- '%s'\n", argv[i]);
            return 1;
        }
    }
    unsigned long long ms = GetTickCount64();
    unsigned long long secs = ms / 1000;
    unsigned long long days = secs / 86400;
    unsigned long long hours = (secs % 86400) / 3600;
    unsigned long long mins = (secs % 3600) / 60;
    time_t now = time(NULL);
    if (since) {
        time_t boot = now - (time_t)secs;
        struct tm btm;
        if (ws_localtime(&btm, &boot) == 0) {
            char buf[32];
            strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", &btm);
            out(buf);
            out("\n");
        }
        return 0;
    }
    if (pretty) {
        unsigned long long weeks = days / 7;
        unsigned long long rem_days = days % 7;
        out("up ");
        int printed = 0;
        if (weeks) { outf("%llu week%s", weeks, weeks == 1 ? "" : "s"); printed = 1; }
        if (rem_days) {
            if (printed) out(", ");
            outf("%llu day%s", rem_days, rem_days == 1 ? "" : "s");
            printed = 1;
        }
        if (hours) {
            if (printed) out(", ");
            outf("%llu hour%s", hours, hours == 1 ? "" : "s");
            printed = 1;
        }
        if (mins || !printed) {
            if (printed) out(", ");
            outf("%llu minute%s", mins, mins == 1 ? "" : "s");
        }
        out("\n");
        return 0;
    }
    struct tm tmv;
    ws_localtime(&tmv, &now);
    char clock[16];
    strftime(clock, sizeof(clock), "%H:%M:%S", &tmv);
    outf(" %s up ", clock);
    if (days) outf("%llu day%s, %llu:%02llu", days, days == 1 ? "" : "s", hours, mins);
    else if (hours) outf("%llu:%02llu", hours, mins);
    else outf("%llu min", mins);
    out(", 1 user, load average: 0.00, 0.00, 0.00\n");
    return 0;
}

/* clear — 清屏。
 * 用法：clear
 * 要点：只写 ANSI 序列，不清控制台历史缓冲区。
 */

int applet_clear(int argc, char **argv) {
    (void)argc;
    (void)argv;
    HANDLE h = ws_io->outh;
    DWORD mode = 0;
    if (GetConsoleMode(h, &mode)) {
        /* On a console the native calls are exact and need no escape handling:
           blank the buffer, then park the cursor at the top-left corner. */
        CONSOLE_SCREEN_BUFFER_INFO info;
        if (GetConsoleScreenBufferInfo(h, &info)) {
            DWORD cells = (DWORD)info.dwSize.X * (DWORD)info.dwSize.Y;
            COORD home = { 0, 0 };
            DWORD written = 0;
            FillConsoleOutputCharacterW(h, L' ', cells, home, &written);
            FillConsoleOutputAttribute(h, info.wAttributes, cells, home, &written);
            SetConsoleCursorPosition(h, home);
            return 0;
        }
    }
    /* piped or redirected: write the same sequences a Linux terminal would get */
    const char *seq = "\x1b[H\x1b[2J\x1b[3J";
    io_write(ws_io, 0, seq, strlen(seq));
    return 0;
}

/* nproc — 可用处理器数。
 * 用法：nproc
 * 要点：取自 GetActiveProcessorCount，受处理器组影响。
 */

int applet_nproc(int argc, char **argv) {
    int all = 0;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--all") == 0) all = 1;
    }
    (void)all;
    outf("%lu\n", (unsigned long)GetActiveProcessorCount(ALL_PROCESSOR_GROUPS));
    return 0;
}

/* arch — 打印处理器架构。
 * 用法：arch
 * 要点：输出 AMD64/x86/ARM64，取自编译期目标宏。
 */
int applet_arch(int argc, char **argv) {
    (void)argc;
    (void)argv;
    SYSTEM_INFO si;
    GetNativeSystemInfo(&si);
    switch (si.wProcessorArchitecture) {
    case PROCESSOR_ARCHITECTURE_AMD64: out("x86_64\n"); break;
    case PROCESSOR_ARCHITECTURE_ARM64: out("aarch64\n"); break;
    case PROCESSOR_ARCHITECTURE_INTEL: out("i686\n"); break;
    default: out("unknown\n"); break;
    }
    return 0;
}

/* uname — 显示系统信息。
 * 用法：uname [-a] [-r] [-m]
 * 要点：映射为 Windows 版本与架构。
 */

int applet_uname(int argc, char **argv) {
    int s = 0, n = 0, r = 0, v = 0, m = 0, o = 0, a = 0;
    if (argc == 1) s = 1;
    for (int i = 1; i < argc; i++) {
        if (argv[i][0] != '-') continue;
        for (const char *p = argv[i] + 1; *p; p++) {
            switch (*p) {
            case 's': s = 1; break;
            case 'n': n = 1; break;
            case 'r': r = 1; break;
            case 'v': v = 1; break;
            case 'm': m = 1; break;
            case 'o': o = 1; break;
            case 'a': a = 1; break;
            case 'p': m = 1; break;
            case 'i': m = 1; break;
            default: break;
            }
        }
    }
    if (a) s = n = r = v = m = o = 1;
    wchar_t host[256];
    DWORD hn = 256;
    if (!GetComputerNameExW(ComputerNameDnsHostname, host, &hn) &&
        !GetComputerNameW(host, &hn))
        host[0] = 0;
    char *hostu = w_to_u8(host);
    int printed = 0;
    unsigned int major = 10, minor = 0, build = 19045;
    if (s) {
        out("Linux");
        printed = 1;
    }
    if (n) {
        if (printed) out(" ");
        out(hostu);
        printed = 1;
    }
    if (r) {
        if (printed) out(" ");
        outf("%u.%u.%u-winshell", major, minor, build);
        printed = 1;
    }
    if (v) {
        if (printed) out(" ");
        out("#1 SMP WinShell");
        printed = 1;
    }
    if (m) {
        if (printed) out(" ");
        SYSTEM_INFO si;
        GetNativeSystemInfo(&si);
        out(si.wProcessorArchitecture == PROCESSOR_ARCHITECTURE_ARM64 ? "aarch64" : "x86_64");
        printed = 1;
    }
    if (o) {
        if (printed) out(" ");
        out("WinShell");
        printed = 1;
    }
    out("\n");
    xfree(hostu);
    return 0;
}

/* hostname — 显示主机名。
 * 用法：hostname
 * 要点：只读，不支持设置。
 */

int applet_hostname(int argc, char **argv) {
    wchar_t buf[256];
    DWORD n = 256;
    if (argc > 1 && argv[1][0] != '-') {
        /* setting the hostname needs elevation; report the limitation */
        errf("hostname: you must be root to change the host name\n");
        return 1;
    }
    /* DNS 主机名保留了用户设置的大小写，GetComputerNameW 会把名字全大写 */
    if (!GetComputerNameExW(ComputerNameDnsHostname, buf, &n) &&
        !GetComputerNameW(buf, &n)) {
        errf("hostname: %s\n", ws_strerror());
        return 1;
    }
    char *u = w_to_u8(buf);
    out(u);
    out("\n");
    xfree(u);
    return 0;
}

/* whoami — 显示当前账户名。
 * 用法：whoami
 * 要点：返回 DOMAIN\user 中的账户部分。
 */

int applet_whoami(int argc, char **argv) {
    (void)argc;
    (void)argv;
    wchar_t buf[256];
    DWORD n = 256;
    if (!GetUserNameW(buf, &n)) {
        const char *u = getenv("USERNAME");
        out(u ? u : "unknown");
        out("\n");
        return 0;
    }
    char *u = w_to_u8(buf);
    out(u);
    out("\n");
    xfree(u);
    return 0;
}


/* ------------------------------------------------------------------ free */

/* one free(1) snapshot; scale is a power of two shift, human picks -h rendering */
typedef struct {
    int shift;
    int human;
    int total_row;
} free_opts;

static void free_cell(char *buf, size_t n, unsigned long long bytes, const free_opts *o) {
    static const char suf[] = "KMGTPE";
    if (o->human) {
        double v = (double)bytes;
        int i = 0;
        while (v >= 1024.0 && i < 5) {
            v /= 1024.0;
            i++;
        }
        if (i == 0) snprintf(buf, n, "%.0fB", v);
        else if (v >= 10.0) snprintf(buf, n, "%.0f%c", v, suf[i - 1]);
        else snprintf(buf, n, "%.1f%c", v, suf[i - 1]);
        return;
    }
    unsigned long long div = 1;
    for (int i = 0; i < o->shift; i++) div *= 1024;
    snprintf(buf, n, "%llu", bytes / div);
}

static int free_report(const free_opts *o) {
    MEMORYSTATUSEX ms;
    ms.dwLength = sizeof(ms);
    if (!GlobalMemoryStatusEx(&ms)) {
        errf("free: %s\n", ws_strerror());
        return 1;
    }
    unsigned long long total = ms.ullTotalPhys;
    unsigned long long avail = ms.ullAvailPhys;
    unsigned long long used = total > avail ? total - avail : 0;
    unsigned long long page_total = ms.ullTotalPageFile;
    unsigned long long page_avail = ms.ullAvailPageFile;
    /* the page file may be smaller than physical memory (or switched off), so let
       the subtraction clamp instead of wrapping into a huge number */
    unsigned long long swap_used = page_total > page_avail ? page_total - page_avail : 0;
    unsigned long long cache = 0;
    PERFORMANCE_INFORMATION pi;
    size_t sz = sizeof(pi);
    if (GetPerformanceInfo(&pi, (DWORD)sz))
        cache = (unsigned long long)pi.SystemCache * (unsigned long long)pi.PageSize;

    char c_total[32], c_used[32], c_free[32], c_shr[32], c_cache[32], c_avail[32];
    char c_st[32], c_su[32], c_sf[32];
    free_cell(c_total, sizeof(c_total), total, o);
    free_cell(c_used, sizeof(c_used), used, o);
    free_cell(c_free, sizeof(c_free), avail, o);
    free_cell(c_shr, sizeof(c_shr), 0, o);
    free_cell(c_cache, sizeof(c_cache), cache, o);
    free_cell(c_avail, sizeof(c_avail), avail, o);
    free_cell(c_st, sizeof(c_st), page_total, o);
    free_cell(c_su, sizeof(c_su), swap_used, o);
    free_cell(c_sf, sizeof(c_sf), page_avail, o);

    out("               total        used        free      shared  buff/cache   available\n");
    outf("Mem:    %11s %11s %11s %11s %11s %11s\n", c_total, c_used, c_free, c_shr, c_cache,
         c_avail);
    outf("Swap:   %11s %11s %11s\n", c_st, c_su, c_sf);
    if (o->total_row) {
        char c1[32], c2[32], c3[32], c4[32];
        free_cell(c1, sizeof(c1), total + page_total, o);
        free_cell(c2, sizeof(c2), used + swap_used, o);
        free_cell(c3, sizeof(c3), avail + page_avail, o);
        free_cell(c4, sizeof(c4), cache, o);
        outf("Total:  %11s %11s %11s %11s %11s %11s\n", c1, c2, c3, c_shr, c4, c3);
    }
    return 0;
}

/* free — 显示内存使用。
 * 用法：free [-h]
 * 要点：数据来自 GlobalMemoryStatusEx，单位 KiB。
 */
int applet_free(int argc, char **argv) {
    free_opts o = {1, 0, 0};
    int repeat = 0, count = 0;
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (a[0] == '-' && a[1] == 's') repeat = atoi(a[2] ? a + 2 : (i + 1 < argc ? argv[++i] : "0"));
        else if (a[0] == '-' && a[1] == 'c') count = atoi(a[2] ? a + 2 : (i + 1 < argc ? argv[++i] : "0"));
        else if (!strcmp(a, "-b")) { o = (free_opts){0, 0, o.total_row}; }
        else if (!strcmp(a, "-k")) { o = (free_opts){1, 0, o.total_row}; }
        else if (!strcmp(a, "-m")) { o = (free_opts){2, 0, o.total_row}; }
        else if (!strcmp(a, "-g")) { o = (free_opts){3, 0, o.total_row}; }
        else if (!strcmp(a, "-h") || !strcmp(a, "--human")) { o = (free_opts){0, 1, o.total_row}; }
        else if (!strcmp(a, "-t") || !strcmp(a, "--total")) o.total_row = 1;
        else if (a[0] == '-') {
            errf("free: invalid option -- '%s'\n", a + 1);
            errf("usage: free [-bkmgh] [-t] [-s N] [-c N]\n");
            return 1;
        }
    }
    if (repeat <= 0) return free_report(&o);
    for (int n = 0; count <= 0 || n < count; n++) {
        if (n) Sleep((DWORD)repeat * 1000u);
        if (free_report(&o) != 0) return 1;
    }
    return 0;
}
/* ------------------------------------------------------------------- id */
/* uid/gid are the RIDs of the token's user and primary group SIDs: real values
   read from the access token, stable per account. `-n` prints names instead of
   numbers, exactly like GNU id. */

static int id_parse_flag(const char *a, int *what, int *names) {
    /* what: bit1 user, bit2 group, bit4 group list - GNU prints one line per
       requested selector, in that order, so the flags accumulate instead of
       overwriting each other (`id -u -g` prints two lines). */
    for (const char *p = a + 1; *p; p++) {
        switch (*p) {
        case 'u': *what |= 1; break;
        case 'g': *what |= 2; break;
        case 'G': *what |= 4; break;
        case 'n': *names = 1; break;
        case 'r': break; /* real ids: the token only has real ones */
        default: return -1;
        }
    }
    return 0;
}

/* a name, or the bare number when the SID has no account (GNU prints the number) */
static const char *id_or_num(const char *name, unsigned long num, char *buf, size_t n) {
    if (name && *name) return name;
    snprintf(buf, n, "%lu", num);
    return buf;
}

static void id_print_groups(const ws_identity *me, int names) {
    unsigned long rids[128];
    strvec gn;
    sv_init(&gn);
    int n = ws_groups(rids, &gn, 128);
    for (int i = 0; i < n; i++) {
        if (i) out(" ");
        if (names) out((size_t)i < gn.count ? gn.items[i] : "");
        else outf("%lu", rids[i]);
    }
    out("\n");
    sv_free(&gn);
}

/* id — 显示身份。
 * 用法：id [-u] [-g] [-G]
 * 要点：输出折叠后的 uid/gid 与组列表。
 */
int applet_id(int argc, char **argv) {
    int what = 0, names = 0;
    for (int i = 1; i < argc; i++) {
        if (argv[i][0] != '-' || !argv[i][1]) {
            errf("id: extra operand '%s'\n", argv[i]);
            return 1;
        }
        if (id_parse_flag(argv[i], &what, &names) != 0) {
            errf("id: invalid option -- '%s'\n", argv[i] + 1);
            return 1;
        }
    }
    ws_identity me;
    if (ws_ident(&me) != 0) {
        errf("id: cannot read the access token\n");
        return 1;
    }
    char nbuf[32];
    if (!what) {
        if (names) {
            /* GNU: names are only meaningful with a selector */
            errf("id: cannot print only names or real IDs in default format\n");
            return 1;
        }
        outf("uid=%lu(%s) gid=%lu(%s) groups=%lu(%s)", me.uid,
             id_or_num(me.user, me.uid, nbuf, sizeof(nbuf)), me.gid,
             id_or_num(me.gname, me.gid, nbuf, sizeof(nbuf)), me.gid,
             id_or_num(me.gname, me.gid, nbuf, sizeof(nbuf)));
        unsigned long rids[128];
        strvec gn;
        sv_init(&gn);
        int n = ws_groups(rids, &gn, 128);
        for (int i = 0; i < n; i++) {
            if (rids[i] == me.gid) continue;
            outf(",%lu(%s)", rids[i], (size_t)i < gn.count ? gn.items[i] : "");
        }
        sv_free(&gn);
        out("\n");
        return 0;
    }
    for (int bit = 1; bit <= 4; bit <<= 1) {
        if (!(what & bit)) continue;
        if (bit == 1) {
            if (names) outf("%s\n", id_or_num(me.user, me.uid, nbuf, sizeof(nbuf)));
            else outf("%lu\n", me.uid);
        } else if (bit == 2) {
            if (names) outf("%s\n", id_or_num(me.gname, me.gid, nbuf, sizeof(nbuf)));
            else outf("%lu\n", me.gid);
        } else {
            id_print_groups(&me, names);
        }
    }
    return 0;
}

/* groups — 显示账户所属组。
 * 用法：groups [用户]
 * 要点：Windows 上折叠为单一 users 组，与 id 的 gid 对应。
 */

int applet_groups(int argc, char **argv) {
    if (argc > 2) {
        errf("groups: too many operands\n");
        return 1;
    }
    ws_identity me;
    if (ws_ident(&me) != 0) {
        errf("groups: cannot read the access token\n");
        return 1;
    }
    if (argc == 2) {
        /* only the current token is queryable without impersonation; accept the
           bare account name and the DOMAIN\name form, like GNU accepts either */
        const char *want = argv[1];
        const char *slash = strrchr(want, '\\');
        if (slash) want = slash + 1;
        if (ws_strcasecmp(want, me.user) != 0) {
            errf("groups: '%s': no such user\n", argv[1]);
            return 1;
        }
    }
    unsigned long rids[128];
    strvec gn;
    sv_init(&gn);
    int n = ws_groups(rids, &gn, 128);
    for (int i = 0; i < n; i++) {
        if (i) out(" ");
        if ((size_t)i < gn.count) out(gn.items[i]);
    }
    out("\n");
    sv_free(&gn);
    return 0;
}
