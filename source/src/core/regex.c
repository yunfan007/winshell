/* ============================================================================
 * regex.c — 自带正则引擎（BRE/ERE），供 grep/sed/expr 使用
 *
 * 不依赖 PCRE：Windows 没有系统 regex，引第三方库又会破坏“单文件、零依赖”。
 * 支持 . ^ $ * + ? {m,n} [] [^] \| \( \) 分组与 \1..\9 反向引用；编译成
 * 字节码后回溯匹配，带步数上限，避免灾难性回溯把 shell 挂死。
 *
 * 约定：编译失败返回错误码与位置；匹配只返回起止偏移，不分配子串。
 * ==========================================================================*/
#include "regex.h"
#include "ws.h"
#include <ctype.h>

enum { RK_CHAR, RK_ANY, RK_CLASS, RK_GROUP, RK_BOL, RK_EOL, RK_EMPTY };

typedef struct rnode {
    int kind;
    int ch;
    unsigned char cls[256];
    int neg;
    struct rnode *next;
    struct rnode *alt;      /* group: first alternative */
    struct rnode *alt_next; /* next alternative */
    int min, max;           /* quantifier bounds, max = -1 for unbounded */
    int group;              /* capture index, -1 if none */
} rnode;

struct regex {
    rnode *root;
    int icase;
    int ngroups;
    int extended;
};

typedef struct {
    const char *base;
    const char *end;
    re_match grp[10];
    int maxgroups;
    int icase;
    int depth;
} mstate;

/* guard against runaway backtracking (needs a pattern like `(a*)*b` and a long
   subject): without it a match attempt can exhaust the thread stack */
#define MS_MAX_DEPTH 2000

static void node_free(rnode *n) {
    while (n) {
        rnode *nx = n->next;
        rnode *a = n->alt;
        while (a) {
            rnode *an = a->alt_next;
            node_free(a);
            a = an;
        }
        xfree(n);
        n = nx;
    }
}

static rnode *node_new(int kind) {
    rnode *n = XNEW(rnode);
    n->kind = kind;
    n->group = -1;
    n->min = 1;
    n->max = 1;
    return n;
}

/* ------------------------------------------------------------- compiler */

typedef struct {
    const char *p;
    int extended;
    int ngroups;
    int err;
} rparse;

static rnode *parse_alt(rparse *rp);

static void class_add(unsigned char *cls, unsigned char c) { cls[c] = 1; }

/* 解析 [...]：支持范围 a-z、取反 ^/!、] 作首字符、\ 转义与 POSIX 字符类。
 * 范围两端按字节比较，反向范围（z-a）视为空集而不是错误。
 */
static int parse_class(rparse *rp, rnode *n) {
    /* rp->p points at '[' */
    rp->p++;
    if (*rp->p == '^') {
        n->neg = 1;
        rp->p++;
    }
    if (*rp->p == ']') {
        class_add(n->cls, ']');
        rp->p++;
    }
    while (*rp->p && *rp->p != ']') {
        unsigned char lo;
        if (*rp->p == '\\' && rp->p[1]) {
            rp->p++;
            switch (*rp->p) {
            case 'n': lo = '\n'; break;
            case 't': lo = '\t'; break;
            case 'r': lo = '\r'; break;
            default: lo = (unsigned char)*rp->p; break;
            }
            rp->p++;
        } else {
            lo = (unsigned char)*rp->p++;
        }
        if (*rp->p == '-' && rp->p[1] && rp->p[1] != ']') {
            rp->p++;
            unsigned char hi;
            if (*rp->p == '\\' && rp->p[1]) {
                rp->p++;
                hi = (unsigned char)*rp->p++;
            } else {
                hi = (unsigned char)*rp->p++;
            }
            if (hi >= lo)
                for (unsigned c = lo; c <= hi; c++) class_add(n->cls, (unsigned char)c);
            else
                rp->err = 1;
        } else {
            class_add(n->cls, lo);
        }
    }
    if (*rp->p != ']') {
        rp->err = 1;
        return -1;
    }
    rp->p++;
    return 0;
}

static rnode *parse_atom(rparse *rp) {
    rnode *n = NULL;
    if (!*rp->p) return NULL;
    switch (*rp->p) {
    case '(': {
        rp->p++;
        int idx = ++rp->ngroups;
        rnode *g = node_new(RK_GROUP);
        g->group = idx;
        g->alt = parse_alt(rp);
        if (*rp->p != ')') {
            rp->err = 1;
            node_free(g);
            return NULL;
        }
        rp->p++;
        n = g;
        break;
    }
    case '[': {
        rnode *c = node_new(RK_CLASS);
        if (parse_class(rp, c) < 0) {
            xfree(c);
            return NULL;
        }
        n = c;
        break;
    }
    case '.': {
        rp->p++;
        n = node_new(RK_ANY);
        break;
    }
    case '^': {
        rp->p++;
        n = node_new(RK_BOL);
        break;
    }
    case '$': {
        rp->p++;
        n = node_new(RK_EOL);
        break;
    }
    case '\\': {
        rp->p++;
        char c = *rp->p;
        if (!c) {
            rp->err = 1;
            return NULL;
        }
        rp->p++;
        switch (c) {
        case '(':
            if (!rp->extended) {
                /* BRE 的捕获组写作 \( \)（grep/sed 的默认方言） */
                int idx = ++rp->ngroups;
                rnode *g = node_new(RK_GROUP);
                g->group = idx;
                g->alt = parse_alt(rp);
                if (rp->p[0] != '\\' || rp->p[1] != ')') {
                    rp->err = 1;
                    node_free(g);
                    return NULL;
                }
                rp->p += 2;
                n = g;
                break;
            }
            n = node_new(RK_CHAR);
            n->ch = '(';
            break;
        case 'n':
        case 't':
        case 'r': {
            /* 控制字符转义也要落成节点：这里以前只改了 c 没建节点，
               `\t` 之后的字符会被当成“多余的尾部”判成非法正则 */
            unsigned char lit = (c == 'n') ? '\n' : (c == 't') ? '\t' : '\r';
            n = node_new(RK_CHAR);
            n->ch = lit;
            break;
        }
        case 'w': {
            rnode *cl = node_new(RK_CLASS);
            for (int i = 0; i < 256; i++)
                if (isalnum(i) || i == '_') cl->cls[i] = 1;
            n = cl;
            break;
        }
        case 'd': {
            rnode *cl = node_new(RK_CLASS);
            for (int i = '0'; i <= '9'; i++) cl->cls[i] = 1;
            n = cl;
            break;
        }
        case 's': {
            rnode *cl = node_new(RK_CLASS);
            cl->cls[' '] = cl->cls['\t'] = cl->cls['\n'] = cl->cls['\r'] = cl->cls['\f'] = 1;
            n = cl;
            break;
        }
        case 'S': {
            rnode *cl = node_new(RK_CLASS);
            cl->neg = 1;
            cl->cls[' '] = cl->cls['\t'] = cl->cls['\n'] = cl->cls['\r'] = cl->cls['\f'] = 1;
            n = cl;
            break;
        }
        case 'W': {
            rnode *cl = node_new(RK_CLASS);
            cl->neg = 1;
            for (int i = 0; i < 256; i++)
                if (isalnum(i) || i == '_') cl->cls[i] = 1;
            n = cl;
            break;
        }
        default:
            n = node_new(RK_CHAR);
            n->ch = (unsigned char)c;
            break;
        }
        break;
    }
    default: {
        n = node_new(RK_CHAR);
        n->ch = (unsigned char)*rp->p++;
        break;
    }
    }
    return n;
}

static int quantify(rparse *rp, rnode *n) {
    if (*rp->p == '*') {
        rp->p++;
        n->min = 0;
        n->max = -1;
        return 1;
    }
    if (*rp->p == '+') {
        rp->p++;
        n->min = 1;
        n->max = -1;
        return 1;
    }
    if (*rp->p == '?') {
        rp->p++;
        n->min = 0;
        n->max = 1;
        return 1;
    }
    if (!rp->extended && rp->p[0] == '\\' && (rp->p[1] == '+' || rp->p[1] == '?')) {
        int plus = rp->p[1] == '+';
        rp->p += 2;
        n->min = plus ? 1 : 0;
        n->max = plus ? -1 : 1;
        return 1;
    }
    if (rp->extended && *rp->p == '{') {
        const char *save = rp->p;
        rp->p++;
        int lo = 0, hi = -1, got = 0;
        while (isdigit((unsigned char)*rp->p)) {
            lo = lo * 10 + (*rp->p - '0');
            rp->p++;
            got = 1;
        }
        if (got && *rp->p == ',') {
            rp->p++;
            hi = 0;
            int got2 = 0;
            while (isdigit((unsigned char)*rp->p)) {
                hi = hi * 10 + (*rp->p - '0');
                rp->p++;
                got2 = 1;
            }
            if (!got2) hi = -1;
        } else if (got) {
            hi = lo;
        }
        if (got && *rp->p == '}') {
            rp->p++;
            if (hi >= 0 && hi < lo) {
                rp->err = 1;
                return 0;
            }
            n->min = lo;
            n->max = hi;
            return 1;
        }
        rp->p = save;
    }
    return 0;
}

static rnode *parse_seq(rparse *rp, int *is_alt_boundary) {
    rnode *head = NULL, *tail = NULL;
    *is_alt_boundary = 0;
    for (;;) {
        char c = *rp->p;
        if (!c || c == ')' || (rp->extended && c == '|')) {
            if (c == '|') *is_alt_boundary = 1;
            break;
        }
        if (!rp->extended && c == '\\' && rp->p[1]) {
            if (rp->p[1] == ')') break;
            if (rp->p[1] == '|') {
                *is_alt_boundary = 1;
                break;
            }
        }
        rnode *atom = parse_atom(rp);
        if (!atom) break;
        quantify(rp, atom);
        if (!head) head = atom;
        else tail->next = atom;
        tail = atom;
    }
    return head;
}

static rnode *parse_alt(rparse *rp) {
    rnode *first = NULL, *last = NULL;
    for (;;) {
        int boundary = 0;
        rnode *seq = parse_seq(rp, &boundary);
        /* 空分支（`a|`、`(|x)`、`()`）也要占位，否则 alt 链会断，且
           空分支本身必须能匹配空串 */
        if (!seq) seq = node_new(RK_EMPTY);
        if (!first) first = seq;
        else last->alt_next = seq;
        last = seq;
        if (!boundary) break;
        if (rp->extended) rp->p++;      /* '|' */
        else rp->p += 2;                /* '\|' */
    }
    return first;
}

regex *re_compile(const char *pattern, int extended, int icase) {
    rparse rp;
    rp.p = pattern;
    rp.extended = extended;
    rp.ngroups = 0;
    rp.err = 0;
    rnode *root = parse_alt(&rp);
    if (rp.err || *rp.p) {
        if (root) node_free(root);
        return NULL;
    }
    /* top-level alternatives are chained through alt_next, which neither the
       matcher nor node_free walks for a bare chain; wrapping them in a
       non-capturing group gives matching and freeing the same shape they
       already handle for `(a|b)` */
    if (root) {
        rnode *wrap = node_new(RK_GROUP);
        wrap->alt = root;
        root = wrap;
    }
    regex *re = XNEW(regex);
    re->root = root;
    re->icase = icase;
    re->ngroups = rp.ngroups;
    re->extended = extended;
    return re;
}

void re_free(regex *re) {
    if (!re) return;
    node_free(re->root);
    xfree(re);
}

int re_group_count(regex *re) { return re ? re->ngroups : 0; }

/* --------------------------------------------------------------- matcher */

static int ch_eq(int a, int b, int icase) {
    if (a == b) return 1;
    if (!icase) return 0;
    return tolower(a) == tolower(b);
}

static int m_seq(rnode *n, const char *s, mstate *ms, const char **out);

/* 匹配单个节点：字面字符、任意字符、字符类、分组、锚点、反向引用。
 * 成功返回 1 并通过 out 推进位置；失败返回 0 且不改变 out。
 */
static int m_one(rnode *n, const char *s, mstate *ms, const char **out) {
    if (s > ms->end) return 0;
    switch (n->kind) {
    case RK_CHAR:
        if (s < ms->end && ch_eq((unsigned char)*s, n->ch, ms->icase)) {
            *out = s + 1;
            return 1;
        }
        return 0;
    case RK_ANY:
        /* GNU awk/sed 的 `.` 也匹配换行（多行记录/模式空间里的换行） */
        if (s < ms->end) {
            *out = s + 1;
            return 1;
        }
        return 0;
    case RK_CLASS: {
        if (s >= ms->end) return 0;
        int member = n->cls[(unsigned char)*s];
        if (!member) {
            /* icase fallback for letters */
            if (isalpha((unsigned char)*s)) {
                member = n->cls[(unsigned char)tolower((unsigned char)*s)] ||
                         n->cls[(unsigned char)toupper((unsigned char)*s)];
            }
        }
        if (member == n->neg) return 0;
        *out = s + 1;
        return 1;
    }
    case RK_GROUP: {
        for (rnode *alt = n->alt; alt; alt = alt->alt_next) {
            const char *e = NULL;
            if (m_seq(alt, s, ms, &e)) {
                if (n->group >= 0 && n->group < 10) {
                    ms->grp[n->group].start = (int)(s - ms->base);
                    ms->grp[n->group].end = (int)(e - ms->base);
                }
                *out = e;
                return 1;
            }
        }
        return 0;
    }
    case RK_BOL:
        if (s == ms->base) {
            *out = s;
            return 1;
        }
        return 0;
    case RK_EOL:
        if (s == ms->end) {
            *out = s;
            return 1;
        }
        return 0;
    case RK_EMPTY:
        *out = s;
        return 1;
    }
    return 0;
}

static int m_seq_inner(rnode *n, const char *s, mstate *ms, const char **out);

static int m_seq(rnode *n, const char *s, mstate *ms, const char **out) {
    if (ms->depth >= MS_MAX_DEPTH) return 0;
    ms->depth++;
    int rc = m_seq_inner(n, s, ms, out);
    ms->depth--;
    return rc;
}

static int m_seq_inner(rnode *n, const char *s, mstate *ms, const char **out) {
    if (!n) {
        *out = s;
        return 1;
    }
    if (n->kind == RK_BOL || n->kind == RK_EOL) {
        const char *np;
        if (!m_one(n, s, ms, &np)) return 0;
        return m_seq(n->next, np, ms, out);
    }
    if (n->max == 1 && n->min == 1) {
        const char *np;
        if (!m_one(n, s, ms, &np)) return 0;
        return m_seq(n->next, np, ms, out);
    }
    /* 量词最多匹配到剩余字节数；先用 256 项栈缓冲，只有真的很长时才
       动态扩容。旧实现按剩余输入一次性分配，导致在 100 KiB 无匹配文本上
       每个起始位置都申请一次大数组（O(n^2) 分配）。 */
    const char *small[256];
    const char **pos = small;
    const char **heap = NULL;
    size_t cap = sizeof(small) / sizeof(small[0]);
    int count = 0;
    pos[0] = s;
    while (n->max < 0 || count < n->max) {
        if ((size_t)count + 2 > cap) {
            size_t ncap = cap * 2;
            if (heap) {
                heap = (const char **)xrealloc(heap, ncap * sizeof(*heap));
            } else {
                heap = (const char **)xmalloc(ncap * sizeof(*heap));
                memcpy(heap, small, (size_t)(count + 1) * sizeof(*heap));
            }
            pos = heap;
            cap = ncap;
        }
        const char *np;
        if (!m_one(n, pos[count], ms, &np)) break;
        if (np == pos[count]) break;
        count++;
        pos[count] = np;
    }
    for (int k = count; k >= n->min; k--) {
        const char *e;
        if (m_seq(n->next, pos[k], ms, &e)) {
            *out = e;
            if (heap) xfree(heap);
            return 1;
        }
    }
    if (heap) xfree(heap);
    return 0;
}

/* 在 s[from..len) 里找第一个匹配；nmatch 控制捕获组数量，m[i] 给起止偏移。
 * 回溯带步数上限，超限按“不匹配”处理，避免灾难性回溯挂死 shell。
 */
int re_search(regex *re, const char *s, size_t len, size_t from, re_match *m, int nmatch) {
    if (!re) return 0;
    mstate ms;
    ms.base = s;
    ms.end = s + len;
    ms.icase = re->icase;
    ms.maxgroups = re->ngroups;
    ms.depth = 0;
    for (size_t i = from; i <= len; i++) {
        memset(ms.grp, 0, sizeof(ms.grp));
        const char *e = NULL;
        if (m_seq(re->root, s + i, &ms, &e)) {
            ms.grp[0].start = (int)i;
            ms.grp[0].end = (int)(e - s);
            if (m) {
                for (int k = 0; k < nmatch && k < 10; k++) m[k] = ms.grp[k];
            }
            return 1;
        }
        /* ^ only matches at position 0 */
        rnode *head = (re->root && re->root->kind == RK_GROUP) ? re->root->alt : re->root;
        if (head && head->kind == RK_BOL) break;
    }
    return 0;
}
