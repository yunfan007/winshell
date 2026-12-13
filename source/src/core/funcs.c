/* ============================================================================
 * funcs.c — shell 函数：定义、调用帧、local 快照与 return 展开
 *
 * 函数体是以 ARC 句柄保存的 cmdlist，重复定义同名函数会恰好释放旧体一次。
 * 每次调用压入一个帧：local 在覆盖变量前先快照旧值，函数返回时按相反顺序
 * 回放快照，于是局部变量对调用者不可见——这正是 bash 的行为。
 *
 * 约定
 *   - return 只设置当前帧的返回码并中止本层执行，不直接退出进程；
 *   - 帧必须成对 push/pop，错误路径也要 pop，否则变量表会泄漏快照；
 *   - 递归深度有上限，超过时报“递归过深”而不是爆栈。
 * ==========================================================================*/
#include "shell.h"

/* Function calls recurse through exec_cmdlist and C stack frames; cap the
   depth so a missing base case reports an error instead of overflowing the
   thread stack. 200 is far beyond practical scripts and still safe. */
#define MAX_FUNCTION_DEPTH 200

void func_init(functab *ft) {
    ft->items = NULL;
    ft->count = 0;
    ft->cap = 0;
}

void func_free(functab *ft) {
    for (size_t i = 0; i < ft->count; i++) {
        xfree(ft->items[i].name);
        cmdlist_release(ft->items[i].body);
    }
    if (ft->items) xfree(ft->items);
    func_init(ft);
}

shell_func *func_find(functab *ft, const char *name) {
    if (!name) return NULL;
    for (size_t i = 0; i < ft->count; i++)
        if (!strcmp(ft->items[i].name, name)) return &ft->items[i];
    return NULL;
}

void func_set(functab *ft, const char *name, cmdlist *body) {
    shell_func *f = func_find(ft, name);
    if (f) {
        cmdlist_release(f->body);
        f->body = body;
        return;
    }
    if (ft->count == ft->cap) {
        ft->cap = ft->cap ? ft->cap * 2 : 8;
        ft->items = (shell_func *)xrealloc(ft->items, ft->cap * sizeof(shell_func));
    }
    ft->items[ft->count].name = xstrdup(name);
    ft->items[ft->count].body = body;
    ft->count++;
}

void func_unset(functab *ft, const char *name) {
    for (size_t i = 0; i < ft->count; i++) {
        if (strcmp(ft->items[i].name, name)) continue;
        xfree(ft->items[i].name);
        cmdlist_release(ft->items[i].body);
        memmove(&ft->items[i], &ft->items[i + 1], (ft->count - i - 1) * sizeof(shell_func));
        ft->count--;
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
}

/* Snapshot the current value/attributes of `name` so the assignment that
   follows can be undone. Several `local`s in one call append to one frame. */
void frame_note(shell *sh, const char *name) {
    if (sh->nframes <= 0) return;
    varframe *f = &sh->frames[sh->nframes - 1];
    if (f->count == f->cap) {
        f->cap = f->cap ? f->cap * 2 : 8;
        f->items = (var_saved *)xrealloc(f->items, f->cap * sizeof(var_saved));
    }
    var_saved *sv = &f->items[f->count++];
    memset(sv, 0, sizeof(*sv));
    var_snapshot(&sh->vars, name, sv);
    if (!sv->name) sv->name = xstrdup(name);
}

void frame_pop(shell *sh) {
    if (sh->nframes <= 0) return;
    varframe *f = &sh->frames[--sh->nframes];
    /* restore in reverse: an inner `local x` after an outer `local x` must put
       the outer value back, not the pre-call one */
    while (f->count > 0) {
        var_saved *sv = &f->items[--f->count];
        var_restore(&sh->vars, sv);
        if (sv->name) xfree(sv->name);
        if (sv->value) xfree(sv->value);
        sv->name = NULL;
        sv->value = NULL;
    }
    if (f->items) xfree(f->items);
    f->items = NULL;
    f->cap = 0;
}

/* ------------------------------------------------------------- call frame */

int shell_call_function(shell *sh, shell_func *fn, int argc, char **argv,
                        HANDLE in, HANDLE outh, HANDLE errh) {
    if (!fn || !fn->body) return 1;
    if (sh->in_function >= MAX_FUNCTION_DEPTH) {
        errf("%s: 函数递归过深（上限 %d 层）\n", fn->name ? fn->name : "function",
             MAX_FUNCTION_DEPTH);
        return 1;
    }
    /* the body may itself define functions, which reallocates the table and
       invalidates `fn`, so keep our own reference to the body */
    cmdlist *body = arc_retain_as(cmdlist, fn->body);
    strvec saved_args = sh->args;
    sv_init(&sh->args);
    for (int i = 1; i < argc; i++) sv_push(&sh->args, argv[i]);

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

    sv_free(&sh->args);
    sh->args = saved_args;
    arc_release(body);
    return status;
}
