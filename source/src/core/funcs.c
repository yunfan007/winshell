/* ============================================================================
 * funcs.c — shell 函数：定义、调用帧、local 快照与 return 展开
 *
 * 函数条目（shell_func）是 ARC 对象，名字是 arc_str，函数体是 ARC cmdlist；
 * 重复定义同名函数会恰好替换并释放旧体一次。调用帧里的局部变量快照也是
 * ARC 对象（var_saved），帧数组只保存强句柄。
 * ==========================================================================*/
#include "shell.h"

#define MAX_FUNCTION_DEPTH 200

static void func_scan(hnd self, arc_visit_fn visit, void *ctx) {
    shell_func *f = (shell_func *)self;
    if (f->name) visit((hnd)f->name, ctx);
    if (f->body) visit((hnd)f->body, ctx);
}

void func_init(functab *ft) {
    ft->items = NULL;
    ft->count = 0;
    ft->cap = 0;
}

void func_free(functab *ft) {
    for (size_t i = 0; i < ft->count; i++)
        if (ft->items[i]) arc_release(ft->items[i]);
    if (ft->items) xfree(ft->items);
    func_init(ft);
}

shell_func *func_find(functab *ft, const char *name) {
    if (!name) return NULL;
    for (size_t i = 0; i < ft->count; i++)
        if (ft->items[i] && strcmp(astr_cstr(ft->items[i]->name), name) == 0)
            return ft->items[i];
    return NULL;
}

void func_set(functab *ft, const char *name, cmdlist *body) {
    shell_func *f = func_find(ft, name);
    if (f) {
        arc_release(f->body);
        f->body = body;
        return;
    }
    if (ft->count == ft->cap) {
        ft->cap = ft->cap ? ft->cap * 2 : 8;
        ft->items = (shell_func **)xrealloc(ft->items, ft->cap * sizeof(shell_func *));
    }
    f = arc_new_obj(shell_func, ARC_T_FUNC);
    arc_hooks((hnd)f, NULL, func_scan);
    f->name = astr_new(name);
    f->body = body;
    ft->items[ft->count++] = f;
}

void func_unset(functab *ft, const char *name) {
    for (size_t i = 0; i < ft->count; i++) {
        shell_func *f = ft->items[i];
        if (!f || strcmp(astr_cstr(f->name), name)) continue;
        memmove(&ft->items[i], &ft->items[i + 1],
                (ft->count - i - 1) * sizeof(shell_func *));
        ft->count--;
        arc_release(f);
        return;
    }
}

/* ---------------------------------------------------------------- frames */

void frame_push(shell *sh) {
    if (sh->nframes == sh->capframes) {
        sh->capframes = sh->capframes ? sh->capframes * 2 : 4;
        sh->frames = (varframe *)xrealloc(sh->frames, (size_t)sh->capframes * sizeof(varframe));
    }
    varframe *f = &sh->frames[sh->nframes++];
    f->items = NULL;
    f->count = 0;
    f->cap = 0;
    sv_init(&f->locals);
}

static void frame_push_saved(varframe *f, var_saved *sv) {
    if (!sv) return;
    if (f->count == f->cap) {
        f->cap = f->cap ? f->cap * 2 : 8;
        f->items = (var_saved **)xrealloc(f->items, f->cap * sizeof(var_saved *));
    }
    f->items[f->count++] = sv;
}

void frame_note(shell *sh, const char *name) {
    if (sh->nframes <= 0 || !name) return;
    varframe *f = &sh->frames[sh->nframes - 1];
    int seen = 0;
    for (size_t k = 0; k < f->locals.count; k++)
        if (strcmp(f->locals.items[k], name) == 0) { seen = 1; break; }
    if (!seen) sv_push(&f->locals, name);
    frame_push_saved(f, var_snapshot(&sh->vars, name));
    /* 同时快照已有的数组元素，frame_pop 时先清掉函数内新元素再逐个恢复。 */
    size_t nl = strlen(name);
    size_t snapshot_count = sh->vars.count;
    char **elem_names = NULL;
    size_t ne = 0;
    elem_names = (char **)xmalloc((snapshot_count ? snapshot_count : 1) * sizeof(char *));
    for (size_t i = 0; i < sh->vars.count; i++) {
        var *v = sh->vars.items[i];
        const char *vn = v ? astr_cstr(v->name) : NULL;
        if (vn && strncmp(vn, name, nl) == 0 && vn[nl] == '[' && vn[strlen(vn) - 1] == ']')
            elem_names[ne++] = xstrdup(vn);
    }
    for (size_t i = 0; i < ne; i++) {
        frame_push_saved(f, var_snapshot(&sh->vars, elem_names[i]));
        xfree(elem_names[i]);
    }
    if (elem_names) xfree(elem_names);
}

void frame_pop(shell *sh) {
    if (sh->nframes <= 0) return;
    varframe *f = &sh->frames[--sh->nframes];
    for (size_t k = 0; k < f->locals.count; k++)
        var_drop_elements(&sh->vars, f->locals.items[k]);
    while (f->count > 0) {
        var_saved *sv = f->items[--f->count];
        var_restore(&sh->vars, sv);
        arc_release(sv);
    }
    if (f->items) xfree(f->items);
    f->items = NULL;
    f->cap = 0;
    sv_free(&f->locals);
}

/* ------------------------------------------------------------- call frame */

int shell_call_function(shell *sh, shell_func *fn, int argc, char **argv,
                        HANDLE in, HANDLE outh, HANDLE errh) {
    if (!fn || !fn->body) return 1;
    const char *fname = astr_cstr(fn->name);
    if (sh->in_function >= MAX_FUNCTION_DEPTH) {
        errf("%s: 函数递归过深（上限 %d 层）\n", *fname ? fname : "function",
             MAX_FUNCTION_DEPTH);
        return 1;
    }
    /* the body may itself define functions, which reallocates the table and
       invalidates `fn`, so keep our own reference to the body */
    cmdlist *body = arc_retain_as(cmdlist, fn->body);
    arc_array *saved_args = sh->args;
    sh->args = astrvec_new();
    for (int i = 1; i < argc; i++) astrvec_push(sh->args, argv[i]);

    int saved_return = sh->return_flag;
    int saved_loop = sh->loop_depth;
    sh->return_flag = 0;
    sh->loop_depth = 0;
    sh->in_function++;
    frame_push(sh);

    ioset io;
    io_bind(&io, in, outh, errh);
    ioset *prev_io = ws_io;
    shell *prev_shell = g_shell;
    if (prev_io) io_flush(prev_io);
    ws_io = &io;
    g_shell = sh;
    int status = exec_cmdlist(sh, body);
    io_flush(&io);
    io_free(&io);
    ws_io = prev_io;
    g_shell = prev_shell;

    int returned = sh->return_flag;
    if (returned) status = sh->return_status;
    frame_pop(sh);
    sh->in_function--;
    sh->loop_depth = saved_loop;
    sh->return_flag = saved_return;
    if (saved_return) sh->return_status = status;

    arc_release(sh->args);
    sh->args = saved_args;
    arc_release(body);
    return status;
}

/* ---------------------------------------------------------- 函数源码回显
 * type 与 command -V 需要像 bash 一样把函数体按 AST 重新打印出来。词法阶段
 * 已经剥掉了引号，所以这里对带引号的字面量按需补单引号，对参数/命令替换
 * 保留 $、$( )、$(( )) 形式；目标是可读且语义等价，而不是逐字节复刻原稿。 */

static void fs_indent(strbuf *b, int n) {
    for (int i = 0; i < n; i++) sb_addc(b, ' ');
}

static int fs_safe_char(unsigned char c) {
    return isalnum(c) || (c && strchr("_@%+=:,./-", (int)c) != NULL);
}

static void fs_add_squoted(strbuf *b, const char *s) {
    sb_addc(b, '\'');
    for (const char *p = s; *p; p++) {
        if (*p == '\'') sb_adds(b, "'\\''");
        else sb_addc(b, *p);
    }
    sb_addc(b, '\'');
}

static void fs_word(strbuf *b, const word *w) {
    if (!w) return;
    for (const wseg *sg = w->segs; sg; sg = sg->next) {
        const char *t = sg->text ? astr_cstr(sg->text) : "";
        if (sg->kind == SEG_LIT) {
            if (!sg->quoted) {
                sb_adds(b, t);
                continue;
            }
            if (!*t) {
                sb_adds(b, "''");
                continue;
            }
            int need = 0;
            for (const char *p = t; *p; p++)
                if (!fs_safe_char((unsigned char)*p)) { need = 1; break; }
            if (need) fs_add_squoted(b, t);
            else sb_adds(b, t);
        } else if (sg->kind == SEG_PARAM) {
            if (sg->quoted) sb_addc(b, '"');
            sb_addc(b, '$');
            sb_adds(b, t);
            if (sg->quoted) sb_addc(b, '"');
        } else if (sg->kind == SEG_CMDSUB) {
            if (sg->quoted) sb_addc(b, '"');
            sb_adds(b, "$(");
            sb_adds(b, t);
            sb_addc(b, ')');
            if (sg->quoted) sb_addc(b, '"');
        } else if (sg->kind == SEG_ARITH) {
            if (sg->quoted) sb_addc(b, '"');
            sb_adds(b, "$((");
            sb_adds(b, t);
            sb_adds(b, "))");
            if (sg->quoted) sb_addc(b, '"');
        } else if (sg->kind == SEG_TILDE) {
            sb_addc(b, '~');
        } else if (sg->kind == SEG_PROCSUB_IN) {
            sb_adds(b, "<(");
            sb_adds(b, t);
            sb_addc(b, ')');
        } else if (sg->kind == SEG_PROCSUB_OUT) {
            sb_adds(b, ">(");
            sb_adds(b, t);
            sb_addc(b, ')');
        } else {
            sb_adds(b, t);
        }
    }
}

static void fs_fd(strbuf *b, int fd, int dflt) {
    if (fd == dflt) return;
    char tmp[16];
    snprintf(tmp, sizeof(tmp), "%d", fd);
    sb_adds(b, tmp);
}

static void fs_redirs(strbuf *b, const redirect *r) {
    for (; r; r = r->next) {
        sb_addc(b, ' ');
        switch (r->kind) {
        case R_IN:
            fs_fd(b, r->fd, 0);
            sb_addc(b, '<');
            fs_word(b, r->target);
            break;
        case R_OUT:
            fs_fd(b, r->fd, 1);
            sb_addc(b, '>');
            fs_word(b, r->target);
            break;
        case R_APPEND:
            fs_fd(b, r->fd, 1);
            sb_adds(b, ">>");
            fs_word(b, r->target);
            break;
        case R_CLOBBER:
            fs_fd(b, r->fd, 1);
            sb_adds(b, ">|");
            fs_word(b, r->target);
            break;
        case R_RDWR:
            fs_fd(b, r->fd, 0);
            sb_adds(b, "<>");
            fs_word(b, r->target);
            break;
        case R_ERR:
            fs_fd(b, r->fd, 2);
            sb_addc(b, '>');
            fs_word(b, r->target);
            break;
        case R_ERR_APPEND:
            fs_fd(b, r->fd, 2);
            sb_adds(b, ">>");
            fs_word(b, r->target);
            break;
        case R_BOTH:
            sb_adds(b, "&>");
            fs_word(b, r->target);
            break;
        case R_DUP:
            fs_fd(b, r->fd, 1);
            sb_adds(b, ">&");
            {
                char tmp[16];
                snprintf(tmp, sizeof(tmp), "%d", r->target_fd);
                sb_adds(b, tmp);
            }
            break;
        case R_HEREDOC:
            fs_fd(b, r->fd, 0);
            if (r->hd_quoted) sb_adds(b, "<<'");
            else sb_adds(b, "<<");
            fs_word(b, r->target);
            if (r->hd_quoted) sb_addc(b, '\'');
            break;
        case R_HERESTR:
            fs_fd(b, r->fd, 0);
            sb_adds(b, "<<<");
            fs_word(b, r->target);
            break;
        }
    }
}

static void fs_pipeline(strbuf *b, pipeline *pl, int ind);
static void fs_list(strbuf *b, cmdlist *l, int ind);

static void fs_list_inline(strbuf *b, cmdlist *l) {
    int first = 1;
    for (andor *a = l ? l->first : NULL; a; a = a->next) {
        if (!first) sb_adds(b, "; ");
        first = 0;
        fs_pipeline(b, a->pl, 0);
        if (a->background) sb_adds(b, " &");
    }
}

static cmd *fs_single_cmd(cmdlist *l) {
    if (!l || !l->first || l->first->next) return NULL;
    andor *a = l->first;
    if (a->conj != CONJ_NONE || a->background) return NULL;
    if (arcarr_count(a->pl->cmds) != 1) return NULL;
    return (cmd *)arcarr_get(a->pl->cmds, 0);
}

static void fs_if(strbuf *b, cmd *c, int ind, const char *kw) {
    sb_adds(b, kw);
    sb_addc(b, ' ');
    fs_list_inline(b, c->cond);
    sb_adds(b, "; then\n");
    fs_list(b, c->sub, ind + 4);
    cmd *elifc = fs_single_cmd(c->alt);
    if (elifc && elifc->kind == CK_IF) {
        fs_indent(b, ind);
        fs_if(b, elifc, ind, "elif");
    } else if (c->alt) {
        fs_indent(b, ind);
        sb_adds(b, "else\n");
        fs_list(b, c->alt, ind + 4);
        fs_indent(b, ind);
        sb_adds(b, "fi");
    } else {
        fs_indent(b, ind);
        sb_adds(b, "fi");
    }
}

static void fs_cmd(strbuf *b, cmd *c, int ind) {
    switch (c->kind) {
    case CK_SIMPLE: {
        int first = 1;
        for (word *w = c->assigns; w; w = w->next) {
            if (!first) sb_addc(b, ' ');
            first = 0;
            fs_word(b, w);
        }
        for (word *w = c->argv; w; w = w->next) {
            if (!first) sb_addc(b, ' ');
            first = 0;
            fs_word(b, w);
        }
        if (first) sb_addc(b, ':');
        fs_redirs(b, c->redirs);
        break;
    }
    case CK_SUBSHELL:
        sb_adds(b, "(\n");
        fs_list(b, c->sub, ind + 4);
        fs_indent(b, ind);
        sb_addc(b, ')');
        fs_redirs(b, c->redirs);
        break;
    case CK_GROUP:
        sb_adds(b, "{\n");
        fs_list(b, c->sub, ind + 4);
        fs_indent(b, ind);
        sb_addc(b, '}');
        fs_redirs(b, c->redirs);
        break;
    case CK_IF:
        fs_if(b, c, ind, "if");
        fs_redirs(b, c->redirs);
        break;
    case CK_WHILE:
    case CK_UNTIL:
        sb_adds(b, c->kind == CK_WHILE ? "while " : "until ");
        fs_list_inline(b, c->cond);
        sb_adds(b, "; do\n");
        fs_list(b, c->sub, ind + 4);
        fs_indent(b, ind);
        sb_adds(b, "done");
        fs_redirs(b, c->redirs);
        break;
    case CK_FOR:
        if (c->for_init) {
            sb_adds(b, "for ((");
            sb_adds(b, astr_cstr(c->for_init));
            sb_adds(b, "; ");
            sb_adds(b, astr_cstr(c->for_cond));
            sb_adds(b, "; ");
            sb_adds(b, astr_cstr(c->for_incr));
            sb_adds(b, ")); do\n");
        } else {
            sb_adds(b, "for ");
            sb_adds(b, c->for_var ? astr_cstr(c->for_var) : "");
            if (c->for_words) {
                sb_adds(b, " in");
                for (word *w = c->for_words; w; w = w->next) {
                    sb_addc(b, ' ');
                    fs_word(b, w);
                }
            }
            sb_adds(b, "; do\n");
        }
        fs_list(b, c->sub, ind + 4);
        fs_indent(b, ind);
        sb_adds(b, "done");
        fs_redirs(b, c->redirs);
        break;
    case CK_CASE:
        sb_adds(b, "case ");
        fs_word(b, c->case_word);
        sb_adds(b, " in\n");
        for (case_item *ci = c->items; ci; ci = ci->next) {
            fs_indent(b, ind + 4);
            int firstp = 1;
            for (word *pw = ci->pats; pw; pw = pw->next) {
                if (!firstp) sb_adds(b, " | ");
                firstp = 0;
                fs_word(b, pw);
            }
            sb_adds(b, ")\n");
            fs_list(b, ci->body, ind + 8);
            fs_indent(b, ind + 4);
            if (ci->term == 1) sb_adds(b, ";&\n");
            else if (ci->term == 2) sb_adds(b, ";;&\n");
            else sb_adds(b, ";;\n");
        }
        fs_indent(b, ind);
        sb_adds(b, "esac");
        fs_redirs(b, c->redirs);
        break;
    case CK_FUNCDEF:
        sb_adds(b, c->fn_name ? astr_cstr(c->fn_name) : "");
        sb_adds(b, " () \n");
        fs_indent(b, ind);
        sb_adds(b, "{\n");
        fs_list(b, c->sub, ind + 4);
        fs_indent(b, ind);
        sb_addc(b, '}');
        break;
    case CK_ARITH:
        sb_adds(b, "((");
        sb_adds(b, c->arith ? astr_cstr(c->arith) : "");
        sb_adds(b, "))");
        break;
    case CK_COND:
        sb_adds(b, "[[");
        sb_adds(b, c->cond_expr ? astr_cstr(c->cond_expr) : "");
        sb_adds(b, "]]");
        break;
    }
}

static void fs_pipeline(strbuf *b, pipeline *pl, int ind) {
    if (!pl) return;
    size_t n = arcarr_count(pl->cmds);
    cmd *first = n ? (cmd *)arcarr_get(pl->cmds, 0) : NULL;
    if (first && first->negate) sb_adds(b, "! ");
    for (size_t i = 0; i < n; i++) {
        if (i) sb_adds(b, " | ");
        fs_cmd(b, (cmd *)arcarr_get(pl->cmds, i), ind);
    }
}

static void fs_list(strbuf *b, cmdlist *l, int ind) {
    for (andor *a = l ? l->first : NULL; a; a = a->next) {
        fs_indent(b, ind);
        fs_pipeline(b, a->pl, ind);
        if (a->background) sb_adds(b, " &");
        if (!a->next) {
            sb_addc(b, '\n');
        } else if (a->next->conj == CONJ_AND) {
            sb_adds(b, " && ");
        } else if (a->next->conj == CONJ_OR) {
            sb_adds(b, " || ");
        } else {
            sb_adds(b, ";\n");
        }
    }
}

char *func_source(const shell_func *f) {
    strbuf b;
    sb_init(&b);
    const char *name = (f && f->name) ? astr_cstr(f->name) : "";
    sb_adds(&b, name);
    sb_adds(&b, " () \n{ \n");
    if (f && f->body) fs_list(&b, f->body, 4);
    sb_adds(&b, "}");
    return sb_steal(&b);
}