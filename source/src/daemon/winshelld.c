/* ============================================================================
 * winshelld.c — 以 SYSTEM 运行的提权守护进程
 *
 * 它只做四件事：建一条受 DACL 保护的命名管道、认证密码并发放令牌、用
 * SYSTEM 令牌起 `winshell.exe -c "命令"` 子进程、把每次请求写进审计日志。
 *
 * 安全约束
 *   - 管道首实例带 FILE_FLAG_FIRST_PIPE_INSTANCE，防止恶意进程抢占；
 *   - 只接受本机、同会话、已认证的客户端；密码用 LogonUserW 多域校验，
 *     失败累计 5 次锁 60 秒；
 *   - 令牌 32 字节随机、绑定客户端 pid；sudo 300 秒、su 永久（ttl=0）；
 *   - 子进程命令行按 MSVC 规则转义，确保不会逃出 -c 的边界；
 *   - 只允许白名单账户（管理员组或 sudoers.txt）。
 *
 * 调试：--selftest 跑协议/会话/白名单自检；--dev --once 前台服务一个连接。
 * 相关文档：《工程手册》第 3 章。
 * ==========================================================================*/
#include <windows.h>
#include <sddl.h>
#include <bcrypt.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include "elevate.h"
#include "ws.h"

#define EL_ADMIN_SID_STRING L"S-1-5-32-544"
#define EL_MAX_SESSIONS 32
#define EL_MAX_FAIL_ENTRIES 32
#define EL_MAX_SID_TEXT 200

/* ------------------------------------------------------------- diagnostics */
static int g_console = 0;       /* --foreground: log to the console */
static int g_dev_mode = 0;      /* --dev: allow non-SYSTEM and user-dir installs */
static int g_handle_once = 0;   /* --once: serve one connection then exit */
static wchar_t g_pipe_name[256] = WS_EL_PIPE_NAME;

static void log_line(const wchar_t *format, ...) {
    if (!g_console) return;
    va_list args;
    va_start(args, format);
    vfwprintf(stderr, format, args);
    va_end(args);
    fputc(L'\n', stderr);
    fflush(stderr);
}

/* --------------------------------------------------------------- audit log */
static int audit_append(const char *user, const char *sid, DWORD client_pid,
                        const char *command, int exit_code) {
    wchar_t path[MAX_PATH];
    DWORD n = GetEnvironmentVariableW(L"ProgramData", path, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return -1;
    if (wcslen(path) + 32 >= MAX_PATH) return -1;
    ws_wcscat(path, MAX_PATH, L"\\WinShell");
    CreateDirectoryW(path, NULL); /* already exists in practice */
    ws_wcscat(path, MAX_PATH, L"\\audit.log");

    HANDLE f = CreateFileW(path, FILE_APPEND_DATA,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, NULL);
    if (f == INVALID_HANDLE_VALUE) return -1;

    SYSTEMTIME st;
    GetLocalTime(&st);
    char line[1024];
    int used = snprintf(line, sizeof(line),
                        "%04u-%02u-%02u %02u:%02u:%02u pid=%lu user=%s sid=%s exit=%d cmd=%.512s\r\n",
                        st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond,
                        (unsigned long)client_pid, user ? user : "?", sid ? sid : "?",
                        exit_code, command ? command : "");
    if (used <= 0) {
        CloseHandle(f);
        return -1;
    }
    if (used >= (int)sizeof(line)) used = (int)sizeof(line) - 1;
    DWORD wrote = 0;
    WriteFile(f, line, (DWORD)used, &wrote, NULL);
    CloseHandle(f);
    return 0;
}

/* ------------------------------------------------------------ allow list */
/* %ProgramData%\WinShell\sudoers.txt，一行一个条目，# 开头为注释：
 *   用户名 / DOMAIN\用户名 / 用户名@域 / 账户 SID —— 账户条目；
 *   %组名 / %DOMAIN\组名 / %S-1-...               —— 组条目。
 * 组条目只查登录令牌里已启用、非 deny-only 的组，因此域账户的组由 Windows
 * 在 LogonUser 时展开，本进程不自行查询目录服务。安装程序只写入当前账户的
 * 名称与 SID；组条目留给管理员按组织需要手动添加。 */
static int wide_from_utf8(const char *text, wchar_t *out, size_t capacity);
static int utf8_from_wide(const wchar_t *text, char *out, size_t capacity);

static int is_string_sid(const char *s) {
    return s && (s[0] == 'S' || s[0] == 's') && s[1] == '-' &&
           s[2] == '1' && s[3] == '-';
}

/* 检查令牌的 TokenGroups 中是否存在已启用且不是 deny-only 的目标组。 */
static int token_has_enabled_group(HANDLE token, PSID target) {
    if (!token || !target) return 0;
    DWORD need = 0;
    GetTokenInformation(token, TokenGroups, NULL, 0, &need);
    if (need == 0) return 0;
    TOKEN_GROUPS *groups = (TOKEN_GROUPS *)HeapAlloc(GetProcessHeap(), 0, need);
    if (!groups) return 0;
    int found = 0;
    if (GetTokenInformation(token, TokenGroups, groups, need, &need)) {
        for (DWORD i = 0; i < groups->GroupCount; i++) {
            DWORD attr = groups->Groups[i].Attributes;
            if (!(attr & SE_GROUP_ENABLED)) continue;
            if (attr & SE_GROUP_USE_FOR_DENY_ONLY) continue;
            if (EqualSid(groups->Groups[i].Sid, target)) {
                found = 1;
                break;
            }
        }
    }
    HeapFree(GetProcessHeap(), 0, groups);
    return found;
}

/* 解析组条目（entry 已去掉前导 '%'）。名字走 LookupAccountNameW，
 * 支持本机组、域组和 DOMAIN\组名；SID 直接使用字符串 SID。 */
static int group_entry_matches(HANDLE token, const char *spec) {
    if (!token || !spec || !*spec) return 0;
    if (is_string_sid(spec)) {
        wchar_t *wsid = NULL;
        int n = MultiByteToWideChar(CP_UTF8, 0, spec, -1, NULL, 0);
        if (n <= 0) return 0;
        wsid = (wchar_t *)HeapAlloc(GetProcessHeap(), 0,
                                    (size_t)n * sizeof(wchar_t));
        if (!wsid) return 0;
        int ok = 0;
        PSID sid = NULL;
        if (MultiByteToWideChar(CP_UTF8, 0, spec, -1, wsid, n) > 0 &&
            ConvertStringSidToSidW(wsid, &sid)) {
            ok = token_has_enabled_group(token, sid);
            LocalFree(sid);
        }
        HeapFree(GetProcessHeap(), 0, wsid);
        return ok;
    }
    wchar_t wname[256], wdom[256];
    if (wide_from_utf8(spec, wname, sizeof(wname) / sizeof(wname[0])) != 0)
        return 0;
    BYTE sbuf[SECURITY_MAX_SID_SIZE];
    DWORD slen = sizeof(sbuf), dlen = (DWORD)(sizeof(wdom) / sizeof(wdom[0]));
    SID_NAME_USE use = SidTypeUnknown;
    if (!LookupAccountNameW(NULL, wname, (PSID)sbuf, &slen, wdom, &dlen, &use))
        return 0;
    if (use != SidTypeGroup && use != SidTypeAlias &&
        use != SidTypeWellKnownGroup)
        return 0;
    return token_has_enabled_group(token, (PSID)sbuf);
}

/* 取账户 SID 对应的规范名与域，供 sudoers 的 DOMAIN\user 形式匹配。 */
static void token_account_names(HANDLE token, char *account, size_t ac,
                                char *domain, size_t dc) {
    if (account && ac) account[0] = 0;
    if (domain && dc) domain[0] = 0;
    if (!token) return;
    BYTE buffer[512];
    DWORD needed = 0;
    if (!GetTokenInformation(token, TokenUser, buffer, sizeof(buffer), &needed))
        return;
    TOKEN_USER *tu = (TOKEN_USER *)buffer;
    wchar_t wname[256], wdom[256];
    DWORD nl = (DWORD)(sizeof(wname) / sizeof(wname[0]));
    DWORD dl = (DWORD)(sizeof(wdom) / sizeof(wdom[0]));
    SID_NAME_USE use;
    if (!LookupAccountSidW(NULL, tu->User.Sid, wname, &nl, wdom, &dl, &use))
        return;
    if (account && ac) utf8_from_wide(wname, account, ac);
    if (domain && dc) utf8_from_wide(wdom, domain, dc);
}

static int allow_entry_matches(HANDLE token, const char *entry,
                               const char *user, const char *sid,
                               const char *account, const char *domain) {
    if (!entry || !*entry) return 0;
    if (entry[0] == '%') return group_entry_matches(token, entry + 1);
    if (sid && *sid && ws_ascii_strcasecmp(entry, sid) == 0) return 1;
    if (user && *user && ws_ascii_strcasecmp(entry, user) == 0) return 1;
    if (account && *account && ws_ascii_strcasecmp(entry, account) == 0)
        return 1;
    if (domain && *domain && account && *account) {
        char full[512];
        snprintf(full, sizeof(full), "%s\\%s", domain, account);
        if (ws_ascii_strcasecmp(entry, full) == 0) return 1;
        snprintf(full, sizeof(full), "%s@%s", account, domain);
        if (ws_ascii_strcasecmp(entry, full) == 0) return 1;
    }
    return 0;
}

static int allow_list_contains(HANDLE token, const char *user,
                               const char *sid, const char *account,
                               const char *domain) {
    wchar_t dir[MAX_PATH];
    DWORD n = GetEnvironmentVariableW(L"ProgramData", dir, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return 0;
    if (wcslen(dir) + 40 >= MAX_PATH) return 0;
    ws_wcscat(dir, MAX_PATH, L"\\WinShell\\sudoers.txt");

    HANDLE f = CreateFileW(dir, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (f == INVALID_HANDLE_VALUE) return 0;
    char text[8192];
    DWORD got = 0;
    int ok = 0;
    if (ReadFile(f, text, sizeof(text) - 1, &got, NULL) && got > 0) {
        text[got] = 0;
        for (char *line = text; line && *line && !ok;) {
            char *eol = strchr(line, '\n');
            if (eol) *eol = 0;
            char *p = line;
            while (*p == ' ' || *p == '\t') p++;
            /* trim trailing blanks and the CR of CRLF editors as well */
            char *end = p + strlen(p);
            while (end > p && (end[-1] == ' ' || end[-1] == '\t' ||
                               end[-1] == '\r' || end[-1] == '\n'))
                *--end = 0;
            if (*p && *p != '#' &&
                allow_entry_matches(token, p, user, sid, account, domain))
                ok = 1;
            line = eol ? eol + 1 : NULL;
        }
    }
    CloseHandle(f);
    return ok;
}

/* ---------------------------------------------------------- session table */
typedef struct {
    uint8_t token[WS_EL_TOKEN_BYTES];
    DWORD owner_pid;
    ULONGLONG expires_at; /* GetTickCount64 milliseconds */
    char user[256];
    char sid[EL_MAX_SID_TEXT];
    int used;
} el_session;

static el_session g_sessions[EL_MAX_SESSIONS];
static SRWLOCK g_session_lock = SRWLOCK_INIT;
static int g_sessions_ready;
static ULONGLONG g_daemon_start; /* GetTickCount64 at startup, for uptime */

/* Fills the slot storage with random bytes and then marks every slot free. The
 * per-session tokens are drawn again in session_add(); the pre-fill only makes
 * sure no stale bytes from a previous daemon lifetime survive in memory. */
static int sessions_init(void) {
    AcquireSRWLockExclusive(&g_session_lock);
    if (g_sessions_ready) {
        ReleaseSRWLockExclusive(&g_session_lock);
        return 1;
    }
    /* Generate under the lock too: two request threads must not race on the
       table or on the ready flag. */
    if (BCryptGenRandom(NULL, (PUCHAR)g_sessions, sizeof(g_sessions),
                        BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0) {
        ReleaseSRWLockExclusive(&g_session_lock);
        return 0;
    }
    for (int i = 0; i < EL_MAX_SESSIONS; i++) {
        g_sessions[i].used = 0;
        g_sessions[i].owner_pid = 0;
        g_sessions[i].expires_at = 0;
        g_sessions[i].user[0] = 0;
        g_sessions[i].sid[0] = 0;
    }
    g_sessions_ready = 1;
    ReleaseSRWLockExclusive(&g_session_lock);
    return 1;
}

static int constant_time_equal(const uint8_t *a, const uint8_t *b, size_t n) {
    uint8_t diff = 0;
    for (size_t i = 0; i < n; i++) diff |= (uint8_t)(a[i] ^ b[i]);
    return diff == 0;
}

/* 新建一个会话。token_out 是输出参数：令牌完全由守护进程的 CSPRNG 生成，
 * 客户端不能影响它。返回 0 表示随机数源失败，此时绝不能退回“全零令牌”，
 * 否则认证形同虚设。 */
static int session_add(uint8_t token_out[WS_EL_TOKEN_BYTES], DWORD pid,
                       const char *user, const char *sid, unsigned ttl_seconds) {
    if (!sessions_init()) return 0;
    AcquireSRWLockExclusive(&g_session_lock);
    int slot = -1;
    ULONGLONG now = GetTickCount64();
    for (int i = 0; i < EL_MAX_SESSIONS; i++) {
        if (!g_sessions[i].used || (g_sessions[i].expires_at && g_sessions[i].expires_at <= now)) {
            slot = i;
            break;
        }
    }
    if (slot < 0) {
        /* Never evict a live session to make room: an `su` token has no expiry,
           and silently dropping it would break the user's root shell. */
        ReleaseSRWLockExclusive(&g_session_lock);
        return 0;
    }
    el_session *s = &g_sessions[slot];
    if (BCryptGenRandom(NULL, s->token, WS_EL_TOKEN_BYTES,
                        BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0) {
        s->used = 0;
        ReleaseSRWLockExclusive(&g_session_lock);
        return 0;
    }
    s->owner_pid = pid;
    /* ttl 0 means "until revoked" (su); the slot stays in use */
    s->expires_at = ttl_seconds ? now + (ULONGLONG)ttl_seconds * 1000ull : 0;
    ws_strcpy_trunc(s->user, sizeof(s->user), user ? user : "");
    ws_strcpy_trunc(s->sid, sizeof(s->sid), sid ? sid : "");
    s->used = 1;
    memcpy(token_out, s->token, WS_EL_TOKEN_BYTES);
    ReleaseSRWLockExclusive(&g_session_lock);
    return 1;
}

/* 1 when the token is valid for this client and not expired */
static int session_take(const uint8_t token[WS_EL_TOKEN_BYTES], DWORD pid,
                        char *user_out, size_t user_capacity) {
    int ok = 0;
    ULONGLONG now = GetTickCount64();
    AcquireSRWLockShared(&g_session_lock);
    for (int i = 0; i < EL_MAX_SESSIONS; i++) {
        el_session *s = &g_sessions[i];
        if (!s->used || (s->expires_at && s->expires_at <= now)) continue;
        if (s->owner_pid != pid) continue;
        if (!constant_time_equal(s->token, token, WS_EL_TOKEN_BYTES)) continue;
        if (user_out && user_capacity) ws_strcpy_trunc(user_out, user_capacity, s->user);
        ok = 1;
        break;
    }
    ReleaseSRWLockShared(&g_session_lock);
    return ok;
}

static int session_revoke(const uint8_t token[WS_EL_TOKEN_BYTES], DWORD pid) {
    int revoked = 0;
    AcquireSRWLockExclusive(&g_session_lock);
    for (int i = 0; i < EL_MAX_SESSIONS; i++) {
        el_session *s = &g_sessions[i];
        if (!s->used) continue;
        if (s->owner_pid != pid) continue;
        if (!constant_time_equal(s->token, token, WS_EL_TOKEN_BYTES)) continue;
        SecureZeroMemory(s->token, sizeof(s->token));
        s->used = 0;
        revoked = 1;
        break;
    }
    ReleaseSRWLockExclusive(&g_session_lock);
    return revoked;
}

static int session_count(void) {
    int n = 0;
    ULONGLONG now = GetTickCount64();
    AcquireSRWLockShared(&g_session_lock);
    for (int i = 0; i < EL_MAX_SESSIONS; i++)
        if (g_sessions[i].used && (!g_sessions[i].expires_at || g_sessions[i].expires_at > now)) n++;
    ReleaseSRWLockShared(&g_session_lock);
    return n;
}

/* -------------------------------------------------------------- lockout */
typedef struct {
    DWORD pid;
    int failures;
    ULONGLONG locked_until;
} el_fail_entry;

static el_fail_entry g_failures[EL_MAX_FAIL_ENTRIES];
static SRWLOCK g_fail_lock = SRWLOCK_INIT;

static int failure_locked(DWORD pid) {
    int locked = 0;
    ULONGLONG now = GetTickCount64();
    AcquireSRWLockShared(&g_fail_lock);
    for (int i = 0; i < EL_MAX_FAIL_ENTRIES; i++) {
        if (g_failures[i].pid == pid && g_failures[i].locked_until > now) locked = 1;
    }
    ReleaseSRWLockShared(&g_fail_lock);
    return locked;
}

static void failure_note(DWORD pid, int success) {
    AcquireSRWLockExclusive(&g_fail_lock);
    int slot = -1;
    for (int i = 0; i < EL_MAX_FAIL_ENTRIES; i++) {
        if (g_failures[i].pid == pid) {
            slot = i;
            break;
        }
        if (slot < 0 && g_failures[i].pid == 0) slot = i;
    }
    if (slot < 0) slot = 0;
    el_fail_entry *e = &g_failures[slot];
    if (success) {
        e->pid = pid;
        e->failures = 0;
        e->locked_until = 0;
    } else {
        if (e->pid != pid) {
            e->pid = pid;
            e->failures = 0;
            e->locked_until = 0;
        }
        /* Once the lockout window has passed, start a fresh budget.  Keeping
           failures at the threshold would lock the account again on the very
           next typo. */
        if (e->locked_until && e->locked_until <= GetTickCount64()) {
            e->failures = 0;
            e->locked_until = 0;
        }
        e->failures++;
        if (e->failures >= WS_EL_LOGON_FAIL_MAX)
            e->locked_until = GetTickCount64() + (ULONGLONG)WS_EL_LOGON_LOCK_SEC * 1000ull;
    }
    ReleaseSRWLockExclusive(&g_fail_lock);
}

/* ------------------------------------------------------------- utilities */
static int wide_from_utf8(const char *text, wchar_t *out, size_t capacity) {
    int n = MultiByteToWideChar(CP_UTF8, 0, text, -1, out, (int)capacity);
    return n > 0 ? 0 : -1;
}

static int utf8_from_wide(const wchar_t *text, char *out, size_t capacity) {
    int n = WideCharToMultiByte(CP_UTF8, 0, text, -1, out, (int)capacity, NULL, NULL);
    return n > 0 ? 0 : -1;
}

/* MSVC style quoting: a backslash before a quote is doubled, the quote escaped */
static int append_quoted(char *out, size_t capacity, const char *arg) {
    size_t used = strlen(out);
    if (used + 2 >= capacity) return -1;
    out[used++] = '"';
    size_t backslashes = 0;
    for (const char *p = arg; *p; p++) {
        if (*p == '\\') {
            backslashes++;
            continue;
        }
        if (*p == '"') {
            for (size_t i = 0; i < backslashes * 2 + 1; i++) {
                if (used + 1 >= capacity) return -1;
                out[used++] = '\\';
            }
            backslashes = 0;
            if (used + 1 >= capacity) return -1;
            out[used++] = '"';
            continue;
        }
        for (size_t i = 0; i < backslashes; i++) {
            if (used + 1 >= capacity) return -1;
            out[used++] = '\\';
        }
        backslashes = 0;
        if (used + 1 >= capacity) return -1;
        out[used++] = *p;
    }
    for (size_t i = 0; i < backslashes * 2; i++) {
        if (used + 1 >= capacity) return -1;
        out[used++] = '\\';
    }
    if (used + 2 >= capacity) return -1;
    out[used++] = '"';
    out[used] = 0;
    return 0;
}

/* Directory that holds this executable, so the daemon always spawns the
   winshell.exe installed beside it instead of trusting %PATH%. */
static int daemon_directory(wchar_t *dir, size_t capacity) {
    if (!GetModuleFileNameW(NULL, dir, (DWORD)capacity)) return -1;
    wchar_t *slash = wcsrchr(dir, L'\\');
    if (!slash) return -1;
    *slash = 0;
    return 0;
}

/* ------------------------------------------------------------- privileges */
static int enable_privilege(const wchar_t *name) {
    HANDLE token = NULL;
    if (!OpenProcessToken(GetCurrentProcess(),
                          TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &token))
        return -1;
    LUID luid;
    int ok = -1;
    if (LookupPrivilegeValueW(NULL, name, &luid)) {
        TOKEN_PRIVILEGES tp;
        tp.PrivilegeCount = 1;
        tp.Privileges[0].Luid = luid;
        tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
        if (AdjustTokenPrivileges(token, FALSE, &tp, sizeof(tp), NULL, NULL) &&
            GetLastError() == ERROR_SUCCESS)
            ok = 0;
    }
    CloseHandle(token);
    return ok;
}

static int process_is_system(void) {
    HANDLE token = NULL;
    int is_system = 0;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return 0;
    BYTE buffer[256];
    DWORD needed = 0;
    if (GetTokenInformation(token, TokenUser, buffer, sizeof(buffer), &needed)) {
        TOKEN_USER *tu = (TOKEN_USER *)buffer;
        PSID system_sid = NULL;
        SID_IDENTIFIER_AUTHORITY nt = { SECURITY_NT_AUTHORITY };
        if (AllocateAndInitializeSid(&nt, 1, SECURITY_LOCAL_SYSTEM_RID, 0, 0, 0, 0,
                                     0, 0, 0, &system_sid)) {
            is_system = EqualSid(tu->User.Sid, system_sid);
            FreeSid(system_sid);
        }
    }
    CloseHandle(token);
    return is_system;
}

/* ------------------------------------------------------- child processes */
typedef struct {
    HANDLE pipe;
    char *buffer;
    size_t length;
    size_t limit;
    volatile LONG refs;
    SRWLOCK lock; /* protects length + buffer while a detached reader writes */
} capture_slot;

/* Each capture slot is heap allocated and reference counted: the reader thread
   and the request thread each hold one reference.  A pipe can stay open in a
   grandchild, so the reader may outlive the request; in that case the request
   copies the bytes it has and drops its reference, and the reader frees the
   slot when it finally returns.  This removes the old use-after-free where a
   detached reader wrote into a stack slot after the request had returned. */
static void capture_slot_release(capture_slot *slot) {
    if (!slot) return;
    if (InterlockedDecrement(&slot->refs) == 0) {
        if (slot->buffer) HeapFree(GetProcessHeap(), 0, slot->buffer);
        HeapFree(GetProcessHeap(), 0, slot);
    }
}

static DWORD WINAPI capture_thread(LPVOID parameter) {
    capture_slot *slot = (capture_slot *)parameter;
    uint8_t chunk[8192];
    for (;;) {
        DWORD got = 0;
        if (!ReadFile(slot->pipe, chunk, sizeof(chunk), &got, NULL) || got == 0) break;
        AcquireSRWLockExclusive(&slot->lock);
        if (slot->length < slot->limit) {
            size_t room = slot->limit - slot->length;
            size_t take = got < room ? (size_t)got : room;
            memcpy(slot->buffer + slot->length, chunk, take);
            slot->length += take;
        }
        ReleaseSRWLockExclusive(&slot->lock);
    }
    if (slot->pipe) CloseHandle(slot->pipe);
    capture_slot_release(slot);
    return 0;
}

static HANDLE open_null_input(void) {
    /* STARTF_USESTDHANDLES only passes handles that are inheritable.  A plain
       CreateFileW handle is not, so the child would start with an invalid
       stdin and every read would fail instead of seeing EOF. */
    SECURITY_ATTRIBUTES sa = { sizeof(sa), NULL, TRUE };
    return CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                       &sa, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
}

/* Starts "winshell.exe -c <command>" with captured output. Returns 0 or a
   WS_EL_ERR_* code. Output buffers are HeapAlloc'd and never NULL on success. */
static int spawn_captured(const char *command_line, int *exit_code,
                          char **out_text, size_t *out_len,
                          char **err_text, size_t *err_len) {
    wchar_t dir[MAX_PATH];
    wchar_t image[MAX_PATH];
    if (daemon_directory(dir, MAX_PATH) != 0) return WS_EL_ERR_SPAWN;
    if (ws_swprintf(image, MAX_PATH, L"%ls\\winshell.exe", dir) < 0) return WS_EL_ERR_SPAWN;
    if (GetFileAttributesW(image) == INVALID_FILE_ATTRIBUTES) {
        log_line(L"daemon: winshell.exe not found next to the daemon");
        return WS_EL_ERR_SPAWN;
    }

    char command[8192];
    command[0] = 0;
    char image_utf8[MAX_PATH * 4];
    if (utf8_from_wide(image, image_utf8, sizeof(image_utf8)) != 0) return WS_EL_ERR_SPAWN;
    if (append_quoted(command, sizeof(command), image_utf8) != 0) return WS_EL_ERR_LIMIT;
    if (ws_strcat(command, sizeof(command), " -c ") != 0) return WS_EL_ERR_LIMIT;
    if (append_quoted(command, sizeof(command), command_line) != 0) return WS_EL_ERR_LIMIT;

    /* the wide command line is up to 16 KiB; keep it off the thread stack */
    wchar_t *wide_command = (wchar_t *)HeapAlloc(GetProcessHeap(), 0, 8192 * sizeof(wchar_t));
    if (!wide_command) return WS_EL_ERR_LIMIT;
    if (wide_from_utf8(command, wide_command, 8192) != 0) {
        HeapFree(GetProcessHeap(), 0, wide_command);
        return WS_EL_ERR_SPAWN;
    }

    SECURITY_ATTRIBUTES inheritable = { sizeof(inheritable), NULL, TRUE };
    HANDLE out_read = NULL, out_write = NULL, err_read = NULL, err_write = NULL;
    if (!CreatePipe(&out_read, &out_write, &inheritable, 0)) {
        HeapFree(GetProcessHeap(), 0, wide_command);
        return WS_EL_ERR_SPAWN;
    }
    if (!CreatePipe(&err_read, &err_write, &inheritable, 0)) {
        CloseHandle(out_read);
        CloseHandle(out_write);
        HeapFree(GetProcessHeap(), 0, wide_command);
        return WS_EL_ERR_SPAWN;
    }
    SetHandleInformation(out_read, HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(err_read, HANDLE_FLAG_INHERIT, 0);
    HANDLE null_in = open_null_input();

    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    ZeroMemory(&si, sizeof(si));
    ZeroMemory(&pi, sizeof(pi));
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    si.hStdOutput = out_write;
    si.hStdError = err_write;
    si.hStdInput = (null_in != INVALID_HANDLE_VALUE) ? null_in : NULL;

    DWORD flags = CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT;
    int started = 0;
    HANDLE system_token = NULL;
    if (OpenProcessToken(GetCurrentProcess(), TOKEN_DUPLICATE | TOKEN_QUERY,
                         &system_token)) {
        HANDLE primary = NULL;
        if (DuplicateTokenEx(system_token, TOKEN_ALL_ACCESS, NULL,
                             SecurityImpersonation, TokenPrimary, &primary)) {
            enable_privilege(L"SeAssignPrimaryTokenPrivilege");
            enable_privilege(L"SeIncreaseQuotaPrivilege");
            if (CreateProcessAsUserW(primary, image, wide_command, NULL, NULL, TRUE,
                                     flags, NULL, dir, &si, &pi))
                started = 1;
            CloseHandle(primary);
        }
        CloseHandle(system_token);
    }
    if (!started && g_dev_mode) {
        /* a non-SYSTEM test daemon cannot hand out tokens; running the child
           with its own identity keeps the protocol testable without admin */
        wchar_t *command_copy = (wchar_t *)HeapAlloc(GetProcessHeap(), 0,
                                                    8192 * sizeof(wchar_t));
        if (command_copy) {
            ws_wcscpy(command_copy, 8192, wide_command);
            if (CreateProcessW(image, command_copy, NULL, NULL, TRUE, flags, NULL, dir,
                               &si, &pi))
                started = 1;
            HeapFree(GetProcessHeap(), 0, command_copy);
        }
    }
    HeapFree(GetProcessHeap(), 0, wide_command);

    CloseHandle(out_write);
    CloseHandle(err_write);
    if (null_in != INVALID_HANDLE_VALUE) CloseHandle(null_in);
    if (!started) {
        CloseHandle(out_read);
        CloseHandle(err_read);
        log_line(L"daemon: CreateProcess failed (%lu)", (unsigned long)GetLastError());
        return WS_EL_ERR_SPAWN;
    }

    capture_slot *out_slot = (capture_slot *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY,
                                                       sizeof(capture_slot));
    capture_slot *err_slot = (capture_slot *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY,
                                                       sizeof(capture_slot));
    if (!out_slot || !err_slot) {
        TerminateProcess(pi.hProcess, 1);
        if (out_slot) HeapFree(GetProcessHeap(), 0, out_slot);
        if (err_slot) HeapFree(GetProcessHeap(), 0, err_slot);
        CloseHandle(out_read);
        CloseHandle(err_read);
        CloseHandle(pi.hProcess);
        CloseHandle(pi.hThread);
        return WS_EL_ERR_LIMIT;
    }
    out_slot->pipe = out_read;
    out_slot->limit = WS_EL_STREAM_LIMIT;
    out_slot->refs = 1; /* request thread's reference */
    err_slot->pipe = err_read;
    err_slot->limit = WS_EL_STREAM_LIMIT;
    err_slot->refs = 1;
    out_slot->buffer = (char *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY,
                                         WS_EL_STREAM_LIMIT + 1);
    err_slot->buffer = (char *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY,
                                         WS_EL_STREAM_LIMIT + 1);
    if (!out_slot->buffer || !err_slot->buffer) {
        TerminateProcess(pi.hProcess, 1);
        if (out_slot->pipe) CloseHandle(out_slot->pipe);
        if (err_slot->pipe) CloseHandle(err_slot->pipe);
        out_slot->pipe = err_slot->pipe = NULL;
        capture_slot_release(out_slot);
        capture_slot_release(err_slot);
        CloseHandle(pi.hProcess);
        CloseHandle(pi.hThread);
        return WS_EL_ERR_LIMIT;
    }

    HANDLE threads[2] = { NULL, NULL };
    capture_slot *slots[2] = { out_slot, err_slot };
    for (int t = 0; t < 2; t++) {
        /* Give the reader its reference BEFORE the thread exists, so a thread
           that finishes immediately cannot free the slot under us. */
        InterlockedIncrement(&slots[t]->refs);
        threads[t] = CreateThread(NULL, 0, capture_thread, slots[t], 0, NULL);
        if (!threads[t]) {
            InterlockedDecrement(&slots[t]->refs);
            if (slots[t]->pipe) {
                CloseHandle(slots[t]->pipe);
                slots[t]->pipe = NULL;
            }
        }
    }

    int timed_out = 0;
    if (WaitForSingleObject(pi.hProcess, WS_EL_RUN_TIMEOUT_MS) == WAIT_TIMEOUT) {
        TerminateProcess(pi.hProcess, 124);
        WaitForSingleObject(pi.hProcess, 5000);
        timed_out = 1;
    }
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);

    char *captured[2] = { NULL, NULL };
    size_t captured_len[2] = { 0, 0 };
    for (int t = 0; t < 2; t++) {
        capture_slot *slot = slots[t];
        int abandoned = 0;
        if (threads[t]) {
            if (WaitForSingleObject(threads[t], 5000) == WAIT_TIMEOUT) {
                CancelSynchronousIo(threads[t]);
                if (WaitForSingleObject(threads[t], 5000) == WAIT_TIMEOUT) {
                    log_line(L"daemon: capture thread stuck, detaching its buffer");
                    abandoned = 1;
                }
            }
            /* Closing a thread handle never terminates or invalidates the
               running thread; it only drops our handle to it. */
            CloseHandle(threads[t]);
        }
        if (abandoned) {
            /* The reader still owns (and is writing) slot->buffer.  Return an
               independent copy; the lock makes the length + bytes coherent. */
            char *copy = (char *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY,
                                           slot->limit + 1);
            AcquireSRWLockShared(&slot->lock);
            size_t n = slot->length < slot->limit ? slot->length : slot->limit;
            if (copy) {
                memcpy(copy, slot->buffer, n);
                captured[t] = copy;
                captured_len[t] = n;
            }
            ReleaseSRWLockShared(&slot->lock);
        } else {
            /* Reader has finished (or never started): the buffer is stable.
               Transfer it out of the slot before dropping our reference. */
            captured[t] = slot->buffer;
            captured_len[t] = slot->length;
            slot->buffer = NULL;
        }
        capture_slot_release(slot);
        out_read = err_read = NULL; /* ownership moved into the slots or closed */
    }
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);

    if (!captured[0])
        captured[0] = (char *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY,
                                        WS_EL_STREAM_LIMIT + 1);
    if (!captured[1])
        captured[1] = (char *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY,
                                        WS_EL_STREAM_LIMIT + 1);
    if (!captured[0] || !captured[1]) {
        if (captured[0]) HeapFree(GetProcessHeap(), 0, captured[0]);
        if (captured[1]) HeapFree(GetProcessHeap(), 0, captured[1]);
        return WS_EL_ERR_LIMIT;
    }
    captured[0][captured_len[0]] = 0;
    captured[1][captured_len[1]] = 0;
    if (timed_out) {
        const char *note = "sudo: 命令超时（300 秒），已结束";
        size_t used = captured_len[1];
        if (used + strlen(note) + 2 < WS_EL_STREAM_LIMIT) {
            if (used) captured[1][used++] = '\n';
            memcpy(captured[1] + used, note, strlen(note));
            used += strlen(note);
            captured[1][used] = 0;
            captured_len[1] = used;
        }
        code = 124;
    }
    *exit_code = (int)code;
    *out_text = captured[0];
    *out_len = captured_len[0];
    *err_text = captured[1];
    *err_len = captured_len[1];
    return WS_EL_OK;
}

/* ---------------------------------------------------------------- auth */
static int user_sid_string(HANDLE token, char *out, size_t capacity) {
    BYTE buffer[512];
    DWORD needed = 0;
    if (!GetTokenInformation(token, TokenUser, buffer, sizeof(buffer), &needed))
        return -1;
    TOKEN_USER *tu = (TOKEN_USER *)buffer;
    LPWSTR text = NULL;
    if (!ConvertSidToStringSidW(tu->User.Sid, &text)) return -1;
    int rc = utf8_from_wide(text, out, capacity);
    LocalFree(text);
    return rc;
}

static int token_is_admin(HANDLE token) {
    PSID admin_sid = NULL;
    SID_IDENTIFIER_AUTHORITY nt = { SECURITY_NT_AUTHORITY };
    if (!AllocateAndInitializeSid(&nt, 2, SECURITY_BUILTIN_DOMAIN_RID,
                                  DOMAIN_ALIAS_RID_ADMINS, 0, 0, 0, 0, 0, 0,
                                  &admin_sid))
        return 0;
    BOOL member = FALSE;
    BOOL ok = CheckTokenMembership(token, admin_sid, &member);
    FreeSid(admin_sid);
    return ok && member;
}

static void reply_status(HANDLE pipe, uint32_t status) {
    uint8_t payload[4];
    ws_el_put_u32(payload, status);
    ws_el_write_frame(pipe, WS_EL_OP_AUTH_REPLY, payload, sizeof(payload));
}

/* Failure replies carry the Win32 code so the shell can explain *why* the
   password was refused (wrong password vs. disabled vs. expired). */
static void reply_failure(HANDLE pipe, uint32_t status, DWORD detail) {
    uint8_t payload[8];
    ws_el_put_u32(payload, status);
    ws_el_put_u32(payload + 4, (uint32_t)detail);
    ws_el_write_frame(pipe, WS_EL_OP_AUTH_REPLY, payload, sizeof(payload));
}

/* Ask Windows itself whether `pass` is this account's password. Never decides
   on our own, never stores the password, and never retries a plain "wrong
   password" (that would spend the account's lockout budget). */
static BOOL verify_password(const wchar_t *user, const wchar_t *pass,
                            HANDLE *token, DWORD *error) {
    int explicit_domain = wcschr(user, L'@') != NULL || wcschr(user, L'\\') != NULL;
    const wchar_t *domains[2] = { explicit_domain ? NULL : L".", NULL };
    int domain_count = explicit_domain ? 1 : 2;
    DWORD last = ERROR_LOGON_FAILURE;
    for (int d = 0; d < domain_count; d++) {
        for (int type = 0; type < 2; type++) {
            DWORD logon_type = type == 0 ? LOGON32_LOGON_INTERACTIVE : LOGON32_LOGON_NETWORK;
            if (LogonUserW(user, domains[d], pass, logon_type, LOGON32_PROVIDER_DEFAULT,
                           token)) {
                *error = 0;
                return TRUE;
            }
            last = GetLastError();
            /* A wrong password is final: trying other domains only multiplies
               the failure count on the account. 1385 means this logon type is
               forbidden by policy, so the network logon is worth one try. */
            if (last == ERROR_LOGON_FAILURE) break;
            if (last != ERROR_LOGON_TYPE_NOT_GRANTED) break;
        }
        if (last == ERROR_LOGON_FAILURE) break;
    }
    *error = last;
    return FALSE;
}

static void handle_auth(HANDLE pipe, DWORD client_pid, const ws_el_frame *frame,
                        uint8_t *scratch) {
    const uint8_t *p = frame->data;
    size_t left = frame->length;
    if (left < 4) {
        reply_status(pipe, WS_EL_ERR_PROTO);
        return;
    }
    uint16_t user_len = ws_el_get_u16(p);
    p += 2;
    left -= 2;
    if (user_len == 0 || user_len > left) {
        reply_status(pipe, WS_EL_ERR_PROTO);
        return;
    }
    char user[256];
    if (user_len >= sizeof(user)) {
        reply_status(pipe, WS_EL_ERR_PROTO);
        return;
    }
    memcpy(user, p, user_len);
    user[user_len] = 0;
    p += user_len;
    left -= user_len;
    if (left < 2) {
        reply_status(pipe, WS_EL_ERR_PROTO);
        return;
    }
    uint16_t pass_len = ws_el_get_u16(p);
    p += 2;
    left -= 2;
    if (pass_len > left || pass_len > 512) {
        reply_status(pipe, WS_EL_ERR_PROTO);
        return;
    }
    char password[513];
    memcpy(password, p, pass_len);
    password[pass_len] = 0;
    if ((const uint8_t *)p + pass_len <= scratch + WS_EL_MAX_FRAME)
        SecureZeroMemory((void *)p, pass_len); /* clear it in the frame buffer too */
    p += pass_len;
    left -= pass_len;

    if (failure_locked(client_pid)) {
        SecureZeroMemory(password, sizeof(password));
        reply_status(pipe, WS_EL_ERR_LOCKED);
        return;
    }

    wchar_t wide_user[256], wide_pass[513];
    if (wide_from_utf8(user, wide_user, 128) != 0 ||
        wide_from_utf8(password, wide_pass, 513) != 0) {
        SecureZeroMemory(password, sizeof(password));
        SecureZeroMemory(wide_pass, sizeof(wide_pass));
        reply_status(pipe, WS_EL_ERR_PROTO);
        return;
    }

    /* how long the session lives: 300 s for sudo, 0 (until revoked) for su */
    uint32_t ttl = WS_EL_SUDO_SECONDS;
    if (left >= 4) {
        ttl = ws_el_get_u32(p);
        if (ttl != WS_EL_SESSION_FOREVER && ttl > 86400u) ttl = 86400u;
    }

    HANDLE token = NULL;
    DWORD logon_error = 0;
    BOOL logged_in = verify_password(wide_user, wide_pass, &token, &logon_error);
    SecureZeroMemory(password, sizeof(password));
    SecureZeroMemory(wide_pass, sizeof(wide_pass));

    if (!logged_in) {
        failure_note(client_pid, 0);
        audit_append(user, "", client_pid, "(登录失败)", -1);
        log_line(L"daemon: logon failed for %s (%lu)", wide_user,
                 (unsigned long)logon_error);
        reply_failure(pipe, WS_EL_ERR_AUTH, logon_error);
        return;
    }

    char sid[EL_MAX_SID_TEXT] = "";
    user_sid_string(token, sid, sizeof(sid));
    char account[256] = "", account_domain[256] = "";
    token_account_names(token, account, sizeof(account),
                        account_domain, sizeof(account_domain));
    int allowed = token_is_admin(token) ||
                  allow_list_contains(token, user, sid, account, account_domain);
    CloseHandle(token);
    if (!allowed) {
        failure_note(client_pid, 0);
        audit_append(user, sid, client_pid, "(授权被拒)", -1);
        reply_failure(pipe, WS_EL_ERR_DENIED, 0);
        return;
    }

    uint8_t token_bytes[WS_EL_TOKEN_BYTES] = { 0 };
    if (!session_add(token_bytes, client_pid, user, sid, ttl)) {
        reply_failure(pipe, WS_EL_ERR_DENIED, 0);
        return;
    }
    failure_note(client_pid, 1);
    uint8_t payload[4 + WS_EL_TOKEN_BYTES];
    ws_el_put_u32(payload, WS_EL_OK);
    memcpy(payload + 4, token_bytes, WS_EL_TOKEN_BYTES);
    ws_el_write_frame(pipe, WS_EL_OP_AUTH_REPLY, payload, sizeof(payload));
    SecureZeroMemory(payload, sizeof(payload));
    SecureZeroMemory(token_bytes, sizeof(token_bytes));
    log_line(L"daemon: session opened for %s (pid %lu)", wide_user,
             (unsigned long)client_pid);
}

/* ---------------------------------------------------------------- run */
static void handle_run(HANDLE pipe, DWORD client_pid, const ws_el_frame *frame) {
    if (frame->length < WS_EL_TOKEN_BYTES + 4) {
        uint8_t payload[8];
        ws_el_put_u32(payload, WS_EL_ERR_PROTO);
        ws_el_put_u32(payload + 4, 1);
        ws_el_write_frame(pipe, WS_EL_OP_RUN_REPLY, payload, sizeof(payload));
        return;
    }
    const uint8_t *token = frame->data;
    uint32_t cmd_len = ws_el_get_u32(frame->data + WS_EL_TOKEN_BYTES);
    if (cmd_len == 0 || cmd_len > frame->length - WS_EL_TOKEN_BYTES - 4) {
        uint8_t payload[8];
        ws_el_put_u32(payload, WS_EL_ERR_PROTO);
        ws_el_put_u32(payload + 4, 1);
        ws_el_write_frame(pipe, WS_EL_OP_RUN_REPLY, payload, sizeof(payload));
        return;
    }
    char command[4096];
    if (cmd_len >= sizeof(command)) {
        uint8_t payload[8];
        ws_el_put_u32(payload, WS_EL_ERR_LIMIT);
        ws_el_put_u32(payload + 4, 1);
        ws_el_write_frame(pipe, WS_EL_OP_RUN_REPLY, payload, sizeof(payload));
        return;
    }
    memcpy(command, frame->data + WS_EL_TOKEN_BYTES + 4, cmd_len);
    command[cmd_len] = 0;

    char session_user[256] = "";
    if (!session_take(token, client_pid, session_user, sizeof(session_user))) {
        uint8_t payload[8];
        ws_el_put_u32(payload, WS_EL_ERR_SESSION);
        ws_el_put_u32(payload + 4, 1);
        ws_el_write_frame(pipe, WS_EL_OP_RUN_REPLY, payload, sizeof(payload));
        return;
    }

    int exit_code = 1;
    char *out_text = NULL, *err_text = NULL;
    size_t out_len = 0, err_len = 0;
    int rc = spawn_captured(command, &exit_code, &out_text, &out_len, &err_text, &err_len);
    if (rc != WS_EL_OK) {
        uint8_t payload[8];
        ws_el_put_u32(payload, (uint32_t)rc);
        ws_el_put_u32(payload + 4, 1);
        ws_el_write_frame(pipe, WS_EL_OP_RUN_REPLY, payload, sizeof(payload));
        return;
    }

    size_t total = 4 + 4 + 4 + out_len + 4 + err_len;
    if (total > WS_EL_MAX_FRAME) {
        /* cannot happen with the 480 KiB stream caps, but never send a frame the
           peer must reject */
        HeapFree(GetProcessHeap(), 0, out_text);
        HeapFree(GetProcessHeap(), 0, err_text);
        uint8_t payload[8];
        ws_el_put_u32(payload, WS_EL_ERR_LIMIT);
        ws_el_put_u32(payload + 4, 1);
        ws_el_write_frame(pipe, WS_EL_OP_RUN_REPLY, payload, sizeof(payload));
        return;
    }
    uint8_t *payload = (uint8_t *)HeapAlloc(GetProcessHeap(), 0, total);
    if (!payload) {
        HeapFree(GetProcessHeap(), 0, out_text);
        HeapFree(GetProcessHeap(), 0, err_text);
        uint8_t small[8];
        ws_el_put_u32(small, WS_EL_ERR_LIMIT);
        ws_el_put_u32(small + 4, 1);
        ws_el_write_frame(pipe, WS_EL_OP_RUN_REPLY, small, sizeof(small));
        return;
    }
    ws_el_put_u32(payload, WS_EL_OK);
    ws_el_put_u32(payload + 4, (uint32_t)exit_code);
    ws_el_put_u32(payload + 8, (uint32_t)out_len);
    memcpy(payload + 12, out_text, out_len);
    uint8_t *tail = payload + 12 + out_len;
    ws_el_put_u32(tail, (uint32_t)err_len);
    memcpy(tail + 4, err_text, err_len);
    ws_el_write_frame(pipe, WS_EL_OP_RUN_REPLY, payload, (uint32_t)total);
    HeapFree(GetProcessHeap(), 0, payload);
    HeapFree(GetProcessHeap(), 0, out_text);
    HeapFree(GetProcessHeap(), 0, err_text);

    audit_append(session_user, "", client_pid, command, exit_code);
    log_line(L"daemon: ran for %S exit=%d: %S", session_user, exit_code, command);
}

static void handle_status(HANDLE pipe) {
    uint8_t payload[16];
    ws_el_put_u32(payload, WS_EL_OK);
    ws_el_put_u32(payload + 4, (uint32_t)session_count());
    ULONGLONG uptime_ms = GetTickCount64() - g_daemon_start;
    ws_el_put_u32(payload + 8, (uint32_t)(uptime_ms / 1000ull));
    ws_el_put_u32(payload + 12, (uint32_t)(g_dev_mode ? 1 : 0));
    ws_el_write_frame(pipe, WS_EL_OP_STATUS_REPLY, payload, sizeof(payload));
}

static void handle_quit(HANDLE pipe, DWORD client_pid, const ws_el_frame *frame) {
    uint32_t status = WS_EL_ERR_PROTO;
    if (frame->length >= WS_EL_TOKEN_BYTES)
        status = session_revoke(frame->data, client_pid) ? WS_EL_OK : WS_EL_ERR_SESSION;
    uint8_t payload[4];
    ws_el_put_u32(payload, status);
    ws_el_write_frame(pipe, WS_EL_OP_QUIT_REPLY, payload, sizeof(payload));
}

/* ------------------------------------------------------- one connection */
static LONG g_active_connections = 0;

static void serve_connection(HANDLE pipe) {
    DWORD client_pid = 0;
    if (!GetNamedPipeClientProcessId(pipe, &client_pid)) {
        /* fails for remote clients: only local callers are served */
        log_line(L"daemon: refusing a non-local client");
        return;
    }
    DWORD client_session = 0, my_session = 0;
    ProcessIdToSessionId(client_pid, &client_session);
    ProcessIdToSessionId(GetCurrentProcessId(), &my_session);
    /* 安装后的守护进程由计划任务以 SYSTEM 身份启动，Task Scheduler 会把它
       放在会话 0，而每个 shell 都在交互会话里。以前这里要求两个会话相等，
       导致装好的守护进程拒绝所有客户端（客户端只看到管道读失败，报“守护
       进程未运行”）。只有守护进程自己跑在交互会话（开发时手动同会话启动）
       才需要会话一致；SYSTEM 的会话 0 实例服务所有本地交互会话。 */
    if (my_session != 0 && client_session != my_session) {
        log_line(L"daemon: refusing a client from session %lu", (unsigned long)client_session);
        return;
    }

    uint8_t *scratch = (uint8_t *)HeapAlloc(GetProcessHeap(), 0, WS_EL_MAX_FRAME);
    if (!scratch) {
        uint32_t status = WS_EL_ERR_LIMIT;
        ws_el_write_frame(pipe, WS_EL_OP_AUTH_REPLY, &status, 4);
        return;
    }
    for (;;) {
        ws_el_frame frame;
        int rc = ws_el_read_frame(pipe, scratch, WS_EL_MAX_FRAME, &frame);
        if (rc != 0) {
            if (rc == -2) {
                uint32_t status = WS_EL_ERR_PROTO;
                ws_el_write_frame(pipe, WS_EL_OP_AUTH_REPLY, &status, 4);
            }
            break;
        }
        switch (frame.op) {
        case WS_EL_OP_PING:
            ws_el_write_frame(pipe, WS_EL_OP_PONG, NULL, 0);
            break;
        case WS_EL_OP_AUTH:
            handle_auth(pipe, client_pid, &frame, scratch);
            break;
        case WS_EL_OP_RUN:
            handle_run(pipe, client_pid, &frame);
            break;
        case WS_EL_OP_QUIT:
            handle_quit(pipe, client_pid, &frame);
            break;
        case WS_EL_OP_STATUS:
            handle_status(pipe);
            break;
        default: {
            uint32_t status = WS_EL_ERR_PROTO;
            ws_el_write_frame(pipe, WS_EL_OP_AUTH_REPLY, &status, 4);
            break;
        }
        }
    }
    SecureZeroMemory(scratch, WS_EL_MAX_FRAME);
    HeapFree(GetProcessHeap(), 0, scratch);
}

static DWORD WINAPI connection_thread(LPVOID parameter) {
    HANDLE pipe = (HANDLE)parameter;
    LONG active = InterlockedCompareExchange(&g_active_connections, 0, 0);
    if (active > WS_EL_MAX_CONNECTIONS) {
        uint32_t status = WS_EL_ERR_LIMIT;
        ws_el_write_frame(pipe, WS_EL_OP_AUTH_REPLY, &status, 4);
    } else {
        serve_connection(pipe);
    }
    FlushFileBuffers(pipe);
    DisconnectNamedPipe(pipe);
    CloseHandle(pipe);
    InterlockedDecrement(&g_active_connections);
    return 0;
}

static HANDLE create_pipe_instance(int first) {
    PSECURITY_DESCRIPTOR descriptor = NULL;
    /* SYSTEM and Administrators get everything; interactive users may read and
       write the pipe but cannot create instances or change the DACL */
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
            L"D:(A;;GA;;;SY)(A;;GA;;;BA)(A;;GRGW;;;AU)", SDDL_REVISION_1,
            &descriptor, NULL))
        return INVALID_HANDLE_VALUE;
    SECURITY_ATTRIBUTES attributes;
    attributes.nLength = sizeof(attributes);
    attributes.lpSecurityDescriptor = descriptor;
    attributes.bInheritHandle = FALSE;
    DWORD open_mode = PIPE_ACCESS_DUPLEX;
    if (first) open_mode |= FILE_FLAG_FIRST_PIPE_INSTANCE;
    HANDLE pipe = CreateNamedPipeW(
        g_pipe_name, open_mode, PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT,
        WS_EL_MAX_CONNECTIONS, 64 * 1024, 64 * 1024, 0, &attributes);
    LocalFree(descriptor);
    return pipe;
}

/* ------------------------------------------------------------- selftest */
static int test_quoted(void) {
    char out[256] = "";
    if (append_quoted(out, sizeof(out), "a b") != 0) return 0;
    if (strcmp(out, "\"a b\"") != 0) return 0;
    out[0] = 0;
    if (append_quoted(out, sizeof(out), "say \"hi\"") != 0) return 0;
    if (strcmp(out, "\"say \\\"hi\\\"\"") != 0) return 0;
    out[0] = 0;
    if (append_quoted(out, sizeof(out), "tail\\") != 0) return 0;
    if (strcmp(out, "\"tail\\\\\"") != 0) return 0;
    return 1;
}

static int test_wire(void) {
    HANDLE reader = NULL, writer = NULL;
    SECURITY_ATTRIBUTES sa = { sizeof(sa), NULL, TRUE };
    if (!CreatePipe(&reader, &writer, &sa, 8192)) return 0;
    int ok = 1;

    uint8_t payload[64];
    for (int i = 0; i < 64; i++) payload[i] = (uint8_t)i;
    if (ws_el_write_frame(writer, WS_EL_OP_PING, payload, sizeof(payload)) != 0) ok = 0;
    uint8_t buffer[256];
    ws_el_frame frame;
    frame.op = 0;
    frame.length = 0;
    frame.data = NULL;
    if (ok && ws_el_read_frame(reader, buffer, sizeof(buffer), &frame) != 0) ok = 0;
    if (ok && (frame.op != WS_EL_OP_PING || frame.length != sizeof(payload))) ok = 0;
    if (ok && memcmp(frame.data, payload, sizeof(payload)) != 0) ok = 0;

    /* a bad magic must be refused before the payload is read */
    if (ok) {
        uint8_t header[12] = { 0 };
        ws_el_put_u32(header, 0xDEADBEEFu);
        ws_el_put_u32(header + 4, 4);
        ws_el_put_u16(header + 8, WS_EL_VERSION);
        ws_el_put_u16(header + 10, WS_EL_OP_PING);
        DWORD wrote = 0;
        WriteFile(writer, header, sizeof(header), &wrote, NULL);
        if (ws_el_read_frame(reader, buffer, sizeof(buffer), &frame) != -2) ok = 0;
    }
    /* an oversized length must be refused as well */
    if (ok) {
        uint8_t header[12] = { 0 };
        ws_el_put_u32(header, WS_EL_MAGIC);
        ws_el_put_u32(header + 4, WS_EL_MAX_FRAME + 1);
        ws_el_put_u16(header + 8, WS_EL_VERSION);
        ws_el_put_u16(header + 10, WS_EL_OP_PING);
        DWORD wrote = 0;
        WriteFile(writer, header, sizeof(header), &wrote, NULL);
        if (ws_el_read_frame(reader, buffer, sizeof(buffer), &frame) != -2) ok = 0;
    }
    CloseHandle(reader);
    CloseHandle(writer);
    return ok;
}

static int test_sessions(void) {
    if (!sessions_init()) return 0;
    uint8_t token[WS_EL_TOKEN_BYTES] = { 0 };
    if (!session_add(token, 4242, "tester", "S-1-5-21-1", WS_EL_SUDO_SECONDS)) return 0;
    uint8_t copy[WS_EL_TOKEN_BYTES];
    memcpy(copy, token, sizeof(copy));
    int ok = 1;
    if (session_take(copy, 4242, NULL, 0) != 1) ok = 0;
    if (session_take(copy, 9999, NULL, 0) != 0) ok = 0; /* bound to the pids */
    uint8_t wrong[WS_EL_TOKEN_BYTES];
    memcpy(wrong, copy, sizeof(wrong));
    wrong[0] ^= 0xFF;
    if (session_take(wrong, 4242, NULL, 0) != 0) ok = 0;

    /* su: ttl 0 means the session never expires on its own */
    uint8_t forever[WS_EL_TOKEN_BYTES] = { 0 };
    if (!session_add(forever, 4243, "tester", "S-1-5-21-1", WS_EL_SESSION_FOREVER)) ok = 0;
    if (session_take(forever, 4243, NULL, 0) != 1) ok = 0;
    if (session_revoke(forever, 4243) != 1) ok = 0;
    if (session_take(forever, 4243, NULL, 0) != 0) ok = 0;

    if (session_revoke(copy, 4242) != 1) ok = 0;
    if (session_take(copy, 4242, NULL, 0) != 0) ok = 0;
    return ok;
}

static int test_constant_time(void) {
    uint8_t a[4] = { 1, 2, 3, 4 }, b[4] = { 1, 2, 3, 4 }, c[4] = { 1, 2, 3, 5 };
    return constant_time_equal(a, b, 4) == 1 && constant_time_equal(a, c, 4) == 0;
}

static int write_allow_file(const wchar_t *target, const char *text) {
    HANDLE f = CreateFileW(target, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, NULL);
    if (f == INVALID_HANDLE_VALUE) return 0;
    DWORD wrote = 0;
    int written = WriteFile(f, text, (DWORD)strlen(text), &wrote, NULL) == TRUE &&
                  wrote == strlen(text);
    CloseHandle(f);
    return written;
}

static int prepare_allow_test(const wchar_t *leaf, wchar_t *root, size_t root_cap,
                              wchar_t *target, size_t target_cap) {
    wchar_t temp[MAX_PATH];
    DWORD n = GetEnvironmentVariableW(L"TEMP", temp, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return 0;
    if (wcslen(temp) + wcslen(leaf) + 32 >= root_cap) return 0;
    ws_wcscpy(root, root_cap, temp);
    ws_wcscat(root, root_cap, leaf);
    wchar_t folder[MAX_PATH];
    ws_wcscpy(folder, MAX_PATH, root);
    ws_wcscat(folder, MAX_PATH, L"\\WinShell");
    CreateDirectoryW(root, NULL);
    CreateDirectoryW(folder, NULL);
    ws_wcscpy(target, target_cap, folder);
    ws_wcscat(target, target_cap, L"\\sudoers.txt");
    return 1;
}

static void cleanup_allow_test(const wchar_t *root, const wchar_t *target) {
    wchar_t folder[MAX_PATH];
    ws_wcscpy(folder, MAX_PATH, root);
    ws_wcscat(folder, MAX_PATH, L"\\WinShell");
    DeleteFileW(target);
    RemoveDirectoryW(folder);
    RemoveDirectoryW(root);
}

static int test_allow_list(void) {
    wchar_t root[MAX_PATH], target[MAX_PATH];
    if (!prepare_allow_test(L"\\winshell-sudoers-test", root, MAX_PATH,
                            target, MAX_PATH))
        return 0;

    const char *text = "# test\n  S-1-5-21-9-9  \ntester\r\n"
                       "CONTOSO\\alice\nbob@example.test\n";
    if (!write_allow_file(target, text)) {
        cleanup_allow_test(root, target);
        return 0;
    }

    /* allow_list_contains reads %ProgramData%, so point ProgramData at TEMP for
       the duration of this check and restore it afterwards */
    wchar_t saved[MAX_PATH];
    DWORD saved_len = GetEnvironmentVariableW(L"ProgramData", saved, MAX_PATH);
    SetEnvironmentVariableW(L"ProgramData", root);
    int ok = allow_list_contains(NULL, "tester", "S-1-5-21-0", NULL, NULL) == 1 &&
             allow_list_contains(NULL, "TESTER", "S-1-5-21-0", NULL, NULL) == 1 &&
             allow_list_contains(NULL, "other", "S-1-5-21-9-9", NULL, NULL) == 1 &&
             /* 规范账户名 + 域（DOMAIN\user）与 UPN 形式 */
             allow_list_contains(NULL, "alice", "S-1-5-21-0",
                                 "alice", "CONTOSO") == 1 &&
             allow_list_contains(NULL, "bob", "S-1-5-21-0",
                                 "bob", "example.test") == 1 &&
             /* 没有组令牌时，% 条目不能被当成普通账户名 */
             allow_list_contains(NULL, "%S-1-5-21-9-9", "S-1-5-21-0",
                                 NULL, NULL) == 0 &&
             allow_list_contains(NULL, "other", "S-1-5-21-0", NULL, NULL) == 0;
    if (saved_len) SetEnvironmentVariableW(L"ProgramData", saved);
    cleanup_allow_test(root, target);
    return ok;
}

static int test_group_allow(void) {
    wchar_t root[MAX_PATH], target[MAX_PATH];
    if (!prepare_allow_test(L"\\winshell-sudoers-group-test", root, MAX_PATH,
                            target, MAX_PATH))
        return 0;
    HANDLE token = NULL;
    BYTE *buf = NULL;
    int ok = 0;
    char gsid[EL_MAX_SID_TEXT] = "";
    char gname[512] = "";
    char text[1536];
    text[0] = 0;
    const char *bogus = "S-1-5-21-0-0-0-9999";

    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) goto done;
    DWORD need = 0;
    GetTokenInformation(token, TokenGroups, NULL, 0, &need);
    if (need == 0) goto done;
    buf = (BYTE *)HeapAlloc(GetProcessHeap(), 0, need);
    if (!buf) goto done;
    int have_sid = 0;
    if (GetTokenInformation(token, TokenGroups, buf, need, &need)) {
        TOKEN_GROUPS *groups = (TOKEN_GROUPS *)buf;
        for (DWORD i = 0; i < groups->GroupCount; i++) {
            DWORD attr = groups->Groups[i].Attributes;
            if (!(attr & SE_GROUP_ENABLED)) continue;
            if (attr & SE_GROUP_USE_FOR_DENY_ONLY) continue;
            LPWSTR str = NULL;
            if (!ConvertSidToStringSidW(groups->Groups[i].Sid, &str)) continue;
            if (utf8_from_wide(str, gsid, sizeof(gsid)) != 0) {
                LocalFree(str);
                continue;
            }
            LocalFree(str);
            have_sid = 1;
            /* 尽量给同一组再构造一个 DOMAIN\组名 条目；若名字不能反查回同一
                SID（本地化/别名等）就只用 SID 形式，避免把环境差异当代码错。 */
            wchar_t wname[256], wdom[256];
            DWORD nl = (DWORD)(sizeof(wname) / sizeof(wname[0]));
            DWORD dl = (DWORD)(sizeof(wdom) / sizeof(wdom[0]));
            SID_NAME_USE use;
            if (LookupAccountSidW(NULL, groups->Groups[i].Sid, wname, &nl,
                                  wdom, &dl, &use)) {
                char name[256] = "", dom[256] = "";
                if (utf8_from_wide(wname, name, sizeof(name)) == 0) {
                    if (utf8_from_wide(wdom, dom, sizeof(dom)) != 0) dom[0] = 0;
                    if (dom[0])
                        snprintf(gname, sizeof(gname), "%s\\%s", dom, name);
                    else
                        snprintf(gname, sizeof(gname), "%s", name);
                    wchar_t wcheck[512], wdom2[256];
                    BYTE sbuf[SECURITY_MAX_SID_SIZE];
                    DWORD sl = sizeof(sbuf);
                    DWORD dl2 = (DWORD)(sizeof(wdom2) / sizeof(wdom2[0]));
                    SID_NAME_USE use2;
                    if (wide_from_utf8(gname, wcheck,
                                       sizeof(wcheck) / sizeof(wcheck[0])) != 0 ||
                        !LookupAccountNameW(NULL, wcheck, (PSID)sbuf, &sl,
                                            wdom2, &dl2, &use2) ||
                        !EqualSid((PSID)sbuf, groups->Groups[i].Sid))
                        gname[0] = 0;
                }
            }
            break;
        }
    }
    if (!have_sid) goto done;

    if (gname[0])
        snprintf(text, sizeof(text), "%%%s\n%%%s\n# %%%s\n%%%s\n",
                 gsid, gname, gsid, bogus);
    else
        snprintf(text, sizeof(text), "%%%s\n# %%%s\n%%%s\n",
                 gsid, gsid, bogus);
    if (!write_allow_file(target, text)) goto done;

    wchar_t saved[MAX_PATH];
    DWORD saved_len = GetEnvironmentVariableW(L"ProgramData", saved, MAX_PATH);
    SetEnvironmentVariableW(L"ProgramData", root);
    int matched = allow_list_contains(token, "other", "S-1-5-21-0", "", "") == 1;
    /* 去掉有效组条目、只留注释掉的组、不存在的组名与不存在 SID，必须不匹配 */
    snprintf(text, sizeof(text),
             "# %%%s\n%%__WinShell_NoSuchGroup_9f3c__\n%%%s\n", gsid, bogus);
    int denied = write_allow_file(target, text) &&
                 allow_list_contains(token, "other", "S-1-5-21-0", "", "") == 0;
    if (saved_len) SetEnvironmentVariableW(L"ProgramData", saved);
    ok = matched && denied;

done:
    if (buf) HeapFree(GetProcessHeap(), 0, buf);
    if (token) CloseHandle(token);
    cleanup_allow_test(root, target);
    return ok;
}

static int selftest(void) {
    struct {
        const char *name;
        int (*fn)(void);
    } checks[] = {
        { "quoting", test_quoted },
        { "framing", test_wire },
        { "sessions", test_sessions },
        { "token compare", test_constant_time },
        { "allow list", test_allow_list },
        { "group allow", test_group_allow },
    };
    int passed = 0;
    int total = (int)(sizeof(checks) / sizeof(checks[0]));
    for (int i = 0; i < total; i++) {
        int ok = checks[i].fn();
        printf("%s %s\n", ok ? "PASS" : "FAIL", checks[i].name);
        passed += ok;
    }
    printf("winshelld selftest: %d/%d\n", passed, total);
    return passed == total ? 0 : 1;
}

/* ------------------------------------------------------------------ main */
int main(int argc, char **argv) {
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--foreground") == 0) g_console = 1;
        else if (strcmp(argv[i], "--dev") == 0) g_dev_mode = 1;
        else if (strcmp(argv[i], "--once") == 0) g_handle_once = 1;
        else if (strcmp(argv[i], "--selftest") == 0) return selftest();
        else if (strcmp(argv[i], "--pipe") == 0 && i + 1 < argc) {
            wchar_t suffix[200];
            if (wide_from_utf8(argv[++i], suffix, 200) != 0) return 2;
            ws_swprintf(g_pipe_name, 256, L"\\\\.\\pipe\\%ls", suffix);
        } else {
            fprintf(stderr, "usage: winshelld [--foreground] [--dev] [--once] "
                            "[--pipe NAME] [--selftest]\n");
            return 2;
        }
    }

    if (!sessions_init()) {
        fprintf(stderr, "winshelld: cannot seed the random generator\n");
        return 1;
    }
    g_daemon_start = GetTickCount64();

    wchar_t mutex_name[300];
    ws_wcscpy(mutex_name, 300, g_pipe_name + 9); /* drop the \\.\pipe\ prefix */
    ws_wcscat(mutex_name, 300, L"-mutex");
    HANDLE mutex = CreateMutexW(NULL, TRUE, mutex_name);
    if (mutex && GetLastError() == ERROR_ALREADY_EXISTS) {
        fprintf(stderr, "winshelld: another instance already serves this pipe\n");
        return 1;
    }

    if (!process_is_system() && !g_dev_mode)
        fprintf(stderr, "winshelld: warning: not running as SYSTEM, "
                        "elevated commands will use this account\n");

    log_line(L"winshelld: listening on %s", g_pipe_name);
    int first = 1;
    for (;;) {
        HANDLE pipe = create_pipe_instance(first);
        first = 0;
        if (pipe == INVALID_HANDLE_VALUE) {
            log_line(L"winshelld: cannot create the pipe (%lu)",
                     (unsigned long)GetLastError());
            return 1;
        }
        BOOL connected = ConnectNamedPipe(pipe, NULL);
        if (!connected && GetLastError() != ERROR_PIPE_CONNECTED) {
            CloseHandle(pipe);
            continue;
        }
        InterlockedIncrement(&g_active_connections);
        if (g_handle_once) {
            /* serve inline so the process does not exit in the middle of it */
            serve_connection(pipe);
            DisconnectNamedPipe(pipe);
            CloseHandle(pipe);
            InterlockedDecrement(&g_active_connections);
            break;
        }
        HANDLE thread = CreateThread(NULL, 0, connection_thread, pipe, 0, NULL);
        if (thread) {
            CloseHandle(thread); /* detached: the thread owns the pipe now */
        } else {
            serve_connection(pipe);
            DisconnectNamedPipe(pipe);
            CloseHandle(pipe);
            InterlockedDecrement(&g_active_connections);
        }
        if (g_handle_once) break;
    }
    if (mutex) CloseHandle(mutex);
    return 0;
}
