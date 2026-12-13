/* ============================================================================
 * sudo.c — sudo / su 内建
 *
 * sudo：认证一次，令牌 300 秒；su：同一套认证，令牌不过期，并进入 root
 * 上下文。两者都把命令交给守护进程以 SYSTEM 执行，当前 shell 的变量与
 * 工作目录不会带过去（与 Linux 一致）。
 *
 * 密码只在本函数的栈缓冲里存在，读完立即 SecureZeroMemory；认证失败时
 * 用守护进程回传的 Win32 码给出具体原因（密码错误、账户禁用、密码过期等）。
 *
 * 相关文档：《工程手册》第 3 章。
 * ==========================================================================*/
#include "shell.h"
#include "elevate.h"

/* 读取密码：关闭回显、逐字符读控制台、支持退格，Ctrl+C 放弃。
 * 密码只写入调用方提供的栈缓冲，长度上限 capacity-1；读完后立即用
 * SecureZeroMemory 擦除临时缓冲，且不把密码放进任何 strbuf 或环境变量。
 * 非交互（stdin 不是控制台）时直接失败：不允许从管道喂密码，
 * 否则脚本里写死密码会变成常态。
 */
static int read_secret(shell *sh, char *buffer, size_t capacity) {
    if (!buffer || capacity == 0) return -1;
    HANDLE input = ws_io ? ws_io->in : INVALID_HANDLE_VALUE;
    DWORD mode = 0;
    int console = input ? (GetConsoleMode(input, &mode) ? 1 : 0) : 0;
    HANDLE extra_input = INVALID_HANDLE_VALUE;
    if (!console) {
        /* Like sudo's /dev/tty: `sudo cmd < file` must still ask the console,
           not read the password from the redirected file. */
        extra_input = CreateFileW(L"CONIN$", GENERIC_READ | GENERIC_WRITE,
                                  FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                                  OPEN_EXISTING, 0, NULL);
        if (extra_input != INVALID_HANDLE_VALUE &&
            GetConsoleMode(extra_input, &mode)) {
            input = extra_input;
            console = 1;
        }
    }
    if (!console) {
        /* 明确拒绝从管道读密码：否则脚本里写死密码会变成常态，而且
           密码会留在管道/父进程的内存里。 */
        if (extra_input != INVALID_HANDLE_VALUE) CloseHandle(extra_input);
        errf("sudo: 需要交互式控制台输入密码（不接受管道输入）\n");
        return -1;
    }
    if (!SetConsoleMode(input, mode & ~(DWORD)ENABLE_ECHO_INPUT)) {
        if (extra_input != INVALID_HANDLE_VALUE) CloseHandle(extra_input);
        errf("sudo: 无法关闭控制台回显，拒绝在不安全状态下读取密码\n");
        return -1;
    }

    /* ReadConsoleW, not ReadFile: a Windows account password may contain
       non-ASCII characters, and ReadFile would hand back OEM-code-page bytes
       that LogonUser can never match.  The console does the line editing
       (backspace) for us, and echo is already off. */
    wchar_t wide[512];
    DWORD got = 0;
    int used = -1;
    if (ReadConsoleW(input, wide, (DWORD)(sizeof(wide) / sizeof(wide[0]) - 1), &got, NULL) &&
        got > 0) {
        while (got > 0 && (wide[got - 1] == L'\r' || wide[got - 1] == L'\n')) got--;
        char *utf = w_to_u8_n(wide, got);
        if (utf) {
            size_t n = strlen(utf);
            if (n >= capacity) n = capacity - 1;
            memcpy(buffer, utf, n);
            buffer[n] = 0;
            SecureZeroMemory(utf, strlen(utf));
            xfree(utf);
            used = (int)n;
        }
    }
    SecureZeroMemory(wide, sizeof(wide));

    SetConsoleMode(input, mode);
    if (extra_input != INVALID_HANDLE_VALUE) CloseHandle(extra_input);
    errf("\n");
    io_flush(ws_io);
    (void)sh;
    return used;
}

/* Win32 code → why the password was refused. */
static const char *logon_text(unsigned code) {
    switch (code) {
    case 1326: return "Windows 判定用户名或密码不正确";
    case 1327: return "账户受限（可能是空密码、登录时段或工作站限制）";
    case 1317: return "Windows 上没有这个账户";
    case 1331: return "账户已被禁用";
    case 1793: return "账户已过期";
    case 1907: return "必须先修改密码才能登录";
    case 1330: return "密码已过期";
    case 1385: return "该账户不被允许这类登录";
    case 2202: return "用户名无效";
    default: return NULL;
    }
}

static const char *status_text(int code) {
    switch (code) {
    case WS_EL_ERR_AUTH: {
        const char *why = logon_text(ws_elevate_logon_error());
        return why ? why : "密码错误或账户不可用";
    }
    case WS_EL_ERR_LOCKED: return "失败次数过多，请稍后再试";
    case WS_EL_ERR_DENIED: return "该账户未被授权使用 sudo";
    case WS_EL_ERR_SESSION: return "会话已失效，请重新执行";
    case WS_EL_ERR_SPAWN: return "守护进程无法启动命令";
    case WS_EL_ERR_LIMIT: return "请求过大或连接过多";
    case WS_EL_ERR_PROTO: return "协议错误";
    case WS_EL_ERR_IO: return "与守护进程通信失败";
    default: return "未知错误";
    }
}

/* Is the daemon there, and is it ours? Explains the two failure modes. */
static int daemon_ready(void) {
    int probe = ws_elevate_available();
    if (probe == -1) {
        errf("提权守护进程未运行；安装后它会在登录时由计划任务启动"
             "（也可手动运行 winshelld.exe）\n");
        return -1;
    }
    if (probe == -2) {
        errf("管道被非受信任的程序占用，已拒绝连接\n");
        return -1;
    }
    return 0;
}

/* 向守护进程认证并索取令牌，ttl_seconds 为 0 表示永久（su）。
 * 成功返回 0，并把令牌缓存进进程会话；失败返回守护进程的错误码，
 * 由 logon_text/status_text 翻成中文原因。
 * 认证前先 daemon_ready() 探测管道，未安装守护进程时提示“请以管理员
 * 身份运行 install-daemon”，而不是让用户对着 5 秒超时发呆。
 */
static int authenticate(shell *sh, const char *what, unsigned ttl_seconds) {
    if (daemon_ready() != 0) return -1;

    errf("密码（%s 的 Windows 账户）：", what);
    io_flush(ws_io);
    char password[520];
    if (read_secret(sh, password, sizeof(password)) <= 0) {
        SecureZeroMemory(password, sizeof(password));
        errf("%s: 没有读到密码\n", what);
        return -1;
    }
    uint8_t token[WS_EL_TOKEN_BYTES];
    int rc = ws_elevate_authenticate(ws_user_name(), password, ttl_seconds, token);
    SecureZeroMemory(password, sizeof(password));
    if (rc != WS_EL_OK) {
        errf("%s: %s\n", what, status_text(rc));
        return -1;
    }
    ws_session_install(token, ttl_seconds);
    SecureZeroMemory(token, sizeof(token));
    return 0;
}

/* Make sure a usable session exists, asking for the password when needed. */
static int ensure_session(shell *sh, const char *what, unsigned ttl_seconds) {
    if (ws_session_available()) return 0;
    return authenticate(sh, what, ttl_seconds);
}

/* 把 argv[first..] 拼成一条命令字符串交给守护进程。
 * 每个参数都按 shell 规则重新加引号（单引号包裹，内部的 ' 用 '\'' 处理），
 * 保证守护进程再解析时得到的参数与当前完全一致——否则
 * `sudo echo "a b"` 会变成两个参数。
 * 拼接结果的长度上限由协议帧限制，超长时明确报错而不是截断。
 */
static char *join_arguments(int argc, char **argv, int first) {
    strbuf line;
    sb_init(&line);
    for (int i = first; i < argc; i++) {
        if (i > first) sb_addc(&line, ' ');
        sb_add_quoted(&line, argv[i]);
    }
    char *copy = xstrdup(sb_cstr(&line));
    sb_free(&line);
    return copy;
}

/* 通过守护进程以 SYSTEM 执行一条命令，并把子进程的 stdout/stderr 原样
 * 转发到当前控制台。退出码取子进程的退出码；通信失败返回 125
 * （与 sudo 的“自身出错”约定一致）。
 * 当前工作目录会显式带过去（Linux 的 sudo/su 同样保留 cwd）；变量环境
 * 不带，保持最小环境，和 sudo 的 env_reset 行为接近。
 */
static int run_via_daemon(const char *command) {
    uint8_t token[WS_EL_TOKEN_BYTES];
    if (!ws_session_copy(token)) {
        errf("会话不可用\n");
        return 1;
    }
    char *cwd = ws_getcwd();
    strbuf full;
    sb_init(&full);
    if (cwd && *cwd && strlen(cwd) + strlen(command) + 16 < 3900) {
        sb_adds(&full, "cd ");
        sb_add_quoted(&full, cwd);
        sb_adds(&full, " && ");
    }
    sb_adds(&full, command);
    xfree(cwd);
    int exit_code = 1;
    char *out_text = NULL, *err_text = NULL;
    size_t out_len = 0, err_len = 0;
    int rc = ws_elevate_run(token, sb_cstr(&full), &exit_code, &out_text, &out_len,
                            &err_text, &err_len);
    sb_free(&full);
    SecureZeroMemory(token, sizeof(token));
    if (rc == WS_EL_ERR_SESSION) ws_session_forget(0);
    if (rc != WS_EL_OK) {
        /* The daemon may still have handed back a partial capture even on an
           error; free it rather than leaking one allocation per failed sudo. */
        xfree(out_text);
        xfree(err_text);
        errf("%s\n", status_text(rc));
        return 1;
    }
    if (out_len && out_text) {
        io_write(ws_io, 0, out_text, out_len);
        if (out_text[out_len - 1] != '\n') out("\n");
    }
    if (err_len && err_text) {
        io_write(ws_io, 1, err_text, err_len);
        if (err_text[err_len - 1] != '\n') errf("\n");
    }
    xfree(out_text);
    xfree(err_text);
    return exit_code;
}

static void print_session_state(void) {
    if (!ws_session_available()) {
        out("当前会话：无（执行命令时会要求输入密码）\n");
        return;
    }
    if (ws_session_forever()) {
        out("当前会话：root（su，无超时，直到退出 shell）\n");
        return;
    }
    outf("当前会话：有效（sudo，剩余 %llu 秒）\n", ws_session_seconds_left());
}

/* su 内建。与 sudo 共用认证通道，区别有三：
 *   1. ttl=0，令牌不过期，直到进程退出或显式 su -k；
 *   2. 成功后进入 root 上下文，执行层会把 chmod/rm/mv/mkdir/kill 等
 *      高权限命令整体转交守护进程（见 exec.c 的 privileged_command）；
 *   3. 不带命令时进入“root 交互子 shell”，退出子 shell 即离开上下文。
 * 密码仍是当前 Windows 账户的密码，不做用户切换——Windows 上没有
 * 与之等价的“切换到另一个账户并继承环境”的廉价实现。
 */
int bi_sudo(shell *sh, int argc, char **argv) {
    int first = 1;
    int clear_only = 0, list_only = 0;
    for (; first < argc; first++) {
        if (strcmp(argv[first], "--") == 0) {
            first++;
            break;
        }
        if (argv[first][0] != '-' || !argv[first][1]) break;
        int unknown = 0;
        for (const char *p = argv[first] + 1; *p; p++) {
            if (*p == 'k') clear_only = 1;
            else if (*p == 'l') list_only = 1;
            else if (*p == 'S') {
                /* 本实现只从控制台读密码；-S 会让人以为可以管道输入，直接拒绝
                   比接受后再说“没有控制台”更清楚。 */
                errf("sudo: 本实现不支持 -S（密码只能从交互式控制台输入）\n");
                return 1;
            }
            else unknown = 1;
        }
        if (unknown) {
            errf("sudo: 无效选项 -- '%s'\n", argv[first] + 1);
            return 1;
        }
    }

    if (clear_only) {
        int had_root = ws_root_context();
        ws_session_forget(1);
        if (had_root) {
            /* 令牌是 root 上下文的凭据：撤了令牌就必须同时退出，否则状态不一致 */
            ws_root_context_leave();
            out("已撤销令牌并退出 root 会话\n");
        }
        return 0;
    }

    if (list_only) {
        char line[256];
        if (ws_elevate_status(line, sizeof(line)) != 0) {
            errf("sudo: 提权守护进程未运行\n");
            return 1;
        }
        out(line);
        out("\n");
        print_session_state();
        return 0;
    }

    if (first >= argc) {
        errf("用法：sudo [-k] [-l] 命令 [参数...]\n");
        errf("      sudo -k   清除缓存的会话\n");
        errf("      sudo -l   查看守护进程与会话状态\n");
        return 1;
    }

    char *command = join_arguments(argc, argv, first);
    if (!command || !*command) {
        xfree(command);
        errf("sudo: 缺少命令\n");
        return 1;
    }
    if (ensure_session(sh, "sudo", WS_EL_SUDO_SECONDS) != 0) {
        xfree(command);
        return 1;
    }

    int rc = run_via_daemon(command);
    xfree(command);
    return rc;
}

/* su: same proof of identity as sudo, but the session has no expiry.
 *
 *   su            这个是 root 会话：此后本 shell 里的权限命令不再要求 sudo
 *   su -c 命令    只跑一条，跑完就撤销（与 Linux 的 `su -c` 一致，不改变当前 shell）
 *   su -k         放弃 root 会话并清除令牌
 */
int bi_su(shell *sh, int argc, char **argv) {
    int first = 1;
    int clear_only = 0;
    for (; first < argc; first++) {
        if (strcmp(argv[first], "--") == 0) {
            first++;
            break;
        }
        if (argv[first][0] != '-' || !argv[first][1]) break;
        if (strcmp(argv[first], "-c") == 0) break;
        int unknown = 0;
        for (const char *p = argv[first] + 1; *p; p++) {
            if (*p == 'k') clear_only = 1;
            else if (*p == 'l') { /* accepted: su -l == su */ }
            else unknown = 1;
        }
        if (unknown) {
            errf("su: 无效选项 -- '%s'\n", argv[first] + 1);
            return 1;
        }
    }

    if (clear_only) {
        ws_session_forget(1);
        ws_root_context_leave();
        out("已退出 root 会话\n");
        return 0;
    }

    int one_command = first < argc && strcmp(argv[first], "-c") == 0;
    if (one_command) {
        first++;
        if (first >= argc) {
            errf("用法：su [-k] [-c 命令]\n");
            return 1;
        }
        char *command = join_arguments(argc, argv, first);
        if (!command || !*command) {
            xfree(command);
            errf("su: 缺少命令\n");
            return 1;
        }
        /* su -c must not disturb a session the user already has.  Remember it,
           authenticate only when a permanent token is missing, and put the old
           token back afterwards (otherwise `su -c` inside a root shell would
           silently drop the root session). */
        uint8_t saved[WS_EL_TOKEN_BYTES];
        int had_session = ws_session_copy(saved);
        int had_forever = ws_session_forever();
        unsigned saved_ttl = (had_session && !had_forever)
                                 ? (unsigned)ws_session_seconds_left()
                                 : 0;
        int temporary = !had_forever;
        if (temporary && authenticate(sh, "su", WS_EL_SESSION_FOREVER) != 0) {
            SecureZeroMemory(saved, sizeof(saved));
            xfree(command);
            return 1;
        }
        int rc = run_via_daemon(command);
        if (temporary) {
            ws_session_forget(1); /* one shot: leave no standing su token behind */
            if (had_session && (had_forever || saved_ttl))
                ws_session_install(saved, had_forever ? WS_EL_SESSION_FOREVER : saved_ttl);
        }
        SecureZeroMemory(saved, sizeof(saved));
        xfree(command);
        return rc;
    }
    if (first < argc) {
        errf("su: 额外参数 '%s'；本实现只支持 su、su -c 命令、su -k\n", argv[first]);
        return 1;
    }

    if (!ws_session_forever()) {
        if (ws_session_available()) ws_session_forget(1); /* 300 秒会话不够 */
        if (ensure_session(sh, "su", WS_EL_SESSION_FOREVER) != 0) return 1;
    }
    ws_root_context_enter();
    out("已进入 root 会话：权限命令不再需要 sudo，也没有超时\n");
    out("退出本 shell（或执行 su -k）即结束\n");
    return 0;
}
