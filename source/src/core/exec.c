/* ============================================================================
 * exec.c — 命令执行：别名、重定向、管道、外部进程、复合命令、作业表
 *
 * 执行模型
 *   - 每个 pipeline 的每一段都在“当前进程的线程”里跑（applet/内建），
 *     只有真正的 .exe 才 CreateProcess；管道用匿名管道 + 线程传递数据。
 *   - 重定向在派发前完成：先保存旧句柄，再按 < > >> 2>&1 等改写 ws_io，
 *     执行结束按相反顺序恢复；任何一步失败都必须回滚已改的部分。
 *   - 复合命令（&&、||、;、if、while、for、case、函数）通过递归调用
 *     run_cmdlist 实现，状态码沿 AST 向上传递。
 *   - 后台作业是同进程线程，作业表记录线程、退出码与取消标志；
 *     wait/fg/bg 只操作这张表，不涉及 Windows 作业对象。
 *
 * 易错点
 *   - 管道写端必须在读者退出后收到“断管”，否则 yes | head 会互锁；
 *     这里依赖 ERROR_BROKEN_PIPE/ERROR_NO_DATA 与 t_pipe_broken 标志。
 *   - 重定向恢复必须用保存的原始句柄，不能重新 Open 控制台。
 *   - 作业线程退出前要把自己的表项状态写完，主线程只在归零后做回收。
 *
 * 相关文档：《技术说明书》3.6、5.2 节；《工程手册》第 4 章断管一节。
 * ==========================================================================*/
#include "shell.h"
#include "elevate.h"
#include <ctype.h>

/* ------------------------------------------------------------- job control
 * A background job is a thread inside this process plus every external
 * process it starts.  Suspending it is a real kernel-level stop: the worker
 * and all pipeline segment threads are suspended with SuspendThread(), and
 * the child process tree is frozen through a per-job Windows Job Object.
 * `stopped` and `threads` are guarded by job->lock; the Job Object handle is
 * owned by the job (ws_handle, ARC managed) so closing the job cannot leak
 * it.  The TLS slot only holds a borrowed pointer and is cleared before the
 * worker drops its strong job reference. */
struct job_thread {
    job_thread *next;
    job *owner;      /* borrowed: the job owns this node */
    ws_handle *h;    /* owned duplicated thread handle */
    int suspended;   /* one ResumeThread() releases our suspension */
};

/* JOBOBJECT_WAKE_FILTER is two ULONGs; this is the private/undocumented
   JobObjectFreezeInformation layout accepted by SetInformationJobObject on
   Windows 8+ (class 18).  MinGW's public headers do not declare it yet. */
typedef struct {
    ULONG Flags;
    BOOLEAN Freeze;
    BOOLEAN Swap;
    UCHAR Reserved0[2];
    ULONG Low;
    ULONG High;
} ws_job_freeze_info;
_Static_assert(sizeof(ws_job_freeze_info) == 16, "JobObjectFreezeInformation size");

#define WS_JOB_FREEZE_CLASS ((JOBOBJECTINFOCLASS)18)

static int ws_job_freeze(HANDLE job, int freeze) {
    if (!job) return 0;
    ws_job_freeze_info info;
    memset(&info, 0, sizeof(info));
    info.Flags = 1; /* FreezeOperation */
    info.Freeze = freeze ? TRUE : FALSE;
    if (!SetInformationJobObject(job, WS_JOB_FREEZE_CLASS, &info, sizeof(info))) return 0;
    return 1;
}

static DWORD g_tls_job = TLS_OUT_OF_INDEXES;
static INIT_ONCE g_tls_job_once = INIT_ONCE_STATIC_INIT;
static BOOL CALLBACK tls_job_init(PINIT_ONCE once, PVOID param, PVOID *ctx) {
    (void)once;
    (void)param;
    (void)ctx;
    g_tls_job = TlsAlloc();
    return TRUE;
}
static job *ws_current_job(void) {
    if (g_tls_job == TLS_OUT_OF_INDEXES) return NULL;
    return (job *)TlsGetValue(g_tls_job);
}
static void ws_set_current_job(job *j) {
    if (g_tls_job == TLS_OUT_OF_INDEXES) {
        InitOnceExecuteOnce(&g_tls_job_once, tls_job_init, NULL, NULL);
        if (g_tls_job == TLS_OUT_OF_INDEXES) return;
    }
    TlsSetValue(g_tls_job, j);
}

/* A process-substitution worker has no `job` object of its own, but its
   external children still need to belong to a Job Object so cleanup can
   terminate an unresponsive producer/consumer tree.  This raw handle is
   consulted only when the thread is not already running a background job;
   if both exist the child joins both (nested jobs on Windows 8+). */
static DWORD g_tls_ambient_job = TLS_OUT_OF_INDEXES;
static INIT_ONCE g_tls_ambient_once = INIT_ONCE_STATIC_INIT;
static BOOL CALLBACK tls_ambient_init(PINIT_ONCE once, PVOID param, PVOID *ctx) {
    (void)once;
    (void)param;
    (void)ctx;
    g_tls_ambient_job = TlsAlloc();
    return TRUE;
}
static HANDLE ambient_job_object(void) {
    if (g_tls_ambient_job == TLS_OUT_OF_INDEXES) return NULL;
    return (HANDLE)TlsGetValue(g_tls_ambient_job);
}
void ws_set_ambient_job_object(HANDLE job_obj) {
    if (g_tls_ambient_job == TLS_OUT_OF_INDEXES) {
        InitOnceExecuteOnce(&g_tls_ambient_once, tls_ambient_init, NULL, NULL);
        if (g_tls_ambient_job == TLS_OUT_OF_INDEXES) return;
    }
    TlsSetValue(g_tls_ambient_job, job_obj);
}

/* Attach a just-created pipeline segment thread.  The caller must have
   created it with CREATE_SUSPENDED so a concurrent `kill -STOP` cannot miss
   it: the decision to resume or leave it parked is made under job->lock. */
static job_thread *job_thread_attach(job *j, HANDLE thread) {
    if (!j || !thread) return NULL;
    HANDLE dup = NULL;
    if (!DuplicateHandle(GetCurrentProcess(), thread, GetCurrentProcess(), &dup, 0, FALSE,
                         DUPLICATE_SAME_ACCESS)) {
        ResumeThread(thread);
        return NULL;
    }
    job_thread *jt = XNEW(job_thread);
    jt->next = NULL;
    jt->owner = j; /* borrowed while the worker holds the job alive */
    jt->h = wh_own(dup);
    jt->suspended = 0;
    AcquireSRWLockExclusive(&j->lock);
    jt->next = j->threads;
    j->threads = jt;
    if (j->stopped) {
        jt->suspended = 1; /* still suspended from CREATE_SUSPENDED */
    } else {
        ResumeThread(wh_raw(jt->h));
    }
    ReleaseSRWLockExclusive(&j->lock);
    return jt;
}

static void job_thread_detach(job_thread *jt) {
    if (!jt) return;
    job *j = jt->owner;
    AcquireSRWLockExclusive(&j->lock);
    job_thread **link = &j->threads;
    while (*link && *link != jt) link = &(*link)->next;
    if (*link) *link = jt->next;
    ReleaseSRWLockExclusive(&j->lock);
    wh_release(jt->h);
    xfree(jt);
}

/* ---------------------------------------------------------------- aliases */

/* bash expands aliases only in interactive shells, and never re-expands a name
   that was already substituted on the same command (that is what keeps
   `alias ls='ls -l'` from looping). Both rules are reproduced here. */
#define MAX_ALIAS_DEPTH 8

static void alias_split(const char *value, strvec *out) {
    char quote = 0;
    strbuf w;
    sb_init(&w);
    for (const char *p = value;; p++) {
        char ch = *p;
        if (quote) {
            if (ch == quote) quote = 0;
            else if (ch == 0) break;
            else sb_addc(&w, ch);
            continue;
        }
        if (ch == '\'' || ch == '"') {
            quote = ch;
            continue;
        }
        if (ch == ' ' || ch == '\t' || ch == 0) {
            if (w.len) sv_push(out, sb_cstr(&w));
            sb_reset(&w);
            if (ch == 0) break;
            continue;
        }
        sb_addc(&w, ch);
    }
    if (w.len) sv_push(out, sb_cstr(&w)); /* unterminated quote: keep the tail */
    sb_free(&w);
}

/* Rewrite av so that a leading alias is replaced by its words, recursively. */
static void alias_expand(shell *sh, strvec *av) {
    char *seen[MAX_ALIAS_DEPTH];
    int nseen = 0;
    while (sh->interactive && nseen < MAX_ALIAS_DEPTH && av->count) {
        const char *value = var_get(&sh->aliases, av->items[0]);
        int skip = 0;
        for (int k = 0; k < nseen; k++)
            if (strcmp(seen[k], av->items[0]) == 0) skip = 1;
        if (!value || !*value || skip) break;
        seen[nseen++] = xstrdup(av->items[0]);
        strvec nv;
        sv_init(&nv);
        alias_split(value, &nv);
        for (size_t i = 1; i < av->count; i++) sv_push(&nv, av->items[i]);
        sv_free(av);
        *av = nv;
    }
    for (int k = 0; k < nseen; k++) xfree(seen[k]);
}

/* ------------------------------------------------------------- utilities */

static int has_path_sep(const char *s) {
    return strchr(s, '/') != NULL || strchr(s, '\\') != NULL ||
           (isalpha((unsigned char)s[0]) && s[1] == ':');
}

static const char *pathext(void) {
    /* per-thread: pipeline stages run as threads and resolve programs at the
       same time, so a plain static buffer here would be a data race */
    static WS_THREAD_LOCAL char buf[512];
    DWORD n = GetEnvironmentVariableA("PATHEXT", buf, sizeof(buf));
    if (n == 0 || n >= sizeof(buf)) strcpy(buf, ".COM;.EXE;.BAT;.CMD");
    return buf;
}

/* 按 PATH 查找可执行文件（不查 hash 缓存）。规则：
 *   - 名字含 / 或 \\ 时按路径直接判断，不查 PATH；
 *   - 依次尝试原样、.exe、.com、.bat、.cmd（PATHEXT 的子集）；
 *   - 命中目录或无执行权限的候选时跳过，继续找下一个；
 *   - 全部失败返回 NULL，由调用方给出 127 与“command not found”。
 * 返回的是新分配的 Win32 路径，调用方负责 xfree。
 */
char *find_executable_raw(shell *sh, const char *name) {
    if (!name || !*name) return NULL;
    if (has_path_sep(name)) {
        if (ws_file_exists(name)) return xstrdup(name);
        char *copy = xstrdup(pathext());
        char *save = NULL;
        for (char *e = ws_strtok(copy, ";", &save); e; e = ws_strtok(NULL, ";", &save)) {
            size_t len = strlen(name) + strlen(e) + 1;
            char *cand = (char *)xmalloc(len);
            snprintf(cand, len, "%s%s", name, e);
            if (ws_file_exists(cand)) {
                xfree(copy);
                return cand;
            }
            xfree(cand);
        }
        xfree(copy);
        return NULL;
    }
    const char *path = var_get(&sh->vars, "PATH");
    if (!path) return NULL;
    char *copy = xstrdup(path);
    char *save = NULL;
    char *result = NULL;
    for (char *dir = ws_strtok(copy, ";", &save); dir && !result;
         dir = ws_strtok(NULL, ";", &save)) {
        while (*dir == ' ') dir++;
        if (!*dir) continue;
        char *base = path_join(dir, name);
        if (strchr(name, '.') && ws_file_exists(base)) {
            result = base;
            break;
        }
        char *ecopy = xstrdup(pathext());
        char *esave = NULL;
        for (char *e = ws_strtok(ecopy, ";", &esave); e; e = ws_strtok(NULL, ";", &esave)) {
            size_t len = strlen(base) + strlen(e) + 1;
            char *cand = (char *)xmalloc(len);
            snprintf(cand, len, "%s%s", base, e);
            if (ws_file_exists(cand)) {
                result = cand;
                break;
            }
            xfree(cand);
        }
        xfree(ecopy);
        xfree(base);
    }
    xfree(copy);
    if (result)
        for (char *q = result; *q; q++)
            if (*q == '/') *q = '\\'; /* Win32 规范路径：cmd.exe 等程序会解析 argv[0] */
    return result;
}

/* 先查 hash 缓存，再退回逐目录搜索；名字含路径分隔符时始终直接访问文件系统。 */
char *find_executable(shell *sh, const char *name) {
    if (!name || !*name) return NULL;
    if (!has_path_sep(name)) {
        const char *cached = hash_lookup_path(sh, name);
        if (cached) return xstrdup(cached);
    }
    return find_executable_raw(sh, name);
}

/* Enumerate every PATH hit for `which -a`.  The single-result lookup above
   stays untouched; this mirrors its candidate rules and pushes all matches in
   PATH order. */
void find_all_executables(shell *sh, const char *name, strvec *out) {
    if (!name || !*name) return;
    if (has_path_sep(name)) {
        char *p = find_executable_raw(sh, name);
        if (p) sv_push_own(out, p);
        return;
    }
    const char *path = var_get(&sh->vars, "PATH");
    if (!path) return;
    char *copy = xstrdup(path);
    char *save = NULL;
    int has_dot = strchr(name, '.') != NULL;
    for (char *dir = ws_strtok(copy, ";", &save); dir; dir = ws_strtok(NULL, ";", &save)) {
        while (*dir == ' ') dir++;
        if (!*dir) continue;
        char *base = path_join(dir, name);
        if (has_dot) {
            if (ws_file_exists(base)) sv_push_own(out, base);
            else xfree(base);
            continue;
        }
        char *ecopy = xstrdup(pathext());
        char *esave = NULL;
        for (char *e = ws_strtok(ecopy, ";", &esave); e; e = ws_strtok(NULL, ";", &esave)) {
            size_t len = strlen(base) + strlen(e) + 1;
            char *cand = (char *)xmalloc(len);
            snprintf(cand, len, "%s%s", base, e);
            if (ws_file_exists(cand)) sv_push_own(out, cand);
            else xfree(cand);
        }
        xfree(ecopy);
        xfree(base);
    }
    xfree(copy);
}

static void append_quoted(strbuf *b, const char *s) {
    int need = (*s == 0) || strpbrk(s, " \t\n\v\"") != NULL;
    if (!need) {
        sb_adds(b, s);
        return;
    }
    sb_addc(b, '"');
    for (const char *p = s;; p++) {
        unsigned backslashes = 0;
        while (*p == '\\') {
            backslashes++;
            p++;
        }
        if (*p == 0) {
            for (unsigned i = 0; i < backslashes * 2; i++) sb_addc(b, '\\');
            break;
        }
        if (*p == '"') {
            for (unsigned i = 0; i < backslashes * 2 + 1; i++) sb_addc(b, '\\');
            sb_addc(b, '"');
        } else {
            for (unsigned i = 0; i < backslashes; i++) sb_addc(b, '\\');
            sb_addc(b, *p);
        }
    }
    sb_addc(b, '"');
}

/* 把导出变量拼成 CreateProcessW 需要的环境块：K=V\\0K=V\\0\\0。
 * 值里的换行与 NUL 不允许出现（NUL 会截断整个块），出现时丢弃该变量并
 * 告警。全部走 UTF-16，避免 ANSI 代码页把中文变量值变成问号。
 * 返回的块由调用方释放；不修改当前进程的环境。
 */
static wchar_t *build_env_block(shell *sh) {
    size_t count = 0;
    char **env = vars_build_env(&sh->vars, &count);
    size_t total = 2;
    wchar_t **wide = (wchar_t **)xcalloc(count ? count : 1, sizeof(wchar_t *));
    for (size_t i = 0; i < count; i++) {
        wide[i] = u8_to_w(env[i]);
        total += wcslen(wide[i]) + 1;
        xfree(env[i]);
    }
    if (env) xfree(env);
    /* total counts every "name=value\0"; the environment block additionally
       needs one final NUL, so allocate total + 1 wchar_t (the old code wrote
       block[total], one element past the allocation). */
    wchar_t *block = (wchar_t *)xcalloc(total + 1, sizeof(wchar_t));
    size_t off = 0;
    for (size_t i = 0; i < count; i++) {
        size_t len = wcslen(wide[i]);
        memcpy(block + off, wide[i], len * sizeof(wchar_t));
        off += len;
        block[off++] = 0;
        xfree(wide[i]);
    }
    block[off] = 0;
    xfree(wide);
    return block;
}

int spawn_external(shell *sh, char **argv, HANDLE in, HANDLE outh, HANDLE errh, int wait,
                   DWORD *pid_out, HANDLE *proc_out) {
    char *exe = find_executable(sh, argv[0]);
    if (!exe) return 127;
    int cacheable = !has_path_sep(argv[0]);
    if (cacheable) hash_record_exec(sh, argv[0], exe);

    int is_batch = ws_ends_with(exe, ".bat") || ws_ends_with(exe, ".cmd") ||
                   ws_ends_with(exe, ".BAT") || ws_ends_with(exe, ".CMD");
    strbuf cl;
    sb_init(&cl);
    if (is_batch) {
        sb_adds(&cl, "/d /s /c \"");
        append_quoted(&cl, exe);
        for (char **a = argv + 1; *a; a++) {
            sb_addc(&cl, ' ');
            append_quoted(&cl, *a);
        }
        sb_addc(&cl, '"');
    } else {
        append_quoted(&cl, exe);
        for (char **a = argv + 1; *a; a++) {
            sb_addc(&cl, ' ');
            append_quoted(&cl, *a);
        }
    }

    wchar_t *wcmd = u8_to_w(sb_cstr(&cl));
    /* 批处理必须由 cmd.exe 解释；优先用 ComSpec 的绝对路径，避免
       lpApplicationName 写成相对名时 CreateProcess 搜索路径受父进程环境限制。 */
    char combuf[MAX_PATH * 2];
    if (is_batch) {
        DWORD cn = GetEnvironmentVariableA("ComSpec", combuf, (DWORD)sizeof(combuf));
        if (cn == 0 || cn >= sizeof(combuf)) snprintf(combuf, sizeof(combuf), "%s", "cmd.exe");
    }
    wchar_t *wexe = u8_to_w(is_batch ? combuf : exe);

    HANDLE hi = NULL, ho = NULL, he = NULL;
    DuplicateHandle(GetCurrentProcess(), in, GetCurrentProcess(), &hi, 0, TRUE,
                    DUPLICATE_SAME_ACCESS);
    DuplicateHandle(GetCurrentProcess(), outh, GetCurrentProcess(), &ho, 0, TRUE,
                    DUPLICATE_SAME_ACCESS);
    DuplicateHandle(GetCurrentProcess(), errh, GetCurrentProcess(), &he, 0, TRUE,
                    DUPLICATE_SAME_ACCESS);

    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    memset(&si, 0, sizeof(si));
    memset(&pi, 0, sizeof(pi));
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = hi ? hi : GetStdHandle(STD_INPUT_HANDLE);
    si.hStdOutput = ho ? ho : GetStdHandle(STD_OUTPUT_HANDLE);
    si.hStdError = he ? he : GetStdHandle(STD_ERROR_HANDLE);

    wchar_t *envblock = build_env_block(sh);
    /* Windows 只让子进程自动继承 NORMAL/BELOW/IDLE，父进程处于 ABOVE/HIGH/REALTIME
       时新子进程会被降回 NORMAL。nice 提升优先级或调用者本身以高优先级启动时，
       先挂起子进程，把父进程的优先级类显式赋给子进程再恢复执行。 */
    /* A background job runs in the same process; every child process it
       starts must join that job's Job Object so `kill -STOP` can freeze the
       whole tree.  The process is created suspended, assigned, then resumed. */
    job *bjob = ws_current_job();
    HANDLE bjob_obj = (bjob && bjob->job_obj) ? wh_raw(bjob->job_obj) : NULL;
    HANDLE amb_obj = ambient_job_object();
    DWORD parent_cls = GetPriorityClass(GetCurrentProcess());
    int child_suspended = parent_cls == ABOVE_NORMAL_PRIORITY_CLASS ||
                          parent_cls == HIGH_PRIORITY_CLASS ||
                          parent_cls == REALTIME_PRIORITY_CLASS;
    int join_job = (bjob_obj || amb_obj);
    DWORD cflags = CREATE_UNICODE_ENVIRONMENT | ((child_suspended || join_job) ? CREATE_SUSPENDED : 0);
    BOOL ok = CreateProcessW(wexe, wcmd, NULL, NULL, TRUE, cflags, envblock,
                             NULL, &si, &pi);
    DWORD err = GetLastError();
    if (ok && bjob_obj) AssignProcessToJobObject(bjob_obj, pi.hProcess);
    if (ok && amb_obj && amb_obj != bjob_obj) AssignProcessToJobObject(amb_obj, pi.hProcess);
    if (ok && parent_cls && parent_cls != NORMAL_PRIORITY_CLASS)
        SetPriorityClass(pi.hProcess, parent_cls);
    if (ok && (child_suspended || join_job)) ResumeThread(pi.hThread);

    xfree(envblock);
    if (hi) CloseHandle(hi);
    if (ho) CloseHandle(ho);
    if (he) CloseHandle(he);
    xfree(wcmd);
    xfree(wexe);
    sb_free(&cl);

    if (!ok) {
        if (cacheable && (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND))
            hash_delete(sh, argv[0]); /* 缓存指向已不存在的文件时移除条目 */
        errf("winshell: %s: %s\n", argv[0],
             (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND) ? "command not found"
                                                                         : "cannot execute");
        xfree(exe);
        return 126;
    }
    CloseHandle(pi.hThread);
    int status = 0;
    if (wait) {
        WaitForSingleObject(pi.hProcess, INFINITE);
        DWORD code = 1234567;
        GetExitCodeProcess(pi.hProcess, &code);
        status = (int)code;
        if (proc_out) *proc_out = pi.hProcess;
        else CloseHandle(pi.hProcess);
    } else {
        if (pid_out) *pid_out = pi.dwProcessId;
        if (proc_out) *proc_out = pi.hProcess;
        else CloseHandle(pi.hProcess);
    }
    xfree(exe);
    return status;
}

/* ---------------------------------------------------------- redirection */

/* Every handle a redirection opens is owned by a counted ws_handle, so the
   failure paths below cannot forget to close one: releasing the table closes
   exactly the handles it created. */
typedef struct {
    arc_array *opened; /* array of strong ws_handle refs */
} opened_files;

static int exec_command(shell *sh, cmd *c, HANDLE in, HANDLE outh, HANDLE errh);

static HANDLE dup_any(HANDLE h) {
    HANDLE d = NULL;
    if (!h) return NULL;
    if (!DuplicateHandle(GetCurrentProcess(), h, GetCurrentProcess(), &d, 0, FALSE,
                         DUPLICATE_SAME_ACCESS))
        return NULL;
    return d;
}

static opened_files of_new(void) {
    opened_files of;
    of.opened = arcarr_new();
    return of;
}

static void of_take_handle(opened_files *of, ws_handle *wh) {
    if (!wh) return;
    arcarr_push(of->opened, (hnd)wh);
}

static void of_take(opened_files *of, HANDLE h) {
    if (!h || h == INVALID_HANDLE_VALUE) return;
    of_take_handle(of, wh_own(h));
}

static void close_opened(opened_files *of) {
    if (of->opened) arc_release(of->opened);
    of->opened = NULL;
}

/* High-numbered descriptors are ws_handle objects too: replacing/restoring
   them is a retain/release pair, never a raw CloseHandle. */
static HANDLE extra_raw(shell *sh, int fd) {
    if (fd < 0 || fd >= 16 || !sh->extra_fds[fd]) return NULL;
    return wh_raw(sh->extra_fds[fd]);
}

static void extra_close(shell *sh, int fd) {
    if (fd < 0 || fd >= 16) return;
    wh_release(sh->extra_fds[fd]);
    sh->extra_fds[fd] = NULL;
}

static void extra_own(shell *sh, int fd, HANDLE h) {
    if (fd < 0 || fd >= 16) return;
    wh_release(sh->extra_fds[fd]);
    sh->extra_fds[fd] = wh_own(h);
}

static void extra_share(shell *sh, int fd, ws_handle *w) {
    if (fd < 0 || fd >= 16) return;
    if (w) wh_retain(w);
    wh_release(sh->extra_fds[fd]);
    sh->extra_fds[fd] = w;
}

/* An unquoted here document only treats \$ \` \\ and backslash-newline
   specially (POSIX 2.7.4); every other backslash belongs to the text. Escape
   those for the expander so it hands them back unchanged. */
static char *heredoc_escape(const char *raw) {
    strbuf b;
    sb_init(&b);
    for (const char *p = raw; *p; p++) {
        if (*p != '\\' || !p[1]) {
            sb_addc(&b, *p);
            continue;
        }
        char c = p[1];
        if (c == '\n') {
            p++; /* line continuation disappears */
            continue;
        }
        if (c == '$' || c == '`' || c == '\\') {
            sb_addc(&b, '\\');
            sb_addc(&b, c);
            p++;
            continue;
        }
        sb_addc(&b, '\\');
        sb_addc(&b, '\\');
        sb_addc(&b, c);
        p++;
    }
    if (!b.data) return xstrdup("");
    return b.data;
}

/* 把一段字节变成可读的临时文件：here document 与 here string 都走这里 */
static int make_input_file(const char *data, size_t len, HANDLE *out, opened_files *of) {
    wchar_t tmpdir[MAX_PATH + 1];
    wchar_t path[MAX_PATH + 1];
    if (GetTempPathW(MAX_PATH, tmpdir) == 0) return -1;
    if (GetTempFileNameW(tmpdir, L"wsh", 0, path) == 0) return -1;
    HANDLE h = CreateFileW(path, GENERIC_READ | GENERIC_WRITE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                           CREATE_ALWAYS,
                           FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        DeleteFileW(path);
        return -1;
    }
    if (fs_write_all(h, data, len) < 0) {
        CloseHandle(h);
        DeleteFileW(path);
        return -1;
    }
    SetFilePointer(h, 0, NULL, FILE_BEGIN);
    *out = h;
    of_take(of, h);
    return 0;
}

/* 把 here-document 的正文写进一个临时文件，并返回可读句柄。
 * 用临时文件而不是管道：heredoc 可能被多条命令读，管道只能读一次；
 * 而且临时文件可以被 seek 回绕。文件在 close_opened 时删除。
 * 正文需要展开时先走 expand，展开失败则不创建文件、直接报错。
 */
static int make_heredoc(shell *sh, redirect *r, HANDLE *out, opened_files *of) {
    const char *raw = astr_cstr(r->heredoc);
    char *body;
    if (r->hd_quoted) {
        body = xstrdup(raw);
    } else {
        char *esc = heredoc_escape(raw);
        body = shell_expand_text(sh, esc);
        xfree(esc);
    }
    int rc = make_input_file(body, strlen(body), out, of);
    xfree(body);
    return rc;
}

/* Extra descriptors (fd >= 3) normally live for one command only, exactly
   like a POSIX shell.  `exec 3>file` is the exception: it installs the
   descriptor in the shell permanently.  apply_redirects therefore saves the
   previous handle once per fd and the caller restores it before closing the
   command's opened_files; otherwise every `cmd 3>file` would leak a handle
   and silently change later commands. */
static void extra_save(shell *sh, int fd, ws_handle **saved, unsigned *mask) {
    if (fd < 3 || fd >= 16) return;
    if (!(*mask & (1u << fd))) {
        saved[fd] = wh_retain(sh->extra_fds[fd]);
        *mask |= 1u << fd;
    }
}

static void extra_restore(shell *sh, ws_handle **saved, unsigned mask) {
    for (int fd = 3; fd < 16; fd++)
        if (mask & (1u << fd)) {
            wh_release(sh->extra_fds[fd]);
            sh->extra_fds[fd] = saved[fd]; /* transfers the saved reference */
            saved[fd] = NULL;
        }
}

static int apply_redirects(shell *sh, redirect *r, HANDLE *in, HANDLE *out, HANDLE *err,
                           opened_files *of, int persist_extra, ws_handle **saved_extra,
                           unsigned *extra_mask) {
    for (; r; r = r->next) {
        /* A here-document delimiter and a here-string body are expanded by their
           own branches.  Expanding the delimiter here would run command
           substitutions inside `<<'EOF'`-style text. */
        char *target = (r->target && r->kind != R_HEREDOC && r->kind != R_HERESTR)
                           ? expand_word_single(sh, r->target)
                           : NULL;
        if (r->kind == R_DUP) {
            if (r->target_fd < 0) { /* `N>&-` / `N<&-`：关掉这个描述符 */
                if (r->fd >= 3 && r->fd < 16) {
                    if (!persist_extra) extra_save(sh, r->fd, saved_extra, extra_mask);
                    extra_close(sh, r->fd);
                } else if (r->fd >= 0 && r->fd <= 2) {
                    /* A closed standard descriptor still needs a valid HANDLE
                       for CreateProcess and io_bind; NUL gives the same
                       observable behaviour (reads hit EOF, writes vanish)
                       without passing NULL into Win32 APIs. */
                    HANDLE nul = INVALID_HANDLE_VALUE;
                    if (r->fd == 0) {
                        if (fs_open_read("/dev/null", &nul) < 0) return -1;
                        *in = nul;
                    } else {
                        if (fs_open_write("/dev/null", 0, &nul) < 0) return -1;
                        if (r->fd == 2) *err = nul;
                        else *out = nul;
                    }
                    if (persist_extra) extra_own(sh, r->fd, nul);
                    else of_take(of, nul);
                }
                if (target) xfree(target);
                continue;
            }
            HANDLE src = NULL;
            if (r->target_fd == 0) src = *in;
            else if (r->target_fd == 1) src = *out;
            else if (r->target_fd == 2) src = *err;
            else if (r->target_fd >= 3 && r->target_fd < 16) src = extra_raw(sh, r->target_fd);
            if (!src) {
                if (r->target_fd >= 3) {
                    errf("winshell: %d: Bad file descriptor\n", r->target_fd);
                    if (target) xfree(target);
                    return -1;
                }
                wchar_t *nul = path_to_win("NUL");
                src = CreateFileW(nul, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                                  OPEN_EXISTING, 0, NULL);
                xfree(nul);
                if (src == INVALID_HANDLE_VALUE) {
                    if (target) xfree(target);
                    return -1;
                }
                of_take(of, src);
            }
            HANDLE d = dup_any(src);
            if (!d) {
                if (target) xfree(target);
                return -1;
            }
            if (r->fd >= 3 && r->fd < 16) {
                ws_handle *dh = wh_own(d);
                if (!persist_extra) {
                    extra_save(sh, r->fd, saved_extra, extra_mask);
                    of_take_handle(of, wh_retain(dh)); /* closed after the command */
                    extra_share(sh, r->fd, dh);
                    wh_release(dh);
                } else {
                    wh_release(sh->extra_fds[r->fd]);
                    sh->extra_fds[r->fd] = dh; /* transfers our reference */
                }
            } else {
                if (persist_extra) extra_own(sh, r->fd, d);
                else of_take(of, d);
                if (r->fd == 0) *in = d;
                else if (r->fd == 2) *err = d;
                else *out = d;
            }
            if (target) xfree(target);
            continue;
        }
        if (r->kind == R_HERESTR) {
            /* <<< word：把展开后的词加一个换行当作输入（bash 行为） */
            char *txt = r->target ? expand_word_single(sh, r->target) : xstrdup("");
            if (target) xfree(target);
            if (!txt) return -1;
            strbuf b;
            sb_init(&b);
            sb_adds(&b, txt);
            xfree(txt);
            sb_addc(&b, '\n');
            HANDLE hs = INVALID_HANDLE_VALUE;
            int rc = make_input_file(b.data ? b.data : "", b.len, &hs, of);
            sb_free(&b);
            if (rc < 0) return -1;
            *in = hs;
            continue;
        }
        if (r->kind == R_HEREDOC) {
            HANDLE hd = INVALID_HANDLE_VALUE;
            if (target) xfree(target);
            if (make_heredoc(sh, r, &hd, of) < 0) return -1;
            *in = hd;
            continue;
        }
        if (!target) return -1;
        HANDLE h = INVALID_HANDLE_VALUE;
        if (r->kind == R_RDWR) {
            if (fs_open_rdwr(target, &h) < 0) {
                errf("winshell: %s: %s\n", target, ws_strerror());
                xfree(target);
                return -1;
            }
            if (r->fd >= 3 && r->fd < 16) {
                ws_handle *wh = wh_own(h);
                if (!persist_extra) {
                    extra_save(sh, r->fd, saved_extra, extra_mask);
                    of_take_handle(of, wh_retain(wh));
                    extra_share(sh, r->fd, wh);
                } else {
                    wh_release(sh->extra_fds[r->fd]);
                    sh->extra_fds[r->fd] = wh;
                    wh = NULL;
                }
                wh_release(wh);
                xfree(target);
                continue;
            }
            if (r->fd == 0) *in = h;
            else if (r->fd == 2) *err = h;
            else *out = h;
            if (persist_extra && r->fd >= 0 && r->fd <= 2) extra_own(sh, r->fd, h);
            else of_take(of, h);
            xfree(target);
            continue;
        }
        if (r->kind == R_IN) {
            if (fs_open_read(target, &h) < 0) {
                errf("winshell: %s: %s\n", target, ws_strerror());
                xfree(target);
                return -1;
            }
            if (r->fd >= 3 && r->fd < 16) {
                ws_handle *wh = wh_own(h);
                if (!persist_extra) {
                    extra_save(sh, r->fd, saved_extra, extra_mask);
                    of_take_handle(of, wh_retain(wh));
                    extra_share(sh, r->fd, wh);
                } else {
                    wh_release(sh->extra_fds[r->fd]);
                    sh->extra_fds[r->fd] = wh;
                    wh = NULL;
                }
                wh_release(wh);
                xfree(target);
                continue;
            }
            *in = h;
        } else {
            int append = (r->kind == R_APPEND || r->kind == R_ERR_APPEND);
            if (sh->noclobber && r->kind == R_OUT && strncmp(target, "/dev/", 5) != 0 &&
                strcmp(target, "-") != 0) {
                wchar_t *tw = path_to_win(target);
                DWORD tattr = tw ? GetFileAttributesW(tw) : INVALID_FILE_ATTRIBUTES;
                xfree(tw);
                if (tattr != INVALID_FILE_ATTRIBUTES && !(tattr & FILE_ATTRIBUTE_DIRECTORY)) {
                    errf("winshell: %s: cannot overwrite existing file\n", target);
                    xfree(target);
                    return -1;
                }
            }
            if (fs_open_write(target, append, &h) < 0) {
                errf("winshell: %s: %s\n", target, ws_strerror());
                xfree(target);
                return -1;
            }
            if (r->fd >= 3 && r->fd < 16) {
                ws_handle *wh = wh_own(h);
                if (!persist_extra) {
                    extra_save(sh, r->fd, saved_extra, extra_mask);
                    of_take_handle(of, wh_retain(wh));
                    extra_share(sh, r->fd, wh);
                } else {
                    wh_release(sh->extra_fds[r->fd]);
                    sh->extra_fds[r->fd] = wh;
                    wh = NULL;
                }
                wh_release(wh);
                xfree(target);
                continue;
            }
            if (r->kind == R_ERR || r->kind == R_ERR_APPEND) *err = h;
            else if (r->kind == R_BOTH) {
                *out = h;
                *err = h;
            } else if (r->fd == 2) {
                *err = h;
            } else {
                *out = h;
            }
        }
        if (persist_extra && r->fd >= 0 && r->fd <= 2) {
            extra_own(sh, r->fd, h);
        } else {
            of_take(of, h);
        }
        xfree(target);
    }
    return 0;
}

/* ------------------------------------------------------------ execution */

static void trace_cmd(shell *sh, char **argv) {
    if (!sh->trace) return;
    strbuf b;
    sb_init(&b);
    sb_adds(&b, "+ ");
    for (int i = 0; argv[i]; i++) {
        if (i) sb_addc(&b, ' ');
        sb_adds(&b, argv[i]);
    }
    sb_addc(&b, '\n');
    io_write(ws_io, 1, b.data, b.len);
    sb_free(&b);
}

/* 所有 applet 都用同一种方式回答 --help 与 --version（GNU coreutils 的惯例）。
   只在它们是第一个参数时拦截：其余位置留给命令自己解释，
   这样 `grep -- --help`、`echo --help`（内建）等语义不受影响。 */
static int common_option(const char *name, int argc, char **argv) {
    if (argc < 2) return -1;
    if (strcmp(argv[1], "--version") == 0) {
        outf("%s (WinShell) %s\n", name, WS_VERSION);
        return 0;
    }
    if (strcmp(argv[1], "--help") == 0) {
        ws_doc_usage(name);
        return 0;
    }
    return -1;
}

/* Commands whose useful effect usually needs an administrator token.  Inside a
   With a live sudo/su token these are always executed by the daemon, exactly
   like a Linux root shell: one implementation, one set of permission checks,
   and no "worked here, failed there" split.  Without a token they run normally
   and simply fail with EACCES when the ACL says no; the user then retries with
   sudo, which is the documented model.

   `kill` is deliberately NOT in this set.  A background job is a thread of
   *this* shell, and only this shell's job table can resolve `$!`/`%1`;
   forwarding would look for that thread id in a fresh daemon child.  The kill
   applet already forwards to the daemon when OpenProcess reports
   ERROR_ACCESS_DENIED, so cross-user kills still work. */
static int privileged_command(const char *name, int argc, char **argv) {
    static const char *const names[] = {
        "chmod", "chown", "chgrp", "cp", "mv", "rm", "rmdir", "mkdir", "touch",
        "ln", "link", "unlink", "truncate", "shred", "pkill", "killall",
        "nice", "renice", NULL
    };
    int known = 0;
    for (size_t i = 0; names[i]; i++)
        if (strcmp(name, names[i]) == 0) {
            known = 1;
            break;
        }
    if (!known) return 0;
    /* Forward every privileged applet when a token exists, including the
       interactive variants.  The daemon child gets NUL on stdin, so `rm -i`
       simply sees EOF and declines, which is safer than running it locally and
       hitting an ACL denial halfway through a multi-file operation. */
    return 1;
}

typedef struct {
    char *name;
    char *value;
    int append;
    int is_array;
    strvec elems;
    strvec ekeys; /* explicit subscripts parallel to elems; "" = automatic */
} assign_op;

static void assign_op_free(assign_op *op) {
    if (!op) return;
    xfree(op->name);
    xfree(op->value);
    sv_free(&op->elems);
    sv_free(&op->ekeys);
    op->name = NULL;
    op->value = NULL;
}

static int assign_array_max(shell *sh, const char *base) {
    size_t l = strlen(base);
    int max = -1;
    for (size_t i = 0; i < sh->vars.count; i++) {
        const char *n = astr_cstr(sh->vars.items[i]->name);
        if (strncmp(n, base, l) != 0 || n[l] != '[') continue;
        char *end = NULL;
        long v = strtol(n + l + 1, &end, 10);
        if (end && end != n + l + 1 && *end == ']' && end[1] == '\0' && v >= 0 && v > max)
            max = (int)v;
    }
    return max;
}

static char *make_assign_key(const char *base, int idx) {
    char nb[32];
    snprintf(nb, sizeof nb, "%d", idx);
    size_t n = strlen(base) + strlen(nb) + 3;
    char *k = (char *)xmalloc(n);
    snprintf(k, n, "%s[%s]", base, nb);
    return k;
}

static int report_assign_error(const char *name, const char *value, int rc) {
    if (rc == VAR_ERR_REF)
        errf("winshell: `%s': not a valid identifier\n", value ? value : "");
    else if (rc == VAR_ERR_NAME)
        errf("winshell: `%s': not a valid identifier\n", name ? name : "");
    else
        errf("winshell: %s: %s\n", name ? name : "", var_error_reason(rc));
    return -1;
}

/* 返回 0 成功，<0 失败（错误信息已打印）。 */
static int value_all_space(const char *s) {
    if (!s) return 1;
    for (; *s; s++)
        if (!isspace((unsigned char)*s)) return 0;
    return 1;
}

static void value_ascii_case(char *s, int upper) {
    for (; s && *s; s++) {
        unsigned char c = (unsigned char)*s;
        if (upper && c >= 'a' && c <= 'z') *s = (char)(c - 32);
        else if (!upper && c >= 'A' && c <= 'Z') *s = (char)(c + 32);
    }
}

/* 值归一化：整数属性用算术求值（+= 为旧值加新表达式），大小写属性在
 * 写入前转换 ASCII 字母。值字符串的所有权交给调用方（xfree）。 */
int shell_prepare_value(shell *sh, const char *name, const char *value,
                        int attrs, int append, int use_existing, char **out) {
    if (out) *out = NULL;
    int flags = attrs;
    if (use_existing && !(attrs & VAR_F_NAMEREF))
        flags |= var_attr_mask(&sh->vars, name);
    if (flags & VAR_F_NAMEREF) {
        if (out) *out = xstrdup(value ? value : "");
        return VAR_OK;
    }
    const char *val = value ? value : "";
    char *base = NULL;
    if (flags & VAR_F_INTEGER) {
        long long iv = 0;
        int rc = 0;
        if (!append) {
            if (!value_all_space(val)) rc = arith_eval(sh, val, &iv);
            else iv = 0;
        } else {
            const char *raw = var_get(&sh->vars, name);
            int left_blank = value_all_space(raw);
            int right_blank = value_all_space(val);
            strbuf b;
            sb_init(&b);
            if (left_blank) sb_adds(&b, "0");
            else sb_adds(&b, raw);
            if (right_blank) sb_adds(&b, " + 0");
            else {
                sb_adds(&b, " + (");
                sb_adds(&b, val);
                sb_addc(&b, ')');
            }
            rc = arith_eval(sh, b.data ? b.data : "", &iv);
            sb_free(&b);
        }
        if (rc != 0) return VAR_ERR_ARITH;
        char num[32];
        snprintf(num, sizeof num, "%lld", iv);
        base = xstrdup(num);
    } else if (append) {
        const char *old = var_get(&sh->vars, name);
        size_t ol = old ? strlen(old) : 0;
        size_t vl = strlen(val);
        base = (char *)xmalloc(ol + vl + 1);
        if (ol) memcpy(base, old, ol);
        if (vl) memcpy(base + ol, val, vl);
        base[ol + vl] = '\0';
    } else {
        base = xstrdup(val);
    }
    if ((flags & VAR_F_LOWER) && !(flags & VAR_F_UPPER))
        value_ascii_case(base, 0);
    else if ((flags & VAR_F_UPPER) && !(flags & VAR_F_LOWER))
        value_ascii_case(base, 1);
    if (out) *out = base;
    else xfree(base);
    return VAR_OK;
}

int shell_var_assign(shell *sh, const char *name, const char *value,
                     int append, int exported) {
    /* A scalar assignment/append to an existing array base targets element 0
       (`arr+=x` appends to arr[0]); resolve nameref targets first. */
    char arrkey[VAR_NAME_MAX];
    char basebuf[VAR_NAME_MAX];
    if (name && !strchr(name, '[')) {
        const char *bn = name;
        if (var_resolve_name(&sh->vars, name, basebuf, sizeof basebuf) == 0) bn = basebuf;
        int ak = var_array_kind(&sh->vars, bn);
        if (ak != 0 || (!var_get_raw(&sh->vars, bn) && assign_array_max(sh, bn) >= 0)) {
            char *k = make_assign_key(bn, 0);
            snprintf(arrkey, sizeof arrkey, "%s", k);
            xfree(k);
            name = arrkey;
        }
    }
    if (name && strchr(name, '[')) {
        const char *lb = strchr(name, '[');
        size_t bl = (size_t)(lb - name);
        if (bl > 0 && bl < sizeof basebuf) {
            memcpy(basebuf, name, bl);
            basebuf[bl] = '\0';
            if (var_array_kind(&sh->vars, basebuf) == 0) {
                int er = var_array_ensure(&sh->vars, basebuf, 1);
                if (er < 0) return er;
            }
        }
    }
    char *norm = NULL;
    int rc = shell_prepare_value(sh, name, value, 0, append, 1, &norm);
    if (rc < 0) return rc;
    const char *v = norm ? norm : "";
    if (strchr(name, '['))
        rc = var_set_exported_raw(&sh->vars, name, v, exported ? 1 : 0);
    else
        rc = var_set_exported(&sh->vars, name, v, exported ? 1 : 0);
    xfree(norm);
    if (rc == VAR_OK && strchr(name, '[')) {
        const char *lb = strchr(name, '[');
        size_t bl = (size_t)(lb - name);
        if (bl > 0 && bl < sizeof basebuf) {
            memcpy(basebuf, name, bl);
            basebuf[bl] = '\0';
            var_array_mark_init(&sh->vars, basebuf);
        }
    }
    return rc;
}

static char *make_assign_key_str(const char *base, const char *key) {
    size_t n = strlen(base) + strlen(key) + 3;
    char *k = (char *)xmalloc(n);
    snprintf(k, n, "%s[%s]", base, key);
    return k;
}

static int apply_assign_op(shell *sh, const assign_op *op, int exported) {
    char eff[VAR_NAME_MAX];
    const char *nm = op->name;
    int rr = var_resolve_name(&sh->vars, op->name, eff, sizeof eff);
    if (rr == 0) nm = eff;
    if (op->is_array) {
        int rc = VAR_OK;
        int kind = var_array_kind(&sh->vars, nm);
        if (kind == 0) kind = 1;
        if (!op->append) {
            rc = var_array_reset(&sh->vars, nm, kind);
            if (rc < 0) return report_assign_error(nm, NULL, rc);
        } else if (var_array_kind(&sh->vars, nm) == 0) {
            rc = var_array_ensure(&sh->vars, nm, kind);
            if (rc < 0) return report_assign_error(nm, NULL, rc);
            kind = rc;
        } else {
            var_array_mark_init(&sh->vars, nm);
        }
        for (size_t i = 0; i < op->elems.count; i++) {
            char *key;
            if (kind == 2) {
                if (i < op->ekeys.count && op->ekeys.items[i] && op->ekeys.items[i][0]) {
                    key = make_assign_key_str(nm, op->ekeys.items[i]);
                } else {
                    char nb[32];
                    snprintf(nb, sizeof nb, "%d", assign_array_max(sh, nm) + 1);
                    key = make_assign_key_str(nm, nb);
                }
            } else {
                int idx;
                if (i < op->ekeys.count && op->ekeys.items[i] && op->ekeys.items[i][0])
                    idx = atoi(op->ekeys.items[i]);
                else
                    idx = assign_array_max(sh, nm) + 1;
                key = make_assign_key(nm, idx);
            }
            rc = shell_var_assign(sh, key, op->elems.items[i], 0, 0);
            if (rc < 0) {
                const char *msg = key;
                char *copy = xstrdup(msg);
                report_assign_error(copy, op->elems.items[i], rc);
                xfree(copy);
                xfree(key);
                return -1;
            }
            xfree(key);
        }
        return VAR_OK;
    }
    const char *val = op->value ? op->value : "";
    int rc = shell_var_assign(sh, nm, val, op->append ? 1 : 0, exported);
    if (rc < 0) return report_assign_error(nm, val, rc);
    return VAR_OK;
}

typedef struct {
    char *base;
    strvec keys;
    strvec vals;
    var_saved *base_sv;
} arr_snap;

static void arr_snap_take(shell *sh, const char *base, arr_snap *snap) {
    memset(snap, 0, sizeof(*snap));
    snap->base = xstrdup(base);
    sv_init(&snap->keys);
    sv_init(&snap->vals);
    snap->base_sv = var_snapshot(&sh->vars, base);
    size_t l = strlen(base);
    for (size_t i = 0; i < sh->vars.count; i++) {
        const char *n = astr_cstr(sh->vars.items[i]->name);
        if (strncmp(n, base, l) != 0 || n[l] != '[') continue;
        sv_push(&snap->keys, n);
        const char *v = var_get(&sh->vars, n);
        sv_push(&snap->vals, v ? v : "");
    }
}

static void arr_snap_restore(shell *sh, arr_snap *snap) {
    var_unset(&sh->vars, snap->base);
    for (size_t i = 0; i < snap->keys.count; i++)
        var_set_exported_raw(&sh->vars, snap->keys.items[i], snap->vals.items[i], 0);
    if (snap->base_sv) {
        var_restore(&sh->vars, snap->base_sv);
        arc_release(snap->base_sv);
    }
    xfree(snap->base);
    sv_free(&snap->keys);
    sv_free(&snap->vals);
}

/* 执行一条简单命令（无管道），是 applet/内建/外部程序的统一分派点：
 *   1. 先做别名展开（只展开命令位置，避免参数被误替换）；
 *   2. 依次查内建、applet、函数，最后才是外部 .exe；
 *   3. 内建与 applet 在当前线程执行，共享 ws_io；外部程序 CreateProcess；
 *   4. 返回退出码；is_builtin 告诉上层“是否消耗了当前进程”。
 * 重定向已经在调用前完成，这里只使用传入的三个句柄。
 */
int cmd_run_simple(shell *sh, cmd *c, HANDLE in, HANDLE outh, HANDLE errh, int *is_builtin) {
    (void)is_builtin;
    int status = 0;
    int persist_extra = 0;
    procsub *ps_mark = sh->procsubs;
    sh->cmdsub_seen = 0;

    /* `VAR=value cmd` assigns only for the duration of cmd; a bare `VAR=value`
       is a permanent assignment, so only snapshot when a command follows */
    int permanent = (c->argv == NULL);
    int nassign = 0;
    for (word *w = c->assigns; w; w = w->next) nassign++;
    var_saved **saved_vars = (nassign && !permanent)
                                ? (var_saved **)xcalloc((size_t)nassign, sizeof(var_saved *))
                                : NULL;
    int nsaved = 0;
    arr_snap *arr_snaps = (nassign && !permanent)
                              ? (arr_snap *)xcalloc((size_t)nassign, sizeof(arr_snap))
                              : NULL;
    int nsnap = 0;
    /* 前缀赋值先展开收集，等参数展开和重定向完成后再真正写入环境；
       这样 `X=new echo "$X" > "$X"` 的参数和重定向目标都看到旧值。 */
    assign_op *ops = nassign ? (assign_op *)xcalloc((size_t)nassign, sizeof(assign_op)) : NULL;
    int nops = 0;
    for (word *w = c->assigns; w; w = w->next) {
        assign_op op;
        memset(&op, 0, sizeof(op));
        sv_init(&op.elems);
        sv_init(&op.ekeys);
        char *name = NULL, *value = NULL;
        int app = 0, is_array = 0;
        if (expand_assign_ex(sh, w, &name, &value, &app, &is_array, &op.elems, &op.ekeys) != 0) {
            sv_free(&op.elems);
            sv_free(&op.ekeys);
            xfree(name);
            xfree(value);
            continue;
        }
        op.name = name;
        op.value = value;
        op.append = app;
        op.is_array = is_array;
        ops[nops++] = op;
    }

    strvec av;
    sv_init(&av);
    /* `local x=$1` and `export y=$v` are assignment words: POSIX suppresses
       field splitting and globbing for them.  Expand the command name first so
       we know whether the remaining words get that treatment. */
    int declaration = 0;
    int first_word = 1;
    word **decl_arr_words = NULL;
    size_t ndecl_arr = 0;
    int *decl_arr_ro = NULL;
    for (word *w = c->argv; w; w = w->next) {
        if (first_word) {
            expand_word(sh, w, &av);
            first_word = 0;
            if (av.count && (!strcmp(av.items[0], "local") || !strcmp(av.items[0], "export") ||
                             !strcmp(av.items[0], "declare") || !strcmp(av.items[0], "typeset") ||
                             !strcmp(av.items[0], "readonly")))
                declaration = 1;
        } else if (declaration && w->arr_lit && w->segs && w->segs->kind == SEG_LIT &&
                   w->segs->text) {
            /* `declare -a arr=(a b)` / `local -A m=([k]=v)`: declaration
               builtins need the attribute applied first, then perform the
               compound array assignment using the word's element metadata. */
            const char *st = astr_cstr(w->segs->text);
            const char *eq = strchr(st, '=');
            if (eq && eq != st) {
                char *nm = xstrndup(st, (size_t)(eq - st));
                if (valid_name(nm)) {
                    sv_push(&av, nm);
                    decl_arr_words = (word **)xrealloc(decl_arr_words,
                                                       (ndecl_arr + 1) * sizeof(word *));
                    decl_arr_ro = (int *)xrealloc(decl_arr_ro,
                                                  (ndecl_arr + 1) * sizeof(int));
                    decl_arr_ro[ndecl_arr] = var_is_readonly(&sh->vars, nm);
                    decl_arr_words[ndecl_arr++] = w;
                } else {
                    expand_word_nosplit(sh, w, &av);
                }
                xfree(nm);
            } else {
                expand_word_nosplit(sh, w, &av);
            }
        } else if (declaration) {
            expand_word_nosplit(sh, w, &av);
        } else {
            expand_word(sh, w, &av);
        }
    }
    alias_expand(sh, &av);

    /* `set -u` (or ${v:?}) may have aborted the expansion: the command must not
       run at all, otherwise `echo "[$nope]"` would print one empty argument. */
    if (sh->exit_requested || sh->return_flag) {
        sv_free(&av);
        status = sh->last_status;
        goto done;
    }

    opened_files of = of_new();
    ws_handle *saved_extra[16];
    memset(saved_extra, 0, sizeof(saved_extra));
    unsigned extra_mask = 0;
    char **argv = av.items;
    persist_extra = av.count > 0 && strcmp(argv[0], "exec") == 0 &&
                        !func_find(&sh->funcs, "exec");
    if (ws_io) io_flush(ws_io);
    HANDLE rin = in, rout = outh, rerr = errh;
    if (apply_redirects(sh, c->redirs, &rin, &rout, &rerr, &of, persist_extra,
                        saved_extra, &extra_mask) < 0) {
        extra_restore(sh, saved_extra, extra_mask);
        close_opened(&of);
        sv_free(&av);
        status = 1;
        goto done;
    }

    /* 重定向和参数展开都按旧环境完成，现在才把前缀赋值放进命令环境 */
    int assign_failed = 0;
    for (int k = 0; k < nops; k++) {
        if (!permanent) {
            /* nameref 的前缀赋值改的是目标变量，快照也要按解析后的目标名取 */
            char eff[VAR_NAME_MAX];
            const char *nm = ops[k].name;
            if (var_resolve_name(&sh->vars, ops[k].name, eff, sizeof eff) == 0) nm = eff;
            if (ops[k].is_array) arr_snap_take(sh, nm, &arr_snaps[nsnap++]);
            else saved_vars[nsaved++] = var_snapshot(&sh->vars, nm);
        }
        /* a prefix assignment belongs to the command's environment, so it
           has to be exported for that command and dropped afterwards */
        if (apply_assign_op(sh, &ops[k], permanent ? 0 : 1) < 0) {
            assign_failed = 1;
            break;
        }
    }
    if (assign_failed) {
        extra_restore(sh, saved_extra, extra_mask);
        close_opened(&of);
        sv_free(&av);
        status = 1;
        /* bash 非交互 shell 遇到只读/非法引用赋值错误会终止脚本 */
        if (!sh->interactive) {
            sh->exit_requested = 1;
            sh->exit_code = 1;
        }
        goto done;
    }

    if (av.count == 0) {
        extra_restore(sh, saved_extra, extra_mask);
        close_opened(&of);
        sv_free(&av);
        /* A bare `x=$(false)` takes the substitution's status; `x=$?` or a
           plain `x=1` is a successful assignment. */
        status = sh->cmdsub_seen ? sh->last_status : 0;
        goto done;
    }

    if (ws_io) io_flush(ws_io);

    /* `exec >file` / `exec 2>&1` / `exec <file` persist in the shell.  The
       handles are owned by sh->extra_fds[0..2]; rebind the outer ioset so the
       next command (and background jobs) sees them.  A local `{ ...; } >x`
       still wins because its run_list_io rebinds around the group. */
    if (persist_extra && ws_io) {
        HANDLE ni = extra_raw(sh, 0) ? extra_raw(sh, 0) : ws_io->in;
        HANDLE no = extra_raw(sh, 1) ? extra_raw(sh, 1) : ws_io->outh;
        HANDLE ne = extra_raw(sh, 2) ? extra_raw(sh, 2) : ws_io->errh;
        if (ni != ws_io->in || no != ws_io->outh || ne != ws_io->errh) {
            io_free(ws_io);
            io_bind(ws_io, ni, no, ne);
        }
    }

    ioset io;
    io_bind(&io, rin, rout, rerr);
    ioset *saved = ws_io;
    ws_io = &io;
    trace_cmd(sh, argv);

    /* a shell function shadows a builtin or an applet, exactly like bash */
    shell_func *fn = func_find(&sh->funcs, argv[0]);
    int bidx = builtin_lookup(argv[0]);
    int forwarded = 0;
    if (!fn && privileged_command(argv[0], (int)av.count, argv) && ws_forward_allowed()) {
        int code = 0;
        if (ws_elevate_forward((int)av.count, argv, &code)) {
            status = code;
            forwarded = 1;
        }
    }
    if (forwarded) {
        /* output already written by ws_elevate_forward to the bound io set */
    } else if (fn) {
        status = shell_call_function(sh, fn, (int)av.count, argv, rin, rout, rerr);
    } else if (bidx >= 0) {
        status = builtin_run(sh, (int)av.count, argv);
        if (status == 0 && ndecl_arr > 0 && (!strcmp(argv[0], "declare") ||
            !strcmp(argv[0], "typeset") || !strcmp(argv[0], "local") ||
            !strcmp(argv[0], "export") || !strcmp(argv[0], "readonly"))) {
            for (size_t dw = 0; dw < ndecl_arr; dw++) {
                assign_op aop;
                memset(&aop, 0, sizeof(aop));
                sv_init(&aop.elems);
                sv_init(&aop.ekeys);
                char *an = NULL, *avv = NULL;
                int app = 0, is_arr = 0;
                if (expand_assign_ex(sh, decl_arr_words[dw], &an, &avv, &app, &is_arr,
                                     &aop.elems, &aop.ekeys) == 0) {
                    aop.name = an;
                    aop.value = avv;
                    aop.append = app;
                    aop.is_array = is_arr;
                    /* declare -ar arr=(x y): the value is applied before the
                       new readonly attribute takes effect; if it was already
                       readonly beforehand the assignment must still fail. */
                    int was_ro = dw < ndecl_arr && decl_arr_ro[dw];
                    int now_ro = an ? var_is_readonly(&sh->vars, an) : 0;
                    if (!was_ro && now_ro && an) var_set_readonly_flag(&sh->vars, an, 0);
                    if (apply_assign_op(sh, &aop, 0) < 0) status = 1;
                    if (!was_ro && now_ro && an) var_set_readonly_flag(&sh->vars, an, 1);
                } else {
                    status = 1;
                }
                assign_op_free(&aop);
            }
        }
    } else if (applet_lookup(argv[0])) {
        const applet_def *def = applet_lookup(argv[0]);
        int common = common_option(def->name, (int)av.count, argv);
        status = common >= 0 ? common : def->fn((int)av.count, argv);
    } else {
        status = spawn_external(sh, argv, rin, rout, rerr, 1, NULL, NULL);
        if (status == 127) errf("winshell: %s: command not found\n", argv[0]);
    }
    io_flush(&io);
    ws_io = saved;
    io_free(&io);
    extra_restore(sh, saved_extra, extra_mask);
    close_opened(&of);
    sv_free(&av);

done:
    if (decl_arr_words) xfree(decl_arr_words);
    if (decl_arr_ro) xfree(decl_arr_ro);
    for (int k = nsnap - 1; k >= 0; k--) arr_snap_restore(sh, &arr_snaps[k]);
    if (arr_snaps) xfree(arr_snaps);
    for (int k = 0; k < nsaved; k++) {
        var_restore(&sh->vars, saved_vars[k]);
        arc_release(saved_vars[k]);
    }
    if (saved_vars) xfree(saved_vars);
    for (int k = 0; k < nops; k++) assign_op_free(&ops[k]);
    if (ops) xfree(ops);
    /* `exec > >(tee ...)` keeps the client handle in sh->extra_fds, so the
       process-substitution worker must stay alive after this simple command.
       It is unregistered and joined by procsub_cleanup_all at shell exit. */
    if (!persist_extra) procsub_cleanup_to(sh, ps_mark);
    return status;
}

typedef struct {
    shell *sh;
    cmd *c;
    HANDLE in, out, err;
    int status;
    job *job;          /* borrowed: background job this segment belongs to */
    job_thread *job_th; /* owned registration in job->threads, NULL if none */
} segctx;

static DWORD WINAPI seg_thread(LPVOID param) {
    segctx *s = (segctx *)param;
    ioset io;
    io_bind(&io, s->in, s->out, s->err);
    ioset *saved = ws_io;
    shell *saved_shell = g_shell;
    ws_io = &io;
    g_shell = s->sh;
    ws_set_current_job(s->job);
    s->status = exec_command(s->sh, s->c, s->in, s->out, s->err);
    io_flush(&io);
    ws_set_current_job(NULL);
    ws_io = saved;
    g_shell = saved_shell;
    io_free(&io);
    if (s->in) CloseHandle(s->in);
    if (s->out) CloseHandle(s->out);
    if (s->err) CloseHandle(s->err);
    return 0;
}

static int run_subshell(shell *sh, cmdlist *sub);
/* 子 shell 的状态复制。命令替换也要用它，所以不再是文件内私有。 */
shell *shell_clone(shell *src);
static void shell_clone_free(shell *sh);

/* 执行一条管道。每段一个线程，段间用匿名管道连接；父线程负责创建、
 * 传递句柄、等待全部结束并按“最后一个非零退出码”返回（pipefail 选项
 * 打开时取最右非零）。
 * 关键细节：父进程必须关闭自己持有的每一端，否则读者永远等不到 EOF；
 * 任一段异常退出时要取消其余段，避免上游一直被读而下游已死。
 */
static int exec_pipeline(shell *sh, pipeline *pl) {
    int n = (int)arcarr_count(pl->cmds);
    if (n == 1) {
        cmd *c = (cmd *)arcarr_get(pl->cmds, 0);
        return exec_command(sh, c, ws_io->in, ws_io->outh, ws_io->errh);
    }

    HANDLE *pipes = (HANDLE *)xcalloc((size_t)(n - 1) * 2, sizeof(HANDLE));
    for (int i = 0; i < n - 1; i++) {
        SECURITY_ATTRIBUTES sa;
        memset(&sa, 0, sizeof(sa));
        sa.nLength = sizeof(sa);
        sa.bInheritHandle = TRUE;
        HANDLE rd = NULL, wr = NULL;
        if (!CreatePipe(&rd, &wr, &sa, 0)) {
            errf("winshell: cannot create pipe\n");
            for (int k = 0; k < i; k++) {
                CloseHandle(pipes[k * 2]);
                CloseHandle(pipes[k * 2 + 1]);
            }
            xfree(pipes);
            return 1;
        }
        SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
        SetHandleInformation(wr, HANDLE_FLAG_INHERIT, 0);
        pipes[i * 2] = rd;
        pipes[i * 2 + 1] = wr;
    }

    segctx *ctx = (segctx *)xcalloc((size_t)n, sizeof(segctx));
    HANDLE *threads = (HANDLE *)xcalloc((size_t)n, sizeof(HANDLE));
    job *owner_job = ws_current_job();
    for (int i = 0; i < n; i++) {
        HANDLE sin = (i == 0) ? ws_io->in : pipes[(i - 1) * 2];
        HANDLE sout = (i == n - 1) ? ws_io->outh : pipes[i * 2 + 1];
        HANDLE serr = ws_io->errh;
        ctx[i].sh = shell_clone(sh);
        ctx[i].c = (cmd *)arcarr_get(pl->cmds, (size_t)i);
        ctx[i].in = dup_any(sin);
        ctx[i].out = dup_any(sout);
        ctx[i].err = dup_any(serr);
        ctx[i].status = 0;
        ctx[i].job = owner_job;
        ctx[i].job_th = NULL;
        /* If this pipeline belongs to a background job, start suspended so
           the segment is registered before it can execute anything; attach
           resumes it (unless the job is already stopped). */
        DWORD cflags = owner_job ? CREATE_SUSPENDED : 0;
        threads[i] = CreateThread(NULL, 0, seg_thread, &ctx[i], cflags, NULL);
        if (!threads[i]) {
            errf("winshell: cannot create thread\n");
            ctx[i].status = 1;
            /* seg_thread() did not run, so the duplicated handles it would
               have closed must be released here instead of leaking. */
            if (ctx[i].in) CloseHandle(ctx[i].in);
            if (ctx[i].out) CloseHandle(ctx[i].out);
            if (ctx[i].err) CloseHandle(ctx[i].err);
            ctx[i].in = ctx[i].out = ctx[i].err = NULL;
            if (ctx[i].sh) {
                shell_clone_free(ctx[i].sh);
                ctx[i].sh = NULL;
            }
        } else if (owner_job) {
            ctx[i].job_th = job_thread_attach(owner_job, threads[i]);
            /* attach resumes the thread when the job is running; on duplicate
               failure it also resumed it, so there is no extra ResumeThread */
        }
    }
    for (int i = 0; i < n - 1; i++) {
        CloseHandle(pipes[i * 2]);
        CloseHandle(pipes[i * 2 + 1]);
    }
    xfree(pipes);

    for (int i = 0; i < n; i++) {
        if (threads[i]) {
            WaitForSingleObject(threads[i], INFINITE);
            CloseHandle(threads[i]);
        }
        if (ctx[i].job_th) {
            job_thread_detach(ctx[i].job_th);
            ctx[i].job_th = NULL;
        }
        if (ctx[i].sh) shell_clone_free(ctx[i].sh);
    }
    int status = ctx[n - 1].status;
    cmd *negc = (cmd *)arcarr_get(pl->cmds, 0);
    if (negc && negc->negate) status = (status == 0) ? 1 : 0;
    if (sh->pipefail) {
        for (int i = n - 1; i >= 0; i--)
            if (ctx[i].status != 0) {
                status = ctx[i].status;
                break;
            }
    }
    xfree(ctx);
    xfree(threads);
    return status;
}

/* `( list )`: run on a private copy of the shell, then drop it, so nothing the
   subshell does (variables, exit status, options) leaks back into the parent */
static int run_subshell(shell *sh, cmdlist *sub) {
    shell *child = shell_clone(sh);
    char *cwd = ws_getcwd();
    shell *saved_shell = g_shell;
    /* A subshell gets its own ioset.  Without this, `( exec 1>f; echo hi )`
       rebinds the parent's ws_io (and closes the parent's saved fd), so the
       redirection leaks out of the parentheses. */
    ioset io;
    ioset *saved_io = ws_io;
    io_bind(&io, saved_io ? saved_io->in : NULL,
            saved_io ? saved_io->outh : NULL,
            saved_io ? saved_io->errh : NULL);
    g_shell = child;
    ws_io = &io;
    int status = exec_cmdlist(child, sub);
    io_flush(&io);
    ws_io = saved_io;
    g_shell = saved_shell;
    if (cwd) {
        ws_chdir(cwd);
        xfree(cwd);
    }
    io_free(&io);
    shell_clone_free(child);
    return status;
}

/* ------------------------------------------------------ compound commands */

/* `sh -c script`: run the text on a private copy of the shell, so nothing it
   assigns leaks back into the caller — the same isolation a forked shell gives. */
int shell_run_string(shell *parent, const char *text, int argc, char **argv) {
    shell *child = shell_clone(parent);
    astrvec_clear(child->args); /* the clone inherited the caller's positional args */
    for (int i = 1; i < argc; i++) astrvec_push(child->args, argv[i]);
    if (argc > 0 && argv[0]) {
        arc_release(child->script_name);
        child->script_name = astr_new(argv[0]);
    }
    shell *saved_shell = g_shell;
    char *saved_cwd = ws_getcwd();
    ioset io;
    ioset *saved_io = ws_io;
    io_bind(&io, saved_io ? saved_io->in : NULL,
            saved_io ? saved_io->outh : NULL,
            saved_io ? saved_io->errh : NULL);
    g_shell = child;
    ws_io = &io;
    int status = shell_exec_line(child, text);
    io_flush(&io);
    ws_io = saved_io;
    g_shell = saved_shell;
    if (saved_cwd) {
        ws_chdir(saved_cwd);
        xfree(saved_cwd);
    }
    io_free(&io);
    shell_clone_free(child);
    return status;
}

/* Run a list with the given handles, binding a fresh ioset only when they differ
   from the current ones so a nested `{ ...; } > f` never disturbs outer buffers. */
static int run_list_io(shell *sh, cmdlist *list, HANDLE in, HANDLE outh, HANDLE errh) {
    if (!list) return 0;
    if (!ws_io || (in == ws_io->in && outh == ws_io->outh && errh == ws_io->errh))
        return exec_cmdlist(sh, list);
    ioset io;
    ioset *saved = ws_io;
    io_flush(saved);
    io_bind(&io, in, outh, errh);
    ws_io = &io;
    int status = exec_cmdlist(sh, list);
    io_flush(&io);
    ws_io = saved;
    io_free(&io);
    return status;
}

static int run_subshell_io(shell *sh, cmdlist *sub, HANDLE in, HANDLE outh, HANDLE errh) {
    if (!ws_io || (in == ws_io->in && outh == ws_io->outh && errh == ws_io->errh))
        return run_subshell(sh, sub);
    ioset io;
    ioset *saved = ws_io;
    io_flush(saved);
    io_bind(&io, in, outh, errh);
    ws_io = &io;
    int status = run_subshell(sh, sub);
    io_flush(&io);
    ws_io = saved;
    io_free(&io);
    return status;
}

static int run_if(shell *sh, cmd *c, HANDLE in, HANDLE outh, HANDLE errh) {
    sh->errexit_suppress++;
    int cs = run_list_io(sh, c->cond, in, outh, errh);
    sh->errexit_suppress--;
    if (sh->exit_requested || sh->return_flag) return cs;
    if (cs == 0) return run_list_io(sh, c->sub, in, outh, errh);
    if (c->alt) return run_list_io(sh, c->alt, in, outh, errh);
    return 0;
}

/* break/continue bookkeeping shared by both loop forms; returns 1 when the loop
   must stop iterating */
static int loop_check(shell *sh, int *status, int *skip) {
    *skip = 0;
    if (sh->exit_requested || sh->return_flag) return 1;
    if (sh->break_count > 0) {
        sh->break_count--;
        return 1;
    }
    if (sh->continue_count > 0) {
        sh->continue_count--;
        /* `continue N` with N>1 targets an enclosing loop: this loop must stop
           iterating so the remaining count unwinds at the outer level. */
        if (sh->continue_count > 0) return 1;
        *skip = 1;
    }
    (void)status;
    return 0;
}

/* while/until 的实现：每轮重新执行条件命令，条件为真（until 为假）时
 * 执行循环体；break/continue 通过 shell 状态里的标志传递，层数由
 * break n 递减。循环体在同一个 shell 上下文里跑，因此变量修改对后续
 * 轮次可见——这与 bash 一致，也是 for 与 $( ) 的重要区别。
 */
static int run_loop(shell *sh, cmd *c, HANDLE in, HANDLE outh, HANDLE errh) {
    int status = 0;
    sh->loop_depth++;
    for (;;) {
        sh->errexit_suppress++;
        int cs = run_list_io(sh, c->cond, in, outh, errh);
        sh->errexit_suppress--;
        int go = (c->kind == CK_WHILE) ? (cs == 0) : (cs != 0);
        if (sh->exit_requested || sh->return_flag) break;
        if (!go) break;
        status = sh->last_status = run_list_io(sh, c->sub, in, outh, errh);
        int skip = 0;
        if (loop_check(sh, &status, &skip)) break;
    }
    sh->loop_depth--;
    return status;
}

/* (( init; cond; incr )) header of a C-style for: the header is evaluated like
   bash does — the condition decides termination, and an empty condition is true */
static int run_for_arith(shell *sh, cmd *c, HANDLE in, HANDLE outh, HANDLE errh) {
    long long v = 0;
    const char *init = astr_cstr(c->for_init);
    const char *cond = astr_cstr(c->for_cond);
    const char *incr = astr_cstr(c->for_incr);
    if (c->for_init && *init && arith_eval(sh, init, &v) != 0) {
        errf("winshell: %s: arithmetic syntax error\n", init);
        return 2;
    }
    int status = 0;
    sh->loop_depth++;
    for (;;) {
        int go = 1;
        if (c->for_cond && *cond) {
            if (arith_eval(sh, cond, &v) != 0) {
                errf("winshell: %s: arithmetic syntax error\n", cond);
                status = 2;
                break;
            }
            go = (v != 0);
        }
        if (!go) break;
        status = sh->last_status = run_list_io(sh, c->sub, in, outh, errh);
        int skip = 0;
        if (loop_check(sh, &status, &skip)) break;
        if (c->for_incr && *incr && arith_eval(sh, incr, &v) != 0) {
            errf("winshell: %s: arithmetic syntax error\n", incr);
            status = 2;
            break;
        }
    }
    sh->loop_depth--;
    return status;
}

static int run_for(shell *sh, cmd *c, HANDLE in, HANDLE outh, HANDLE errh) {
    if (c->for_init) return run_for_arith(sh, c, in, outh, errh);
    strvec items;
    sv_init(&items);
    if (c->for_words) {
        for (word *w = c->for_words; w; w = w->next) expand_word(sh, w, &items);
    } else {
        for (size_t i = 0; i < astrvec_count(sh->args); i++)
            sv_push(&items, astrvec_get(sh->args, i));
    }
    int status = 0;
    sh->loop_depth++;
    for (size_t i = 0; i < items.count; i++) {
        int rc = shell_var_assign(sh, astr_cstr(c->for_var), items.items[i], 0, 0);
        if (rc < 0) {
            errf("winshell: %s: %s\n", astr_cstr(c->for_var), var_error_reason(rc));
            status = 1;
            if (rc == VAR_ERR_ARITH && !sh->interactive) {
                sh->exit_requested = 1;
                sh->exit_code = 1;
            }
            break;
        }
        status = sh->last_status = run_list_io(sh, c->sub, in, outh, errh);
        int skip = 0;
        if (loop_check(sh, &status, &skip)) break;
    }
    sh->loop_depth--;
    sv_free(&items);
    return status;
}

/* case 的实现：对主题词做展开（不切分），然后按顺序尝试每个分支的
 * 模式；模式支持 | 分隔多个，匹配用 pat_match（不是正则）。
 * 命中后执行该分支直到 ;;，;& 表示继续执行下一个分支的语句，
 * ;;& 表示继续测试后面的模式。没有命中时执行 *) 分支（若有）。
 */
static int run_case(shell *sh, cmd *c, HANDLE in, HANDLE outh, HANDLE errh) {
    char *subj = c->case_word ? expand_word_single(sh, c->case_word) : xstrdup("");
    int status = 0;
    int execute_next = 0; /* set by `;&`: the next arm runs regardless of pattern */
    for (case_item *ci = c->items; ci; ci = ci->next) {
        int run = execute_next;
        if (!run) {
            for (word *p = ci->pats; p && !run; p = p->next) {
                char *pat = expand_word_single(sh, p);
                if (sh_pat_match(pat, subj)) run = 1;
                xfree(pat);
            }
        }
        if (!run) continue;
        status = run_list_io(sh, ci->body, in, outh, errh);
        if (ci->term == 0) break;      /* ;;  — done with the whole case */
        execute_next = (ci->term == 1); /* ;&  — fall into the next body
                                           ;;& — keep testing the next patterns */
    }
    xfree(subj);
    return status;
}

static int exec_compound(shell *sh, cmd *c, HANDLE in, HANDLE outh, HANDLE errh) {
    procsub *ps_mark = sh->procsubs;
    opened_files of = of_new();
    ws_handle *saved_extra[16];
    memset(saved_extra, 0, sizeof(saved_extra));
    unsigned extra_mask = 0;
    HANDLE rin = in, rout = outh, rerr = errh;
    if (apply_redirects(sh, c->redirs, &rin, &rout, &rerr, &of, 0, saved_extra,
                        &extra_mask) < 0) {
        extra_restore(sh, saved_extra, extra_mask);
        close_opened(&of);
        procsub_cleanup_to(sh, ps_mark);
        return 1;
    }
    int status = 0;
    switch (c->kind) {
    case CK_SUBSHELL:
        status = run_subshell_io(sh, c->sub, rin, rout, rerr);
        break;
    case CK_GROUP:
        status = run_list_io(sh, c->sub, rin, rout, rerr);
        break;
    case CK_IF:
        status = run_if(sh, c, rin, rout, rerr);
        break;
    case CK_WHILE:
    case CK_UNTIL:
        status = run_loop(sh, c, rin, rout, rerr);
        break;
    case CK_FOR:
        status = run_for(sh, c, rin, rout, rerr);
        break;
    case CK_CASE:
        status = run_case(sh, c, rin, rout, rerr);
        break;
    case CK_ARITH: {
        long long v = 0;
        const char *atext = astr_cstr(c->arith);
        int ae = arith_eval(sh, atext, &v);
        if (ae != 0) {
            if (ae == -2) {
                status = 1; /* 变量只读/非法引用：错误信息已由算术赋值打印 */
            } else {
                errf("winshell: ((: %s: syntax error in expression\n", atext);
                status = 2;
            }
        } else {
            status = v ? 0 : 1;
        }
        break;
    }
    case CK_COND:
        status = cond_eval(sh, astr_cstr(c->cond_expr));
        break;
    case CK_FUNCDEF:
        if (c->sub) func_set(&sh->funcs, astr_cstr(c->fn_name),
                             (cmdlist *)arc_retain_as(cmdlist, c->sub));
        status = 0;
        break;
    default:
        status = 0;
        break;
    }
    extra_restore(sh, saved_extra, extra_mask);
    close_opened(&of);
    procsub_cleanup_to(sh, ps_mark);
    return status;
}

static int exec_command(shell *sh, cmd *c, HANDLE in, HANDLE outh, HANDLE errh) {
    if (!c) return 0;
    if (c->kind != CK_SIMPLE) return exec_compound(sh, c, in, outh, errh);
    int status = cmd_run_simple(sh, c, in, outh, errh, NULL);
    if (c->negate) status = (status == 0) ? 1 : 0;
    return status;
}

typedef struct {
    wref *owner_shell; /* weak: the parent shell must not be kept alive by a job */
    pipeline *pl;      /* strong: the AST slice this job runs */
    cmdlist *owner;    /* strong: keeps the surrounding list alive until the end */
    ws_handle *in, *out, *err;
    arc_flag *cancel;  /* shared with the job; `kill` flips it */
    job *job;          /* strong: the job record this thread reports into */
} bgctx;

/* A background job runs with its own copy of the shell state, exactly like a
   subshell in bash: variable writes inside `cmd &` never touch the parent, and
   two threads never share one variable table. */
shell *shell_clone(shell *src) {
    shell *sh = shell_new(0); /* already carries an empty, initialised state */
    sh->pid = src->pid;
    sh->interactive = 0;
    sh->trace = src->trace;
    sh->last_status = src->last_status;
    sh->last_bg_pid = src->last_bg_pid;
    sh->errexit = src->errexit;
    sh->errexit_suppress = src->errexit_suppress;
    sh->nounset = src->nounset;
    sh->noexec = src->noexec;
    sh->pipefail = src->pipefail;
    /* 高位描述符在子 shell 里同样可见（bash 里 `exec 3>&1; ... | ...` 也成立） */
    for (int i = 0; i < 16; i++)
        if (src->extra_fds[i])
            sh->extra_fds[i] = wh_own(dup_any(wh_raw(src->extra_fds[i])));
    for (size_t i = 0; i < src->vars.count; i++) {
        var *v = src->vars.items[i];
        var_copy_entry(&sh->vars, astr_cstr(v->name),
                       v->value ? astr_cstr(v->value) : NULL, v->value != NULL,
                       v->exported, v->readonly, v->nameref,
                       v->integer, v->lower, v->upper, v->trace,
                       v->array, v->array_init);
    }
    for (size_t i = 0; i < src->aliases.count; i++) {
        var *v = src->aliases.items[i];
        var_set(&sh->aliases, astr_cstr(v->name), v->value ? astr_cstr(v->value) : "");
    }
    /* functions are inherited by subshells and command substitutions */
    for (size_t i = 0; i < src->funcs.count; i++) {
        shell_func *f = src->funcs.items[i];
        func_set(&sh->funcs, astr_cstr(f->name), (cmdlist *)arc_retain_as(cmdlist, f->body));
    }
    for (size_t i = 0; i < astrvec_count(src->args); i++)
        astrvec_push(sh->args, astrvec_get(src->args, i));
    for (size_t i = 0; i < astrvec_count(src->history); i++)
        astrvec_push(sh->history, astrvec_get(src->history, i));
    if (src->script_name) sh->script_name = astr_new(astr_cstr(src->script_name));
    if (src->cancel) sh->cancel = arc_retain_as(arc_flag, src->cancel);
    sh->comps = compspec_dup_all(src->comps);
    sh->comp_active = 0;
    sh->comp_active_opts = 0;
    sh->comp_result_opts = 0;
    hash_dup_from(sh, src);
    return sh;
}

static void shell_clone_free(shell *sh) { shell_free(sh); /* drops the clone's own reference */ }

/* Background jobs are threads inside this process, so shutdown must not walk
   the object graph while one of them is still mutating it. The counter and the
   event let wmain wait for the last thread before it collects cycles. */
static volatile LONG g_bg_active;
static HANDLE g_bg_event;
static INIT_ONCE g_bg_once = INIT_ONCE_STATIC_INIT;

static BOOL CALLBACK bg_event_once(PINIT_ONCE once, PVOID param, PVOID *ctx) {
    (void)once;
    (void)param;
    (void)ctx;
    g_bg_event = CreateEventW(NULL, TRUE, FALSE, NULL);
    return TRUE;
}

static void bg_enter(void) {
    InitOnceExecuteOnce(&g_bg_once, bg_event_once, NULL, NULL);
    if (g_bg_event) ResetEvent(g_bg_event);
    InterlockedIncrement(&g_bg_active);
}

static void bg_leave(void) {
    if (InterlockedDecrement(&g_bg_active) == 0 && g_bg_event) SetEvent(g_bg_event);
}

/* 1 = no background thread is running any more, 0 = still busy after `ms` */
int ws_wait_background(DWORD ms) {
    if (InterlockedCompareExchange(&g_bg_active, 0, 0) == 0) return 1;
    InitOnceExecuteOnce(&g_bg_once, bg_event_once, NULL, NULL);
    if (!g_bg_event) return 0;
    if (WaitForSingleObject(g_bg_event, ms) != WAIT_OBJECT_0) return 0;
    return InterlockedCompareExchange(&g_bg_active, 0, 0) == 0;
}

/* A job thread that had to be terminated never runs its epilogue, so the
   shutdown gate has to be told explicitly; its AST is lost either way (that is
   what `kill -9` means) but the counter must not stay stuck. */
void ws_bg_abandoned(void) { bg_leave(); }

static DWORD WINAPI bg_thread(LPVOID param) {
    bgctx *b = (bgctx *)param;
    int job_status = 0;
    /* upgrade the weak parent ref: NULL means the shell is already gone, in
       which case the job is simply dropped instead of touching freed state */
    shell *parent = (shell *)arc_weak_lock(b->owner_shell);
    if (parent) {
        ioset io;
        io_bind(&io, wh_raw(b->in), wh_raw(b->out), wh_raw(b->err));
        ws_io = &io;
        shell *child = shell_clone(parent);
        shell *saved_shell = g_shell;
        arc_release(child->cancel);
        child->cancel = arc_retain_as(arc_flag, b->cancel);
        g_shell = child;
        ws_set_current_job(b->job);
        job_status = exec_pipeline(child, b->pl);
        ws_set_current_job(NULL);
        io_flush(&io);
        io_free(&io);
        ws_io = NULL;
        g_shell = saved_shell;
        shell_clone_free(child);
        arc_release(parent);
    }
    /* Publish the real exit status before dropping our job reference: `wait`
       must be able to return it, and `jobs` must not report a failed command
       as a success.  The shell's own chain reference keeps the job (and its
       cancel flag) alive until it is reaped. */
    if (b->job) {
        /* Only one side may own the teardown.  `kill -9` claims it through the
           same exchange; if it got there first, leave the context alone instead
           of freeing the pipeline/AST a second time. */
        PVOID owner = InterlockedExchangePointer((PVOID volatile *)&b->job->thread_ctx, NULL);
        if (!owner) return 0;
        InterlockedExchange((volatile LONG *)&b->job->status, job_status);
        InterlockedExchange((volatile LONG *)&b->job->done, 1);
        arc_release(b->job);
        b->job = NULL;
    }
    pipeline_free(b->pl);
    cmdlist_free(b->owner);
    arc_weak_drop(b->owner_shell);
    wh_release(b->in);
    wh_release(b->out);
    wh_release(b->err);
    arc_release(b->cancel);
    xfree(b);
    bg_leave();
    return 0;
}

/* The worker was killed with TerminateThread(), so its epilogue never ran.
   The shell still owns the job, but the bgctx holds a strong job reference plus
   the retained AST and duplicated handles.  Claim the context before freeing
   it; a normal worker clears thread_ctx first, so the two paths never both run. */
void ws_bg_abandon_job(job *j) {
    if (!j) return;
    /* TerminateThread() is asynchronous.  Wait for the worker to actually stop
       before touching the context it may still be unwinding.  If it finished
       normally in the meantime it has already cleared thread_ctx, so the
       exchange below returns NULL and this path becomes a no-op. */
    if (j->proc) WaitForSingleObject(wh_raw(j->proc), INFINITE);
    bgctx *b = (bgctx *)InterlockedExchangePointer((PVOID volatile *)&j->thread_ctx, NULL);
    if (!b) return;
    if (b->job) {
        b->job = NULL;
        arc_release(j); /* drop the worker's reference; the job chain keeps j alive */
    }
    pipeline_free(b->pl);
    cmdlist_free(b->owner);
    arc_weak_drop(b->owner_shell);
    wh_release(b->in);
    wh_release(b->out);
    wh_release(b->err);
    arc_release(b->cancel);
    xfree(b);
}

int exec_cmdlist(shell *sh, cmdlist *l) {
    if (!l) return 0;
    int status = sh->last_status;
    for (andor *a = l->first; a; a = a->next) {
        if (a->conj == CONJ_AND && status != 0) continue;
        if (a->conj == CONJ_OR && status == 0) continue;
        if (a->background) {
            if (ws_io) io_flush(ws_io);
            cmdlist_retain(l);
            bgctx *b = XNEW(bgctx);
            b->owner_shell = arc_weak((hnd)sh);
            b->pl = arc_retain_as(pipeline, a->pl);
            b->owner = l;
            b->in = wh_own(dup_any(ws_io->in));
            b->out = wh_own(dup_any(ws_io->outh));
            b->err = wh_own(dup_any(ws_io->errh));
            b->cancel = aflag_new(0);
            /* The job record is created first so the thread can publish its
               status even if it finishes before CreateThread() returns. */
            job *j = job_add(sh, 0, NULL, "background job");
            j->is_thread = 1;
            HANDLE jo = CreateJobObjectW(NULL, NULL);
            if (jo) j->job_obj = wh_own(jo);
            j->cancel = arc_retain_as(arc_flag, b->cancel);
            j->thread_ctx = b;
            b->job = arc_retain_as(job, j);
            bg_enter(); /* counted before the thread exists, so shutdown cannot miss it */
            HANDLE th = CreateThread(NULL, 0, bg_thread, b, 0, NULL);
            if (!th) {
                bg_leave();
                /* Release the thread's reference and unlink the chain
                   reference; the destructor then frees the cancel flag. */
                b->job = NULL;
                j->thread_ctx = NULL;
                arc_release(j);
                job_unlink(sh, j);
                pipeline_free(b->pl);
                cmdlist_free(l);
                arc_weak_drop(b->owner_shell);
                wh_release(b->in);
                wh_release(b->out);
                wh_release(b->err);
                arc_release(b->cancel);
                xfree(b);
                status = 1;
                continue;
            }
            j->pid = GetThreadId(th);
            j->proc = wh_own(th); /* the job owns the thread handle now */
            sh->last_bg_pid = (int)j->pid;
            status = 0;
            sh->last_status = 0;
            continue;
        }
        status = exec_pipeline(sh, a->pl);
        sh->last_status = status;
        if (sh->exit_requested) break;
        /* `break`/`continue`/`return` abandon the rest of the current list and
           unwind to the construct that owns them */
        if (sh->break_count || sh->continue_count || sh->return_flag) break;
        /* set -e 只管没有被 && / || 检验过的失败：`a && b` 里的 a 失败不算致命 */
        int tested = a->next && (a->next->conj == CONJ_AND || a->next->conj == CONJ_OR);
        if (sh->errexit && status != 0 && !tested && sh->errexit_suppress == 0) {
            sh->exit_requested = 1;
            sh->exit_code = status;
            break;
        }
    }
    return status;
}

int shell_exec_line(shell *sh, const char *line) {
    /* a Ctrl+C pressed at the prompt belongs to no command: drop the flag so it
       cannot make the next `yes`/`cat` exit immediately */
    ws_interrupt_clear();
    char *err = NULL;
    token *t = lex_line(line, &err);
    if (!t) {
        errf("winshell: %s\n", err ? err : "syntax error");
        if (err) xfree(err);
        sh->last_status = 2;
        sh->parse_error = 1;
        return 2;
    }
    cmdlist *l = parse_list(t, &err);
    token_free(t);
    if (err) {
        errf("winshell: %s\n", err);
        xfree(err);
        cmdlist_free(l);
        sh->last_status = 2;
        sh->parse_error = 1;
        return 2;
    }
    sh->parse_error = 0;
    int status = exec_cmdlist(sh, l);
    cmdlist_free(l);
    sh->last_status = status;
    return status;
}

int shell_eval_string(shell *sh, const char *text) { return shell_exec_line(sh, text); }

/* ------------------------------------------------------------ job table */

/* a job's destructor owns only what is not itself a handle: the process handle
   and the command line; the AST it runs is released by the job's own owner */
static void job_dtor(hnd self) {
    job *j = (job *)self;
    wh_release(j->proc);       /* closes the owned thread/process handle */
    wh_release(j->job_obj);    /* closes the Job Object (does not kill live children) */
    job_thread *t = j->threads;
    while (t) {
        job_thread *next = t->next;
        wh_release(t->h);
        xfree(t);
        t = next;
    }
    j->threads = NULL;
    arc_release(j->cmdline);
    if (j->owner) arc_weak_drop(j->owner);
    arc_release(j->cancel);
}

static void job_scan(hnd self, arc_visit_fn visit, void *ctx) {
    job *j = (job *)self;
    if (j->next) visit((hnd)j->next, ctx); /* owner is weak: deliberately not an edge */
}

job *job_add(shell *sh, DWORD pid, HANDLE proc, const char *cmdline) {
    job *j = arc_new_obj(job, ARC_T_JOB);
    arc_hooks((hnd)j, job_dtor, job_scan);
    InitializeSRWLock(&j->lock);
    j->owner = arc_weak((hnd)sh); /* child -> parent stays weak */
    j->pid = pid;
    j->proc = proc ? wh_own(proc) : NULL;
    j->cmdline = astr_new(cmdline ? cmdline : "");
    j->id = 1;
    for (job *p = sh->jobs; p; p = p->next)
        if (p->id >= j->id) j->id = p->id + 1;
    if (!sh->jobs) sh->jobs = j;
    else {
        job *tail = sh->jobs;
        while (tail->next) tail = tail->next;
        tail->next = j;
    }
    return j;
}

void job_reap(shell *sh, int block_all) {
    for (job *j = sh->jobs; j; j = j->next) {
        if (j->done || !j->proc) continue;
        HANDLE ph = wh_raw(j->proc);
        if (!ph) continue;
        DWORD w = WaitForSingleObject(ph, block_all ? INFINITE : 0);
        if (w == WAIT_OBJECT_0) {
            if (!j->is_thread) {
                DWORD code = 0;
                GetExitCodeProcess(ph, &code);
                j->status = (int)code;
            }
            j->done = 1;
        }
    }
}

void job_list(shell *sh) {
    job_reap(sh, 0);
    int any = 0;
    for (job *j = sh->jobs; j; j = j->next) {
        any = 1;
        const char *state = j->done ? "Done" : (j->stopped ? "Stopped" : "Running");
        outf("[%d]  %s  %s\n", j->id, state, astr_cstr(j->cmdline));
    }
    if (!any) out("jobs: no current jobs\n");
    /* bash forgets a job once it has been reported as finished */
    job *j = sh->jobs;
    while (j) {
        job *next = j->next;
        if (j->done) job_unlink(sh, j); /* unlink first: the destructor closes the handle */
        j = next;
    }
}

/* Current job is the newest one; `%-` is the one before it.  Percentage
   specs mirror bash: %n / %% / %+ / %- (plain + and - are accepted too). */
job *job_find(shell *sh, const char *spec) {
    if (!sh || !sh->jobs) return NULL;
    job *cur = sh->jobs;
    job *prev = NULL;
    while (cur->next) {
        prev = cur;
        cur = cur->next;
    }
    if (!spec || !*spec || strcmp(spec, "%") == 0 || strcmp(spec, "%%") == 0 ||
        strcmp(spec, "%+") == 0 || strcmp(spec, "+") == 0)
        return cur;
    if (strcmp(spec, "%-") == 0 || strcmp(spec, "-") == 0) return prev;
    const char *num = spec[0] == '%' ? spec + 1 : spec;
    char *endp = NULL;
    errno = 0;
    long id = strtol(num, &endp, 10);
    if (errno || endp == num || !endp || *endp || id <= 0 || id > 0x7FFFFFFF)
        return NULL;
    for (job *j = sh->jobs; j; j = j->next)
        if (j->id == (int)id) return j;
    return NULL;
}

int job_is_stopped(job *j) { return j && j->stopped != 0; }

void job_terminate_children(job *j, UINT code) {
    if (j && j->job_obj) {
        HANDLE h = wh_raw(j->job_obj);
        if (h) TerminateJobObject(h, code);
    }
}

void job_interrupt(job *j) {
    if (!j) return;
    if (j->cancel) aflag_set(j->cancel, 1);
    if (j->proc) {
        HANDLE ph = wh_raw(j->proc);
        if (ph) CancelSynchronousIo(ph);
    }
    AcquireSRWLockExclusive(&j->lock);
    for (job_thread *t = j->threads; t; t = t->next) {
        if (!t->h) continue;
        HANDLE th = wh_raw(t->h);
        if (th) CancelSynchronousIo(th);
    }
    ReleaseSRWLockExclusive(&j->lock);
}

/* Suspend or resume every execution unit of a job.  For a stop we freeze the
   child process tree first and then suspend each thread; for a resume we thaw
   the tree and release the threads.  The whole transition is serialized with
   pipeline segment creation through job->lock, so a thread created while the
   job is stopped stays parked until it is resumed. */
int job_set_stopped(job *j, int stop) {
    if (!j) return -1;
    AcquireSRWLockExclusive(&j->lock);
    if (stop) {
        if (j->stopped) {
            ReleaseSRWLockExclusive(&j->lock);
            return 0;
        }
        if (j->done) {
            ReleaseSRWLockExclusive(&j->lock);
            return -1;
        }
        HANDLE jobh = j->job_obj ? wh_raw(j->job_obj) : NULL;
        int froze = ws_job_freeze(jobh, 1);
        if (j->is_thread) {
            HANDLE th = j->proc ? wh_raw(j->proc) : NULL;
            if (th && SuspendThread(th) == (DWORD)-1) {
                if (froze) ws_job_freeze(jobh, 0);
                ReleaseSRWLockExclusive(&j->lock);
                return -1;
            }
            if (!th && !froze) {
                ReleaseSRWLockExclusive(&j->lock);
                return -1;
            }
        } else if (!froze) {
            ReleaseSRWLockExclusive(&j->lock);
            return -1;
        }
        for (job_thread *t = j->threads; t; t = t->next) {
            if (t->suspended || !t->h) continue;
            HANDLE th = wh_raw(t->h);
            if (th && SuspendThread(th) != (DWORD)-1) t->suspended = 1;
        }
        InterlockedExchange(&j->stopped, 1);
        ReleaseSRWLockExclusive(&j->lock);
        return 0;
    }
    if (!j->stopped) {
        ReleaseSRWLockExclusive(&j->lock);
        return 0;
    }
    if (j->job_obj) ws_job_freeze(wh_raw(j->job_obj), 0);
    for (job_thread *t = j->threads; t; t = t->next) {
        if (!t->suspended || !t->h) continue;
        ResumeThread(wh_raw(t->h));
        t->suspended = 0;
    }
    if (j->is_thread && j->proc) {
        HANDLE th = wh_raw(j->proc);
        if (th) ResumeThread(th);
    }
    InterlockedExchange(&j->stopped, 0);
    ReleaseSRWLockExclusive(&j->lock);
    return 0;
}

void job_unlink(shell *sh, job *j) {
    if (!sh || !j) return;
    job **link = &sh->jobs;
    while (*link) {
        if (*link == j) {
            job *next = j->next;
            /* The `next` field is a strong ARC edge.  Replacing the slot's
               pointer with `next` transfers that edge to the slot, so retain
               before releasing j; otherwise unlinking the head would drop the
               only reference to the following job and leave a dangling chain. */
            if (next) arc_retain(next);
            *link = next;
            arc_release(j);
            return;
        }
        link = &(*link)->next;
    }
}

/* The weak back edge is what makes this safe: a job whose shell is already gone
   resolves to NULL instead of handing back a dangling pointer. */
shell *job_owner(job *j) { return j ? (shell *)arc_weak_lock(j->owner) : NULL; }

int job_wait_id(shell *sh, int id, int *status) {
    for (job *j = sh->jobs; j; j = j->next) {
        /* `$!` and `fg %n` use different identifiers: `$!` is the thread id,
           while the job table is numbered from 1.  Accept either, otherwise
           `wait $!` silently reports success for a failed background job. */
        if (j->id != id && (int)j->pid != id) continue;
        shell *own = job_owner(j);
        if (own != sh) { /* not this shell's job: leave it alone */
            arc_release(own);
            continue;
        }
        arc_release(own);
        if (j->proc) {
            HANDLE ph = wh_raw(j->proc);
            if (ph) {
                WaitForSingleObject(ph, INFINITE);
                if (!j->is_thread) {
                    DWORD code = 0;
                    GetExitCodeProcess(ph, &code);
                    j->status = (int)code;
                }
            }
            j->done = 1;
        }
        int result = j->status;
        job_unlink(sh, j); /* wait reaps the job: a later `jobs` must not show it */
        if (status) *status = result;
        return 0;
    }
    return -1;
}
