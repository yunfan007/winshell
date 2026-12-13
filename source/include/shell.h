/* ============================================================================
 * shell.h — shell 运行时的公共类型与模块接口
 *
 * 这里集中定义：token/AST（word、pipeline、cmdlist、redir）、shell 状态
 * （变量、函数、别名、作业、选项）、applet 与内建签名、各 core 模块的
 * 入口。原则是“谁拥有谁释放”写清楚：AST 节点是 ARC 对象，字符串归
 * 所在结构体，HANDLE 走 handle.c 的受管包装。
 *
 * 新增命令时只需要在这里声明 applet 入口，并在 registry.c 注册。
 * ==========================================================================*/
#ifndef SHELL_H
#define SHELL_H

#include "ws.h"
#include "arc.h"

/* ------------------------------------------------------------ variables */
typedef struct {
    char *name;
    char *value;
    int exported;
    int readonly;
} var;

typedef struct {
    var *items;
    size_t count;
    size_t cap;
} varset;

typedef struct {
    char *name;
    char *value;
    int had;
    int exported;
} var_saved;

void vars_init(varset *vs);
void vars_free(varset *vs);
const char *var_get(varset *vs, const char *name);
int var_set(varset *vs, const char *name, const char *value);
int var_set_exported(varset *vs, const char *name, const char *value, int exported);
/* 不做标识符校验的版本：仅用于导入 Windows 环境块（如 ProgramFiles(x86)）。 */
int var_set_exported_raw(varset *vs, const char *name, const char *value, int exported);
int var_export(varset *vs, const char *name);
int var_unset(varset *vs, const char *name);
int var_snapshot(varset *vs, const char *name, var_saved *out);
void var_restore(varset *vs, var_saved *sv);
char **vars_build_env(varset *vs, size_t *count);
int valid_name(const char *name);

/* ---------------------------------------------------------------- words */
typedef enum { SEG_LIT, SEG_PARAM, SEG_CMDSUB, SEG_TILDE, SEG_ARITH } segkind;

typedef struct wseg {
    arc_hdr h; /* ARC header must stay first: the handle is the object address */
    struct wseg *next;
    segkind kind;
    char *text;
    int quoted;
} wseg;

typedef struct word {
    arc_hdr h;
    struct word *next;
    wseg *segs;
    wseg *tail;
} word;

word *word_new(void);
void word_free(word *w); /* releases the whole sibling chain */
void word_add_seg(word *w, segkind kind, const char *text, int quoted);
void word_add_lit(word *w, const char *s, size_t n, int quoted);

/* ------------------------------------------------------------------ ast */
typedef enum {
    R_IN,
    R_OUT,
    R_APPEND,
    R_ERR,
    R_ERR_APPEND,
    R_BOTH,
    R_DUP,
    R_HEREDOC,
    R_HERESTR
} redirkind;

typedef struct redirect {
    arc_hdr h;
    struct redirect *next;
    redirkind kind;
    int fd;
    int target_fd;
    word *target;
    char *heredoc;  /* body text of a << here document (owned) */
    int hd_quoted;  /* delimiter was quoted: keep the body verbatim */
} redirect;

typedef struct cmdlist cmdlist;

/* Compound commands: `if`, `while`, `until`, `for`, `case`, `( )`, `{ }` and
   function definitions all become one cmd node, so the executor walks a single
   shape and every node still owns its children through one scan hook. */
typedef enum {
    CK_SIMPLE,
    CK_SUBSHELL,
    CK_GROUP,
    CK_IF,
    CK_WHILE,
    CK_UNTIL,
    CK_FOR,
    CK_CASE,
    CK_FUNCDEF,
    CK_ARITH /* (( expression )) as a command */
} cmdkind;

typedef struct case_item {
    arc_hdr h;
    struct case_item *next;
    word *pats;      /* alternatives, separated by `|` in the source */
    cmdlist *body;
    int term;        /* 0 = ;;, 1 = ;&, 2 = ;;& */
} case_item;

typedef struct cmd {
    arc_hdr h;
    cmdkind kind;
    word *assigns;
    word *argv;
    redirect *redirs;
    int argc;
    cmdlist *sub;    /* subshell/group body, `then` body, loop body */
    cmdlist *cond;   /* if/while/until condition */
    cmdlist *alt;    /* else branch */
    word *case_word; /* subject of `case` */
    case_item *items;
    char *fn_name;   /* name of a function definition (owned) */
    char *for_var;   /* loop variable of `for` (owned) */
    word *for_words; /* `in` list; NULL means "$@" */
    char *arith;     /* `(( expr ))` body, or the header of a C-style `for` */
    char *for_init;  /* C-style `for ((init; cond; incr))` (owned strings) */
    char *for_cond;
    char *for_incr;
    int negate;      /* pipeline was prefixed with `!` */
} cmd;

typedef struct pipeline {
    arc_hdr h;
    struct pipeline *next;
    cmd **cmds;
    int ncmds;
} pipeline;

typedef enum { CONJ_NONE, CONJ_AND, CONJ_OR } conj;

typedef struct andor {
    arc_hdr h;
    struct andor *next;
    pipeline *pl;
    conj conj;
    int background;
} andor;

struct cmdlist {
    arc_hdr h;
    andor *first;
};

/* AST constructors: every node is a reference counted handle (arc.h) */
cmd *cmd_new(void);
cmdlist *cmdlist_new(void);
redirect *redir_new(void);
pipeline *pipeline_new(void);
andor *andor_new(void);

/* releasing a node releases its whole owned subgraph */
void cmdlist_retain(cmdlist *l);
void cmdlist_release(cmdlist *l);

/* ------------------------------------------------------------- functions */
/* `f() { ...; }` keeps the body as an AST handle; `local` pushes saved values
   onto a per-call frame that is replayed backwards when the call returns. */
typedef struct {
    char *name;
    cmdlist *body; /* strong handle */
} shell_func;

typedef struct {
    shell_func *items;
    size_t count;
    size_t cap;
} functab;

typedef struct {
    var_saved *items;
    size_t count;
    size_t cap;
} varframe;

/* ---------------------------------------------------------------- shell */
struct job;

typedef struct shell {
    arc_hdr h; /* must stay first */
    varset vars;
    varset aliases;
    functab funcs;
    varframe *frames; /* one per active function call */
    int nframes;
    int capframes;
    int in_function;
    int source_depth;  /* `source`/`.` nesting; a sourced file may use `return' */
    int loop_depth;    /* number of enclosing loops, for break/continue */
    int break_count;   /* how many loops to leave (0 = none pending) */
    int continue_count;
    int return_flag;   /* `return` asked to unwind the current function */
    int return_status;
    int last_status;
    int last_bg_pid;
    int pid;
    int interactive;
    int exit_requested;
    int exit_code;
    int trace;
    int errexit;
    int errexit_suppress; /* >0: 处于 if/while 条件、! 或 && / || 左侧，set -e 不触发 */
    int pipefail;
    int nounset; /* set -u: expanding an unset parameter is fatal */
    int cmdsub_seen; /* an unquoted/quoted $( ) ran in this simple command */
    int noexec;
    int lineno;
    int parse_error;
    char *script_name;
    strvec args;      /* $1..$n */
    strvec history;
    HANDLE extra_fds[16]; /* exec 3>file / 3>&1 之类的高位描述符 */
    struct job *jobs; /* strong: the shell owns its job chain */
    /* Non-NULL only for a background job: `kill` sets it and long-running
       applets (sleep, pause) return early, so the job thread unwinds and frees
       its own AST instead of being killed inside the allocator. */
    volatile LONG *cancel;
} shell;

/* the process-wide shell instance, so applets can run sub-commands */
/* per-thread: a background job runs in its own cloned shell, so applets that
   look up the current shell must not see the main thread's pointer */
extern __declspec(thread) shell *g_shell;

/* ------------------------------------------------------------ tokenizer */
typedef enum {
    T_EOF,
    T_WORD,
    T_PIPE,
    T_AND,
    T_OR,
    T_SEMI,
    T_AMP,
    T_LPAREN,
    T_RPAREN,
    T_LBRACE,
    T_RBRACE,
    T_DSEMI, /* ;; of a case arm */
    T_SEMIAMP,  /* ;&  — run the next arm unconditionally */
    T_DSEMIAMP, /* ;;& — keep testing the following patterns */
    T_REDIR,
    T_ARITH /* (( ... )) captured whole, the header of a C-style for included */
} toktype;

typedef struct token {
    arc_hdr h;
    struct token *next;
    toktype type;
    word *w;
    redirkind rkind;
    int fd;
    int target_fd;
    char *heredoc; /* body collected for a << redirect (owned) */
    char *hd_delim; /* delimiter word of a << redirect (owned) */
    int hd_quoted;
    char *arith; /* body of a (( ... )) token (owned) */
} token;

token *token_new(toktype type);
token *lex_line(const char *line, char **errmsg);
void token_free(token *t);

cmdlist *parse_list(token *t, char **errmsg);
void cmdlist_free(cmdlist *l);
void pipeline_free(pipeline *p);

/* -------------------------------------------------------------- expand */
int expand_word(shell *sh, word *w, strvec *out);
/* Expansion used for assignment arguments of `local` / `export`: parameters,
   command substitution and arithmetic expand, but field splitting and globbing
   are suppressed, as POSIX requires for assignment words. */
int expand_word_nosplit(shell *sh, word *w, strvec *out);
char *expand_word_single(shell *sh, word *w);
int expand_assign(shell *sh, word *w, char **name, char **value);
char *param_expand_text(shell *sh, const char *text);
char *shell_expand_text(shell *sh, const char *text); /* no split, no glob */

/* arithmetic: $(( )) and (( )) */
int arith_eval(shell *sh, const char *text, long long *out);
int arith_eval_depth(shell *sh, const char *text, long long *out, int depth);

/* POSIX shell patterns, shared by ${v#pat}, case and [[ ]]'s absence of regex */
int sh_pat_match(const char *pat, const char *s);
int sh_pat_prefix(const char *pat, const char *s, int longest);
int sh_pat_suffix(const char *pat, const char *s, int longest);
int sh_pat_search(const char *pat, const char *s, size_t *at, size_t *len);

/* ------------------------------------------------------------- functions */
void func_init(functab *ft);
void func_free(functab *ft);
shell_func *func_find(functab *ft, const char *name);
void func_set(functab *ft, const char *name, cmdlist *body); /* takes ownership */
void func_unset(functab *ft, const char *name);
int shell_call_function(shell *sh, shell_func *fn, int argc, char **argv,
                        HANDLE in, HANDLE outh, HANDLE errh);
void frame_push(shell *sh);
void frame_pop(shell *sh);
void frame_note(shell *sh, const char *name); /* remember a value before `local` sets it */

/* --------------------------------------------------------------- execute */
int shell_exec_line(shell *sh, const char *line);
int exec_cmdlist(shell *sh, cmdlist *l);
int shell_run_string(shell *parent, const char *text, int argc, char **argv);
int cmd_run_simple(shell *sh, cmd *c, HANDLE in, HANDLE outh, HANDLE errh,
                   int *is_builtin);
int spawn_external(shell *sh, char **argv, HANDLE in, HANDLE outh, HANDLE errh,
                   int wait, DWORD *pid_out, HANDLE *proc_out);
/* A shell is a reference counted handle too. shell_new returns count 1 and
   shell_free drops that reference; clones add their own reference instead of
   copying state blindly. */
shell *shell_new(int interactive);
void shell_init(shell *sh, int interactive); /* only on a fresh shell_new result */
void shell_free(shell *sh);                  /* arc_release, NULL-safe */
/* Deep-ish copy: variables, aliases, functions, arguments and options are
   duplicated; jobs and call frames are not inherited.  Used by pipelines,
   `( list )` and command substitution, each of which must not leak state back
   into the parent shell. */
shell *shell_clone(shell *src);
char *find_executable(shell *sh, const char *name);
int builtin_lookup(const char *name);
int builtin_run(shell *sh, int argc, char **argv);
/* builtin living in core\sudo.c so builtins.c stays readable */
int bi_sudo(shell *sh, int argc, char **argv);
int bi_su(shell *sh, int argc, char **argv);

/* ------------------------------------------------------------- registry */
typedef int (*applet_fn)(int argc, char **argv);
typedef int (*builtin_fn)(shell *sh, int argc, char **argv);

typedef struct {
    const char *name;
    applet_fn fn;
    const char *summary;
} applet_def;

const applet_def *applet_lookup(const char *name);
const applet_def *applet_table(size_t *count);
size_t builtin_count(void);
const char *builtin_name_at(size_t i);

/* -------------------------------------------------------- manual pages */
/* One record per command; `help` reads the summary, `man` prints the page.
   See src/core/man.c for the table itself. */
typedef struct {
    const char *name;
    const char *summary;
    const char *usage;
    const char *desc;
    const char *opts;
    const char *diff;
    const char *see;
} ws_doc;

size_t ws_doc_count(void);
const ws_doc *ws_doc_find(const char *name);
const char *ws_doc_summary(const char *name); /* NULL when undocumented */
void ws_doc_usage(const char *name);          /* the shared --help output */
void ws_doc_print(const ws_doc *d);
int ws_doc_grep(const char *word);
int ws_doc_verify(void);

/* applet helpers */
int read_stdin_all(strbuf *sb);
char *read_file_all(const char *prog, const char *path, size_t *len_out);
int open_input(const char *prog, const char *path, HANDLE *h);
int split_lines(char *data, size_t len, strvec *out); /* in-place, strips \r */

/* sub-execution used by $(...) and eval */
int shell_capture(shell *sh, const char *text, char **out);
int shell_eval_string(shell *sh, const char *text);
/* Shutdown gate: background jobs are threads in this process, so the cycle
   collector must not run until they have stopped touching the object graph.
   1 = idle, 0 = still busy when the timeout expired. */
int ws_wait_background(DWORD ms);
/* Called after a background thread had to be terminated: it will never run its
   own bookkeeping, so the gate is decremented from here instead. */
void ws_bg_abandoned(void);
/* job control
 * A job is a handle owned by its shell (shell->jobs is a strong edge). The
 * back edge job->owner is weak on purpose: a job must be able to reach the
 * shell that spawned it without keeping it alive, which is exactly the
 * parent-strong / child-weak rule that keeps this graph acyclic. */
typedef struct job {
    arc_hdr h;
    struct job *next;
    wref *owner; /* weak: the shell this job belongs to */
    int id;
    DWORD pid;
    HANDLE proc;
    int is_thread;
    char *cmdline;
    int done;
    int status;
    volatile LONG *cancel; /* set by kill: cooperative stop for in-process applets */
    void *thread_ctx;      /* bgctx owned by the worker thread, for kill cleanup */
} job;

/* Kill a thread-backed job that refused cooperative cancellation: reclaim the
   bgctx/AST that TerminateThread() prevented the worker from freeing. */
void ws_bg_abandon_job(job *j);

job *job_add(shell *sh, DWORD pid, HANDLE proc, const char *cmdline);
void job_unlink(shell *sh, job *j); /* drop one job from the chain, release it */
shell *job_owner(job *j);           /* strong handle or NULL once the shell died */
void job_reap(shell *sh, int block_all);
void job_list(shell *sh);
int job_wait_id(shell *sh, int id, int *status);

#endif /* SHELL_H */

