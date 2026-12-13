/* ============================================================================
 * expand.c — 展开顺序：花括号 → 波浪号 → 参数/变量/命令/算术 → 字段切分 → 通配
 *
 * 这个顺序不是随便定的，它决定 `x="a b"; echo $x` 与 `echo "$x"` 的差别，
 * 也决定 `${v#pat}`、`$(cmd)`、`$((1+2))` 谁能出现在谁里面。实现上按单词
 * 逐段扫描（word segment），每段保留“是否被引号保护”的信息，最后再决定
 * 是否做字段切分与 glob。
 *
 * 约定
 *   - 双引号内：变量/命令/算术展开，但不切分、不 glob；
 *   - 单引号内：一律字面量；
 *   - 未加引号的展开结果要按 IFS 切分，切分后的每一段再尝试 glob；
 *   - 展开失败要保留原文并报错，不能把半截字符串丢给执行层。
 *
 * 相关文档：《技术说明书》5.6 节。
 * ==========================================================================*/
#include "shell.h"
#include <ctype.h>

static char *expand_pattern(shell *sh, const char *text);

/* POSIX field splitting: the characters of $IFS decide where fields end.
 * Whitespace IFS characters (space/tab/newline) collapse into one separator and
 * are dropped at both ends; any other IFS character always ends a field, so
 * `IFS=:; x=":a:"` yields an empty field, then "a", then another empty one. */
static const char *ifs_string(shell *sh) {
    const char *ifs = var_get(&sh->vars, "IFS");
    return ifs ? ifs : " \t\n";
}

static int ifs_is_ws(char c) { return c == ' ' || c == '\t' || c == '\n'; }

static void flush_cur(strbuf *cur, strvec *res, int *started) {
    if (!*started) return;
    sv_push_own(res, sb_steal(cur));
    *started = 0;
}

/* append text as (possibly several) fields, flushing between them */
static void add_fields(strbuf *cur, strvec *res, int *started, const char *text,
                       const char *ifs) {
    if (!*ifs) { /* IFS='' turns field splitting off entirely */
        if (*text) {
            sb_adds(cur, text);
            *started = 1;
        }
        return;
    }
    size_t n = strlen(text);
    size_t i = 0;
    while (i < n) {
        while (i < n && ifs_is_ws(text[i]) && strchr(ifs, text[i])) i++;
        if (i >= n) break;
        size_t s = i;
        while (i < n) {
            char c = text[i];
            if (ifs_is_ws(c) && strchr(ifs, c)) break;
            if (!ifs_is_ws(c) && strchr(ifs, c)) break;
            i++;
        }
        sb_add(cur, text + s, i - s);
        *started = 1;
        if (i >= n) break;
        flush_cur(cur, res, started);
        if (!ifs_is_ws(text[i])) {
            i++; /* non-whitespace delimiter: the next field may be empty */
            continue;
        }
        while (i < n && ifs_is_ws(text[i]) && strchr(ifs, text[i])) i++;
        if (i < n && !ifs_is_ws(text[i]) && strchr(ifs, text[i])) {
            /* `a :b` — the delimiter still separates two non-empty fields */
            i++;
        }
    }
}

/* 单遍文本展开：扫描 $ 与反引号，把变量、命令替换、算术求值的结果拼回去。
 * 与 lex 的分工：lex 只切段，这里才真正取值、执行 $( ) 、计算 $(( ))。
 * 展开结果可能再次包含 $（如 v='$HOME'），因此按“展开结果不再递归展开”
 * 处理——这是 bash 的行为，也避免了自引用导致的无限递归。
 * 命令替换的输出会去掉末尾所有换行（POSIX 规定），中间换行保留。
 */
static char *expand_raw(shell *sh, const char *text);

static char *num_str(long v) {
    char buf[32];
    snprintf(buf, sizeof(buf), "%ld", v);
    return xstrdup(buf);
}

/* --- name/value plumbing ------------------------------------------------ */

/* A parameter name is an identifier, a positional index, or one of the special
 * parameters. `p` points just past the name; `simple` marks the one-character
 * specials so callers know no `${...}` operator can follow them. */
static const char *read_param_name(const char *p, char *out, size_t cap, int *positional) {
    *positional = 0;
    if (isalpha((unsigned char)*p) || *p == '_') {
        size_t i = 0;
        while ((isalnum((unsigned char)*p) || *p == '_') && i + 1 < cap) out[i++] = *p++;
        out[i] = 0;
        return p;
    }
    if (isdigit((unsigned char)*p)) {
        size_t i = 0;
        while (isdigit((unsigned char)*p) && i + 1 < cap) out[i++] = *p++;
        out[i] = 0;
        *positional = 1;
        return p;
    }
    if (*p && strchr("?$#@*!-", *p)) {
        out[0] = *p++;
        out[1] = 0;
        return p;
    }
    out[0] = 0;
    return p;
}

/* `set -u`: using the value of an unset parameter is fatal. bash prints
 * `name: unbound variable` and exits a non-interactive shell with 127, which is
 * what `${v:?}` already does, so the two share one exit path. */
static int nounset_hit(shell *sh, const char *name) {
    if (!sh->nounset) return 0;
    errf("%s: %s: unbound variable\n",
         sh->script_name ? sh->script_name : "winshell", name);
    sh->exit_requested = 1;
    sh->exit_code = 127;
    return 1;
}

/* value of a parameter, NULL when unset (a set-but-empty variable yields "") */
static char *param_value(shell *sh, const char *name, int positional) {
    if (positional) {
        long idx = strtol(name, NULL, 10);
        if (idx == 0) return xstrdup(sh->script_name ? sh->script_name : "winshell");
        if (idx >= 1 && (size_t)idx <= sh->args.count) return xstrdup(sh->args.items[idx - 1]);
        return NULL;
    }
    if (name[0] && !name[1]) {
        switch (name[0]) {
        case '?': return num_str(sh->last_status);
        case '$': return num_str(sh->pid);
        case '#': return num_str((long)sh->args.count);
        case '!': return num_str(sh->last_bg_pid);
        case '-': return xstrdup("hB");
        case '*':
        case '@': {
            strvec v;
            sv_init(&v);
            strbuf b;
            sb_init(&b);
            const char *ifs = var_get(&sh->vars, "IFS");
            char sep = (ifs && *ifs) ? *ifs : ((ifs && !*ifs) ? 0 : ' ');
            for (size_t i = 0; i < sh->args.count; i++) {
                if (i && sep) sb_addc(&b, sep);
                sb_adds(&b, sh->args.items[i]);
            }
            char *r = sb_steal(&b);
            sv_free(&v);
            return r;
        }
        default: break;
        }
    }
    const char *v = var_get(&sh->vars, name);
    return v ? xstrdup(v) : NULL;
}

/* ${v#pat} ${v##pat} ${v%pat} ${v%%pat} 的实现。
 * # 从左、% 从右；单个符号是最短匹配，双写是最长匹配。
 * 做法是对每个候选切点调用 pat_match：从左删除时枚举前缀长度（短→长 或
 * 长→短），从右删除时枚举后缀长度。只做字节级匹配，不跨 UTF-8 码点切断，
 * 因此中文变量不会被截出半个字符。
 */

static char *op_trim(shell *sh, const char *val, char op, const char *pat) {
    int remove_longest = 0;
    if (pat[0] == op) {
        remove_longest = 1;
        pat++;
    }
    char *epat = expand_pattern(sh, pat);
    char *out = NULL;
    if (op == '#') {
        int k = sh_pat_prefix(epat, val, remove_longest);
        out = xstrdup(k > 0 ? val + k : val);
    } else {
        int k = sh_pat_suffix(epat, val, remove_longest);
        out = (k >= 0) ? xstrndup(val, (size_t)k) : xstrdup(val);
    }
    xfree(epat);
    return out;
}

/* ${v/pat/rep} ${v//pat/rep} ${v/#pat/rep} ${v/%pat/rep} 的实现。
 * pp 指向 / 之后，函数负责解析模式、可选替换文本与结尾的 }。
 * 逐位置尝试匹配：// 替换全部，/# 只锚定开头，/% 只锚定结尾，
 * 单斜杠只替换第一处。替换文本里出现的 & 不特殊（bash 本身也不特殊），
 * 空模式按“匹配空串”处理，但要避免在同一个位置无限循环。
 */
static char *op_replace(shell *sh, const char *val, const char **pp) {
    const char *p = *pp + 1; /* step over the '/' that selected this operator */
    int all = 0, anchor = 0;
    if (*p == '/') {
        all = 1;
        p++;
    }
    if (*p == '#' || *p == '%') {
        anchor = *p;
        p++;
    }
    /* pattern runs to the first unescaped '/', replacement is the rest */
    strbuf pb;
    sb_init(&pb);
    while (*p && *p != '/') {
        if (*p == '\\' && p[1] == '/') {
            sb_addc(&pb, '/');
            p += 2;
            continue;
        }
        if (*p == '\\' && p[1]) {
            sb_addc(&pb, *p++);
            sb_addc(&pb, *p++);
            continue;
        }
        sb_addc(&pb, *p++);
    }
    const char *rep = (*p == '/') ? p + 1 : "";
    char *epat = expand_pattern(sh, sb_cstr(&pb));
    char *erep = expand_raw(sh, rep);
    sb_free(&pb);

    strbuf out;
    sb_init(&out);
    const char *s = val;
    size_t slen = strlen(val);
    if (anchor == '#') {
        /* An empty pattern is a valid empty prefix: ${v/#/X} prepends X. */
        if (!*epat) {
            sb_adds(&out, erep);
            sb_adds(&out, s);
        } else {
            size_t at = 0, len = 0;
            if (sh_pat_search(epat, s, &at, &len) && at == 0) {
                sb_adds(&out, erep);
                sb_adds(&out, s + len);
            } else {
                sb_adds(&out, s);
            }
        }
    } else if (anchor == '%') {
        /* Longest suffix match: the first k that matches (k ascends from 0)
           leaves the longest possible suffix for the pattern.  The old loop
           kept the last match instead and therefore always reduced to the
           empty suffix. */
        size_t best = 0;
        int found = 0;
        for (size_t k = 0; k <= slen; k++) {
            if (sh_pat_match(epat, s + k)) {
                best = k;
                found = 1;
                break;
            }
        }
        if (found) {
            sb_add(&out, s, best);
            sb_adds(&out, erep);
        } else {
            sb_adds(&out, s);
        }
    } else {
        size_t at = 0, len = 0;
        const char *rest = s;
        int replaced = 0;
        while (sh_pat_search(epat, rest, &at, &len)) {
            sb_add(&out, rest, at);
            sb_adds(&out, erep);
            rest += at + len;
            replaced = 1;
            if (!all) break;
        }
        sb_adds(&out, rest);
        if (!replaced) {
            sb_reset(&out);
            sb_adds(&out, s);
        }
    }
    xfree(epat);
    xfree(erep);
    *pp = p;
    return sb_steal(&out);
}

/* ${v:offset:length} 的实现。offset 为负表示从末尾倒数，length 省略表示
 * 到结尾、为负表示“去掉末尾 |length| 个字符”。
 * 偏移按字节还是字符：这里按 UTF-8 码点推进，保证中文切片不产生非法序列；
 * 越界时钳到边界并返回空串，不报错（与 bash 的宽松行为一致）。
 */
/* 下一个 UTF-8 码点的起始位置。非法/截断序列按 1 字节前进，保证任何输入
   都能终止；`n` 是字符串长度，避免越界读取。 */
static size_t u8_next(const char *s, size_t i, size_t n) {
    unsigned char c = (unsigned char)s[i];
    size_t need = 1;
    if (c >= 0xF0 && c <= 0xF7) need = 4;
    else if (c >= 0xE0) need = 3;
    else if (c >= 0xC0) need = 2;
    if (i + need > n) need = 1;
    return i + need;
}

static size_t u8_count(const char *s, size_t n) {
    size_t count = 0;
    for (size_t i = 0; i < n; count++) i = u8_next(s, i, n);
    return count;
}

/* 从字节下标 i 起跳过 chars 个码点，返回新的字节下标（钳在 n）。 */
static size_t u8_skip(const char *s, size_t i, size_t n, size_t chars) {
    while (chars-- && i < n) i = u8_next(s, i, n);
    return i;
}

static char *op_substring(shell *sh, const char *val, const char *p) {
    (void)sh;
    size_t bytes = strlen(val);
    long len = (long)u8_count(val, bytes);
    const char *q = p;
    int neg_off = 0;
    while (*q == ' ') q++;
    if (*q == '-') {
        neg_off = 1;
        q++;
    }
    char *endp = NULL;
    long off = strtol(q, &endp, 10);
    if (endp == q) return xstrdup(val);
    if (neg_off) off = -off;
    q = endp;
    while (*q == ' ') q++;
    long cnt = len;
    int have_cnt = 0;
    int neg_cnt = 0;
    if (*q == ':') {
        q++;
        while (*q == ' ') q++;
        if (*q == '-') {
            neg_cnt = 1;
            q++;
        }
        char *e2 = NULL;
        cnt = strtol(q, &e2, 10);
        if (e2 != q) {
            have_cnt = 1;
            q = e2;
        }
    }
    if (off < 0) off += len;
    if (off < 0 || off > len) return xstrdup("");
    long avail = len - off;
    size_t start = u8_skip(val, 0, bytes, (size_t)off);
    if (!have_cnt) return xstrdup(val + start);
    if (neg_cnt) cnt = avail - cnt;
    if (cnt <= 0) return xstrdup("");
    if (cnt > avail) cnt = avail;
    size_t end = u8_skip(val, start, bytes, (size_t)cnt);
    return xstrndup(val + start, end - start);
}

static char *op_case(const char *val, int upper, int all, const char *pat) {
    strbuf b;
    sb_init(&b);
    int first = 1;
    for (const unsigned char *p = (const unsigned char *)val; *p; p++) {
        unsigned char c = *p;
        if (first || all) {
            int convert = 1;
            if (pat && *pat) {
                char one[2] = {(char)c, 0};
                convert = sh_pat_match(pat, one);
            }
            if (convert) {
                if (upper && c >= 'a' && c <= 'z') c = (unsigned char)(c - 32);
                if (!upper && c >= 'A' && c <= 'Z') c = (unsigned char)(c + 32);
            }
        }
        sb_addc(&b, (char)c);
        first = 0;
    }
    return sb_steal(&b);
}

/* --- ${...} ------------------------------------------------------------- */

static size_t u8_count(const char *s, size_t n);

/* ${...} 的总入口，按内容分流：
 *   ${#v}            长度（按 UTF-8 码点）
 *   ${v:-x} ${v:=x} ${v:?x} ${v:+x}   默认值/赋值/报错/替代，带 : 时“空也算未设置”
 *   ${v#pat} 等      前后缀裁剪 → op_trim
 *   ${v/pat/rep}     替换        → op_replace
 *   ${v:off:len}     切片        → op_substring
 *   ${v^^} ${v,,}    大小写      → op_case
 *   ${!name} ${!pre*} 间接引用与变量名前缀枚举
 * 顺序很重要：先认 ${#...}，否则 ${#x} 会被当成参数名 #x。
 */
static char *param_brace(shell *sh, const char *inner) {
    const char *p = inner;
    if (*p == '#') {
        /* ${#} is $#, ${#name} is the length */
        if (!p[1]) return num_str((long)sh->args.count);
        /* ${#@} and ${#*} count the positional parameters, not the length of
           their joined text (bash: 2 for `set -- a bb`). */
        if ((p[1] == '@' || p[1] == '*') && !p[2]) return num_str((long)sh->args.count);
        char name[128];
        int pos = 0;
        const char *q = read_param_name(p + 1, name, sizeof(name), &pos);
        if (!*name) return xstrdup("");
        if (*q && *q != '}' && *q != ':') { /* ${#v} with more text is ${v#pat} etc. */
            /* fall through to the operator parser below */
        } else {
            char *val = param_value(sh, name, pos);
            long n = val ? (long)u8_count(val, strlen(val)) : 0;
            if (!val) nounset_hit(sh, name);
            if (val) xfree(val);
            return num_str(n);
        }
    }
    /* ${!ref}: indirect expansion.  This must run before read_param_name(),
       because `!` is not a valid first character of a parameter name and the
       generic path would return an empty string. */
    if (p[0] == '!' && p[1]) {
        char iname[128];
        int ipos = 0;
        const char *iq = read_param_name(p + 1, iname, sizeof(iname), &ipos);
        if (*iname && (*iq == '*' || *iq == '@') && !iq[1]) {
            /* ${!prefix*} / ${!prefix@}: names of variables with that prefix,
               sorted, joined by a space (the word-splitting model used here). */
            strvec names;
            sv_init(&names);
            size_t plen = strlen(iname);
            for (size_t i = 0; i < sh->vars.count; i++) {
                const char *n = sh->vars.items[i].name;
                if (strncmp(n, iname, plen) == 0) sv_push(&names, n);
            }
            for (size_t i = 1; i < names.count; i++) {
                char *key = names.items[i];
                size_t j = i;
                while (j > 0 && strcmp(names.items[j - 1], key) > 0) {
                    names.items[j] = names.items[j - 1];
                    j--;
                }
                names.items[j] = key;
            }
            strbuf b;
            sb_init(&b);
            for (size_t i = 0; i < names.count; i++) {
                if (i) sb_addc(&b, ' ');
                sb_adds(&b, names.items[i]);
            }
            sv_free(&names);
            return sb_steal(&b);
        }
        if (*iname && !*iq) {
            char *ind = param_value(sh, iname, ipos);
            char *r = NULL;
            if (ind) {
                const char *inner_val = var_get(&sh->vars, ind);
                r = xstrdup(inner_val ? inner_val : "");
                xfree(ind);
            }
            return r ? r : xstrdup("");
        }
    }

    char name[128];
    int pos = 0;
    const char *q = read_param_name(p, name, sizeof(name), &pos);
    if (!*name) return xstrdup("");
    char *val = param_value(sh, name, pos);
    int unset = (val == NULL);

    if (!*q) {
        if (unset) nounset_hit(sh, name);
        char *r = val ? val : xstrdup("");
        return r;
    }

    int colon = 0;
    const char *op = q;
    /* Only `:-`, `:=`, `:+`, `:?` use the colon flag; a bare `:` is a substring */
    if (*op == ':' && (op[1] == '-' || op[1] == '=' || op[1] == '+' || op[1] == '?')) {
        colon = 1;
        op++;
    }
    char c = *op;
    char *result = NULL;
    int is_unset_or_null = unset || (colon && (!val || !*val));

    /* operators that read the value itself (trim, replace, substring, case)
       need the parameter to exist; `-` `=` `+` `?` exist to handle unset ones */
    if (unset && (c == '#' || c == '%' || c == '/' || c == ':' || c == '^' || c == ','))
        nounset_hit(sh, name);

    switch (c) {
    case '-':
        if (is_unset_or_null || (!colon && unset)) result = expand_raw(sh, op + 1);
        else result = xstrdup(val ? val : "");
        break;
    case '=':
        if (is_unset_or_null || (!colon && unset)) {
            result = expand_raw(sh, op + 1);
            if (!pos && valid_name(name)) var_set(&sh->vars, name, result);
        } else {
            result = xstrdup(val ? val : "");
        }
        break;
    case '+':
        if (unset || (colon && !*val)) result = xstrdup("");
        else result = expand_raw(sh, op + 1);
        break;
    case '?':
        if (is_unset_or_null || (!colon && unset)) {
            char *msg = expand_raw(sh, op + 1);
            errf("%s: %s: %s\n", sh->script_name ? sh->script_name : "winshell", name,
                 (msg && *msg) ? msg : "parameter null or not set");
            if (msg) xfree(msg);
            sh->exit_requested = 1;
            /* bash exits a non-interactive shell with 127 on this error */
            sh->exit_code = 127;
            result = xstrdup("");
        } else {
            result = xstrdup(val ? val : "");
        }
        break;
    case '#':
    case '%':
        result = op_trim(sh, val ? val : "", c, op + 1);
        break;
    case '/':
        result = op_replace(sh, val ? val : "", &op);
        break;
    case ':':
        /* `${*:off:len}` / `${@:off:len}` slice the positional parameters,
           not the spaces-joined string produced by param_value(). */
        if (!pos && (name[0] == '*' || name[0] == '@')) {
            const char *sp = op + 1;
            char *endp = NULL;
            long off = strtol(sp, &endp, 10);
            long cnt = -1;
            if (endp && *endp == ':') {
                cnt = strtol(endp + 1, NULL, 10);
            }
            long n = (long)sh->args.count;
            if (off < 0) off = n + off + 1;
            if (off < 1) off = 1;
            long start = off - 1;
            if (start > n) start = n;
            long stop = (cnt < 0) ? n : start + cnt;
            if (stop > n) stop = n;
            strbuf b;
            sb_init(&b);
            int first = 1;
            for (long i = start; i < stop; i++) {
                if (!first) sb_addc(&b, ' ');
                sb_adds(&b, sh->args.items[i]);
                first = 0;
            }
            result = sb_steal(&b);
        } else {
            result = op_substring(sh, val ? val : "", op + 1);
        }
        break;
    case '^':
    case ',': {
        int all = (op[1] == c);
        const char *cpat = op + (all ? 2 : 1);
        char *epat = *cpat ? expand_pattern(sh, cpat) : NULL;
        result = op_case(val ? val : "", c == '^', all, epat);
        xfree(epat);
        break;
    }
    case '@':
        /* ${v@Q}: quote the value so it can be reused as shell input.
           This follows bash's single-quote form: 'a'\''b'. */
        if (unset) {
            result = xstrdup("");
        } else if (op[1] == 'Q') {
            strbuf b;
            sb_init(&b);
            sb_addc(&b, '\'');
            for (const char *s = val ? val : ""; *s; s++) {
                if (*s == '\'') sb_adds(&b, "'\\''");
                else sb_addc(&b, *s);
            }
            sb_addc(&b, '\'');
            result = sb_steal(&b);
        } else {
            if (unset) nounset_hit(sh, name);
            result = xstrdup(val ? val : "");
        }
        break;
    default:
        if (unset) nounset_hit(sh, name);
        result = xstrdup(val ? val : "");
        break;
    }
    if (val) xfree(val);
    return result ? result : xstrdup("");
}

/* raw expansion used inside ${var:-word} defaults: no field splitting, no glob.
   `keep_escapes` is used for glob patterns, where a backslash must survive to
   protect the next metacharacter (`\*` matches a literal star). */
static char *expand_raw_ex(shell *sh, const char *text, int keep_escapes) {
    strbuf b;
    sb_init(&b);
    for (const char *p = text; *p;) {
        if (*p == '\\' && p[1]) {
            if (keep_escapes) sb_addc(&b, '\\');
            sb_addc(&b, p[1]);
            p += 2;
            continue;
        }
        if (*p == '~' && p == text && (p[1] == '\0' || p[1] == '/')) {
            const char *h = var_get(&sh->vars, "HOME");
            /* Only bare `~` and `~/...` are expanded.  `~user` would otherwise
               become "$HOMEuser", which is worse than leaving it untouched. */
            sb_adds(&b, h ? h : "");
            p++;
            continue;
        }
        if (*p != '$') {
            sb_addc(&b, *p++);
            continue;
        }
        p++;
        if (*p == '{') {
            const char *start = ++p;
            int depth = 1;
            while (*p && depth) {
                if (*p == '{') depth++;
                else if (*p == '}') depth--;
                if (depth) p++;
            }
            char *inner = xstrndup(start, (size_t)(p - start));
            char *val = param_brace(sh, inner);
            if (val) {
                sb_adds(&b, val);
                xfree(val);
            }
            xfree(inner);
            if (*p == '}') p++;
            continue;
        }
        if (*p == '(' && p[1] == '(') { /* $((expr)) arithmetic */
            const char *start = p + 2;
            const char *q = start;
            int depth = 0;
            while (*q) {
                if (*q == '(') {
                    depth++;
                } else if (*q == ')') {
                    if (depth == 0 && q[1] == ')') break;
                    if (depth > 0) depth--;
                }
                q++;
            }
            char *expr = xstrndup(start, (size_t)(q - start));
            long long v = 0;
            if (arith_eval(sh, expr, &v) == 0) {
                char buf[32];
                snprintf(buf, sizeof(buf), "%lld", v);
                sb_adds(&b, buf);
            } else {
                errf("winshell: %s: arithmetic syntax error\n", expr);
            }
            xfree(expr);
            p = (*q == ')') ? q + 2 : q;
            continue;
        }
        if (*p == '(') { /* $(...) nested inside a default word */
            const char *start = ++p;
            int depth = 1;
            while (*p && depth) {
                if (*p == '(') depth++;
                else if (*p == ')') depth--;
                if (depth) p++;
            }
            char *inner = xstrndup(start, (size_t)(p - start));
            char *cap = NULL;
            shell_capture(sh, inner, &cap);
            if (cap) {
                sb_adds(&b, cap);
                xfree(cap);
            }
            xfree(inner);
            if (*p == ')') p++;
            continue;
        }
        if (isalpha((unsigned char)*p) || *p == '_' || isdigit((unsigned char)*p) ||
            strchr("?$#@*!-", *p)) {
            char name[128];
            char *v = NULL;
            if (isdigit((unsigned char)*p)) {
                name[0] = *p++;
                name[1] = 0;
                v = param_value(sh, name, 1);
            } else {
                int pos = 0;
                p = read_param_name(p, name, sizeof(name), &pos);
                v = param_value(sh, name, pos);
            }
            if (!v) nounset_hit(sh, name);
            if (v) {
                sb_adds(&b, v);
                xfree(v);
            }
            continue;
        }
        sb_addc(&b, '$');
    }
    return sb_steal(&b);
}

static char *expand_raw(shell *sh, const char *text) {
    return expand_raw_ex(sh, text, 0);
}

/* Pattern words keep backslash escapes so the matcher can see `\*`. */
static char *expand_pattern(shell *sh, const char *text) {
    return expand_raw_ex(sh, text, 1);
}

char *shell_expand_text(shell *sh, const char *text) { return expand_raw(sh, text); }

char *param_expand_text(shell *sh, const char *text) {
    if (text[0] == '{') {
        size_t n = strlen(text);
        char *inner = xstrndup(text + 1, n > 1 ? n - 2 : 0);
        char *r = param_brace(sh, inner);
        xfree(inner);
        return r ? r : xstrdup("");
    }
    char *r = param_value(sh, text, isdigit((unsigned char)text[0]) ? 1 : 0);
    if (!r) nounset_hit(sh, text);
    return r ? r : xstrdup("");
}

/* 在当前 shell 的派生上下文里执行一段命令并捕获标准输出（用于 $( )）。
 * 这里用“删除即焚”的临时文件承接输出，再一次性读回；相比管道，它不需要
 * 额外的读线程，也不会出现写满管道导致父子互相等待。子上下文复制变量与
 * 函数，但不共享位置参数与作业表。退出码通过 out 返回；输出里的 NUL 会被
 * 截断（C 字符串无法承载）。
 */

int shell_capture(shell *sh, const char *text, char **out) {
    wchar_t tmpdir[MAX_PATH + 1];
    wchar_t tmpfile[MAX_PATH + 1];
    DWORD n = GetTempPathW(MAX_PATH, tmpdir);
    if (n == 0 || n > MAX_PATH) {
        *out = xstrdup("");
        return 1;
    }
    if (GetTempFileNameW(tmpdir, L"wsc", 0, tmpfile) == 0) {
        *out = xstrdup("");
        return 1;
    }
    HANDLE h = CreateFileW(tmpfile, GENERIC_READ | GENERIC_WRITE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                           CREATE_ALWAYS, FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE,
                           NULL);
    if (h == INVALID_HANDLE_VALUE) {
        DeleteFileW(tmpfile);
        *out = xstrdup("");
        return 1;
    }
    ioset io;
    io_bind(&io, ws_io ? ws_io->in : GetStdHandle(STD_INPUT_HANDLE), h,
            ws_io ? ws_io->errh : GetStdHandle(STD_ERROR_HANDLE));
    ioset *saved = ws_io;
    ws_io = &io;
    /* Command substitution is a subshell: `x=$(cd /; y=1)` must not move the
       parent's cwd or leak y into it. */
    shell *child = shell_clone(sh);
    char *saved_cwd = ws_getcwd();
    shell *saved_shell = g_shell;
    g_shell = child;
    int st = shell_exec_line(child, text);
    g_shell = saved_shell;
    if (saved_cwd) {
        ws_chdir(saved_cwd);
        xfree(saved_cwd);
    }
    shell_free(child);
    io_flush(&io);
    ws_io = saved;
    io_free(&io);

    SetFilePointer(h, 0, NULL, FILE_BEGIN);
    strbuf sb;
    sb_init(&sb);
    fs_read_all(h, &sb);
    CloseHandle(h);
    /* bash strips trailing newlines only: interior newlines survive, which is
       what `x=$(printf 'a\nb')` must keep */
    while (sb.len > 0 && sb.data[sb.len - 1] == '\n') sb.data[--sb.len] = 0;
    *out = sb_steal(&sb);
    return st;
}

/* --- word expansion ----------------------------------------------------- */

static word *word_suffix(word *w, size_t cut) {
    word *nw = word_new();
    int first = 1;
    for (wseg *s = w->segs; s; s = s->next) {
        if (first) {
            size_t len = s->text ? strlen(s->text) : 0;
            if (s->kind == SEG_LIT && cut < len)
                word_add_lit(nw, s->text + cut, len - cut, s->quoted);
            else if (s->kind != SEG_LIT && cut == 0)
                word_add_seg(nw, s->kind, s->text, s->quoted);
            first = 0;
            continue;
        }
        word_add_seg(nw, s->kind, s->text, s->quoted);
    }
    return nw;
}

/* 解析 NAME=value 形式的赋值词。NAME 必须是合法标识符；本项目不实现
 * 数组，`a[0]=x` 会被当作普通命令而不是赋值。
 * 赋值右侧不做字段切分与 glob，但要做波浪号、参数、命令、算术展开，
 * 且展开结果中的空格必须原样保留——因此这里用 expand_word_single。
 * 返回 1 表示确实是赋值，0 表示不是（调用方按普通命令处理）。
 */
int expand_assign(shell *sh, word *w, char **name, char **value) {
    if (!w->segs || w->segs->kind != SEG_LIT || !w->segs->text) return -1;
    const char *eq = strchr(w->segs->text, '=');
    if (!eq) return -1;
    size_t nlen = (size_t)(eq - w->segs->text);
    char *nm = xstrndup(w->segs->text, nlen);
    if (!valid_name(nm)) {
        xfree(nm);
        return -1;
    }
    word *suf = word_suffix(w, nlen + 1);
    char *val = expand_word_single(sh, suf);
    word_free(suf);
    *name = nm;
    *value = val;
    return 0;
}

/* 把一个 word 展开成若干字段，是“引号语义”的最终裁判：
 *   1. 逐段求值，未加引号的变量/命令替换结果参与字段切分（IFS）；
 *   2. 切分后对每一段做 glob；无匹配时按 nullglob/failglob 选项决定
 *      是保留原文、丢弃还是报错；
 *   3. 双引号段整体作为一个字段，且不 glob；空的双引号 "" 产生空字段，
 *      未加引号的空展开不产生字段——这两者的区别是很多脚本 bug 的根源。
 * no_split 为真时（如赋值右侧、case 主题）跳过切分与 glob。
 */
static int expand_word_flags(shell *sh, word *w, strvec *out, int no_split) {
    strvec res;
    sv_init(&res);
    strbuf cur;
    sb_init(&cur);
    int started = 0;
    int keep_empty = 0;
    /* Glob eligibility must be decided after expansion: `x='*'; echo $x`
       expands to file names, while `echo "$x"` stays literal.  The old test
       used only the lexer's literal `has_glob`, so patterns produced by an
       unquoted expansion never reached ws_glob(). */
    int glob_ok = 0;

    for (wseg *s = w->segs; s; s = s->next) {
        switch (s->kind) {
        case SEG_LIT:
            if (s->quoted) keep_empty = 1;
            else if (s->text && strpbrk(s->text, "*?[")) glob_ok = 1;
            if (s->text) sb_adds(&cur, s->text);
            started = 1;
            break;
        case SEG_TILDE: {
            const char *h = var_get(&sh->vars, "HOME");
            if (!h) h = var_get(&sh->vars, "USERPROFILE");
            sb_adds(&cur, h ? h : "~");
            started = 1;
            break;
        }
        case SEG_PARAM: {
            if (!strcmp(s->text, "@") || !strcmp(s->text, "*")) {
                int star = (s->text[0] == '*');
                if (sh->args.count == 0) {
                    if (s->quoted) keep_empty = 1;
                    break;
                }
                if (s->quoted && star) {
                    /* "$*" is one field: the arguments joined by the first
                       character of IFS (nothing at all when IFS is empty) */
                    const char *ifs = ifs_string(sh);
                    char sep = *ifs ? *ifs : 0;
                    for (size_t i = 0; i < sh->args.count; i++) {
                        if (i && sep) sb_addc(&cur, sep);
                        sb_adds(&cur, sh->args.items[i]);
                    }
                    started = 1;
                    break;
                }
                int first = 1;
                for (size_t i = 0; i < sh->args.count; i++) {
                    if (!first) flush_cur(&cur, &res, &started);
                    if (s->quoted || no_split) {
                        sb_adds(&cur, sh->args.items[i]);
                        started = 1;
                    } else {
                        if (strpbrk(sh->args.items[i], "*?[")) glob_ok = 1;
                        add_fields(&cur, &res, &started, sh->args.items[i], ifs_string(sh));
                    }
                    first = 0;
                }
                break;
            }
            char *val = param_expand_text(sh, s->text);
            if (s->quoted) keep_empty = 1;
            if (val) {
                if (!s->quoted && strpbrk(val, "*?[")) glob_ok = 1;
                if (s->quoted) {
                    sb_adds(&cur, val);
                    started = 1;
                } else if (no_split) {
                    sb_adds(&cur, val);
                    started = 1;
                } else {
                    add_fields(&cur, &res, &started, val, ifs_string(sh));
                }
                xfree(val);
            }
            break;
        }
        case SEG_ARITH: {
            long long v = 0;
            if (arith_eval(sh, s->text, &v) != 0) {
                errf("winshell: %s: arithmetic syntax error\n", s->text);
                v = 0;
            }
            sb_printf(&cur, "%lld", v);
            started = 1;
            break;
        }
        case SEG_CMDSUB: {
            char *cap = NULL;
            int sub_status = shell_capture(sh, s->text, &cap);
            /* `x=$(false)` must leave $? = 1.  A following command overwrites
               last_status with its own exit code, so this only survives for a
               bare assignment (or another substitution), matching bash. */
            sh->last_status = sub_status;
            sh->cmdsub_seen = 1;
            if (s->quoted) keep_empty = 1;
            if (cap) {
                if (!s->quoted && strpbrk(cap, "*?[")) glob_ok = 1;
                if (s->quoted) {
                    sb_adds(&cur, cap);
                    started = 1;
                } else if (no_split) {
                    sb_adds(&cur, cap);
                    started = 1;
                } else {
                    add_fields(&cur, &res, &started, cap, ifs_string(sh));
                }
                xfree(cap);
            }
            break;
        }
        }
    }
    flush_cur(&cur, &res, &started);
    sb_free(&cur);
    if (res.count == 0 && keep_empty) sv_push(&res, "");

    for (size_t i = 0; i < res.count; i++) {
        const char *word_s = res.items[i];
        if (!no_split && glob_ok && strpbrk(word_s, "*?[")) {
            strvec matches;
            sv_init(&matches);
            if (ws_glob(word_s, &matches) > 0) {
                for (size_t k = 0; k < matches.count; k++)
                    sv_push_own(out, xstrdup(matches.items[k]));
                sv_free(&matches);
                continue;
            }
            sv_free(&matches);
        }
        sv_push(out, word_s);
    }
    sv_free(&res);
    return (int)out->count;
}

char *expand_word_single(shell *sh, word *w) {
    strvec v;
    sv_init(&v);
    expand_word_flags(sh, w, &v, 1);
    strbuf b;
    sb_init(&b);
    for (size_t i = 0; i < v.count; i++) {
        if (i) sb_addc(&b, ' ');
        sb_adds(&b, v.items[i]);
    }
    sv_free(&v);
    return sb_steal(&b);
}

int expand_word(shell *sh, word *w, strvec *out) {
    return expand_word_flags(sh, w, out, 0);
}

int expand_word_nosplit(shell *sh, word *w, strvec *out) {
    return expand_word_flags(sh, w, out, 1);
}
