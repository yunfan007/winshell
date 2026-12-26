/* ============================================================================
 * proc2.c — 环境、查找与超时类 applet
 *
 * 包含：env、expr、find、lookup、nice、printenv、shuf、timeout、whereis、which。
 *
 * 注意点
 *   - find 用递归下降解析表达式树，支持 -a/-o/!/括号、-exec ... \; 与 +；
 *     遍历不跟随重解析点，深度有上限；
 *   - expr 的正则匹配复用内置引擎，substr/index/match 的偏移按 1 起算；
 *   - timeout 用作业线程 + 等待超时实现，超时后协作取消，必要时强杀；
 *   - which/whereis 只查 PATH 与常见目录，不读注册表里的 App Paths。
 * ==========================================================================*/
#include "shell.h"
#include "regex.h"
#include <ctype.h>
#include <time.h>

/* ------------------------------------------------------------------- find */

static int fnmatch_simple(const char *pat, const char *s, int icase) {
    while (*pat) {
        if (*pat == '*') {
            while (*pat == '*') pat++;
            if (!*pat) return 1;
            for (const char *p = s; ; p++) {
                if (fnmatch_simple(pat, p, icase)) return 1;
                if (!*p) return 0;
            }
        }
        if (!*s) return 0;
        if (*pat == '?') {
            pat++;
            s++;
            continue;
        }
        if (*pat == '[') {
            const char *q = pat + 1;
            int neg = 0, hit = 0;
            if (*q == '!' || *q == '^') {
                neg = 1;
                q++;
            }
            while (*q && *q != ']') {
                char lo = *q++;
                char hi = lo;
                if (*q == '-' && q[1] && q[1] != ']') {
                    q++;
                    hi = *q++;
                }
                char c = *s;
                if (icase) {
                    lo = (char)tolower((unsigned char)lo);
                    hi = (char)tolower((unsigned char)hi);
                    c = (char)tolower((unsigned char)c);
                }
                if (c >= lo && c <= hi) hit = 1;
            }
            if (*q == ']') q++;
            if (hit == neg) return 0;
            pat = q;
            s++;
            continue;
        }
        if (*pat == '\\' && pat[1]) pat++;
        {
            char a = *pat, b = *s;
            if (icase) {
                a = (char)tolower((unsigned char)a);
                b = (char)tolower((unsigned char)b);
            }
            if (a != b) return 0;
        }
        pat++;
        s++;
    }
    return *s == 0;
}

/* find 的表达式树：GNU find 的谓词之间是隐式 AND，-a/-o/! 和括号改变优先级 */
typedef struct fentry {
    const char *name;
    const char *full;
    const char *root;
    int is_dir;
    long long size;
    unsigned long long mtime; /* 100ns 单位 */
    int depth;
    int is_link;
} fentry;

enum { FN_AND = 1, FN_OR, FN_NOT, FN_PRED };
enum {
    FP_NAME, FP_INAME, FP_PATH, FP_TYPE, FP_EMPTY, FP_SIZE, FP_NEWER, FP_MTIME, FP_EXEC,
    FP_PRUNE, FP_PRINTF, FP_REGEX, FP_PRINT, FP_QUIT
};

typedef struct fnode {
    int kind;
    int pred;
    const char *arg;
    int type;
    long long size_ref;
    int size_op; /* '=' '>' '<' */
    long long mtime_days;
    int mtime_op; /* '=' '>' '<'：对应 -mtime n / +n / -n */
    unsigned long long newer_ft;
    struct fnode *left, *right;
    strvec *args; /* -exec 的命令模板，{} 为占位符 */
    int plus;     /* -exec ... + ：攒够一批再跑一次 */
} fnode;

typedef struct {
    fnode *expr;
    int maxdepth, mindepth;
    int zero, del, no_print, err;
    int depth_first, pruned, emit_output, quit;
    const char *root_path;
    strvec batch; /* -exec ... + 攒下来的路径 */
    int batching;
} findopts;

/* Win32 错误码到 GNU find 常见措辞的映射，避免把 "No error" 打给用户 */
static const char *find_err_text(DWORD e) {
    switch (e) {
    case ERROR_FILE_NOT_FOUND:
    case ERROR_PATH_NOT_FOUND: return "No such file or directory";
    case ERROR_ACCESS_DENIED: return "Permission denied";
    case ERROR_DIR_NOT_EMPTY: return "Directory not empty";
    case ERROR_SHARING_VIOLATION: return "Text file busy";
    default: return "Input/output error";
    }
}

static int dir_is_empty(const char *path) {
    diriter it;
    if (dir_open(&it, path) != 0) return 0;
    int empty = 1;
    direntry e;
    while (dir_next(&it, &e) > 0) {
        int dot = strcmp(e.name, ".") == 0 || strcmp(e.name, "..") == 0;
        xfree(e.name);
        if (!dot) {
            empty = 0;
            break;
        }
    }
    dir_close(&it);
    return empty;
}

static fnode *fnode_new(int kind) {
    fnode *n = (fnode *)xmalloc(sizeof *n);
    memset(n, 0, sizeof *n);
    n->kind = kind;
    return n;
}

static void fnode_free(fnode *n) {
    if (!n) return;
    fnode_free(n->left);
    fnode_free(n->right);
    if (n->args) {
        sv_free(n->args);
        xfree(n->args);
    }
    xfree(n);
}

static void find_quote(strbuf *b, const char *s) {
    sb_addc(b, '\'');
    for (const char *p = s; *p; p++) {
        if (*p == '\'') sb_adds(b, "'\\''");
        else sb_addc(b, *p);
    }
    sb_addc(b, '\'');
}

/* 把模板里的 {} 换成 path；单词里没有 {} 时由调用方追加路径 */
static void find_expand_word(strbuf *line, const char *word, const char *path) {
    const char *hit = strstr(word, "{}");
    if (!hit) {
        find_quote(line, word);
        return;
    }
    sb_addc(line, '\'');
    for (const char *p = word; *p;) {
        const char *h = strstr(p, "{}");
        if (!h) {
            for (; *p; p++) {
                if (*p == '\'') sb_adds(line, "'\\''");
                else sb_addc(line, *p);
            }
            break;
        }
        for (; p < h; p++) {
            if (*p == '\'') sb_adds(line, "'\\''");
            else sb_addc(line, *p);
        }
        for (const char *q = path; *q; q++) {
            if (*q == '\'') sb_adds(line, "'\\''");
            else sb_addc(line, *q);
        }
        p = h + 2;
    }
    sb_addc(line, '\'');
}

/* 跑一条 -exec 命令；返回命令退出状态是否为 0 */
static int find_run_one(const fnode *n, const char *path) {
    strbuf line;
    sb_init(&line);
    int used = 0;
    for (size_t i = 0; i < n->args->count; i++) {
        if (i) sb_addc(&line, ' ');
        find_expand_word(&line, n->args->items[i], path);
        if (strstr(n->args->items[i], "{}")) used = 1;
    }
    if (!used) {
        sb_addc(&line, ' ');
        find_quote(&line, path);
    }
    int st = g_shell ? shell_eval_string(g_shell, sb_cstr(&line)) : 127;
    sb_free(&line);
    return st == 0;
}

static const fnode *find_exec_node(const fnode *n) {
    if (!n) return NULL;
    if (n->kind == FN_PRED && n->pred == FP_EXEC) return n;
    const fnode *hit = find_exec_node(n->left);
    return hit ? hit : find_exec_node(n->right);
}

/* -exec ... + ：把所有命中路径作为参数拼成一条命令跑一次。
   每个含 {} 的参数按批次中的每个路径各展开成一个独立单词；不含 {} 的参数
   原样出现一次，全部参数都不含 {} 时把批次路径追加在末尾。 */
static void find_flush_batch(findopts *o) {
    if (!o->batching || o->batch.count == 0) return;
    const fnode *n = find_exec_node(o->expr);
    if (!n || !n->args) return;
    strbuf line;
    sb_init(&line);
    int used = 0, emitted = 0;
    for (size_t i = 0; i < n->args->count; i++) {
        const char *w = n->args->items[i];
        if (strstr(w, "{}")) {
            used = 1;
            for (size_t k = 0; k < o->batch.count; k++) {
                if (emitted++) sb_addc(&line, ' ');
                find_expand_word(&line, w, o->batch.items[k]);
            }
        } else {
            if (emitted++) sb_addc(&line, ' ');
            find_quote(&line, w);
        }
    }
    if (!used) {
        for (size_t k = 0; k < o->batch.count; k++) {
            if (emitted++) sb_addc(&line, ' ');
            find_quote(&line, o->batch.items[k]);
        }
    }
    if (g_shell) shell_eval_string(g_shell, sb_cstr(&line));
    sb_free(&line);
    sv_clear(&o->batch);
    o->batching = 0;
}

static void find_printf_emit(const char *fmt, const fentry *e) {
    for (const char *p = fmt; *p; p++) {
        if (*p == '\\' && p[1]) {
            p++;
            switch (*p) {
            case 'n': out("\n"); break;
            case 't': out("\t"); break;
            case 'r': out("\r"); break;
            case '0': out("\0"); break;
            default: outf("%c", *p); break;
            }
            continue;
        }
        if (*p != '%' || !p[1]) {
            outf("%c", *p);
            continue;
        }
        p++;
        switch (*p) {
        case 'f': out(e->name ? e->name : e->full); break;
        case 'p': out(e->full); break;
        case 'P': {
            const char *rel = e->full;
            const char *root = e->root ? e->root : "";
            size_t rl = strlen(root);
            if (rl && strncmp(rel, root, rl) == 0) {
                rel += rl;
                if (*rel == '/') rel++;
            }
            out(rel);
            break;
        }
        case 's': outf("%lld", e->size); break;
        case 'd': outf("%d", e->depth); break;
        case 'y':
            out(e->is_link ? "l" : (e->is_dir ? "d" : "f"));
            break;
        case 'h': {
            const char *slash = strrchr(e->full, '/');
            if (!slash) out(".");
            else if (slash == e->full) out("/");
            else outn(e->full, (size_t)(slash - e->full));
            break;
        }
        case '%': out("%"); break;
        default: outf("%%%c", *p); break;
        }
    }
}

static int fnode_eval(const fnode *n, const fentry *e, findopts *o) {    if (!n) return 1;
    switch (n->kind) {
    case FN_AND: return fnode_eval(n->left, e, o) && fnode_eval(n->right, e, o);
    case FN_OR: return fnode_eval(n->left, e, o) || fnode_eval(n->right, e, o);
    case FN_NOT: return !fnode_eval(n->left, e, o);
    default: break;
    }
    switch (n->pred) {
    case FP_NAME: return fnmatch_simple(n->arg, e->name, 0);
    case FP_INAME: return fnmatch_simple(n->arg, e->name, 1);
    case FP_PATH: return fnmatch_simple(n->arg, e->full, 0);
    case FP_TYPE:
        if (n->type == 'f') return !e->is_dir;
        if (n->type == 'd') return e->is_dir;
        if (n->type == 'l') return 0;
        return 0;
    case FP_EMPTY: return e->is_dir ? dir_is_empty(e->full) : (e->size == 0);
    case FP_SIZE:
        if (n->size_op == '>') return e->size > n->size_ref;
        if (n->size_op == '<') return e->size < n->size_ref;
        return e->size == n->size_ref;
    case FP_NEWER: return e->mtime > n->newer_ft;
    case FP_MTIME: {
        FILETIME now;
        GetSystemTimeAsFileTime(&now);
        unsigned long long nowft = ((unsigned long long)now.dwHighDateTime << 32) | now.dwLowDateTime;
        /* FILETIME 是 100ns；天数向下取整，与 GNU find 的“完整 24 小时”一致 */
        long long age = (long long)((nowft > e->mtime ? nowft - e->mtime : 0) / 864000000000ULL);
        if (n->mtime_op == '>') return age > n->mtime_days;
        if (n->mtime_op == '<') return age < n->mtime_days;
        return age == n->mtime_days;
    }
    case FP_EXEC:
        if (n->plus) {
            sv_push(&o->batch, e->full);
            o->batching = 1;
            return 1;
        }
        return find_run_one(n, e->full);
    case FP_PRUNE:
        o->pruned = 1;
        return 1;
    case FP_PRINTF:
        find_printf_emit(n->arg, e);
        return 1;
    case FP_PRINT:
        if (n->type == 1) o->zero = 1;
        o->emit_output = 1;
        return 1;
    case FP_QUIT:
        o->quit = 1;
        return 1;
    case FP_REGEX: {
        regex *re = re_compile(n->arg, 0, 0);
        if (!re) return 0;
        re_match m[2];
        size_t len = strlen(e->full);
        int ok = re_search(re, e->full, len, 0, m, 2);
        int whole = ok && m[0].start == 0 && (size_t)m[0].end == len;
        re_free(re);
        return whole;
    }
    default: return 0;
    }
}

typedef struct {
    char **tok;
    int ntok;
    int pos;
    int err;
    int action; /* 表达式里已有 -exec/-printf 等动作，不再默认 -print */
} fparse;


static int f_is_primary_start(const char *t) {
    return strcmp(t, "(") == 0 || strcmp(t, "!") == 0 || strcmp(t, "-not") == 0 ||
           strcmp(t, "-name") == 0 || strcmp(t, "-iname") == 0 || strcmp(t, "-path") == 0 ||
           strcmp(t, "-type") == 0 || strcmp(t, "-empty") == 0 || strcmp(t, "-size") == 0 ||
           strcmp(t, "-newer") == 0 || strcmp(t, "-mtime") == 0 || strcmp(t, "-exec") == 0 ||
           strcmp(t, "-execdir") == 0 || strcmp(t, "-prune") == 0 ||
           strcmp(t, "-printf") == 0 || strcmp(t, "-regex") == 0 || strcmp(t, "-iregex") == 0 ||
           strcmp(t, "-print") == 0 || strcmp(t, "-print0") == 0 || strcmp(t, "-quit") == 0;
}

static fnode *fparse_or(fparse *c);

static fnode *fparse_primary(fparse *c) {
    if (c->pos >= c->ntok) {
        c->err = 1;
        return NULL;
    }
    const char *t = c->tok[c->pos];
    if (strcmp(t, "(") == 0) {
        c->pos++;
        fnode *n = fparse_or(c);
        if (c->pos >= c->ntok || strcmp(c->tok[c->pos], ")") != 0) {
            c->err = 1;
            fnode_free(n);
            return NULL;
        }
        c->pos++;
        return n;
    }
    if (strcmp(t, "!") == 0 || strcmp(t, "-not") == 0) {
        c->pos++;
        fnode *n = fnode_new(FN_NOT);
        n->left = fparse_primary(c);
        if (!n->left) {
            fnode_free(n);
            return NULL;
        }
        return n;
    }
    fnode *n = fnode_new(FN_PRED);
    if (strcmp(t, "-prune") == 0) {
        n->pred = FP_PRUNE;
        c->pos++;
        return n;
    }
    if (strcmp(t, "-quit") == 0) {
        n->pred = FP_QUIT;
        c->pos++;
        return n;
    }
    if (strcmp(t, "-print") == 0 || strcmp(t, "-print0") == 0) {
        n->pred = FP_PRINT;
        n->type = (t[6] == '0') ? 1 : 0;
        c->pos++;
        c->action = 1;
        return n;
    }
    if (strcmp(t, "-printf") == 0) {
        if (c->pos + 1 >= c->ntok) {
            c->err = 1;
            fnode_free(n);
            return NULL;
        }
        n->pred = FP_PRINTF;
        n->arg = c->tok[c->pos + 1];
        c->pos += 2;
        c->action = 1;
        return n;
    }
    if (strcmp(t, "-regex") == 0 || strcmp(t, "-iregex") == 0) {
        if (c->pos + 1 >= c->ntok) {
            c->err = 1;
            fnode_free(n);
            return NULL;
        }
        n->pred = FP_REGEX;
        n->arg = c->tok[c->pos + 1];
        c->pos += 2;
        return n;
    }
    if (strcmp(t, "-name") == 0 || strcmp(t, "-iname") == 0 || strcmp(t, "-path") == 0) {
        n->pred = (t[1] == 'n') ? FP_NAME : (t[1] == 'i') ? FP_INAME : FP_PATH;
        if (c->pos + 1 >= c->ntok) {
            c->err = 1;
            fnode_free(n);
            return NULL;
        }
        n->arg = c->tok[c->pos + 1];
        c->pos += 2;
        return n;
    }
    if (strcmp(t, "-type") == 0) {
        n->pred = FP_TYPE;
        if (c->pos + 1 >= c->ntok) {
            c->err = 1;
            fnode_free(n);
            return NULL;
        }
        n->type = c->tok[c->pos + 1][0];
        c->pos += 2;
        return n;
    }
    if (strcmp(t, "-exec") == 0 || strcmp(t, "-execdir") == 0) {
        n->pred = FP_EXEC;
        c->action = 1;
        n->args = (strvec *)xmalloc(sizeof *n->args);
        sv_init(n->args);
        int i = c->pos + 1;
        int closed = 0;
        for (; i < c->ntok; i++) {
            if (strcmp(c->tok[i], ";") == 0) {
                closed = 1;
                i++;
                break;
            }
            if (strcmp(c->tok[i], "+") == 0 && i == c->ntok - 1) {
                n->plus = 1;
                closed = 1;
                i++;
                break;
            }
            sv_push(n->args, c->tok[i]);
        }
        if (!closed || n->args->count == 0) {
            errf("find: missing argument to `%s'\n", t);
            c->err = 1;
            fnode_free(n);
            return NULL;
        }
        c->pos = i;
        return n;
    }
    if (strcmp(t, "-empty") == 0) {
        n->pred = FP_EMPTY;
        c->pos++;
        return n;
    }
    if (strcmp(t, "-size") == 0) {
        n->pred = FP_SIZE;
        if (c->pos + 1 >= c->ntok) {
            c->err = 1;
            fnode_free(n);
            return NULL;
        }
        const char *v = c->tok[c->pos + 1];
        n->size_op = '=';
        if (*v == '+') {
            n->size_op = '>';
            v++;
        } else if (*v == '-') {
            n->size_op = '<';
            v++;
        }
        n->size_ref = atoll(v);
        c->pos += 2;
        return n;
    }
    if (strcmp(t, "-mtime") == 0) {
        n->pred = FP_MTIME;
        if (c->pos + 1 >= c->ntok) {
            c->err = 1;
            fnode_free(n);
            return NULL;
        }
        const char *v = c->tok[c->pos + 1];
        n->mtime_op = '=';
        if (*v == '+') { n->mtime_op = '>'; v++; }
        else if (*v == '-') { n->mtime_op = '<'; v++; }
        n->mtime_days = atoll(v);
        c->pos += 2;
        return n;
    }
    if (strcmp(t, "-newer") == 0) {
        n->pred = FP_NEWER;
        if (c->pos + 1 >= c->ntok) {
            c->err = 1;
            fnode_free(n);
            return NULL;
        }
        direntry info;
        if (ws_entry_info(c->tok[c->pos + 1], &info) != 0) {
            errf("find: '%s': No such file or directory\n", c->tok[c->pos + 1]);
            c->err = 1;
            fnode_free(n);
            return NULL;
        }
        memcpy(&n->newer_ft, &info.mtime, sizeof(FILETIME));
        c->pos += 2;
        return n;
    }
    errf("find: unknown predicate `%s'\n", t);
    c->err = 1;
    fnode_free(n);
    return NULL;
}

static fnode *fparse_and(fparse *c) {
    fnode *left = fparse_primary(c);
    if (!left) return NULL;
    for (;;) {
        if (c->pos < c->ntok && (strcmp(c->tok[c->pos], "-a") == 0 ||
                                 strcmp(c->tok[c->pos], "-and") == 0 ||
                                 strcmp(c->tok[c->pos], ",") == 0))
            c->pos++;
        else if (!(c->pos < c->ntok && f_is_primary_start(c->tok[c->pos])))
            break;
        fnode *right = fparse_primary(c);
        fnode *n = fnode_new(FN_AND);
        n->left = left;
        n->right = right;
        if (!right) {
            c->err = 1;
            return n;
        }
        left = n;
    }
    return left;
}

static fnode *fparse_or(fparse *c) {
    fnode *left = fparse_and(c);
    if (!left) return NULL;
    while (c->pos < c->ntok &&
           (strcmp(c->tok[c->pos], "-o") == 0 || strcmp(c->tok[c->pos], "-or") == 0)) {
        c->pos++;
        fnode *right = fparse_and(c);
        fnode *n = fnode_new(FN_OR);
        n->left = left;
        n->right = right;
        if (!right) {
            c->err = 1;
            return n;
        }
        left = n;
    }
    return left;
}

static void find_emit(const char *full, findopts *o, int *found) {
    out(full);
    if (o->zero) io_write(ws_io, 0, "\0", 1);
    else out("\n");
    (*found)++;
}

static int find_entry_ok(const findopts *o, const fentry *e) {
    if (e->depth < o->mindepth) return 0;
    return fnode_eval(o->expr, e, (findopts *)o);
}
static void find_walk(const char *dirpath, int depth, findopts *o, int *found) {
    if (o->maxdepth >= 0 && depth > o->maxdepth) return;
    diriter it;
    if (dir_open(&it, dirpath) != 0) {
        errf("find: '%s': %s\n", dirpath, ws_strerror());
        o->err = 1;
        return;
    }
    direntry e;
    while (dir_next(&it, &e) > 0) {
        if (strcmp(e.name, ".") == 0 || strcmp(e.name, "..") == 0) {
            xfree(e.name);
            continue;
        }
        char *full = path_join(dirpath, e.name);
        int edepth = depth + 1;
        if (o->maxdepth >= 0 && edepth > o->maxdepth) {
            xfree(full);
            xfree(e.name);
            continue;
        }
        fentry fe;
        fe.name = e.name;
        fe.full = full;
        fe.root = o->root_path;
        fe.is_dir = e.is_dir;
        fe.size = (long long)e.size;
        memcpy(&fe.mtime, &e.mtime, sizeof(FILETIME));
        fe.depth = edepth;
        fe.is_link = e.is_link;
        o->pruned = 0;
        o->emit_output = 0;
        int hit = find_entry_ok(o, &fe);
        int pruned = o->pruned;
        int did_emit = o->emit_output;
        if (o->depth_first && e.is_dir && !e.is_link) {
            /* -depth：先递归处理子项，再输出/删除目录本身 */
            if (!pruned) find_walk(full, edepth, o, found);
            if (hit && !o->del && (did_emit || !o->no_print)) find_emit(full, o, found);
            if (hit && o->del) {
                wchar_t *w = path_to_win(full);
                if (!RemoveDirectoryW(w)) {
                    errf("find: cannot delete '%s': %s\n", full, find_err_text(GetLastError()));
                    o->err = 1;
                }
                xfree(w);
            }
            xfree(full);
            xfree(e.name);
            continue;
        }
        if (hit && o->del) {
            /* 目录要后序删除：先递归，空了再 RemoveDirectory */
            if (!e.is_dir) {
                wchar_t *w = path_to_win(full);
                if (!DeleteFileW(w)) {
                    errf("find: cannot delete '%s': %s\n", full, find_err_text(GetLastError()));
                    o->err = 1;
                }
                xfree(w);
            }
        } else if (hit && (did_emit || !o->no_print)) {
            find_emit(full, o, found);
        }
        if (e.is_dir && !e.is_link && !pruned) find_walk(full, edepth, o, found);
        if (hit && o->del && e.is_dir) {
            wchar_t *w = path_to_win(full);
            if (!RemoveDirectoryW(w)) {
                errf("find: cannot delete '%s': %s\n", full, find_err_text(GetLastError()));
                o->err = 1;
            }
            xfree(w);
        }
        xfree(full);
        xfree(e.name);
        if (o->quit) break;
    }
    dir_close(&it);
}

/* find — 遍历目录树并按表达式筛选。
 * 用法：find 路径... [表达式]
 * 要点：支持 -name -type -size -mtime -exec；不跟随重解析点。
 */
int applet_find(int argc, char **argv) {
    strvec roots;
    sv_init(&roots);
    findopts o;
    memset(&o, 0, sizeof(o));
    o.maxdepth = -1;
    o.mindepth = 0;
    sv_init(&o.batch);
    int i = 1;
    for (; i < argc; i++) {
        if (argv[i][0] == '-' && argv[i][1]) break;
        if (strcmp(argv[i], "(") == 0 || strcmp(argv[i], "!") == 0) break;
        sv_push(&roots, argv[i]);
    }
    /* 选项可以出现在表达式里的任何位置，先摘出来再解析谓词 */
    strvec toks;
    sv_init(&toks);
    int explicit_print = 0;
    (void)explicit_print;
    for (; i < argc; i++) {
        const char *a = argv[i];
        if (strcmp(a, "-maxdepth") == 0 && i + 1 < argc) {
            o.maxdepth = atoi(argv[++i]);
            continue;
        }
        if (strcmp(a, "-mindepth") == 0 && i + 1 < argc) {
            o.mindepth = atoi(argv[++i]);
            continue;
        }
        if (strcmp(a, "-delete") == 0) {
            o.del = 1;
            continue;
        }
        if (strcmp(a, "-depth") == 0) { o.depth_first = 1; continue; }
        if (strcmp(a, "--") == 0) continue;
        sv_push(&toks, a); /* 谓词的参数也在这里，交给表达式解析器判断 */
    }
    fparse c;
    memset(&c, 0, sizeof c);
    c.tok = toks.items;
    c.ntok = (int)toks.count;
    if (c.ntok) o.expr = fparse_or(&c);
    /* -delete 隐含 -depth 且默认不打印；只有显式 -print/-print0 才输出 */
    if (o.del) o.depth_first = 1;
    o.no_print = find_exec_node(o.expr) != NULL || c.action || (o.del && !explicit_print);
    if (c.err || (c.ntok && c.pos != c.ntok)) {
        if (!c.err) errf("find: paths must precede expression\n");
        fnode_free(o.expr);
        sv_free(&o.batch);
        sv_free(&roots);
        sv_free(&toks);
        return 1;
    }
    if (roots.count == 0) sv_push(&roots, ".");
    int found = 0;
    for (size_t k = 0; k < roots.count; k++) {
        const char *root = roots.items[k];
        if (!ws_file_exists(root) && !ws_is_dir(root)) {
            errf("find: '%s': No such file or directory\n", root);
            o.err = 1;
            continue;
        }
        wchar_t *wroot = path_to_win(root);
        DWORD root_attrs = wroot ? GetFileAttributesW(wroot) : INVALID_FILE_ATTRIBUTES;
        xfree(wroot);
        /* 命令行给的目录联接也只当普通条目：不跟进去，避免 junction 环。 */
        int is_dir = ws_is_dir(root) &&
                     !(root_attrs != INVALID_FILE_ATTRIBUTES &&
                       (root_attrs & FILE_ATTRIBUTE_REPARSE_POINT));
        char *base = path_basename(root);
        fentry fe;
        fe.name = base;
        fe.full = root;
        fe.root = root;
        fe.is_dir = is_dir;
        fe.size = (long long)ws_file_size(root);
        fe.mtime = 0;
        fe.depth = 0;
        fe.is_link = root_attrs != INVALID_FILE_ATTRIBUTES &&
                     (root_attrs & FILE_ATTRIBUTE_REPARSE_POINT);
        direntry info;
        if (ws_entry_info(root, &info) == 0)
            memcpy(&fe.mtime, &info.mtime, sizeof(FILETIME));
        int root_hit = 0, root_pruned = 0, root_did_emit = 0;
        if (!(o.depth_first && is_dir)) {
            o.pruned = 0;
            o.emit_output = 0;
            root_hit = find_entry_ok(&o, &fe);
            root_pruned = o.pruned;
            root_did_emit = o.emit_output;
            if (root_hit && !o.del && (root_did_emit || !o.no_print)) find_emit(root, &o, &found);
        }
        xfree(base);
        o.root_path = root;
        if (is_dir && !root_pruned) find_walk(root, 0, &o, &found);
        if (o.depth_first && is_dir) {
            o.pruned = 0;
            o.emit_output = 0;
            root_hit = find_entry_ok(&o, &fe);
            root_did_emit = o.emit_output;
            if (root_hit && !o.del && (root_did_emit || !o.no_print)) find_emit(root, &o, &found);
        }
        /* -delete 要连命令行给出的根目录/根文件一起删：目录必须等子树清空后再删 */
        if (root_hit && o.del) {
            wchar_t *w = path_to_win(root);
            int ok = is_dir ? RemoveDirectoryW(w) : DeleteFileW(w);
            if (!ok) {
                errf("find: cannot delete '%s': %s\n", root, find_err_text(GetLastError()));
                o.err = 1;
            }
            xfree(w);
        }
        if (o.quit) break;
    }
    find_flush_batch(&o);
    fnode_free(o.expr);
    sv_free(&o.batch);
    sv_free(&roots);
    sv_free(&toks);
    (void)found;
    return o.err ? 1 : 0;
}

/* ------------------------------------------------------------------- expr */

/* expr values are either integers or strings, and a comparison must know
   which: comparing two strings by pointer (as a plain long long would) makes
   `expr a = a` print 0 */
typedef struct {
    long long num;
    const char *str; /* non-NULL: the value is a string */
} exval;

typedef struct {
    int argc;
    char **argv;
    int pos;
    int error;
    strvec owned; /* substrings produced by substr / `:`; freed when expr ends */
} exprst;

static exval exv_num(long long n) {
    exval v;
    v.num = n;
    v.str = NULL;
    return v;
}

static exval exv_str(const char *s) {
    exval v;
    v.num = 0;
    v.str = s;
    return v;
}

static int exv_truth(const exval *v) {
    if (v->str) return v->str[0] != 0;
    return v->num != 0;
}

static long long exv_int(const exval *v) { return v->str ? atoll(v->str) : v->num; }

static const char *ex_next(exprst *e) {
    if (e->pos >= e->argc) return NULL;
    return e->argv[e->pos++];
}

static const char *ex_peek(exprst *e) {
    if (e->pos >= e->argc) return NULL;
    return e->argv[e->pos];
}

static int is_number(const char *s) {
    if (!s || !*s) return 0;
    const char *p = s;
    if (*p == '-' || *p == '+') p++;
    if (!isdigit((unsigned char)*p)) return 0;
    while (isdigit((unsigned char)*p)) p++;
    return *p == 0;
}

static exval ex_or(exprst *e);
static exval ex_do_match(exprst *e, exval v, exval r);

static exval ex_primary(exprst *e) {
    const char *t = ex_peek(e);
    if (!t) {
        e->error = 2;
        return exv_num(0);
    }
    if (strcmp(t, "(") == 0) {
        ex_next(e);
        exval v = ex_or(e);
        const char *close = ex_next(e);
        if (!close || strcmp(close, ")") != 0) e->error = 2;
        return v;
    }
    if (strcmp(t, "match") == 0) {
        ex_next(e);
        exval s = ex_primary(e);
        exval pat = ex_primary(e);
        return ex_do_match(e, s, pat);
    }
    if (strcmp(t, "length") == 0) {
        ex_next(e);
        const char *a = ex_next(e);
        return exv_num(a ? (long long)strlen(a) : 0);
    }
    if (strcmp(t, "quote") == 0) {
        ex_next(e);
        const char *a = ex_next(e);
        if (is_number(a)) return exv_num(atoll(a));
        e->error = 3;
        return exv_num(0);
    }
    if (strcmp(t, "substr") == 0) {
        ex_next(e);
        const char *s = ex_next(e);
        const char *p = ex_next(e);
        const char *l = ex_next(e);
        long long pos = p ? atoll(p) : 0;
        long long len = l ? atoll(l) : 0;
        if (!s) return exv_str("");
        long long slen = (long long)strlen(s);
        if (pos < 1) pos = 1;
        if (len < 1 || pos > slen) {
            /* GNU：越界/非正长度返回空串而不是错误或 0 */
            return exv_str("");
        }
        if (pos - 1 + len > slen) len = slen - (pos - 1);
        /* heap per call, not a static rotation: two pipeline stages can run
           expr at the same time in one process, and a static buffer would be a
           data race as well as a truncation at 4095 bytes */
        char *buf = xstrndup(s + pos - 1, (size_t)len);
        sv_push_own(&e->owned, buf);
        return exv_str(buf);
    }
    if (strcmp(t, "index") == 0) {
        ex_next(e);
        const char *s = ex_next(e);
        const char *chars = ex_next(e);
        if (!s || !chars) return exv_num(0);
        for (long long k = 0; s[k]; k++)
            if (strchr(chars, s[k])) return exv_num(k + 1);
        return exv_num(0);
    }
    ex_next(e);
    if (is_number(t)) return exv_num(atoll(t));
    return exv_str(t);
}

static exval ex_mul(exprst *e) {
    exval v = ex_primary(e);
    for (;;) {
        const char *t = ex_peek(e);
        if (!t) break;
        char op = 0;
        if (strcmp(t, "*") == 0) op = '*';
        else if (strcmp(t, "/") == 0) op = '/';
        else if (strcmp(t, "%") == 0) op = '%';
        else break;
        ex_next(e);
        exval rv = ex_primary(e);
        long long r = exv_int(&rv);
        if ((op == '/' || op == '%') && r == 0) {
            errf("expr: division by zero\n");
            e->error = 2;
            return exv_num(0);
        }
        long long a = exv_int(&v);
        if (op == '*') v = exv_num(a * r);
        else if (op == '/') v = exv_num(a / r);
        else v = exv_num(a % r);
    }
    return v;
}

static exval ex_add(exprst *e) {
    exval v = ex_mul(e);
    for (;;) {
        const char *t = ex_peek(e);
        if (!t) break;
        if (strcmp(t, "+") == 0) {
            ex_next(e);
            exval rv = ex_mul(e);
            long long r = exv_int(&rv);
            v = exv_num(exv_int(&v) + r);
        } else if (strcmp(t, "-") == 0) {
            ex_next(e);
            exval rv = ex_mul(e);
            long long r = exv_int(&rv);
            v = exv_num(exv_int(&v) - r);
        } else {
            break;
        }
    }
    return v;
}

static int cmp_op(const char *t) {
    if (strcmp(t, "=") == 0) return 1;
    if (strcmp(t, "!=") == 0) return 2;
    if (strcmp(t, "<") == 0) return 3;
    if (strcmp(t, "<=") == 0) return 4;
    if (strcmp(t, ">") == 0) return 5;
    if (strcmp(t, ">=") == 0) return 6;
    return 0;
}

static long long exv_compare(const exval *a, const exval *b) {
    /* strings compare textually; numbers compare numerically */
    if (a->str || b->str) {
        char abuf[32], bbuf[32];
        const char *as = a->str;
        const char *bs = b->str;
        if (!as) {
            snprintf(abuf, sizeof(abuf), "%lld", a->num);
            as = abuf;
        }
        if (!bs) {
            snprintf(bbuf, sizeof(bbuf), "%lld", b->num);
            bs = bbuf;
        }
        int r = strcmp(as, bs);
        return (r < 0) ? -1 : (r > 0 ? 1 : 0);
    }
    return (a->num < b->num) ? -1 : (a->num > b->num ? 1 : 0);
}

static exval ex_do_match(exprst *e, exval v, exval r) {
        char abuf[32], bbuf[32];
        const char *s = v.str;
        if (!s) {
            snprintf(abuf, sizeof(abuf), "%lld", v.num);
            s = abuf;
        }
        const char *pat = r.str;
        if (!pat) {
            snprintf(bbuf, sizeof(bbuf), "%lld", r.num);
            pat = bbuf;
        }
        regex *re = re_compile(pat, 0, 0);
        if (!re) {
            e->error = 2;
            return exv_num(0);
        }
        re_match m[2];
        int ng = re_group_count(re);
        int ok = re_search(re, s, strlen(s), 0, m, 2);
        exval out;
        if (ok && m[0].start == 0) {
            if (ng >= 1) {
                if (m[1].start >= 0 && m[1].end >= m[1].start &&
                    m[1].end <= (int)strlen(s)) {
                    char *buf = xstrndup(s + m[1].start, (size_t)(m[1].end - m[1].start));
                    sv_push_own(&e->owned, buf);
                    out = exv_str(buf);
                } else {
                    out = exv_str("");
                }
            } else {
                out = exv_num(m[0].end - m[0].start);
            }
        } else {
            out = ng >= 1 ? exv_str("") : exv_num(0);
        }
        re_free(re);
        return out;
}

/* `:` / `match` 匹配：BRE、从串首锚定；有 \( \) 时给第一组，否则给匹配长度 */
static exval ex_match(exprst *e) {
    exval v = ex_add(e);
    while (ex_peek(e) && strcmp(ex_peek(e), ":") == 0) {
        ex_next(e);
        exval r = ex_add(e);
        v = ex_do_match(e, v, r);
    }
    return v;
}

static exval ex_cmp(exprst *e) {
    exval v = ex_match(e);
    for (;;) {
        const char *t = ex_peek(e);
        if (!t) break;
        int op = cmp_op(t);
        if (!op) break;
        ex_next(e);
        exval r = ex_add(e);
        long long c = exv_compare(&v, &r);
        switch (op) {
        case 1: v = exv_num(c == 0); break;
        case 2: v = exv_num(c != 0); break;
        case 3: v = exv_num(c < 0); break;
        case 4: v = exv_num(c <= 0); break;
        case 5: v = exv_num(c > 0); break;
        case 6: v = exv_num(c >= 0); break;
        default: break;
        }
    }
    return v;
}

static exval ex_and(exprst *e) {
    exval v = ex_cmp(e);
    while (ex_peek(e) && strcmp(ex_peek(e), "&") == 0) {
        ex_next(e);
        exval r = ex_cmp(e);
        /* GNU：`a & b` 在两边都真时给出 a，否则 0（不是布尔 1） */
        if (!exv_truth(&v) || !exv_truth(&r)) v = exv_num(0);
    }
    return v;
}

static exval ex_or(exprst *e) {
    exval v = ex_and(e);
    while (ex_peek(e) && strcmp(ex_peek(e), "|") == 0) {
        ex_next(e);
        exval r = ex_and(e);
        /* GNU：`a | b` 给出第一个非零操作数本身 */
        if (!exv_truth(&v)) v = r;
    }
    return v;
}

/* expr — 表达式求值。
 * 用法：expr 参数...
 * 要点：支持算术、比较、字符串与正则；结果为 0 时退出码为 1。
 */
int applet_expr(int argc, char **argv) {
    if (argc < 2) {
        errf("expr: missing operand\n");
        return 2;
    }
    /* a single operand is echoed back, like GNU expr */
    if (argc == 2) {
        out(argv[1]);
        out("\n");
        return (argv[1][0] == 0 || strcmp(argv[1], "0") == 0) ? 1 : 0;
    }
    exprst e;
    e.argc = argc;
    e.argv = argv;
    e.pos = 1;
    e.error = 0;
    sv_init(&e.owned);
    exval v = ex_or(&e);
    int rc;
    if (e.error) {
        rc = e.error;
    } else if (e.pos < argc) {
        errf("expr: syntax error\n");
        rc = 2;
    } else {
        if (v.str) outf("%s\n", v.str);
        else outf("%lld\n", v.num);
        rc = exv_truth(&v) ? 0 : 1;
    }
    sv_free(&e.owned);
    return rc;
}

/* ---------------------------------------------------------------- timeout */

static void append_win_quoted(strbuf *sb, const char *a) {
    int need = (*a == 0);
    for (const char *p = a; *p; p++)
        if (*p == ' ' || *p == '\t' || *p == '"') need = 1;
    if (!need) {
        sb_adds(sb, a);
        return;
    }
    sb_addc(sb, '"');
    for (const char *p = a; *p; p++) {
        if (*p == '"') sb_adds(sb, "\\\"");
        else sb_addc(sb, *p);
    }
    sb_addc(sb, '"');
}

static void append_shell_quoted(strbuf *sb, const char *a) {
    sb_addc(sb, '\'');
    for (const char *p = a; *p; p++) {
        if (*p == '\'') sb_adds(sb, "'\\''");
        else sb_addc(sb, *p);
    }
    sb_addc(sb, '\'');
}

/* timeout -s 的名字：只映射常见信号，够覆盖脚本里的 TERM/KILL/INT */
static int timeout_signal_number(const char *name) {
    static const struct {
        const char *n;
        int v;
    } tab[] = {{"HUP", 1},  {"INT", 2},   {"QUIT", 3},  {"ILL", 4},  {"ABRT", 6},
               {"FPE", 8},  {"KILL", 9},  {"SEGV", 11}, {"PIPE", 13}, {"ALRM", 14},
               {"TERM", 15}, {"USR1", 10}, {"USR2", 12}};
    for (size_t k = 0; k < sizeof(tab) / sizeof(tab[0]); k++)
        if (ws_strcasecmp(name, tab[k].n) == 0) return tab[k].v;
    return -1;
}

/* timeout — 限时运行命令。
 * 用法：timeout 时长 命令...
 * 要点：超时后先协作取消，不退再强杀。
 */
int applet_timeout(int argc, char **argv) {
    double duration = 0;
    int i = 1;
    int kill_after = 0;
    int sig = 15, preserve_status = 0;
    for (; i < argc; i++) {
        if (strcmp(argv[i], "--preserve-status") == 0) {
            preserve_status = 1;
            continue;
        }
        if (strcmp(argv[i], "--signal") == 0 && i + 1 < argc) {
            const char *v = argv[++i];
            sig = isdigit((unsigned char)v[0]) ? atoi(v)
                  : (strncmp(v, "SIG", 3) == 0 ? timeout_signal_number(v + 3) : timeout_signal_number(v));
            if (sig <= 0) {
                errf("timeout: invalid signal '%s'\n", v);
                return 125;
            }
            continue;
        }
        if (strncmp(argv[i], "--signal=", 9) == 0) {
            const char *v = argv[i] + 9;
            sig = isdigit((unsigned char)v[0]) ? atoi(v)
                  : (strncmp(v, "SIG", 3) == 0 ? timeout_signal_number(v + 3) : timeout_signal_number(v));
            if (sig <= 0) {
                errf("timeout: invalid signal '%s'\n", v);
                return 125;
            }
            continue;
        }
        if (strcmp(argv[i], "--kill-after") == 0 && i + 1 < argc) {
            kill_after = atoi(argv[++i]);
            continue;
        }
        if (strncmp(argv[i], "--kill-after=", 13) == 0) {
            kill_after = atoi(argv[i] + 13);
            continue;
        }
        if (strcmp(argv[i], "-s") == 0 && i + 1 < argc) {
            const char *v = argv[++i];
            if (isdigit((unsigned char)v[0])) sig = atoi(v);
            else if (strncmp(v, "SIG", 3) == 0) sig = timeout_signal_number(v + 3);
            else sig = timeout_signal_number(v);
            if (sig <= 0) {
                errf("timeout: invalid signal '%s'\n", v);
                return 125;
            }
            continue;
        }
        if (strcmp(argv[i], "-k") == 0 && i + 1 < argc) {
            kill_after = atoi(argv[++i]);
            continue;
        }
        if (strcmp(argv[i], "--foreground") == 0 || strcmp(argv[i], "-v") == 0) continue;
        if (argv[i][0] == '-' && argv[i][1] && !isdigit((unsigned char)argv[i][1])) continue;
        break;
    }
    if (i >= argc) {
        errf("timeout: missing operand\n");
        return 125;
    }
    {
        const char *s = argv[i];
        char *endp = NULL;
        duration = strtod(s, &endp);
        if (endp == s) {
            errf("timeout: invalid time interval '%s'\n", s);
            return 125;
        }
        if (*endp == 's') duration *= 1;
        else if (*endp == 'm') duration *= 60;
        else if (*endp == 'h') duration *= 3600;
        else if (*endp == 'd') duration *= 86400;
        i++;
    }
    if (i >= argc) {
        errf("timeout: missing command\n");
        return 125;
    }
    strbuf cmd;
    sb_init(&cmd);
    for (int k = i; k < argc; k++) {
        if (k > i) sb_addc(&cmd, ' ');
        append_shell_quoted(&cmd, argv[k]);
    }
    wchar_t exe[MAX_PATH * 2];
    DWORD n = GetModuleFileNameW(NULL, exe, MAX_PATH * 2);
    if (!n) {
        errf("timeout: cannot locate own executable\n");
        sb_free(&cmd);
        return 125;
    }
    strbuf winline;
    sb_init(&winline);
    char *exe_u8 = w_to_u8(exe);
    append_win_quoted(&winline, exe_u8);
    sb_adds(&winline, " -c ");
    append_win_quoted(&winline, sb_cstr(&cmd));
    xfree(exe_u8);
    wchar_t *wline = u8_to_w(sb_cstr(&winline));
    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    memset(&si, 0, sizeof(si));
    si.cb = sizeof(si);
    memset(&pi, 0, sizeof(pi));
    BOOL ok = CreateProcessW(exe, wline, NULL, NULL, TRUE, 0, NULL, NULL, &si, &pi);
    xfree(wline);
    sb_free(&winline);
    sb_free(&cmd);
    if (!ok) {
        errf("timeout: failed to run command: %s\n", ws_strerror());
        return 125;
    }
    DWORD ms = duration > 0 ? (DWORD)(duration * 1000.0) : 0;
    DWORD wait_ms = duration > 0 ? (ms == 0 ? 1 : ms) : INFINITE;
    DWORD wr = WaitForSingleObject(pi.hProcess, wait_ms);
    int status = 0;
    if (duration > 0 && wr == WAIT_TIMEOUT) {
        TerminateProcess(pi.hProcess, 124);
        if (kill_after > 0) WaitForSingleObject(pi.hProcess, (DWORD)kill_after * 1000);
        /* GNU timeout 默认固定返回 124；仅 --preserve-status 时返回 128+信号。
           信号本身在 Windows 上没有等价物，用退出码近似。 */
        status = preserve_status ? 128 + (sig < 128 ? sig : 15) : 124;
    } else {
        DWORD code = 0;
        if (GetExitCodeProcess(pi.hProcess, &code)) status = (int)code;
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return status;
}

/* ------------------------------------------------------------------- shuf */

static unsigned long long rng_state;

static unsigned long long rng_next(void) {
    rng_state ^= rng_state << 13;
    rng_state ^= rng_state >> 7;
    rng_state ^= rng_state << 17;
    return rng_state;
}

/* shuf — 随机排列。
 * 用法：shuf [-n 数量] [文件...]
 * 要点：默认整行；-e 从参数取候选。
 */
int applet_shuf(int argc, char **argv) {
    long long count = -1;
    long long lo = 0, hi = 0;
    int use_range = 0, use_echo = 0;
    const char *random_source = NULL;
    int i = 1;
    for (; i < argc; i++) {
        const char *a = argv[i];
        if (strncmp(a, "--random-source=", 16) == 0) {
            random_source = a + 16;
            continue;
        }
        if (strcmp(a, "--random-source") == 0 && i + 1 < argc) {
            random_source = argv[++i];
            continue;
        }
        if (strcmp(a, "-n") == 0 && i + 1 < argc) {
            count = atoll(argv[++i]);
            continue;
        }
        if (strncmp(a, "-n", 2) == 0 && a[2]) {
            count = atoll(a + 2);
            continue;
        }
        if (strcmp(a, "-e") == 0) {
            use_echo = 1; /* operands start at the next word, keep the index */
            i++;
            break;
        }
        if (strcmp(a, "-i") == 0 && i + 1 < argc) {
            const char *v = argv[++i];
            const char *dash = strchr(v, '-');
            if (!dash) {
                errf("shuf: invalid input range: '%s'\n", v);
                return 1;
            }
            lo = atoll(v);
            hi = atoll(dash + 1);
            use_range = 1;
            continue;
        }
        if (strncmp(a, "-i", 2) == 0 && a[2]) {
            const char *v = a + 2;
            const char *dash = strchr(v, '-');
            if (!dash) {
                errf("shuf: invalid input range: '%s'\n", v);
                return 1;
            }
            lo = atoll(v);
            hi = atoll(dash + 1);
            use_range = 1;
            continue;
        }
        if (a[0] == '-' && a[1]) continue;
        break;
    }
    unsigned long long seed_extra = 0;
    if (random_source) {
        HANDLE rh;
        if (fs_open_read(random_source, &rh) < 0) {
            errf("shuf: %s: %s\n", random_source, ws_strerror());
            return 1;
        }
        strbuf rb;
        sb_init(&rb);
        fs_read_all(rh, &rb);
        if (rh != ws_io->in) fs_close(rh);
        /* FNV-1a：把 --random-source 的内容折进种子 */
        for (size_t k = 0; k < rb.len; k++) {
            seed_extra ^= (unsigned char)rb.data[k];
            seed_extra *= 1099511628211ull;
        }
        sb_free(&rb);
    }
    strvec items;
    sv_init(&items);
    if (use_echo) {
        for (; i < argc; i++) sv_push(&items, argv[i]);
    } else if (use_range) {
        for (long long v = lo; v <= hi; v++) {
            char buf[32];
            snprintf(buf, sizeof(buf), "%lld", v);
            sv_push(&items, buf);
        }
    } else {
        strbuf sb;
        sb_init(&sb);
        if (i < argc) {
            HANDLE h;
            if (fs_open_read(argv[i], &h) < 0) {
                errf("shuf: %s: %s\n", argv[i], ws_strerror());
                sb_free(&sb);
                sv_free(&items);
                return 1;
            }
            fs_read_all(h, &sb);
            if (h != ws_io->in) fs_close(h);
        } else {
            read_stdin_all(&sb);
        }
        split_lines(sb.data ? sb.data : "", sb.len, &items);
        sb_free(&sb);
    }
    rng_state = (unsigned long long)time(NULL) ^ ((unsigned long long)GetTickCount64() << 17) ^
                ((unsigned long long)(uintptr_t)&items) ^ seed_extra;
    if (!rng_state) rng_state = 0x9E3779B97F4A7C15ull;
    for (size_t k = items.count; k > 1; k--) {
        size_t j = (size_t)(rng_next() % k);
        char *tmp = items.items[k - 1];
        items.items[k - 1] = items.items[j];
        items.items[j] = tmp;
    }
    size_t limit = items.count;
    if (count >= 0 && (size_t)count < limit) limit = (size_t)count;
    for (size_t k = 0; k < limit; k++) {
        out(items.items[k]);
        out("\n");
    }
    sv_free(&items);
    return 0;
}

/* ------------------------------------------------------- env / printenv */

static int valid_env_name(const char *s) {
    if (!s || !*s) return 0;
    for (const char *p = s; *p; p++)
        if (!(isalnum((unsigned char)*p) || *p == '_')) return 0;
    return 1;
}

/* env — 在修改后的环境里运行命令。
 * 用法：env [-i] [名=值...] [命令]
 * 要点：无命令时打印当前环境。
 */
int applet_env(int argc, char **argv) {
    int i = 1, ignore = 0;
    strvec unset_names;
    sv_init(&unset_names);
    for (; i < argc; i++) {
        if (strcmp(argv[i], "-i") == 0 || strcmp(argv[i], "--ignore-environment") == 0) {
            ignore = 1;
            continue;
        }
        if (strcmp(argv[i], "-u") == 0 && i + 1 < argc) {
            sv_push(&unset_names, argv[++i]);
            continue;
        }
        if (argv[i][0] == '-' && argv[i][1]) continue;
        break;
    }
    strvec assigns;
    sv_init(&assigns);
    while (i < argc) {
        const char *eq = strchr(argv[i], '=');
        if (!eq || eq == argv[i]) break;
        char *name = xstrndup(argv[i], (size_t)(eq - argv[i]));
        if (valid_env_name(name)) sv_push(&assigns, argv[i]);
        xfree(name);
        i++;
    }
    if (i >= argc) {
        /* print the environment */
        if (g_shell && !ignore) {
            for (size_t k = 0; k < g_shell->vars.count; k++) {
                var *v = g_shell->vars.items[k];
                if (!v->exported || !v->value) continue;
                int skip = 0;
                for (size_t u = 0; u < unset_names.count; u++)
                    if (strcmp(unset_names.items[u], astr_cstr(v->name)) == 0) skip = 1;
                if (skip) continue;
                outf("%s=%s\n", astr_cstr(v->name), astr_cstr(v->value));
            }
        }
        sv_free(&assigns);
        sv_free(&unset_names);
        return 0;
    }
    if (!g_shell) {
        errf("env: no shell context\n");
        sv_free(&assigns);
        sv_free(&unset_names);
        return 1;
    }
    /* 在子 shell 里执行：env 临时设置的变量、-u/-i 对环境的修改只在子 shell
     * 生效，不会污染调用者。所有 argv 逐项加单引号（而不是拼接原始参数），
     * 否则 `env FOO=bar sh -c 'echo $FOO'` 会被重新分词成错误的命令。 */
    strbuf cmd;
    sb_init(&cmd);
    sb_adds(&cmd, "( ");
    if (ignore) {
        for (size_t k = 0; k < g_shell->vars.count; k++) {
            var *v = g_shell->vars.items[k];
            if (!v->exported) continue;
            sb_adds(&cmd, "unset ");
            find_quote(&cmd, astr_cstr(v->name));
            sb_adds(&cmd, "; ");
        }
    }
    for (size_t u = 0; u < unset_names.count; u++) {
        if (!valid_env_name(unset_names.items[u])) continue;
        sb_adds(&cmd, "unset ");
        find_quote(&cmd, unset_names.items[u]);
        sb_adds(&cmd, "; ");
    }
    for (size_t k = 0; k < assigns.count; k++) {
        const char *item = assigns.items[k];
        const char *eq = strchr(item, '=');
        for (const char *p = item; p < eq; p++) sb_addc(&cmd, *p);
        sb_addc(&cmd, '=');
        find_quote(&cmd, eq + 1);
        sb_addc(&cmd, ' ');
    }
    for (int k = i; k < argc; k++) {
        if (k > i) sb_addc(&cmd, ' ');
        find_quote(&cmd, argv[k]);
    }
    sb_adds(&cmd, " )");
    int status = shell_eval_string(g_shell, sb_cstr(&cmd));
    sb_free(&cmd);
    sv_free(&assigns);
    sv_free(&unset_names);
    return status;
}

/* nice / renice — Unix nice 值与 Windows 优先级类的双向映射。
 * Windows 只有粗粒度优先级类，因此把 -20..19 归并到五档：
 *   <= -15 HIGH，负数 ABOVE_NORMAL，0..4 NORMAL，5..10 BELOW_NORMAL，>= 11 IDLE。
 * 反查时取每档的代表值（-15/-5/0/10/19），保证 nice 无参数与 renice 的旧值报告稳定。 */
static DWORD nice_class_for_value(int v) {
    if (v <= -15) return HIGH_PRIORITY_CLASS;
    if (v < 0) return ABOVE_NORMAL_PRIORITY_CLASS;
    if (v <= 4) return NORMAL_PRIORITY_CLASS;
    if (v <= 10) return BELOW_NORMAL_PRIORITY_CLASS;
    return IDLE_PRIORITY_CLASS;
}

static int nice_value_for_class(DWORD cls) {
    switch (cls) {
    case HIGH_PRIORITY_CLASS: return -15;
    case ABOVE_NORMAL_PRIORITY_CLASS: return -5;
    case NORMAL_PRIORITY_CLASS: return 0;
    case BELOW_NORMAL_PRIORITY_CLASS: return 10;
    case IDLE_PRIORITY_CLASS: return 19;
    case REALTIME_PRIORITY_CLASS: return -20;
    default: return 0;
    }
}

/* nice — 以调整后的调度优先级运行命令。
 * 用法：nice [-n 增量] 命令...
 * 要点：临时修改当前进程的优先级类，命令结束后恢复；外部子进程继承该优先级类。
 */
/* 解析 nice 增量：必须是完整十进制整数（含可选正负号），拒绝 "abc" 之类 */
static int nice_parse_adj(const char *s, long *out) {
    if (!s || !*s) return -1;
    char *end = NULL;
    errno = 0;
    long v = strtol(s, &end, 10);
    if (end == s || !end || *end || errno == ERANGE) return -1;
    *out = v;
    return 0;
}

int applet_nice(int argc, char **argv) {
    int i = 1;
    int has_adj = 0;
    long adj = 10; /* GNU nice 在给出命令但未写 -n 时默认增加 10 */
    for (; i < argc; i++) {
        const char *a = argv[i];
        if (strcmp(a, "--") == 0) {
            i++;
            break;
        }
        if (strcmp(a, "-n") == 0 || strcmp(a, "--adjustment") == 0) {
            if (i + 1 >= argc) {
                errf("nice: option requires an argument -- '%c'\n", a[1] == '-' ? '-' : 'n');
                return 125;
            }
            long v = 0;
            if (nice_parse_adj(argv[++i], &v) != 0) {
                errf("nice: invalid adjustment '%s'\n", argv[i]);
                return 125;
            }
            adj = v;
            has_adj = 1;
            continue;
        }
        if (strncmp(a, "--adjustment=", 13) == 0) {
            long v = 0;
            if (nice_parse_adj(a + 13, &v) != 0) {
                errf("nice: invalid adjustment '%s'\n", a + 13);
                return 125;
            }
            adj = v;
            has_adj = 1;
            continue;
        }
        /* 兼容已废弃的 -10 简写：整个参数必须是 '-' 加数字 */
        if (a[0] == '-' && a[1] && isdigit((unsigned char)a[1])) {
            int all_digits = 1;
            for (const char *p = a + 1; *p; p++)
                if (!isdigit((unsigned char)*p)) all_digits = 0;
            if (all_digits) {
                adj = atol(a + 1);
                has_adj = 1;
                continue;
            }
        }
        if (a[0] == '-' && a[1]) {
            errf("nice: invalid option -- '%c'\n", a[1]);
            return 125;
        }
        break;
    }
    DWORD old_cls = GetPriorityClass(GetCurrentProcess());
    if (!old_cls) old_cls = NORMAL_PRIORITY_CLASS;
    if (i >= argc) {
        if (has_adj) {
            /* 与 GNU 对齐：显式给了增量却没有命令是用法错误，不能悄悄只打印当前值 */
            errf("nice: a command must be given with an adjustment\n");
            return 125;
        }
        outf("%d\n", nice_value_for_class(old_cls));
        return 0;
    }
    if (!has_adj) adj = 10;
    long long target = (long long)nice_value_for_class(old_cls) + (long long)adj;
    if (target < -20) target = -20;
    if (target > 19) target = 19;
    DWORD new_cls = nice_class_for_value((int)target);
    int changed = new_cls != old_cls;
    if (changed && !SetPriorityClass(GetCurrentProcess(), new_cls)) {
        errf("nice: cannot set niceness: Permission denied\n");
        return 125;
    }
    if (!g_shell) {
        if (changed) SetPriorityClass(GetCurrentProcess(), old_cls);
        return 127;
    }
    strbuf line;
    sb_init(&line);
    for (int k = i; k < argc; k++) {
        if (k > i) sb_addc(&line, ' ');
        find_quote(&line, argv[k]);
    }
    int status = shell_eval_string(g_shell, sb_cstr(&line));
    sb_free(&line);
    /* 无论命令成功还是失败都必须恢复原优先级，避免污染调用者 shell */
    if (changed) SetPriorityClass(GetCurrentProcess(), old_cls);
    return status;
}

/* renice — 修改已运行进程的优先级。Windows 只有粗粒度优先级类，因此把
 * Unix 的 -20..19 映射到 IDLE/BELOW/NORMAL/ABOVE/HIGH 五档，并报告旧档位。 */
int applet_renice(int argc, char **argv) {
    int i = 1;
    int priority = 0, has_prio = 0;
    while (i < argc && strcmp(argv[i], "-p") == 0) i++;
    if (i < argc && (strcmp(argv[i], "-n") == 0 || strcmp(argv[i], "--priority") == 0)) {
        if (i + 1 >= argc) {
            errf("renice: option requires an argument -- 'n'\n");
            return 1;
        }
        long v = 0;
        if (nice_parse_adj(argv[i + 1], &v) != 0) {
            errf("renice: invalid priority: '%s'\n", argv[i + 1]);
            return 1;
        }
        priority = v > 1000000 ? 1000000 : (v < -1000000 ? -1000000 : (int)v);
        has_prio = 1;
        i += 2;
    } else if (i < argc) {
        long v = 0;
        if (nice_parse_adj(argv[i], &v) != 0) {
            errf("renice: invalid priority: '%s'\n", argv[i]);
            return 1;
        }
        priority = v > 1000000 ? 1000000 : (v < -1000000 ? -1000000 : (int)v);
        has_prio = 1;
        i++;
    }
    if (!has_prio || i >= argc) {
        errf("renice: usage: renice [-n] priority [-p] pid ...\n");
        return 1;
    }
    if (priority < -20) priority = -20;
    if (priority > 19) priority = 19;
    DWORD cls = nice_class_for_value(priority);
    for (; i < argc; i++) {
        if (strcmp(argv[i], "-p") == 0) continue; /* explicit pid marker */
        if (strcmp(argv[i], "--") == 0) continue;
        char *end = NULL;
        unsigned long pid = strtoul(argv[i], &end, 10);
        if (!end || *end || pid == 0) {
            errf("renice: invalid pid: '%s'\n", argv[i]);
            return 1;
        }
        HANDLE h = OpenProcess(PROCESS_SET_INFORMATION | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, (DWORD)pid);
        if (!h) {
            ws_seterr_from_win32(GetLastError());
            errf("renice: (%lu) %s\n", pid, ws_strerror());
            return 1;
        }
        DWORD old_cls = GetPriorityClass(h);
        if (!SetPriorityClass(h, cls)) {
            DWORD err = GetLastError();
            CloseHandle(h);
            ws_seterr_from_win32(err);
            errf("renice: (%lu) %s\n", pid, ws_strerror());
            return 1;
        }
        CloseHandle(h);
        if (old_cls)
            outf("%lu: old priority %d, new priority %d\n", pid, nice_value_for_class(old_cls), priority);
        else
            outf("%lu: old priority unknown, new priority %d\n", pid, priority);
    }
    return 0;
}

/* printenv — 打印环境变量。
 * 用法：printenv [名...]
 * 要点：无参数时打印全部导出变量。
 */
int applet_printenv(int argc, char **argv) {
    if (!g_shell) return 1;
    if (argc == 1) {
        for (size_t k = 0; k < g_shell->vars.count; k++) {
            var *v = g_shell->vars.items[k];
            if (!v->exported || !v->value) continue;
            outf("%s=%s\n", astr_cstr(v->name), astr_cstr(v->value));
        }
        return 0;
    }
    int status = 0;
    for (int i = 1; i < argc; i++) {
        const char *v = var_get(&g_shell->vars, argv[i]);
        if (!v) {
            status = 1;
            continue;
        }
        out(v);
        out("\n");
    }
    return status;
}

/* which — 查找可执行文件。
 * 用法：which 名称...
 * 要点：输出第一个命中；未找到返回 1。
 */

int applet_which(int argc, char **argv) {
    int all = 0;
    int i = 1;
    for (; i < argc; i++) {
        if (strcmp(argv[i], "-a") == 0) {
            all = 1;
            continue;
        }
        if (argv[i][0] == '-' && argv[i][1]) continue;
        break;
    }
    int status = 0;
    wchar_t self[MAX_PATH * 2];
    DWORD sn = GetModuleFileNameW(NULL, self, MAX_PATH * 2);
    char *self_u8 = sn ? w_to_u8(self) : NULL;
    for (; i < argc; i++) {
        if (all) {
            strvec hits;
            sv_init(&hits);
            if (g_shell) find_all_executables(g_shell, argv[i], &hits);
            for (size_t k = 0; k < hits.count; k++) {
                out(hits.items[k]);
                out("\n");
            }
            int found = hits.count > 0;
            sv_free(&hits);
            if (!found) {
                if (applet_lookup(argv[i])) {
                    if (self_u8) outf("%s\n", self_u8);
                    found = 1;
                } else if (builtin_lookup(argv[i]) >= 0) {
                    /* builtins live in the shell, not in PATH */
                } else {
                    status = 1;
                }
            }
            continue;
        }
        char *path = g_shell ? find_executable_raw(g_shell, argv[i]) : NULL;
        if (path) {
            out(path);
            out("\n");
            xfree(path);
        } else if (applet_lookup(argv[i])) {
            if (self_u8) outf("%s\n", self_u8); /* 只要路径，便于 `$(which x)` */
        } else if (builtin_lookup(argv[i]) >= 0) {
            status = 1; /* 内建命令不在 PATH 里，GNU which 也返回 1 */
        } else {
            status = 1;
        }
    }
    if (self_u8) xfree(self_u8);
    return status;
}

/* whereis — 查找程序与手册位置。
 * 用法：whereis 名称...
 * 要点：查 PATH 与常见目录，不读注册表 App Paths。
 */
int applet_whereis(int argc, char **argv) {
    int i = 1;
    for (; i < argc; i++)
        if (argv[i][0] != '-') break;
    int status = 0;
    wchar_t self[MAX_PATH * 2];
    DWORD sn = GetModuleFileNameW(NULL, self, MAX_PATH * 2);
    char *self_u8 = sn ? w_to_u8(self) : NULL;
    for (; i < argc; i++) {
        outf("%s:", argv[i]);
        char *path = g_shell ? find_executable_raw(g_shell, argv[i]) : NULL;
        if (path) {
            outf(" %s", path);
            xfree(path);
        } else if (applet_lookup(argv[i]) && self_u8) {
            /* 内置 applet 不在 PATH 中，指向承载它们的 winshell.exe 本身 */
            outf(" %s", self_u8);
        } else {
            status = 1;
        }
        out("\n");
    }
    if (self_u8) xfree(self_u8);
    return status;
}


