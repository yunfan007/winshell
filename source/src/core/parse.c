/* ============================================================================
 * parse.c — 递归下降语法分析：token → AST
 *
 * 文法覆盖 POSIX shell 的常用子集：and-or 列表、管道、简单命令、重定向、
 * 子 shell、花括号组、if/while/until/for/case、函数定义。优先级从低到高：
 *   cmdlist(; &) → andor(&& ||) → pipeline(|) → command。
 *
 * 约定
 *   - 每个节点都是 ARC 对象，父节点持有子节点的强引用；语法错误时已建好的
 *     部分要能安全释放。
 *   - 解析器不执行任何展开，只记录原始 word/重定向；展开留给 expand.c。
 *   - 看到 EOF 必须报“意外的文件结束”，不能返回半个 AST。
 * ==========================================================================*/
#include "shell.h"
#include <ctype.h>

static void set_err(char **err, const char *msg) {
    if (!*err) *err = xstrdup(msg);
}

/* ---------------------------------------------------------- AST lifetimes */
/* The tree is owned top-down: cmdlist -> andor chain -> pipeline chain -> cmd
   -> words/redirects/children. Each node declares its outgoing edges in a scan
   hook, so one arc_release tears the whole subgraph down iteratively and a
   double release cannot free anything twice. */

static void redirect_scan(hnd self, arc_visit_fn visit, void *ctx) {
    redirect *r = (redirect *)self;
    if (r->target) visit((hnd)r->target, ctx);
    if (r->next) visit((hnd)r->next, ctx);
}

static void redirect_dtor(hnd self) {
    redirect *r = (redirect *)self;
    if (r->heredoc) xfree(r->heredoc);
}

static void case_item_scan(hnd self, arc_visit_fn visit, void *ctx) {
    case_item *ci = (case_item *)self;
    if (ci->pats) visit((hnd)ci->pats, ctx);
    if (ci->body) visit((hnd)ci->body, ctx);
    if (ci->next) visit((hnd)ci->next, ctx);
}

static case_item *case_item_new(void) {
    case_item *ci = arc_new_obj(case_item, ARC_T_CASE);
    arc_hooks((hnd)ci, NULL, case_item_scan);
    return ci;
}

static void cmd_scan(hnd self, arc_visit_fn visit, void *ctx) {
    cmd *c = (cmd *)self;
    if (c->assigns) visit((hnd)c->assigns, ctx);
    if (c->argv) visit((hnd)c->argv, ctx);
    if (c->redirs) visit((hnd)c->redirs, ctx);
    if (c->sub) visit((hnd)c->sub, ctx);
    if (c->cond) visit((hnd)c->cond, ctx);
    if (c->alt) visit((hnd)c->alt, ctx);
    if (c->case_word) visit((hnd)c->case_word, ctx);
    if (c->items) visit((hnd)c->items, ctx);
    if (c->for_words) visit((hnd)c->for_words, ctx);
}

static void cmd_dtor(hnd self) {
    cmd *c = (cmd *)self;
    if (c->fn_name) xfree(c->fn_name);
    if (c->for_var) xfree(c->for_var);
    if (c->arith) xfree(c->arith);
    if (c->for_init) xfree(c->for_init);
    if (c->for_cond) xfree(c->for_cond);
    if (c->for_incr) xfree(c->for_incr);
}

static void pipeline_scan(hnd self, arc_visit_fn visit, void *ctx) {
    pipeline *p = (pipeline *)self;
    for (int i = 0; i < p->ncmds; i++)
        if (p->cmds[i]) visit((hnd)p->cmds[i], ctx);
    if (p->next) visit((hnd)p->next, ctx);
}

static void pipeline_dtor(hnd self) {
    pipeline *p = (pipeline *)self;
    if (p->cmds) xfree(p->cmds);
}

static void andor_scan(hnd self, arc_visit_fn visit, void *ctx) {
    andor *a = (andor *)self;
    if (a->pl) visit((hnd)a->pl, ctx);
    if (a->next) visit((hnd)a->next, ctx);
}

static void cmdlist_scan(hnd self, arc_visit_fn visit, void *ctx) {
    cmdlist *l = (cmdlist *)self;
    if (l->first) visit((hnd)l->first, ctx);
}

/* 新建简单命令节点（ARC 对象），字段全部置零；后续由解析器填 words 与
 * redirs，析构时按扫描钩子递归释放。
 */
cmd *cmd_new(void) {
    cmd *c = arc_new_obj(cmd, ARC_T_CMD);
    arc_hooks((hnd)c, cmd_dtor, cmd_scan);
    return c;
}

/* 新建命令列表节点，表示以 ; & && || 连接的一串命令。
 */
cmdlist *cmdlist_new(void) {
    cmdlist *l = arc_new_obj(cmdlist, ARC_T_CMDLIST);
    arc_hooks((hnd)l, NULL, cmdlist_scan);
    return l;
}

/* 新建重定向节点：保存操作类型、目标词与文件描述符号（2>&1 之类）。
 */
redirect *redir_new(void) {
    redirect *r = arc_new_obj(redirect, ARC_T_REDIR);
    arc_hooks((hnd)r, redirect_dtor, redirect_scan);
    return r;
}

/* 新建管道节点，持有若干命令的强引用；单命令管道也用它包一层，
 * 让执行层只有一条路径。
 */
pipeline *pipeline_new(void) {
    pipeline *p = arc_new_obj(pipeline, ARC_T_PIPELINE);
    arc_hooks((hnd)p, pipeline_dtor, pipeline_scan);
    return p;
}

/* 新建 and-or 节点：左命令、右命令与连接符（&& 或 ||）。
 */
andor *andor_new(void) {
    andor *a = arc_new_obj(andor, ARC_T_ANDOR);
    arc_hooks((hnd)a, NULL, andor_scan);
    return a;
}
void pipeline_free(pipeline *p) { arc_release(p); }
void cmdlist_free(cmdlist *l) { arc_release(l); }
void cmdlist_retain(cmdlist *l) { arc_retain(l); }
void cmdlist_release(cmdlist *l) { arc_release(l); }

/* ------------------------------------------------------------- utilities */

/* `t` is the reserved word `kw` (an unquoted literal, alone in its word) */
static int tok_kw(const token *t, const char *kw) {
    if (!t || t->type != T_WORD || !t->w || !t->w->segs) return 0;
    const wseg *s = t->w->segs;
    if (s->kind != SEG_LIT || s->quoted || s->next || !s->text) return 0;
    return strcmp(s->text, kw) == 0;
}

/* 判断是否到达输入结尾（EOF token）；空指针也按结尾处理，
 * 让各层解析器在错误路径上安全退出。
 */
static int tok_is_end(const token *t) {
    return !t || t->type == T_EOF;
}

/* 当前 token 是否命中停止关键字集合。用于 if/while/case 在解析体内
 * 命令列表时知道何时交还控制权。
 */
static int stop_hit(const token *t, const char *const *stops) {
    if (!t || !stops) return 0;
    for (int i = 0; stops[i]; i++)
        if (tok_kw(t, stops[i])) return 1;
    return 0;
}

/* wrap a single compound command in a one-element list (for elif chains) */
static cmdlist *wrap_single(cmd *c) {
    cmdlist *l = cmdlist_new();
    andor *a = andor_new();
    pipeline *pl = pipeline_new();
    pl->cmds = (cmd **)xmalloc(sizeof(cmd *));
    pl->cmds[0] = c;
    pl->ncmds = 1;
    a->pl = pl;
    l->first = a;
    return l;
}

/* 尾插一个词，保持参数顺序（顺序对命令语义有影响，不能头插）。
 */
static void append_word(word **head, word *w) {
    if (!*head) {
        *head = w;
        return;
    }
    word *q = *head;
    while (q->next) q = q->next;
    q->next = w;
}

/* 尾插一个重定向；同一命令的多个重定向按出现顺序生效，后者覆盖前者。
 */
static void append_redir(cmd *c, redirect *r) {
    if (!c->redirs) {
        c->redirs = r;
        return;
    }
    redirect *q = c->redirs;
    while (q->next) q = q->next;
    q->next = r;
}

/* 解析直到遇到 stops 里的关键字或 EOF，同时处理 ; & && || 的连接与后台标志。
 * if/while/case 的解析器复用这个循环，只是传入不同的停止关键字集合。
 */

static cmdlist *parse_list_until(token **p, char **err, const char *const *stops);

/* redirects following a compound command belong to the compound */
static void take_redirs(token **p, cmd *c, char **err) {
    while (*p && (*p)->type == T_REDIR) {
        token *t = *p;
        *p = t->next;
        redirect *r = redir_new();
        r->kind = t->rkind;
        r->fd = t->fd;
        r->target_fd = t->target_fd;
        if (t->rkind == R_HEREDOC) {
            if (t->heredoc) r->heredoc = xstrdup(t->heredoc);
            r->hd_quoted = t->hd_quoted;
        } else if (t->rkind != R_DUP) {
            if (!*p || (*p)->type != T_WORD) {
                set_err(err, "syntax error near unexpected token `newline'");
                arc_release(r);
                return;
            }
            r->target = (*p)->w;
            (*p)->w = NULL;
            *p = (*p)->next;
        }
        append_redir(c, r);
    }
}

/* 解析一条简单命令：先收集前置赋值词，再收集命令词与参数词；遇到重定向
 * 交给 take_redirs。遇到分隔符或关键字停止。只有赋值没有命令时是纯赋值。
 */
static cmd *parse_simple(token **p, char **err) {
    cmd *c = cmd_new();
    c->kind = CK_SIMPLE;
    for (;;) {
        token *t = *p;
        if (!t) break;
        if (t->type == T_EOF || t->type == T_PIPE || t->type == T_AND || t->type == T_OR ||
            t->type == T_SEMI || t->type == T_DSEMI || t->type == T_SEMIAMP ||
            t->type == T_DSEMIAMP || t->type == T_AMP ||
            t->type == T_RPAREN || t->type == T_RBRACE)
            break;
        if (t->type == T_REDIR) {
            *p = t->next;
            redirect *r = redir_new();
            r->kind = t->rkind;
            r->fd = t->fd;
            r->target_fd = t->target_fd;
            if (t->rkind == R_HEREDOC) {
                if (t->heredoc) r->heredoc = xstrdup(t->heredoc);
                r->hd_quoted = t->hd_quoted;
            } else if (t->rkind == R_DUP) {
                r->target = NULL;
            } else {
                if (!*p || (*p)->type != T_WORD) {
                    set_err(err, "syntax error near unexpected token `newline'");
                    arc_release(r);
                    break;
                }
                r->target = (*p)->w;
                (*p)->w = NULL;
                *p = (*p)->next;
            }
            append_redir(c, r);
            continue;
        }
        if (t->type != T_WORD) {
            set_err(err, "syntax error: unexpected token");
            break;
        }
        word *w = t->w;
        t->w = NULL;
        *p = t->next;
        int is_assign = 0;
        if (c->argc == 0 && w->segs && w->segs->kind == SEG_LIT && !w->segs->quoted) {
            const char *s = w->segs->text;
            const char *eq = s ? strchr(s, '=') : NULL;
            if (eq && eq != s) {
                is_assign = 1;
                for (const char *q = s; q < eq; q++)
                    if (!(isalnum((unsigned char)*q) || *q == '_')) {
                        is_assign = 0;
                        break;
                    }
                if (!(isalpha((unsigned char)s[0]) || s[0] == '_')) is_assign = 0;
            }
        }
        if (is_assign) {
            append_word(&c->assigns, w);
        } else {
            append_word(&c->argv, w);
            c->argc++;
        }
    }
    return c;
}

/* 解析单条命令：函数定义、复合命令、简单命令三选一，按首 token 判定。
 * 这是优先级链的最底层，任何无法识别的 token 都在这里报错。
 */
static cmd *parse_command(token **p, char **err) {
    token *t = *p;
    if (!t) return parse_simple(p, err);

    if (t->type == T_ARITH) {
        cmd *c = cmd_new();
        c->kind = CK_ARITH;
        c->arith = xstrdup(t->arith ? t->arith : "");
        *p = t->next;
        if (!*err) take_redirs(p, c, err);
        return c;
    }

    if (t->type == T_LPAREN) {
        *p = t->next;
        cmd *c = cmd_new();
        c->kind = CK_SUBSHELL;
        c->sub = parse_list_until(p, err, NULL);
        if (*p && (*p)->type == T_RPAREN) *p = (*p)->next;
        else set_err(err, "syntax error: unexpected end of file while looking for `)'");
        if (!*err) take_redirs(p, c, err);
        return c;
    }
    if (t->type == T_LBRACE) {
        *p = t->next;
        cmd *c = cmd_new();
        c->kind = CK_GROUP;
        /* `{` is a reserved word: the body starts after it, and `}` may follow
           the last command directly (`{ echo a; }`) */
        while (*p && ((*p)->type == T_SEMI)) *p = (*p)->next;
        c->sub = parse_list_until(p, err, NULL);
        if (*p && (*p)->type == T_RBRACE) *p = (*p)->next;
        else set_err(err, "syntax error: unexpected end of file while looking for `}'");
        if (!*err) take_redirs(p, c, err);
        return c;
    }
    if (tok_kw(t, "if")) return NULL;      /* handled by parse_compound */
    if (tok_kw(t, "while")) return NULL;
    if (tok_kw(t, "until")) return NULL;
    if (tok_kw(t, "for")) return NULL;
    if (tok_kw(t, "case")) return NULL;
    if (tok_kw(t, "then") || tok_kw(t, "fi") || tok_kw(t, "done") || tok_kw(t, "esac") ||
        tok_kw(t, "do") || tok_kw(t, "elif") || tok_kw(t, "else")) {
        set_err(err, "syntax error near unexpected reserved word");
        return cmd_new();
    }
    /* NAME () compound : a function definition */
    if (t->type == T_WORD && t->w && t->w->segs && t->w->segs->kind == SEG_LIT &&
        !t->w->segs->quoted && !t->w->segs->next && t->next && t->next->type == T_LPAREN &&
        t->next->next && t->next->next->type == T_RPAREN) {
        cmd *c = cmd_new();
        c->kind = CK_FUNCDEF;
        c->fn_name = xstrdup(t->w->segs->text);
        *p = t->next->next->next;
        while (*p && (*p)->type == T_SEMI) *p = (*p)->next;
        if (*p && ((*p)->type == T_LBRACE || (*p)->type == T_LPAREN)) {
            cmd *body = parse_command(p, err);
            if (body && (body->kind == CK_GROUP || body->kind == CK_SUBSHELL)) {
                c->sub = body->sub;
                body->sub = NULL;
                if (body->redirs) {
                    c->redirs = body->redirs;
                    body->redirs = NULL;
                }
                arc_release(body);
            } else if (body) {
                c->sub = wrap_single(body);
            }
        } else {
            set_err(err, "syntax error near unexpected token in function definition");
        }
        return c;
    }
    return parse_simple(p, err);
}

/* if/elif/else/fi：条件与分支体都是 cmdlist，else 可选；elif 递归成嵌套 if。
 * 缺少 fi 时报错并释放已经建好的节点。
 */
static cmd *parse_if_chain(token **p, char **err, int first_is_if);
/* 复合命令的识别入口：if/while/until/for/case/{...}/(...)/function，
 * 按首关键字分派；不是这些关键字就回落到 parse_command。
 */
static cmd *parse_compound(token **p, char **err);

/* 解析以 | 连接的命令序列。管道节点持有各段命令的强引用，语法错误时
 * 整段释放；空管道（|| 开头）报错。
 */
static pipeline *parse_pipeline(token **p, char **err) {
    pipeline *pl = pipeline_new();
    int cap = 4;
    pl->cmds = (cmd **)xmalloc(sizeof(cmd *) * cap);
    int negate = 0;
    if (tok_kw(*p, "!")) {
        negate = 1;
        *p = (*p)->next;
    }
    cmd *first = parse_compound(p, err);
    if (!first) first = parse_command(p, err);
    if (!first) first = cmd_new();
    pl->cmds[0] = first;
    pl->ncmds = 1;
    if (negate) first->negate = 1;
    while (*p && (*p)->type == T_PIPE) {
        *p = (*p)->next;
        if (tok_is_end(*p) || (*p)->type == T_SEMI || (*p)->type == T_AMP) {
            set_err(err, "syntax error near unexpected token `|'");
            break;
        }
        if (pl->ncmds == cap) {
            cap *= 2;
            pl->cmds = (cmd **)xrealloc(pl->cmds, sizeof(cmd *) * cap);
        }
        cmd *c = parse_compound(p, err);
        if (!c) c = parse_command(p, err);
        pl->cmds[pl->ncmds++] = c ? c : cmd_new();
    }
    return pl;
}

static cmdlist *parse_list_until(token **p, char **err, const char *const *stops) {
    cmdlist *l = cmdlist_new();
    andor *tail = NULL;
    conj prev_conj = CONJ_NONE;
    for (;;) {
        while (*p && ((*p)->type == T_SEMI || (*p)->type == T_AMP)) *p = (*p)->next;
        token *t = *p;
        if (!t) break;
        if (t->type == T_DSEMI || t->type == T_SEMIAMP || t->type == T_DSEMIAMP)
            break; /* the `;;` / `;&` / `;;&` belongs to the enclosing case */
        if (tok_is_end(t)) break;
        if (t->type == T_RPAREN || t->type == T_RBRACE) break;
        if (stop_hit(t, stops)) break;
        if (t->type == T_PIPE || t->type == T_AND || t->type == T_OR) {
            set_err(err, "syntax error near unexpected token");
            break;
        }
        andor *a = andor_new();
        a->conj = prev_conj;
        a->pl = parse_pipeline(p, err);
        if (*err) {
            arc_release(a);
            break;
        }
        if (*p && (*p)->type == T_AMP) {
            a->background = 1;
            *p = (*p)->next;
        } else if (*p && (*p)->type == T_SEMI) {
            *p = (*p)->next;
        }
        if (tail) tail->next = a;
        else l->first = a;
        tail = a;
        prev_conj = CONJ_NONE;
        if (*p && ((*p)->type == T_AND || (*p)->type == T_OR)) {
            prev_conj = ((*p)->type == T_AND) ? CONJ_AND : CONJ_OR;
            *p = (*p)->next;
            continue;
        }
        if (!*p) break;
        if (tok_is_end(*p)) break;
        if ((*p)->type == T_RPAREN || (*p)->type == T_RBRACE) break;
        if (stop_hit(*p, stops)) break;
    }
    return l;
}

/* 断言下一个 token 是指定关键字，否则报“缺少 xxx”并置错误。
 * 不消费 token 时也要保证错误信息带位置。
 */
static void expect_kw(token **p, const char *kw, char **err) {
    if (tok_kw(*p, kw)) {
        *p = (*p)->next;
        return;
    }
    char msg[96];
    snprintf(msg, sizeof(msg), "syntax error: expected `%s'", kw);
    set_err(err, msg);
}

static const char *const STOPS_THEN[] = {"then", NULL};
static const char *const STOPS_IF_BODY[] = {"elif", "else", "fi", NULL};
static const char *const STOPS_DO[] = {"do", NULL};
static const char *const STOPS_DONE[] = {"done", NULL};
static const char *const STOPS_ESAC[] = {"esac", NULL};
static const char *const STOPS_FI[] = {"fi", NULL};

static cmd *parse_if_chain(token **p, char **err, int first_is_if) {
    (void)first_is_if;
    cmd *c = cmd_new();
    c->kind = CK_IF;
    *p = (*p)->next; /* `if` / `elif` */
    c->cond = parse_list_until(p, err, STOPS_THEN);
    expect_kw(p, "then", err);
    c->sub = parse_list_until(p, err, STOPS_IF_BODY);
    if (tok_kw(*p, "elif")) {
        cmd *inner = parse_if_chain(p, err, 0);
        if (inner) c->alt = wrap_single(inner);
        return c; /* the inner chain consumes the final `fi` */
    }
    if (tok_kw(*p, "else")) {
        *p = (*p)->next;
        c->alt = parse_list_until(p, err, STOPS_FI);
    }
    expect_kw(p, "fi", err);
    if (!*err) take_redirs(p, c, err); /* `if ...; fi > log' */
    return c;
}

/* while/until 循环：条件 cmdlist + do 体 + done。until 只是把条件结果取反，
 * 节点里用同一结构表示。
 */
static cmd *parse_loop(token **p, char **err, int until) {
    cmd *c = cmd_new();
    c->kind = until ? CK_UNTIL : CK_WHILE;
    *p = (*p)->next; /* while / until */
    c->cond = parse_list_until(p, err, STOPS_DO);
    expect_kw(p, "do", err);
    c->sub = parse_list_until(p, err, STOPS_DONE);
    expect_kw(p, "done", err);
    if (!*err) take_redirs(p, c, err); /* `while ...; done < file' */
    return c;
}

/* Split the header of `for ((init; cond; incr))` on its two top-level
 * semicolons. Parentheses and quotes inside an expression do not count, so
 * `for ((i=0; i<(n); i++))` keeps its pieces intact. */
static void split_for_header(const char *body, char **init, char **cond, char **incr) {
    const char *parts[2] = {NULL, NULL};
    size_t lens[2] = {0, 0};
    int found = 0;
    int depth = 0;
    const char *start = body;
    for (const char *p = body;; p++) {
        char c = *p;
        if (c == '(') depth++;
        else if (c == ')') {
            if (depth) depth--;
        } else if (c == '\\' && p[1]) {
            p++;
            continue;
        } else if (c == ';' && depth == 0) {
            if (found < 2) {
                parts[found] = start;
                lens[found] = (size_t)(p - start);
                found++;
            }
            start = p + 1;
        } else if (!c) {
            break;
        }
    }
    if (found < 2) { /* not a three-part header: treat it as a condition only */
        *init = xstrdup("");
        *cond = xstrndup(body, strlen(body));
        *incr = xstrdup("");
        return;
    }
    *init = xstrndup(parts[0], lens[0]);
    *cond = xstrndup(parts[1], lens[1]);
    *incr = xstrndup(start, strlen(start));
}

/* for 语句：支持 `for name in words` 与 `for ((init;cond;incr))`。
 * 缺少 do/done 时报错，已建节点释放。
 */
static cmd *parse_for(token **p, char **err) {
    *p = (*p)->next; /* for */
    if (*p && (*p)->type == T_ARITH) {
        cmd *c = cmd_new();
        c->kind = CK_FOR;
        split_for_header((*p)->arith ? (*p)->arith : "", &c->for_init, &c->for_cond,
                         &c->for_incr);
        *p = (*p)->next;
        while (*p && (*p)->type == T_SEMI) *p = (*p)->next;
        expect_kw(p, "do", err);
        c->sub = parse_list_until(p, err, STOPS_DONE);
        expect_kw(p, "done", err);
        if (!*err) take_redirs(p, c, err);
        return c;
    }
    if (!*p || (*p)->type != T_WORD) {
        set_err(err, "syntax error near `for'");
        return cmd_new();
    }
    cmd *c = cmd_new();
    c->kind = CK_FOR;
    c->for_var = xstrdup((*p)->w->segs ? ((*p)->w->segs->text ? (*p)->w->segs->text : "") : "");
    *p = (*p)->next;
    if (tok_kw(*p, "in")) {
        *p = (*p)->next;
        word *head = NULL;
        while (*p && (*p)->type == T_WORD) {
            word *w = (*p)->w;
            (*p)->w = NULL;
            append_word(&head, w);
            *p = (*p)->next;
        }
        c->for_words = head;
    }
    while (*p && ((*p)->type == T_SEMI)) *p = (*p)->next;
    expect_kw(p, "do", err);
    c->sub = parse_list_until(p, err, STOPS_DONE);
    expect_kw(p, "done", err);
    if (!*err) take_redirs(p, c, err); /* `for ...; done > log' */
    return c;
}

/* case 语句：主题词 + 若干 `模式) 语句;;` 分支。模式里的 | 表示多选，
 * 分支终止符支持 ;; ;& ;;&。
 */
static cmd *parse_case(token **p, char **err) {
    *p = (*p)->next; /* case */
    cmd *c = cmd_new();
    c->kind = CK_CASE;
    if (*p && (*p)->type == T_WORD) {
        c->case_word = (*p)->w;
        (*p)->w = NULL;
        *p = (*p)->next;
    } else {
        set_err(err, "syntax error near `case'");
        return c;
    }
    expect_kw(p, "in", err);
    case_item *tail = NULL;
    for (;;) {
        while (*p && ((*p)->type == T_SEMI || (*p)->type == T_DSEMI ||
                      (*p)->type == T_SEMIAMP || (*p)->type == T_DSEMIAMP))
            *p = (*p)->next;
        if (!*p || tok_is_end(*p)) {
            set_err(err, "syntax error: unexpected end of file while looking for `esac'");
            break;
        }
        if (tok_kw(*p, "esac")) {
            *p = (*p)->next;
            break;
        }
        if ((*p)->type == T_LPAREN) *p = (*p)->next; /* optional '(' */
        case_item *ci = case_item_new();
        word *pats = NULL;
        for (;;) {
            if (!*p || (*p)->type != T_WORD) {
                set_err(err, "syntax error near `case' pattern");
                break;
            }
            word *w = (*p)->w;
            (*p)->w = NULL;
            append_word(&pats, w);
            *p = (*p)->next;
            if (*p && (*p)->type == T_PIPE) {
                *p = (*p)->next;
                continue;
            }
            break;
        }
        ci->pats = pats;
        if (*p && (*p)->type == T_RPAREN) *p = (*p)->next;
        else set_err(err, "syntax error near `)' in case pattern");
        ci->body = parse_list_until(p, err, STOPS_ESAC);
        if (tail) tail->next = ci;
        else c->items = ci;
        tail = ci;
        if (*p && ((*p)->type == T_DSEMI || (*p)->type == T_SEMIAMP ||
                   (*p)->type == T_DSEMIAMP)) {
            ci->term = ((*p)->type == T_SEMIAMP) ? 1 : ((*p)->type == T_DSEMIAMP) ? 2 : 0;
            *p = (*p)->next;
            continue;
        }
        if (!*p) {
            set_err(err, "syntax error: unexpected end of file while looking for `esac'");
            break;
        }
        if (tok_kw(*p, "esac")) {
            *p = (*p)->next;
            break;
        }
        if (*err) break;
        if (tok_is_end(*p)) {
            set_err(err, "syntax error: unexpected end of file while looking for `esac'");
            break;
        }
    }
    return c;
}

static cmd *parse_compound(token **p, char **err) {
    token *t = *p;
    if (!t) return NULL;
    if (tok_kw(t, "if")) return parse_if_chain(p, err, 1);
    if (tok_kw(t, "while")) return parse_loop(p, err, 0);
    if (tok_kw(t, "until")) return parse_loop(p, err, 1);
    if (tok_kw(t, "for")) return parse_for(p, err);
    if (tok_kw(t, "case")) return parse_case(p, err);
    return NULL;
}

/* 语法分析总入口：token 链表 → cmdlist。空输入返回空表；出错时释放整棵树
 * 并通过 err 返回带位置的错误信息。
 */
cmdlist *parse_list(token *t, char **err) {
    token *cur = t;
    cmdlist *l = parse_list_until(&cur, err, NULL);
    if (l && cur && cur->type != T_EOF) {
        /* `echo a ;; echo b` or a stray `;&` must not silently drop the rest
           of the line: the shell has no enclosing case/loop to own it. */
        set_err(err, "syntax error near unexpected token");
        cmdlist_free(l);
        return NULL;
    }
    return l;
}
