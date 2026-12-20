/* ============================================================================
 * elevate.c — 提权客户端：命名管道、令牌缓存、root 上下文与转发闸门
 *
 * 角色
 *   这是普通权限 shell 与 SYSTEM 守护进程之间的唯一通道。它负责连接
 *   \\.\pipe\winshell-elevate-v1、校验对端确实是已安装的 winshelld.exe
 *   且令牌为 SYSTEM、发送 AUTH/RUN/QUIT/STATUS 帧，并把结果翻译成中文错误。
 *
 * 会话
 *   - sudo 令牌 300 秒（WS_EL_SUDO_SECONDS），su 令牌永久（ttl=0）；
 *   - 令牌只存在本进程内存，退出即失效；ws_session_forget(revoke) 决定
 *     是否顺带通知守护进程回收。
 *   - root 上下文 = su 标志或“当前进程令牌就是 SYSTEM”。普通管理员控制台
 *     故意不算 root，这样 sudo/su 的语义才与 Linux 一致。
 *
 * 转发闸门
 *   只要本进程持有有效的 sudo/su 令牌（见 ws_forward_allowed），
 *   chmod/chown/cp/mv/rm/mkdir/touch 等需要管理员权限的命令就整体交给
 *   守护进程，不再先以普通令牌尝试一次；没有令牌时本地执行并给出明确
 *   失败。kill 例外：它必须先解析本 shell 的作业号，只有在
 *   OpenProcess 被拒绝时才把具体 PID 转发给守护进程。
 *   守护进程拉起的 SYSTEM 子进程没有令牌（令牌从不离开客户端内存），
 *   因此不会再次转发，避免无限递归。
 *
 * 相关文档：《工程手册》第 3 章（协议、认证、威胁模型）。
 * ==========================================================================*/
#include "shell.h"
#include "elevate.h"
#include <aclapi.h>

static HANDLE g_pipe = INVALID_HANDLE_VALUE;
static unsigned g_logon_error = 0;
static int g_root_context = 0;

/* Directory of the running executable, used for the dev layout check. */
static int own_directory(wchar_t *dir, size_t capacity) {
    if (!GetModuleFileNameW(NULL, dir, (DWORD)capacity)) return -1;
    wchar_t *slash = wcsrchr(dir, L'\\');
    if (!slash) return -1;
    *slash = 0;
    return 0;
}

/* Installed daemon path from HKLM\SOFTWARE\WinShell:InstallDir (writable only by
   administrators). Empty when the installer has not run. */
static int installed_daemon_path(wchar_t *out, size_t capacity) {
    wchar_t dir[MAX_PATH];
    DWORD size = (DWORD)sizeof(dir);
    if (RegGetValueW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\WinShell", L"InstallDir",
                     RRF_RT_REG_SZ, NULL, dir, &size) != ERROR_SUCCESS)
        return -1;
    if (ws_swprintf(out, capacity, L"%ls\\winshelld.exe", dir) < 0) return -1;
    return 0;
}

static int process_runs_as_system(HANDLE process) {
    HANDLE token = NULL;
    int is_system = 0;
    if (!OpenProcessToken(process, TOKEN_QUERY, &token)) return 0;
    BYTE buffer[256];
    DWORD needed = 0;
    if (GetTokenInformation(token, TokenUser, buffer, sizeof(buffer), &needed)) {
        PSID sid = ((TOKEN_USER *)buffer)->User.Sid;
        SID_IDENTIFIER_AUTHORITY nt = { SECURITY_NT_AUTHORITY };
        PSID system_sid = NULL;
        if (AllocateAndInitializeSid(&nt, 1, SECURITY_LOCAL_SYSTEM_RID, 0, 0, 0, 0, 0,
                                     0, 0, &system_sid)) {
            is_system = EqualSid(sid, system_sid);
            FreeSid(system_sid);
        }
    }
    CloseHandle(token);
    return is_system;
}

/* Fallback for a SYSTEM daemon: a normal user is usually allowed to query the
   pipe, but not to open the daemon process with PROCESS_QUERY_LIMITED_INFORMATION.
   In that case inspect the pipe's owner SID instead.  A non-elevated process
   cannot create a kernel object owned by LocalSystem, so this still rejects a
   squatter while accepting the real service. */
static int pipe_owner_is_system(HANDLE pipe) {
    PSECURITY_DESCRIPTOR descriptor = NULL;
    PSID owner = NULL;
    if (GetSecurityInfo(pipe, SE_KERNEL_OBJECT, OWNER_SECURITY_INFORMATION,
                        &owner, NULL, NULL, NULL, &descriptor) != ERROR_SUCCESS)
        return 0;
    int is_system = 0;
    if (owner) {
        SID_IDENTIFIER_AUTHORITY nt = { SECURITY_NT_AUTHORITY };
        PSID system_sid = NULL;
        if (AllocateAndInitializeSid(&nt, 1, SECURITY_LOCAL_SYSTEM_RID, 0, 0, 0,
                                     0, 0, 0, 0, &system_sid)) {
            is_system = EqualSid(owner, system_sid);
            FreeSid(system_sid);
        }
    }
    LocalFree(descriptor);
    return is_system;
}

/* The pipe server must be either the installed daemon (SYSTEM) or, in a dev
   tree, the winshelld.exe sitting beside this very executable. */
static int server_is_trusted(HANDLE pipe) {
    /* A LocalSystem-owned pipe is the installed service.  Checking the owner
       first also covers the common case where a normal user is allowed to
       open the pipe but Windows denies both GetNamedPipeServerProcessId and
       OpenProcess on the SYSTEM process.  An unprivileged squatter cannot
       create a kernel object owned by LocalSystem. */
    if (pipe_owner_is_system(pipe)) return 1;

    ULONG server_pid = 0;
    if (!GetNamedPipeServerProcessId(pipe, &server_pid)) return 0; /* remote */
    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, server_pid);
    if (!process) return 0;
    wchar_t image[MAX_PATH];
    DWORD size = MAX_PATH;
    int trusted = 0;
    if (QueryFullProcessImageNameW(process, 0, image, &size)) {
        wchar_t installed[MAX_PATH];
        if (installed_daemon_path(installed, MAX_PATH) == 0 &&
            ws_wcsicmp(installed, image) == 0) {
            trusted = process_runs_as_system(process);
        } else {
            wchar_t dir[MAX_PATH], sibling[MAX_PATH];
            if (own_directory(dir, MAX_PATH) == 0 &&
                ws_swprintf(sibling, MAX_PATH, L"%ls\\winshelld.exe", dir) >= 0 &&
                ws_wcsicmp(sibling, image) == 0) {
                /* dev layout: the daemon lives in the same directory as this
                   shell, which the user already trusts enough to execute */
                trusted = 1;
            }
        }
    }
    CloseHandle(process);
    return trusted;
}

void ws_elevate_disconnect(void) {
    if (g_pipe != INVALID_HANDLE_VALUE) {
        CloseHandle(g_pipe);
        g_pipe = INVALID_HANDLE_VALUE;
    }
}

int ws_elevate_connect(void) {
    if (g_pipe != INVALID_HANDLE_VALUE) return 0;
    for (int attempt = 0; attempt < 5; attempt++) {
        if (!WaitNamedPipeW(WS_EL_PIPE_NAME, 500)) {
            if (GetLastError() == ERROR_FILE_NOT_FOUND) return -1; /* no daemon */
        }
        HANDLE pipe = CreateFileW(WS_EL_PIPE_NAME, GENERIC_READ | GENERIC_WRITE, 0,
                                  NULL, OPEN_EXISTING, 0, NULL);
        if (pipe == INVALID_HANDLE_VALUE) {
            if (GetLastError() == ERROR_PIPE_BUSY) continue;
            return -1;
        }
        if (!server_is_trusted(pipe)) {
            CloseHandle(pipe);
            /* Another instance (for example a stale daemon from a previous
               install) may own an earlier pipe instance.  Retry briefly so a
               trusted instance still has a chance to accept the connection. */
            if (attempt + 1 < 5) {
                Sleep(50);
                continue;
            }
            return -2; /* something squatted the name; refuse to talk */
        }
        g_pipe = pipe;
        return 0;
    }
    return -1;
}

int ws_elevate_available(void) {
    int rc = ws_elevate_connect();
    if (rc != 0) return rc;
    return 0;
}

/* One round trip: send op with payload, receive one reply frame. */
static int exchange(uint16_t op, const void *payload, uint32_t length,
                    uint8_t *reply, uint32_t capacity, ws_el_frame *frame) {
    if (ws_elevate_connect() != 0) return -1;
    if (ws_el_write_frame(g_pipe, op, payload, length) != 0) {
        ws_elevate_disconnect();
        return -1;
    }
    int rc = ws_el_read_frame(g_pipe, reply, capacity, frame);
    if (rc != 0) {
        ws_elevate_disconnect();
        return -1;
    }
    return 0;
}

int ws_elevate_authenticate(const char *user, const char *password,
                            unsigned ttl_seconds,
                            uint8_t token[WS_EL_TOKEN_BYTES]) {
    if (!user || !*user || !password) return WS_EL_ERR_AUTH;
    size_t user_len = strlen(user);
    size_t pass_len = strlen(password);
    if (user_len > 200 || pass_len > 512) return WS_EL_ERR_PROTO;
    uint8_t payload[2 + 200 + 2 + 512 + 4];
    size_t at = 0;
    ws_el_put_u16(payload + at, (uint16_t)user_len);
    at += 2;
    memcpy(payload + at, user, user_len);
    at += user_len;
    ws_el_put_u16(payload + at, (uint16_t)pass_len);
    at += 2;
    memcpy(payload + at, password, pass_len);
    at += pass_len;
    ws_el_put_u32(payload + at, (uint32_t)ttl_seconds);
    at += 4;

    uint8_t reply[64];
    ws_el_frame frame;
    g_logon_error = 0;
    int rc = exchange(WS_EL_OP_AUTH, payload, (uint32_t)at, reply, sizeof(reply), &frame);
    SecureZeroMemory(payload, sizeof(payload));
    if (rc != 0) {
        SecureZeroMemory(reply, sizeof(reply));
        return WS_EL_ERR_IO;
    }
    if (frame.length < 4) {
        SecureZeroMemory(reply, sizeof(reply));
        return WS_EL_ERR_PROTO;
    }
    uint32_t status = ws_el_get_u32(frame.data);
    if (status != WS_EL_OK) {
        /* newer daemons append the Win32 code of the failed logon */
        if (frame.length >= 8) g_logon_error = ws_el_get_u32(frame.data + 4);
        SecureZeroMemory(reply, sizeof(reply));
        return (int)status;
    }
    if (frame.length < 4 + WS_EL_TOKEN_BYTES) {
        SecureZeroMemory(reply, sizeof(reply));
        return WS_EL_ERR_PROTO;
    }
    memcpy(token, frame.data + 4, WS_EL_TOKEN_BYTES);
    SecureZeroMemory(reply, sizeof(reply));
    return WS_EL_OK;
}

unsigned ws_elevate_logon_error(void) { return g_logon_error; }

int ws_elevate_run(const uint8_t token[WS_EL_TOKEN_BYTES], const char *command_line,
                   int *exit_code, char **out_text, size_t *out_len,
                   char **err_text, size_t *err_len) {
    if (!token || !command_line || !exit_code || !out_text || !out_len ||
        !err_text || !err_len) return WS_EL_ERR_PROTO;
    size_t cmd_len = strlen(command_line);
    if (cmd_len == 0 || cmd_len > 4000) return WS_EL_ERR_LIMIT;
    uint8_t payload[WS_EL_TOKEN_BYTES + 4 + 4096];
    memcpy(payload, token, WS_EL_TOKEN_BYTES);
    ws_el_put_u32(payload + WS_EL_TOKEN_BYTES, (uint32_t)cmd_len);
    memcpy(payload + WS_EL_TOKEN_BYTES + 4, command_line, cmd_len);

    uint8_t *reply = (uint8_t *)xmalloc(WS_EL_MAX_FRAME);
    ws_el_frame frame;
    int rc = exchange(WS_EL_OP_RUN, payload, (uint32_t)(WS_EL_TOKEN_BYTES + 4 + cmd_len),
                      reply, WS_EL_MAX_FRAME, &frame);
    SecureZeroMemory(payload, sizeof(payload));
    if (rc != 0) {
        xfree(reply);
        return WS_EL_ERR_IO;
    }
    if (frame.length < 8) {
        xfree(reply);
        return WS_EL_ERR_PROTO;
    }
    uint32_t status = ws_el_get_u32(frame.data);
    if (status != WS_EL_OK) {
        xfree(reply);
        return (int)status;
    }
    if (frame.length < 12) {
        xfree(reply);
        return WS_EL_ERR_PROTO;
    }
    uint32_t code = ws_el_get_u32(frame.data + 4);
    uint32_t out_bytes = ws_el_get_u32(frame.data + 8);
    if (12 + (size_t)out_bytes + 4 > frame.length) {
        xfree(reply);
        return WS_EL_ERR_PROTO;
    }
    const uint8_t *out_at = frame.data + 12;
    uint32_t err_bytes = ws_el_get_u32(out_at + out_bytes);
    if (12 + (size_t)out_bytes + 4 + err_bytes > frame.length) {
        xfree(reply);
        return WS_EL_ERR_PROTO;
    }
    const uint8_t *err_at = out_at + out_bytes + 4;

    char *out_copy = (char *)xmalloc(out_bytes + 1);
    char *err_copy = (char *)xmalloc(err_bytes + 1);
    memcpy(out_copy, out_at, out_bytes);
    out_copy[out_bytes] = 0;
    memcpy(err_copy, err_at, err_bytes);
    err_copy[err_bytes] = 0;
    xfree(reply);

    *exit_code = (int)code;
    *out_text = out_copy;
    *out_len = out_bytes;
    *err_text = err_copy;
    *err_len = err_bytes;
    return WS_EL_OK;
}

int ws_elevate_revoke(const uint8_t token[WS_EL_TOKEN_BYTES]) {
    uint8_t reply[32];
    ws_el_frame frame;
    if (exchange(WS_EL_OP_QUIT, token, WS_EL_TOKEN_BYTES, reply, sizeof(reply), &frame) != 0)
        return -1;
    if (frame.length < 4) return -1;
    return (int)ws_el_get_u32(frame.data);
}

int ws_elevate_status(char *buffer, size_t capacity) {
    uint8_t reply[64];
    ws_el_frame frame;
    if (exchange(WS_EL_OP_STATUS, NULL, 0, reply, sizeof(reply), &frame) != 0) return -1;
    if (frame.length < 16) return -1;
    uint32_t status = ws_el_get_u32(frame.data);
    if (status != WS_EL_OK) return -1;
    unsigned sessions = ws_el_get_u32(frame.data + 4);
    unsigned uptime = ws_el_get_u32(frame.data + 8);
    unsigned dev = ws_el_get_u32(frame.data + 12);
    snprintf(buffer, capacity,
             "守护进程已连接：%u 个活动会话，已运行 %u 小时 %u 分%s",
             sessions, uptime / 3600u, (uptime % 3600u) / 60u,
             dev ? "，开发模式" : "");
    return 0;
}

/* ------------------------------------------------------- cached session */

static uint8_t g_session[WS_EL_TOKEN_BYTES];
static int g_session_valid = 0;
static ULONGLONG g_session_expires = 0;   /* 0 = never (su) */
static int g_session_forever = 0;

int ws_session_available(void) {
    if (!g_session_valid) return 0;
    if (!g_session_forever && GetTickCount64() >= g_session_expires) {
        SecureZeroMemory(g_session, sizeof(g_session));
        g_session_valid = 0;
        return 0;
    }
    return 1;
}

int ws_session_install(const uint8_t token[WS_EL_TOKEN_BYTES], unsigned ttl_seconds) {
    if (!token) return -1;
    memcpy(g_session, token, WS_EL_TOKEN_BYTES);
    g_session_valid = 1;
    g_session_forever = (ttl_seconds == WS_EL_SESSION_FOREVER);
    g_session_expires = g_session_forever
                            ? 0
                            : GetTickCount64() + (ULONGLONG)ttl_seconds * 1000ull;
    return 0;
}

int ws_session_copy(uint8_t token[WS_EL_TOKEN_BYTES]) {
    if (!token || !ws_session_available()) return 0;
    memcpy(token, g_session, WS_EL_TOKEN_BYTES);
    return 1;
}

void ws_session_forget(int revoke) {
    if (g_session_valid && revoke) ws_elevate_revoke(g_session);
    SecureZeroMemory(g_session, sizeof(g_session));
    g_session_valid = 0;
    g_session_expires = 0;
    g_session_forever = 0;
}

unsigned long long ws_session_seconds_left(void) {
    if (!ws_session_available()) return 0;
    if (g_session_forever) return ~(unsigned long long)0;
    return (g_session_expires - GetTickCount64()) / 1000ull;
}

int ws_session_forever(void) { return ws_session_available() && g_session_forever; }

/* -------------------------------------------------------- root context */

/* A shell is a root context when the user ran `su` in it, or when this process
   already runs as SYSTEM (that is how the daemon starts a sudo/su command).
   An ordinary administrator console is deliberately *not* a root context: the
   user asked for Linux semantics, where being a normal shell means privileged
   work goes through sudo, not through whatever token the console happened to
   inherit. */
int ws_root_context(void) {
    if (g_root_context) return 1;
    return process_runs_as_system(GetCurrentProcess());
}

void ws_root_context_enter(void) { g_root_context = 1; }
void ws_root_context_leave(void) { g_root_context = 0; }

/* True whenever the shell holds a live sudo/su token.  A SYSTEM child spawned
   by the daemon has no token in its own process (the token never leaves the
   client's memory), so it cannot forward again and recursion is impossible. */
int ws_forward_allowed(void) {
    return ws_session_available() != 0;
}

/* One argument, quoted so the target shell cannot expand or split it. The
   helper lives in util.c so sudo.c and this file share one implementation. */

int ws_elevate_forward(int argc, char **argv, int *rc) {
    if (argc <= 0 || !argv || !rc || !ws_io) return 0;
    /* 交互式变体也照常转发：守护进程子进程的 stdin 是 NUL，rm/cp/mv/ln -i
     * 读到 EOF 会按“不确认”处理，比在本地做到一半被 ACL 拒绝更可预期。 */
    if (!ws_session_available()) {
        /* No silent escalation: the caller prints its own permission error, but
           the user gets told once per shell why sudo is the missing piece. */
        static int hinted = 0;
        if (!hinted) {
            hinted = 1;
            errf("提示：该操作需要更高权限，请改用 sudo（或用 su 进入 root 会话）\n");
        }
        return 0;
    }

    char *cwd = ws_getcwd();
    strbuf line;
    sb_init(&line);
    /* keep relative operands pointing at the same place: the daemon's child
       starts in the daemon's own directory, not ours */
    sb_adds(&line, "cd ");
    sb_add_quoted(&line, cwd ? cwd : "/");
    sb_adds(&line, " &&");
    for (int i = 0; i < argc; i++) {
        sb_addc(&line, ' ');
        sb_add_quoted(&line, argv[i]);
    }
    xfree(cwd);

    char *out_text = NULL, *err_text = NULL;
    size_t out_len = 0, err_len = 0;
    int code = 1;
    int r = ws_elevate_run(g_session, sb_cstr(&line), &code, &out_text, &out_len,
                           &err_text, &err_len);
    sb_free(&line);
    if (r != WS_EL_OK) {
        if (r == WS_EL_ERR_SESSION) ws_session_forget(0);
        xfree(out_text);
        xfree(err_text);
        /* We had a token and tried to use the daemon; do not fall back to a
           local execution that would hit a different ACL path halfway through.
           Report failure through the normal command status instead. */
        errf("提权执行失败（守护进程错误码 %d）\n", r);
        *rc = 1;
        return 1;
    }
    if (out_len && out_text) io_write(ws_io, 0, out_text, out_len);
    if (err_len && err_text) io_write(ws_io, 1, err_text, err_len);
    xfree(out_text);
    xfree(err_text);
    *rc = code;
    return 1;
}
