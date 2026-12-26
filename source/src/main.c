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

WS_THREAD_LOCAL shell *g_shell = NULL;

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
    arc_release(sh->args);
    arc_release(sh->history);
    arc_release(sh->script_name);
    arc_release(sh->cancel);
    compspec_free_all(sh->comps);
    sh->comps = NULL;
    arc_release(sh->hash_path);
    sh->hash_path = NULL;
    /* hashes 链由 shell_scan 的强边释放，这里不重复 arc_release */
    /* `exec 3>file` 留下的高位描述符不属于任何作业，必须在这里关掉 */
    for (int i = 0; i < 16; i++) {
        if (sh->extra_fds[i]) {
            wh_release(sh->extra_fds[i]);
            sh->extra_fds[i] = NULL;
        }
    }
}

static void shell_scan(hnd self, arc_visit_fn visit, void *ctx) {
    shell *sh = (shell *)self;
    if (sh->jobs) visit((hnd)sh->jobs, ctx); /* strong: parent owns the job chain */
    if (sh->procsubs) visit((hnd)sh->procsubs, ctx); /* strong: scope-owned process substitutions */
    if (sh->hashes) visit((hnd)sh->hashes, ctx); /* strong: command path cache chain */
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
    sh->args = astrvec_new();
    sh->history = astrvec_new();
    sh->script_name = NULL;
    sh->cancel = NULL;
    sh->procsubs = NULL;
    sh->comps = NULL;
    sh->comp_active = 0;
    sh->comp_active_opts = 0;
    sh->comp_result_opts = 0;
    sh->hashes = NULL;
    sh->hash_path = NULL;
    memset(sh->extra_fds, 0, sizeof(sh->extra_fds));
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
        for (job *jb = sh->jobs; jb; jb = jb->next) {
            /* A stopped job cannot observe cancellation until it runs again. */
            if (jb->stopped) job_set_stopped(jb, 0);
            if (jb->cancel && !jb->done) aflag_set(jb->cancel, 1);
            /* External children do not watch the cooperative flag; terminate
               the job's process group so shell exit does not wait 10 seconds
               and then leak the shell structure. */
            if (!jb->done) job_terminate_children(jb, 1);
        }
        if (!ws_wait_background(10000)) {
            /* Freeing the job chain now would pull cancel flags and ASTs out
               from under live threads.  At process shutdown a deliberate leak
               is far safer than a use-after-free; the OS reclaims everything. */
            err_literal("winshell: 后台任务未在 10 秒内结束，跳过 shell 释放\n");
            return;
        }
    }
    /* Process-substitution workers own cloned shells and may still be blocked
       in ConnectNamedPipe or running the inner command.  Close persistent
       `exec > >(...)` client handles first so their consumers observe EOF,
       then stop and join all workers before the ARC graph is released;
       otherwise worker threads would read freed handles after shell teardown. */
    for (int i = 0; i < 16; i++) {
        if (sh->extra_fds[i]) {
            wh_release(sh->extra_fds[i]);
            sh->extra_fds[i] = NULL;
        }
    }
    procsub_cleanup_all(sh);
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

/* ---- 交互式行编辑器：TAB 补全 + 基本行内编辑 -------------------------- */

/* 取一个 UTF-8 码点的字节长度（非法字节按 1 处理）。 */
static size_t u8_char_len(const char *s, size_t len, size_t pos) {
    if (pos >= len) return 0;
    unsigned char c = (unsigned char)s[pos];
    size_t n = 1;
    if (c >= 0xF0) n = 4;
    else if (c >= 0xE0) n = 3;
    else if (c >= 0xC0) n = 2;
    if (pos + n > len) n = 1;
    return n;
}

static size_t u8_prev_pos(const char *s, size_t len, size_t pos) {
    if (pos == 0) return 0;
    pos--;
    while (pos > 0 && ((unsigned char)s[pos] & 0xC0) == 0x80) pos--;
    (void)len;
    return pos;
}

static size_t u8_next_pos(const char *s, size_t len, size_t pos) {
    if (pos >= len) return len;
    return pos + u8_char_len(s, len, pos);
}

/* 解码一个 UTF-8 码点，*pos 前移；返回 0 表示无效。 */
static unsigned u8_decode(const char *s, size_t len, size_t *pos) {
    if (*pos >= len) return 0;
    unsigned char c = (unsigned char)s[*pos];
    size_t n = u8_char_len(s, len, *pos);
    unsigned cp = 0;
    if (n == 1) cp = c;
    else if (n == 2) cp = ((unsigned)(c & 0x1F) << 6) | ((unsigned char)s[*pos + 1] & 0x3F);
    else if (n == 3)
        cp = ((unsigned)(c & 0x0F) << 12) |
             (((unsigned char)s[*pos + 1] & 0x3F) << 6) |
             ((unsigned char)s[*pos + 2] & 0x3F);
    else if (n == 4)
        cp = ((unsigned)(c & 0x07) << 18) |
             (((unsigned char)s[*pos + 1] & 0x3F) << 12) |
             (((unsigned char)s[*pos + 2] & 0x3F) << 6) |
             ((unsigned char)s[*pos + 3] & 0x3F);
    *pos += n;
    return cp;
}

/* 控制台列宽：CJK/全角/emoji 占两列，组合符占零列，其余一列。 */
static int u8_width(unsigned cp) {
    if (cp == 0) return 0;
    if (cp < 32 || (cp >= 0x7F && cp < 0xA0)) return 0;
    if ((cp >= 0x0300 && cp <= 0x036F) || (cp >= 0x1AB0 && cp <= 0x1AFF) ||
        (cp >= 0x1DC0 && cp <= 0x1DFF) || (cp >= 0xFE20 && cp <= 0xFE2F) ||
        (cp >= 0x200B && cp <= 0x200F) || (cp >= 0xFE00 && cp <= 0xFE0F))
        return 0;
    if ((cp >= 0x1100 && cp <= 0x115F) || (cp >= 0x2E80 && cp <= 0xA4CF) ||
        (cp >= 0xAC00 && cp <= 0xD7A3) || (cp >= 0xF900 && cp <= 0xFAFF) ||
        (cp >= 0xFE30 && cp <= 0xFE4F) || (cp >= 0xFF00 && cp <= 0xFF60) ||
        (cp >= 0xFFE0 && cp <= 0xFFE6) || (cp >= 0x1F300 && cp <= 0x1FAFF) ||
        (cp >= 0x20000 && cp <= 0x3FFFD))
        return 2;
    return 1;
}

static size_t u8_cols(const char *s, size_t len) {
    size_t cols = 0, pos = 0;
    while (pos < len) {
        unsigned cp = u8_decode(s, len, &pos);
        cols += (size_t)u8_width(cp);
    }
    return cols;
}

/* 把行缓冲的 [start,end) 替换为 ins；保持 NUL 结尾。 */
static void line_replace(strbuf *line, size_t start, size_t end, const char *ins, size_t inslen) {
    if (start > line->len) start = line->len;
    if (end > line->len) end = line->len;
    if (end < start) end = start;
    size_t newlen = line->len - (end - start) + inslen;
    sb_reserve(line, newlen + 1);
    char *base = line->data;
    memmove(base + start + inslen, base + end, line->len - end);
    if (inslen) memcpy(base + start, ins, inslen);
    line->len = newlen;
    base[newlen] = 0;
}

static void edit_write(const char *s, size_t n) {
    if (n) io_write(ws_io, 0, s, n);
}

/* 用 ANSI 清行后重绘“提示符 + 行内容”，再把光标移回 tail 列。 */
static void edit_render(const char *prompt, size_t plen, strbuf *line, size_t cursor) {
    strbuf out;
    sb_init(&out);
    sb_adds(&out, "\r\x1b[J");
    if (prompt && plen) sb_add(&out, prompt, plen);
    if (line->data && line->len) sb_add(&out, line->data, line->len);
    size_t tail = line->len > cursor ? u8_cols(line->data + cursor, line->len - cursor) : 0;
    if (tail) sb_printf(&out, "\x1b[%zuD", tail);
    edit_write(out.data ? out.data : "", out.len);
    io_flush(ws_io);
    sb_free(&out);
}

/* 多候选无法继续延长时：清掉当前输入行，换行列出候选，再重绘提示符与输入。 */
static void edit_list_matches(strvec *matches, const char *prompt, size_t plen,
                              strbuf *line, size_t cursor) {
    int width = 80;
    CONSOLE_SCREEN_BUFFER_INFO info;
    if (GetConsoleScreenBufferInfo(GetStdHandle(STD_OUTPUT_HANDLE), &info) &&
        info.dwSize.X > 8)
        width = info.dwSize.X - 1;
    strbuf out;
    sb_init(&out);
    sb_adds(&out, "\r\x1b[K\r\n");
    size_t col = 0;
    for (size_t i = 0; i < matches->count; i++) {
        const char *m = matches->items[i];
        size_t mw = u8_cols(m, strlen(m));
        if (col > 0 && col + mw + 1 > (size_t)width) {
            sb_adds(&out, "\r\n");
            col = 0;
        }
        sb_adds(&out, m);
        sb_addc(&out, ' ');
        col += mw + 1;
    }
    sb_adds(&out, "\r\n");
    edit_write(out.data ? out.data : "", out.len);
    io_flush(ws_io);
    sb_free(&out);
    edit_render(prompt, plen, line, cursor);
}

/* 把一个 UTF-16 码元（或代理对合成值）插入行缓冲的 cursor 处。 */
static void edit_insert_wchar(strbuf *line, size_t *cursor, const wchar_t *w, int wn) {
    char *u = w_to_u8_n(w, (size_t)wn);
    if (!u) return;
    size_t n = strlen(u);
    line_replace(line, *cursor, *cursor, u, n);
    *cursor += n;
    xfree(u);
}

static void edit_complete(shell *sh, strbuf *line, size_t *cursor,
                          const char *prompt, size_t plen, int *last_tab) {
    size_t ts = 0, te = 0;
    strbuf repl;
    strvec matches;
    sb_init(&repl);
    sv_init(&matches);
    int append_space = 0, extended = 0;
    int n = shell_complete_token(sh, line->data ? line->data : "", *cursor, &ts, &te,
                                 &repl, &matches, &append_space, &extended);
    if (n <= 0) {
        edit_write("\a", 1);
        io_flush(ws_io);
        *last_tab = 0;
    } else if (n == 1) {
        line_replace(line, ts, te, repl.data ? repl.data : "", repl.len);
        *cursor = ts + repl.len;
        if (append_space && *cursor == line->len) {
            line_replace(line, *cursor, *cursor, " ", 1);
            (*cursor)++;
        }
        edit_render(prompt, plen, line, *cursor);
        *last_tab = 0;
    } else if (extended) {
        line_replace(line, ts, te, repl.data ? repl.data : "", repl.len);
        *cursor = ts + repl.len;
        edit_render(prompt, plen, line, *cursor);
        *last_tab = 1; /* 再按一次 TAB 立即列出候选 */
    } else if (*last_tab) {
        edit_list_matches(&matches, prompt, plen, line, *cursor);
        *last_tab = 0;
    } else {
        edit_write("\a", 1);
        io_flush(ws_io);
        *last_tab = 1;
    }
    sb_free(&repl);
    sv_free(&matches);
}

/* 非控制台或拿不到原始模式时的退路：走系统自带的熟行输入。 */
static int read_cooked_interactive_line(strbuf *line) {
    HANDLE h = GetStdHandle(STD_INPUT_HANDLE);
    wchar_t *wbuf = (wchar_t *)xmalloc(8192 * sizeof(wchar_t));
    DWORD n = 0;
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

/* 读一行交互输入：控制台用原始按键模式支持 TAB 补全、光标移动与退格；
 * 非控制台退回到 ReadConsoleW。返回 0 成功，-1 EOF，-2 Ctrl+C 取消当前行。
 * 行内容不含换行符；超长行按缓冲增长，不截断。
 */
static int read_interactive_line(shell *sh, strbuf *line, const char *prompt, size_t plen) {
    HANDLE hin = GetStdHandle(STD_INPUT_HANDLE);
    DWORD old_mode = 0;
    if (!GetConsoleMode(hin, &old_mode)) return read_cooked_interactive_line(line);
    DWORD raw = old_mode & ~(DWORD)(ENABLE_LINE_INPUT | ENABLE_ECHO_INPUT | ENABLE_PROCESSED_INPUT);
    if (!SetConsoleMode(hin, raw)) {
        /* 拿不到原始模式就退回普通读行，不让交互卡死 */
        return read_cooked_interactive_line(line);
    }

    size_t cursor = 0;
    int last_tab = 0;
    wchar_t pending_hi = 0;
    int result = 0;
    for (;;) {
        INPUT_RECORD rec;
        DWORD got = 0;
        if (!ReadConsoleInputW(hin, &rec, 1, &got) || got == 0) {
            result = -1;
            break;
        }
        if (rec.EventType != KEY_EVENT || !rec.Event.KeyEvent.bKeyDown) continue;
        KEY_EVENT_RECORD *k = &rec.Event.KeyEvent;
        WCHAR ch = k->uChar.UnicodeChar;
        WORD vk = k->wVirtualKeyCode;
        DWORD ctrl = k->dwControlKeyState;
        int has_ctrl = (ctrl & (LEFT_CTRL_PRESSED | RIGHT_CTRL_PRESSED)) != 0;
        int has_alt = (ctrl & (LEFT_ALT_PRESSED | RIGHT_ALT_PRESSED)) != 0;

        if (has_ctrl && (vk == 'C' || ch == 3)) {
            pending_hi = 0;
            edit_write("^C\r\n", 4);
            io_flush(ws_io);
            line->len = 0;
            if (line->data) line->data[0] = 0;
            result = -2;
            break;
        }
        if (has_ctrl && (vk == 'D' || ch == 4)) {
            last_tab = 0;
            if (line->len == 0) {
                result = -1;
                break;
            }
            size_t nx = u8_next_pos(line->data, line->len, cursor);
            if (nx > cursor) {
                line_replace(line, cursor, nx, "", 0);
                edit_render(prompt, plen, line, cursor);
            }
            continue;
        }

        if (vk == VK_RETURN || ch == '\r' || ch == '\n') {
            edit_write("\r\n", 2);
            io_flush(ws_io);
            result = 0;
            break;
        }
        if (vk == VK_TAB || ch == '\t') {
            edit_complete(sh, line, &cursor, prompt, plen, &last_tab);
            pending_hi = 0;
            continue;
        }
        last_tab = 0;

        if (vk == VK_BACK || ch == 8 || ch == 127) {
            pending_hi = 0;
            if (cursor > 0) {
                size_t pv = u8_prev_pos(line->data, line->len, cursor);
                line_replace(line, pv, cursor, "", 0);
                cursor = pv;
                edit_render(prompt, plen, line, cursor);
            }
            continue;
        }
        if (vk == VK_DELETE) {
            pending_hi = 0;
            size_t nx = u8_next_pos(line->data, line->len, cursor);
            if (nx > cursor) {
                line_replace(line, cursor, nx, "", 0);
                edit_render(prompt, plen, line, cursor);
            }
            continue;
        }
        if (vk == VK_LEFT) {
            pending_hi = 0;
            if (cursor > 0) {
                cursor = u8_prev_pos(line->data, line->len, cursor);
                edit_render(prompt, plen, line, cursor);
            }
            continue;
        }
        if (vk == VK_RIGHT) {
            pending_hi = 0;
            if (cursor < line->len) {
                cursor = u8_next_pos(line->data, line->len, cursor);
                edit_render(prompt, plen, line, cursor);
            }
            continue;
        }
        if (vk == VK_HOME || (has_ctrl && (vk == 'A' || ch == 1))) {
            pending_hi = 0;
            if (cursor != 0) {
                cursor = 0;
                edit_render(prompt, plen, line, cursor);
            }
            continue;
        }
        if (vk == VK_END || (has_ctrl && (vk == 'E' || ch == 5))) {
            pending_hi = 0;
            if (cursor != line->len) {
                cursor = line->len;
                edit_render(prompt, plen, line, cursor);
            }
            continue;
        }
        if (has_ctrl && (vk == 'U' || ch == 21)) {
            pending_hi = 0;
            line_replace(line, 0, cursor, "", 0);
            cursor = 0;
            edit_render(prompt, plen, line, cursor);
            continue;
        }
        if (has_ctrl && (vk == 'K' || ch == 11)) {
            pending_hi = 0;
            line_replace(line, cursor, line->len, "", 0);
            edit_render(prompt, plen, line, cursor);
            continue;
        }
        if (has_ctrl && (vk == 'W' || ch == 23)) {
            pending_hi = 0;
            size_t p = cursor;
            while (p > 0 && line->data[p - 1] == ' ') p--;
            while (p > 0 && line->data[p - 1] != ' ') p--;
            line_replace(line, p, cursor, "", 0);
            cursor = p;
            edit_render(prompt, plen, line, cursor);
            continue;
        }
        if (has_ctrl && (vk == 'L' || ch == 12)) {
            pending_hi = 0;
            edit_write("\x1b[2J\x1b[H", 7);
            edit_render(prompt, plen, line, cursor);
            io_flush(ws_io);
            continue;
        }

        if (ch == 0 || ch < 32 || has_alt) continue;

        if (ch >= 0xD800 && ch <= 0xDBFF) {
            pending_hi = ch;
            continue;
        }
        if (ch >= 0xDC00 && ch <= 0xDFFF) {
            if (pending_hi) {
                wchar_t pair[2] = {pending_hi, ch};
                pending_hi = 0;
                edit_insert_wchar(line, &cursor, pair, 2);
                edit_render(prompt, plen, line, cursor);
            }
            continue;
        }
        if (pending_hi) {
            edit_insert_wchar(line, &cursor, &pending_hi, 1);
            pending_hi = 0;
        }
        edit_insert_wchar(line, &cursor, &ch, 1);
        edit_render(prompt, plen, line, cursor);
    }
    SetConsoleMode(hin, old_mode);
    return result;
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
        if (strcmp(a, "-c") == 0) {
            if (argi + 1 >= argc) {
                err_literal("winshell: -c: option requires an argument\n");
                shell_free(sh);
                return 2;
            }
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
        if (a[0] == '-' && a[1]) {
            char line[512];
            snprintf(line, sizeof(line),
                     "winshell: unknown option: %s\n"
                     "usage: winshell [-c command] [-i] [script [arguments]]\n",
                     a);
            err_literal(line);
            shell_free(sh);
            return 2;
        }
        script = a;
        argi++;
        break;
    }
    for (; argi < argc; argi++) astrvec_push(sh->args, argv[argi]);

    /* `-i` also applies to `-c` and to scripts, which is what makes alias
       expansion behave the way bash does */
    sh->interactive = interactive_flag;

    int status = 0;

    ioset io;
    io_init(&io);
    ws_io = &io;

    if (cmd) {
        sh->script_name = astr_new("-c");
        status = shell_exec_line(sh, cmd);
        if (sh->exit_requested) status = sh->exit_code;
    } else if (script) {
        sh->script_name = astr_new(script);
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
            out("type `help` for commands, `about` for info, `exit` to quit\n");
            shell_history_load(sh);
            for (;;) {
                strbuf prompt;
                sb_init(&prompt);
                make_prompt(sh, &prompt);
                io_write(ws_io, 0, prompt.data, prompt.len);
                io_flush(ws_io);

                strbuf line;
                sb_init(&line);
                int rc = read_interactive_line(sh, &line, prompt.data ? prompt.data : "", prompt.len);
                sb_free(&prompt);
                if (rc == -2) {
                    /* Ctrl+C 只放弃当前行，回到新提示符 */
                    sb_free(&line);
                    continue;
                }
                if (rc < 0) {
                    sb_free(&line);
                    out("\n");
                    io_flush(ws_io);
                    break;
                }
                /* 空行时 strbuf 的 data 还是 NULL；ws_trim 会就地写结尾 NUL，
                 * 不能把只读字符串字面量交给它，否则直接空回车会触发访问违例。 */
                char empty_line[1] = {0};
                char *trimmed = ws_trim(line.data ? line.data : empty_line);
                if (*trimmed) {
                    int dup = (astrvec_count(sh->history) > 0 &&
                               strcmp(astrvec_get(sh->history, astrvec_count(sh->history) - 1),
                                      trimmed) == 0);
                    if (!dup) astrvec_push(sh->history, trimmed);
                }
                status = shell_exec_line(sh, trimmed);
                sb_free(&line);
                if (sh->exit_requested) break;
                job_reap(sh, 0);
            }
            shell_history_save(sh);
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
            if (!getenv("WS_MEMCHECK")) ws_wputenv(L"WS_MEMCHECK", L"2");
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
