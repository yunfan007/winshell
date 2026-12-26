/* ============================================================================
 * arith.c — $(( ... )) 算术求值器
 *
 * 支持 bash 的 C 风格表达式：赋值与逗号、三目、位运算、逻辑、比较、**、
 * 前后缀自增、进制前缀（0x/0/16#）、变量引用（值再按算术递归解析）。
 * 全部按 64 位有符号计算，溢出按 C 的 long long 回绕，不做溢出检查。
 *
 * 约定
 *   - 解析失败返回 0 并置错误标志，由调用方决定是报错还是当成 0；
 *   - 变量值本身可能是表达式，解析深度有上限，防止 a=$((a)) 这类自引用爆栈；
 *   - 除零、模零必须报错而不是让进程崩溃（Windows 上没有 SIGFPE 兜底）。
 *
 * 相关文档：《技术说明书》5.7 节。
 * ==========================================================================*/
#include "shell.h"
#include <ctype.h>

typedef struct {
    shell *sh;
    const char *p;
    int err;
    int assign_err; /* 变量只读/非法引用导致的写回失败 */
    int depth;
    int quiet; /* >0：正在求值短路分支，只消费语法，不写变量、不报运行时错误 */
} arith;

/* 逗号层：最低优先级，依次求值各赋值表达式，结果是最后一个的值。 */
static long long ar_comma(arith *a);
/* 赋值层：识别 = += -= *= /= %= <<= >>= &= ^= |=，右侧按赋值层右结合求值后写回变量。
 * 赋值表达式自身的值就是写入后的新值；左值必须是变量名。
 */
static long long ar_assign(arith *a);
/* 三目 ?:：只求值被选中的分支，条件本身按“非 0 为真”判断。
 */
static long long ar_ternary(arith *a);
/* 对外入口：初始化解析器、求值、检查是否消费完整个串。*out 返回结果，
 * 语法错误或除零返回 -1；depth 由调用方传入以限制递归。
 */
int arith_eval_depth(shell *sh, const char *text, long long *out, int depth);

static void ar_ws(arith *a) {
    while (*a->p == ' ' || *a->p == '\t' || *a->p == '\n' || *a->p == '\r') a->p++;
}

static void ar_fail(arith *a) {
    if (!a->quiet) a->err = 1;
}

/* ---- values ---------------------------------------------------------- */
/* 把变量值当表达式递归求值，depth 限制嵌套深度，超过上限返回 0 并置错误，
 * 防止 a=$((a)) 这类自引用把栈打爆。空值按 0 处理。
 */
static long long ar_value_text(shell *sh, const char *text, int depth);

/* 解析数字字面量：0x 十六进制、0 开头八进制、base#digits 任意进制、十进制。
 * 返回 64 位值并更新 end；遇到非法字符就停，由上层判断是否合法。
 */
static long long ar_number(const char *s, const char **end) {
    /* base#digits, 0x, 0octal, decimal */
    const char *p = s;
    if (isdigit((unsigned char)*p)) {
        char *hash = NULL;
        long base = strtol(p, &hash, 10);
        if (hash && *hash == '#' && base >= 2 && base <= 64) {
            const char *q = hash + 1;
            long long v = 0;
            int any = 0;
            for (; *q; q++) {
                int d;
                if (*q >= '0' && *q <= '9') d = *q - '0';
                else if (*q >= 'a' && *q <= 'z') d = *q - 'a' + 10;
                else if (*q >= 'A' && *q <= 'Z') d = *q - 'A' + 36;
                else if (*q == '@') d = 62;
                else if (*q == '_') d = 63;
                else break;
                if (d >= base) break;
                v = v * base + d;
                any = 1;
            }
            if (any) {
                *end = q;
                return v;
            }
        }
    }
    return strtoll(s, (char **)end, 0);
}

static long long ar_value_text(shell *sh, const char *text, int depth) {
    if (!text || !*text) return 0;
    if (depth > 8) return 0;
    const char *end = NULL;
    long long v = ar_number(text, &end);
    while (end && (*end == ' ' || *end == '\t')) end++;
    if (end && *end == 0 && end != text) return v;
    /* the value is not a plain number: treat it as an expression */
    long long out = 0;
    if (arith_eval_depth(sh, text, &out, depth + 1) == 0) return out;
    return v;
}

static const char *ar_name(const char *p, size_t *len) {
    const char *s = p;
    if (!(isalpha((unsigned char)*p) || *p == '_')) return NULL;
    while (isalnum((unsigned char)*p) || *p == '_') p++;
    *len = (size_t)(p - s);
    return s;
}

/* 取变量并转成整数：未设置或空串为 0，非法文本也按 0（bash 的宽松行为）；
 * 转换不修改变量本身，写回只发生在赋值运算里。
 */
static long long ar_var_get(arith *a, const char *name, size_t len) {
    char *nm = xstrndup(name, len);
    long long v = 0;
    char saved[64];
    if (len < sizeof(saved)) {
        memcpy(saved, name, len);
        saved[len] = 0;
        const char *raw = var_get(&a->sh->vars, saved);
        if (raw) v = ar_value_text(a->sh, raw, a->depth);
    } else {
        const char *raw = var_get(&a->sh->vars, nm);
        if (raw) v = ar_value_text(a->sh, raw, a->depth);
    }
    xfree(nm);
    return v;
}

static void ar_var_set(arith *a, const char *name, size_t len, long long v) {
    if (a->quiet) return;
    char *nm = xstrndup(name, len);
    char buf[32];
    snprintf(buf, sizeof(buf), "%lld", v);
    int rc = var_set(&a->sh->vars, nm, buf);
    if (rc < 0) {
        errf("winshell: %s: %s\n", nm, var_error_reason(rc));
        ar_fail(a);
        a->assign_err = 1;
    }
    xfree(nm);
}

/* ---- primaries ------------------------------------------------------- */
static long long ar_primary(arith *a) {
    ar_ws(a);
    if (*a->p == '(') {
        a->p++;
        long long v = ar_comma(a);
        ar_ws(a);
        if (*a->p == ')') a->p++;
        else ar_fail(a);
        return v;
    }
    if (*a->p == '$') { /* $x and ${x} inside $(( )) */
        a->p++;
        if (*a->p == '{') {
            const char *start = ++a->p;
            while (*a->p && *a->p != '}') a->p++;
            char *nm = xstrndup(start, (size_t)(a->p - start));
            const char *raw = var_get(&a->sh->vars, nm);
            long long v = raw ? ar_value_text(a->sh, raw, a->depth) : 0;
            xfree(nm);
            if (*a->p == '}') a->p++;
            return v;
        }
        size_t len = 0;
        const char *nm = ar_name(a->p, &len);
        if (nm) {
            a->p += len;
            return ar_var_get(a, nm, len);
        }
        if (isdigit((unsigned char)*a->p) || *a->p == '?' || *a->p == '#') {
            char one[2] = {*a->p, 0};
            a->p++;
            const char *raw = var_get(&a->sh->vars, one);
            return raw ? ar_value_text(a->sh, raw, a->depth) : 0;
        }
        return 0;
    }
    if (isdigit((unsigned char)*a->p) || isalpha((unsigned char)*a->p)) {
        const char *end = NULL;
        long long v = ar_number(a->p, &end);
        if (end && end != a->p) {
            a->p = end;
            return v;
        }
    }
    size_t len = 0;
    const char *nm = ar_name(a->p, &len);
    if (nm) {
        a->p += len;
        return ar_var_get(a, nm, len);
    }
    ar_fail(a);
    return 0;
}

/* 后缀 ++/--：先取旧值，再写回 ±1，表达式的值是旧值。
 * 只能作用于变量，其他左值报错。
 */
static long long ar_postfix(arith *a) {
    ar_ws(a);
    /* name++ / name-- */
    if (isalpha((unsigned char)*a->p) || *a->p == '_') {
        size_t len = 0;
        const char *nm = ar_name(a->p, &len);
        const char *save = a->p;
        a->p += len;
        ar_ws(a);
        if (a->p[0] == '+' && a->p[1] == '+' && a->p[2] != '+') {
            long long old = ar_var_get(a, nm, len);
            a->p += 2;
            ar_var_set(a, nm, len, old + 1);
            return old;
        }
        if (a->p[0] == '-' && a->p[1] == '-' && a->p[2] != '-') {
            long long old = ar_var_get(a, nm, len);
            a->p += 2;
            ar_var_set(a, nm, len, old - 1);
            return old;
        }
        a->p = save;
    }
    return ar_primary(a);
}

/* 一元运算：+ - ! ~ 与前缀 ++/--。前缀自增先把变量加一，表达式的值
 * 是新值——这与后缀的区别是 C 语义的核心之一。
 */
static long long ar_unary(arith *a) {
    ar_ws(a);
    if (a->p[0] == '-' && a->p[1] != '-') {
        a->p++;
        return -ar_unary(a);
    }
    if (a->p[0] == '-' && a->p[1] == '-' && a->p[2] != '-') { /* --x */
        a->p += 2;
        ar_ws(a);
        size_t len = 0;
        const char *nm = ar_name(a->p, &len);
        if (!nm) {
            ar_fail(a);
            return 0;
        }
        a->p += len;
        long long v = ar_var_get(a, nm, len) - 1;
        ar_var_set(a, nm, len, v);
        return v;
    }
    if (a->p[0] == '+' && a->p[1] == '+') { /* ++x */
        a->p += 2;
        ar_ws(a);
        size_t len = 0;
        const char *nm = ar_name(a->p, &len);
        if (!nm) {
            ar_fail(a);
            return 0;
        }
        a->p += len;
        long long v = ar_var_get(a, nm, len) + 1;
        ar_var_set(a, nm, len, v);
        return v;
    }
    if (*a->p == '+') {
        a->p++;
        return ar_unary(a);
    }
    if (*a->p == '~') {
        a->p++;
        return ~ar_unary(a);
    }
    if (*a->p == '!') {
        a->p++;
        return !ar_unary(a);
    }
    return ar_postfix(a);
}

/* ** 右结合：2**3**2 = 2**(3**2)。负指数按 0 处理（整数运算没有分数），
 * 底数为 0 且指数为 0 时返回 1（与 C 库 pow 的约定一致）。
 */
static long long ar_power(arith *a) {
    long long base = ar_unary(a);
    ar_ws(a);
    if (a->p[0] == '*' && a->p[1] == '*' && a->p[2] != '=') {
        a->p += 2;
        long long e = ar_power(a); /* right associative */
        if (e < 0) return 0;
        long long r = 1;
        while (e-- > 0) r *= base;
        return r;
    }
    return base;
}

/* 乘除模：同优先级左结合。除零与模零必须报错并终止求值，
 * 不能像 C 那样触发未定义行为。
 */
static long long ar_mul(arith *a) {
    long long v = ar_power(a);
    for (;;) {
        ar_ws(a);
        char op = *a->p;
        if ((op != '*' && op != '/' && op != '%') || a->p[1] == '*' || a->p[1] == '=')
            return v;
        a->p++;
        long long r = ar_power(a);
        if ((op == '/' || op == '%') && r == 0) {
            ar_fail(a);
            return 0;
        }
        if (op == '*') v *= r;
        else if (op == '/') v /= r;
        else v %= r;
        if (a->err) return 0;
    }
}

/* 加减：同优先级左结合；溢出按 long long 回绕，不做检查。
 */
static long long ar_add(arith *a) {
    long long v = ar_mul(a);
    for (;;) {
        ar_ws(a);
        char op = *a->p;
        if ((op != '+' && op != '-') || a->p[1] == '+' || a->p[1] == '-' || a->p[1] == '=')
            return v;
        a->p++;
        long long r = ar_mul(a);
        v = (op == '+') ? v + r : v - r;
        if (a->err) return 0;
    }
}

/* 移位：<< >> 左结合。移位位数小于 0 或大于等于 63 时结果按 0（右移负数按符号位），
 * 因为 C 对越界移位是未定义行为（这里按 0 处理，右移负数按符号位）。
 */
static long long ar_shift(arith *a) {
    long long v = ar_add(a);
    for (;;) {
        ar_ws(a);
        if (a->p[0] == '<' && a->p[1] == '<' && a->p[2] != '=') {
            a->p += 2;
            long long r = ar_add(a);
            v = (r >= 0 && r < 63) ? (long long)((unsigned long long)v << r) : 0;
            continue;
        }
        if (a->p[0] == '>' && a->p[1] == '>' && a->p[2] != '=') {
            a->p += 2;
            long long r = ar_add(a);
            v = (r >= 0 && r < 63) ? (v >> r) : (v < 0 ? -1 : 0);
            continue;
        }
        return v;
    }
}

/* 关系比较 < <= > >=，结果为 0/1；左结合，但连续比较的语义按
 * C 处理（(a<b)<c），不扩展成 Python 式的链式比较。
 */
static long long ar_rel(arith *a) {
    long long v = ar_shift(a);
    for (;;) {
        ar_ws(a);
        int op = 0;
        if (a->p[0] == '<' && a->p[1] == '=') op = 2;
        else if (a->p[0] == '>' && a->p[1] == '=') op = 4;
        else if (a->p[0] == '<' && a->p[1] != '<') op = 1;
        else if (a->p[0] == '>' && a->p[1] != '>') op = 3;
        if (!op) return v;
        /* op codes: 1 `<`, 2 `<=`, 3 `>`, 4 `>=` — only the two-character
           operators take two bytes, `>` alone must not swallow its operand */
        a->p += (op == 2 || op == 4) ? 2 : 1;
        long long r = ar_shift(a);
        switch (op) {
        case 1: v = v < r; break;
        case 2: v = v <= r; break;
        case 3: v = v > r; break;
        default: v = v >= r; break;
        }
    }
}

/* 相等比较 == !=，结果为 0/1。优先级低于关系比较，与 C 一致。
 */
static long long ar_eq(arith *a) {
    long long v = ar_rel(a);
    for (;;) {
        ar_ws(a);
        if (a->p[0] == '=' && a->p[1] == '=' && a->p[2] != '=') {
            a->p += 2;
            long long r = ar_rel(a);
            v = (v == r);
            continue;
        }
        if (a->p[0] == '!' && a->p[1] == '=') {
            a->p += 2;
            long long r = ar_rel(a);
            v = (v != r);
            continue;
        }
        return v;
    }
}

/* 按位与 &。注意它低于相等比较，因此 a==b&c 等价于 (a==b)&c，
 * 这正是 C 的优先级陷阱，实现必须照做。
 */
static long long ar_band(arith *a) {
    long long v = ar_eq(a);
    for (;;) {
        ar_ws(a);
        if (*a->p != '&' || a->p[1] == '&' || a->p[1] == '=') return v;
        a->p++;
        v &= ar_eq(a);
    }
}

/* 按位异或 ^，优先级低于 &、高于 |。
 */
static long long ar_bxor(arith *a) {
    long long v = ar_band(a);
    for (;;) {
        ar_ws(a);
        if (*a->p != '^' || a->p[1] == '=') return v;
        a->p++;
        v ^= ar_band(a);
    }
}

/* 按位或 |，优先级低于 ^；不要与逻辑 || 混淆。
 */
static long long ar_bor(arith *a) {
    long long v = ar_bxor(a);
    for (;;) {
        ar_ws(a);
        if (*a->p != '|' || a->p[1] == '|' || a->p[1] == '=') return v;
        a->p++;
        v |= ar_bxor(a);
    }
}

/* 逻辑与 &&：短路求值，左侧为 0 时不再求右侧（右侧可能有副作用，
 * 如 i++ 或除零）。
 */
static long long ar_land(arith *a) {
    long long v = ar_bor(a);
    for (;;) {
        ar_ws(a);
        if (!(a->p[0] == '&' && a->p[1] == '&')) return v;
        a->p += 2;
        if (!v) {
            a->quiet++;
            (void)ar_bor(a);
            a->quiet--;
            v = 0;
        } else {
            long long r = ar_bor(a);
            v = r != 0;
        }
    }
}

/* 逻辑或 ||：同样短路，左侧非 0 时不求右侧。
 */
static long long ar_lor(arith *a) {
    long long v = ar_land(a);
    for (;;) {
        ar_ws(a);
        if (!(a->p[0] == '|' && a->p[1] == '|')) return v;
        a->p += 2;
        if (v) {
            a->quiet++;
            (void)ar_land(a);
            a->quiet--;
            v = 1;
        } else {
            long long r = ar_land(a);
            v = r != 0;
        }
    }
}

static long long ar_ternary(arith *a) {
    long long c = ar_lor(a);
    ar_ws(a);
    if (*a->p != '?') return c;
    a->p++;
    long long t = 0, f = 0;
    if (c) {
        t = ar_comma(a);
        ar_ws(a);
        if (*a->p != ':') {
            ar_fail(a);
            return 0;
        }
        a->p++;
        a->quiet++;
        (void)ar_assign(a); /* 跳过未选中的分支，不产生副作用 */
        a->quiet--;
        return t;
    }
    a->quiet++;
    (void)ar_comma(a); /* 跳过选中的假分支 */
    a->quiet--;
    ar_ws(a);
    if (*a->p != ':') {
        ar_fail(a);
        return 0;
    }
    a->p++;
    f = ar_assign(a);
    return f;
}

/* assignment needs one token of lookahead: try `NAME op= expr`, else fall back
   to the ternary level with the input position restored */
static const char *assign_op(const char *p, int *advance) {
    static const char *ops[] = {"<<=", ">>=", "+=", "-=", "*=", "/=", "%=",
                                "&=",  "^=",  "|=", "="};
    static const int lens[] = {3, 3, 2, 2, 2, 2, 2, 2, 2, 2, 1};
    for (size_t i = 0; i < sizeof(ops) / sizeof(ops[0]); i++) {
        if (strncmp(p, ops[i], (size_t)lens[i]) == 0) {
            *advance = lens[i];
            return ops[i];
        }
    }
    return NULL;
}

static long long ar_apply(const char *op, long long old, long long rhs, int *bad) {
    if (!strcmp(op, "=")) return rhs;
    if (!strcmp(op, "+=")) return old + rhs;
    if (!strcmp(op, "-=")) return old - rhs;
    if (!strcmp(op, "*=")) return old * rhs;
    if (!strcmp(op, "/=")) {
        if (!rhs) {
            *bad = 1;
            return 0;
        }
        return old / rhs;
    }
    if (!strcmp(op, "%=")) {
        if (!rhs) {
            *bad = 1;
            return 0;
        }
        return old % rhs;
    }
    if (!strcmp(op, "<<=")) return (long long)((unsigned long long)old << (rhs & 63));
    if (!strcmp(op, ">>=")) return old >> (rhs & 63);
    if (!strcmp(op, "&=")) return old & rhs;
    if (!strcmp(op, "^=")) return old ^ rhs;
    return old | rhs;
}

static long long ar_assign(arith *a) {
    /* fast path: identifier followed by an assignment operator */
    ar_ws(a);
    size_t len = 0;
    const char *nm = ar_name(a->p, &len);
    if (nm) {
        const char *after = a->p + len;
        while (*after == ' ' || *after == '\t') after++;
        int adv = 0;
        const char *op = assign_op(after, &adv);
        if (op && !(after[0] == '=' && after[1] == '=')) {
            a->p = after + adv;
            long long rhs = ar_assign(a); /* 右结合；不吞掉顶层逗号 */
            long long old = ar_var_get(a, nm, len);
            int bad = 0;
            long long nv = ar_apply(op, old, rhs, &bad);
            if (bad) ar_fail(a);
            ar_var_set(a, nm, len, nv);
            return nv;
        }
    }
    return ar_ternary(a);
}

static long long ar_comma(arith *a) {
    long long v = ar_assign(a);
    for (;;) {
        ar_ws(a);
        if (*a->p != ',') return v;
        a->p++;
        v = ar_assign(a);
    }
}

int arith_eval_depth(shell *sh, const char *text, long long *out, int depth) {
    arith a;
    a.sh = sh;
    a.p = text;
    a.err = 0;
    a.assign_err = 0;
    a.depth = depth;
    a.quiet = 0;
    long long v = ar_comma(&a);
    ar_ws(&a);
    if (a.err || *a.p) return a.assign_err ? -2 : -1;
    *out = v;
    return 0;
}

int arith_eval(shell *sh, const char *text, long long *out) {
    return arith_eval_depth(sh, text, out, 0);
}
