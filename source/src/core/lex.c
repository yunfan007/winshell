/* ============================================================================
 * lex.c — 词法分析：引用、转义、运算符、here-document
 *
 * 输入是原始脚本文本，输出是 token 流。难点集中在“引号状态机”：
 *   - 单引号内一切字面量，连反斜杠也不特殊；
 *   - 双引号内保留 $、`、\ 的转义，但换行不结束单词；
 *   - 反斜杠在引号外的行为是“吃掉下一个字符的元意义”；
 *   - $'...' 走 C 风格转义（\n、\t、\xNN），$\"..." 允许转义双引号。
 *
 * here-document 分两步：词法阶段只记下起始标记与去引号方式，等读到换行后
 * 由 parser 调 lex_heredoc_body 收集正文；<<- 还要剥掉行首 tab。
 *
 * 约定：token 的文本一律是新分配的字符串，所有权交给 AST；错误 token 带
 * 行列号，供报错使用。
 * ==========================================================================*/
#include "shell.h"
#include <ctype.h>
#include <limits.h>

static void wseg_scan(hnd self, arc_visit_fn visit, void *ctx) {
    wseg *s = (wseg *)self;
    if (s->text) visit((hnd)s->text, ctx);
    if (s->next) visit((hnd)s->next, ctx);
}

static void word_scan(hnd self, arc_visit_fn visit, void *ctx) {
    word *w = (word *)self;
    if (w->segs) visit((hnd)w->segs, ctx);
    if (w->arr_elems) visit((hnd)w->arr_elems, ctx);
    if (w->arr_key) visit((hnd)w->arr_key, ctx);
    if (w->next) visit((hnd)w->next, ctx);
}

static void token_scan(hnd self, arc_visit_fn visit, void *ctx) {
    token *t = (token *)self;
    if (t->w) visit((hnd)t->w, ctx);
    if (t->next) visit((hnd)t->next, ctx);
    if (t->heredoc) visit((hnd)t->heredoc, ctx);
    if (t->hd_delim) visit((hnd)t->hd_delim, ctx);
    if (t->arith) visit((hnd)t->arith, ctx);
    if (t->cond) visit((hnd)t->cond, ctx);
}

wseg *wseg_new(void) {
    wseg *s = arc_new_obj(wseg, ARC_T_WSEG);
    arc_hooks((hnd)s, NULL, wseg_scan);
    return s;
}

word *word_new(void) {
    word *w = arc_new_obj(word, ARC_T_WORD);
    arc_hooks((hnd)w, NULL, word_scan);
    return w;
}

token *token_new(toktype type) {
    token *tk = arc_new_obj(token, ARC_T_TOKEN);
    tk->type = type;
    arc_hooks((hnd)tk, NULL, token_scan);
    return tk;
}

void word_free(word *w) { arc_release(w); }

void token_free(token *t) { arc_release(t); }

void word_add_seg(word *w, segkind kind, const char *text, int quoted) {
    wseg *s = wseg_new();
    s->kind = kind;
    s->text = astr_new(text);
    s->quoted = quoted;
    if (!w->segs) w->segs = s;
    else w->tail->next = s;
    w->tail = s;
}

void word_add_lit(word *w, const char *s, size_t n, int quoted) {
    if (!n && !quoted) return;
    if (w->tail && w->tail->kind == SEG_LIT && w->tail->quoted == quoted) {
        astr_append(&w->tail->text, s, n);
    } else {
        wseg *seg = wseg_new();
        seg->kind = SEG_LIT;
        seg->text = astr_new_n(s, n);
        seg->quoted = quoted;
        if (!w->segs) w->segs = seg;
        else w->tail->next = seg;
        w->tail = seg;
    }
}

typedef struct {
    const char *s;
    size_t i;
    char *err;
} lx;

static int peek(lx *L) { return (unsigned char)L->s[L->i]; }
static int peek2(lx *L) { return (unsigned char)L->s[L->i + 1]; }

static void set_err(lx *L, const char *msg) {
    if (!L->err) L->err = xstrdup(msg);
}

static int at_delim(int c) {
    return c == 0 || c == ' ' || c == '\t' || c == '\n' || c == '|' || c == '&' ||
           c == ';' || c == '<' || c == '>' || c == '(' || c == ')';
}

/* --- $ ... ------------------------------------------------------------- */

/* 从 $( 的左括号之后开始（L->i 指向 "("），找到配对的右括号。
 * 不能只数括号：引号内的 ) 不算，反引号内的命令替换要整段跳过，
 * 嵌套的 $( ... ) 必须递归计数。返回右括号之后的下标；未闭合时返回 0，
 * 由调用方报“缺少 )”。这里只做定位，不执行命令——真正的执行在 expand.c。
 */
static size_t scan_cmdsub(lx *L) {
    size_t j = L->i + 1;
    int depth = 1;
    while (L->s[j] && depth > 0) {
        char ch = L->s[j];
        if (ch == '\\' && L->s[j + 1]) {
            j += 2;
            continue;
        }
        if (ch == '\'') {
            j++;
            while (L->s[j] && L->s[j] != '\'') j++;
            if (L->s[j]) j++;
            continue;
        }
        if (ch == '"') {
            j++;
            while (L->s[j] && L->s[j] != '"') {
                if (L->s[j] == '\\' && L->s[j + 1]) j++;
                j++;
            }
            if (L->s[j]) j++;
            continue;
        }
        if (ch == '(') depth++;
        else if (ch == ')') {
            depth--;
            if (depth == 0) return j;
        }
        j++;
    }
    return (size_t)-1;
}

/* 处理 <(list) / >(list)：与 $() 共用括号配对扫描，但把整段内层命令保存成
 * 进程替换段，等 expand.c 在求值时创建命名管道并返回可打开的设备路径。
 * 只在未加引号的词法位置触发；引号内仍是普通字面量。 */
static void lex_procsub(lx *L, word *w) {
    char dir = (char)peek(L);
    size_t open = L->i + 1; /* points at '(' */
    lx tmp = *L;
    tmp.i = open;
    size_t close = scan_cmdsub(&tmp);
    if (close == (size_t)-1) {
        set_err(L, "syntax error: unexpected end of file while looking for `)'");
        return;
    }
    const char *start = L->s + open + 1;
    size_t len = close - (open + 1);
    int nonspace = 0;
    for (size_t k = 0; k < len; k++)
        if (!isspace((unsigned char)start[k])) { nonspace = 1; break; }
    if (!nonspace) {
        set_err(L, "syntax error near unexpected token `)'");
        L->i = close + 1;
        return;
    }
    char *inner = xstrndup(start, len);
    word_add_seg(w, dir == '<' ? SEG_PROCSUB_IN : SEG_PROCSUB_OUT, inner, 0);
    xfree(inner);
    L->i = close + 1;
}

/* 处理 $'...'：按 C 字符串规则解释转义，结果作为字面段写入 word。
 * 支持 \n \t \r \a \b \f \v \\ \' \" \xNN \NNN \uNNNN \UNNNNNNNN；
 * 未知转义保留反斜杠本身（与 bash 一致，宁可原样也不要静默吞字符）。
 * \x 与 \0NNN 的位数不足时按已读到的部分解释，不越过结尾引号。
 */
static void ansi_c_quote(lx *L, word *w) {
    L->i++; /* ' */
    strbuf b;
    sb_init(&b);
    while (peek(L) && peek(L) != '\'') {
        int c = peek(L);
        if (c != '\\') {
            sb_addc(&b, (char)c);
            L->i++;
            continue;
        }
        L->i++;
        int e = peek(L);
        if (!e) {
            set_err(L, "syntax error: unexpected end of file in $'...'");
            break;
        }
        L->i++;
        switch (e) {
        case 'n': sb_addc(&b, '\n'); break;
        case 't': sb_addc(&b, '\t'); break;
        case 'r': sb_addc(&b, '\r'); break;
        case 'a': sb_addc(&b, '\a'); break;
        case 'b': sb_addc(&b, '\b'); break;
        case 'f': sb_addc(&b, '\f'); break;
        case 'v': sb_addc(&b, '\v'); break;
        case 'e': sb_addc(&b, 27); break;
        case '\\': sb_addc(&b, '\\'); break;
        case '\'': sb_addc(&b, '\''); break;
        case '"': sb_addc(&b, '"'); break;
        case '0': case '1': case '2': case '3':
        case '4': case '5': case '6': case '7': {
            int v = e - '0';
            for (int k = 0; k < 2 && peek(L) >= '0' && peek(L) <= '7'; k++) {
                v = v * 8 + (peek(L) - '0');
                L->i++;
            }
            sb_addc(&b, (char)v);
            break;
        }
        case 'x': {
            int v = 0, any = 0;
            while (isxdigit(peek(L)) && any < 2) {
                int d = peek(L);
                v = v * 16 + (isdigit(d) ? d - '0' : (tolower(d) - 'a' + 10));
                L->i++;
                any++;
            }
            sb_addc(&b, (char)v);
            break;
        }
        default:
            sb_addc(&b, '\\');
            sb_addc(&b, (char)e);
            break;
        }
    }
    if (peek(L) == '\'') L->i++;
    else set_err(L, "syntax error: unterminated $'...'");
    word_add_lit(w, b.data ? b.data : "", b.len, 1);
    sb_free(&b);
}

/* 处理 $ 开头的展开段，按下一个字符分流：
 *   $'...'  → ansi_c_quote            （C 风格转义字面量）
 *   $"..."  → 正常双引号段，但允许 \" （gettext 兼容语法）
 *   $(( ))  → 算术段 SEG_ARITH       （内容原样保存，求值在 expand）
 *   $( )    → 命令替换 SEG_CMDSUB    （同样延迟到 expand 执行）
 *   ${...}  → 参数段 SEG_PARAM       （保留花括号内原文，交给 param_brace）
 *   $名字 / $1 / $? 等 → SEG_PARAM   （不带花括号的短形式）
 * 单独一个 $ 后面不是上述字符时，按字面量 $ 写入。
 * quoted 参数表示当前处于双引号内：此时 $ 仍然展开，但结果不再切分。
 */
static void handle_dollar(lx *L, word *w, int quoted) {
    L->i++; /* '$' */
    int c = peek(L);
    if (c == '\'' && !quoted) {
        ansi_c_quote(L, w);
        return;
    }
    if (c == '(' && L->s[L->i + 1] == '(') {
        /* $(( expr )): arithmetic, not a subshell */
        size_t j = L->i + 2;
        int depth = 0;
        while (L->s[j]) {
            if (L->s[j] == '(') depth++;
            else if (L->s[j] == ')') {
                if (depth == 0) break;
                depth--;
            }
            j++;
        }
        if (L->s[j] != ')' || L->s[j + 1] != ')') {
            set_err(L, "syntax error: unexpected end of file while looking for `))'");
            return;
        }
        char *inner = xstrndup(L->s + L->i + 2, j - (L->i + 2));
        word_add_seg(w, SEG_ARITH, inner, quoted);
        xfree(inner);
        L->i = j + 2;
        return;
    }
    if (c == '(') {
        size_t j = scan_cmdsub(L);
        if (j == (size_t)-1) {
            set_err(L, "syntax error: unexpected end of file while looking for `)'");
            return;
        }
        char *inner = xstrndup(L->s + L->i + 1, j - (L->i + 1));
        word_add_seg(w, SEG_CMDSUB, inner, quoted);
        xfree(inner);
        L->i = j + 1;
        return;
    }
    if (c == '{') {
        /* the body may contain nested braces, quotes and substitutions */
        size_t j = L->i + 1;
        int depth = 1;
        while (L->s[j] && depth) {
            char ch = L->s[j];
            if (ch == '\\' && L->s[j + 1]) {
                j += 2;
                continue;
            }
            if (ch == '\'') {
                j++;
                while (L->s[j] && L->s[j] != '\'') j++;
                if (L->s[j]) j++;
                continue;
            }
            if (ch == '"') {
                j++;
                while (L->s[j] && L->s[j] != '"') {
                    if (L->s[j] == '\\' && L->s[j + 1]) j++;
                    j++;
                }
                if (L->s[j]) j++;
                continue;
            }
            if (ch == '{') depth++;
            else if (ch == '}') {
                depth--;
                if (!depth) break;
            }
            j++;
        }
        if (!L->s[j]) {
            set_err(L, "syntax error: bad substitution");
            return;
        }
        size_t ilen = j - (L->i + 1);
        char *tagged = (char *)xmalloc(ilen + 3);
        tagged[0] = '{';
        memcpy(tagged + 1, L->s + L->i + 1, ilen);
        tagged[ilen + 1] = '}';
        tagged[ilen + 2] = 0;
        word_add_seg(w, SEG_PARAM, tagged, quoted);
        xfree(tagged);
        L->i = j + 1;
        return;
    }
    if (isalpha(c) || c == '_') {
        size_t start = L->i;
        while (isalnum(peek(L)) || peek(L) == '_') L->i++;
        char *name = xstrndup(L->s + start, L->i - start);
        word_add_seg(w, SEG_PARAM, name, quoted);
        xfree(name);
        return;
    }
    if (isdigit(c)) {
        char name[2] = {(char)c, 0};
        word_add_seg(w, SEG_PARAM, name, quoted);
        L->i++;
        return;
    }
    if (c && strchr("?$#@*!-", c)) {
        char name[2] = {(char)c, 0};
        word_add_seg(w, SEG_PARAM, name, quoted);
        L->i++;
        return;
    }
    word_add_lit(w, "$", 1, quoted);
}

/* 反引号命令替换：读到配对的反引号为止，段类型记为 SEG_CMDSUB。
 * 反引号内的 \\` \\\\ \\$ 要还原成 ` \ $，其余反斜杠保持原样（POSIX 规定），
 * 这一点与 $() 完全不同，不能共用同一条路径。嵌套反引号需要转义，
 * 因此这里只做单层扫描，内层交给执行阶段再解析。
 */
static void backtick_subst(lx *L, word *w, int quoted) {
    L->i++; /* '`' */
    strbuf b;
    sb_init(&b);
    while (peek(L) && peek(L) != '`') {
        int c = peek(L);
        if (c == '\\') {
            int n = peek2(L);
            if (n == '`' || n == '$' || n == '\\') {
                sb_addc(&b, (char)n);
                L->i += 2;
                continue;
            }
            sb_addc(&b, '\\');
            L->i++;
            continue;
        }
        sb_addc(&b, (char)c);
        L->i++;
    }
    if (!peek(L)) set_err(L, "syntax error: unexpected end of file while looking for '`'");
    else L->i++;
    word_add_seg(w, SEG_CMDSUB, sb_cstr(&b), quoted);
    sb_free(&b);
}

/* 读取一个“词”，直到遇到未转义的分隔符（空白、; | & ( ) < > 换行）。
 * 词的内部由若干 wseg 组成，段类型决定后续展开方式；引号只影响
 * “是否切分/是否 glob”，不会从文本里消失——所以 "a b" 是一个词，
 * 而 a\ b 也是一个词，但两者的 quoted 标记不同。
 * 花括号展开在这里之后做（lex 阶段末尾），保证 {a,b} 不会被拆成两个词。
 */
static word *lex_word(lx *L) {
    word *w = word_new();
    int at_start = 1;
    int had_quote = 0;
    for (;;) {
        int c = peek(L);
        if ((c == '<' || c == '>') && peek2(L) == '(') {
            lex_procsub(L, w);
            if (L->err) break;
            at_start = 0;
            continue;
        }
        if (at_delim(c)) break;
        if (c == '\'') {
            L->i++;
            had_quote = 1;
            size_t start = L->i;
            while (peek(L) && peek(L) != '\'') L->i++;
            if (!peek(L)) {
                set_err(L, "syntax error: unexpected end of file while looking for matching `''");
                break;
            }
            word_add_lit(w, L->s + start, L->i - start, 1);
            L->i++;
            at_start = 0;
            continue;
        }
        if (c == '"') {
            L->i++;
            had_quote = 1;
            int closed = 0;
            while (peek(L)) {
                int d = peek(L);
                if (d == '"') {
                    L->i++;
                    closed = 1;
                    break;
                }
                if (d == '\\') {
                    int nx = peek2(L);
                    if (nx == '$' || nx == '`' || nx == '"' || nx == '\\') {
                        char ch = (char)nx;
                        word_add_lit(w, &ch, 1, 1);
                        L->i += 2;
                    } else if (nx == '\n') {
                        L->i += 2;
                    } else {
                        word_add_lit(w, "\\", 1, 1);
                        L->i++;
                    }
                    continue;
                }
                if (d == '`') {
                    backtick_subst(L, w, 1);
                    continue;
                }
                if (d == '$') {
                    handle_dollar(L, w, 1);
                    continue;
                }
                size_t start = L->i;
                while (peek(L) && peek(L) != '"' && peek(L) != '\\' && peek(L) != '$' &&
                       peek(L) != '`')
                    L->i++;
                word_add_lit(w, L->s + start, L->i - start, 1);
            }
            if (!closed)
                set_err(L, "syntax error: unexpected end of file while looking for matching `\"'");
            at_start = 0;
            continue;
        }
        if (c == '\\') {
            if (peek2(L) == '\n') {
                L->i += 2;
                continue;
            }
            if (!peek2(L)) {
                L->i++;
                word_add_lit(w, "\\", 1, 1);
                continue;
            }
            char ch = (char)peek2(L);
            word_add_lit(w, &ch, 1, 1);
            L->i += 2;
            at_start = 0;
            continue;
        }
        if (c == '$') {
            handle_dollar(L, w, 0);
            at_start = 0;
            continue;
        }
        if (c == '`') {
            backtick_subst(L, w, 0);
            at_start = 0;
            continue;
        }
        if (c == '~' && at_start) {
            int nx = peek2(L);
            /* bash expands a bare '~' as well as '~/path'; only an actual user
               name (~user) is left alone, and this shell does not implement it */
            if (!(isalnum((unsigned char)nx) || nx == '_')) {
                word_add_seg(w, SEG_TILDE, "~", 0);
                L->i++;
                at_start = 0;
                continue;
            }
        }
        size_t start = L->i;
        while (!at_delim(peek(L)) && peek(L) != '\'' && peek(L) != '"' && peek(L) != '\\' &&
               peek(L) != '$' && peek(L) != '`')
            L->i++;
        if (L->i == start) {
            L->i++;
            continue;
        }
        word_add_lit(w, L->s + start, L->i - start, 0);
        at_start = 0;
    }
    if (!w->segs) {
        if (had_quote) {
            word_add_lit(w, "", 0, 1);
            return w;
        }
        word_free(w);
        return NULL;
    }
    return w;
}

/* --- brace expansion --------------------------------------------------- */

/* 解析 {a,b,c} 或 {1..5} / {a..e} / {01..10..2} 的花括号体。
 * 只有“含逗号”或“含合法的 .. 区间”才算展开，否则 {x} 保持字面量——
 * 这条规则让 find -exec {} \; 不被误伤。
 * 区间按数值或单字符递增；步长为 0 视为无效，返回 0 让调用方原样保留。
 * 结果追加到 out，顺序与 bash 一致（从左到右、由小到大或由大到小）。
 */
static int brace_alts(const char *body, size_t len, strvec *out) {
    char *text = xstrndup(body, len);
    int ok = 0;
    char *dots = strstr(text, "..");
    if (dots) {
        char *end1 = NULL, *end2 = NULL;
        errno = 0;
        long a = strtol(text, &end1, 10);
        int range_overflow = errno == ERANGE;
        errno = 0;
        long b = strtol(dots + 2, &end2, 10);
        range_overflow |= errno == ERANGE;
        if (!range_overflow && end1 == dots && end2) {
            /* {01..03} / {1..03}: 只要有一端带前导零，就按较宽的位数补零 */
            size_t w1 = (size_t)(end1 - text), w2 = (size_t)(end2 - (dots + 2));
            int zero_pad = ((w1 > 1 && text[0] == '0') ||
                            (w2 > 1 && dots[2] == '0'));
            int width = (int)(w1 > w2 ? w1 : w2);
            long step = 1;
            if (*end2) {
                if (end2[0] != '.' || end2[1] != '.' || !end2[2]) {
                    xfree(text);
                    return 0;
                }
                char *step_end = NULL;
                errno = 0;
                step = strtol(end2 + 2, &step_end, 10);
                if (errno == ERANGE || step_end == end2 + 2 || *step_end) {
                    xfree(text);
                    return 0;
                }
            }
            if (step == LONG_MIN) {
                xfree(text);
                return 0;
            }
            if (step < 0) step = -step;
            if (step == 0) step = 1;
            if (a <= b) {
                for (long v = a; v <= b;) {
                    char buf[32];
                    if (zero_pad && v >= 0)
                        snprintf(buf, sizeof(buf), "%0*ld", width, v);
                    else
                        snprintf(buf, sizeof(buf), "%ld", v);
                    sv_push(out, buf);
                    if (out->count > 100000 || v >= b || v > LONG_MAX - step) break;
                    v += step;
                }
            } else {
                for (long v = a; v >= b;) {
                    char buf[32];
                    if (zero_pad && v >= 0)
                        snprintf(buf, sizeof(buf), "%0*ld", width, v);
                    else
                        snprintf(buf, sizeof(buf), "%ld", v);
                    sv_push(out, buf);
                    if (out->count > 100000 || v <= b || v < LONG_MIN + step) break;
                    v -= step;
                }
            }
            ok = out->count > 0;
        } else if (len >= 4 && text[1] == '.' && text[2] == '.' && text[0] && text[3] &&
                   (len == 4 || (text[4] == '.' && text[5] == '.' && len > 6))) {
            int c1 = (unsigned char)text[0], c2 = (unsigned char)text[3];
            long step = 1;
            if (len > 6) {
                step = strtol(text + 6, NULL, 10);
                if (step == LONG_MIN) {
                    xfree(text);
                    return 0;
                }
                if (step < 0) step = -step;
                if (step == 0) step = 1;
            }
            if (c1 <= c2) {
                for (long c = c1; c <= c2;) {
                    char buf[2] = {(char)c, 0};
                    sv_push(out, buf);
                    if (out->count > 100000 || c >= c2 || c > LONG_MAX - step) break;
                    c += step;
                }
            } else {
                for (long c = c1; c >= c2;) {
                    char buf[2] = {(char)c, 0};
                    sv_push(out, buf);
                    if (out->count > 100000 || c <= c2 || c < LONG_MIN + step) break;
                    c -= step;
                }
            }
            ok = out->count > 0;
        }
    } 
    if (!ok) {
        /* No usable numeric/character range: fall back to comma splitting.
           `{a,b..c}` is a comma group, not an invalid range. */
        int depth = 0;
        const char *start = text;
        for (const char *p = text;; p++) {
            if (*p == '{') depth++;
            else if (*p == '}') depth--;
            else if ((*p == ',' && depth == 0) || !*p) {
                sv_push_own(out, xstrndup(start, (size_t)(p - start)));
                if (!*p) break;
                start = p + 1;
                continue;
            }
            if (!*p) break;
        }
        ok = out->count > 1;
    }
    xfree(text);
    return ok;
}

static word *word_clone_replacing(word *w, wseg *target, const char *alt) {
    word *nw = word_new();
    for (wseg *s = w->segs; s; s = s->next) {
        if (s == target) {
            const char *body = s->text ? astr_cstr(s->text) : "";
            const char *lb = strchr(body, '{');
            const char *rb = lb ? strchr(lb, '}') : NULL;
            if (!lb || !rb) {
                word_add_lit(nw, body, strlen(body), 0);
                continue;
            }
            word_add_lit(nw, body, (size_t)(lb - body), 0);
            word_add_lit(nw, alt, strlen(alt), 0);
            word_add_lit(nw, rb + 1, strlen(rb + 1), 0);
        } else if (s->kind == SEG_LIT) {
            const char *st = astr_cstr(s->text);
            word_add_lit(nw, st, strlen(st), s->quoted);
        } else {
            word_add_seg(nw, s->kind, astr_cstr(s->text), s->quoted);
        }
    }
    return nw;
}

/* Expand the first brace group found in an unquoted literal segment; recursion
 * handles {a,b}{c,d}. The result is a chain of words. */
static word *brace_expand_word(word *w) {
    for (wseg *s = w->segs; s; s = s->next) {
        if (s->kind != SEG_LIT || s->quoted || !s->text) continue;
        const char *lb = strchr(astr_cstr(s->text), '{');
        if (!lb) continue;
        const char *rb = strchr(lb + 1, '}');
        if (!rb) continue;
        strvec alts;
        sv_init(&alts);
        int ok = brace_alts(lb + 1, (size_t)(rb - lb - 1), &alts);
        if (!ok) {
            sv_free(&alts);
            continue;
        }
        word *head = NULL, *tail = NULL;
        for (size_t i = 0; i < alts.count; i++) {
            word *one = word_clone_replacing(w, s, alts.items[i]);
            word *sub = brace_expand_word(one);
            if (!sub) continue;
            if (tail) tail->next = sub;
            else head = sub;
            tail = sub;
            while (tail->next) tail = tail->next;
        }
        sv_free(&alts);
        word_free(w);
        return head;
    }
    return w;
}

/* --- here documents ---------------------------------------------------- */

typedef struct {
    token *tk;
    int strip;
    int need_word;
} hd_pending;

/* literal text of a word with the quotes removed (delimiters are simple) */
static char *word_literal(const word *w) {
    strbuf b;
    sb_init(&b);
    for (const wseg *s = w->segs; s; s = s->next)
        if (s->kind == SEG_LIT && s->text) sb_adds(&b, astr_cstr(s->text));
    return sb_steal(&b);
}

static int word_is_quoted(const word *w) {
    for (const wseg *s = w->segs; s; s = s->next)
        if (s->quoted) return 1;
    return 0;
}

/* an unquoted word that is exactly `kw` (reserved words cannot be quoted) */
static int word_is_kw(const word *w, const char *kw) {
    if (!w || word_is_quoted(w)) return 0;
    char *lit = word_literal(w);
    int eq = strcmp(lit, kw) == 0;
    xfree(lit);
    return eq;
}

/* `((` at command position opens an arithmetic command, and the header of
 * `for ((;;))` is one too. Both have to be captured whole: the operators inside
 * (`<`, `>`, `&&`, `;`) would otherwise be read as redirections and separators. */
static char *scan_arith(lx *L) {
    const char *s = L->s;
    size_t start = L->i + 2;
    size_t i = start;
    size_t depth = 0;
    while (s[i]) {
        char c = s[i];
        if (c == '\\' && s[i + 1]) {
            i += 2;
            continue;
        }
        if (c == '\'') {
            i++;
            while (s[i] && s[i] != '\'') i++;
            if (s[i]) i++;
            continue;
        }
        if (c == '"') {
            i++;
            while (s[i] && s[i] != '"') {
                if (s[i] == '\\' && s[i + 1]) i++;
                i++;
            }
            if (s[i]) i++;
            continue;
        }
        if (c == '(') {
            depth++;
            i++;
            continue;
        }
        if (c == ')') {
            if (depth == 0 && s[i + 1] == ')') {
                char *body = xstrndup(s + start, i - start);
                L->i = i + 2;
                return body;
            }
            if (depth) depth--;
            i++;
            continue;
        }
        i++;
    }
    set_err(L, "syntax error: unexpected end of file while looking for `))'");
    L->i = i;
    return NULL;
}

/* here-document 的正文收集。词法阶段已经记下每个 << 的定界符与是否 <<-，
 * 这一遍从当前行之后逐行读取，直到遇到“去掉行首 tab 后等于定界符”的行。
 * 定界符若在词法阶段被引号包过（如 <<'EOF'），正文不做任何展开；
 * 否则保留 $ 与反引号，交由 expand 在执行前处理。
 * 找不到定界符时报错并丢弃已收集的内容，不允许把半截 heredoc 交给执行层。
 */
static void collect_heredocs(lx *L, hd_pending *hds, int nhd) {
    for (int h = 0; h < nhd; h++) {
        if (hds[h].need_word) continue; /* `<<` without delimiter: already an error */
        token *tk = hds[h].tk;
        const char *delim = astr_cstr(tk->hd_delim);
        strbuf body;
        sb_init(&body);
        size_t dlen = strlen(delim);
        for (;;) {
            if (!L->s[L->i]) break;
            size_t start = L->i;
            while (L->s[L->i] && L->s[L->i] != '\n') L->i++;
            size_t end = L->i;
            const char *line = L->s + start;
            size_t len = end - start;
            /* CRLF script files: the CR belongs to the line ending, not the body */
            if (len && line[len - 1] == '\r') len--;
            size_t skip = 0;
            if (hds[h].strip)
                while (skip < len && line[skip] == '\t') skip++;
            if (len - skip == dlen && !strncmp(line + skip, delim, dlen)) {
                if (L->s[L->i] == '\n') L->i++;
                break;
            }
            sb_add(&body, line + skip, len - skip);
            sb_addc(&body, '\n');
            if (L->s[L->i] == '\n') L->i++;
        }
        astr_set_steal(&tk->heredoc, sb_steal(&body));
    }
}

static size_t scan_brace_block(const char *s, size_t i) {
    /* s[i] == '{'：跳过配对的 ${...}，引号内的花括号不算 */
    int depth = 1;
    int sq = 0, dq = 0;
    i++;
    while (s[i] && depth) {
        char ch = s[i];
        if (sq) {
            if (ch == '\'') sq = 0;
            i++;
            continue;
        }
        if (dq) {
            if (ch == '\\' && s[i + 1]) {
                i += 2;
                continue;
            }
            if (ch == '"') dq = 0;
            i++;
            continue;
        }
        if (ch == '\\' && s[i + 1]) {
            i += 2;
            continue;
        }
        if (ch == '\'') { sq = 1; i++; continue; }
        if (ch == '"') { dq = 1; i++; continue; }
        if (ch == '{') depth++;
        else if (ch == '}') {
            depth--;
            if (!depth) { i++; break; }
        }
        i++;
    }
    return i;
}

/* 扫描 `[[ ... ]]`，L->i 指向第一个 '['。返回内部表达式原文（调用方释放），
 * 并把 L->i 移到闭合 `]]` 之后；引号、${...}、$(...) 与反引号里的 `]]` 不算。 */
static char *scan_cond(lx *L) {
    size_t i = L->i + 2;
    size_t start = i;
    int sq = 0, dq = 0;
    while (L->s[i]) {
        char ch = L->s[i];
        if (sq) {
            if (ch == '\'') sq = 0;
            i++;
            continue;
        }
        if (dq) {
            if (ch == '\\' && L->s[i + 1]) { i += 2; continue; }
            if (ch == '"') { dq = 0; i++; continue; }
            if (ch == '`') {
                size_t j = i + 1;
                while (L->s[j] && L->s[j] != '`') {
                    if (L->s[j] == '\\' && L->s[j + 1]) j++;
                    j++;
                }
                i = L->s[j] ? j + 1 : j;
                continue;
            }
            if (ch == '$' && L->s[i + 1] == '(') {
                lx T = *L;
                T.i = i + 1;
                size_t j = scan_cmdsub(&T);
                i = j ? j : i + 2;
                continue;
            }
            if (ch == '$' && L->s[i + 1] == '{') {
                i = scan_brace_block(L->s, i + 1);
                continue;
            }
            i++;
            continue;
        }
        if (ch == '\\' && L->s[i + 1]) { i += 2; continue; }
        if (ch == '\'') { sq = 1; i++; continue; }
        if (ch == '"') { dq = 1; i++; continue; }
        if (ch == '`') {
            size_t j = i + 1;
            while (L->s[j] && L->s[j] != '`') {
                if (L->s[j] == '\\' && L->s[j + 1]) j++;
                j++;
            }
            i = L->s[j] ? j + 1 : j;
            continue;
        }
        if (ch == '$' && L->s[i + 1] == '{') {
            i = scan_brace_block(L->s, i + 1);
            continue;
        }
        if (ch == '$' && L->s[i + 1] == '(') {
            lx T = *L;
            T.i = i + 1;
            size_t j = scan_cmdsub(&T);
            i = j ? j : i + 2;
            continue;
        }
        if (ch == ']' && L->s[i + 1] == ']') {
            int prev_ok = (i == start) || isspace((unsigned char)L->s[i - 1]);
            char nx = L->s[i + 2];
            int next_ok = (nx == 0 || isspace((unsigned char)nx) || nx == ';' ||
                           nx == '&' || nx == '|' || nx == ')' || nx == '#');
            if (prev_ok && next_ok) {
                char *inner = xstrndup(L->s + start, i - start);
                L->i = i + 2;
                return inner;
            }
        }
        i++;
    }
    set_err(L, "syntax error: unexpected end of file while looking for `]]'");
    return NULL;
}

/* `arr=` / `arr+=` immediately followed by `(` starts a compound array
 * assignment.  The LHS word is a single unquoted literal ending in '='. */
static int array_lhs_word(const word *w) {
    if (!w || !w->segs || w->segs->next || w->segs->kind != SEG_LIT || w->segs->quoted ||
        !w->segs->text)
        return 0;
    const char *s = astr_cstr(w->segs->text);
    size_t n = strlen(s);
    if (n < 2 || s[n - 1] != '=') return 0;
    if (memchr(s, '[', n - 1)) return 0;
    return assign_lhs_parse(s, n - 1, NULL, NULL, NULL);
}

/* Inside `arr=(...)`, an element may start with `[subscript]=value` (the
 * subscript itself may contain expansions such as `[$i]`).  Split the element
 * word into ew->arr_key and the value part once we see the closing `]=`.
 * Words that do not carry this exact form stay ordinary element values. */
static void split_array_elem_key(word *ew) {
    if (!ew || ew->arr_key || !ew->segs || ew->segs->kind != SEG_LIT || ew->segs->quoted ||
        !ew->segs->text)
        return;
    const char *s0 = astr_cstr(ew->segs->text);
    if (s0[0] != '[') return;
    wseg *cs = NULL;
    const char *close = NULL;
    for (wseg *s = ew->segs; s && !cs; s = s->next) {
        if (s->kind != SEG_LIT || !s->text) continue;
        const char *t = astr_cstr(s->text);
        const char *p = (s == ew->segs) ? t + 1 : t;
        while (*p) {
            if (*p == ']' && p[1] == '=') {
                cs = s;
                close = p;
                break;
            }
            p++;
        }
    }
    if (!cs) return;
    const char *ct = astr_cstr(cs->text);

    word *key = word_new();
    if (cs == ew->segs) {
        if (close > s0 + 1) word_add_lit(key, s0 + 1, (size_t)(close - (s0 + 1)), ew->segs->quoted);
    } else {
        if (s0[1]) word_add_lit(key, s0 + 1, strlen(s0 + 1), ew->segs->quoted);
        for (wseg *s = ew->segs->next; s && s != cs; s = s->next)
            word_add_seg(key, s->kind, s->text ? astr_cstr(s->text) : NULL, s->quoted);
        if (close > ct) word_add_lit(key, ct, (size_t)(close - ct), cs->quoted);
    }
    if (!key->segs) {
        word_free(key);
        return; /* empty subscript: not the `[idx]=value` form */
    }

    word *val = word_new();
    const char *after = close + 2;
    if (*after) word_add_lit(val, after, strlen(after), cs->quoted);
    for (wseg *s = cs->next; s; s = s->next)
        word_add_seg(val, s->kind, s->text ? astr_cstr(s->text) : NULL, s->quoted);

    ew->arr_key = key;
    hnd old = (hnd)ew->segs;
    ew->segs = val->segs;
    ew->tail = val->tail;
    val->segs = NULL;
    val->tail = NULL;
    word_free(val);
    if (old) arc_release(old);
}

/* 词法入口：把一行（可以是多行脚本，内部按换行切）转换成 token 链表。
 * 运算符按最长匹配（&& || >> <<- <<& 2>&1 等），重定向的目标是一个词，
 * 关键字（if then else elif fi for while until do done case esac in function）
 * 只在“命令位置”识别，避免 echo if 被当成关键字。
 * 返回的 token 归调用方所有；出错时返回已解析部分并通过 errmsg 给出
 * 带行号的错误，parser 负责释放。
 */

token *lex_line(const char *line, char **errmsg) {
    lx L;
    L.s = line;
    L.i = 0;
    L.err = NULL;
    token *head = NULL, *tail = NULL;
    token *hd_redir = NULL;
    hd_pending hds[16];
    int nhd = 0;
    int cmd_start = 1; /* the next `((` would be an arithmetic command */
    int after_for = 0; /* the last word was `for`, so `((` is a for header */

#define EMIT(tk)                                                                 \
    do {                                                                         \
        token *emit_one_ = (tk);                                                 \
        int was_start_ = cmd_start;                                              \
        if (!head) head = emit_one_;                                             \
        else tail->next = emit_one_;                                             \
        tail = emit_one_;                                                        \
        int intro_ = was_start_ && emit_one_->type == T_WORD &&                  \
            (word_is_kw(emit_one_->w, "then") || word_is_kw(emit_one_->w, "do") ||\
             word_is_kw(emit_one_->w, "else") || word_is_kw(emit_one_->w, "elif") ||\
             word_is_kw(emit_one_->w, "if") || word_is_kw(emit_one_->w, "while") ||\
             word_is_kw(emit_one_->w, "until") ||                                 \
             word_is_kw(emit_one_->w, "!") || word_is_kw(emit_one_->w, "time"));  \
        cmd_start = intro_ ||                                                    \
                    (emit_one_->type == T_SEMI || emit_one_->type == T_AND ||    \
                     emit_one_->type == T_OR || emit_one_->type == T_AMP ||      \
                     emit_one_->type == T_LPAREN || emit_one_->type == T_LBRACE ||\
                     emit_one_->type == T_DSEMI || emit_one_->type == T_SEMIAMP ||\
                     emit_one_->type == T_DSEMIAMP);                             \
        after_for = (emit_one_->type == T_WORD && word_is_kw(emit_one_->w, "for")); \
    } while (0)

    for (;;) {
        while (peek(&L) == ' ' || peek(&L) == '\t' || peek(&L) == '\r') L.i++;
        if (peek(&L) == '\\' && peek2(&L) == '\n') {
            L.i += 2;
            continue;
        }
        int c = peek(&L);
        if (c == 0) {
            if (nhd) collect_heredocs(&L, hds, nhd);
            break;
        }
        if (c == '\n') {
            L.i++;
            if (nhd) {
                collect_heredocs(&L, hds, nhd);
                nhd = 0; /* the bodies are per line: never collect them twice */
                hd_redir = NULL;
            }
            EMIT(token_new(T_SEMI));
            continue;
        }
        if (c == '#') break;
        if (cmd_start && c == '[' && L.s[L.i + 1] == '[' &&
            at_delim((unsigned char)L.s[L.i + 2])) {
            char *inner = scan_cond(&L);
            if (!inner) break;
            token *tk = token_new(T_COND);
            astr_set_steal(&tk->cond, inner);
            EMIT(tk);
            continue;
        }
        if (c == '(' && peek2(&L) == '(' && (cmd_start || after_for)) {
            char *body = scan_arith(&L);
            if (!body) break;
            token *tk = token_new(T_ARITH);
            astr_set_steal(&tk->arith, body);
            EMIT(tk);
            continue;
        }
        if (c == '(') {
            L.i++;
            EMIT(token_new(T_LPAREN));
            continue;
        }
        if (c == ')') {
            L.i++;
            EMIT(token_new(T_RPAREN));
            continue;
        }
        if (c == ';') {
            L.i++;
            if (peek(&L) == ';') {
                L.i++;
                /* `;;&` is a case terminator, not `;;` followed by `&`. */
                if (peek(&L) == '&') {
                    L.i++;
                    EMIT(token_new(T_DSEMIAMP));
                } else {
                    EMIT(token_new(T_DSEMI));
                }
                continue;
            }
            if (peek(&L) == '&') {
                L.i++;
                EMIT(token_new(T_SEMIAMP));
                continue;
            }
            EMIT(token_new(T_SEMI));
            continue;
        }
        if (c == '|') {
            L.i++;
            if (peek(&L) == '|') {
                L.i++;
                EMIT(token_new(T_OR));
            } else {
                EMIT(token_new(T_PIPE));
            }
            continue;
        }
        if (c == '&') {
            if (peek2(&L) == '>') {
                L.i += 2;
                token *tk = token_new(T_REDIR);
                tk->rkind = R_BOTH;
                tk->fd = 1;
                EMIT(tk);
                continue;
            }
            L.i++;
            if (peek(&L) == '&') {
                L.i++;
                EMIT(token_new(T_AND));
            } else {
                EMIT(token_new(T_AMP));
            }
            continue;
        }
        /* `{` and `}` are reserved words, so only when they stand alone */
        if (c == '{' && at_delim(peek2(&L))) {
            L.i++;
            EMIT(token_new(T_LBRACE));
            continue;
        }
        if (c == '}' && at_delim(peek2(&L))) {
            L.i++;
            EMIT(token_new(T_RBRACE));
            continue;
        }
        int procsub_word = ((c == '<' || c == '>') && peek2(&L) == '(');
        if (!procsub_word && (c == '<' || c == '>' || isdigit(c))) {
            size_t save = L.i;
            int fd = -1;
            if (isdigit(c)) {
                unsigned val = 0;
                int overflow = 0;
                /* 先扫完整串数字再判断：`touch -t 202001020304.05` 或
                   `echo 1234567890123` 里超过 INT_MAX 的数字只是普通单词，
                   只有紧贴重定向符号时才需要当文件描述符号报错。 */
                while (isdigit(peek(&L))) {
                    unsigned digit = (unsigned)(peek(&L) - '0');
                    if (!overflow) {
                        if (val > ((unsigned)INT_MAX - digit) / 10u) overflow = 1;
                        else val = val * 10u + digit;
                    }
                    L.i++;
                }
                /* `123<(...)` 不是 fd 前缀重定向：数字与进程替换属于同一个词 */
                int followed_procsub = ((peek(&L) == '<' || peek(&L) == '>') &&
                                        peek2(&L) == '(');
                if ((!followed_procsub && peek(&L) != '<' && peek(&L) != '>')) {
                    L.i = save; /* plain word */
                } else if (followed_procsub) {
                    L.i = save; /* plain word + process substitution */
                } else if (overflow) {
                    set_err(&L, "file descriptor number is too large");
                    break;
                } else {
                    fd = (int)val;
                }
            }
            if (peek(&L) == '<' || peek(&L) == '>') {
                token *tk = token_new(T_REDIR);
                int op = peek(&L);
                L.i++;
                if (op == '<') {
                    tk->fd = fd < 0 ? 0 : fd;
                    if (peek(&L) == '<' && peek2(&L) == '<') { /* here string: <<< word */
                        L.i += 2;
                        tk->rkind = R_HERESTR;
                        EMIT(tk);
                        continue;
                    }
                    if (peek(&L) == '<') { /* here document */
                        L.i++;
                        int strip = 0;
                        if (peek(&L) == '-') {
                            strip = 1;
                            L.i++;
                        }
                        tk->rkind = R_HEREDOC;
                        EMIT(tk);
                        if (nhd < (int)(sizeof(hds) / sizeof(hds[0]))) {
                            hds[nhd].tk = tk;
                            hds[nhd].strip = strip;
                            hds[nhd].need_word = 1;
                            nhd++;
                            hd_redir = tk;
                        } else {
                            set_err(&L, "too many here documents on one line");
                        }
                        continue;
                    }
                    if (peek(&L) == '&') {
                        L.i++;
                        tk->rkind = R_DUP;
                        if (peek(&L) == '-') {
                            tk->target_fd = -1;
                            L.i++;
                        } else {
                            unsigned v = 0;
                            while (isdigit(peek(&L))) {
                                unsigned digit = (unsigned)(peek(&L) - '0');
                                if (v > ((unsigned)INT_MAX - digit) / 10u) {
                                    set_err(&L, "file descriptor number is too large");
                                    break;
                                }
                                v = v * 10u + digit;
                                L.i++;
                            }
                            tk->target_fd = (int)v;
                        }
                    } else if (peek(&L) == '>') { /* <> read/write */
                        L.i++;
                        tk->rkind = R_RDWR;
                    } else {
                        tk->rkind = R_IN;
                    }
                } else {
                    tk->fd = fd < 0 ? 1 : fd;
                    if (peek(&L) == '>') {
                        L.i++;
                        tk->rkind = R_APPEND;
                    } else if (peek(&L) == '|') { /* >| force clobber */
                        L.i++;
                        tk->rkind = R_CLOBBER;
                    } else if (peek(&L) == '&') {
                        L.i++;
                        tk->rkind = R_DUP;
                        if (peek(&L) == '-') {
                            tk->target_fd = -1;
                            L.i++;
                        } else {
                            unsigned v = 0;
                            while (isdigit(peek(&L))) {
                                unsigned digit = (unsigned)(peek(&L) - '0');
                                if (v > ((unsigned)INT_MAX - digit) / 10u) {
                                    set_err(&L, "file descriptor number is too large");
                                    break;
                                }
                                v = v * 10u + digit;
                                L.i++;
                            }
                            tk->target_fd = (int)v;
                        }
                    } else {
                        tk->rkind = R_OUT;
                    }
                }
                if (L.err) {
                    arc_release((hnd)tk);
                    break;
                }
                EMIT(tk);
                continue;
            }
        }
        size_t wstart = L.i;
        word *w = lex_word(&L);
        if (L.err) {
            word_free(w);
            break;
        }
        if (w) {
            /* a word right after `<<` is the delimiter, not a command word */
            if (hd_redir) {
                /* the delimiter is not an argument: keep it on the redirect */
                for (int h = 0; h < nhd; h++) {
                    if (hds[h].tk == hd_redir && hds[h].need_word) {
                        hds[h].need_word = 0;
                        hd_redir->hd_quoted = word_is_quoted(w);
                        astr_set_steal(&hd_redir->hd_delim, word_literal(w));
                        break;
                    }
                }
                word_free(w);
                hd_redir = NULL;
                continue;
            }
            /* `arr=(one two "three four")`: consume the parenthesized
               element list right here so the parser still sees one word. */
            if (array_lhs_word(w) && peek(&L) == '(') {
                L.i++;
                w->arr_lit = 1;
                word *eh = NULL, *et = NULL;
                for (;;) {
                    while (peek(&L) == ' ' || peek(&L) == '\t' || peek(&L) == '\r' ||
                           peek(&L) == '\n')
                        L.i++;
                    if (peek(&L) == '\\' && peek2(&L) == '\n') {
                        L.i += 2;
                        continue;
                    }
                    if (peek(&L) == 0) {
                        set_err(&L, "syntax error: unexpected end of file while looking for `)'");
                        break;
                    }
                    if (peek(&L) == ')') {
                        L.i++;
                        break;
                    }
                    if (peek(&L) == '#') {
                        while (peek(&L) && peek(&L) != '\n') L.i++;
                        continue;
                    }
                    size_t estart = L.i;
                    word *ew = lex_word(&L);
                    if (L.err) {
                        word_free(ew);
                        break;
                    }
                    if (!ew) {
                        if (L.i == estart) L.i++;
                        continue;
                    }
                    ew = brace_expand_word(ew);
                    while (ew) {
                        word *nx = ew->next;
                        ew->next = NULL;
                        split_array_elem_key(ew);
                        if (et) et->next = ew;
                        else eh = ew;
                        et = ew;
                        ew = nx;
                    }
                }
                w->arr_elems = eh;
                if (L.err) {
                    word_free(w);
                    break;
                }
            }
            w = brace_expand_word(w);
            for (word *one = w; one;) {
                word *next = one->next;
                one->next = NULL;
                token *tk = token_new(T_WORD);
                tk->w = one;
                EMIT(tk);
                one = next;
            }
        } else {
            if (L.i == wstart) break; /* no progress: give up on this line */
        }
    }
    EMIT(token_new(T_EOF));
#undef EMIT
    if (L.err) {
        token_free(head);
        if (errmsg) *errmsg = L.err;
        else xfree(L.err);
        return NULL;
    }
    return head;
}
