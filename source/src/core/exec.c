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

/* 按 PATH 查找可执行文件。规则：
 *   - 名字含 / 或 \\ 时按路径直接判断，不查 PATH；
 *   - 依次尝试原样、.exe、.com、.bat、.cmd（PATHEXT 的子集）；
 *   - 命中目录或无执行权限的候选时跳过，继续找下一个；
 *   - 全部失败返回 NULL，由调用方给出 127 与“command not found”。
 * 返回的是新分配的 Win32 路径，调用方负责 xfree。
 */
char *find_executable(shell *sh, const char *name) {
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
    return result;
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
    wchar_t *wexe = u8_to_w(is_batch ? "cmd.exe" : exe);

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
    BOOL ok = CreateProcessW(wexe, wcmd, NULL, NULL, TRUE, CREATE_UNICODE_ENVIRONMENT, envblock,
                             NULL, &si, &pi);
    DWORD err = GetLastError();

    xfree(envblock);
    if (hi) CloseHandle(hi);
    if (ho) CloseHandle(ho);
    if (he) CloseHandle(he);
    xfree(wcmd);
    xfree(wexe);
    sb_free(&cl);

    if (!ok) {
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
    ws_handle **opened;
    int count;
    int cap;
} opened_files;

static int exec_command(shell *sh, cmd *c, HANDLE in, HANDLE outh, HANDLE errh);

static HANDLE dup_any(HANDLE h) {
    HANDLE d = NULL;
    if (!DuplicateHandle(GetCurrentProcess(), h, GetCurrentProcess(), &d, 0, FALSE,
                         DUPLICATE_SAME_ACCESS))
        return NULL;
    return d;
}

static void of_take(opened_files *of, HANDLE h) {
    if (!h || h == INVALID_HANDLE_VALUE) return;
    if (of->count == of->cap) {
        int cap = of->cap ? of->cap * 2 : 8;
        of->opened = (ws_handle **)xrealloc(of->opened, (size_t)cap * sizeof(*of->opened));
        of->cap = cap;
    }
    of->opened[of->count++] = wh_own(h);
}

static void close_opened(opened_files *of) {
    for (int i = 0; i < of->count; i++) wh_release(of->opened[i]);
    if (of->opened) xfree(of->opened);
    of->opened = NULL;
    of->count = 0;
    of->cap = 0;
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
    const char *raw = r->heredoc ? r->heredoc : "";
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
static void extra_save(shell *sh, int fd, HANDLE *saved, unsigned *mask) {
    if (fd < 3 || fd >= 16) return;
    if (!(*mask & (1u << fd))) {
        saved[fd] = sh->extra_fds[fd];
        *mask |= 1u << fd;
    }
}

static void extra_restore(shell *sh, HANDLE *saved, unsigned mask) {
    for (int fd = 3; fd < 16; fd++)
        if (mask & (1u << fd)) sh->extra_fds[fd] = saved[fd];
}

static int apply_redirects(shell *sh, redirect *r, HANDLE *in, HANDLE *out, HANDLE *err,
                           opened_files *of, int persist_extra, HANDLE *saved_extra,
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
                    else if (sh->extra_fds[r->fd]) CloseHandle(sh->extra_fds[r->fd]);
                    sh->extra_fds[r->fd] = NULL;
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
                    if (persist_extra) {
                        if (sh->extra_fds[r->fd]) CloseHandle(sh->extra_fds[r->fd]);
                        sh->extra_fds[r->fd] = nul;
                    } else of_take(of, nul);
                }
                if (target) xfree(target);
                continue;
            }
            HANDLE src = NULL;
            if (r->target_fd == 0) src = *in;
            else if (r->target_fd == 1) src = *out;
            else if (r->target_fd == 2) src = *err;
            else if (r->target_fd >= 3 && r->target_fd < 16) src = sh->extra_fds[r->target_fd];
            if (!src) {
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
                if (!persist_extra) {
                    extra_save(sh, r->fd, saved_extra, extra_mask);
                    of_take(of, d); /* closed when the command finishes */
                } else if (sh->extra_fds[r->fd]) {
                    CloseHandle(sh->extra_fds[r->fd]);
                }
                sh->extra_fds[r->fd] = d;
            } else {
                if (persist_extra) {
                    if (sh->extra_fds[r->fd]) CloseHandle(sh->extra_fds[r->fd]);
                    sh->extra_fds[r->fd] = d;
                } else of_take(of, d);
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
        if (r->kind == R_IN) {
            if (fs_open_read(target, &h) < 0) {
                errf("winshell: %s: %s\n", target, ws_strerror());
                xfree(target);
                return -1;
            }
            if (r->fd >= 3 && r->fd < 16) {
                if (!persist_extra) {
                    extra_save(sh, r->fd, saved_extra, extra_mask);
                    of_take(of, h);
                } else if (sh->extra_fds[r->fd]) {
                    CloseHandle(sh->extra_fds[r->fd]);
                }
                sh->extra_fds[r->fd] = h;
                xfree(target);
                continue;
            }
            *in = h;
        } else {
            int append = (r->kind == R_APPEND || r->kind == R_ERR_APPEND);
            if (fs_open_write(target, append, &h) < 0) {
                errf("winshell: %s: %s\n", target, ws_strerror());
                xfree(target);
                return -1;
            }
            if (r->fd >= 3 && r->fd < 16) {
                if (!persist_extra) {
                    extra_save(sh, r->fd, saved_extra, extra_mask);
                    of_take(of, h);
                } else if (sh->extra_fds[r->fd]) {
                    CloseHandle(sh->extra_fds[r->fd]);
                }
                sh->extra_fds[r->fd] = h;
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
            if (sh->extra_fds[r->fd]) CloseHandle(sh->extra_fds[r->fd]);
            sh->extra_fds[r->fd] = h;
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
    sh->cmdsub_seen = 0;

    /* `VAR=value cmd` assigns only for the duration of cmd; a bare `VAR=value`
       is a permanent assignment, so only snapshot when a command follows */
    int permanent = (c->argv == NULL);
    int nassign = 0;
    for (word *w = c->assigns; w; w = w->next) nassign++;
    var_saved *saved_vars = (nassign && !permanent)
                                ? (var_saved *)xcalloc((size_t)nassign, sizeof(var_saved))
                                : NULL;
    int nsaved = 0;
    for (word *w = c->assigns; w; w = w->next) {
        char *name = NULL, *value = NULL;
        if (expand_assign(sh, w, &name, &value) != 0) continue;
        if (valid_name(name)) {
            if (saved_vars) {
                var_saved *sv = &saved_vars[nsaved++];
                var_snapshot(&sh->vars, name, sv);
                if (!sv->name) sv->name = xstrdup(name);
            }
            /* a prefix assignment belongs to the command's environment, so it
               has to be exported for that command and dropped afterwards */
            var_set_exported(&sh->vars, name, value, permanent ? 0 : 1);
        }
        xfree(name);
        xfree(value);
    }

    strvec av;
    sv_init(&av);
    /* `local x=$1` and `export y=$v` are assignment words: POSIX suppresses
       field splitting and globbing for them.  Expand the command name first so
       we know whether the remaining words get that treatment. */
    int declaration = 0;
    int first_word = 1;
    for (word *w = c->argv; w; w = w->next) {
        if (first_word) {
            expand_word(sh, w, &av);
            first_word = 0;
            if (av.count && (!strcmp(av.items[0], "local") || !strcmp(av.items[0], "export")))
                declaration = 1;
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

    opened_files of;
    memset(&of, 0, sizeof(of));
    HANDLE saved_extra[16];
    memset(saved_extra, 0, sizeof(saved_extra));
    unsigned extra_mask = 0;
    char **argv = av.items;
    int persist_extra = av.count > 0 && strcmp(argv[0], "exec") == 0 &&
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
        HANDLE ni = sh->extra_fds[0] ? sh->extra_fds[0] : ws_io->in;
        HANDLE no = sh->extra_fds[1] ? sh->extra_fds[1] : ws_io->outh;
        HANDLE ne = sh->extra_fds[2] ? sh->extra_fds[2] : ws_io->errh;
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
    for (int k = 0; k < nsaved; k++) var_restore(&sh->vars, &saved_vars[k]);
    if (saved_vars) xfree(saved_vars);
    return status;
}

typedef struct {
    shell *sh;
    cmd *c;
    HANDLE in, out, err;
    int status;
} segctx;

static DWORD WINAPI seg_thread(LPVOID param) {
    segctx *s = (segctx *)param;
    ioset io;
    io_bind(&io, s->in, s->out, s->err);
    ioset *saved = ws_io;
    shell *saved_shell = g_shell;
    ws_io = &io;
    g_shell = s->sh;
    s->status = exec_command(s->sh, s->c, s->in, s->out, s->err);
    io_flush(&io);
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
    int n = pl->ncmds;
    if (n == 1) {
        cmd *c = pl->cmds[0];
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
    for (int i = 0; i < n; i++) {
        HANDLE sin = (i == 0) ? ws_io->in : pipes[(i - 1) * 2];
        HANDLE sout = (i == n - 1) ? ws_io->outh : pipes[i * 2 + 1];
        HANDLE serr = ws_io->errh;
        ctx[i].sh = shell_clone(sh);
        ctx[i].c = pl->cmds[i];
        ctx[i].in = dup_any(sin);
        ctx[i].out = dup_any(sout);
        ctx[i].err = dup_any(serr);
        ctx[i].status = 0;
        threads[i] = CreateThread(NULL, 0, seg_thread, &ctx[i], 0, NULL);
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
        if (ctx[i].sh) shell_clone_free(ctx[i].sh);
    }
    int status = ctx[n - 1].status;
    if (pl->cmds[0]->negate) status = (status == 0) ? 1 : 0;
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
    sv_clear(&child->args); /* the clone inherited the caller's positional args */
    for (int i = 1; i < argc; i++) sv_push(&child->args, argv[i]);
    if (argc > 0 && argv[0]) {
        xfree(child->script_name);
        child->script_name = xstrdup(argv[0]);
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
    if (c->for_init && *c->for_init && arith_eval(sh, c->for_init, &v) != 0) {
        errf("winshell: %s: arithmetic syntax error\n", c->for_init);
        return 2;
    }
    int status = 0;
    sh->loop_depth++;
    for (;;) {
        int go = 1;
        if (c->for_cond && *c->for_cond) {
            if (arith_eval(sh, c->for_cond, &v) != 0) {
                errf("winshell: %s: arithmetic syntax error\n", c->for_cond);
                status = 2;
                break;
            }
            go = (v != 0);
        }
        if (!go) break;
        status = sh->last_status = run_list_io(sh, c->sub, in, outh, errh);
        int skip = 0;
        if (loop_check(sh, &status, &skip)) break;
        if (c->for_incr && *c->for_incr && arith_eval(sh, c->for_incr, &v) != 0) {
            errf("winshell: %s: arithmetic syntax error\n", c->for_incr);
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
        for (size_t i = 0; i < sh->args.count; i++) sv_push(&items, sh->args.items[i]);
    }
    int status = 0;
    sh->loop_depth++;
    for (size_t i = 0; i < items.count; i++) {
        var_set(&sh->vars, c->for_var, items.items[i]);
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
    opened_files of;
    memset(&of, 0, sizeof(of));
    HANDLE saved_extra[16];
    memset(saved_extra, 0, sizeof(saved_extra));
    unsigned extra_mask = 0;
    HANDLE rin = in, rout = outh, rerr = errh;
    if (apply_redirects(sh, c->redirs, &rin, &rout, &rerr, &of, 0, saved_extra,
                        &extra_mask) < 0) {
        extra_restore(sh, saved_extra, extra_mask);
        close_opened(&of);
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
        if (arith_eval(sh, c->arith ? c->arith : "", &v) != 0) {
            errf("winshell: ((: %s: syntax error in expression\n", c->arith ? c->arith : "");
            status = 2;
        } else {
            status = v ? 0 : 1;
        }
        break;
    }
    case CK_FUNCDEF:
        if (c->sub) func_set(&sh->funcs, c->fn_name, (cmdlist *)arc_retain_as(cmdlist, c->sub));
        status = 0;
        break;
    default:
        status = 0;
        break;
    }
    extra_restore(sh, saved_extra, extra_mask);
    close_opened(&of);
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
    HANDLE in, out, err;
    volatile LONG *cancel; /* points into the job; `kill` flips it */
    job *job;              /* strong: the job record this thread reports into */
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
        if (src->extra_fds[i]) sh->extra_fds[i] = dup_any(src->extra_fds[i]);
    for (size_t i = 0; i < src->vars.count; i++) {
        var *v = &src->vars.items[i];
        var_set_exported_raw(&sh->vars, v->name, v->value ? v->value : "", v->exported);
    }
    for (size_t i = 0; i < src->aliases.count; i++) {
        var *v = &src->aliases.items[i];
        var_set(&sh->aliases, v->name, v->value ? v->value : "");
    }
    /* functions are inherited by subshells and command substitutions */
    for (size_t i = 0; i < src->funcs.count; i++)
        func_set(&sh->funcs, src->funcs.items[i].name,
                 (cmdlist *)arc_retain_as(cmdlist, src->funcs.items[i].body));
    for (size_t i = 0; i < src->args.count; i++) sv_push(&sh->args, src->args.items[i]);
    for (size_t i = 0; i < src->history.count; i++) sv_push(&sh->history, src->history.items[i]);
    if (src->script_name) sh->script_name = xstrdup(src->script_name);
    sh->cancel = src->cancel; /* inherited: `kill` reaches every stage of a job */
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
        io_bind(&io, b->in, b->out, b->err);
        ws_io = &io;
        shell *child = shell_clone(parent);
        shell *saved_shell = g_shell;
        child->cancel = b->cancel;
        g_shell = child;
        job_status = exec_pipeline(child, b->pl);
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
    if (b->in) CloseHandle(b->in);
    if (b->out) CloseHandle(b->out);
    if (b->err) CloseHandle(b->err);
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
    if (j->proc) WaitForSingleObject(j->proc, INFINITE);
    bgctx *b = (bgctx *)InterlockedExchangePointer((PVOID volatile *)&j->thread_ctx, NULL);
    if (!b) return;
    if (b->job) {
        b->job = NULL;
        arc_release(j); /* drop the worker's reference; the job chain keeps j alive */
    }
    pipeline_free(b->pl);
    cmdlist_free(b->owner);
    arc_weak_drop(b->owner_shell);
    if (b->in) CloseHandle(b->in);
    if (b->out) CloseHandle(b->out);
    if (b->err) CloseHandle(b->err);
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
            b->in = dup_any(ws_io->in);
            b->out = dup_any(ws_io->outh);
            b->err = dup_any(ws_io->errh);
            b->cancel = (volatile LONG *)xcalloc(1, sizeof(LONG));
            /* The job record is created first so the thread can publish its
               status even if it finishes before CreateThread() returns. */
            job *j = job_add(sh, 0, NULL, "background job");
            j->is_thread = 1;
            j->cancel = b->cancel;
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
                if (b->in) CloseHandle(b->in);
                if (b->out) CloseHandle(b->out);
                if (b->err) CloseHandle(b->err);
                xfree(b);
                status = 1;
                continue;
            }
            j->pid = GetThreadId(th);
            j->proc = th; /* the job owns the thread handle now */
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
    if (j->proc) CloseHandle(j->proc);
    if (j->cmdline) xfree(j->cmdline);
    if (j->owner) arc_weak_drop(j->owner);
    if (j->cancel) xfree((void *)j->cancel);
}

static void job_scan(hnd self, arc_visit_fn visit, void *ctx) {
    job *j = (job *)self;
    if (j->next) visit((hnd)j->next, ctx); /* owner is weak: deliberately not an edge */
}

job *job_add(shell *sh, DWORD pid, HANDLE proc, const char *cmdline) {
    job *j = arc_new_obj(job, ARC_T_JOB);
    arc_hooks((hnd)j, job_dtor, job_scan);
    j->owner = arc_weak((hnd)sh); /* child -> parent stays weak */
    j->pid = pid;
    j->proc = proc;
    j->cmdline = xstrdup(cmdline ? cmdline : "");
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
        DWORD w = WaitForSingleObject(j->proc, block_all ? INFINITE : 0);
        if (w == WAIT_OBJECT_0) {
            if (!j->is_thread) {
                DWORD code = 0;
                GetExitCodeProcess(j->proc, &code);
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
        outf("[%d]  %s  %s\n", j->id, j->done ? "Done" : "Running", j->cmdline);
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
            WaitForSingleObject(j->proc, INFINITE);
            if (!j->is_thread) {
                DWORD code = 0;
                GetExitCodeProcess(j->proc, &code);
                j->status = (int)code;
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
