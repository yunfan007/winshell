/* ============================================================================
 * awk.c — 一个够用的 AWK 子集
 *
 * 目标不是复刻 POSIX awk，而是让日常一行流在 WinShell 里能直接跑：
 *   awk '{print $1}' file
 *   awk -F: '{print $1, $3}' /etc/passwd
 *   awk '$3 > 100 {print $1}' data
 *   awk '{sum += $1} END {print sum}' data
 *   awk 'BEGIN {print "start"} /error/ {print NR ":" $0}'
 *
 * 支持：BEGIN/END、模式-动作、字段 $0..$NF、NF/NR/FNR/FS/OFS/ORS、
 * 字符串/数字、算术与比较、&& || !、正则 /re/ 与 ~ !~、print/printf、
 * 变量赋值与复合赋值、数组（count[$1]++ 这类）、if/else、while、for、
 * next/exit。未实现：getline、sub/gsub、多文件间 FNR 之外的复杂语义、
 * 输出重定向到文件/管道。
 * ==========================================================================*/
#include "shell.h"
#include "regex.h"
#include <ctype.h>
#include <math.h>

typedef struct {
    int is_str;
    double num;
    char *str; /* owned when is_str */
} aval;

typedef struct {
    char *name;
    aval v;
} avar;

typedef struct {
    char *key;
    aval v;
} aentry;

typedef struct {
    char *name;
    aentry *items;
    size_t count, cap;
} aarray;

typedef struct {
    int kind; /* 0 main, 1 BEGIN, 2 END */
    char *pattern;
    char *action;
} arule;

static arule *g_rules;
static size_t g_nrules;
static avar *g_vars;
static size_t g_nvars;
static aarray *g_arrays;
static size_t g_narrays;
static char **g_fields;
static int g_nf;
static char *g_record;
static long g_nr, g_fnr;
static const char *g_filename;
static int g_exit_code;
static int g_next, g_exit, g_break, g_continue;

static void aval_free(aval *v) {
    if (v->str) xfree(v->str);
    v->str = NULL;
    v->is_str = 0;
    v->num = 0;
}

static aval aval_num(double n) {
    aval v = {0, n, NULL};
    return v;
}

static aval aval_str(const char *s) {
    aval v = {1, 0, xstrdup(s ? s : "")};
    return v;
}

static aval aval_copy(const aval *v) {
    aval r = *v;
    r.str = v->is_str ? xstrdup(v->str ? v->str : "") : NULL;
    return r;
}

static double aval_to_num(const aval *v) {
    if (!v->is_str) return v->num;
    return strtod(v->str ? v->str : "", NULL);
}

/* 返回新分配的字符串；调用方负责 xfree。数字用 %.6g，和 awk 的默认输出接近 */
static char *aval_to_str(const aval *v) {
    if (v->is_str) return xstrdup(v->str ? v->str : "");
    char buf[64];
    snprintf(buf, sizeof(buf), "%.6g", v->num);
    return xstrdup(buf);
}

static int aval_truth(const aval *v) {
    if (v->is_str) return v->str && v->str[0] != 0;
    return v->num != 0;
}

/* awk 的比较规则：两个操作数都“看起来是数字”时按数值比，否则按字符串比。
   从输入读到的字段总是字符串，所以 `$3 > 100` 必须走数值路径。 */
static int aval_is_numeric(const aval *v) {
    if (!v->is_str) return 1;
    if (!v->str || !*v->str) return 0;
    char *end = NULL;
    (void)strtod(v->str, &end);
    return end && *end == 0;
}

static const char *awk_get_var_text(const char *name) {
    /* 先看用户/内建变量表：-F、-v FS=...、脚本里的 FS=... 都要生效 */
    for (size_t i = 0; i < g_nvars; i++) {
        if (strcmp(g_vars[i].name, name) == 0) {
            static char numbuf[64];
            if (g_vars[i].v.is_str) return g_vars[i].v.str ? g_vars[i].v.str : "";
            snprintf(numbuf, sizeof(numbuf), "%.6g", g_vars[i].v.num);
            return numbuf;
        }
    }
    if (strcmp(name, "FS") == 0) return " ";
    if (strcmp(name, "OFS") == 0) return " ";
    if (strcmp(name, "ORS") == 0) return "\n";
    if (strcmp(name, "FILENAME") == 0) return g_filename ? g_filename : "";
    return "";
}

static aval awk_get_var(const char *name) {
    if (strcmp(name, "NR") == 0) return aval_num((double)g_nr);
    if (strcmp(name, "FNR") == 0) return aval_num((double)g_fnr);
    if (strcmp(name, "NF") == 0) return aval_num((double)g_nf);
    if (strcmp(name, "ARGC") == 0) return aval_num(1);
    for (size_t i = 0; i < g_nvars; i++)
        if (strcmp(g_vars[i].name, name) == 0) return aval_copy(&g_vars[i].v);
    if (strcmp(name, "FS") == 0 || strcmp(name, "OFS") == 0 || strcmp(name, "ORS") == 0 ||
        strcmp(name, "FILENAME") == 0)
        return aval_str(awk_get_var_text(name));
    return aval_num(0);
}

static void awk_set_var(const char *name, aval v) {
    if (strcmp(name, "NR") == 0) { g_nr = (long)aval_to_num(&v); aval_free(&v); return; }
    if (strcmp(name, "FNR") == 0) { g_fnr = (long)aval_to_num(&v); aval_free(&v); return; }
    if (strcmp(name, "NF") == 0) { aval_free(&v); return; } /* NF 只读 */
    for (size_t i = 0; i < g_nvars; i++) {
        if (strcmp(g_vars[i].name, name) == 0) {
            aval_free(&g_vars[i].v);
            g_vars[i].v = v;
            return;
        }
    }
    g_vars = (avar *)xrealloc(g_vars, (g_nvars + 1) * sizeof(avar));
    g_vars[g_nvars].name = xstrdup(name);
    g_vars[g_nvars].v = v;
    g_nvars++;
}

static aarray *awk_array(const char *name, int create) {
    for (size_t i = 0; i < g_narrays; i++)
        if (strcmp(g_arrays[i].name, name) == 0) return &g_arrays[i];
    if (!create) return NULL;
    g_arrays = (aarray *)xrealloc(g_arrays, (g_narrays + 1) * sizeof(aarray));
    aarray *a = &g_arrays[g_narrays++];
    memset(a, 0, sizeof(*a));
    a->name = xstrdup(name);
    return a;
}

static aval *awk_array_slot(const char *name, const char *key, int create) {
    aarray *a = awk_array(name, create);
    if (!a) return NULL;
    for (size_t i = 0; i < a->count; i++)
        if (strcmp(a->items[i].key, key) == 0) return &a->items[i].v;
    if (!create) return NULL;
    if (a->count == a->cap) {
        a->cap = a->cap ? a->cap * 2 : 8;
        a->items = (aentry *)xrealloc(a->items, a->cap * sizeof(aentry));
    }
    a->items[a->count].key = xstrdup(key);
    a->items[a->count].v = aval_num(0);
    return &a->items[a->count++].v;
}

/* --------------------------------------------------------------- lexer/expr */

typedef struct {
    const char *p;
} aparse;

static void askip(aparse *ps) {
    while (*ps->p && isspace((unsigned char)*ps->p)) ps->p++;
}

static int apeek(aparse *ps, const char *op) {
    askip(ps);
    size_t n = strlen(op);
    return strncmp(ps->p, op, n) == 0;
}

static int atake(aparse *ps, const char *op) {
    if (!apeek(ps, op)) return 0;
    ps->p += strlen(op);
    return 1;
}

static aval aexpr(aparse *ps, int minprec);
static void aexec_block(const char *body);

static char *parse_string_lit(const char **pp) {
    const char *p = *pp;
    if (*p != '"') return NULL;
    p++;
    strbuf b;
    sb_init(&b);
    while (*p && *p != '"') {
        if (*p == '\\' && p[1]) {
            p++;
            switch (*p) {
            case 'n': sb_addc(&b, '\n'); break;
            case 't': sb_addc(&b, '\t'); break;
            case 'r': sb_addc(&b, '\r'); break;
            case '\\': sb_addc(&b, '\\'); break;
            case '"': sb_addc(&b, '"'); break;
            default: sb_addc(&b, *p); break;
            }
            p++;
        } else {
            sb_addc(&b, *p++);
        }
    }
    if (*p == '"') p++;
    *pp = p;
    char *r = xstrdup(sb_cstr(&b));
    sb_free(&b);
    return r;
}

static char *parse_number_text(const char **pp) {
    const char *s = *pp;
    const char *p = s;
    if (*p == '+' || *p == '-') p++;
    while (isdigit((unsigned char)*p)) p++;
    if (*p == '.') {
        p++;
        while (isdigit((unsigned char)*p)) p++;
    }
    if (*p == 'e' || *p == 'E') {
        p++;
        if (*p == '+' || *p == '-') p++;
        while (isdigit((unsigned char)*p)) p++;
    }
    if (p == s) return NULL;
    char *r = xstrndup(s, (size_t)(p - s));
    *pp = p;
    return r;
}

static char *parse_regex_lit(const char **pp) {
    const char *p = *pp;
    if (*p != '/') return NULL;
    p++;
    strbuf b;
    sb_init(&b);
    int esc = 0;
    while (*p) {
        if (!esc && *p == '/') break;
        if (!esc && *p == '\\') {
            esc = 1;
            sb_addc(&b, *p++);
            continue;
        }
        sb_addc(&b, *p++);
        esc = 0;
    }
    if (*p != '/') {
        sb_free(&b);
        return NULL;
    }
    p++;
    *pp = p;
    char *r = xstrdup(sb_cstr(&b));
    sb_free(&b);
    return r;
}

static int regex_test(const char *pat, const char *text) {
    regex *re = re_compile(pat, 1, 0);
    if (!re) return 0;
    re_match m;
    int ok = re_search(re, text ? text : "", strlen(text ? text : ""), 0, &m, 1);
    re_free(re);
    return ok;
}

static char *field_text(int n) {
    if (n == 0) return xstrdup(g_record ? g_record : "");
    if (n < 0 || n > g_nf) return xstrdup("");
    return xstrdup(g_fields[n - 1] ? g_fields[n - 1] : "");
}

static aval field_value(int n) {
    char *s = field_text(n);
    aval v = aval_str(s);
    xfree(s);
    return v;
}

static int is_ident_start(int c) { return isalpha(c) || c == '_'; }
static int is_ident_char(int c) { return isalnum(c) || c == '_'; }

static aval call_builtin(const char *name, aparse *ps) {
    if (!atake(ps, "(")) return aval_num(0);
    if (strcmp(name, "length") == 0) {
        if (atake(ps, ")")) return aval_num((double)strlen(g_record ? g_record : ""));
        aval a = aexpr(ps, 0);
        char *s = aval_to_str(&a);
        double n = (double)strlen(s);
        xfree(s);
        aval_free(&a);
        atake(ps, ")");
        return aval_num(n);
    }
    if (strcmp(name, "substr") == 0) {
        aval s = aexpr(ps, 0);
        atake(ps, ",");
        aval start = aexpr(ps, 0);
        long from = (long)aval_to_num(&start);
        long len = -1;
        if (atake(ps, ",")) {
            aval l = aexpr(ps, 0);
            len = (long)aval_to_num(&l);
            aval_free(&l);
        }
        char *str = aval_to_str(&s);
        long n = (long)strlen(str);
        if (from < 1) from = 1;
        if (from > n) from = n + 1;
        long avail = n - from + 1;
        if (len < 0 || len > avail) len = avail;
        char *r = xstrndup(str + from - 1, (size_t)(len > 0 ? len : 0));
        aval outv = aval_str(r);
        xfree(r);
        xfree(str);
        aval_free(&s);
        aval_free(&start);
        atake(ps, ")");
        return outv;
    }
    if (strcmp(name, "index") == 0) {
        aval s = aexpr(ps, 0);
        atake(ps, ",");
        aval t = aexpr(ps, 0);
        char *ss = aval_to_str(&s), *tt = aval_to_str(&t);
        char *at = strstr(ss, tt);
        double pos = at ? (double)(at - ss + 1) : 0.0;
        xfree(ss);
        xfree(tt);
        aval_free(&s);
        aval_free(&t);
        atake(ps, ")");
        return aval_num(pos);
    }
    if (strcmp(name, "toupper") == 0 || strcmp(name, "tolower") == 0) {
        aval s = aexpr(ps, 0);
        char *str = aval_to_str(&s);
        for (char *q = str; *q; q++)
            *q = (char)(name[2] == 'u' ? toupper((unsigned char)*q) : tolower((unsigned char)*q));
        aval r = aval_str(str);
        xfree(str);
        aval_free(&s);
        atake(ps, ")");
        return r;
    }
    if (strcmp(name, "int") == 0) {
        aval s = aexpr(ps, 0);
        double d = aval_to_num(&s);
        aval_free(&s);
        atake(ps, ")");
        return aval_num((double)(long long)d);
    }
    if (strcmp(name, "sqrt") == 0 || strcmp(name, "exp") == 0 || strcmp(name, "log") == 0 ||
        strcmp(name, "sin") == 0 || strcmp(name, "cos") == 0) {
        aval s = aexpr(ps, 0);
        double d = aval_to_num(&s);
        aval_free(&s);
        atake(ps, ")");
        if (strcmp(name, "sqrt") == 0) return aval_num(sqrt(d));
        if (strcmp(name, "exp") == 0) return aval_num(exp(d));
        if (strcmp(name, "log") == 0) return aval_num(log(d));
        if (strcmp(name, "sin") == 0) return aval_num(sin(d));
        return aval_num(cos(d));
    }
    /* 未知函数：吞掉参数，返回 0，避免整条命令崩掉 */
    int depth = 1;
    while (*ps->p && depth) {
        if (*ps->p == '(') depth++;
        else if (*ps->p == ')') depth--;
        ps->p++;
    }
    return aval_num(0);
}

static aval aexpr(aparse *ps, int minprec) {
    askip(ps);
    aval left;
    if (atake(ps, "!")) {
        aval a = aexpr(ps, 8);
        left = aval_num(!aval_truth(&a));
        aval_free(&a);
    } else if (atake(ps, "-")) {
        aval a = aexpr(ps, 8);
        left = aval_num(-aval_to_num(&a));
        aval_free(&a);
    } else if (atake(ps, "+")) {
        left = aexpr(ps, 8);
    } else if (atake(ps, "(")) {
        left = aexpr(ps, 0);
        atake(ps, ")");
    } else if (*ps->p == '"') {
        char *s = parse_string_lit(&ps->p);
        left = aval_str(s ? s : "");
        xfree(s);
    } else if (*ps->p == '$') {
        ps->p++;
        aval idx = aexpr(ps, 8);
        int n = (int)aval_to_num(&idx);
        aval_free(&idx);
        left = field_value(n);
    } else if (*ps->p == '/') {
        char *pat = parse_regex_lit(&ps->p);
        left = aval_num(pat && regex_test(pat, g_record ? g_record : "") ? 1 : 0);
        xfree(pat);
    } else if (isdigit((unsigned char)*ps->p) ||
               ((*ps->p == '+' || *ps->p == '-') && isdigit((unsigned char)ps->p[1]))) {
        char *num = parse_number_text(&ps->p);
        left = aval_num(num ? strtod(num, NULL) : 0);
        xfree(num);
    } else if (is_ident_start((unsigned char)*ps->p)) {
        const char *s = ps->p;
        while (is_ident_char((unsigned char)*ps->p)) ps->p++;
        char *name = xstrndup(s, (size_t)(ps->p - s));
        askip(ps);
        if (*ps->p == '(') {
            left = call_builtin(name, ps);
        } else if (*ps->p == '[') {
            ps->p++;
            aval keyv = aexpr(ps, 0);
            atake(ps, "]");
            char *key = aval_to_str(&keyv);
            aval *slot = awk_array_slot(name, key, 0);
            left = slot ? aval_copy(slot) : aval_num(0);
            xfree(key);
            aval_free(&keyv);
        } else {
            left = awk_get_var(name);
        }
        xfree(name);
    } else {
        left = aval_num(0);
    }

    for (;;) {
        askip(ps);
        const char *save = ps->p;
        int op = 0;
        if (atake(ps, "||")) op = 1;
        else if (atake(ps, "&&")) op = 2;
        else if (atake(ps, "!~")) op = 3;
        else if (atake(ps, "==")) op = 4;
        else if (atake(ps, "!=")) op = 5;
        else if (atake(ps, ">=")) op = 6;
        else if (atake(ps, "<=")) op = 7;
        else if (atake(ps, "~")) op = 8;
        else if (atake(ps, ">")) op = 9;
        else if (atake(ps, "<")) op = 10;
        else if (atake(ps, "+")) op = 11;
        else if (atake(ps, "-")) op = 12;
        else if (atake(ps, "*")) op = 13;
        else if (atake(ps, "/")) op = 14;
        else if (atake(ps, "%")) op = 15;
        else if (*ps->p == '?' || *ps->p == ':' || *ps->p == ')' || *ps->p == ',' ||
                 *ps->p == ']' || *ps->p == '}' || *ps->p == ';' || *ps->p == 0 ||
                 *ps->p == '\n') {
            break;
        } else {
            /* 相邻的两个 primary 是 awk 的字符串连接，优先级低于 +、高于比较 */
            op = 16;
            ps->p = save;
        }

        int prec;
        switch (op) {
        case 1: prec = 1; break;
        case 2: prec = 2; break;
        case 3: case 4: case 5: case 6: case 7: case 8: case 9: case 10: prec = 3; break;
        case 11: case 12: prec = 5; break;
        case 13: case 14: case 15: prec = 6; break;
        default: prec = 4; break; /* concat */
        }
        if (prec < minprec) {
            ps->p = save;
            break;
        }

        aval right;
        if (op == 16) {
            right = aexpr(ps, 7);
        } else {
            right = aexpr(ps, prec + 1);
        }
        aval res;
        double ln = aval_to_num(&left), rn = aval_to_num(&right);
        switch (op) {
        case 1: res = aval_num(aval_truth(&left) || aval_truth(&right)); break;
        case 2: res = aval_num(aval_truth(&left) && aval_truth(&right)); break;
        case 3: case 8: {
            char *pat = aval_to_str(&right);
            char *txt = aval_to_str(&left);
            int hit = regex_test(pat, txt);
            res = aval_num(op == 3 ? !hit : hit);
            xfree(pat);
            xfree(txt);
            break;
        }
        case 4: case 5: case 6: case 7: case 9: case 10: {
            int both_num = aval_is_numeric(&left) && aval_is_numeric(&right);
            int cmp;
            if (both_num) cmp = (ln < rn) ? -1 : (ln > rn ? 1 : 0);
            else {
                char *ls = aval_to_str(&left), *rs = aval_to_str(&right);
                cmp = strcmp(ls, rs);
                xfree(ls);
                xfree(rs);
            }
            int ok = 0;
            if (op == 4) ok = cmp == 0;
            else if (op == 5) ok = cmp != 0;
            else if (op == 6) ok = cmp >= 0;
            else if (op == 7) ok = cmp <= 0;
            else if (op == 9) ok = cmp > 0;
            else ok = cmp < 0;
            res = aval_num(ok);
            break;
        }
        case 11: res = aval_num(ln + rn); break;
        case 12: res = aval_num(ln - rn); break;
        case 13: res = aval_num(ln * rn); break;
        case 14: res = aval_num(rn == 0 ? 0 : ln / rn); break;
        case 15: res = aval_num(rn == 0 ? 0 : fmod(ln, rn)); break;
        default: { /* concat */
            char *ls = aval_to_str(&left), *rs = aval_to_str(&right);
            strbuf b;
            sb_init(&b);
            sb_adds(&b, ls);
            sb_adds(&b, rs);
            res = aval_str(sb_cstr(&b));
            sb_free(&b);
            xfree(ls);
            xfree(rs);
            break;
        }
        }
        aval_free(&left);
        aval_free(&right);
        left = res;
    }
    return left;
}

/* --------------------------------------------------------------- actions */

static char *trim_dup(const char *s, size_t n) {
    while (n && isspace((unsigned char)*s)) {
        s++;
        n--;
    }
    while (n && isspace((unsigned char)s[n - 1])) n--;
    return xstrndup(s, n);
}

static const char *find_top(const char *s, char want) {
    int depth = 0;
    int quote = 0;
    for (const char *p = s; *p; p++) {
        if (quote) {
            if (*p == '\\' && p[1]) p++;
            else if (*p == '"') quote = 0;
            continue;
        }
        if (*p == '"') { quote = 1; continue; }
        if (*p == '(' || *p == '[' || *p == '{') depth++;
        else if (*p == ')' || *p == ']' || *p == '}') depth--;
        else if (depth == 0 && *p == want) return p;
    }
    return NULL;
}

static void aexec_stmt(const char *stmt);

static void aexec_block(const char *body) {
    const char *p = body;
    while (*p) {
        while (*p == ';' || *p == '\n' || *p == ' ' || *p == '\t') p++;
        if (!*p) break;
        const char *start = p;
        int depth = 0, quote = 0;
        for (; *p; p++) {
            if (quote) {
                if (*p == '\\' && p[1]) p++;
                else if (*p == '"') quote = 0;
                continue;
            }
            if (*p == '"') { quote = 1; continue; }
            if (*p == '(' || *p == '[' || *p == '{') depth++;
            else if (*p == ')' || *p == ']' || *p == '}') depth--;
            else if (depth == 0 && (*p == ';' || *p == '\n')) break;
        }
        char *one = trim_dup(start, (size_t)(p - start));
        /* `if (...) print ...; else print ...` 的 else 与 then 之间用分号隔开，
           不能在这里把 else 拆成独立语句；把整条 if-else 作为一个单元交给
           aexec_stmt。 */
        if (strncmp(start, "if", 2) == 0 && !is_ident_char((unsigned char)start[2])) {
            const char *r = p;
            while (*r == ';' || isspace((unsigned char)*r)) r++;
            if (strncmp(r, "else", 4) == 0 && (!r[4] || isspace((unsigned char)r[4]) || r[4] == '{')) {
                const char *e = r + 4;
                while (*e && isspace((unsigned char)*e)) e++;
                if (*e == '{') {
                    int d = 1;
                    for (e++; *e && d; e++) {
                        if (*e == '{') d++;
                        else if (*e == '}') d--;
                    }
                } else {
                    while (*e && *e != ';' && *e != '\n') e++;
                }
                p = e;
                xfree(one);
                one = trim_dup(start, (size_t)(p - start));
            }
        }
        aexec_stmt(one);
        xfree(one);
        if (g_break || g_continue || g_next || g_exit) return;
    }
}

static void aexec_single(const char *s) {
    const char *p = s;
    while (*p && isspace((unsigned char)*p)) p++;
    if (*p == '{') {
        const char *end = p + strlen(p);
        while (end > p && end[-1] != '}') end--;
        char *body = xstrndup(p + 1, (size_t)((end - 1) - (p + 1)));
        aexec_block(body);
        xfree(body);
    } else {
        aexec_stmt(p);
    }
}

static int split_args(const char *s, strvec *out) {
    int depth = 0, quote = 0;
    const char *start = s;
    for (const char *p = s;; p++) {
        if (*p) {
            if (quote) {
                if (*p == '\\' && p[1]) p++;
                else if (*p == '"') quote = 0;
                continue;
            }
            if (*p == '"') { quote = 1; continue; }
            if (*p == '(' || *p == '[' || *p == '{') depth++;
            else if (*p == ')' || *p == ']' || *p == '}') depth--;
            if (*p != ',' || depth != 0) continue;
        }
        char *one = trim_dup(start, (size_t)(p - start));
        if (*one) sv_push_own(out, one);
        else xfree(one);
        if (!*p) break;
        start = p + 1;
    }
    return (int)out->count;
}

static void awk_print_args(const char *args, int newline) {
    strvec av;
    sv_init(&av);
    split_args(args, &av);
    const char *ofs = awk_get_var_text("OFS");
    if (av.count == 0) {
        out(g_record ? g_record : "");
        out(awk_get_var_text("ORS"));
    } else {
        for (size_t i = 0; i < av.count; i++) {
            aparse ps = {av.items[i]};
            aval v = aexpr(&ps, 0);
            char *s = aval_to_str(&v);
            if (i) out(ofs);
            out(s);
            xfree(s);
            aval_free(&v);
        }
        if (newline) out(awk_get_var_text("ORS"));
    }
    sv_free(&av);
}

static void awk_printf_args(const char *args) {
    strvec av;
    sv_init(&av);
    split_args(args, &av);
    if (av.count == 0) { sv_free(&av); return; }
    aparse fp = {av.items[0]};
    aval fv = aexpr(&fp, 0);
    char *fmt = aval_to_str(&fv);
    aval_free(&fv);

    strbuf b;
    sb_init(&b);
    size_t argi = 1;
    for (const char *p = fmt; *p; p++) {
        if (*p != '%') { sb_addc(&b, *p); continue; }
        if (p[1] == '%') { sb_addc(&b, '%'); p++; continue; }
        const char *spec = p;
        p++;
        while (*p && strchr("-+ #0", *p)) p++;
        while (*p && (isdigit((unsigned char)*p) || *p == '.')) p++;
        char conv = *p;
        if (!conv) { p = spec; break; }
        char fmtone[64];
        size_t n = (size_t)(p - spec + 1);
        if (n >= sizeof(fmtone)) n = sizeof(fmtone) - 1;
        memcpy(fmtone, spec, n);
        fmtone[n] = 0;
        aval a = aval_num(0);
        if (argi < av.count) {
            aparse ap = {av.items[argi]};
            a = aexpr(&ap, 0);
            argi++;
        }
        char tmp[512];
        if (conv == 's') {
            char *s = aval_to_str(&a);
            snprintf(tmp, sizeof(tmp), fmtone, s);
            xfree(s);
        } else if (conv == 'c') {
            snprintf(tmp, sizeof(tmp), fmtone, (int)aval_to_num(&a));
        } else if (conv == 'd' || conv == 'i' || conv == 'o' || conv == 'x' || conv == 'X' ||
                   conv == 'u') {
            snprintf(tmp, sizeof(tmp), fmtone, (long long)aval_to_num(&a));
        } else {
            snprintf(tmp, sizeof(tmp), fmtone, aval_to_num(&a));
        }
        sb_adds(&b, tmp);
        aval_free(&a);
    }
    out(sb_cstr(&b));
    sb_free(&b);
    xfree(fmt);
    sv_free(&av);
}

static int valid_lvalue(const char *s, char **name, char **key) {
    *name = *key = NULL;
    const char *p = s;
    while (*p && isspace((unsigned char)*p)) p++;
    if (!is_ident_start((unsigned char)*p)) return 0;
    const char *st = p;
    while (is_ident_char((unsigned char)*p)) p++;
    *name = xstrndup(st, (size_t)(p - st));
    while (*p && isspace((unsigned char)*p)) p++;
    if (*p == '[') {
        p++;
        const char *ks = p;
        int depth = 1;
        while (*p && depth) {
            if (*p == '[') depth++;
            else if (*p == ']') depth--;
            if (depth) p++;
        }
        *key = trim_dup(ks, (size_t)(p - ks));
    }
    return 1;
}

static char *eval_key_text(const char *keytext) {
    aparse kp = {keytext};
    aval kv = aexpr(&kp, 0);
    char *ks = aval_to_str(&kv);
    aval_free(&kv);
    return ks;
}

static aval lvalue_get(const char *name, const char *keytext) {
    if (keytext) {
        char *ks = eval_key_text(keytext);
        aval *slot = awk_array_slot(name, ks, 0);
        aval v = slot ? aval_copy(slot) : aval_num(0);
        xfree(ks);
        return v;
    }
    return awk_get_var(name);
}

static void lvalue_set(const char *name, const char *keytext, aval v) {
    if (keytext) {
        char *ks = eval_key_text(keytext);
        aval *slot = awk_array_slot(name, ks, 1);
        aval_free(slot);
        *slot = v;
        xfree(ks);
    } else {
        awk_set_var(name, v);
    }
}

static void aexec_stmt(const char *stmt) {
    const char *p = stmt;
    while (*p && isspace((unsigned char)*p)) p++;
    if (!*p) return;

    if (strncmp(p, "print", 5) == 0 && (!p[5] || isspace((unsigned char)p[5]))) {
        awk_print_args(p + 5, 1);
        return;
    }
    if (strncmp(p, "printf", 6) == 0 && (!p[6] || isspace((unsigned char)p[6]))) {
        awk_printf_args(p + 6);
        return;
    }
    if (strcmp(p, "next") == 0) { g_next = 1; return; }
    if (strncmp(p, "exit", 4) == 0 && (!p[4] || isspace((unsigned char)p[4]))) {
        if (p[4]) {
            aparse ps = {p + 4};
            aval v = aexpr(&ps, 0);
            g_exit_code = (int)aval_to_num(&v);
            aval_free(&v);
        }
        g_exit = 1;
        return;
    }
    if (strcmp(p, "break") == 0) { g_break = 1; return; }
    if (strcmp(p, "continue") == 0) { g_continue = 1; return; }

    if (strncmp(p, "if", 2) == 0 && isspace((unsigned char)p[2])) {
        const char *q = p + 2;
        while (*q && isspace((unsigned char)*q)) q++;
        if (*q != '(') return;
        const char *close = q;
        int depth = 0;
        for (; *close; close++) {
            if (*close == '(') depth++;
            else if (*close == ')' && --depth == 0) break;
        }
        char *cond = xstrndup(q + 1, (size_t)(close - q - 1));
        aparse ps = {cond};
        aval cv = aexpr(&ps, 0);
        int truth = aval_truth(&cv);
        aval_free(&cv);
        xfree(cond);

        const char *body = close + 1;
        while (*body && isspace((unsigned char)*body)) body++;
        const char *end = body;
        if (*body == '{') {
            depth = 1;
            for (end = body + 1; *end && depth; end++) {
                if (*end == '{') depth++;
                else if (*end == '}') depth--;
            }
        } else {
            while (*end && *end != ';' && *end != '\n') end++;
        }
        char *then_s = trim_dup(body, (size_t)(end - body));
        if (truth) aexec_single(then_s);
        xfree(then_s);

        const char *rest = end;
        while (*rest && (isspace((unsigned char)*rest) || *rest == ';')) rest++;
        if (strncmp(rest, "else", 4) == 0 && (!rest[4] || isspace((unsigned char)rest[4]) || rest[4] == '{')) {
            rest += 4;
            while (*rest && isspace((unsigned char)*rest)) rest++;
            if (!truth) aexec_single(rest);
        }
        return;
    }

    if (strncmp(p, "while", 5) == 0 && isspace((unsigned char)p[5])) {
        const char *q = p + 5;
        while (*q && isspace((unsigned char)*q)) q++;
        if (*q != '(') return;
        const char *close = q;
        int depth = 0;
        for (; *close; close++) {
            if (*close == '(') depth++;
            else if (*close == ')' && --depth == 0) break;
        }
        char *cond = xstrndup(q + 1, (size_t)(close - q - 1));
        const char *body = close + 1;
        while (*body && isspace((unsigned char)*body)) body++;
        size_t blen = strlen(body);
        char *body_s = trim_dup(body, blen);
        int guard = 0;
        for (;;) {
            aparse ps = {cond};
            aval cv = aexpr(&ps, 0);
            int truth = aval_truth(&cv);
            aval_free(&cv);
            if (!truth || ++guard > 1000000) break;
            aexec_single(body_s);
            if (g_break) { g_break = 0; break; }
            if (g_continue) g_continue = 0;
            if (g_next || g_exit) break;
        }
        xfree(cond);
        xfree(body_s);
        return;
    }

    if (strncmp(p, "for", 3) == 0 && isspace((unsigned char)p[3])) {
        const char *q = p + 3;
        while (*q && isspace((unsigned char)*q)) q++;
        if (*q != '(') return;
        const char *close = q;
        int depth = 0;
        for (; *close; close++) {
            if (*close == '(') depth++;
            else if (*close == ')' && --depth == 0) break;
        }
        char *head = xstrndup(q + 1, (size_t)(close - q - 1));
        const char *body = close + 1;
        while (*body && isspace((unsigned char)*body)) body++;
        size_t blen = strlen(body);
        char *body_s = trim_dup(body, blen);

        /* `for (k in arr)`：遍历关联数组的键 */
        const char *inp = find_top(head, ' ');
        int is_in = 0;
        if (!strchr(head, ';')) {
            char *h = xstrdup(head);
            char *save = NULL;
            char *w1 = strtok_s(h, " \t", &save);
            char *w2 = strtok_s(NULL, " \t", &save);
            char *w3 = strtok_s(NULL, " \t", &save);
            if (w1 && w2 && w3 && strcmp(w2, "in") == 0) {
                aarray *a = awk_array(w3, 0);
                if (a) {
                    is_in = 1;
                    for (size_t k = 0; k < a->count && !g_exit; k++) {
                        awk_set_var(w1, aval_str(a->items[k].key));
                        aexec_single(body_s);
                        if (g_break) { g_break = 0; break; }
                        if (g_continue) g_continue = 0;
                        if (g_next || g_exit) break;
                    }
                }
            }
            xfree(h);
        }
        if (!is_in) {
            /* C 风格：init; cond; incr */
            char *s1 = (char *)find_top(head, ';');
            if (s1) {
                char *init = trim_dup(head, (size_t)(s1 - head));
                char *s2 = (char *)find_top(s1 + 1, ';');
                if (s2) {
                    char *cond = trim_dup(s1 + 1, (size_t)(s2 - (s1 + 1)));
                    char *incr = trim_dup(s2 + 1, strlen(s2 + 1));
                    aexec_stmt(init);
                    int guard = 0;
                    for (;;) {
                        aparse cp = {cond};
                        aval cv = aexpr(&cp, 0);
                        int truth = aval_truth(&cv);
                        aval_free(&cv);
                        if (!truth || ++guard > 1000000) break;
                        aexec_single(body_s);
                        if (g_break) { g_break = 0; break; }
                        if (g_continue) g_continue = 0;
                        if (g_next || g_exit) break;
                        aexec_stmt(incr);
                    }
                    xfree(cond);
                    xfree(incr);
                }
                xfree(init);
            }
        }
        xfree(head);
        xfree(body_s);
        (void)inp;
        return;
    }

    /* 赋值：先找顶层赋值运算符，避免把 ==、>= 当成赋值 */
    int depth = 0, quote = 0;
    const char *as = NULL;
    int aoplen = 0;
    for (const char *q = p; *q; q++) {
        if (quote) {
            if (*q == '\\' && q[1]) q++;
            else if (*q == '"') quote = 0;
            continue;
        }
        if (*q == '"') { quote = 1; continue; }
        if (*q == '(' || *q == '[') depth++;
        else if (*q == ')' || *q == ']') depth--;
        if (depth) continue;
        if ((*q == '=' && q[1] != '=') || ((*q == '+' || *q == '-' || *q == '*' || *q == '/' ||
                                           *q == '%') && q[1] == '=')) {
            as = q;
            aoplen = (*q == '=') ? 1 : 2;
            break;
        }
    }
    if (as) {
        char *lhs = trim_dup(p, (size_t)(as - p));
        char *name = NULL, *key = NULL;
        if (!valid_lvalue(lhs, &name, &key)) {
            xfree(lhs);
            return;
        }
        xfree(lhs);
        const char *rhs = as + aoplen;
        aparse ps = {rhs};
        aval rv = aexpr(&ps, 0);
        if (aoplen == 1) {
            lvalue_set(name, key, rv);
            xfree(name);
            xfree(key);
            return;
        }
        aval old = lvalue_get(name, key);
        char op = as[0];
        double a = aval_to_num(&old), b = aval_to_num(&rv);
        double r = (op == '+') ? a + b : (op == '-') ? a - b : (op == '*') ? a * b
                 : (op == '/') ? (b == 0 ? 0 : a / b) : (b == 0 ? 0 : fmod(a, b));
        aval_free(&old);
        aval_free(&rv);
        lvalue_set(name, key, aval_num(r));
        xfree(name);
        xfree(key);
        return;
    }

    /* 后缀 ++/--：count[$1]++、i++ */
    size_t slen = strlen(p);
    if (slen > 2 && p[slen - 2] == '+' && p[slen - 1] == '+') {
        char *lhs = trim_dup(p, slen - 2);
        char *name = NULL, *key = NULL;
        if (valid_lvalue(lhs, &name, &key)) {
            aval old = lvalue_get(name, key);
            double v = aval_to_num(&old) + 1;
            aval_free(&old);
            lvalue_set(name, key, aval_num(v));
        }
        xfree(name);
        xfree(key);
        xfree(lhs);
        return;
    }

    aparse ps = {p};
    aval v = aexpr(&ps, 0);
    aval_free(&v);
}

/* ---------------------------------------------------------------- program */

static const char *skip_ws(const char *p) {
    while (*p && isspace((unsigned char)*p)) p++;
    return p;
}

static char *capture_block(const char **pp) {
    const char *p = *pp;
    p = skip_ws(p);
    if (*p != '{') return NULL;
    int depth = 1;
    int quote = 0;
    const char *start = ++p;
    for (; *p; p++) {
        if (quote) {
            if (*p == '\\' && p[1]) p++;
            else if (*p == '"') quote = 0;
            continue;
        }
        if (*p == '"') { quote = 1; continue; }
        if (*p == '{') depth++;
        else if (*p == '}') {
            depth--;
            if (!depth) break;
        }
    }
    char *body = xstrndup(start, (size_t)(p - start));
    if (*p == '}') p++;
    *pp = p;
    return body;
}

static void add_rule(int kind, const char *pat, const char *action) {
    g_rules = (arule *)xrealloc(g_rules, (g_nrules + 1) * sizeof(arule));
    g_rules[g_nrules].kind = kind;
    g_rules[g_nrules].pattern = pat ? xstrdup(pat) : NULL;
    g_rules[g_nrules].action = action ? xstrdup(action) : NULL;
    g_nrules++;
}

static int compile_program(const char *prog) {
    const char *p = prog;
    while (*p) {
        p = skip_ws(p);
        while (*p == ';') p = skip_ws(p + 1);
        if (!*p) break;
        int kind = 0;
        if (strncmp(p, "BEGIN", 5) == 0 && (isspace((unsigned char)p[5]) || p[5] == '{')) {
            kind = 1;
            p = skip_ws(p + 5);
        } else if (strncmp(p, "END", 3) == 0 && (isspace((unsigned char)p[3]) || p[3] == '{')) {
            kind = 2;
            p = skip_ws(p + 3);
        }
        char *block = capture_block(&p);
        if (block) {
            add_rule(kind, NULL, block);
            xfree(block);
            continue;
        }
        if (kind) return -1; /* BEGIN/END 后面必须有动作块 */
        /* 模式：读到顶层 { 或分号/行尾 */
        const char *st = p;
        int depth = 0, quote = 0;
        for (; *p; p++) {
            if (quote) {
                if (*p == '\\' && p[1]) p++;
                else if (*p == '"') quote = 0;
                continue;
            }
            if (*p == '"') { quote = 1; continue; }
            if (*p == '(' || *p == '[') depth++;
            else if (*p == ')' || *p == ']') depth--;
            else if (depth == 0 && (*p == '{' || *p == ';' || *p == '\n')) break;
        }
        char *pat = trim_dup(st, (size_t)(p - st));
        block = capture_block(&p);
        if (!block) {
            /* 只有模式没有动作：awk 默认 print $0 */
            if (*pat) add_rule(0, pat, "print $0");
            xfree(pat);
            if (*p == ';' || *p == '\n') p++;
            continue;
        }
        add_rule(0, *pat ? pat : NULL, block);
        xfree(pat);
        xfree(block);
        if (*p == ';' || *p == '\n') p++;
    }
    return 0;
}

/* 按 FS 切分当前记录。FS 只支持单字符或空白，覆盖绝大多数命令行用法。 */
static void split_record(const char *fs) {
    for (int i = 0; i < g_nf; i++) xfree(g_fields[i]);
    xfree(g_fields);
    g_fields = NULL;
    g_nf = 0;
    if (!g_record) return;
    if (!fs || !*fs || strcmp(fs, " ") == 0) {
        const char *p = g_record;
        while (*p) {
            while (*p && isspace((unsigned char)*p)) p++;
            if (!*p) break;
            const char *st = p;
            while (*p && !isspace((unsigned char)*p)) p++;
            g_fields = (char **)xrealloc(g_fields, (g_nf + 1) * sizeof(char *));
            g_fields[g_nf++] = xstrndup(st, (size_t)(p - st));
        }
    } else {
        char sep = fs[0];
        const char *st = g_record;
        for (const char *p = g_record;; p++) {
            if (*p == sep || !*p) {
                g_fields = (char **)xrealloc(g_fields, (g_nf + 1) * sizeof(char *));
                g_fields[g_nf++] = xstrndup(st, (size_t)(p - st));
                if (!*p) break;
                st = p + 1;
            }
        }
    }
}

static int run_action(const char *action) {
    g_break = g_continue = 0;
    aexec_block(action);
    int stop = g_next || g_exit;
    g_next = 0;
    return stop;
}

static int rule_match(const char *pat) {
    if (!pat || !*pat) return 1;
    aparse ps = {pat};
    aval v = aexpr(&ps, 0);
    int ok = aval_truth(&v);
    aval_free(&v);
    return ok;
}

/* awk — 按模式处理文本。
 * 用法：awk [-F 分隔符] [-v 变量=值] '程序' [文件...]
 */
int applet_awk(int argc, char **argv) {
    const char *fs = " ";
    char **files = NULL;
    int nfiles = 0;
    const char *prog = NULL;
    strvec vset;
    sv_init(&vset);
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (strcmp(a, "--") == 0) { i++; if (i < argc) prog = argv[i++]; break; }
        if (strcmp(a, "-F") == 0 && i + 1 < argc) { fs = argv[++i]; continue; }
        if (strncmp(a, "-F", 2) == 0 && a[2]) { fs = a + 2; continue; }
        if (strcmp(a, "-v") == 0 && i + 1 < argc) {
            sv_push(&vset, argv[++i]); /* 先记下，等全局表重置后再应用 */
            continue;
        }
        if (a[0] == '-' && a[1]) {
            errf("awk: invalid option -- '%c'\n", a[1]);
            return 2;
        }
        prog = a;
        i++;
        break;
    }
    if (!prog) {
        errf("awk: missing program\n");
        return 2;
    }
    for (int i = 1; i < argc; i++) {
        /* 第二轮只收集程序之后的文件；上面的循环已经消费到程序位置 */
        (void)i;
        break;
    }
    int prog_pos = 0;
    for (int i = 1; i < argc; i++) {
        if (argv[i] == prog) { prog_pos = i + 1; break; }
    }
    for (int i = prog_pos; i < argc; i++) {
        files = (char **)xrealloc(files, (nfiles + 1) * sizeof(char *));
        files[nfiles++] = argv[i];
    }

    g_rules = NULL;
    g_nrules = 0;
    g_vars = NULL;
    g_nvars = 0;
    g_arrays = NULL;
    g_narrays = 0;
    g_fields = NULL;
    g_nf = 0;
    g_record = NULL;
    g_nr = g_fnr = 0;
    g_filename = NULL;
    g_exit_code = 0;
    g_next = g_exit = g_break = g_continue = 0;

    awk_set_var("FS", aval_str(fs));
    awk_set_var("OFS", aval_str(" "));
    awk_set_var("ORS", aval_str("\n"));
    for (size_t i = 0; i < vset.count; i++) {
        char *eq = strchr(vset.items[i], '=');
        if (!eq) continue;
        char *name = xstrndup(vset.items[i], (size_t)(eq - vset.items[i]));
        awk_set_var(name, aval_str(eq + 1));
        xfree(name);
    }
    sv_free(&vset);

    if (compile_program(prog) < 0) {
        errf("awk: syntax error in program\n");
        return 2;
    }

    for (size_t i = 0; i < g_nrules; i++)
        if (g_rules[i].kind == 1) run_action(g_rules[i].action);

    int status = 0;
    int need_input = 0;
    for (size_t i = 0; i < g_nrules; i++)
        if (g_rules[i].kind != 1) need_input = 1;
    if (need_input && !g_exit && nfiles == 0) {
        strbuf sb;
        sb_init(&sb);
        read_stdin_all(&sb);
        char *copy = xstrndup(sb.data ? sb.data : "", sb.len);
        strvec lines;
        sv_init(&lines);
        split_lines(copy, sb.len, &lines);
        g_filename = "-";
        for (size_t k = 0; k < lines.count && !g_exit; k++) {
            xfree(g_record);
            g_record = xstrdup(lines.items[k]);
            g_nr++;
            g_fnr++;
            split_record(awk_get_var_text("FS"));
            for (size_t r = 0; r < g_nrules; r++) {
                if (g_rules[r].kind != 0) continue;
                if (!rule_match(g_rules[r].pattern)) continue;
                if (run_action(g_rules[r].action)) break;
            }
        }
        sv_free(&lines);
        xfree(copy);
        sb_free(&sb);
    } else if (need_input && !g_exit) {
        for (int f = 0; f < nfiles && !g_exit; f++) {
            size_t len = 0;
            char *data = read_file_all("awk", files[f], &len);
            if (!data) { status = 2; continue; }
            g_filename = files[f];
            g_fnr = 0;
            strvec lines;
            sv_init(&lines);
            split_lines(data, len, &lines);
            for (size_t k = 0; k < lines.count && !g_exit; k++) {
                xfree(g_record);
                g_record = xstrdup(lines.items[k]);
                g_nr++;
                g_fnr++;
                split_record(awk_get_var_text("FS"));
                for (size_t r = 0; r < g_nrules; r++) {
                    if (g_rules[r].kind != 0) continue;
                    if (!rule_match(g_rules[r].pattern)) continue;
                    if (run_action(g_rules[r].action)) break;
                }
            }
            sv_free(&lines);
            xfree(data);
        }
    }

    for (size_t i = 0; i < g_nrules; i++)
        if (g_rules[i].kind == 2) run_action(g_rules[i].action);

    for (size_t i = 0; i < g_nrules; i++) {
        xfree(g_rules[i].pattern);
        xfree(g_rules[i].action);
    }
    xfree(g_rules);
    for (size_t i = 0; i < g_nvars; i++) {
        xfree(g_vars[i].name);
        aval_free(&g_vars[i].v);
    }
    xfree(g_vars);
    for (size_t i = 0; i < g_narrays; i++) {
        xfree(g_arrays[i].name);
        for (size_t k = 0; k < g_arrays[i].count; k++) {
            xfree(g_arrays[i].items[k].key);
            aval_free(&g_arrays[i].items[k].v);
        }
        xfree(g_arrays[i].items);
    }
    xfree(g_arrays);
    for (int i = 0; i < g_nf; i++) xfree(g_fields[i]);
    xfree(g_fields);
    xfree(g_record);
    xfree(files);
    return g_exit_code ? g_exit_code : status;
}
