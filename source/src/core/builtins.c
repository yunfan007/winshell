/* ============================================================================
 * builtins.c — 内建命令的实现与注册表
 *
 * 内建与 applet 的分界线：需要读写 shell 自身状态（当前目录、变量、函数、
 * 作业、选项）的命令必须是内建；只处理参数与文件的命令做成 applet，便于
 * 统一分派与测试。
 *
 * 本文件按功能分段：退出/切目录、echo/printf、变量与选项、test/[、
 * hash、jobs/fg/bg/wait、命令表。命令表同时被 help 与 man 读取，
 * 因此“帮助里有、实际没有”在这里不可能发生。
 *
 * 约定
 *   - 每个内建返回退出码，不直接 exit；只有 exit/logout 通过 shell 状态退出。
 *   - 参数错误走 usage 文案 + 返回 2（与 GNU 习惯一致），不要静默忽略。
 *   - 任何分配都走 xmalloc 家族；临时字符串用 strbuf，禁止返回栈缓冲。
 *
 * 相关文档：《技术说明书》第 6 章；《工程手册》第 2 章命令矩阵。
 * ==========================================================================*/
#include "shell.h"
#include <ctype.h>
#include <stdarg.h>

#define BI(name) static int name(shell *sh, int argc, char **argv)

static int parse_long(const char *s, long *out) {
    char *end = NULL;
    errno = 0;
    long v = strtol(s, &end, 10);
    if (errno || !end || *end) return -1;
    *out = v;
    return 0;
}

/* --------------------------------------------------------------- exit/cd */

BI(bi_exit) {
    int code = sh->last_status;
    if (argc > 1) {
        long v;
        if (parse_long(argv[1], &v) == 0) code = (int)(v & 0xFF);
        else {
            errf("exit: %s: numeric argument required\n", argv[1]);
            code = 2;
        }
    }
    sh->exit_requested = 1;
    sh->exit_code = code;
    return code;
}

/* cd：先算目标（- 回 OLDPWD，~ 展开 HOME），chdir 成功后才更新 PWD/OLDPWD；
 * 失败时保持原状态并打印具体原因（不存在、不是目录、权限不足）。
 */
BI(bi_cd) {
    const char *target = NULL;
    const char *cur = NULL;
    if (argc > 1) target = argv[1];
    else {
        target = var_get(&sh->vars, "HOME");
        if (!target) {
            errf("cd: HOME not set\n");
            return 1;
        }
    }
    if (strcmp(target, "-") == 0) {
        const char *old = var_get(&sh->vars, "OLDPWD");
        if (!old) {
            errf("cd: OLDPWD not set\n");
            return 1;
        }
        target = old;
        cur = ws_getcwd();
    }
    char *before = ws_getcwd();
    if (ws_chdir(target) < 0) {
        errf("cd: %s: %s\n", target, ws_strerror());
        xfree(before);
        if (cur) {
            out(target);
            out("\n");
            xfree((void *)cur);
        }
        return 1;
    }
    char *after = ws_getcwd();
    var_set_exported(&sh->vars, "OLDPWD", before, 1);
    var_set_exported(&sh->vars, "PWD", after, 1);
    if (cur) {
        out(after);
        out("\n");
        xfree((void *)cur);
    }
    xfree(before);
    xfree(after);
    return 0;
}

BI(bi_pwd) {
    char *cwd = ws_getcwd();
    out(cwd);
    out("\n");
    xfree(cwd);
    return 0;
}

/* ------------------------------------------------------------------ echo */

/* octal run: `\0ddd` in echo/%b, `\ddd` in a printf format string */
static void esc_octal(strbuf *b, const char **pp, int max_digits) {
    const char *p = *pp;
    int v = 0, n = 0;
    while (n < max_digits && *p >= '0' && *p <= '7') {
        v = v * 8 + (*p - '0');
        p++;
        n++;
    }
    if (n) sb_addc(b, (char)(v & 0xff));
    *pp = p - 1;
}

/* 展开 echo -e / printf %b 的转义：\n \t \r \\ \a \b \f \v \e \xHH \0NNN \c。
 * octal_any 控制是否接受无前导 0 的八进制；\c 表示立即停止输出。
 * 未知转义保留反斜杠与原字符，不静默吞掉。
 */
static int emit_escapes(strbuf *b, const char *s, int octal_any) {
    for (const char *p = s; *p; p++) {
        if (*p != '\\') {
            sb_addc(b, *p);
            continue;
        }
        p++;
        switch (*p) {
        case 'a': sb_addc(b, '\a'); break;
        case 'b': sb_addc(b, '\b'); break;
        case 'e': sb_addc(b, 27); break;
        case 'f': sb_addc(b, '\f'); break;
        case 'n': sb_addc(b, '\n'); break;
        case 'r': sb_addc(b, '\r'); break;
        case 't': sb_addc(b, '\t'); break;
        case 'v': sb_addc(b, '\v'); break;
        case '\\': sb_addc(b, '\\'); break;
        case '0': {
            if (octal_any) {
                esc_octal(b, &p, 3); /* \0nnn: the leading zero is a digit */
                break;
            }
            p++;
            esc_octal(b, &p, 3);
            break;
        }
        case '1': case '2': case '3': case '4': case '5': case '6': case '7': {
            if (octal_any) {
                esc_octal(b, &p, 3);
                break;
            }
            sb_addc(b, '\\');
            sb_addc(b, *p);
            break;
        }
        case 'x': {
            int v = 0, n = 0;
            p++;
            while (n < 2 && isxdigit((unsigned char)*p)) {
                v = v * 16 + (isdigit((unsigned char)*p) ? *p - '0' : (tolower(*p) - 'a' + 10));
                p++;
                n++;
            }
            p--;
            if (n) sb_addc(b, (char)v);
            break;
        }
        case 'c': return 1; /* stop output */
        case 0:
            sb_addc(b, '\\');
            break;
        default:
            sb_addc(b, '\\');
            sb_addc(b, *p);
            break;
        }
    }
    return 0;
}

BI(bi_echo) {
    int newline = 1, escapes = 0;
    int i = 1;
    for (; i < argc; i++) {
        if (strcmp(argv[i], "-n") == 0) newline = 0;
        else if (strcmp(argv[i], "-e") == 0) escapes = 1;
        else if (strcmp(argv[i], "-E") == 0) escapes = 0;
        else if (strcmp(argv[i], "-ne") == 0 || strcmp(argv[i], "-en") == 0) {
            newline = 0;
            escapes = 1;
        } else break;
    }
    strbuf b;
    sb_init(&b);
    int stop = 0;
    for (int k = i; k < argc; k++) {
        if (k > i) sb_addc(&b, ' ');
        if (escapes) {
            if (emit_escapes(&b, argv[k], 0)) {
                stop = 1;
                break;
            }
        } else {
            sb_adds(&b, argv[k]);
        }
    }
    if (newline && !stop) sb_addc(&b, '\n');
    io_write(ws_io, 0, b.data ? b.data : "", b.len);
    sb_free(&b);
    return 0;
}

/* ---------------------------------------------------------------- printf */

/* `printf %q`: what bash prints. Shell-safe bytes stay bare, everything else
   gets a backslash; strings with bytes outside printable ASCII (or control
   characters) switch to the $'...' form with octal escapes. */
static int q_safe(unsigned char c) {
    return isalnum(c) || (c && strchr("~-+:=@%/_.#", c));
}

static void quote_sh(const char *s, strbuf *out) {
    if (!*s) {
        sb_adds(out, "''");
        return;
    }
    int dollar = 0;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++)
        if (*p < 0x20 || *p >= 0x7f) {
            dollar = 1;
            break;
        }
    if (!dollar) {
        for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
            if (!q_safe(*p)) sb_addc(out, '\\');
            sb_addc(out, (char)*p);
        }
        return;
    }
    sb_adds(out, "$'");
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        switch (*p) {
        case '\a': sb_adds(out, "\\a"); break;
        case '\b': sb_adds(out, "\\b"); break;
        case '\f': sb_adds(out, "\\f"); break;
        case '\n': sb_adds(out, "\\n"); break;
        case '\r': sb_adds(out, "\\r"); break;
        case '\t': sb_adds(out, "\\t"); break;
        case '\v': sb_adds(out, "\\v"); break;
        case '\\': sb_adds(out, "\\\\"); break;
        case '\'': sb_adds(out, "\\'"); break;
        default:
            if (*p < 0x20 || *p >= 0x7f) sb_printf(out, "\\%03o", (unsigned)*p);
            else sb_addc(out, (char)*p);
            break;
        }
    }
    sb_addc(out, '\'');
}

/* printf 的整数转换按 C 常量规则解析：0x10 是十六进制，010 是八进制 */
static long printf_num(const char *s) {
    char *end = NULL;
    long v = strtol(s, &end, 0);
    if (end && *end) v = 0;
    return v;
}

/* printf：按格式串输出，支持 %s %d %i %u %x %X %o %c %b %% 与宽度/精度。
 * 参数不足按 0 或空串补齐，多余参数则重复使用格式串——与 coreutils 一致。
 */
BI(bi_printf) {
    if (argc < 2) {
        errf("printf: usage: printf format [arguments]\n");
        return 2;
    }
    const char *target = NULL;
    int f0 = 1;
    if (strcmp(argv[1], "-v") == 0 && argc >= 3) {
        target = argv[2];
        f0 = 3;
    }
    if (f0 >= argc) {
        errf("printf: usage: printf format [arguments]\n");
        return 2;
    }
    const char *fmt = argv[f0];
    int argi = f0 + 1;
    strbuf out;
    sb_init(&out);
    int stop = 0;
    int consumed = 0;
    do {
        consumed = 0;
        for (const char *p = fmt; *p && !stop; p++) {
            if (*p == '\\') {
                if (!p[1]) {
                    sb_addc(&out, '\\');
                    break;
                }
                /* hand the whole escape over, so `\101` and `\x41` keep their digits */
                char tmp[8];
                size_t tn = 0;
                tmp[tn++] = '\\';
                tmp[tn++] = p[1];
                if (p[1] >= '0' && p[1] <= '7') {
                    /* \ddd: three octal digits at most, counting the first */
                    const char *q = p + 2;
                    int k = 1;
                    while (k < 3 && *q >= '0' && *q <= '7' && tn < sizeof(tmp) - 1) {
                        tmp[tn++] = *q++;
                        k++;
                    }
                } else if (p[1] == 'x') {
                    const char *q = p + 2;
                    int k = 0;
                    while (k < 2 && isxdigit((unsigned char)*q) && tn < sizeof(tmp) - 1) {
                        tmp[tn++] = *q++;
                        k++;
                    }
                }
                tmp[tn] = 0;
                if (emit_escapes(&out, tmp, 1)) stop = 1;
                p += (int)tn - 1;
                continue;
            }
            if (*p != '%') {
                sb_addc(&out, *p);
                continue;
            }
            p++;
            if (*p == '%') {
                sb_addc(&out, '%');
                continue;
            }
            char spec[32];
            size_t sn = 0;
            spec[sn++] = '%';
            while (*p && strchr("-+ #0123456789.", *p) && sn < sizeof(spec) - 2)
                spec[sn++] = *p++;
            if (!*p) break;
            char conv = *p;
            spec[sn++] = conv;
            spec[sn] = 0;
            const char *arg = (argi < argc) ? argv[argi] : "";
            if (argi < argc) {
                argi++;
                consumed = 1;
            }
            switch (conv) {
            case 's': {
                strbuf t;
                sb_init(&t);
                sb_printf(&t, spec, arg);
                sb_add(&out, t.data, t.len);
                sb_free(&t);
                break;
            }
            case 'b': {
                strbuf t;
                sb_init(&t);
                if (emit_escapes(&t, arg, 0)) stop = 1;
                spec[sn - 1] = 's';
                strbuf t2;
                sb_init(&t2);
                sb_printf(&t2, spec, sb_cstr(&t));
                sb_add(&out, t2.data, t2.len);
                sb_free(&t2);
                sb_free(&t);
                break;
            }
            case 'c': {
                char c = arg[0];
                sb_addc(&out, c);
                break;
            }
            case 'd':
            case 'i':
            case 'o':
            case 'u':
            case 'x':
            case 'X': {
                long v = 0;
                if (*arg == '\'' || *arg == '"') v = (unsigned char)arg[1];
                else v = printf_num(arg);
                strbuf t;
                sb_init(&t);
                if (conv == 'd' || conv == 'i') sb_printf(&t, spec, (int)v);
                else sb_printf(&t, spec, (unsigned long)v);
                sb_add(&out, t.data, t.len);
                sb_free(&t);
                break;
            }
            case 'q': {
                quote_sh(arg, &out);
                break;
            }
            case 'f':
            case 'g':
            case 'e': {
                double d = strtod(arg, NULL);
                strbuf t;
                sb_init(&t);
                sb_printf(&t, spec, d);
                sb_add(&out, t.data, t.len);
                sb_free(&t);
                break;
            }
            default:
                sb_addc(&out, '%');
                sb_addc(&out, conv);
                break;
            }
        }
    } while (consumed && argi < argc && !stop);
    if (target) {
        var_set(&g_shell->vars, target, sb_cstr(&out));
    } else {
        io_write(ws_io, 0, out.data ? out.data : "", out.len);
    }
    sb_free(&out);
    return 0;
}

/* --------------------------------------------------------------- variables */

BI(bi_export) {
    if (argc == 1) {
        for (size_t i = 0; i < sh->vars.count; i++) {
            var *v = &sh->vars.items[i];
            if (!v->exported) continue;
            outf("declare -x %s=\"%s\"\n", v->name, v->value);
        }
        return 0;
    }
    int status = 0;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-p") == 0) continue;
        char *eq = strchr(argv[i], '=');
        if (eq) {
            char *name = xstrndup(argv[i], (size_t)(eq - argv[i]));
            if (var_set_exported(&sh->vars, name, eq + 1, 1) < 0) {
                errf("export: `%s': not a valid identifier\n", argv[i]);
                status = 1;
            }
            xfree(name);
        } else {
            if (var_export(&sh->vars, argv[i]) < 0) {
                if (var_get(&sh->vars, argv[i])) {
                    errf("export: %s: cannot export\n", argv[i]);
                    status = 1;
                } else {
                    var_set_exported(&sh->vars, argv[i], "", 1);
                }
            }
        }
    }
    return status;
}

BI(bi_unset) {
    int funcs = 0;
    int status = 0;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-v") == 0) continue;
        if (strcmp(argv[i], "-f") == 0) {
            funcs = 1;
            continue;
        }
        if (funcs) {
            if (!func_find(&sh->funcs, argv[i])) status = 1;
            else func_unset(&sh->funcs, argv[i]);
            continue;
        }
        /* bash tries the variable first and falls back to the function */
        if (var_unset(&sh->vars, argv[i]) < 0) {
            if (func_find(&sh->funcs, argv[i])) func_unset(&sh->funcs, argv[i]);
            else status = 1;
        }
    }
    return status;
}

static int var_cmp(const void *a, const void *b) {
    const var *va = *(const var *const *)a;
    const var *vb = *(const var *const *)b;
    return strcmp(va->name, vb->name);
}

BI(bi_set) {
    int argi = 1;
    int status = 0;
    if (argc == 1) {
        var **list = (var **)xmalloc(sizeof(var *) * (sh->vars.count ? sh->vars.count : 1));
        for (size_t i = 0; i < sh->vars.count; i++) list[i] = &sh->vars.items[i];
        qsort(list, sh->vars.count, sizeof(var *), var_cmp);
        for (size_t i = 0; i < sh->vars.count; i++)
            outf("%s='%s'\n", list[i]->name, list[i]->value);
        xfree(list);
        return 0;
    }
    for (; argi < argc; argi++) {
        const char *a = argv[argi];
        if (strcmp(a, "--") == 0) {
            /* `set -- a b c` replaces the positional parameters */
            sv_clear(&sh->args);
            for (int k = argi + 1; k < argc; k++) sv_push(&sh->args, argv[k]);
            return 0;
        }
        if (a[0] == '-' || a[0] == '+') {
            int on = (a[0] == '-');
            for (const char *p = a + 1; *p; p++) {
                switch (*p) {
                case 'x': sh->trace = on; break;
                case 'e': sh->errexit = on; break;
                case 'n': sh->noexec = on; break;
                case 'u': sh->nounset = on; break;
                case 'v': break;
                case 'o': {
                    if (argi + 1 < argc) {
                        argi++;
                        if (strcmp(argv[argi], "pipefail") == 0) sh->pipefail = on;
                        else if (strcmp(argv[argi], "nounset") == 0) sh->nounset = on;
                        else if (strcmp(argv[argi], "errexit") == 0) sh->errexit = on;
                        else {
                            errf("set: %s: invalid option name\n", argv[argi]);
                            status = 1;
                        }
                    }
                    break;
                }
                default:
                    errf("set: -%c: invalid option\n", *p);
                    status = 2;
                    break;
                }
            }
            continue;
        }
        break;
    }
    return status;
}

/* `local name[=value]`: the frame remembers what the name meant before, so the
   value disappears again when the call returns */
BI(bi_local) {
    if (sh->nframes <= 0) {
        errf("local: can only be used in a function\n");
        return 1;
    }
    int status = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-") || !strcmp(argv[i], "--")) continue;
        const char *eq = strchr(argv[i], '=');
        char *name = eq ? xstrndup(argv[i], (size_t)(eq - argv[i])) : xstrdup(argv[i]);
        if (!valid_name(name)) {
            errf("local: `%s': not a valid identifier\n", argv[i]);
            xfree(name);
            status = 1;
            continue;
        }
        frame_note(sh, name);
        var_set(&sh->vars, name, eq ? eq + 1 : "");
        xfree(name);
    }
    return status;
}

BI(bi_return) {
    long n = sh->last_status;
    if (argc > 1) {
        if (parse_long(argv[1], &n) != 0) {
            errf("return: %s: numeric argument required\n", argv[1]);
            n = 2;
        }
    }
    if (sh->in_function <= 0 && sh->source_depth <= 0) {
        errf("return: can only `return' from a function or sourced script\n");
        return 1;
    }
    sh->return_flag = 1;
    sh->return_status = (int)(n & 0xff);
    return sh->return_status;
}

/* break/continue take an optional loop count; the loops themselves unwrap it */
static int loop_control(shell *sh, int argc, char **argv, int *counter, const char *what) {
    long n = 1;
    if (argc > 1 && parse_long(argv[1], &n) != 0) {
        errf("%s: %s: numeric argument required\n", what, argv[1]);
        return 2;
    }
    if (sh->loop_depth <= 0) {
        errf("%s: only meaningful in a `for', `while', or `until' loop\n", what);
        return 0;
    }
    if (n <= 0) {
        errf("%s: %ld: loop count out of range\n", what, n);
        return 1;
    }
    if (n > sh->loop_depth) n = sh->loop_depth;
    *counter = (int)n;
    return 0;
}

BI(bi_break) { return loop_control(sh, argc, argv, &sh->break_count, "break"); }
BI(bi_continue) { return loop_control(sh, argc, argv, &sh->continue_count, "continue"); }

BI(bi_shift) {
    long n = 1;
    if (argc > 1 && parse_long(argv[1], &n) != 0) {
        errf("shift: %s: numeric argument required\n", argv[1]);
        return 2;
    }
    if (n < 0 || (size_t)n > sh->args.count) {
        errf("shift: shift count out of range\n");
        return 1;
    }
    for (long i = 0; i < n; i++) {
        xfree(sh->args.items[0]);
        for (size_t k = 1; k < sh->args.count; k++) sh->args.items[k - 1] = sh->args.items[k];
        sh->args.count--;
    }
    return 0;
}

BI(bi_alias) {
    if (argc == 1) {
        for (size_t i = 0; i < sh->aliases.count; i++)
            outf("alias %s='%s'\n", sh->aliases.items[i].name, sh->aliases.items[i].value);
        return 0;
    }
    int status = 0;
    for (int i = 1; i < argc; i++) {
        char *eq = strchr(argv[i], '=');
        if (eq) {
            char *name = xstrndup(argv[i], (size_t)(eq - argv[i]));
            const char *val = eq + 1;
            if (*val == '\'' && val[strlen(val) - 1] == '\'' && strlen(val) > 1) {
                char *tmp = xstrndup(val + 1, strlen(val) - 2);
                var_set(&sh->aliases, name, tmp);
                xfree(tmp);
            } else {
                var_set(&sh->aliases, name, val);
            }
            xfree(name);
        } else {
            const char *v = var_get(&sh->aliases, argv[i]);
            if (v) outf("alias %s='%s'\n", argv[i], v);
            else {
                errf("alias: %s: not found\n", argv[i]);
                status = 1;
            }
        }
    }
    return status;
}

BI(bi_unalias) {
    if (argc > 1 && strcmp(argv[1], "-a") == 0) {
        vars_free(&sh->aliases);
        vars_init(&sh->aliases);
        return 0;
    }
    int status = 0;
    for (int i = 1; i < argc; i++) {
        if (!var_get(&sh->aliases, argv[i])) {
            errf("unalias: %s: not found\n", argv[i]);
            status = 1;
        } else {
            var_unset(&sh->aliases, argv[i]);
        }
    }
    return status;
}

BI(bi_history) {
    if (argc > 1 && strcmp(argv[1], "-c") == 0) {
        sv_clear(&sh->history);
        return 0;
    }
    long limit = (long)sh->history.count;
    if (argc > 1) {
        if (parse_long(argv[1], &limit) != 0) limit = (long)sh->history.count;
    }
    long start = (long)sh->history.count - limit;
    if (start < 0) start = 0;
    for (long i = start; i < (long)sh->history.count; i++)
        outf("%5ld  %s\n", i + 1, sh->history.items[i]);
    return 0;
}

/* bash 的保留字表：type 要能把它们报成 keyword */
static int shell_is_keyword(const char *n) {
    static const char *const kw[] = {"if",   "then", "else", "elif", "fi", "case", "esac",
                                     "for",  "select", "while", "until", "do", "done", "in",
                                     "function", "time", "!", "{", "}", "[[", "]]", NULL};
    for (int i = 0; kw[i]; i++)
        if (strcmp(n, kw[i]) == 0) return 1;
    return 0;
}

BI(bi_type) {
    int status = 0, terse = 0;
    int first = 1;
    if (argc > 1 && strcmp(argv[1], "-t") == 0) {
        terse = 1;
        first = 2;
    }
    if (first >= argc) {
        errf("type: missing operand\n");
        return 2;
    }
    for (int i = first; i < argc; i++) {
        const char *n = argv[i];
        if (var_get(&sh->aliases, n)) {
            if (terse) outf("alias\n");
            else outf("%s is aliased to `%s'\n", n, var_get(&sh->aliases, n));
        } else if (shell_is_keyword(n)) {
            if (terse) outf("keyword\n");
            else outf("%s is a shell keyword\n", n);
        } else if (builtin_lookup(n) >= 0) {
            if (terse) outf("builtin\n");
            else outf("%s is a shell builtin\n", n);
        } else if (applet_lookup(n)) {
            if (terse) outf("builtin\n");
            else outf("%s is a shell builtin (applet)\n", n);
        } else {
            char *p = find_executable(sh, n);
            if (p) {
                if (terse) outf("file\n");
                else outf("%s is %s\n", n, p);
                xfree(p);
            } else {
                errf("type: %s: not found\n", n);
                status = 1;
            }
        }
    }
    return status;
}

BI(bi_source) {
    if (argc < 2) {
        errf("source: filename argument required\n");
        return 2;
    }
    HANDLE h;
    if (fs_open_read(argv[1], &h) < 0) {
        errf("source: %s: %s\n", argv[1], ws_strerror());
        return 1;
    }
    char *data = fs_read_all_str(h);
    if (h != ws_io->in) fs_close(h);
    if (!data) return 1;
    char *save_name = sh->script_name;
    sh->script_name = xstrdup(argv[1]);
    strvec lines;
    sv_init(&lines);
    split_lines(data, strlen(data), &lines);
    int status = 0;
    /* A sourced file may use `return' to stop itself.  source_depth (rather
       than in_function) marks that permission, so `local' still refuses to run
       at top level inside a sourced script. */
    int saved_return = sh->return_flag;
    int saved_status = sh->return_status;
    sh->source_depth++;
    sh->return_flag = 0;
    for (size_t i = 0; i < lines.count; i++) {
        if (sh->exit_requested || sh->return_flag) break;
        status = shell_exec_line(sh, lines.items[i]);
    }
    if (sh->return_flag) status = sh->return_status;
    sh->return_flag = saved_return;
    sh->return_status = saved_status;
    sh->source_depth--;
    sv_free(&lines);
    xfree(data);
    xfree(sh->script_name);
    sh->script_name = save_name;
    return status;
}

BI(bi_true) {
    (void)sh;
    (void)argc;
    (void)argv;
    return 0;
}

BI(bi_false) {
    (void)sh;
    (void)argc;
    (void)argv;
    return 1;
}

/* umask: only the owner write bit has somewhere to land on Windows
   (FILE_ATTRIBUTE_READONLY), so a mask without 0200 makes newly created files
   read-only and every class loses w at once. `umask -S` still renders the full
   symbolic form so scripts that parse it keep working. */
static void umask_symbolic(unsigned mask, strbuf *sb) {
    static const char who[] = "ugo";
    for (int i = 0; i < 3; i++) {
        unsigned sh = (unsigned)(6 - 3 * i); /* owner 6, group 3, other 0 */
        sb_addc(sb, who[i]);
        sb_addc(sb, '=');
        if (!(mask & (4u << sh))) sb_addc(sb, 'r');
        if (!(mask & (2u << sh))) sb_addc(sb, 'w');
        if (!(mask & (1u << sh))) sb_addc(sb, 'x');
        if (i < 2) sb_addc(sb, ',');
    }
}

BI(bi_umask) {
    (void)sh;
    int symbolic = 0, reusable = 0;
    const char *value = NULL;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-S") == 0) symbolic = 1;
        else if (strcmp(argv[i], "-p") == 0) reusable = 1;
        else if (argv[i][0] == '-' && argv[i][1]) {
            errf("umask: invalid option -- '%s'\n", argv[i] + 1);
            return 1;
        } else value = argv[i];
    }
    if (value) {
        char *end = NULL;
        unsigned long mask = strtoul(value, &end, 8);
        if (!end || *end || mask > 0777) {
            errf("umask: %s: octal number out of range\n", value);
            return 1;
        }
        ws_umask_set((unsigned)mask);
        if (!symbolic && !reusable) return 0; /* bash only echoes when asked to */
    }
    if (symbolic) {
        strbuf sb;
        sb_init(&sb);
        umask_symbolic(ws_umask_get(), &sb);
        outf("%s\n", sb_cstr(&sb));
        sb_free(&sb);
    } else if (reusable) {
        outf("umask %04o\n", ws_umask_get());
    } else {
        outf("%04o\n", ws_umask_get());
    }
    return 0;
}

BI(bi_eval) {
    strbuf b;
    sb_init(&b);
    for (int i = 1; i < argc; i++) {
        if (i > 1) sb_addc(&b, ' ');
        sb_adds(&b, argv[i]);
    }
    int st = shell_exec_line(sh, sb_cstr(&b));
    sb_free(&b);
    return st;
}

BI(bi_exec) {
    if (argc < 2) return 0;
    int st = spawn_external(sh, argv + 1, ws_io->in, ws_io->outh, ws_io->errh, 1, NULL, NULL);
    sh->exit_requested = 1;
    sh->exit_code = st;
    return st;
}

/* 按分隔符逐字节读一行，处理退格与 Ctrl+C，limit 限制最大长度防止无限增长。
 * 返回 1 读到行、0 到 EOF、-1 被中断或读错误。
 */
static int read_raw_line_ex(HANDLE h, strbuf *line, int delim, int limit) {    char stop = delim ? (char)delim : '\n';
    DWORD mode;
    if (GetConsoleMode(h, &mode)) {
        wchar_t wbuf[4096];
        DWORD n = 0;
        if (!ReadConsoleW(h, wbuf, 4000, &n, NULL) || n == 0) return 0;
        char *u = w_to_u8_n(wbuf, n);
        sb_adds(line, u);
        xfree(u);
        char *cut = strchr(line->data ? line->data : "", stop);
        if (cut) {
            *cut = 0;
            line->len = strlen(line->data);
        }
        if (limit > 0 && line->len > (size_t)limit) {
            line->data[limit] = 0;
            line->len = (size_t)limit;
        }
        return 1;
    }
    int got = 0, count = 0;
    for (;;) {
        if (limit > 0 && count >= limit) break;
        char c;
        DWORD n = 0;
        if (!ReadFile(h, &c, 1, &n, NULL)) {
            DWORD err = GetLastError();
            if (err != ERROR_BROKEN_PIPE) ws_seterr_from_win32(err);
            break;
        }
        if (n == 0) break;
        got = 1;
        if (c == stop) break;
        sb_addc(line, c);
        count++;
    }
    return got;
}


/* Collapse backslash escapes: read (no -r) treats "\x" as literal x. */
static void read_strip_escapes(strbuf *line) {
    char *p = line->data;
    char *q = line->data;
    while (*p) {
        if (*p == '\\' && p[1]) {
            *q++ = p[1];
            p += 2;
        } else {
            *q++ = *p++;
        }
    }
    *q = 0;
    line->len = strlen(line->data);
}

/* POSIX: leading and trailing IFS whitespace is not part of any field, and the
   fields after the last name keep their inner blanks but lose the tail. */
static void read_trim_blank(strbuf *line) {
    char *s = line->data;
    if (!s) return;
    size_t len = line->len;
    while (len && (s[len - 1] == ' ' || s[len - 1] == '\t')) len--;
    s[len] = 0;
    char *b = s;
    while (*b == ' ' || *b == '\t') b++;
    if (b != s) memmove(s, b, strlen(b) + 1);
    line->len = strlen(s);
}

/* read：从 stdin 读一行，按 IFS 切分后依次赋给变量名，最后一个变量吃掉
 * 剩余字段。支持 -r（不处理反斜杠）、-p 提示、-n 限长；无变量名时写入 REPLY。
 */
BI(bi_read) {
    int raw = 0, argi = 1;
    const char *prompt = NULL;
    int limit = 0;
    int delim = 0;
    for (; argi < argc; argi++) {
        if (strcmp(argv[argi], "-r") == 0) raw = 1;
        else if (strcmp(argv[argi], "-s") == 0) { /* silent: nothing to echo */ }
        else if (strcmp(argv[argi], "-p") == 0 && argi + 1 < argc) prompt = argv[++argi];
        else if (strcmp(argv[argi], "-n") == 0 && argi + 1 < argc) limit = atoi(argv[++argi]);
        else if (strncmp(argv[argi], "-n", 2) == 0 && argv[argi][2]) limit = atoi(argv[argi] + 2);
        else if (strcmp(argv[argi], "-d") == 0 && argi + 1 < argc) delim = (unsigned char)argv[++argi][0];
        else if (strncmp(argv[argi], "-d", 2) == 0 && argv[argi][2]) delim = (unsigned char)argv[argi][2];
        else break;
    }
    if (prompt) {
        /* bash writes the prompt to stderr, so `read -p x; ...' piping stdout
           still gets a clean stream */
        errout(prompt);
        io_flush(ws_io);
    }
    strbuf line;
    sb_init(&line);
    int got = read_raw_line_ex(ws_io->in, &line, delim, limit);
    while (line.len && (line.data[line.len - 1] == '\r' || line.data[line.len - 1] == '\n'))
        line.data[--line.len] = 0;
    if (!raw && line.data) read_strip_escapes(&line);
    if (!delim && !limit) read_trim_blank(&line);
    const char *names[64];
    int nnames = 0;
    for (int i = argi; i < argc && nnames < 64; i++) names[nnames++] = argv[i];
    int eof = !got;
    if (nnames == 0) {
        var_set(&sh->vars, "REPLY", sb_cstr(&line));
        sb_free(&line);
        return eof ? 1 : 0;
    }
    char *s = line.data ? line.data : (char *)"";
    for (int i = 0; i < nnames; i++) {
        while (*s == ' ' || *s == '\t') s++;
        char *start = s;
        if (i == nnames - 1) {
            s += strlen(s);
        } else {
            while (*s && *s != ' ' && *s != '\t') s++;
        }
        char *val = xstrndup(start, (size_t)(s - start));
        var_set(&sh->vars, names[i], val);
        xfree(val);
    }
    sb_free(&line);
    return eof ? 1 : 0;
}

/* ------------------------------------------------------------------ test */

typedef struct {
    char **args;
    int n;
    int pos;
    int err;
} testctx;

static int t_or(testctx *c);

static int file_test(const char *op, const char *path) {
    wchar_t *w = path_to_win(path);
    DWORD attr = GetFileAttributesW(w);
    xfree(w);
    int exists = attr != INVALID_FILE_ATTRIBUTES;
    if (strcmp(op, "-e") == 0) return exists;
    if (strcmp(op, "-f") == 0) return exists && !(attr & FILE_ATTRIBUTE_DIRECTORY);
    if (strcmp(op, "-d") == 0) return exists && (attr & FILE_ATTRIBUTE_DIRECTORY);
    if (strcmp(op, "-L") == 0 || strcmp(op, "-h") == 0)
        return exists && (attr & FILE_ATTRIBUTE_REPARSE_POINT);
    if (strcmp(op, "-s") == 0) return exists && ws_file_size(path) > 0;
    if (strcmp(op, "-r") == 0) return exists;
    if (strcmp(op, "-w") == 0) {
        if (!exists) return 0;
        if (attr & FILE_ATTRIBUTE_READONLY) return 0;
        return 1;
    }
    if (strcmp(op, "-x") == 0) {
        if (!exists) return 0;
        const char *ext = strrchr(path, '.');
        return ext && (ws_strcasecmp(ext, ".exe") == 0 || ws_strcasecmp(ext, ".bat") == 0 ||
                       ws_strcasecmp(ext, ".cmd") == 0 || ws_strcasecmp(ext, ".com") == 0);
    }
    if (strcmp(op, "-b") == 0 || strcmp(op, "-c") == 0 || strcmp(op, "-p") == 0 ||
        strcmp(op, "-S") == 0)
        return 0;
    return 0;
}

static char *t_peek(testctx *c) {
    if (c->pos >= c->n) return NULL;
    return c->args[c->pos];
}

static int t_primary(testctx *c) {
    char *a = t_peek(c);
    if (!a) {
        c->err = 1;
        return 0;
    }
    if (strcmp(a, "!") == 0) {
        c->pos++;
        return !t_primary(c);
    }
    if (strcmp(a, "(") == 0) {
        c->pos++;
        int v = t_or(c);
        if (t_peek(c) && strcmp(t_peek(c), ")") == 0) c->pos++;
        else c->err = 1;
        return v;
    }
    /* unary operators */
    if (a[0] == '-' && a[1] && !a[2] && strchr("efdLsrwxbcpSznth", a[1])) {
        if (c->pos + 1 >= c->n) {
            c->err = 1;
            return 0;
        }
        char *arg = c->args[c->pos + 1];
        if (strcmp(a, "-z") == 0) {
            c->pos += 2;
            return arg[0] == 0;
        }
        if (strcmp(a, "-n") == 0) {
            c->pos += 2;
            return arg[0] != 0;
        }
        if (a[1] == 't') {
            c->pos += 2;
            long fd;
            if (parse_long(arg, &fd) != 0) return 0;
            return 0;
        }
        c->pos += 2;
        return file_test(a, arg);
    }
    /* binary operator */
    if (c->pos + 2 < c->n) {
        char *op = c->args[c->pos + 1];
        char *rhs = c->args[c->pos + 2];
        int is_bin = 0, result = 0;
        if (strcmp(op, "=") == 0 || strcmp(op, "==") == 0) {
            is_bin = 1;
            result = strcmp(a, rhs) == 0;
        } else if (strcmp(op, "!=") == 0) {
            is_bin = 1;
            result = strcmp(a, rhs) != 0;
        } else if (strcmp(op, "-nt") == 0 || strcmp(op, "-ot") == 0) {
            /* 按修改时间比较两个文件；不存在的文件在 GNU 里排在最前/最后 */
            wchar_t *wa = path_to_win(a), *wb = path_to_win(rhs);
            if (!wa || !wb) {
                xfree(wa);
                xfree(wb);
                c->err = 1;
                return 0;
            }
            HANDLE ha = CreateFileW(wa, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                                    OPEN_EXISTING, 0, NULL);
            HANDLE hb = CreateFileW(wb, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                                    OPEN_EXISTING, 0, NULL);
            int ea = ha != INVALID_HANDLE_VALUE, eb = hb != INVALID_HANDLE_VALUE;
            if (!ea && !eb) {
                result = 0;
            } else if (!ea) {
                result = (op[1] == 'o'); /* a 缺失：a 比 b 旧 */
            } else if (!eb) {
                result = (op[1] == 'n'); /* b 缺失：b 最旧，a 比它新 */
            } else {
                FILETIME ac, aa, aw, bc, ba, bw;
                int cmp = 0;
                if (GetFileTime(ha, &ac, &aa, &aw) && GetFileTime(hb, &bc, &ba, &bw))
                    cmp = CompareFileTime(&aw, &bw);
                result = (op[1] == 'n') ? (cmp > 0) : (cmp < 0);
            }
            if (ea) CloseHandle(ha);
            if (eb) CloseHandle(hb);
            xfree(wa);
            xfree(wb);
            is_bin = 1;
        } else if (strcmp(op, "-eq") == 0 || strcmp(op, "-ne") == 0 || strcmp(op, "-lt") == 0 ||
                   strcmp(op, "-le") == 0 || strcmp(op, "-gt") == 0 || strcmp(op, "-ge") == 0) {
            is_bin = 1;
            long l = 0, r = 0;
            if (parse_long(a, &l) != 0 || parse_long(rhs, &r) != 0) {
                errf("test: %s: integer expression expected\n", a);
                c->err = 1;
                return 0;
            }
            if (op[1] == 'e' && op[2] == 'q') result = (l == r);
            else if (op[2] == 'e' && op[1] == 'n') result = (l != r);
            else if (op[2] == 't' && op[1] == 'l') result = (l < r);
            else if (op[2] == 't' && op[1] == 'g') result = (l > r);
            else if (op[2] == 'e' && op[1] == 'l') result = (l <= r);
            else result = (l >= r);
        }
        if (is_bin) {
            c->pos += 3;
            return result;
        }
    }
    c->pos++;
    return a[0] != 0;
}

static int t_and(testctx *c) {
    int v = t_primary(c);
    while (t_peek(c) && strcmp(t_peek(c), "-a") == 0) {
        c->pos++;
        int r = t_primary(c);
        v = v && r;
    }
    return v;
}

static int t_or(testctx *c) {
    int v = t_and(c);
    while (t_peek(c) && strcmp(t_peek(c), "-o") == 0) {
        c->pos++;
        int r = t_and(c);
        v = v || r;
    }
    return v;
}

/* test/[ 的求值器：递归下降处理 !、-a、-o 与括号，叶子是文件测试和
 * 字符串/数值比较。[ 形式要求最后一个参数是 ]，否则报错。
 * 表达式非法返回 2，与 GNU test 的约定一致。
 */
static int do_test(int argc, char **argv, int bracketed) {
    testctx c;
    c.args = argv;
    c.n = argc;
    c.pos = 0;
    c.err = 0;
    if (bracketed) {
        if (argc < 2 || strcmp(argv[argc - 1], "]") != 0) {
            errf("[: missing `]'\n");
            return 2;
        }
        c.args = argv + 1;
        c.n = argc - 2;
    }
    if (c.n == 0) return 1;
    int v = t_or(&c);
    if (c.err || c.pos != c.n) {
        errf("test: syntax error\n");
        return 2;
    }
    return v ? 0 : 1;
}

BI(bi_test) {
    (void)sh;
    return do_test(argc - 1, argv + 1, 0);
}

BI(bi_bracket) {
    (void)sh;
    return do_test(argc, argv, 1);
}

/* ------------------------------------------------------------------ hash */

/* 我们没有持久化的命令哈希表（每次查找都走 PATH），所以 `hash` 只回报状态，
   `hash -r` 是合法的空操作——这比假装维护一张表更诚实 */
BI(bi_hash) {
    (void)sh;
    if (argc > 1 && strcmp(argv[1], "-r") == 0) return 0;
    out("hash: hash table empty\n");
    return 0;
}

/* ------------------------------------------------------------------ jobs */

BI(bi_jobs) {
    job_list(sh);
    return 0;
}

BI(bi_fg) {
    if (!sh->jobs) {
        errf("fg: no current job\n");
        return 1;
    }
    job *j = sh->jobs;
    while (j->next) j = j->next;
    outf("%s\n", j->cmdline);
    int st = 0;
    job_wait_id(sh, j->id, &st);
    return st;
}

BI(bi_bg) {
    if (!sh->jobs) {
        errf("bg: no current job\n");
        return 1;
    }
    return 0;
}

BI(bi_wait) {
    int st = 0;
    if (argc > 1) {
        long id;
        if (parse_long(argv[1], &id) == 0) {
            if (job_wait_id(sh, (int)id, &st) < 0) {
                errf("wait: %s: no such job\n", argv[1]);
                return 127;
            }
            return st;
        }
    }
    job_reap(sh, 1);
    /* `wait` with no operands reaps every job and, like bash, reports success;
       the individual statuses were available through `wait $!`. */
    job *j = sh->jobs;
    while (j) {
        job *next = j->next;
        if (j->done) job_unlink(sh, j);
        j = next;
    }
    return st;
}

/* command：-v/-V 只查询（内建、applet、函数、外部程序），不带选项时跳过
 * 函数查找直接执行，用于在函数体内调用同名的外部命令。
 */
BI(bi_command) {
    if (argc > 1 && strcmp(argv[1], "-v") == 0) {
        int status = 0;
        for (int i = 2; i < argc; i++) {
            if (builtin_lookup(argv[i]) >= 0 || applet_lookup(argv[i])) {
                out(argv[i]);
                out("\n");
            } else {
                char *p = find_executable(sh, argv[i]);
                if (p) {
                    out(p);
                    out("\n");
                    xfree(p);
                } else status = 1;
            }
        }
        return status;
    }
    if (argc < 2) return 0;
    return spawn_external(sh, argv + 1, ws_io->in, ws_io->outh, ws_io->errh, 1, NULL, NULL);
}

/* compgen：按前缀生成补全候选。bash 把它做成内建，因为它要读别名、变量、
 * 函数和 PATH；这里同样放在内建层。支持 -a/-b/-c/-d/-f/-v/-A/-W 的常用
 * 组合，输出排序后去重，便于 `compgen -c | grep ...` 这类脚本使用。 */
static int compgen_cmp(const void *a, const void *b) {
    return strcmp(*(const char *const *)a, *(const char *const *)b);
}

static void compgen_add(strvec *out, const char *s, const char *prefix) {
    if (!s || !*s) return;
    size_t n = strlen(prefix);
    if (n && strncmp(s, prefix, n) != 0) return;
    for (size_t i = 0; i < out->count; i++)
        if (strcmp(out->items[i], s) == 0) return;
    sv_push(out, s);
}

static void compgen_path(strvec *out, const char *prefix) {
    const char *path = var_get(&g_shell->vars, "PATH");
    if (!path) return;
    char *copy = xstrdup(path);
    char *save = NULL;
    for (char *dir = ws_strtok(copy, ";", &save); dir; dir = ws_strtok(NULL, ";", &save)) {
        if (!*dir) continue;
        char pat[MAX_PATH * 2];
        snprintf(pat, sizeof(pat), "%s\\%s*", dir, prefix);
        wchar_t *wp = u8_to_w(pat);
        WIN32_FIND_DATAW fd;
        HANDLE h = FindFirstFileW(wp, &fd);
        xfree(wp);
        if (h == INVALID_HANDLE_VALUE) continue;
        do {
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
            char *name = w_to_u8(fd.cFileName);
            if (!name) continue;
            char *dot = strrchr(name, '.');
            int is_cmd = dot && (ws_strcasecmp(dot, ".exe") == 0 || ws_strcasecmp(dot, ".com") == 0 ||
                                 ws_strcasecmp(dot, ".bat") == 0 || ws_strcasecmp(dot, ".cmd") == 0 ||
                                 ws_strcasecmp(dot, ".ps1") == 0);
            if (!is_cmd) { /* PATH 里的 DLL/配置/清单不是命令，别混进补全 */
                xfree(name);
                continue;
            }
            *dot = 0;
            compgen_add(out, name, prefix);
            xfree(name);
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    xfree(copy);
}

static void compgen_files(strvec *out, const char *prefix, int dirs_only) {
    char pat[MAX_PATH];
    snprintf(pat, sizeof(pat), "%s*", prefix);
    wchar_t *wp = u8_to_w(pat);
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(wp, &fd);
    xfree(wp);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        int isdir = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
        if (dirs_only && !isdir) continue;
        if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
        char *name = w_to_u8(fd.cFileName);
        compgen_add(out, name, prefix);
        xfree(name);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
}

BI(bi_compgen) {
    int do_alias = 0, do_builtin = 0, do_command = 0, do_dir = 0, do_file = 0, do_var = 0;
    strvec words;
    sv_init(&words);
    int i = 1;
    for (; i < argc; i++) {
        const char *a = argv[i];
        if (strcmp(a, "--") == 0) { i++; break; }
        if (a[0] != '-') break;
        if (strcmp(a, "-A") == 0 && i + 1 < argc) {
            const char *what = argv[++i];
            if (strcmp(what, "alias") == 0) do_alias = 1;
            else if (strcmp(what, "builtin") == 0) do_builtin = 1;
            else if (strcmp(what, "command") == 0) do_command = 1;
            else if (strcmp(what, "directory") == 0) do_dir = 1;
            else if (strcmp(what, "file") == 0) do_file = 1;
            else if (strcmp(what, "variable") == 0) do_var = 1;
            continue;
        }
        if (strcmp(a, "-W") == 0 && i + 1 < argc) {
            char *copy = xstrdup(argv[++i]);
            char *save = NULL;
            for (char *w = ws_strtok(copy, " \t", &save); w; w = ws_strtok(NULL, " \t", &save))
                sv_push(&words, w);
            xfree(copy);
            continue;
        }
        for (const char *p = a + 1; *p; p++) {
            switch (*p) {
            case 'a': do_alias = 1; break;
            case 'b': do_builtin = 1; break;
            case 'c': do_command = 1; break;
            case 'd': do_dir = 1; break;
            case 'f': do_file = 1; break;
            case 'v': do_var = 1; break;
            case 'k': break; /* keyword completion：本 shell 的关键字很少，忽略 */
            default:
                errf("compgen: invalid option -- '%c'\n", *p);
                sv_free(&words);
                return 2;
            }
        }
    }
    const char *prefix = (i < argc) ? argv[i] : "";
    /* 不带任何动作时 bash 只列出 -W 的词；这里也接受 */
    if (!do_alias && !do_builtin && !do_command && !do_dir && !do_file && !do_var &&
        words.count == 0)
        do_command = 1;

    strvec cand;
    sv_init(&cand);
    if (do_alias)
        for (size_t k = 0; k < g_shell->aliases.count; k++)
            compgen_add(&cand, g_shell->aliases.items[k].name, prefix);
    if (do_var)
        for (size_t k = 0; k < g_shell->vars.count; k++)
            compgen_add(&cand, g_shell->vars.items[k].name, prefix);
    if (do_builtin)
        for (size_t k = 0; k < builtin_count(); k++)
            compgen_add(&cand, builtin_name_at(k), prefix);
    if (do_command) {
        for (size_t k = 0; k < builtin_count(); k++)
            compgen_add(&cand, builtin_name_at(k), prefix);
        size_t n = 0;
        const applet_def *tab = applet_table(&n);
        for (size_t k = 0; k < n; k++) compgen_add(&cand, tab[k].name, prefix);
        for (size_t k = 0; k < g_shell->funcs.count; k++)
            compgen_add(&cand, g_shell->funcs.items[k].name, prefix);
        compgen_path(&cand, prefix);
    }
    if (do_dir) compgen_files(&cand, prefix, 1);
    if (do_file) compgen_files(&cand, prefix, 0);
    for (size_t k = 0; k < words.count; k++) compgen_add(&cand, words.items[k], prefix);
    qsort(cand.items, cand.count, sizeof(char *), compgen_cmp);
    for (size_t k = 0; k < cand.count; k++) {
        out(cand.items[k]);
        out("\n");
    }
    sv_free(&cand);
    sv_free(&words);
    return 0;
}

BI(bi_help) {
    /* Chinese by design: the summaries live in src\core\man.c next to the man
       pages, so `help` and `man` can never disagree about what a command does */
    if (argc > 1) {
        const ws_doc *d = ws_doc_find(argv[1]);
        if (d) {
            outf("%s - %s\n", d->name, d->summary);
            outf("用法：%s\n", d->usage);
            outf("完整说明：man %s\n", d->name);
            return 0;
        }
        errf("help: 没有 '%s' 这个命令（试试 help 或 man -k 关键词）\n", argv[1]);
        return 1;
    }
    size_t nb = builtin_count();
    outf("内建命令（%zu）：\n", nb);
    for (size_t i = 0; i < nb; i++) {
        const char *n = builtin_name_at(i);
        const char *s = n ? ws_doc_summary(n) : NULL;
        if (!n) continue;
        outf("  %-12s %s\n", n, s ? s : "");
    }
    size_t count = 0;
    const applet_def *tab = applet_table(&count);
    outf("\n外部命令（%zu）：\n", count);
    for (size_t i = 0; i < count; i++) {
        const char *s = ws_doc_summary(tab[i].name);
        outf("  %-12s %s\n", tab[i].name, s ? s : "");
    }
    out("\nhelp 命令      看摘要与用法\n");
    out("man 命令       看完整说明\n");
    out("man -k 关键词  按关键词搜索\n");
    return 0;
}
/* ---------------------------------------------------------------- table */

typedef struct {
    const char *name;
    builtin_fn fn;
    const char *summary;
} builtin_def;

static const builtin_def g_builtins[] = {
    {"cd", bi_cd, "change the working directory"},
    {"pwd", bi_pwd, "print name of current working directory"},
    {"echo", bi_echo, "write arguments to standard output"},
    {"printf", bi_printf, "format and print data"},
    {"export", bi_export, "set export attribute for shell variables"},
    {"unset", bi_unset, "unset values and attributes of shell variables"},
    {"set", bi_set, "set or unset shell options and positional parameters"},
    {"shift", bi_shift, "shift positional parameters"},
    {"local", bi_local, "declare a variable local to the current function"},
    {"return", bi_return, "return from a function with a status"},
    {"break", bi_break, "leave the enclosing loop"},
    {"continue", bi_continue, "resume the next iteration of the enclosing loop"},
    {"alias", bi_alias, "define or display aliases"},
    {"unalias", bi_unalias, "remove alias definitions"},
    {"type", bi_type, "display information about command type"},
    {"history", bi_history, "display the command history list"},
    {"source", bi_source, "execute commands from a file in the current shell"},
    {".", bi_source, "execute commands from a file in the current shell"},
    {"test", bi_test, "evaluate conditional expression"},
    {"[", bi_bracket, "evaluate conditional expression"},
    {"read", bi_read, "read a line from standard input"},
    {"eval", bi_eval, "evaluate arguments as a shell command"},
    {"exec", bi_exec, "replace the shell with the given command"},
    {"exit", bi_exit, "exit the shell"},
    {"logout", bi_exit, "exit a login shell"},
    {"jobs", bi_jobs, "display status of jobs"},
    {"fg", bi_fg, "move job to the foreground"},
    {"bg", bi_bg, "resume a job in the background"},
    {"wait", bi_wait, "wait for job completion"},
    {"true", bi_true, "return a successful result"},
    {"false", bi_false, "return an unsuccessful result"},
    {":", bi_true, "null command"},
    {"help", bi_help, "display help for builtins and applets"},
    {"hash", bi_hash, "remember or report command locations"},
    {"umask", bi_umask, "get or set the file creation mask"},
    {"sudo", bi_sudo, "run one command with SYSTEM privileges"},
    {"su", bi_su, "switch this shell to a root session without timeout"},
    {"command", bi_command, "execute a simple command"},
    {"compgen", bi_compgen, "generate possible completion matches"},
    {NULL, NULL, NULL}};

int builtin_lookup(const char *name) {
    if (!name) return -1;
    for (int i = 0; g_builtins[i].name; i++)
        if (strcmp(g_builtins[i].name, name) == 0 && g_builtins[i].fn) return i;
    return -1;
}

/* 按名称在内建表里查找并调用。表是静态数组，线性查找但只有 38 项；
 * 返回命令退出码，未找到返回 127。
 */
int builtin_run(shell *sh, int argc, char **argv) {
    int idx = builtin_lookup(argv[0]);
    if (idx < 0) return 127;
    return g_builtins[idx].fn(sh, argc, argv);
}

size_t builtin_count(void) {
    size_t n = 0;
    for (int i = 0; g_builtins[i].name; i++)
        if (g_builtins[i].fn) n++;
    return n;
}

const char *builtin_name_at(size_t k) {
    for (int i = 0; g_builtins[i].name; i++) {
        if (!g_builtins[i].fn) continue;
        if (k == 0) return g_builtins[i].name;
        k--;
    }
    return NULL;
}
