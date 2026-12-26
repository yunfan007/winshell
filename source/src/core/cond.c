/* ============================================================================
 * cond.c — `[[ expression ]]` 条件表达式
 *
 * 词法器把 [[ ... ]] 整体捕获为状态字面文本，本文件负责运行期求值：
 *   - 逻辑：|| && ! 与圆括号分组（短路只在结果上，表达式仍完整解析）
 *   - 字符串：== = !=（右侧按通配模式，带引号部分按字面）、< >、=~
 *   - 数值：-eq -ne -lt -le -gt -ge（两侧按算术表达式求值）
 *   - 文件：-e -f -d -L/-h -s -r -w -x/-z -n/-v，以及 -ef/-nt/-ot
 *
 * 关键语义与 bash 对齐：[[ ]] 内的操作数不做分词与文件名展开；右侧模式里
 * 被单引号/双引号包住或反斜杠转义的字符视为字面字符。展开直接调用
 * expand.c 的 param_expand_text / shell_capture 与 arith_eval。
 * ==========================================================================*/
#include "shell.h"
#include "regex.h"
#include <ctype.h>

typedef struct {
    shell *sh;
    const char *p;
    int err;
    int reported;
} condp;

static void cp_skip(condp *c) {
    while (*c->p && isspace((unsigned char)*c->p)) c->p++;
}

static const char *skip_parens_c(const char *p) {
    /* p 指向 '('；返回配对 ')' 之后的位置（未闭合则返回字符串末尾） */
    int depth = 0;
    int sq = 0, dq = 0;
    while (*p) {
        char ch = *p;
        if (sq) {
            if (ch == '\'') sq = 0;
            p++;
            continue;
        }
        if (dq) {
            if (ch == '\\' && p[1]) { p += 2; continue; }
            if (ch == '"') dq = 0;
            p++;
            continue;
        }
        if (ch == '\\' && p[1]) { p += 2; continue; }
        if (ch == '\'') { sq = 1; p++; continue; }
        if (ch == '"') { dq = 1; p++; continue; }
        if (ch == '(') depth++;
        else if (ch == ')') {
            depth--;
            p++;
            if (depth <= 0) return p;
            continue;
        }
        p++;
    }
    return p;
}

static const char *skip_braces_c(const char *p) {
    /* p 指向 '{'；返回配对 '}' 之后的位置 */
    int depth = 0;
    int sq = 0, dq = 0;
    while (*p) {
        char ch = *p;
        if (sq) {
            if (ch == '\'') sq = 0;
            p++;
            continue;
        }
        if (dq) {
            if (ch == '\\' && p[1]) { p += 2; continue; }
            if (ch == '"') dq = 0;
            p++;
            continue;
        }
        if (ch == '\\' && p[1]) { p += 2; continue; }
        if (ch == '\'') { sq = 1; p++; continue; }
        if (ch == '"') { dq = 1; p++; continue; }
        if (ch == '{') depth++;
        else if (ch == '}') {
            depth--;
            p++;
            if (depth <= 0) return p;
            continue;
        }
        p++;
    }
    return p;
}

/* mode: 0 普通字符串；1 通配模式；2 扩展正则（ERE） */
static void cond_esc_char(strbuf *b, char ch, int mode) {
    if (mode == 1) {
        if (ch && strchr("*?[\\]", ch)) sb_addc(b, '\\');
    } else if (mode == 2) {
        if (ch && strchr("\\.^$[]()|*+?{}", ch)) sb_addc(b, '\\');
    }
    sb_addc(b, ch);
}

static void cond_esc_text(strbuf *b, const char *s, size_t n, int mode) {
    for (size_t i = 0; i < n; i++) cond_esc_char(b, s[i], mode);
}

static void cond_add_val(strbuf *b, const char *val, int mode, int quoted) {
    if (!val) return;
    if (quoted) cond_esc_text(b, val, strlen(val), mode);
    else sb_adds(b, val);
}

static void cond_scan_seg(shell *sh, const char **pp, strbuf *out, int mode, int in_dq) {
    const char *p = *pp;
    while (*p) {
        if (in_dq && *p == '"') {
            p++;
            *pp = p;
            return;
        }
        if (*p == '\'' && !in_dq) {
            p++;
            const char *st = p;
            while (*p && *p != '\'') p++;
            cond_esc_text(out, st, (size_t)(p - st), mode);
            if (*p == '\'') p++;
            continue;
        }
        if (*p == '"' && !in_dq) {
            p++;
            cond_scan_seg(sh, &p, out, mode, 1);
            continue;
        }
        if (*p == '\\' && p[1]) {
            if (p[1] == '\n') { p += 2; continue; }
            cond_esc_char(out, p[1], mode);
            p += 2;
            continue;
        }
        if (*p == '`') {
            p++;
            const char *st = p;
            while (*p && *p != '`') {
                if (*p == '\\' && p[1]) p += 2;
                else p++;
            }
            char *inner = xstrndup(st, (size_t)(p - st));
            if (*p == '`') p++;
            char *cap = NULL;
            shell_capture(sh, inner, &cap);
            xfree(inner);
            cond_add_val(out, cap ? cap : "", mode, in_dq);
            xfree(cap);
            continue;
        }
        if (*p == '$') {
            p++;
            if (*p == '{') {
                const char *st = p;
                p = skip_braces_c(p);
                char *inner = xstrndup(st, (size_t)(p - st));
                char *val = param_expand_text(sh, inner);
                xfree(inner);
                cond_add_val(out, val ? val : "", mode, in_dq);
                xfree(val);
                continue;
            }
            if (*p == '(' && p[1] == '(') {
                const char *st = p + 2;
                const char *q = st;
                int depth = 0;
                while (*q) {
                    if (*q == '(') depth++;
                    else if (*q == ')') {
                        if (depth == 0 && q[1] == ')') break;
                        if (depth > 0) depth--;
                    }
                    q++;
                }
                char *expr = xstrndup(st, (size_t)(q - st));
                long long v = 0;
                if (arith_eval(sh, expr, &v) == 0) {
                    char num[32];
                    snprintf(num, sizeof(num), "%lld", v);
                    cond_add_val(out, num, mode, in_dq);
                } else {
                    errf("winshell: [[: %s: syntax error in expression\n", expr);
                }
                xfree(expr);
                p = (*q == ')') ? q + 2 : q;
                continue;
            }
            if (*p == '(') {
                const char *q = skip_parens_c(p);
                size_t inner_len = (size_t)(q - p);
                if (inner_len >= 2 && p[inner_len - 1] == ')') inner_len -= 2;
                else if (inner_len >= 1) inner_len -= 1;
                char *inner = xstrndup(p + 1, inner_len);
                char *cap = NULL;
                shell_capture(sh, inner, &cap);
                xfree(inner);
                cond_add_val(out, cap ? cap : "", mode, in_dq);
                xfree(cap);
                p = q;
                continue;
            }
            if (*p == '\'' && !in_dq) {
                p++;
                strbuf tmp;
                sb_init(&tmp);
                while (*p && *p != '\'') {
                    if (*p == '\\' && p[1]) {
                        p++;
                        switch (*p) {
                        case 'n': sb_addc(&tmp, '\n'); break;
                        case 't': sb_addc(&tmp, '\t'); break;
                        case 'r': sb_addc(&tmp, '\r'); break;
                        case '\\': sb_addc(&tmp, '\\'); break;
                        case '\'': sb_addc(&tmp, '\''); break;
                        default: sb_addc(&tmp, *p); break;
                        }
                        p++;
                    } else {
                        sb_addc(&tmp, *p++);
                    }
                }
                if (*p == '\'') p++;
                cond_add_val(out, sb_cstr(&tmp), mode, 1);
                sb_free(&tmp);
                continue;
            }
            if (isalpha((unsigned char)*p) || *p == '_') {
                const char *st = p;
                while (isalnum((unsigned char)*p) || *p == '_') p++;
                char *name = xstrndup(st, (size_t)(p - st));
                char *val = param_expand_text(sh, name);
                xfree(name);
                cond_add_val(out, val ? val : "", mode, in_dq);
                xfree(val);
                continue;
            }
            if (isdigit((unsigned char)*p) || (*p && strchr("?$#@*!-", *p))) {
                char nm[2] = {*p, 0};
                p++;
                char *val = param_expand_text(sh, nm);
                cond_add_val(out, val ? val : "", mode, in_dq);
                xfree(val);
                continue;
            }
            if (in_dq) cond_esc_char(out, '$', mode);
            else sb_addc(out, '$');
            continue;
        }
        if (in_dq) cond_esc_char(out, *p, mode);
        else sb_addc(out, *p);
        p++;
    }
    *pp = p;
}

static char *cond_expand_raw(shell *sh, const char *raw, int mode) {
    strbuf out;
    sb_init(&out);
    const char *p = raw ? raw : "";
    if (p[0] == '~' && (p[1] == '\0' || p[1] == '/')) {
        const char *h = var_get(&sh->vars, "HOME");
        if (h) cond_add_val(&out, h, mode, 1);
        p++;
    }
    cond_scan_seg(sh, &p, &out, mode, 0);
    return sb_steal(&out);
}

/* 读一个条件词：到未引用的空白、&&、|| 为止；引号与 $( ) ${ } 内的空白保留。 */
static char *cp_read_word(condp *c) {
    cp_skip(c);
    const char *s = c->p;
    const char *p = s;
    int sq = 0, dq = 0;
    while (*p) {
        char ch = *p;
        if (sq) {
            if (ch == '\'') sq = 0;
            p++;
            continue;
        }
        if (dq) {
            if (ch == '\\' && p[1]) { p += 2; continue; }
            if (ch == '"') { dq = 0; p++; continue; }
            if (ch == '`') {
                p++;
                while (*p && *p != '`') {
                    if (*p == '\\' && p[1]) p += 2;
                    else p++;
                }
                if (*p == '`') p++;
                continue;
            }
            if (ch == '$' && p[1] == '(') { p = skip_parens_c(p + 1); continue; }
            if (ch == '$' && p[1] == '{') { p = skip_braces_c(p + 1); continue; }
            p++;
            continue;
        }
        if (ch == '\\' && p[1]) { p += 2; continue; }
        if (ch == '\'') { sq = 1; p++; continue; }
        if (ch == '"') { dq = 1; p++; continue; }
        if (ch == '`') {
            p++;
            while (*p && *p != '`') {
                if (*p == '\\' && p[1]) p += 2;
                else p++;
            }
            if (*p == '`') p++;
            continue;
        }
        if (ch == '$' && p[1] == '(') { p = skip_parens_c(p + 1); continue; }
        if (ch == '$' && p[1] == '{') { p = skip_braces_c(p + 1); continue; }
        if (isspace((unsigned char)ch)) break;
        if (ch == '&' && p[1] == '&') break;
        if (ch == '|' && p[1] == '|') break;
        p++;
    }
    if (p == s) return NULL;
    c->p = p;
    return xstrndup(s, (size_t)(p - s));
}

static int cp_unary_op(const char *w) {
    if (!w || w[0] != '-' || !w[1] || w[2]) return 0;
    return strchr("abcdefghkLnoNOprsStuvwxzRG", w[1]) != NULL;
}

static int cp_option_on(shell *sh, const char *opt) {
    if (strcmp(opt, "errexit") == 0) return sh->errexit;
    if (strcmp(opt, "nounset") == 0) return sh->nounset;
    if (strcmp(opt, "pipefail") == 0) return sh->pipefail;
    if (strcmp(opt, "xtrace") == 0) return sh->trace;
    if (strcmp(opt, "noexec") == 0) return sh->noexec;
    return 0;
}

static int cp_file_open_time(const char *path, int *exists, FILETIME *ft) {
    wchar_t *wp = path_to_win(path);
    if (!wp) return 0;
    HANDLE h = CreateFileW(wp, FILE_READ_ATTRIBUTES,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                           OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
    xfree(wp);
    if (h == INVALID_HANDLE_VALUE) {
        *exists = 0;
        return 0;
    }
    *exists = 1;
    int ok = GetFileTime(h, NULL, NULL, ft) != 0;
    CloseHandle(h);
    return ok;
}

static int cp_file_same(const char *a, const char *b) {
    wchar_t *wa = path_to_win(a), *wb = path_to_win(b);
    HANDLE ha = INVALID_HANDLE_VALUE, hb = INVALID_HANDLE_VALUE;
    if (wa)
        ha = CreateFileW(wa, FILE_READ_ATTRIBUTES,
                         FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                         OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
    if (wb)
        hb = CreateFileW(wb, FILE_READ_ATTRIBUTES,
                         FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                         OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
    xfree(wa);
    xfree(wb);
    int same = 0;
    if (ha != INVALID_HANDLE_VALUE && hb != INVALID_HANDLE_VALUE) {
        BY_HANDLE_FILE_INFORMATION ia, ib;
        if (GetFileInformationByHandle(ha, &ia) && GetFileInformationByHandle(hb, &ib))
            same = ia.dwVolumeSerialNumber == ib.dwVolumeSerialNumber &&
                   ia.nFileIndexHigh == ib.nFileIndexHigh &&
                   ia.nFileIndexLow == ib.nFileIndexLow;
    }
    if (ha != INVALID_HANDLE_VALUE) CloseHandle(ha);
    if (hb != INVALID_HANDLE_VALUE) CloseHandle(hb);
    return same;
}

static int cp_unary(condp *c, const char *op, const char *arg) {
    if (strcmp(op, "-z") == 0) return arg[0] == '\0';
    if (strcmp(op, "-n") == 0) return arg[0] != '\0';
    if (strcmp(op, "-v") == 0) return var_get(&c->sh->vars, arg) != NULL;
    if (strcmp(op, "-R") == 0) return var_is_nameref(&c->sh->vars, arg);
    if (strcmp(op, "-o") == 0) return cp_option_on(c->sh, arg);
    if (strcmp(op, "-t") == 0) return 0;
    if (strchr("abcdefghkLnprsxSOG", op[1]) != NULL)
        return shell_test_file(op, arg);
    return 0;
}

static int cp_binop(condp *c, char *op, size_t n) {
    cp_skip(c);
    const char *p = c->p;
    static const char *const sym2[] = {"==", "!=", "=~", NULL};
    for (int i = 0; sym2[i]; i++) {
        if (strncmp(p, sym2[i], 2) == 0) {
            snprintf(op, n, "%s", sym2[i]);
            c->p = p + 2;
            return 1;
        }
    }
    if (*p == '=' || *p == '<' || *p == '>') {
        op[0] = *p;
        op[1] = 0;
        c->p = p + 1;
        return 1;
    }
    static const char *const word_ops[] = {"-eq", "-ne", "-lt", "-le", "-gt", "-ge",
                                           "-ef", "-nt", "-ot", NULL};
    for (int i = 0; word_ops[i]; i++) {
        size_t l = strlen(word_ops[i]);
        if (strncmp(p, word_ops[i], l) == 0 && !(isalnum((unsigned char)p[l]) || p[l] == '_')) {
            snprintf(op, n, "%s", word_ops[i]);
            c->p = p + l;
            return 1;
        }
    }
    return 0;
}

static int cp_boundary(condp *c) {
    cp_skip(c);
    if (*c->p == '\0' || *c->p == ')') return 1;
    if ((c->p[0] == '&' && c->p[1] == '&') || (c->p[0] == '|' && c->p[1] == '|')) return 1;
    return 0;
}

static int cp_eval_bin(condp *c, const char *lhs, const char *op, const char *rhs_raw) {
    shell *sh = c->sh;
    if (strcmp(op, "==") == 0 || strcmp(op, "=") == 0 || strcmp(op, "!=") == 0) {
        char *pat = cond_expand_raw(sh, rhs_raw, 1);
        int m = sh_pat_match(pat, lhs);
        xfree(pat);
        return op[0] == '!' ? !m : m;
    }
    if (strcmp(op, "=~") == 0) {
        char *pat = cond_expand_raw(sh, rhs_raw, 2);
        regex *re = re_compile(pat, 1, 0);
        if (!re) {
            errf("winshell: [[: %s: invalid regular expression\n", pat);
            c->err = 1;
            c->reported = 1;
            xfree(pat);
            return 0;
        }
        re_match mm[10];
        int hit = re_search(re, lhs, strlen(lhs), 0, mm, 10);
        re_free(re);
        xfree(pat);
        return hit;
    }
    char *rhs = cond_expand_raw(sh, rhs_raw, 0);
    int result = 0;
    if (strcmp(op, "<") == 0) result = strcmp(lhs, rhs) < 0;
    else if (strcmp(op, ">") == 0) result = strcmp(lhs, rhs) > 0;
    else if (strcmp(op, "-eq") == 0 || strcmp(op, "-ne") == 0 || strcmp(op, "-lt") == 0 ||
             strcmp(op, "-le") == 0 || strcmp(op, "-gt") == 0 || strcmp(op, "-ge") == 0) {
        long long lv = 0, rv = 0;
        if (arith_eval(sh, lhs, &lv) != 0 || arith_eval(sh, rhs, &rv) != 0) {
            errf("winshell: [[: %s: syntax error in expression\n", lhs);
            c->err = 1;
            c->reported = 1;
            result = 0;
        } else if (strcmp(op, "-eq") == 0) result = lv == rv;
        else if (strcmp(op, "-ne") == 0) result = lv != rv;
        else if (strcmp(op, "-lt") == 0) result = lv < rv;
        else if (strcmp(op, "-le") == 0) result = lv <= rv;
        else if (strcmp(op, "-gt") == 0) result = lv > rv;
        else result = lv >= rv;
    } else if (strcmp(op, "-ef") == 0) {
        result = cp_file_same(lhs, rhs);
    } else if (strcmp(op, "-nt") == 0 || strcmp(op, "-ot") == 0) {
        int ea = 0, eb = 0;
        FILETIME ta, tb;
        memset(&ta, 0, sizeof(ta));
        memset(&tb, 0, sizeof(tb));
        cp_file_open_time(lhs, &ea, &ta);
        cp_file_open_time(rhs, &eb, &tb);
        int cmp = 0;
        if (ea && eb) cmp = CompareFileTime(&ta, &tb);
        else if (!ea && !eb) cmp = 0;
        else if (!ea) cmp = -1;
        else cmp = 1;
        result = (op[1] == 'n') ? (cmp > 0) : (cmp < 0);
    }
    xfree(rhs);
    return result;
}

static int cp_parse_or(condp *c);
static int cp_parse_and(condp *c);

static int cp_primary(condp *c) {
    cp_skip(c);
    if (c->err) return 0;
    if (*c->p == '\0') {
        c->err = 1;
        return 0;
    }
    if (*c->p == '(') {
        c->p++;
        int v = cp_parse_or(c);
        cp_skip(c);
        if (*c->p == ')') c->p++;
        else c->err = 1;
        return v;
    }
    char *lhs_raw = cp_read_word(c);
    if (!lhs_raw) {
        c->err = 1;
        return 0;
    }
    if (cp_unary_op(lhs_raw)) {
        char *arg_raw = cp_read_word(c);
        if (!arg_raw) {
            c->err = 1;
            xfree(lhs_raw);
            return 0;
        }
        char *arg = cond_expand_raw(c->sh, arg_raw, 0);
        int result = cp_unary(c, lhs_raw, arg);
        xfree(arg);
        xfree(arg_raw);
        xfree(lhs_raw);
        if (!cp_boundary(c)) c->err = 1;
        return result;
    }
    char *lhs = cond_expand_raw(c->sh, lhs_raw, 0);
    xfree(lhs_raw);
    char op[8];
    int result = 0;
    if (cp_binop(c, op, sizeof(op))) {
        char *rhs_raw = cp_read_word(c);
        if (!rhs_raw) {
            c->err = 1;
            xfree(lhs);
            return 0;
        }
        result = cp_eval_bin(c, lhs, op, rhs_raw);
        xfree(rhs_raw);
        if (!c->err && !cp_boundary(c)) c->err = 1;
    } else {
        result = lhs[0] != '\0';
        if (!cp_boundary(c)) c->err = 1;
    }
    xfree(lhs);
    return result;
}

static int cp_parse_not(condp *c) {
    cp_skip(c);
    if (*c->p == '!' && (c->p[1] == '\0' || isspace((unsigned char)c->p[1]) ||
                         c->p[1] == '(')) {
        c->p++;
        return !cp_parse_not(c);
    }
    return cp_primary(c);
}

static int cp_parse_and(condp *c) {
    int v = cp_parse_not(c);
    while (!c->err) {
        cp_skip(c);
        if (c->p[0] == '&' && c->p[1] == '&') {
            c->p += 2;
            int r = cp_parse_not(c);
            v = v && r;
        } else break;
    }
    return v;
}

static int cp_parse_or(condp *c) {
    int v = cp_parse_and(c);
    while (!c->err) {
        cp_skip(c);
        if (c->p[0] == '|' && c->p[1] == '|') {
            c->p += 2;
            int r = cp_parse_and(c);
            v = v || r;
        } else break;
    }
    return v;
}

int cond_eval(shell *sh, const char *expr) {
    condp c;
    c.sh = sh;
    c.p = expr ? expr : "";
    c.err = 0;
    c.reported = 0;
    cp_skip(&c);
    if (*c.p == '\0') return 1; /* [[ ]] 为假 */
    int v = cp_parse_or(&c);
    cp_skip(&c);
    if (*c.p != '\0') c.err = 1;
    if (c.err) {
        if (!c.reported)
            errf("winshell: [[: syntax error in conditional expression\n");
        return 2;
    }
    return v ? 0 : 1;
}