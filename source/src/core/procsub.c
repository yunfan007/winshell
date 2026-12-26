/* ============================================================================
 * procsub.c — 进程替换 <(list) 与 >(list) 的 Windows 实现
 *
 * Linux 的 bash 用 /dev/fd/N 暴露一个匿名管道；Windows 没有 /dev/fd。
 * 这里为每个进程替换创建一个单实例命名管道：
 *   <(list)  : 服务端是 OUTBOUND（内层命令写），消费方按路径只读打开；
 *   >(list)  : 服务端是 INBOUND（内层命令读），消费方按路径只写打开。
 * 路径形如 \\.\pipe\winshell-ps-<pid>-<seq>，由 fs_open_read/fs_open_write
 * 以 OPEN_EXISTING 打开。
 *
 * 生命周期：
 *   - 展开时只创建命名管道、克隆 shell 并启动等待线程；
 *   - 线程阻塞在 ConnectNamedPipe，直到消费方真正打开设备路径后才执行内层
 *     命令，因此 `echo <(sleep 10)` 这种只打印路径不打开的场景不会启动命令；
 *   - 命令/复合命令结束时由 procsub_cleanup_to 回收本次作用域创建的节点：
 *     未连接的直接取消 ConnectNamedPipe；已连接的等待内层命令结束，超时则
 *     置取消标志并终止该进程树（外部子进程通过 per-procsub Job Object）；
 *   - shell_free 在销毁 ARC 图之前调用 procsub_cleanup_all，保证所有工作
 *     线程退出后再做泄漏统计，避免对象图在运行中被释放。
 *
 * 所有跨线程句柄仍由 ws_handle / arc_flag 管理；工作线程持有 procsub 的强
 * 引用，析构时按扫描钩子释放子 shell、路径与命令文本。
 * ==========================================================================*/
#include "shell.h"

#ifndef PIPE_REJECT_REMOTE_CLIENTS
#define PIPE_REJECT_REMOTE_CLIENTS 0x00000008
#endif

enum {
    PS_CONNECTED = 1,
    PS_FINISHED = 2,
    PS_CANCELLED = 4,
    PS_CLIENT_OPENED = 8
};

struct procsub {
    arc_hdr h;
    struct procsub *next;
    struct procsub *active_next; /* global registry entry while alive */
    int is_out;
    int status;
    volatile LONG state;
    HANDLE pipe;        /* named-pipe server instance; closed by worker */
    HANDLE inherit_in;  /* duplicated parent stdio handles (worker closes) */
    HANDLE inherit_out;
    HANDLE inherit_err;
    ws_handle *thread;  /* owned thread handle */
    ws_handle *job_obj; /* owned Job Object grouping external children */
    arc_flag *cancel;   /* shared with the cloned shell's cancel flag */
    shell *child;       /* cloned shell; worker takes ownership before running */
    arc_str *path;      /* \\.\pipe\winshell-ps-... */
    arc_str *cmdtext;   /* inner command text */
};

static void procsub_scan(hnd self, arc_visit_fn visit, void *ctx) {
    procsub *p = (procsub *)self;
    if (p->next) visit((hnd)p->next, ctx);
    if (p->child) visit((hnd)p->child, ctx);
    if (p->cancel) visit((hnd)p->cancel, ctx);
    if (p->path) visit((hnd)p->path, ctx);
    if (p->cmdtext) visit((hnd)p->cmdtext, ctx);
}

static void procsub_dtor(hnd self) {
    procsub *p = (procsub *)self;
    if (p->pipe && p->pipe != INVALID_HANDLE_VALUE) CloseHandle(p->pipe);
    if (p->inherit_in) CloseHandle(p->inherit_in);
    if (p->inherit_out) CloseHandle(p->inherit_out);
    if (p->inherit_err) CloseHandle(p->inherit_err);
    wh_release(p->thread);
    wh_release(p->job_obj);
}

static HANDLE dup_parent_handle(HANDLE src) {
    if (!src || src == INVALID_HANDLE_VALUE) return NULL;
    HANDLE d = NULL;
    if (!DuplicateHandle(GetCurrentProcess(), src, GetCurrentProcess(), &d, 0, FALSE,
                         DUPLICATE_SAME_ACCESS))
        return NULL;
    return d;
}

/* Active pipes are registered so fs_open_* can mark them as consumed even if
 * the client closes before the worker returns from ConnectNamedPipe. */
static SRWLOCK g_active_lock = SRWLOCK_INIT;
static procsub *g_active_head = NULL;
static void procsub_register(procsub *ps) {
    AcquireSRWLockExclusive(&g_active_lock);
    ps->active_next = g_active_head;
    g_active_head = ps;
    ReleaseSRWLockExclusive(&g_active_lock);
}
static void procsub_unregister(procsub *ps) {
    AcquireSRWLockExclusive(&g_active_lock);
    procsub **pp = &g_active_head;
    while (*pp) {
        if (*pp == ps) {
            *pp = ps->active_next;
            ps->active_next = NULL;
            break;
        }
        pp = &(*pp)->active_next;
    }
    ReleaseSRWLockExclusive(&g_active_lock);
}
void procsub_note_client_opened(const char *path) {
    if (!path) return;
    AcquireSRWLockShared(&g_active_lock);
    for (procsub *p = g_active_head; p; p = p->active_next) {
        if (p->path && strcmp(astr_cstr(p->path), path) == 0) {
            InterlockedOr(&p->state, PS_CLIENT_OPENED);
            break;
        }
    }
    ReleaseSRWLockShared(&g_active_lock);
}

static DWORD WINAPI procsub_thread(LPVOID param) {
    procsub *ps = (procsub *)param;
    HANDLE pipe = ps->pipe;
    BOOL ok = FALSE;
    DWORD err = ERROR_OPERATION_ABORTED;
    /* A cancelled process substitution may be cleaned up before this thread
       gets scheduled; do not call ConnectNamedPipe in that case. */
    if (!(InterlockedCompareExchange(&ps->state, 0, 0) & PS_CANCELLED)) {
        ok = ConnectNamedPipe(pipe, NULL);
        err = GetLastError();
    }
    /* If a client opened, wrote and closed before the worker got scheduled,
       ConnectNamedPipe reports ERROR_NO_DATA rather than ERROR_PIPE_CONNECTED;
       the bytes are still buffered in the pipe and ReadFile will return them. */
    if (ok || err == ERROR_PIPE_CONNECTED || err == ERROR_NO_DATA) {
        LONG st = InterlockedOr(&ps->state, PS_CONNECTED);
        if (!(st & PS_CANCELLED)) {
            shell *child = ps->child;
            ps->child = NULL;
            if (child) {
                arc_release(child->cancel);
                child->cancel = arc_retain_as(arc_flag, ps->cancel);
                arc_release(child->script_name);
                child->script_name = astr_new("process substitution");

                HANDLE hin = ps->inherit_in;
                HANDLE hout = ps->inherit_out;
                HANDLE herr = ps->inherit_err;
                ps->inherit_in = ps->inherit_out = ps->inherit_err = NULL;
                HANDLE io_in, io_out;
                if (ps->is_out) {
                    if (hin) CloseHandle(hin);
                    hin = NULL;
                    io_in = pipe;
                    io_out = hout;
                } else {
                    if (hout) CloseHandle(hout);
                    hout = NULL;
                    io_in = hin;
                    io_out = pipe;
                }

                ioset io;
                io_bind(&io, io_in, io_out, herr);
                ioset *saved_io = ws_io;
                shell *saved_shell = g_shell;
                char *saved_cwd = ws_getcwd();
                ws_io = &io;
                g_shell = child;
                ws_set_ambient_job_object(ps->job_obj ? wh_raw(ps->job_obj) : NULL);
                ps->status = shell_exec_line(child, astr_cstr(ps->cmdtext));
                io_flush(&io);
                ws_set_ambient_job_object(NULL);
                ws_io = saved_io;
                g_shell = saved_shell;
                /* The process working directory is shared by all threads;
                   restore it like run_subshell/shell_run_string so `cd` inside
                   <(...) never leaks into the parent shell. */
                if (saved_cwd) {
                    ws_chdir(saved_cwd);
                    xfree(saved_cwd);
                }
                io_free(&io);

                if (hin) CloseHandle(hin);
                if (hout) CloseHandle(hout);
                if (herr) CloseHandle(herr);
                shell_free(child);
            }
        }
    }

    if (ps->pipe) {
        CloseHandle(ps->pipe);
        ps->pipe = NULL;
    }
    if (ps->inherit_in) {
        CloseHandle(ps->inherit_in);
        ps->inherit_in = NULL;
    }
    if (ps->inherit_out) {
        CloseHandle(ps->inherit_out);
        ps->inherit_out = NULL;
    }
    if (ps->inherit_err) {
        CloseHandle(ps->inherit_err);
        ps->inherit_err = NULL;
    }
    if (ps->child) {
        shell *child = ps->child;
        ps->child = NULL;
        shell_free(child);
    }
    InterlockedOr(&ps->state, PS_FINISHED);
    arc_release(ps); /* thread's strong reference */
    return 0;
}

const char *procsub_start(shell *sh, int is_out, const char *cmdtext) {
    if (!sh || !cmdtext) return NULL;
    static volatile LONG g_seq;
    procsub *ps = arc_new_obj(procsub, ARC_T_PROCSUB);
    arc_hooks((hnd)ps, procsub_dtor, procsub_scan);
    ps->is_out = is_out;
    ps->state = 0;
    ps->cmdtext = astr_new(cmdtext);
    ps->cancel = aflag_new(0);
    ps->child = shell_clone(sh);
    ps->job_obj = wh_own(CreateJobObjectW(NULL, NULL));

    HANDLE pin = ws_io && ws_io->in ? ws_io->in : GetStdHandle(STD_INPUT_HANDLE);
    HANDLE pout = ws_io && ws_io->outh ? ws_io->outh : GetStdHandle(STD_OUTPUT_HANDLE);
    HANDLE perr = ws_io && ws_io->errh ? ws_io->errh : GetStdHandle(STD_ERROR_HANDLE);
    ps->inherit_in = dup_parent_handle(pin);
    ps->inherit_out = dup_parent_handle(pout);
    ps->inherit_err = dup_parent_handle(perr);

    char name[128];
    DWORD pid = (DWORD)GetCurrentProcessId();
    HANDLE pipe = INVALID_HANDLE_VALUE;
    for (int attempt = 0; attempt < 32; attempt++) {
        LONG seq = InterlockedIncrement(&g_seq);
        snprintf(name, sizeof(name), "\\\\.\\pipe\\winshell-ps-%lu-%ld",
                 (unsigned long)pid, (long)seq);
        wchar_t *wname = u8_to_w(name);
        if (!wname) break;
        DWORD open_mode = (is_out ? PIPE_ACCESS_INBOUND : PIPE_ACCESS_OUTBOUND) |
                          FILE_FLAG_FIRST_PIPE_INSTANCE;
        pipe = CreateNamedPipeW(
            wname, open_mode,
            PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
            1, 65536, 65536, 0, NULL);
        DWORD err = GetLastError();
        xfree(wname);
        if (pipe != INVALID_HANDLE_VALUE) {
            ps->path = astr_new(name);
            break;
        }
        if (err != ERROR_ACCESS_DENIED && err != ERROR_PIPE_BUSY &&
            err != ERROR_FILE_EXISTS)
            break;
    }
    if (pipe == INVALID_HANDLE_VALUE || !ps->path) {
        if (pipe != INVALID_HANDLE_VALUE) CloseHandle(pipe);
        arc_release(ps);
        return NULL;
    }
    ps->pipe = pipe;
    procsub_register(ps);

    ps->next = sh->procsubs;
    sh->procsubs = ps;
    arc_retain(ps); /* worker reference */
    HANDLE th = CreateThread(NULL, 0, procsub_thread, ps, 0, NULL);
    if (!th) {
        sh->procsubs = ps->next;
        ps->next = NULL;
        procsub_unregister(ps);
        arc_release(ps); /* worker reference never handed over */
        arc_release(ps); /* list reference */
        return NULL;
    }
    ps->thread = wh_own(th);
    /* If the worker finished between CreateThread and wh_own, ps is still alive
       through the shell list reference, so this assignment is safe. */
    return astr_cstr(ps->path);
}

/* Close the connection state race with a not-yet-scheduled worker: a dummy
 * client that opens and closes before ConnectNamedPipe is called can leave the
 * pipe instance listening again, so a single wakeup is not enough.  Retry until
 * the worker observes PS_CANCELLED and exits (usually within a few ms). */
static void procsub_wake_dummy(procsub *ps) {
    if (!ps->path) return;
    wchar_t *wp = u8_to_w(astr_cstr(ps->path));
    if (!wp) return;
    DWORD access = ps->is_out ? GENERIC_WRITE : GENERIC_READ;
    HANDLE dummy = CreateFileW(wp, access, 0, NULL, OPEN_EXISTING, 0, NULL);
    if (dummy != INVALID_HANDLE_VALUE) CloseHandle(dummy);
    xfree(wp);
}

static void procsub_finish(procsub *ps) {
    if (!ps || !ps->thread) return;
    HANDLE th = wh_raw(ps->thread);
    if (!th) return;
    /* A client that came through fs_open_* sets PS_CLIENT_OPENED immediately;
 * an external consumer lets ConnectNamedPipe return and the worker sets
 * PS_CONNECTED.  Do NOT probe with GetNamedPipeClientProcessId: on a listening
 * pipe with no client it blocks until a client arrives. */
    LONG st = InterlockedCompareExchange(&ps->state, 0, 0);
    BOOL has_client = (st & (PS_CLIENT_OPENED | PS_CONNECTED)) != 0;
    if (!has_client) {
        InterlockedOr(&ps->state, PS_CANCELLED);
        procsub_unregister(ps);
        for (int spin = 0; spin < 100; spin++) {
            if (WaitForSingleObject(th, 0) == WAIT_OBJECT_0) return;
            procsub_wake_dummy(ps);
            CancelSynchronousIo(th);
            if (WaitForSingleObject(th, 10) == WAIT_OBJECT_0) return;
        }
    } else {
        procsub_unregister(ps);
    }
    if (WaitForSingleObject(th, 5000) == WAIT_TIMEOUT) {
        aflag_set(ps->cancel, 1);
        if (ps->job_obj) TerminateJobObject(wh_raw(ps->job_obj), 1);
        WaitForSingleObject(th, INFINITE);
    }
}

void procsub_cleanup_to(shell *sh, procsub *mark) {
    if (!sh) return;
    while (sh->procsubs && sh->procsubs != mark) {
        procsub *ps = sh->procsubs;
        sh->procsubs = ps->next;
        ps->next = NULL;
        procsub_finish(ps);
        arc_release(ps);
    }
}

void procsub_cleanup_all(shell *sh) {
    procsub_cleanup_to(sh, NULL);
}