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
typedef struct var {
    arc_hdr h;       /* counted variable entry: strings are ARC handles too */
    arc_str *name;
    arc_str *value;  /* NULL when the variable is unset/exported-only;
                        for a nameref, holds the referenced name (or NULL) */
    int exported;
    int readonly;
    int nameref;     /* declare -n / local -n: value names the target variable */
    int integer;     /* declare -i: assignments evaluate arithmetic expressions */
    int lower;       /* declare -l: assignments are ASCII-lowercased */
    int upper;       /* declare -u: assignments are ASCII-uppercased */
    int trace;       /* declare -t: trace attribute (recorded by declare -p) */
    int array;       /* 0 scalar, 1 indexed (-a), 2 associative (-A) */
    int array_init;  /* array base explicitly assigned, even when empty () */
} var;

typedef struct {
    var **items;     /* each element is a strong var handle */
    size_t count;
    size_t cap;
} varset;

typedef struct var_saved {
    arc_hdr h;
    arc_str *name;
    arc_str *value;
    int had;
    int exported;
    int readonly;
    int nameref;
    int integer;
    int lower;
    int upper;
    int trace;
    int array;
    int array_init;
} var_saved;

/* Variable table error codes (all negative so `< 0` still means failure). */
enum {
    VAR_OK = 0,
    VAR_ERR_READONLY = -1,
    VAR_ERR_NAME = -2,
    VAR_ERR_REF = -3,
    VAR_ERR_CIRCULAR = -4,
    VAR_ERR_ARITH = -5,
    VAR_ERR_IDX_TO_ASSOC = -6,
    VAR_ERR_ASSOC_TO_IDX = -7,
    VAR_ERR_ARRAY_CLEAR = -8
};

/* Attribute bits shared by the declaration helpers. */
enum {
    VAR_F_EXPORTED = 1,
    VAR_F_READONLY = 2,
    VAR_F_NAMEREF = 4,
    VAR_F_INTEGER = 8,
    VAR_F_LOWER = 16,
    VAR_F_UPPER = 32,
    VAR_F_TRACE = 64,
    VAR_F_INDEXED = 128,
    VAR_F_ASSOC = 256
};

#define VAR_NAME_MAX 1024

void vars_init(varset *vs);
void vars_free(varset *vs);
const char *var_get(varset *vs, const char *name);
/* Exact entry value without following a nameref; used by `${!ref}`/`declare -p`. */
const char *var_get_raw(varset *vs, const char *name);
int var_is_nameref(varset *vs, const char *name);
int var_is_readonly(varset *vs, const char *name);
/* Set/clear the readonly flag on the resolved variable (array marker/base). */
void var_set_readonly_flag(varset *vs, const char *name, int ro);
int var_set(varset *vs, const char *name, const char *value);
int var_set_exported(varset *vs, const char *name, const char *value, int exported);
/* 不做标识符校验的版本：仅用于导入 Windows 环境块（如 ProgramFiles(x86)）。 */
int var_set_exported_raw(varset *vs, const char *name, const char *value, int exported);
int var_export(varset *vs, const char *name);
int var_unexport(varset *vs, const char *name);
int var_mark_readonly(varset *vs, const char *name, const char *value, int has_value);
int var_unset(varset *vs, const char *name);
int var_unset_n(varset *vs, const char *name);
/* Attribute inspection/clearing follows nameref targets; returns VAR_F_* bits. */
int var_attr_mask(varset *vs, const char *name);
int var_clear_attrs(varset *vs, const char *name, int attrs);
/* Resolve nameref chains; returns 0 (in `out`), 1 (empty nameref), or -1. */
int var_resolve_name(varset *vs, const char *name, char *out, size_t outsz);
/* Declaration helper for `declare`/`typeset`/`local`; attrs are VAR_F_* bits. */
int var_declare(varset *vs, const char *name, const char *value, int has_value, int attrs);
/* Fresh exact local definition replacing the current visible entry (caller
 * must have snapshotted it into the function frame first). */
int var_declare_fresh(varset *vs, const char *name, const char *value,
                      int has_value, int attrs);
/* Unconditional exact copy used by shell_clone / frame restoration. */
void var_copy_entry(varset *vs, const char *name, const char *value, int has_value,
                    int exported, int readonly, int nameref,
                    int integer, int lower, int upper, int trace,
                    int array, int array_init);
int var_valid_ref_target(const char *name);
/* Array base metadata: 0 scalar/unknown, 1 indexed (-a), 2 associative (-A).
   Follows a nameref target and infers 1 for legacy elements without a marker. */
int var_array_kind(varset *vs, const char *name);
/* Ensure `name` is an array base of `kind` (converting a plain scalar value to
   element 0 when needed). Returns the effective kind (1/2) or negative error. */
int var_array_ensure(varset *vs, const char *name, int kind);
void var_array_mark_init(varset *vs, const char *name);
/* Clear all elements of an array base while keeping/recreating the marker and
   marking it initialized (a=() / a=(...)). */
int var_array_reset(varset *vs, const char *name, int kind);
/* Unconditionally remove every base[...] element (used by frame restore). */
void var_drop_elements(varset *vs, const char *base);
const char *var_error_reason(int rc);
/* 返回新的强句柄；调用方用完 arc_release。 */
var_saved *var_snapshot(varset *vs, const char *name);
void var_restore(varset *vs, var_saved *sv);
char **vars_build_env(varset *vs, size_t *count);
int valid_name(const char *name);

/* ---------------------------------------------------------------- words */
typedef enum {
    SEG_LIT,
    SEG_PARAM,
    SEG_CMDSUB,
    SEG_TILDE,
    SEG_ARITH,
    SEG_PROCSUB_IN,  /* <(list): consumer reads the pipe */
    SEG_PROCSUB_OUT  /* >(list): consumer writes the pipe */
} segkind;

typedef struct wseg {
    arc_hdr h; /* ARC header must stay first: the handle is the object address */
    struct wseg *next;
    segkind kind;
    arc_str *text;
    int quoted;
} wseg;

typedef struct word {
    arc_hdr h;
    struct word *next;
    wseg *segs;
    wseg *tail;
    /* `arr=(one two "three four")`: the LHS is kept in segs ("arr=" or
       "arr+=") and the element words are linked here.  Only set by the
       lexer for compound array assignments. */
    struct word *arr_elems;
    /* `[key]=value` element inside a compound array literal: the subscript
       word (expanded, then arithmetic-evaluated for indexed arrays). */
    struct word *arr_key;
    int arr_lit;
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
    R_CLOBBER, /* >| : truncate even under noclobber */
    R_RDWR,    /* <> : open for reading and writing, create if absent */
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
    arc_str *heredoc; /* body text of a << here document */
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
    CK_ARITH, /* (( expression )) as a command */
    CK_COND   /* [[ expression ]] */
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
    arc_str *fn_name;   /* name of a function definition */
    arc_str *for_var;   /* loop variable of `for` */
    word *for_words; /* `in` list; NULL means "$@" */
    arc_str *arith;     /* `(( expr ))` body, or the header of a C-style `for` */
    arc_str *cond_expr; /* `[[ expression ]]` 的原文 */
    arc_str *for_init;  /* C-style `for ((init; cond; incr))` */
    arc_str *for_cond;
    arc_str *for_incr;
    int negate;      /* pipeline was prefixed with `!` */
} cmd;

typedef struct pipeline {
    arc_hdr h;
    struct pipeline *next;
    arc_array *cmds; /* array of strong cmd handles */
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
typedef struct shell_func {
    arc_hdr h;
    arc_str *name;
    cmdlist *body; /* strong handle, released by the func's scan hook */
} shell_func;

typedef struct {
    shell_func **items; /* each element is a strong shell_func handle */
    size_t count;
    size_t cap;
} functab;

typedef struct {
    var_saved **items; /* each element is a strong var_saved handle */
    size_t count;
    size_t cap;
    strvec locals;     /* local base names; array elements cleaned up on pop */
} varframe;

/* ----------------------------------------------------------- completion */

typedef enum {
    COMP_SPEC_CMD = 0, /* complete ... 命令名 */
    COMP_SPEC_DEFAULT, /* complete -D：没有专属规格时使用 */
    COMP_SPEC_EMPTY,   /* complete -E：空命令行 */
    COMP_SPEC_INITIAL  /* complete -I：命令位置的首个词 */
} compspec_kind;

enum {
    COMP_ACT_ALIAS = 1u << 0,
    COMP_ACT_BUILTIN = 1u << 1,
    COMP_ACT_COMMAND = 1u << 2,
    COMP_ACT_DIRECTORY = 1u << 3,
    COMP_ACT_FILE = 1u << 4,
    COMP_ACT_VARIABLE = 1u << 5,
    COMP_ACT_FUNCTION = 1u << 6,
    COMP_ACT_KEYWORD = 1u << 7,
    COMP_ACT_EXPORT = 1u << 8
};

enum {
    COMP_OPT_NOSPACE = 1u << 0,
    COMP_OPT_DEFAULT = 1u << 1,
    COMP_OPT_FILENAMES = 1u << 2,
    COMP_OPT_NOSORT = 1u << 3,
    COMP_OPT_BASHDEFAULT = 1u << 4,
    COMP_OPT_DIRNAMES = 1u << 5,
    COMP_OPT_PLUSDIRS = 1u << 6,
    COMP_OPT_FULLQUOTE = 1u << 7,
    COMP_OPT_NOQUOTE = 1u << 8
};

typedef struct compspec {
    struct compspec *next;
    compspec_kind kind;
    char *command; /* kind == COMP_SPEC_CMD 时的命令名 */
    unsigned actions;
    unsigned options;
    char *glob;       /* -G：通配模式，ws_glob 展开 */
    char *words;      /* -W */
    char *function;   /* -F */
    char *command_c;  /* -C */
    char *prefix;     /* -P */
    char *suffix;     /* -S */
    char *filter;     /* -X */
} compspec;

/* ---------------------------------------------------------------- shell */
struct job;
struct procsub;
struct hash_entry;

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
    int noclobber; /* set -C: `>` refuses to truncate an existing file */
    int nullglob;  /* shopt -s nullglob: unmatched patterns vanish */
    int cmdsub_seen; /* an unquoted/quoted $( ) ran in this simple command */
    int noexec;
    int lineno;
    int parse_error;
    arc_str *script_name;
    arc_array *args;      /* astrvec of arc_str: $1..$n */
    arc_array *history;   /* astrvec of arc_str */
    ws_handle *extra_fds[16]; /* exec 3>file / 3>&1 之类的高位描述符 */
    struct job *jobs; /* strong: the shell owns its job chain */
    struct procsub *procsubs; /* strong: process substitutions owned by the current scope */
    struct hash_entry *hashes; /* strong: command path cache chain */
    arc_str *hash_path;        /* PATH snapshot that the cache belongs to */
    /* Non-NULL only for a background job: `kill` sets it and long-running
       applets (sleep, pause) return early, so the job thread unwinds and frees
       its own AST instead of being killed inside the allocator. */
    arc_flag *cancel;
    int getopts_sub;    /* getopts：当前参数簇里下一个选项字符的下标 */
    int getopts_argidx; /* getopts：sub 所属的 OPTIND 值，OPTIND 被外部改动时复位 */
    compspec *comps;    /* complete 注册表：按命令名/默认规格的链表 */
    int comp_active;    /* 正在执行补全钩子，compopt 可改当前补全选项 */
    unsigned comp_active_opts;
    unsigned comp_result_opts; /* 钩子返回后生效的补全选项（含 compopt 修改） */
} shell;

/* the process-wide shell instance, so applets can run sub-commands */
/* per-thread: a background job runs in its own cloned shell, so applets that
   look up the current shell must not see the main thread's pointer */
extern WS_THREAD_LOCAL shell *g_shell;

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
    T_ARITH, /* (( ... )) captured whole, the header of a C-style for included */
    T_COND   /* [[ ... ]] captured whole as expression text */
} toktype;

typedef struct token {
    arc_hdr h;
    struct token *next;
    toktype type;
    word *w;
    redirkind rkind;
    int fd;
    int target_fd;
    arc_str *heredoc; /* body collected for a << redirect */
    arc_str *hd_delim; /* delimiter word of a << redirect */
    int hd_quoted;
    arc_str *arith; /* body of a (( ... )) token */
    arc_str *cond;  /* body of a [[ ... ]] token */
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
/* Expanded assignment operation.  `name` is either a scalar variable or a
   concrete array element key such as `arr[2]`; for a compound literal
   (`arr=(...)`) is_array is 1, name is the array base and elems holds the
   expanded element values.  `append` reflects the `+=` form. */
int expand_assign_ex(shell *sh, word *w, char **name, char **value, int *append,
                     int *is_array, strvec *elems, strvec *ekeys);
/* True when the word syntactically is an assignment word: NAME=..., NAME+=...
   or NAME[subscript]=... with literal or dynamically expanded subscript. */
int assign_word_is_assignment(word *w);
/* Validate NAME / NAME+= / NAME[idx]= before '='.  When non-NULL outputs are
   returned as newly allocated strings. */
int assign_lhs_parse(const char *lhs, size_t len, char **base, char **sub, int *append);
char *param_expand_text(shell *sh, const char *text);
char *shell_expand_text(shell *sh, const char *text); /* no split, no glob */

/* arithmetic: $(( )) and (( )) */
int arith_eval(shell *sh, const char *text, long long *out);
int arith_eval_depth(shell *sh, const char *text, long long *out, int depth);

/* [[ expression ]]：返回 0 真、1 假、2 语法/求值错误 */
int cond_eval(shell *sh, const char *expr);
/* test/\[ 的文件测试实现，供 [[ ]] 复用 */
int shell_test_file(const char *op, const char *path);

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
char *func_source(const shell_func *f); /* caller frees; bash-style `name () { ... }` */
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
/* Attribute-aware assignment: evaluates integer attributes, applies case
   conversion, handles `+=` and preserves export state.  Returns VAR_OK or a
   negative VAR_ERR_* code (VAR_ERR_ARITH for bad integer expressions). */
int shell_var_assign(shell *sh, const char *name, const char *value,
                     int append, int exported);
/* Normalize the value of a declaration-like operation against incoming attrs
   (plus the existing target's attrs unless use_existing is 0). */
int shell_prepare_value(shell *sh, const char *name, const char *value,
                        int attrs, int append, int use_existing, char **out);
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
char *find_executable_raw(shell *sh, const char *name);
/* Append every PATH match (in PATH order) for which -a; for names containing
   a path separator this is just find_executable's single result. */
void find_all_executables(shell *sh, const char *name, strvec *out);
int builtin_lookup(const char *name);
int builtin_run(shell *sh, int argc, char **argv);
/* Cross-session interactive history (HISTFILE or ~/.winshell_history). */
void shell_history_load(shell *sh);
void shell_history_save(shell *sh);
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

/* ----------------------------------------------------------- completion */
/* 计算光标处 token 的补全结果：tok_start/tok_end 指向原行中的替换区间，
 * repl 是替换文本，matches 是排序去重后的候选（用于多候选列表），
 * append_space 表示唯一结果后是否应补空格，extended 表示是否延长了当前
 * token。返回候选数量，0 表示没有匹配。实现见 core/complete.c。 */
int shell_complete_token(shell *sh, const char *line, size_t cursor,
                         size_t *tok_start, size_t *tok_end,
                         strbuf *repl, strvec *matches,
                         int *append_space, int *extended);

/* complete/compopt 使用的规格表维护与候选引擎。 */
compspec *compspec_find(shell *sh, compspec_kind kind, const char *command);
int compspec_set(shell *sh, const compspec *spec);
int compspec_remove(shell *sh, compspec_kind kind, const char *command);
void compspec_fields_free(compspec *s);
void compspec_free_all(compspec *list);
compspec *compspec_dup_all(const compspec *list);
int shell_complete_candidates(shell *sh, const compspec *spec, const char *prefix,
                              const char *line, size_t point, int cword, char **words,
                              int nwords, strvec *out, int complete_mode);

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
typedef struct job_thread job_thread;
typedef struct job {
    arc_hdr h;
    struct job *next;
    wref *owner; /* weak: the shell this job belongs to */
    int id;
    DWORD pid;
    ws_handle *proc;    /* owned thread/process handle */
    ws_handle *job_obj; /* owned Windows Job Object grouping child processes */
    SRWLOCK lock;       /* protects `stopped` transitions and the thread list */
    job_thread *threads; /* owned handles of pipeline segment threads */
    int is_thread;
    arc_str *cmdline;
    int done;
    volatile LONG stopped; /* non-zero while the whole job is suspended */
    int status;
    arc_flag *cancel; /* shared cancellation flag for in-process applets */
    void *thread_ctx; /* bgctx owned by the worker thread, for kill cleanup */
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
/* Job lookup for `%n`, `%%`/`%+` (newest) and `%-` (previous).  Returns a
   borrowed pointer into the shell's job chain, or NULL. */
job *job_find(shell *sh, const char *spec);
/* Suspend/resume a job as a unit: worker thread, pipeline segment threads and
   every child process in its Job Object.  Returns 0 on success, -1 on error. */
int job_set_stopped(job *j, int stop);
int job_is_stopped(job *j);
void job_terminate_children(job *j, UINT code);
/* Ask every thread in a job (worker and pipeline segments) to unwind. */
void job_interrupt(job *j);

/* Process substitution: `<(list)` / `>(list)` are backed by named pipes.
 * procsub_start creates the pipe and a worker thread that waits for the
 * consumer to connect before running the inner command; it returns the
 * borrowed pipe path (valid while the owning shell scope is alive), or NULL.
 * A scope remembers its current list head and releases everything created
 * after that mark.  shell_free calls procsub_cleanup_all before teardown. */
typedef struct procsub procsub;
const char *procsub_start(shell *sh, int is_out, const char *cmdtext);
void procsub_cleanup_to(shell *sh, procsub *mark);
void procsub_cleanup_all(shell *sh);
/* Called by fs_open_read/fs_open_write after a client opens a process
 * substitution pipe; records that the pipe was consumed even if the client
 * closes before the worker observes ConnectNamedPipe. */
void procsub_note_client_opened(const char *path);

/* Per-thread Windows Job Object for child processes spawned by a process
 * substitution worker.  spawn_external joins children to it when the thread
 * is not already running a background job, so cleanup can terminate an
 * unresponsive external producer/consumer tree. */
void ws_set_ambient_job_object(HANDLE job_obj);

/* command path cache (`hash`)
 * Entries form a strong ARC chain owned by shell->hashes; each entry owns
 * its name/path as arc_str.  The cache is tied to the PATH snapshot in
 * shell->hash_path: when PATH changes, the next lookup or hash builtin call
 * drops the whole chain, matching bash. */
typedef struct hash_entry {
    arc_hdr h;
    struct hash_entry *next;
    arc_str *name;
    arc_str *path;
    unsigned long hits;
} hash_entry;

void hash_clear(shell *sh);
void hash_sync_path(shell *sh);
hash_entry *hash_find(shell *sh, const char *name);
const char *hash_lookup_path(shell *sh, const char *name);
void hash_set(shell *sh, const char *name, const char *path, unsigned long hits);
void hash_record_exec(shell *sh, const char *name, const char *path);
int hash_delete(shell *sh, const char *name);
void hash_dup_from(shell *dst, const shell *src);
void hash_print_standard(shell *sh);
void hash_print_reusable(shell *sh);

#endif /* SHELL_H */
