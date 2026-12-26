/* ============================================================================
 * complete.c — 交互式 TAB 补全的候选生成与最长公共前缀计算
 *
 * 只负责“给定行文本和光标，返回当前 token 的替换文本与候选列表”，
 * 不直接碰控制台；按键读取、改写行缓冲与重绘由 main.c 的行编辑器完成。
 *
 * 支持的补全类别：
 *   - 命令位置的命令名：别名、关键字、函数、内建、applet、PATH 可执行文件；
 *   - 变量：$NAME 与 ${NAME}；
 *   - 路径：当前目录/相对/绝对/MSYS 风格/~/ 家目录，目录补全自动加 /；
 *   - 命令位置的带 / token 退化为路径补全；sudo/command/env 等后的首个参数
 *     继续按命令补全。
 *
 * 候选统一按不区分大小写的字典序排序并去重；多候选时 repl 是它们的最长
 * 公共前缀（LCP），唯一候选时 repl 是完整结果。所有内存由调用方通过
 * strbuf/strvec 的生命周期管理。
 * ==========================================================================*/
#include "shell.h"
#include <ctype.h>

static int comp_is_sep(char c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '|' || c == '&' ||
           c == ';' || c == '(' || c == ')' || c == '<' || c == '>';
}

/* 与 bash/readline 类似：替换内容按“未加引号”处理时转义 shell 元字符；
 * 双引号内只需转义 \ " $ `；单引号内把 ' 写成 '\''。 */
static void comp_escape_into(strbuf *b, const char *s, char quote) {
    for (const char *p = s; *p; p++) {
        unsigned char c = (unsigned char)*p;
        if (quote == '"') {
            if (c == '"' || c == '\\' || c == '$' || c == '`') sb_addc(b, '\\');
            sb_addc(b, (char)c);
        } else if (quote == '\'') {
            if (c == '\'') sb_adds(b, "'\\''");
            else sb_addc(b, (char)c);
        } else {
            if (c == ' ' || c == '\t' || c == '\n' || c == '\\' || c == '"' ||
                c == '\'' || c == '$' || c == '`' || c == '&' || c == '|' ||
                c == ';' || c == '<' || c == '>' || c == '(' || c == ')' ||
                c == '{' || c == '}' || c == '[' || c == ']' || c == '*' ||
                c == '?' || c == '!' || c == '#' || c == '~')
                sb_addc(b, '\\');
            sb_addc(b, (char)c);
        }
    }
}

/* -o fullquote：未加引号时比默认转义更彻底，连 + = , @ : ~ 等非字母数字
 * 也加反斜杠（路径分隔符 /、. _ - 与 UTF-8 高位字节保持原样，避免破坏路径
 * 和中文文件名）。显式引号内仍交给普通引号规则，保证语法不被破坏。 */
static void comp_escape_full_into(strbuf *b, const char *s, char quote) {
    if (quote) {
        comp_escape_into(b, s, quote);
        return;
    }
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        unsigned char c = *p;
        int plain = (c >= 0x80) || isalnum(c) || c == '/' || c == '.' ||
                    c == '_' || c == '-';
        if (!plain) sb_addc(b, '\\');
        sb_addc(b, (char)c);
    }
}

/* 候选是否指向已存在目录；用于 -o filenames 给目录补尾随 '/'。 */
static int comp_candidate_is_dir(const char *path) {
    if (!path || !*path) return 0;
    wchar_t *wp = path_to_win(path);
    if (!wp) return 0;
    DWORD attr = GetFileAttributesW(wp);
    xfree(wp);
    return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) != 0;
}

/* 去掉一层反斜杠转义（只用于匹配；输出仍保留用户已输入的前缀）。 */
static char *comp_unescape(const char *s, size_t n, char quote) {
    if (quote == '\'') return xstrndup(s, n);
    strbuf b;
    sb_init(&b);
    for (size_t i = 0; i < n; i++) {
        if (s[i] == '\\' && i + 1 < n) {
            i++;
            sb_addc(&b, s[i]);
        } else {
            sb_addc(&b, s[i]);
        }
    }
    return sb_steal(&b);
}

static int comp_ci_prefix(const char *s, const char *prefix) {
    return ws_strncasecmp(s, prefix, strlen(prefix)) == 0;
}

static int comp_cmp(const void *pa, const void *pb) {
    const char *a = *(const char *const *)pa;
    const char *b = *(const char *const *)pb;
    int r = ws_strcasecmp(a, b);
    if (r != 0) return r;
    return strcmp(a, b);
}

static void comp_dedup(strvec *v) {
    if (v->count < 2) return;
    qsort(v->items, v->count, sizeof(char *), comp_cmp);
    size_t w = 1;
    for (size_t i = 1; i < v->count; i++) {
        if (strcmp(v->items[i], v->items[w - 1]) == 0) {
            xfree(v->items[i]);
        } else {
            v->items[w++] = v->items[i];
        }
    }
    v->count = w;
}

/* 保留生成顺序的去重（complete -o nosort）。 */
static void comp_dedup_keep(strvec *v) {
    size_t w = 0;
    for (size_t i = 0; i < v->count; i++) {
        int seen = 0;
        for (size_t j = 0; j < w; j++) {
            if (strcmp(v->items[j], v->items[i]) == 0) {
                seen = 1;
                break;
            }
        }
        if (seen) xfree(v->items[i]);
        else v->items[w++] = v->items[i];
    }
    v->count = w;
}

/* 把 name 加入命令候选（PATH 枚举用；.exe/.com/.bat/.cmd 去掉扩展名）。 */
static void comp_add_command_name(strvec *v, const char *name) {
    static const char *const exts[] = {".exe", ".com", ".bat", ".cmd", NULL};
    const char *dot = strrchr(name, '.');
    if (dot && dot != name) {
        for (int i = 0; exts[i]; i++) {
            if (ws_strcasecmp(dot, exts[i]) == 0) {
                char *base = xstrndup(name, (size_t)(dot - name));
                if (*base) sv_push_own(v, base);
                else xfree(base);
                return;
            }
        }
        /* PATH 目录里还有大量 .dll/.json 等文件，它们不是可执行命令 */
        return;
    }
    sv_push(v, name);
}

static const char *const g_comp_keywords[] = {
    "if", "then", "else", "elif", "fi", "case", "esac", "for", "select", "while", "until",
    "do", "done", "in", "function", "time", "!", "{", "}", "[[", "]]", NULL};

/* 枚举 PATH 里的可执行文件，去掉 .exe/.com/.bat/.cmd 扩展名后加入 out。 */
static void comp_gather_path_commands(shell *sh, strvec *out) {
    const char *path = var_get(&sh->vars, "PATH");
    if (!path || !*path) return;
    char *copy = xstrdup(path);
    char *save = NULL;
    for (char *dir = ws_strtok(copy, ";", &save); dir; dir = ws_strtok(NULL, ";", &save)) {
        while (*dir == ' ' || *dir == '\t') dir++;
        size_t dl = strlen(dir);
        while (dl > 0 && (dir[dl - 1] == ' ' || dir[dl - 1] == '\t' || dir[dl - 1] == '"'))
            dir[--dl] = 0;
        if (!*dir) continue;
        wchar_t *wdir = path_to_win(dir);
        if (!wdir) continue;
        size_t wl = wcslen(wdir);
        wchar_t *pat = (wchar_t *)xmalloc((wl + 3) * sizeof(wchar_t));
        wcscpy(pat, wdir);
        if (wl == 0 || (pat[wl - 1] != L'\\' && pat[wl - 1] != L'/')) pat[wl++] = L'\\';
        pat[wl++] = L'*';
        pat[wl] = 0;
        WIN32_FIND_DATAW fd;
        HANDLE fh = FindFirstFileW(pat, &fd);
        if (fh != INVALID_HANDLE_VALUE) {
            do {
                if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
                char *u = w_to_u8(fd.cFileName);
                if (u) {
                    comp_add_command_name(out, u);
                    xfree(u);
                }
            } while (FindNextFileW(fh, &fd));
            FindClose(fh);
        }
        xfree(pat);
        xfree(wdir);
    }
    xfree(copy);
}

static void comp_gather_commands(shell *sh, strvec *out) {
    for (int i = 0; g_comp_keywords[i]; i++) sv_push(out, g_comp_keywords[i]);
    for (size_t i = 0; i < sh->aliases.count; i++)
        if (sh->aliases.items[i]->name) sv_push(out, astr_cstr(sh->aliases.items[i]->name));
    for (size_t i = 0; i < sh->funcs.count; i++)
        if (sh->funcs.items[i]->name) sv_push(out, astr_cstr(sh->funcs.items[i]->name));
    for (size_t i = 0; i < builtin_count(); i++) sv_push(out, builtin_name_at(i));
    size_t n = 0;
    const applet_def *tab = applet_table(&n);
    for (size_t i = 0; i < n; i++) sv_push(out, tab[i].name);
    comp_gather_path_commands(sh, out);
}

static void comp_filter(strvec *all, const char *prefix) {
    size_t w = 0;
    for (size_t i = 0; i < all->count; i++) {
        if (comp_ci_prefix(all->items[i], prefix)) {
            all->items[w++] = all->items[i];
        } else {
            xfree(all->items[i]);
        }
    }
    all->count = w;
    comp_dedup(all);
}

/* 计算所有候选的最长公共前缀（不区分大小写比较，取第一个候选的大小写）。 */
static size_t comp_lcp(strvec *v) {
    if (v->count == 0) return 0;
    const char *first = v->items[0];
    size_t n = strlen(first);
    for (size_t i = 1; i < v->count; i++) {
        const char *s = v->items[i];
        size_t j = 0;
        while (j < n && s[j] &&
               tolower((unsigned char)first[j]) == tolower((unsigned char)s[j]))
            j++;
        n = j;
    }
    return n;
}

/* 列出目录项，并为匹配 base 的项生成 token 候选。
 * raw_dir 为保留用户输入写法的目录前缀（含末尾 /），out_prefix 也是
 * 输出时应保留的前缀；actual_dir 是展开后的 shell 路径。 */
static void comp_path_candidates(const char *raw_dir, const char *actual_dir,
                                 const char *base_l, const char *base_raw,
                                 char quote, strvec *out) {
    (void)base_raw;
    wchar_t *wdir = path_to_win(actual_dir && *actual_dir ? actual_dir : ".");
    if (!wdir) return;
    size_t wl = wcslen(wdir);
    wchar_t *pat = (wchar_t *)xmalloc((wl + 3) * sizeof(wchar_t));
    wcscpy(pat, wdir);
    if (wl == 0 || (pat[wl - 1] != L'\\' && pat[wl - 1] != L'/')) pat[wl++] = L'\\';
    pat[wl++] = L'*';
    pat[wl] = 0;
    WIN32_FIND_DATAW fd;
    HANDLE fh = FindFirstFileW(pat, &fd);
    if (fh != INVALID_HANDLE_VALUE) {
        do {
            if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
            char *name = w_to_u8(fd.cFileName);
            if (!name) continue;
            int isdir = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
            /* 未输入点前缀时不列隐藏/点文件，和 bash 的默认行为一致 */
            if (name[0] == '.' && base_l[0] != '.') {
                xfree(name);
                continue;
            }
            if (comp_ci_prefix(name, base_l)) {
                strbuf cand;
                sb_init(&cand);
                sb_adds(&cand, raw_dir);
                comp_escape_into(&cand, name, quote);
                if (isdir) sb_addc(&cand, '/');
                sv_push_own(out, sb_steal(&cand));
            }
            xfree(name);
        } while (FindNextFileW(fh, &fd));
        FindClose(fh);
    }
    xfree(pat);
    xfree(wdir);
}

/* 变量补全：token 内容以 $ 或 ${ 开头。返回候选 token（含 $ / ${...}）。 */
static void comp_var_candidates(shell *sh, const char *content, size_t clen,
                                int brace, char quote, strvec *out) {
    size_t skip = brace ? 2 : 1;
    size_t end = clen;
    if (brace && end > skip && content[end - 1] == '}') end--;
    char *prefix = xstrndup(content + skip, end - skip);
    (void)quote;
    for (size_t i = 0; i < sh->vars.count; i++) {
        const char *name = astr_cstr(sh->vars.items[i]->name);
        if (!name) continue;
        if (comp_ci_prefix(name, prefix)) {
            strbuf cand;
            sb_init(&cand);
            if (brace) sb_adds(&cand, "${");
            else sb_addc(&cand, '$');
            sb_adds(&cand, name);
            if (brace) sb_addc(&cand, '}');
            sv_push_own(out, sb_steal(&cand));
        }
    }
    xfree(prefix);
}

/* 判断当前 token 是否位于命令位置。返回 1 表示应补全命令名。
 * 扫描时跟踪引号与反斜杠，因此引号里的空格/|/; 不会被当作分隔符。 */
static int comp_at_command(const char *line, size_t tok_start, const char *cur_raw) {
    static const char *const prefixes[] = {"sudo", "su", "command", "env", "nohup",
                                           "time", "xargs", "which", "whereis", "type",
                                           "man", "help", "exec", NULL};
    /* 找当前简单命令的起点（最后一个引号外的 ; | & ( { 换行之后） */
    size_t seg = 0;
    char q = 0;
    int esc = 0;
    for (size_t i = 0; i < tok_start; i++) {
        char c = line[i];
        if (esc) {
            esc = 0;
            continue;
        }
        if (c == '\\' && q != '\'') {
            esc = 1;
            continue;
        }
        if (q) {
            if (c == q) q = 0;
            continue;
        }
        if (c == '\'' || c == '"') {
            q = c;
            continue;
        }
        if (c == ';' || c == '|' || c == '&' || c == '(' || c == '{' || c == '\n') seg = i + 1;
    }
    /* 统计 seg..tok_start 之间的完整单词（引号内不切词） */
    size_t word_count = 0;
    size_t p = seg;
    char first_word[128] = {0};
    q = 0;
    esc = 0;
    while (p < tok_start) {
        while (p < tok_start && comp_is_sep(line[p])) p++;
        if (p >= tok_start) break;
        size_t ws = p;
        while (p < tok_start) {
            char c = line[p];
            if (esc) {
                esc = 0;
                p++;
                continue;
            }
            if (c == '\\' && q != '\'') {
                esc = 1;
                p++;
                continue;
            }
            if (q) {
                if (c == q) q = 0;
                p++;
                continue;
            }
            if (c == '\'' || c == '"') {
                q = c;
                p++;
                continue;
            }
            if (comp_is_sep(c)) break;
            p++;
        }
        size_t we = p;
        /* FOO=bar 前缀赋值不算命令词；env 后的赋值同理 */
        int assign = 0;
        if (word_count == 0 || (word_count == 1 && ws_strcasecmp(first_word, "env") == 0)) {
            for (size_t j = ws + 1; j < we; j++) {
                if (line[j] == '=') {
                    assign = 1;
                    break;
                }
            }
        }
        if (assign) continue;
        if (word_count == 0) {
            size_t n = we - ws;
            if (n >= sizeof(first_word)) n = sizeof(first_word) - 1;
            memcpy(first_word, line + ws, n);
            first_word[n] = 0;
        }
        word_count++;
    }
    if (word_count == 0) return 1;
    if (word_count == 1) {
        for (int k = 0; prefixes[k]; k++) {
            if (ws_strcasecmp(first_word, prefixes[k]) == 0) {
                /* sudo -u 这类似选项开头时不应按命令补全 */
                if (cur_raw && cur_raw[0] == '-') return 0;
                return 1;
            }
        }
    }
    return 0;
}

/* ------------------------------------------------------- 可编程补全规格 */
static char *comp_strdup_or_null(const char *s) { return s ? xstrdup(s) : NULL; }

void compspec_fields_free(compspec *s) {
    xfree(s->command);
    xfree(s->glob);
    xfree(s->words);
    xfree(s->function);
    xfree(s->command_c);
    xfree(s->prefix);
    xfree(s->suffix);
    xfree(s->filter);
    s->command = s->glob = s->words = s->function = s->command_c = NULL;
    s->prefix = s->suffix = s->filter = NULL;
}

static void compspec_fields_copy(compspec *dst, const compspec *src) {
    compspec_fields_free(dst);
    dst->kind = src->kind;
    dst->actions = src->actions;
    dst->options = src->options;
    dst->command = comp_strdup_or_null(src->command);
    dst->glob = comp_strdup_or_null(src->glob);
    dst->words = comp_strdup_or_null(src->words);
    dst->function = comp_strdup_or_null(src->function);
    dst->command_c = comp_strdup_or_null(src->command_c);
    dst->prefix = comp_strdup_or_null(src->prefix);
    dst->suffix = comp_strdup_or_null(src->suffix);
    dst->filter = comp_strdup_or_null(src->filter);
}

void compspec_free_all(compspec *list) {
    while (list) {
        compspec *next = list->next;
        compspec_fields_free(list);
        xfree(list);
        list = next;
    }
}

compspec *compspec_dup_all(const compspec *list) {
    compspec *head = NULL, *tail = NULL;
    for (const compspec *s = list; s; s = s->next) {
        compspec *n = (compspec *)xcalloc(1, sizeof(*n));
        compspec_fields_copy(n, s);
        if (tail) tail->next = n;
        else head = n;
        tail = n;
    }
    return head;
}

compspec *compspec_find(shell *sh, compspec_kind kind, const char *command) {
    if (!sh) return NULL;
    for (compspec *s = sh->comps; s; s = s->next) {
        if (s->kind != kind) continue;
        if (kind == COMP_SPEC_CMD) {
            if (!command || !s->command) continue;
            if (strcmp(s->command, command) == 0) return s;
        } else {
            return s;
        }
    }
    return NULL;
}

int compspec_set(shell *sh, const compspec *spec) {
    if (!sh || !spec) return 1;
    if (spec->kind == COMP_SPEC_CMD && (!spec->command || !*spec->command)) return 1;
    compspec *s = compspec_find(sh, spec->kind, spec->command);
    if (!s) {
        s = (compspec *)xcalloc(1, sizeof(*s));
        if (!sh->comps) {
            sh->comps = s;
        } else {
            compspec *tail = sh->comps;
            while (tail->next) tail = tail->next;
            tail->next = s;
        }
    }
    compspec_fields_copy(s, spec);
    return 0;
}

int compspec_remove(shell *sh, compspec_kind kind, const char *command) {
    if (!sh) return 0;
    compspec **pp = &sh->comps;
    while (*pp) {
        compspec *s = *pp;
        int match = (s->kind == kind) &&
                    (kind != COMP_SPEC_CMD || (command && s->command && strcmp(s->command, command) == 0));
        if (match) {
            *pp = s->next;
            compspec_fields_free(s);
            xfree(s);
            return 1;
        }
        pp = &s->next;
    }
    return 0;
}

/* ------------------------------------------------------- 可编程补全引擎 */
static void comp_add_matching(strvec *out, const char *s, const char *prefix) {
    if (!s || !*s) return;
    size_t n = prefix ? strlen(prefix) : 0;
    if (n && strncmp(s, prefix, n) != 0) return;
    sv_push(out, s);
}

/* 按前缀补全文件/目录。slash_dirs 为真时在目录后补 /（交互补全用）；
 * hide_dot 为真时遵循路径补全的“未输入点不列点文件”规则。 */
static void comp_raw_files(shell *sh, const char *prefix, int dirs_only, int slash_dirs,
                           int hide_dot, strvec *out) {
    const char *slash = NULL;
    for (size_t i = 0; prefix[i]; i++)
        if (prefix[i] == '/' || prefix[i] == '\\') slash = prefix + i;
    size_t raw_dir_len = slash ? (size_t)(slash - prefix) + 1 : 0;
    char *raw_dir = xstrndup(prefix, raw_dir_len);
    const char *base = prefix + raw_dir_len;
    char *base_l = comp_unescape(base, strlen(base), 0);
    char *dir_l = comp_unescape(raw_dir, raw_dir_len, 0);
    char *expanded = NULL;
    const char *actual_dir = dir_l[0] ? dir_l : ".";
    if (dir_l[0] == '~' && (dir_l[1] == '/' || dir_l[1] == 0)) {
        const char *home = var_get(&sh->vars, "HOME");
        if (home) {
            strbuf ab;
            sb_init(&ab);
            sb_adds(&ab, home);
            if (dir_l[1]) sb_adds(&ab, dir_l + 1);
            expanded = sb_steal(&ab);
            actual_dir = expanded;
        }
    }
    wchar_t *wdir = path_to_win(actual_dir);
    if (wdir) {
        size_t wl = wcslen(wdir);
        wchar_t *pat = (wchar_t *)xmalloc((wl + 3) * sizeof(wchar_t));
        wcscpy(pat, wdir);
        if (wl == 0 || (pat[wl - 1] != L'\\' && pat[wl - 1] != L'/')) pat[wl++] = L'\\';
        pat[wl++] = L'*';
        pat[wl] = 0;
        WIN32_FIND_DATAW fd;
        HANDLE fh = FindFirstFileW(pat, &fd);
        if (fh != INVALID_HANDLE_VALUE) {
            do {
                if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
                char *name = w_to_u8(fd.cFileName);
                if (!name) continue;
                int isdir = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
                if (dirs_only && !isdir) {
                    xfree(name);
                    continue;
                }
                if (hide_dot && name[0] == '.' && base_l[0] != '.') {
                    xfree(name);
                    continue;
                }
                if (comp_ci_prefix(name, base_l)) {
                    strbuf cand;
                    sb_init(&cand);
                    sb_adds(&cand, raw_dir);
                    sb_adds(&cand, name);
                    if (isdir && slash_dirs) sb_addc(&cand, '/');
                    sv_push_own(out, sb_steal(&cand));
                }
                xfree(name);
            } while (FindNextFileW(fh, &fd));
            FindClose(fh);
        }
        xfree(pat);
        xfree(wdir);
    }
    xfree(expanded);
    xfree(dir_l);
    xfree(base_l);
    xfree(raw_dir);
}

static void comp_clear_vars(shell *sh, const char *base) {
    size_t bl = strlen(base);
    for (;;) {
        char *hit = NULL;
        for (size_t i = 0; i < sh->vars.count; i++) {
            const char *n = astr_cstr(sh->vars.items[i]->name);
            if (!n) continue;
            if (strcmp(n, base) == 0 || (strncmp(n, base, bl) == 0 && n[bl] == '[')) {
                hit = xstrdup(n);
                break;
            }
        }
        if (!hit) break;
        var_unset(&sh->vars, hit);
        xfree(hit);
    }
}

typedef struct {
    int idx;
    char *val;
} comp_reply_item;

static int comp_reply_cmp(const void *pa, const void *pb) {
    const comp_reply_item *a = (const comp_reply_item *)pa;
    const comp_reply_item *b = (const comp_reply_item *)pb;
    return (a->idx > b->idx) - (a->idx < b->idx);
}

static void comp_collect_reply(shell *sh, strvec *out) {
    comp_reply_item *items = NULL;
    size_t count = 0, cap = 0;
    for (size_t i = 0; i < sh->vars.count; i++) {
        const char *n = astr_cstr(sh->vars.items[i]->name);
        if (!n) continue;
        if (strncmp(n, "COMPREPLY[", 10) != 0) continue;
        const char *p = n + 10;
        if (!isdigit((unsigned char)*p)) continue;
        char *endp = NULL;
        long idx = strtol(p, &endp, 10);
        if (!endp || *endp != ']' || endp[1] != 0) continue;
        const char *v = var_get(&sh->vars, n);
        if (!v) continue;
        if (count == cap) {
            cap = cap ? cap * 2 : 8;
            items = (comp_reply_item *)xrealloc(items, cap * sizeof(*items));
        }
        items[count].idx = (int)idx;
        items[count].val = xstrdup(v);
        count++;
    }
    if (count == 0) {
        const char *v = var_get(&sh->vars, "COMPREPLY");
        if (v && *v) sv_push(out, v);
    } else {
        qsort(items, count, sizeof(*items), comp_reply_cmp);
        for (size_t i = 0; i < count; i++) {
            sv_push(out, items[i].val);
            xfree(items[i].val);
        }
    }
    xfree(items);
}

static void comp_split_lines(const char *text, strvec *out) {
    if (!text) return;
    const char *p = text;
    while (*p) {
        const char *nl = strchr(p, '\n');
        size_t len = nl ? (size_t)(nl - p) : strlen(p);
        if (len > 0 && p[len - 1] == '\r') len--;
        if (len > 0) sv_push_own(out, xstrndup(p, len));
        if (!nl) break;
        p = nl + 1;
    }
}

static void comp_set_context(shell *sh, const char *line, size_t point, int cword,
                             char **words, int nwords) {
    comp_clear_vars(sh, "COMP_WORDS");
    for (int i = 0; i < nwords; i++) {
        char name[64];
        snprintf(name, sizeof(name), "COMP_WORDS[%d]", i);
        /* 数组元素名含方括号，不能走会做标识符校验的 var_set。 */
        var_set_exported_raw(&sh->vars, name, words[i] ? words[i] : "", 0);
    }
    char num[64];
    var_set(&sh->vars, "COMP_LINE", line ? line : "");
    snprintf(num, sizeof(num), "%zu", point);
    var_set(&sh->vars, "COMP_POINT", num);
    snprintf(num, sizeof(num), "%d", cword);
    var_set(&sh->vars, "COMP_CWORD", num);
    comp_clear_vars(sh, "COMPREPLY");
}

static void comp_hook_args(const compspec *spec, int cword, char **words, int nwords,
                           const char *cur, int compgen_mode, char **cmdword, char **prevword) {
    *cmdword = (nwords > 0 && words[0]) ? words[0] : "";
    *prevword = (!compgen_mode && cword > 0 && cword - 1 < nwords && words[cword - 1])
                    ? words[cword - 1]
                    : "";
    (void)spec;
    (void)cur;
}

static void comp_run_function(shell *sh, const char *fname, const char *line, size_t point,
                              int cword, char **words, int nwords, const char *cur, strvec *out,
                              int compgen_mode) {
    shell_func *fn = func_find(&sh->funcs, fname);
    if (!fn) return;
    comp_set_context(sh, line, point, cword, words, nwords);
    char *cmdword = NULL, *prevword = NULL;
    comp_hook_args(NULL, cword, words, nwords, cur, compgen_mode, &cmdword, &prevword);
    char *argv[4];
    argv[0] = (char *)fname;
    argv[1] = cmdword;
    argv[2] = (char *)cur;
    argv[3] = prevword;
    HANDLE quin = INVALID_HANDLE_VALUE, qout = INVALID_HANDLE_VALUE, qerr = INVALID_HANDLE_VALUE;
    if (compgen_mode && ws_io) {
        /* compgen -F 与 bash 一样，函数的标准输出直接可见；交互补全才吞掉输出。 */
        quin = ws_io->in;
        qout = ws_io->outh;
        qerr = ws_io->errh;
    } else {
        HANDLE nul = CreateFileW(L"NUL", GENERIC_READ | GENERIC_WRITE,
                                 FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING,
                                 FILE_ATTRIBUTE_NORMAL, NULL);
        quin = qout = qerr = nul;
    }
    shell_call_function(sh, fn, 4, argv, quin, qout, qerr);
    if (!compgen_mode || !ws_io) {
        if (quin != INVALID_HANDLE_VALUE) CloseHandle(quin);
    }
    comp_collect_reply(sh, out);
}

static void comp_run_c_command(shell *sh, const compspec *spec, const char *line, size_t point,
                               int cword, char **words, int nwords, const char *cur, strvec *out,
                               int compgen_mode) {
    if (!spec->command_c) return;
    comp_set_context(sh, line, point, cword, words, nwords);
    char *cmdword = NULL, *prevword = NULL;
    comp_hook_args(spec, cword, words, nwords, cur, compgen_mode, &cmdword, &prevword);
    strbuf c;
    sb_init(&c);
    sb_adds(&c, spec->command_c);
    const char *args[3] = {cmdword, cur, prevword};
    for (int i = 0; i < 3; i++) {
        sb_addc(&c, ' ');
        sb_add_quoted(&c, args[i] ? args[i] : "");
    }
    /* -C 在子 shell 中执行；先把 COMP_LINE/POINT/CWORD 临时导出，
       让 command 像 bash 一样从环境里读到它们，完成后恢复原值。 */
    char num[64];
    snprintf(num, sizeof(num), "%zu", point);
    var_saved *s_line = var_snapshot(&sh->vars, "COMP_LINE");
    var_saved *s_point = var_snapshot(&sh->vars, "COMP_POINT");
    var_saved *s_cword = var_snapshot(&sh->vars, "COMP_CWORD");
    var_set_exported(&sh->vars, "COMP_LINE", line ? line : "", 1);
    var_set_exported(&sh->vars, "COMP_POINT", num, 1);
    snprintf(num, sizeof(num), "%d", cword);
    var_set_exported(&sh->vars, "COMP_CWORD", num, 1);
    char *cap = NULL;
    shell_capture(sh, sb_cstr(&c), &cap);
    var_restore(&sh->vars, s_line);
    var_restore(&sh->vars, s_point);
    var_restore(&sh->vars, s_cword);
    arc_release(s_line);
    arc_release(s_point);
    arc_release(s_cword);
    if (cap) {
        comp_split_lines(cap, out);
        xfree(cap);
    }
    sb_free(&c);
}

/* 把命令词（跳过前置 NAME=value 赋值）取出来；没有命令词返回 NULL。 */
static const char *comp_command_of(char **words, int cword) {
    for (int i = 0; i < cword; i++) {
        const char *w = words[i];
        if (!w) continue;
        const char *eq = strchr(w, '=');
        if (eq && eq != w) {
            char name[128];
            size_t n = (size_t)(eq - w);
            if (n < sizeof(name)) {
                memcpy(name, w, n);
                name[n] = 0;
                if (valid_name(name)) continue;
            }
        }
        return w;
    }
    return NULL;
}

static int comp_filter_accepts(const char *cand, const char *filter) {
    if (!filter || !*filter) return 1;
    int neg = filter[0] == '!';
    const char *pat = neg ? filter + 1 : filter;
    int m = sh_pat_match(pat, cand);
    return neg ? m : !m;
}

static void comp_action_list(shell *sh, unsigned actions, const char *prefix, strvec *out) {
    if (actions & COMP_ACT_ALIAS) {
        for (size_t i = 0; i < sh->aliases.count; i++)
            comp_add_matching(out, astr_cstr(sh->aliases.items[i]->name), prefix);
    }
    if (actions & COMP_ACT_VARIABLE) {
        for (size_t i = 0; i < sh->vars.count; i++)
            comp_add_matching(out, astr_cstr(sh->vars.items[i]->name), prefix);
    }
    if (actions & COMP_ACT_EXPORT) {
        for (size_t i = 0; i < sh->vars.count; i++) {
            var *v = sh->vars.items[i];
            if (v->exported) comp_add_matching(out, astr_cstr(v->name), prefix);
        }
    }
    if (actions & COMP_ACT_BUILTIN) {
        for (size_t i = 0; i < builtin_count(); i++)
            comp_add_matching(out, builtin_name_at(i), prefix);
    }
    if (actions & COMP_ACT_FUNCTION) {
        for (size_t i = 0; i < sh->funcs.count; i++)
            comp_add_matching(out, astr_cstr(sh->funcs.items[i]->name), prefix);
    }
    if (actions & COMP_ACT_KEYWORD) {
        for (int i = 0; g_comp_keywords[i]; i++) comp_add_matching(out, g_comp_keywords[i], prefix);
    }
    if (actions & COMP_ACT_COMMAND) {
        for (size_t i = 0; i < builtin_count(); i++)
            comp_add_matching(out, builtin_name_at(i), prefix);
        size_t n = 0;
        const applet_def *tab = applet_table(&n);
        for (size_t i = 0; i < n; i++) comp_add_matching(out, tab[i].name, prefix);
        for (size_t i = 0; i < sh->funcs.count; i++)
            comp_add_matching(out, astr_cstr(sh->funcs.items[i]->name), prefix);
        strvec pc;
        sv_init(&pc);
        comp_gather_path_commands(sh, &pc);
        for (size_t i = 0; i < pc.count; i++) comp_add_matching(out, pc.items[i], prefix);
        sv_free(&pc);
    }
    if (actions & COMP_ACT_DIRECTORY) comp_raw_files(sh, prefix, 1, 0, 0, out);
    if (actions & COMP_ACT_FILE) comp_raw_files(sh, prefix, 0, 0, 0, out);
}

int shell_complete_candidates(shell *sh, const compspec *spec, const char *prefix,
                              const char *line, size_t point, int cword, char **words,
                              int nwords, strvec *out, int complete_mode) {
    sv_clear(out);
    if (!sh || !spec) return 0;
    const char *pfx = prefix ? prefix : "";
    strvec raw;
    sv_init(&raw);

    /* 动作：目录/文件在 complete_mode 下带尾随 /，compgen 输出不带。 */
    if (complete_mode) {
        if (spec->actions & COMP_ACT_DIRECTORY)
            comp_raw_files(sh, pfx, 1, 1, 1, &raw);
        if (spec->actions & COMP_ACT_FILE)
            comp_raw_files(sh, pfx, 0, 1, 1, &raw);
        unsigned others = spec->actions & ~(unsigned)(COMP_ACT_DIRECTORY | COMP_ACT_FILE);
        comp_action_list(sh, others, pfx, &raw);
    } else {
        comp_action_list(sh, spec->actions, pfx, &raw);
    }

    /* -G：按 shell glob 规则展开，候选不按当前词前缀过滤（同 Bash compgen -G）。 */
    if (spec->glob && *spec->glob) {
        strvec gm;
        sv_init(&gm);
        ws_glob(spec->glob, &gm);
        for (size_t i = 0; i < gm.count; i++) sv_push(&raw, gm.items[i]);
        sv_free(&gm);
    }

    if (spec->words && *spec->words) {
        char *copy = xstrdup(spec->words);
        char *save = NULL;
        for (char *w = ws_strtok(copy, " \t\r\n", &save); w; w = ws_strtok(NULL, " \t\r\n", &save))
            comp_add_matching(&raw, w, pfx);
        xfree(copy);
    }

    int saved_active = sh->comp_active;
    unsigned saved_opts = sh->comp_active_opts;
    sh->comp_active = 1;
    sh->comp_active_opts = spec->options;
    int compgen_mode = !complete_mode;
    if (spec->function && *spec->function)
        comp_run_function(sh, spec->function, line, point, cword, words, nwords, pfx, &raw,
                          compgen_mode);
    if (spec->command_c && *spec->command_c)
        comp_run_c_command(sh, spec, line, point, cword, words, nwords, pfx, &raw, compgen_mode);
    unsigned opts = sh->comp_active_opts;
    sh->comp_active = saved_active;
    sh->comp_active_opts = saved_opts;
    sh->comp_result_opts = opts;

    strvec filtered;
    sv_init(&filtered);
    for (size_t i = 0; i < raw.count; i++) {
        const char *c = raw.items[i];
        if (!c || !comp_filter_accepts(c, spec->filter)) continue;
        strbuf b;
        sb_init(&b);
        if (spec->prefix) sb_adds(&b, spec->prefix);
        sb_adds(&b, c);
        size_t cl = strlen(c);
        int is_dir = cl > 0 && (c[cl - 1] == '/' || c[cl - 1] == '\\');
        if (spec->suffix && !is_dir) sb_adds(&b, spec->suffix);
        sv_push_own(&filtered, sb_steal(&b));
    }
    sv_free(&raw);
    if (opts & COMP_OPT_NOSORT) comp_dedup_keep(&filtered);
    else comp_dedup(&filtered);
    for (size_t i = 0; i < filtered.count; i++) sv_push(out, filtered.items[i]);
    sv_free(&filtered);
    return (int)out->count;
}

/* ------------------------------------------------- 行上下文与完成收尾 */
static size_t comp_segment_start(const char *line, size_t tok_start) {
    size_t seg = 0;
    char q = 0;
    int esc = 0;
    for (size_t i = 0; i < tok_start; i++) {
        char c = line[i];
        if (esc) {
            esc = 0;
            continue;
        }
        if (c == '\\' && q != '\'') {
            esc = 1;
            continue;
        }
        if (q) {
            if (c == q) q = 0;
            continue;
        }
        if (c == '\'' || c == '"') {
            q = c;
            continue;
        }
        if (c == ';' || c == '|' || c == '&' || c == '(' || c == '{' || c == '\n') seg = i + 1;
    }
    return seg;
}

static char *comp_decode_word(const char *s, size_t n) {
    strbuf b;
    sb_init(&b);
    char q = 0;
    for (size_t i = 0; i < n; i++) {
        char c = s[i];
        if (q) {
            if (c == q) {
                q = 0;
                continue;
            }
            if (q == '"' && c == '\\' && i + 1 < n) {
                i++;
                sb_addc(&b, s[i]);
                continue;
            }
            sb_addc(&b, c);
            continue;
        }
        if (c == '\'' || c == '"') {
            q = c;
            continue;
        }
        if (c == '\\' && i + 1 < n) {
            i++;
            sb_addc(&b, s[i]);
            continue;
        }
        sb_addc(&b, c);
    }
    return sb_steal(&b);
}

/* 把当前简单命令（最后一个 ; | & ( { 换行之后）拆成单词，当前词放在末尾。 */
static void comp_context_words(const char *line, size_t tok_start, const char *cur,
                               strvec *words, int *cword) {
    sv_clear(words);
    size_t seg = comp_segment_start(line, tok_start);
    size_t p = seg;
    while (p < tok_start) {
        while (p < tok_start && comp_is_sep(line[p])) p++;
        if (p >= tok_start) break;
        size_t ws = p;
        char q = 0;
        int esc = 0;
        while (p < tok_start) {
            char c = line[p];
            if (esc) {
                esc = 0;
                p++;
                continue;
            }
            if (c == '\\' && q != '\'') {
                esc = 1;
                p++;
                continue;
            }
            if (q) {
                if (c == q) q = 0;
                p++;
                continue;
            }
            if (c == '\'' || c == '"') {
                q = c;
                p++;
                continue;
            }
            if (comp_is_sep(c)) break;
            p++;
        }
        size_t we = p;
        int pure_op = 1;
        for (size_t j = ws; j < we; j++) {
            if (!strchr(";|&()<>\n", line[j])) {
                pure_op = 0;
                break;
            }
        }
        if (we > ws && !pure_op) sv_push_own(words, comp_decode_word(line + ws, we - ws));
    }
    sv_push(words, cur ? cur : "");
    *cword = (int)(words->count > 0 ? words->count - 1 : 0);
}

/* 把候选 token 收尾成 repl/matches；返回候选数量。 */
static int comp_finish_token(strvec *cand, char quote, int had_close, size_t clen,
                             strbuf *repl, strvec *matches, int *append_space, int *extended,
                             int force_nospace) {
    if (cand->count == 0) return 0;
    for (size_t i = 0; i < cand->count; i++) sv_push(matches, cand->items[i]);
    int unique = cand->count == 1;
    size_t rlen = unique ? strlen(cand->items[0]) : comp_lcp(cand);
    int is_dir = unique && rlen > 0 && cand->items[0][rlen - 1] == '/';
    strbuf body;
    sb_init(&body);
    sb_add(&body, cand->items[0], rlen);
    if (quote == 0) {
        sb_add(repl, body.data ? body.data : "", body.len);
        *extended = unique || body.len > clen;
        *append_space = unique && !is_dir && !force_nospace;
    } else {
        sb_addc(repl, quote);
        sb_add(repl, body.data ? body.data : "", body.len);
        int close_now = unique && (had_close || !is_dir);
        if (close_now) sb_addc(repl, quote);
        *extended = unique || body.len > clen;
        *append_space = unique && !is_dir && close_now && !force_nospace;
    }
    sb_free(&body);
    return (int)matches->count;
}

/* 执行可编程补全规格。返回候选数；*handled=0 表示应回退到内建补全。 */
static int comp_try_programmable(shell *sh, const char *line, size_t cursor, size_t tok_start,
                                 char quote, int had_close, const char *content, size_t clen,
                                 strbuf *repl, strvec *matches, int *append_space, int *extended,
                                 int *handled) {
    *handled = 0;
    char *cur_l = comp_unescape(content, clen, quote);
    strvec words;
    sv_init(&words);
    int cword = 0;
    comp_context_words(line, tok_start, cur_l, &words, &cword);

    const char *cmdword = NULL;
    compspec *spec = NULL;
    if (cword == 0) {
        int rest_empty = 1;
        for (size_t i = 0; i < cursor; i++)
            if (!isspace((unsigned char)line[i])) {
                rest_empty = 0;
                break;
            }
        if (rest_empty) spec = compspec_find(sh, COMP_SPEC_EMPTY, NULL);
        if (!spec) spec = compspec_find(sh, COMP_SPEC_INITIAL, NULL);
    } else {
        cmdword = comp_command_of(words.items, cword);
        if (cmdword) spec = compspec_find(sh, COMP_SPEC_CMD, cmdword);
        if (!spec) spec = compspec_find(sh, COMP_SPEC_DEFAULT, NULL);
    }
    if (!spec) {
        sv_free(&words);
        xfree(cur_l);
        return 0;
    }

    strvec raw;
    sv_init(&raw);
    shell_complete_candidates(sh, spec, cur_l, line, cursor, cword, (char **)words.items,
                              (int)words.count, &raw, 1);
    unsigned opts = sh->comp_result_opts;

    if (raw.count == 0 && (opts & COMP_OPT_DIRNAMES)) {
        compspec tmp;
        memset(&tmp, 0, sizeof(tmp));
        tmp.actions = COMP_ACT_DIRECTORY;
        shell_complete_candidates(sh, &tmp, cur_l, line, cursor, cword, (char **)words.items,
                                  (int)words.count, &raw, 1);
    }
    if (raw.count == 0 && (opts & COMP_OPT_DEFAULT)) {
        compspec tmp;
        memset(&tmp, 0, sizeof(tmp));
        tmp.actions = COMP_ACT_FILE;
        shell_complete_candidates(sh, &tmp, cur_l, line, cursor, cword, (char **)words.items,
                                  (int)words.count, &raw, 1);
    }
    if (raw.count == 0 && (opts & COMP_OPT_BASHDEFAULT)) {
        sv_free(&raw);
        sv_free(&words);
        xfree(cur_l);
        return 0; /* *handled 保持 0：继续走内建补全 */
    }
    if (opts & COMP_OPT_PLUSDIRS) {
        strvec dirs;
        sv_init(&dirs);
        compspec tmp;
        memset(&tmp, 0, sizeof(tmp));
        tmp.actions = COMP_ACT_DIRECTORY;
        shell_complete_candidates(sh, &tmp, cur_l, line, cursor, cword, (char **)words.items,
                                  (int)words.count, &dirs, 1);
        for (size_t i = 0; i < dirs.count; i++) sv_push(&raw, dirs.items[i]);
        sv_free(&dirs);
    }

    *handled = 1;
    if (raw.count == 0) {
        sv_free(&raw);
        sv_free(&words);
        xfree(cur_l);
        return 0;
    }

    strvec cand;
    sv_init(&cand);
    for (size_t i = 0; i < raw.count; i++) {
        const char *c = raw.items[i];
        strbuf adjusted;
        sb_init(&adjusted);
        if (opts & COMP_OPT_FILENAMES) {
            size_t cl = strlen(c);
            if (cl > 0 && c[cl - 1] != '/' && c[cl - 1] != '\\' &&
                comp_candidate_is_dir(c)) {
                sb_adds(&adjusted, c);
                sb_addc(&adjusted, '/');
                c = adjusted.data;
            }
        }
        strbuf b;
        sb_init(&b);
        if (quote == 0 && (opts & COMP_OPT_NOQUOTE))
            sb_adds(&b, c);
        else if (opts & COMP_OPT_FULLQUOTE)
            comp_escape_full_into(&b, c, quote);
        else
            comp_escape_into(&b, c, quote);
        sv_push_own(&cand, sb_steal(&b));
        sb_free(&adjusted);
    }
    if (opts & COMP_OPT_NOSORT) comp_dedup_keep(&cand);
    else comp_dedup(&cand);
    int count = comp_finish_token(&cand, quote, had_close, clen, repl, matches, append_space,
                                  extended, (opts & COMP_OPT_NOSPACE) != 0);
    sv_free(&cand);
    sv_free(&raw);
    sv_free(&words);
    xfree(cur_l);
    return count;
}

int shell_complete_token(shell *sh, const char *line, size_t cursor,
                         size_t *tok_start, size_t *tok_end,
                         strbuf *repl, strvec *matches,
                         int *append_space, int *extended) {
    size_t len = strlen(line);
    if (cursor > len) cursor = len;
    /* 从行首向后跟踪引号/反斜杠，找出当前 token 起点，并延续到 token 终点；
     * 这样 "My File<TAB> 中的空格不会被误判成新 token。 */
    size_t s = 0, e = len;
    char q = 0;
    int esc = 0;
    size_t i = 0;
    for (; i < cursor; i++) {
        char c = line[i];
        if (esc) {
            esc = 0;
            continue;
        }
        if (c == '\\' && q != '\'') {
            esc = 1;
            continue;
        }
        if (q) {
            if (c == q) q = 0;
            continue;
        }
        if (c == '\'' || c == '"') {
            q = c;
            continue;
        }
        if (comp_is_sep(c)) s = i + 1;
    }
    for (; i < len; i++) {
        char c = line[i];
        if (esc) {
            esc = 0;
            continue;
        }
        if (c == '\\' && q != '\'') {
            esc = 1;
            continue;
        }
        if (q) {
            if (c == q) q = 0;
            continue;
        }
        if (c == '\'' || c == '"') {
            q = c;
            continue;
        }
        if (comp_is_sep(c)) break;
    }
    e = i;
    *tok_start = s;
    *tok_end = e;
    *append_space = 0;
    *extended = 0;
    sb_reset(repl);
    sv_clear(matches);

    char quote = 0;
    size_t cs = s, ce = e;
    int had_close = 0;
    if (cs < ce && (line[cs] == '\'' || line[cs] == '"')) {
        quote = line[cs];
        cs++;
        if (ce > cs && line[ce - 1] == quote) {
            ce--;
            had_close = 1;
        }
    }
    size_t clen = ce > cs ? ce - cs : 0;
    char *content = xstrndup(line + cs, clen);

    /* 变量补全优先 */
    if (clen > 0 && content[0] == '$') {
        int brace = clen > 1 && content[1] == '{';
        strvec cand;
        sv_init(&cand);
        comp_var_candidates(sh, content, clen, brace, quote, &cand);
        comp_dedup(&cand);
        if (cand.count == 0) {
            sv_free(&cand);
            xfree(content);
            return 0;
        }
        for (size_t i = 0; i < cand.count; i++) sv_push(matches, cand.items[i]);
        int unique = cand.count == 1;
        strbuf body;
        sb_init(&body);
        if (unique) {
            sb_adds(&body, cand.items[0]);
        } else {
            size_t l = comp_lcp(&cand);
            /* 对 ${...} 做 LCP 时不能超过实际名字长度，候选里的 } 不会成为公共前缀 */
            sb_add(&body, cand.items[0], l);
        }
        if (quote) {
            sb_addc(repl, quote);
            sb_add(repl, body.data ? body.data : "", body.len);
            if (unique && had_close) sb_addc(repl, quote);
        } else {
            sb_add(repl, body.data ? body.data : "", body.len);
        }
        *extended = unique || body.len > clen;
        sb_free(&body);
        sv_free(&cand);
        xfree(content);
        return (int)matches->count;
    }

    /* 命令已经用 complete 注册过规格时，走可编程补全钩子。 */
    int comp_handled = 0;
    int pcount = comp_try_programmable(sh, line, cursor, s, quote, had_close, content, clen,
                                       repl, matches, append_space, extended, &comp_handled);
    if (comp_handled) {
        xfree(content);
        return pcount;
    }

    /* 路径补全：先看内容里最后一个 / 切出目录和基名 */
    const char *slash = NULL;
    for (size_t i = 0; i < clen; i++)
        if (content[i] == '/') slash = content + i;
    size_t raw_dir_len = slash ? (size_t)(slash - content) + 1 : 0;
    char *raw_dir = xstrndup(content, raw_dir_len);
    const char *base_raw = content + raw_dir_len;
    size_t base_raw_len = clen - raw_dir_len;
    char *base_l = comp_unescape(base_raw, base_raw_len, quote);
    char *dir_l = comp_unescape(raw_dir, raw_dir_len, quote);

    int is_cmd = comp_at_command(line, s, base_l);
    strvec cand;
    sv_init(&cand);

    /* 单个 ~ 直接补成 ~/ */
    if (!quote && strcmp(content, "~") == 0) {
        sv_push(&cand, "~/");
    } else if (is_cmd && !slash) {
        strvec all;
        sv_init(&all);
        comp_gather_commands(sh, &all);
        comp_filter(&all, base_l);
        for (size_t i = 0; i < all.count; i++) sv_push(&cand, all.items[i]);
        sv_free(&all);
    } else {
        char *actual_dir = NULL;
        if (!quote && raw_dir_len >= 2 && content[0] == '~' && content[1] == '/') {
            const char *home = var_get(&sh->vars, "HOME");
            if (home) {
                strbuf ab;
                sb_init(&ab);
                sb_adds(&ab, home);
                if (dir_l[1]) sb_adds(&ab, dir_l + 1);
                actual_dir = sb_steal(&ab);
            }
        }
        if (!actual_dir) {
            if (dir_l[0]) actual_dir = xstrdup(dir_l);
            else actual_dir = xstrdup(".");
        }
        comp_path_candidates(raw_dir, actual_dir, base_l, base_raw, quote, &cand);
        xfree(actual_dir);
    }

    comp_dedup(&cand);
    int res = comp_finish_token(&cand, quote, had_close, clen, repl, matches, append_space,
                                extended, 0);
    sv_free(&cand);
    xfree(raw_dir);
    xfree(base_l);
    xfree(dir_l);
    xfree(content);
    return res;
}