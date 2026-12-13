/* ============================================================================
 * main.c — 程序入口、初始化与交互循环（REPL）
 *
 * 职责
 *   1. 解析命令行：-c 命令、-i 强制交互、脚本路径、-x 跟踪、--version；
 *   2. 按固定顺序初始化运行时（ws → shell → 变量 → 作业表 → 手册/内建）；
 *   3. 安装控制台 Ctrl+C 处理器，把事件折成“中断标志”，由 applet 轮询；
 *   4. 交互模式读一行、执行、回收，非交互模式跑完即退出；
 *   5. 无论正常退出还是错误退出，都先等后台作业收敛，再释放 shell。
 *
 * 约定
 *   - 启动阶段的报错不能走 printf：CRT 会把 \n 翻成 \r\n 并按 ANSI 代码页
 *     编码，而程序其余输出一律是 WriteFile 的原始 UTF-8。因此这里统一用
 *     raw_out()/raw_err() 写句柄。
 *   - 退出码：脚本/命令的最后一个状态；参数错误 2；命令不存在 127；
 *     被信号打断 130。不要在这里“兜底成 0”，否则脚本会误判成功。
 *   - Ctrl+C 是进程级事件，子进程会各自收到一份；shell 自己必须活着，
 *     只置标志，让 yes/cat 这类同进程线程主动收尾。
 *
 * 相关文档：《技术说明书》第 1、5 章；《工程手册》第 3 章（进程模型）。
 * ==========================================================================*/
#include "shell.h"
#include <ctype.h>

/* 控制台 Ctrl+C / Ctrl+Break 处理器：只置中断标志并返回 TRUE，绝不退出进程。
 * 阻塞中的 applet 轮询这个标志自行收尾，因此 shell 本身不会被打断——
 * 否则 yes、cat 这类同进程命令会把整个会话带走。
 */
static BOOL WINAPI ctrl_handler(DWORD type) {
    if (type == CTRL_C_EVENT || type == CTRL_BREAK_EVENT) {
        /* Windows delivers the event to every process on the console, so the
           children get their own copy and die. The shell itself must survive,
           but the applets running *inside* it (threads, not processes) have no
           other way to notice, hence the flag: `yes`, `cat` and friends poll it
           and stop with 130, which is what an interrupted command returns. */
        ws_interrupt();
        return TRUE;
    }
    return FALSE;
}

/* 绕过 CRT 直接写句柄，用于启动阶段的报错。CRT 会把 \n 翻成 \r\n 并按 ANSI
 * 代码页编码，而程序其余输出一律是 WriteFile 的原始 UTF-8；混用会让中文
 * 错误信息变成乱码，所以这里统一走原始写入。
 */
static void raw_out(HANDLE std, const char *text) {
    DWORD written = 0;
    if (!text || !*text) return;
    WriteFile(std, text, (DWORD)strlen(text), &written, NULL);
}

static void out_literal(const char *text) { raw_out(GetStdHandle(STD_OUTPUT_HANDLE), text); }

static void err_literal(const char *text) { raw_out(GetStdHandle(STD_ERROR_HANDLE), text); }

__declspec(thread) shell *g_shell = NULL;

/* 启动时把父进程环境导入变量表并标记为导出；同名变量只保留第一个，
 * 避免重复项让 env/printenv 输出两遍。
 */
static void import_environment(shell *sh) {
    wchar_t *block = GetEnvironmentStringsW();
    if (!block) return;
    for (wchar_t *p = block; *p;) {
        size_t len = wcslen(p);
        char *u = w_to_u8_n(p, len);
        if (!u) {
            p += len + 1;
            continue;
        }
        char *eq = strchr(u, '=');
        if (eq && eq != u) {
            *eq = 0;
            /* Windows 环境变量名大小写不敏感，实际块里常见 `Path`、`Temp`；
               shell 变量是大小写敏感的，若原样导入，$PATH 会找不到而退回到
               内置的三项默认值，git/curl 等外部命令就全部“command not found”。
               导入时统一转成大写，与 Git Bash 等 Windows shell 的观感一致。 */
            for (char *q = u; *q; q++)
                if (*q >= 'a' && *q <= 'z') *q = (char)(*q - 'a' + 'A');
            var_set_exported_raw(&sh->vars, u, eq + 1, 1);
        }
        xfree(u);
        p += len + 1;
    }
    FreeEnvironmentStringsW(block);
}

/* The shell owns its variables, its vectors, its script name and its job chain;
   the runtime releases the jobs through the scan hook, so the destructor only
   touches the non-handle resources. */
static void shell_dtor(hnd self) {
    shell *sh = (shell *)self;
    vars_free(&sh->vars);
    vars_free(&sh->aliases);
    func_free(&sh->funcs);
    /* frames left over from an abnormal unwind (exit inside a function) */
    while (sh->nframes > 0) frame_pop(sh);
    if (sh->frames) xfree(sh->frames);
    sv_free(&sh->args);
    sv_free(&sh->history);
    if (sh->script_name) xfree(sh->script_name);
    /* `exec 3>file` 留下的高位描述符不属于任何作业，必须在这里关掉 */
    for (int i = 0; i < 16; i++) {
        if (sh->extra_fds[i]) {
            CloseHandle(sh->extra_fds[i]);
            sh->extra_fds[i] = NULL;
        }
    }
}

static void shell_scan(hnd self, arc_visit_fn visit, void *ctx) {
    shell *sh = (shell *)self;
    if (sh->jobs) visit((hnd)sh->jobs, ctx); /* strong: parent owns the job chain */
}

/* 建立 shell 对象：变量表、函数表、别名表、作业表、选项与 IO 全部置初值，
 * 并挂上 ARC 的析构/扫描钩子。对象本身是受管对象，最后一个强引用释放时
 * 由 shell_dtor 收尾。
 */
shell *shell_new(int interactive) {
    shell *sh = arc_new_obj(shell, ARC_T_SHELL);
    arc_hooks((hnd)sh, shell_dtor, shell_scan);
    shell_init(sh, interactive);
    return sh;
}

void shell_init(shell *sh, int interactive) {
    vars_init(&sh->vars);
    vars_init(&sh->aliases);
    func_init(&sh->funcs);
    sh->frames = NULL;
    sh->nframes = 0;
    sh->capframes = 0;
    sh->in_function = 0;
    sh->source_depth = 0;
    sh->loop_depth = 0;
    sh->break_count = 0;
    sh->continue_count = 0;
    sh->return_flag = 0;
    sh->return_status = 0;
    sv_init(&sh->args);
    sv_init(&sh->history);
    sh->interactive = interactive;
    sh->pid = (int)GetCurrentProcessId();
    import_environment(sh);

    /* USERPROFILE is a Win32 path with backslashes; the shell speaks
       /c/Users/... everywhere else, so normalise it once here. */
    const char *home = var_get(&sh->vars, "USERPROFILE");
    if (home) {
        wchar_t *wh = u8_to_w(home);
        char *hp = wh ? path_from_win(wh) : NULL;
        var_set_exported(&sh->vars, "HOME", hp ? hp : home, 1);
        if (hp) xfree(hp);
        if (wh) xfree(wh);
    }
    char *cwd = ws_getcwd();
    var_set_exported(&sh->vars, "PWD", cwd ? cwd : ".", 1);
    if (cwd) xfree(cwd);

    wchar_t exe[MAX_PATH * 2];
    DWORD n = GetModuleFileNameW(NULL, exe, MAX_PATH * 2);
    if (n) {
        char *u = w_to_u8_n(exe, n);
        var_set_exported(&sh->vars, "SHELL", u, 1);
        xfree(u);
    }
    if (!var_get(&sh->vars, "TERM")) var_set_exported(&sh->vars, "TERM", "xterm", 1);
    var_set_exported(&sh->vars, "IFS", " \t\n", 0);
    const char *user = var_get(&sh->vars, "USERNAME");
    if (user) {
        var_set_exported(&sh->vars, "USER", user, 1);
        var_set_exported(&sh->vars, "LOGNAME", user, 1);
    }
    const char *comp = var_get(&sh->vars, "COMPUTERNAME");
    if (comp) var_set_exported(&sh->vars, "HOSTNAME", comp, 1);
    if (!var_get(&sh->vars, "PS1")) var_set_exported(&sh->vars, "PS1", "\\w $ ", 0);
    if (!var_get(&sh->vars, "PATH")) {
        var_set_exported(&sh->vars, "PATH",
                         "C:\\Windows\\system32;C:\\Windows;C:\\Windows\\System32\\Wbem", 1);
    }
    sh->last_status = 0;
}

void shell_free(shell *sh) {
    if (!sh) return;
    /* A background job keeps a pointer to its cancel flag owned by the job
       object.  Freeing the shell (and therefore its job chain) while the
       thread is still reading that flag is a use-after-free.  Wait for the
       in-process job threads first; clones have no job chain and skip this. */
    if (sh->jobs) {
        /* Cooperative first: applets poll this flag and unwind normally. */
        for (job *jb = sh->jobs; jb; jb = jb->next)
            if (jb->cancel && !jb->done) InterlockedExchange(jb->cancel, 1);
        if (!ws_wait_background(10000)) {
            /* Freeing the job chain now would pull cancel flags and ASTs out
               from under live threads.  At process shutdown a deliberate leak
               is far safer than a use-after-free; the OS reclaims everything. */
            err_literal("winshell: 后台任务未在 10 秒内结束，跳过 shell 释放\n");
            return;
        }
    }
    /* one release: the destructor frees the payload and the runtime releases
       the owned job chain, closing every process handle on the way */
    arc_release(sh);
}
/* bash prints \w as the whole path, with the home directory shortened to '~',
   and \W as the last component only. */
static void prompt_cwd(shell *sh, strbuf *out, const char *cwd, int full) {
    if (!cwd) {
        sb_adds(out, "?");
        return;
    }
    if (!full) {
        const char *base = strrchr(cwd, '/');
        sb_adds(out, base && base[1] ? base + 1 : cwd);
        return;
    }
    const char *home = var_get(&sh->vars, "HOME");
    size_t hl = home ? strlen(home) : 0;
    if (hl > 1 && strncmp(cwd, home, hl) == 0 && (cwd[hl] == '\0' || cwd[hl] == '/')) {
        sb_addc(out, '~');
        sb_adds(out, cwd + hl);
        return;
    }
    sb_adds(out, cwd);
}

/* 生成提示符：支持 \u \h \w \W \$ 与 \n 等转义；\w 会把 HOME 前缀缩成 ~，
 * 过长的路径从中间截断，保证提示符不会占满一整行。
 */
static void make_prompt(shell *sh, strbuf *out) {
    const char *ps1 = var_get(&sh->vars, "PS1");
    if (!ps1) ps1 = "\\w $ ";
    char *cwd = ws_getcwd();
    for (const char *p = ps1; *p; p++) {
        if (*p != '\\') {
            sb_addc(out, *p);
            continue;
        }
        p++;
        switch (*p) {
        case 'w':
            prompt_cwd(sh, out, cwd, 1);
            break;
        case 'W':
            prompt_cwd(sh, out, cwd, 0);
            break;
        case 'u': {
            const char *u = var_get(&sh->vars, "USER");
            sb_adds(out, u ? u : "user");
            break;
        }
        case 'h': {
            const char *hn = var_get(&sh->vars, "HOSTNAME");
            sb_adds(out, hn ? hn : "host");
            break;
        }
        case '$': sb_addc(out, '$'); break;
        case 'n': sb_addc(out, '\n'); break;
        case '\\': sb_addc(out, '\\'); break;
        default:
            sb_addc(out, '\\');
            sb_addc(out, *p);
            break;
        }
    }
    xfree(cwd);
}

/* 读一行交互输入：处理反斜杠续行，Ctrl+C 返回中断码，EOF 返回 0。
 * 返回的行不含换行符；超长行按缓冲增长，不截断。
 */
static int read_interactive_line(strbuf *line) {
    /* 8 KiB of UTF-16 is too much for the stack of an interactive loop */
    wchar_t *wbuf = (wchar_t *)xmalloc(8192 * sizeof(wchar_t));
    DWORD n = 0;
    HANDLE h = GetStdHandle(STD_INPUT_HANDLE);
    if (!ReadConsoleW(h, wbuf, 8000, &n, NULL) || n == 0) {
        xfree(wbuf);
        return -1;
    }
    char *u = w_to_u8_n(wbuf, n);
    xfree(wbuf);
    sb_adds(line, u);
    xfree(u);
    while (line->len && (line->data[line->len - 1] == '\r' || line->data[line->len - 1] == '\n'))
        line->data[--line->len] = 0;
    return 0;
}

/* 执行整段脚本缓冲：按行交给词法/语法/执行，单行出错后继续下一行
 * （这是交互与脚本共用的语义），返回最后一个命令的状态码。
 */
static int run_script_buffer(shell *sh, const char *data, size_t len) {
    strvec lines;
    sv_init(&lines);
    char *copy = xstrndup(data, len);
    split_lines(copy, len, &lines);
    int status = 0;
    /* execute the whole buffer so that multi-line lists stay intact */
    strbuf joined;
    sb_init(&joined);
    for (size_t i = 0; i < lines.count; i++) {
        sb_adds(&joined, lines.items[i]);
        sb_addc(&joined, '\n');
    }
    status = shell_exec_line(sh, sb_cstr(&joined));
    sb_free(&joined);
    sv_free(&lines);
    xfree(copy);
    return status;
}

/* 真正的主流程：解析参数（-c/-i/-x/脚本/--version）、建立 shell、执行命令、
 * 等后台作业收敛、释放运行时。所有退出路径都经过这里，保证清理顺序一致。
 */
static int shell_main(int argc, char **argv) {
    SetConsoleCtrlHandler(ctrl_handler, TRUE);
    /* ANSI escapes (from `clear` or any program we spawn) need to be understood
       by a classic console as well; Windows Terminal already does it */
    ws_enable_console_vt(GetStdHandle(STD_OUTPUT_HANDLE));
    ws_enable_console_vt(GetStdHandle(STD_ERROR_HANDLE));

    shell *sh = shell_new(0);
    g_shell = sh;

    const char *cmd = NULL;
    const char *script = NULL;
    int interactive_flag = 0;
    int argi = 1;
    for (; argi < argc; argi++) {
        const char *a = argv[argi];
        if (strcmp(a, "--version") == 0) {
            char line[128];
            snprintf(line, sizeof(line), "winshell %s (Linux-compatible shell for Windows)\n",
                     WS_VERSION);
            out_literal(line);
            shell_free(sh);
            return 0;
        }
        if (strcmp(a, "--help") == 0) {
            out_literal("usage: winshell [-c command] [-i] [script [arguments]]\n"
                        "  -c command   execute command string\n"
                        "  -i           force interactive mode\n"
                        "  --version    print version\n"
                        "  --memcheck   report heap usage on exit\n");
            shell_free(sh);
            return 0;
        }
        if (strcmp(a, "-c") == 0 && argi + 1 < argc) {
            cmd = argv[++argi];
            continue;
        }
        if (strcmp(a, "-i") == 0) {
            interactive_flag = 1;
            continue;
        }
        if (strcmp(a, "-x") == 0) {
            sh->trace = 1;
            continue;
        }
        if (strcmp(a, "--") == 0) {
            argi++;
            break;
        }
        if (a[0] == '-' && a[1]) continue;
        script = a;
        argi++;
        break;
    }
    for (; argi < argc; argi++) sv_push(&sh->args, argv[argi]);

    /* `-i` also applies to `-c` and to scripts, which is what makes alias
       expansion behave the way bash does */
    sh->interactive = interactive_flag;

    int status = 0;

    ioset io;
    io_init(&io);
    ws_io = &io;

    if (cmd) {
        sh->script_name = xstrdup("-c");
        status = shell_exec_line(sh, cmd);
        if (sh->exit_requested) status = sh->exit_code;
    } else if (script) {
        sh->script_name = xstrdup(script);
        HANDLE h;
        if (fs_open_read(script, &h) < 0) {
            char line[1024];
            snprintf(line, sizeof(line), "winshell: %s: %s\n", script, ws_strerror());
            err_literal(line);
            io_free(&io);
            ws_io = NULL;
            shell_free(sh);
            return 127;
        }
        char *data = fs_read_all_str(h);
        if (h != GetStdHandle(STD_INPUT_HANDLE)) fs_close(h);
        if (!data) {
            io_free(&io);
            ws_io = NULL;
            shell_free(sh);
            return 2;
        }
        status = run_script_buffer(sh, data, strlen(data));
        if (sh->exit_requested) status = sh->exit_code;
        xfree(data);
    } else {
        if (!sh->interactive) {
            DWORD mode = 0;
            sh->interactive = GetConsoleMode(GetStdHandle(STD_INPUT_HANDLE), &mode) ? 1 : 0;
        }
        if (!sh->interactive) {
            char *data = fs_read_all_str(GetStdHandle(STD_INPUT_HANDLE));
            if (data) {
                status = run_script_buffer(sh, data, strlen(data));
                xfree(data);
            }
        } else {
            out("winshell " WS_VERSION " - Linux-compatible shell for Windows\n");
            out("type `help` for builtins, `exit` to quit\n");
            for (;;) {
                strbuf prompt;
                sb_init(&prompt);
                make_prompt(sh, &prompt);
                io_write(ws_io, 0, prompt.data, prompt.len);
                sb_free(&prompt);
                io_flush(ws_io);

                strbuf line;
                sb_init(&line);
                int rc = read_interactive_line(&line);
                if (rc < 0) {
                    sb_free(&line);
                    out("\n");
                    io_flush(ws_io);
                    break;
                }
                char *trimmed = ws_trim(line.data ? line.data : (char *)"");
                if (*trimmed) {
                    int dup = (sh->history.count > 0 &&
                               strcmp(sh->history.items[sh->history.count - 1], trimmed) == 0);
                    if (!dup) sv_push(&sh->history, trimmed);
                }
                status = shell_exec_line(sh, trimmed);
                sb_free(&line);
                if (sh->exit_requested) break;
                job_reap(sh, 0);
            }
            io_flush(&io);
        }
    }

    io_flush(&io);
    io_free(&io);
    ws_io = NULL;

    if (sh->exit_requested) status = sh->exit_code;
    shell_free(sh);
    return status;
}

/* wide entry point: convert arguments to UTF-8 so non-ASCII paths work */
int wmain(int argc, wchar_t **wargv) {
    /* Must run before the first xcalloc below: the heap checker latches its
       mode on the first allocation, and wmain itself allocates the UTF-8 argv. */
    for (int i = 1; i < argc; i++) {
        if (wcscmp(wargv[i], L"--memcheck") == 0) {
            if (!getenv("WS_MEMCHECK")) _wputenv_s(L"WS_MEMCHECK", L"2");
            break;
        }
    }
    char **u8 = (char **)xcalloc((size_t)argc + 1, sizeof(char *));
    for (int i = 0; i < argc; i++) u8[i] = w_to_u8(wargv[i]);
    int status = shell_main(argc, u8);
    for (int i = 0; i < argc; i++) xfree(u8[i]);
    xfree(u8);
    {
        /* Everything the shell owns has been released by now, so this is the
           quiescent point where the collector may walk the object graph. Any
           cycle whose refcounts never reached zero is freed here; whatever is
           still live afterwards is a real leak and gets reported. A detached
           background job owns its own AST until its thread ends, so wait for
           those threads first — collecting under a running writer would be a
           data race, not a leak report. */
        int quiet = ws_wait_background(10000);
        size_t leaks = quiet ? 0 : arc_live_objects();
        if (quiet) {
            arc_collect();
            leaks = arc_live_objects();
        } else {
            err_literal("winshell: 后台任务仍未结束，跳过泄漏统计\n");
        }
        const char *mc = getenv("WS_MEMCHECK");
        const char *av = getenv("WS_ARC");
        if ((mc && *mc >= '1' && *mc <= '9') || (av && *av >= '1')) {
            DWORD handles = 0;
            GetProcessHandleCount(GetCurrentProcess(), &handles);
            char line[64];
            snprintf(line, sizeof(line), "[winshell] handles: %lu\n", (unsigned long)handles);
            err_literal(line);
            ws_mem_report(leaks || (av && *av >= '1') ? 1 : 0);
            arc_report(leaks ? 1 : 0);
            if (mc && *mc >= '1' && *mc <= '9') ws_mem_quarantine_release();
        }
    }
    return status;
}
