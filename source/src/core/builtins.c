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
    int idx = 1;
    if (idx < argc && strcmp(argv[idx], "--") == 0) idx++;
    if (argc - idx > 1) {
        errf("cd: too many arguments\n");
        return 2;
    }
    if (idx < argc) target = argv[idx];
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
        if (cur) xfree((void *)cur);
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
            /* \0NNN：前导 0 之后最多再取 3 位八进制；没有数字时 \0 仍产生 NUL */
            p++;
            size_t before = b->len;
            esc_octal(b, &p, 3);
            if (b->len == before) sb_addc(b, '\0');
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

/* printf 的整数转换按 C 常量规则解析：0x10 是十六进制，010 是八进制。
 * 与 bash 一致：有非法尾随字符时仍输出已解析出的前缀值，但返回非零并告警。 */
static long printf_num(const char *s, int *bad) {
    while (*s == ' ' || *s == '\t' || *s == '\n') s++;
    char *end = NULL;
    long v = strtol(s, &end, 0);
    if (end == s || *end) *bad = 1;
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
    if (strcmp(argv[1], "--") == 0 && argc >= 3) {
        f0 = 2;
    } else if (strcmp(argv[1], "-v") == 0 && argc >= 3) {
        target = argv[2];
        f0 = 3;
        if (f0 < argc && strcmp(argv[f0], "--") == 0) f0++;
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
    int status = 0;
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
            /* 解析 flags、宽度、精度；* 会从参数里取宽度/精度（支持 %*d、%.*s） */
            char flags[16];
            int fn = 0;
            while (*p && strchr("-+ #0", *p) && fn < (int)sizeof(flags) - 1)
                flags[fn++] = *p++;
            flags[fn] = 0;
            int width = 0, has_width = 0;
            if (*p == '*') {
                p++;
                const char *wa = "";
                if (argi < argc) {
                    wa = argv[argi++];
                    consumed = 1;
                }
                long w = strtol(wa, NULL, 10);
                if (w < 0) {
                    if (!strchr(flags, '-') && fn < (int)sizeof(flags) - 1) {
                        flags[fn++] = '-';
                        flags[fn] = 0;
                    }
                    w = -w;
                }
                width = (int)w;
                has_width = 1;
            } else if (isdigit((unsigned char)*p)) {
                const char *ws = p;
                while (isdigit((unsigned char)*p)) p++;
                width = atoi(ws);
                has_width = 1;
            }
            int prec = -1, has_prec = 0;
            if (*p == '.') {
                p++;
                const char *ps = p;
                if (*p == '*') {
                    p++;
                    const char *pa = "";
                    if (argi < argc) {
                        pa = argv[argi++];
                        consumed = 1;
                    }
                    long pr = strtol(pa, NULL, 10);
                    if (pr >= 0) {
                        prec = (int)pr;
                        has_prec = 1;
                    }
                } else {
                    while (isdigit((unsigned char)*p)) p++;
                    prec = (p > ps) ? atoi(ps) : 0;
                    has_prec = 1;
                }
            }
            if (!*p) break;
            char conv = *p;
            char spec[64];
            size_t sn = 0;
            spec[sn++] = '%';
            for (int k = 0; k < fn && sn < sizeof(spec) - 16; k++) spec[sn++] = flags[k];
            if (has_width && sn < sizeof(spec) - 16)
                sn += (size_t)snprintf(spec + sn, sizeof(spec) - sn, "%d", width);
            if (has_prec && sn < sizeof(spec) - 16) {
                spec[sn++] = '.';
                sn += (size_t)snprintf(spec + sn, sizeof(spec) - sn, "%d", prec);
            }
            if (sn < sizeof(spec) - 2) {
                spec[sn++] = conv;
                spec[sn] = 0;
            } else {
                spec[sizeof(spec) - 1] = 0;
            }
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
                if (emit_escapes(&t, arg, 1)) stop = 1;
                if (sn == 2) {
                    /* 无宽度/精度时直接拷贝，保留 %b 展开出的 NUL 及其后的字节 */
                    sb_add(&out, t.data, t.len);
                } else {
                    spec[sn - 1] = 's'; /* 把 %b 当 %s 套用宽度/精度 */
                    strbuf t2;
                    sb_init(&t2);
                    sb_printf(&t2, spec, sb_cstr(&t));
                    sb_add(&out, t2.data, t2.len);
                    sb_free(&t2);
                }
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
                if (*arg == '\'' || *arg == '"') {
                    v = (unsigned char)arg[1];
                } else {
                    int bad = 0;
                    v = printf_num(arg, &bad);
                    if (bad) {
                        errf("printf: %s: invalid number\n", arg);
                        status = 1;
                    }
                }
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
                const char *fa = arg;
                while (*fa == ' ' || *fa == '\t' || *fa == '\n') fa++;
                char *fend = NULL;
                double d = strtod(fa, &fend);
                if (fend == fa || *fend) {
                    errf("printf: %s: invalid number\n", arg);
                    status = 1;
                }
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
        int rc = shell_var_assign(g_shell, target, sb_cstr(&out), 0, 0);
        if (rc < 0) {
            errf("printf: %s: %s\n", target, var_error_reason(rc));
            if (rc == VAR_ERR_ARITH && !g_shell->interactive) {
                g_shell->exit_requested = 1;
                g_shell->exit_code = 1;
            }
            status = 1;
        }
    } else {
        io_write(ws_io, 0, out.data ? out.data : "", out.len);
    }
    sb_free(&out);
    return status;
}

/* --------------------------------------------------------------- variables */

static void builtin_var_error(const char *cmd, const char *orig, int rc) {
    if (rc == VAR_ERR_NAME)
        errf("%s: `%s': not a valid identifier\n", cmd, orig ? orig : "");
    else if (rc == VAR_ERR_REF)
        errf("%s: `%s': invalid variable name for name reference\n", cmd, orig ? orig : "");
    else
        errf("%s: %s: %s\n", cmd, orig ? orig : "", var_error_reason(rc));
}

/* 非交互脚本里的整数属性算术语法错误与 bash 一样终止整个 shell。 */
static void builtin_arith_fatal(shell *sh, int rc) {
    if (rc == VAR_ERR_ARITH && sh && !sh->interactive) {
        sh->exit_requested = 1;
        sh->exit_code = 1;
    }
}

/* declare/export/readonly 输出时按 bash 的双引号形式转义值。 */
static char *decl_quote(const char *s) {
    strbuf b;
    sb_init(&b);
    for (const char *p = s ? s : ""; *p; p++) {
        switch (*p) {
        case '\\': sb_adds(&b, "\\\\"); break;
        case '"': sb_adds(&b, "\\\""); break;
        case '$': sb_adds(&b, "\\$"); break;
        case '`': sb_adds(&b, "\\`"); break;
        case '\n': sb_adds(&b, "\\n"); break;
        case '\t': sb_adds(&b, "\\t"); break;
        case '\r': sb_adds(&b, "\\r"); break;
        default: sb_addc(&b, *p); break;
        }
    }
    return sb_steal(&b);
}

static void print_decl_entry(const var *v) {
    char flags[8];
    int n = 0;
    if (v->integer) flags[n++] = 'i';
    if (v->nameref) flags[n++] = 'n';
    if (v->readonly) flags[n++] = 'r';
    if (v->trace) flags[n++] = 't';
    if (v->exported) flags[n++] = 'x';
    if (v->lower) flags[n++] = 'l';
    else if (v->upper) flags[n++] = 'u';
    flags[n] = '\0';
    if (n)
        outf("declare -%s %s", flags, astr_cstr(v->name));
    else
        outf("declare -- %s", astr_cstr(v->name));
    if (v->value) {
        char *q = decl_quote(astr_cstr(v->value));
        outf("=\"%s\"", q);
        xfree(q);
    }
    outf("\n");
}

static int decl_key_matches(const char *key, const char *base, size_t bl) {
    size_t kl = strlen(key);
    return kl > bl + 2 && strncmp(key, base, bl) == 0 && key[bl] == '[' &&
           key[kl - 1] == ']';
}

/* 数组元素排序：整数下标按数值，其余按文本。 */
static int decl_subscript_cmp(const char *ka, const char *kb, int kind) {
    const char *sa = strchr(ka, '[') + 1;
    const char *sb = strchr(kb, '[') + 1;
    if (kind == 2) return strcmp(sa, sb);
    char *ea = NULL, *eb = NULL;
    long ia = strtol(sa, &ea, 10), ib = strtol(sb, &eb, 10);
    if (ea && *ea == ']' && eb && *eb == ']') {
        if (ia < ib) return -1;
        if (ia > ib) return 1;
        return 0;
    }
    return strcmp(sa, sb);
}

static int collect_array_entries(shell *sh, const char *base, int kind, var ***out) {
    size_t bl = strlen(base);
    size_t cnt = 0;
    var **arr = (var **)xmalloc(sizeof(var *) * (sh->vars.count ? sh->vars.count : 1));
    for (size_t i = 0; i < sh->vars.count; i++) {
        var *v = sh->vars.items[i];
        if (!v || !decl_key_matches(astr_cstr(v->name), base, bl)) continue;
        arr[cnt++] = v;
    }
    for (size_t i = 1; i < cnt; i++) {
        var *key = arr[i];
        size_t j = i;
        while (j > 0 && decl_subscript_cmp(astr_cstr(arr[j - 1]->name),
                                          astr_cstr(key->name), kind) > 0) {
            arr[j] = arr[j - 1];
            j--;
        }
        arr[j] = key;
    }
    *out = arr;
    return (int)cnt;
}

/* Bash 打印关联数组键：简单标识符/路径样字符裸写，其余加双引号。 */
static int assoc_key_is_bare(const char *s) {
    if (!s || !*s) return 0;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        if (isalnum(*p) || strchr("_./+-@%:,", (int)*p)) continue;
        return 0;
    }
    return 1;
}

static void print_array_decl(shell *sh, const char *base, var **arr, int cnt) {
    char extra[8];
    int n = 0;
    var *bv = NULL;
    for (size_t i = 0; i < sh->vars.count; i++)
        if (sh->vars.items[i] && strcmp(astr_cstr(sh->vars.items[i]->name), base) == 0) {
            bv = sh->vars.items[i];
            break;
        }
    int kind = (bv && bv->array) ? bv->array : 1;
    if (bv) {
        if (bv->readonly) extra[n++] = 'r';
        if (bv->trace) extra[n++] = 't';
        if (bv->exported) extra[n++] = 'x';
    }
    extra[n] = '\0';
    int initialized = cnt > 0 || (bv && bv->array_init);
    if (!initialized) {
        outf("declare -%c%s %s\n", kind == 2 ? 'A' : 'a', extra, base);
        return;
    }
    outf("declare -%c%s %s=(", kind == 2 ? 'A' : 'a', extra, base);
    for (int i = 0; i < cnt; i++) {
        const char *k = astr_cstr(arr[i]->name);
        const char *lb = strchr(k, '[');
        size_t kl = strlen(k);
        size_t inner_len = kl > (size_t)(lb - k) + 2 ? kl - (size_t)(lb - k) - 2 : 0;
        char *sub = xstrndup(lb + 1, inner_len);
        char *q = decl_quote(arr[i]->value ? astr_cstr(arr[i]->value) : "");
        if (kind == 2) {
            if (assoc_key_is_bare(sub))
                outf("%s[%s]=\"%s\"", i ? " " : "", sub, q);
            else {
                char *kq = decl_quote(sub);
                outf("%s[\"%s\"]=\"%s\"", i ? " " : "", kq, q);
                xfree(kq);
            }
        } else {
            outf("%s[%s]=\"%s\"", i ? " " : "", sub, q);
        }
        xfree(q);
        xfree(sub);
    }
    if (kind == 2 && cnt > 0) outf(" )\n");
    else outf(")\n");
}

static int print_decl_name(shell *sh, const char *name, const char *cmd) {
    var *v = NULL;
    for (size_t i = 0; i < sh->vars.count; i++)
        if (sh->vars.items[i] && strcmp(astr_cstr(sh->vars.items[i]->name), name) == 0) {
            v = sh->vars.items[i];
            break;
        }
    if (v && v->array) {
        int kind = v->array;
        var **arr = NULL;
        int cnt = collect_array_entries(sh, name, kind, &arr);
        print_array_decl(sh, name, arr, cnt);
        xfree(arr);
        return 0;
    }
    if (v) {
        print_decl_entry(v);
        return 0;
    }
    var **arr = NULL;
    int cnt = collect_array_entries(sh, name, 1, &arr);
    if (cnt > 0) {
        print_array_decl(sh, name, arr, cnt);
        xfree(arr);
        return 0;
    }
    xfree(arr);
    errf("%s: %s: not found\n", cmd, name);
    return 1;
}

static void sv_push_unique(strvec *sv, const char *s) {
    for (size_t i = 0; i < sv->count; i++)
        if (strcmp(sv->items[i], s) == 0) return;
    sv_push(sv, s);
}

static void sv_sort_str(strvec *sv) {
    for (size_t i = 1; i < sv->count; i++) {
        char *key = sv->items[i];
        size_t j = i;
        while (j > 0 && strcmp(sv->items[j - 1], key) > 0) {
            sv->items[j] = sv->items[j - 1];
            j--;
        }
        sv->items[j] = key;
    }
}

static int print_all_decls(shell *sh, int readonly_only, const char *cmd) {
    strvec names;
    sv_init(&names);
    for (size_t i = 0; i < sh->vars.count; i++) {
        var *v = sh->vars.items[i];
        if (!v) continue;
        const char *n = astr_cstr(v->name);
        const char *br = strchr(n, '[');
        if (br) {
            size_t bl = (size_t)(br - n);
            if (bl > 0 && bl < VAR_NAME_MAX) {
                char base[VAR_NAME_MAX];
                memcpy(base, n, bl);
                base[bl] = '\0';
                sv_push_unique(&names, base);
            }
        } else {
            sv_push_unique(&names, n);
        }
    }
    sv_sort_str(&names);
    for (size_t i = 0; i < names.count; i++) {
        if (!readonly_only) {
            print_decl_name(sh, names.items[i], cmd);
            continue;
        }
        var *v = NULL;
        for (size_t k = 0; k < sh->vars.count; k++)
            if (sh->vars.items[k] && strcmp(astr_cstr(sh->vars.items[k]->name), names.items[i]) == 0) {
                v = sh->vars.items[k];
                break;
            }
        if (v && v->readonly) print_decl_name(sh, names.items[i], cmd);
    }
    sv_free(&names);
    return 0;
}

BI(bi_export) {
    int argi = 1;
    int unexport = 0;
    for (; argi < argc; argi++) {
        const char *a = argv[argi];
        if (strcmp(a, "--") == 0) {
            argi++;
            break;
        }
        if (a[0] != '-' || !a[1]) break;
        for (const char *p = a + 1; *p; p++) {
            if (*p == 'p') continue;
            if (*p == 'n') {
                unexport = 1;
                continue;
            }
            errf("export: -%c: invalid option\n", *p);
            return 2;
        }
    }
    if (argi >= argc) {
        /* `export`、`export -p`、`export -n` 无操作数时都列出已导出变量。 */
        for (size_t i = 0; i < sh->vars.count; i++) {
            var *v = sh->vars.items[i];
            if (!v->exported || v->nameref) continue;
            print_decl_entry(v);
        }
        return 0;
    }
    int status = 0;
    for (; argi < argc; argi++) {
        char *eq = strchr(argv[argi], '=');
        if (unexport) {
            if (eq) {
                char *name = xstrndup(argv[argi], (size_t)(eq - argv[argi]));
                int rc = shell_var_assign(sh, name, eq + 1, 0, 0);
                if (rc < 0) {
                    builtin_var_error("export", rc == VAR_ERR_NAME ? argv[argi] : name, rc);
                    builtin_arith_fatal(sh, rc);
                    status = 1;
                } else {
                    rc = var_unexport(&sh->vars, name);
                    if (rc < 0) {
                        builtin_var_error("export", name, rc);
                        status = 1;
                    }
                }
                xfree(name);
            } else {
                int rc = var_unexport(&sh->vars, argv[argi]);
                if (rc < 0) {
                    builtin_var_error("export", argv[argi], rc);
                    status = 1;
                }
            }
        } else if (eq) {
            char *name = xstrndup(argv[argi], (size_t)(eq - argv[argi]));
            int rc = shell_var_assign(sh, name, eq + 1, 0, 1);
            if (rc < 0) {
                builtin_var_error("export", rc == VAR_ERR_NAME ? argv[argi] : name, rc);
                builtin_arith_fatal(sh, rc);
                status = 1;
            }
            xfree(name);
        } else {
            int rc = var_export(&sh->vars, argv[argi]);
            if (rc < 0) {
                builtin_var_error("export", argv[argi], rc);
                status = 1;
            }
        }
        if (sh->exit_requested) break;
    }
    return status;
}

static int unset_name_exists(shell *sh, const char *name) {
    char resolved[VAR_NAME_MAX];
    const char *alt = NULL;
    if (var_resolve_name(&sh->vars, name, resolved, sizeof resolved) == 0) alt = resolved;
    size_t nl = strlen(name);
    size_t al = alt ? strlen(alt) : 0;
    for (size_t i = 0; i < sh->vars.count; i++) {
        var *v = sh->vars.items[i];
        if (!v) continue;
        const char *vn = astr_cstr(v->name);
        if (strcmp(vn, name) == 0 || (alt && strcmp(vn, alt) == 0)) return 1;
        if (!strchr(name, '[') && strncmp(vn, name, nl) == 0 && vn[nl] == '[') return 1;
        if (alt && !strchr(alt, '[') && strncmp(vn, alt, al) == 0 && vn[al] == '[') return 1;
    }
    return 0;
}

BI(bi_unset) {
    int funcs = 0;
    int var_only = 0;
    int nameref_only = 0;
    int status = 0;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-v") == 0) {
            funcs = 0;
            var_only = 1;
            continue;
        }
        if (strcmp(argv[i], "-f") == 0) {
            funcs = 1;
            continue;
        }
        if (strcmp(argv[i], "-n") == 0) {
            nameref_only = 1;
            continue;
        }
        if (strcmp(argv[i], "--") == 0) continue;
        if (funcs) {
            if (!func_find(&sh->funcs, argv[i])) status = 1;
            else func_unset(&sh->funcs, argv[i]);
            continue;
        }
        int existed = unset_name_exists(sh, argv[i]);
        int rc = nameref_only ? var_unset_n(&sh->vars, argv[i]) : var_unset(&sh->vars, argv[i]);
        if (rc < 0) {
            if (rc == VAR_ERR_READONLY)
                errf("unset: %s: cannot unset: readonly variable\n", argv[i]);
            else if (rc == VAR_ERR_CIRCULAR)
                errf("unset: %s: circular name reference\n", argv[i]);
            else
                errf("unset: %s: %s\n", argv[i], var_error_reason(rc));
            status = 1;
            continue;
        }
        if (!nameref_only && !var_only && !existed && func_find(&sh->funcs, argv[i]))
            func_unset(&sh->funcs, argv[i]);
    }
    return status;
}

static int var_cmp(const void *a, const void *b) {
    const var *va = *(const var *const *)a;
    const var *vb = *(const var *const *)b;
    return strcmp(astr_cstr(va->name), astr_cstr(vb->name));
}

BI(bi_set) {
    int argi = 1;
    int status = 0;
    if (argc == 1) {
        var **list = (var **)xmalloc(sizeof(var *) * (sh->vars.count ? sh->vars.count : 1));
        for (size_t i = 0; i < sh->vars.count; i++) list[i] = sh->vars.items[i];
        qsort(list, sh->vars.count, sizeof(var *), var_cmp);
        for (size_t i = 0; i < sh->vars.count; i++)
            if (list[i]->value) outf("%s='%s'\n", astr_cstr(list[i]->name), astr_cstr(list[i]->value));
        xfree(list);
        return 0;
    }
    for (; argi < argc; argi++) {
        const char *a = argv[argi];
        if (strcmp(a, "--") == 0) {
            /* `set -- a b c` replaces the positional parameters */
            astrvec_clear(sh->args);
            for (int k = argi + 1; k < argc; k++) astrvec_push(sh->args, argv[k]);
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
                case 'C': sh->noclobber = on; break;
                case 'v': break;
                case 'o': {
                    if (argi + 1 < argc) {
                        argi++;
                        if (strcmp(argv[argi], "pipefail") == 0) sh->pipefail = on;
                        else if (strcmp(argv[argi], "nounset") == 0) sh->nounset = on;
                        else if (strcmp(argv[argi], "errexit") == 0) sh->errexit = on;
                        else if (strcmp(argv[argi], "noclobber") == 0) sh->noclobber = on;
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

/* shopt — 目前支持 nullglob；其他选项明确报错，不假装生效。 */
BI(bi_shopt) {
    int set = -1, quiet = 0;
    int argi = 1;
    for (; argi < argc; argi++) {
        const char *a = argv[argi];
        if (strcmp(a, "--") == 0) {
            argi++;
            break;
        }
        if (a[0] != '-' || !a[1]) break;
        for (const char *p = a + 1; *p; p++) {
            switch (*p) {
            case 's': set = 1; break;
            case 'u': set = 0; break;
            case 'q': quiet = 1; break;
            default:
                errf("shopt: invalid option -- '%c'\n", *p);
                return 2;
            }
        }
    }
    if (argi >= argc) {
        if (!quiet) outf("%-20s\t%s\n", "nullglob", sh->nullglob ? "on" : "off");
        return 0;
    }
    int status = 0;
    for (; argi < argc; argi++) {
        const char *name = argv[argi];
        int *opt = NULL;
        if (strcmp(name, "nullglob") == 0) opt = &sh->nullglob;
        else {
            errf("shopt: %s: invalid shell option name\n", name);
            status = 1;
            continue;
        }
        if (set >= 0) *opt = set;
        else if (quiet) {
            if (!*opt) status = 1;
        } else {
            outf("%-20s\t%s\n", name, *opt ? "on" : "off");
        }
    }
    return status;
}

/* `declare`/`typeset`/`local`/`readonly` 共用的变量属性与作用域逻辑。
   - 函数里 `local` 和裸 `declare` 都是局部：第一次见到名字时压栈保存旧条目，
     再写入全新条目；`declare -g` 越过局部遮蔽写最外层（全局）快照。
   - `declare -n` / `local -n` 操作引用条目自身，裸 declare/readonly/export
     遇到已存在的 nameref 则操作目标变量。
   - 无值声明创建“未设置”条目（value == NULL），与 bash 的 `${x-unset}` 一致。 */
enum { DECL_DECLARE = 0, DECL_LOCAL = 1, DECL_READONLY = 2 };

static int frame_has_local(shell *sh, const char *name) {
    if (sh->nframes <= 0) return 0;
    varframe *fr = &sh->frames[sh->nframes - 1];
    for (size_t k = 0; k < fr->count; k++)
        if (fr->items[k]->name && strcmp(astr_cstr(fr->items[k]->name), name) == 0)
            return 1;
    return 0;
}

/* 最外层函数的快照保存的是进入第一层局部作用域之前的（全局）值。 */
static var_saved *outermost_frame_snapshot(shell *sh, const char *name) {
    for (int i = 0; i < sh->nframes; i++) {
        varframe *fr = &sh->frames[i];
        for (size_t k = 0; k < fr->count; k++)
            if (fr->items[k]->name && strcmp(astr_cstr(fr->items[k]->name), name) == 0)
                return fr->items[k];
    }
    return NULL;
}

static void saved_apply_attrs(var_saved *sv, int attrs) {
    if (attrs & VAR_F_EXPORTED) sv->exported = 1;
    if (attrs & VAR_F_READONLY) sv->readonly = 1;
    if (attrs & VAR_F_INTEGER) sv->integer = 1;
    if (attrs & VAR_F_TRACE) sv->trace = 1;
    if (attrs & VAR_F_ASSOC) sv->array = 2;
    else if (attrs & VAR_F_INDEXED) sv->array = 1;
    if ((attrs & (VAR_F_LOWER | VAR_F_UPPER)) == (VAR_F_LOWER | VAR_F_UPPER)) {
        sv->lower = 0;
        sv->upper = 0;
    } else if (attrs & VAR_F_LOWER) {
        sv->lower = 1;
        sv->upper = 0;
    } else if (attrs & VAR_F_UPPER) {
        sv->upper = 1;
        sv->lower = 0;
    }
}

static int global_declare_apply(shell *sh, const char *name, const char *value,
                                int has_value, int attrs) {
    var_saved *sv = outermost_frame_snapshot(sh, name);
    if (!sv) return var_declare(&sh->vars, name, value, has_value, attrs);
    int want_ref = (attrs & VAR_F_NAMEREF) != 0;
    if (want_ref) {
        if (sv->had && sv->readonly) {
            if (!has_value && sv->nameref) return VAR_OK;
            return VAR_ERR_READONLY;
        }
        if (!has_value) {
            if (!sv->had) {
                sv->had = 1;
                astr_set(&sv->value, NULL);
                sv->nameref = 1;
            } else if (!sv->nameref) {
                const char *old = sv->value ? astr_cstr(sv->value) : "";
                if (!var_valid_ref_target(old)) return VAR_ERR_REF;
                sv->nameref = 1;
            }
            saved_apply_attrs(sv, attrs);
            return VAR_OK;
        }
        if (!var_valid_ref_target(value)) return VAR_ERR_REF;
        sv->had = 1;
        astr_set(&sv->value, value);
        sv->nameref = 1;
        saved_apply_attrs(sv, attrs);
        return VAR_OK;
    }
    if (sv->had && sv->readonly) {
        if (has_value) return VAR_ERR_READONLY;
        if ((attrs & VAR_F_EXPORTED) && !sv->exported) return VAR_ERR_READONLY;
        return VAR_OK;
    }
    if (sv->had && sv->nameref) {
        /* 被局部变量遮住的全局 nameref：这里无法安全地沿目标链解析，只拒绝
           可能误改引用目标名的带值声明；属性声明仍可叠加。 */
        if (has_value) return VAR_ERR_CIRCULAR;
        saved_apply_attrs(sv, attrs);
        return VAR_OK;
    }
    if (!sv->had) {
        sv->had = 1;
        astr_set(&sv->value, has_value ? (value ? value : "") : NULL);
        sv->exported = 0;
        sv->readonly = 0;
        sv->nameref = 0;
        sv->integer = 0;
        sv->lower = 0;
        sv->upper = 0;
        sv->trace = 0;
        sv->array = 0;
        sv->array_init = 0;
        saved_apply_attrs(sv, attrs);
        return VAR_OK;
    }
    if (has_value) astr_set(&sv->value, value ? value : "");
    saved_apply_attrs(sv, attrs);
    return VAR_OK;
}

static int print_frame_locals(shell *sh, const char *cmd) {
    if (sh->nframes <= 0) return 0;
    varframe *fr = &sh->frames[sh->nframes - 1];
    strvec names;
    sv_init(&names);
    for (size_t k = 0; k < fr->count; k++)
        if (fr->items[k]->name) sv_push_unique(&names, astr_cstr(fr->items[k]->name));
    sv_sort_str(&names);
    for (size_t i = 0; i < names.count; i++) {
        var *v = NULL;
        for (size_t k = 0; k < sh->vars.count; k++)
            if (sh->vars.items[k] && strcmp(astr_cstr(sh->vars.items[k]->name), names.items[i]) == 0) {
                v = sh->vars.items[k];
                break;
            }
        (void)v;
        print_decl_name(sh, names.items[i], cmd);
    }
    sv_free(&names);
    (void)cmd;
    return 0;
}

static int declare_functions(shell *sh, int argc, char **argv, int argi,
                             int names_only, const char *cmd) {
    int status = 0;
    if (argi >= argc) {
        for (size_t i = 0; i < sh->funcs.count; i++) {
            shell_func *f = sh->funcs.items[i];
            const char *nm = astr_cstr(f->name);
            if (names_only) {
                outf("declare -f %s\n", nm);
            } else {
                char *src = func_source(f);
                outf("%s\n", src);
                xfree(src);
            }
        }
        return 0;
    }
    for (; argi < argc; argi++) {
        shell_func *f = func_find(&sh->funcs, argv[argi]);
        if (!f) {
            errf("%s: %s: not found\n", cmd, argv[argi]);
            status = 1;
            continue;
        }
        if (names_only) {
            outf("%s\n", argv[argi]);
        } else {
            char *src = func_source(f);
            outf("%s\n", src);
            xfree(src);
        }
    }
    return status;
}

static int declare_common(shell *sh, int argc, char **argv, int mode, const char *cmd) {
    if (mode == DECL_LOCAL && sh->nframes <= 0) {
        errf("local: can only be used in a function\n");
        return 1;
    }
    int p_mode = 0, global_opt = 0, attrs = 0, clear_attrs = 0, func_mode = 0;
    int argi = 1;
    for (; argi < argc; argi++) {
        const char *a = argv[argi];
        if (strcmp(a, "--") == 0) {
            argi++;
            break;
        }
        if ((a[0] != '-' && a[0] != '+') || !a[1]) break;
        int clear = (a[0] == '+');
        for (const char *p = a + 1; *p; p++) {
            char c = *p;
            if (clear) {
                if (mode == DECL_READONLY) {
                    errf("%s: +%c: invalid option\n", cmd, c);
                    return 2;
                }
                if (c == 'n') clear_attrs |= VAR_F_NAMEREF;
                else if (c == 'x') clear_attrs |= VAR_F_EXPORTED;
                else if (c == 'i') clear_attrs |= VAR_F_INTEGER;
                else if (c == 'l') clear_attrs |= VAR_F_LOWER;
                else if (c == 'u') clear_attrs |= VAR_F_UPPER;
                else if (c == 't') clear_attrs |= VAR_F_TRACE;
                else if (c == 'a') clear_attrs |= VAR_F_INDEXED;
                else if (c == 'A') clear_attrs |= VAR_F_ASSOC;
                else if (c == 'r') clear_attrs |= VAR_F_READONLY;
                else {
                    errf("%s: +%c: invalid option\n", cmd, c);
                    return 2;
                }
                continue;
            }
            if (c == 'p') {
                p_mode = 1;
                continue;
            }
            if (c == 'f' || c == 'F') {
                if (mode != DECL_DECLARE) {
                    errf("%s: -%c: invalid option\n", cmd, c);
                    return 2;
                }
                func_mode = (c == 'f') ? 1 : 2;
                continue;
            }
            if (mode == DECL_READONLY) {
                errf("%s: -%c: invalid option\n", cmd, c);
                return 2;
            }
            if (c == 'g') {
                if (mode == DECL_LOCAL) {
                    errf("%s: -g: invalid option\n", cmd);
                    return 2;
                }
                global_opt = 1;
            } else if (c == 'n') {
                attrs |= VAR_F_NAMEREF;
            } else if (c == 'r') {
                attrs |= VAR_F_READONLY;
            } else if (c == 'x') {
                attrs |= VAR_F_EXPORTED;
            } else if (c == 'i') {
                attrs |= VAR_F_INTEGER;
            } else if (c == 'l') {
                attrs |= VAR_F_LOWER;
            } else if (c == 'u') {
                attrs |= VAR_F_UPPER;
            } else if (c == 't') {
                attrs |= VAR_F_TRACE;
            } else if (c == 'a') {
                attrs |= VAR_F_INDEXED;
            } else if (c == 'A') {
                attrs |= VAR_F_ASSOC;
            } else {
                errf("%s: -%c: invalid option\n", cmd, c);
                return 2;
            }
        }
    }

    if (func_mode) {
        if (attrs || clear_attrs || global_opt || p_mode) {
            errf("%s: invalid option combination\n", cmd);
            return 2;
        }
        return declare_functions(sh, argc, argv, argi, func_mode == 2, cmd);
    }

    if (p_mode) {
        if (mode == DECL_READONLY) {
            if (argi >= argc) print_all_decls(sh, 1, cmd);
            return 0; /* bash: readonly -p 带名字操作数不输出也不报错 */
        }
        if (argi >= argc) {
            if (mode == DECL_LOCAL) return print_frame_locals(sh, cmd);
            print_all_decls(sh, 0, cmd);
            return 0;
        }
        int status = 0;
        for (; argi < argc; argi++)
            if (print_decl_name(sh, argv[argi], cmd) != 0) status = 1;
        return status;
    }

    if (argi >= argc) {
        if (clear_attrs) return 0;
        if (mode == DECL_READONLY) {
            print_all_decls(sh, 1, cmd);
            return 0;
        }
        if (mode == DECL_LOCAL) return print_frame_locals(sh, cmd);
        /* `declare` 无参数：与 set 一样列出变量赋值。 */
        return bi_set(sh, 1, argv);
    }

    int status = 0;
    for (; argi < argc; argi++) {
        const char *eq = strchr(argv[argi], '=');
        char *name = eq ? xstrndup(argv[argi], (size_t)(eq - argv[argi]))
                        : xstrdup(argv[argi]);
        int has_value = eq != NULL;
        const char *value = eq ? eq + 1 : NULL;
        if (!valid_name(name)) {
            builtin_var_error(cmd, argv[argi], VAR_ERR_NAME);
            xfree(name);
            status = 1;
            continue;
        }
        if (clear_attrs) {
            int rc = var_clear_attrs(&sh->vars, name, clear_attrs);
            if (rc < 0) {
                builtin_var_error(cmd, name, rc);
                status = 1;
                xfree(name);
                continue;
            }
            if (has_value) {
                int arc = shell_var_assign(sh, name, value, 0, 0);
                if (arc < 0) {
                    builtin_var_error(cmd, name, arc);
                    builtin_arith_fatal(sh, arc);
                    status = 1;
                    if (sh->exit_requested) {
                        xfree(name);
                        break;
                    }
                }
            }
            xfree(name);
            continue;
        }
        char *norm = NULL;
        const char *use_val = value;
        if (has_value && !(attrs & VAR_F_NAMEREF)) {
            int local_scope = (mode == DECL_LOCAL) ||
                              (mode == DECL_DECLARE && sh->nframes > 0 && !global_opt);
            int fresh_local = local_scope && !frame_has_local(sh, name);
            int prc = shell_prepare_value(sh, name, value, attrs, 0,
                                          fresh_local ? 0 : 1, &norm);
            if (prc < 0) {
                builtin_var_error(cmd, name, prc);
                builtin_arith_fatal(sh, prc);
                status = 1;
                xfree(name);
                if (sh->exit_requested) break;
                continue;
            }
            use_val = norm ? norm : "";
        }
        int rc = VAR_OK;
        if (mode == DECL_READONLY) {
            rc = var_mark_readonly(&sh->vars, name, use_val, has_value);
        } else {
            int local_scope = (mode == DECL_LOCAL) ||
                              (mode == DECL_DECLARE && sh->nframes > 0 && !global_opt);
            if (local_scope && !frame_has_local(sh, name)) {
                if (var_is_readonly(&sh->vars, name)) {
                    rc = VAR_ERR_READONLY;
                } else {
                    frame_note(sh, name);
                    rc = var_declare_fresh(&sh->vars, name, use_val, has_value, attrs);
                }
            } else if (mode == DECL_DECLARE && global_opt) {
                rc = global_declare_apply(sh, name, use_val, has_value, attrs);
            } else {
                rc = var_declare(&sh->vars, name, use_val, has_value, attrs);
            }
        }
        if (rc < 0) {
            if (rc == VAR_ERR_REF)
                builtin_var_error(cmd, value, rc);
            else
                builtin_var_error(cmd, name, rc);
            status = 1;
        }
        xfree(norm);
        xfree(name);
    }
    return status;
}

BI(bi_local) {
    return declare_common(sh, argc, argv, DECL_LOCAL, "local");
}

BI(bi_declare) {
    return declare_common(sh, argc, argv, DECL_DECLARE, "declare");
}

BI(bi_typeset) {
    return declare_common(sh, argc, argv, DECL_DECLARE, "typeset");
}

BI(bi_readonly) {
    return declare_common(sh, argc, argv, DECL_READONLY, "readonly");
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
        return 2;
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
    size_t nargs = astrvec_count(sh->args);
    if (n < 0 || (size_t)n > nargs) {
        errf("shift: shift count out of range\n");
        return 1;
    }
    for (long i = 0; i < n; i++) astrvec_remove(sh->args, 0);
    return 0;
}

BI(bi_alias) {
    if (argc == 1) {
        for (size_t i = 0; i < sh->aliases.count; i++) {
            var *v = sh->aliases.items[i];
            outf("alias %s='%s'\n", astr_cstr(v->name), astr_cstr(v->value));
        }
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

static char *history_file_path(shell *sh) {
    const char *hf = var_get(&sh->vars, "HISTFILE");
    if (hf && *hf) {
        if (hf[0] == '~' && (hf[1] == '/' || hf[1] == '\\')) {
            const char *home = var_get(&sh->vars, "HOME");
            if (home) return path_join(home, hf + 2);
        }
        return xstrdup(hf);
    }
    const char *home = var_get(&sh->vars, "HOME");
    if (!home || !*home) return NULL;
    return path_join(home, ".winshell_history");
}

static int history_read_file(shell *sh, const char *path) {
    HANDLE h;
    if (fs_open_read(path, &h) < 0) return -1;
    char *data = fs_read_all_str(h);
    if (h != GetStdHandle(STD_INPUT_HANDLE)) fs_close(h);
    if (!data) return -1;
    /* one entry per line; CRLF scripts lose the trailing CR */
    char *p = data;
    while (*p) {
        char *nl = strchr(p, '\n');
        size_t len = nl ? (size_t)(nl - p) : strlen(p);
        if (len && p[len - 1] == '\r') len--;
        if (len) {
            char *line = xstrndup(p, len);
            astrvec_push(sh->history, line);
            xfree(line);
        }
        if (!nl) break;
        p = nl + 1;
    }
    xfree(data);
    return 0;
}

static int history_write_file(shell *sh, const char *path, int append) {
    strbuf b;
    sb_init(&b);
    size_t n = astrvec_count(sh->history);
    for (size_t i = 0; i < n; i++) {
        sb_adds(&b, astrvec_get(sh->history, i));
        sb_addc(&b, '\n');
    }
    int rc = xwrite_str(path, b.data ? b.data : "", b.len, append);
    sb_free(&b);
    return rc < 0 ? -1 : 0;
}

void shell_history_load(shell *sh) {
    char *path = history_file_path(sh);
    if (!path) return;
    history_read_file(sh, path);
    xfree(path);
}

void shell_history_save(shell *sh) {
    char *path = history_file_path(sh);
    if (!path) return;
    history_write_file(sh, path, 0);
    xfree(path);
}

BI(bi_history) {
    if (argc > 1 && strcmp(argv[1], "-c") == 0) {
        astrvec_clear(sh->history);
        return 0;
    }
    if (argc > 1 && strcmp(argv[1], "-d") == 0) {
        if (argc < 3) {
            errf("%s", "history: -d: option requires an argument\n");
            return 1;
        }
        long off = 0, n = (long)astrvec_count(sh->history);
        if (parse_long(argv[2], &off) != 0 || off == 0) {
            errf("history: %s: history position out of range\n", argv[2]);
            return 1;
        }
        if (off < 0) off = n + off + 1;
        if (off < 1 || off > n) {
            errf("history: %s: history position out of range\n", argv[2]);
            return 1;
        }
        astrvec_remove(sh->history, (size_t)(off - 1));
        return 0;
    }
    if (argc > 1 && (!strcmp(argv[1], "-w") || !strcmp(argv[1], "-a") ||
                     !strcmp(argv[1], "-r"))) {
        char opt = argv[1][1];
        char *path = argc > 2 ? xstrdup(argv[2]) : history_file_path(sh);
        if (!path) {
            errf("%s", "history: HISTFILE not set\n");
            return 1;
        }
        int rc = 0;
        if (opt == 'r') rc = history_read_file(sh, path);
        else rc = history_write_file(sh, path, opt == 'a');
        xfree(path);
        if (rc != 0 && opt == 'r')
            errf("history: %s: cannot read history file\n", argv[2] ? argv[2] : "HISTFILE");
        return rc == 0 ? 0 : 1;
    }
    if (argc > 1 && strcmp(argv[1], "-s") == 0) {
        strbuf b;
        sb_init(&b);
        for (int i = 2; i < argc; i++) {
            if (i > 2) sb_addc(&b, ' ');
            sb_adds(&b, argv[i]);
        }
        char *entry = sb_steal(&b);
        if (*entry) astrvec_push(sh->history, entry);
        xfree(entry);
        return 0;
    }
    size_t hn = astrvec_count(sh->history);
    long limit = (long)hn;
    if (argc > 1) {
        if (parse_long(argv[1], &limit) != 0) limit = (long)hn;
    }
    long start = (long)hn - limit;
    if (start < 0) start = 0;
    for (long i = start; i < (long)hn; i++)
        outf("%5ld  %s\n", i + 1, astrvec_get(sh->history, (size_t)i));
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
    int status = 0, terse = 0, pathonly = 0, forcepath = 0;
    int i = 1;
    for (; i < argc; i++) {
        const char *a = argv[i];
        if (strcmp(a, "--") == 0) {
            i++;
            break;
        }
        if (a[0] == '-' && a[1] && strcmp(a, "-") != 0) {
            for (const char *p = a + 1; *p; p++) {
                if (*p == 't') terse = 1;
                else if (*p == 'p') pathonly = 1;
                else if (*p == 'P') forcepath = 1;
                else {
                    errf("type: -%c: invalid option\n", *p);
                    return 2;
                }
            }
            continue;
        }
        break;
    }
    if (i >= argc) {
        errf("type: missing operand\n");
        return 2;
    }
    for (; i < argc; i++) {
        const char *n = argv[i];
        if (pathonly) {
            /* -p：打印可执行文件路径（默认可走 hash 缓存，-P 强制重搜 PATH） */
            char *p = forcepath ? find_executable_raw(sh, n) : find_executable(sh, n);
            if (p) {
                outf("%s\n", p);
                xfree(p);
            } else {
                status = 1;
            }
            continue;
        }
        if (!forcepath) {
            if (var_get(&sh->aliases, n)) {
                if (terse) outf("alias\n");
                else outf("%s is aliased to `%s'\n", n, var_get(&sh->aliases, n));
                continue;
            }
            if (shell_is_keyword(n)) {
                if (terse) outf("keyword\n");
                else outf("%s is a shell keyword\n", n);
                continue;
            }
            shell_func *fn = func_find(&sh->funcs, n);
            if (fn) {
                if (terse) outf("function\n");
                else {
                    outf("%s is a function\n", n);
                    char *src = func_source(fn);
                    if (src) {
                        out(src);
                        out("\n");
                        xfree(src);
                    }
                }
                continue;
            }
            if (builtin_lookup(n) >= 0) {
                if (terse) outf("builtin\n");
                else outf("%s is a shell builtin\n", n);
                continue;
            }
            if (applet_lookup(n)) {
                if (terse) outf("builtin\n");
                else outf("%s is a shell builtin (applet)\n", n);
                continue;
            }
        }
        char *p = forcepath ? find_executable_raw(sh, n) : find_executable(sh, n);
        if (p) {
            if (terse) outf("file\n");
            else if (!forcepath && !strchr(n, '/') && !strchr(n, '\\') && hash_find(sh, n))
                outf("%s is hashed (%s)\n", n, p);
            else outf("%s is %s\n", n, p);
            xfree(p);
        } else {
            errf("type: %s: not found\n", n);
            status = 1;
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
    arc_str *save_name = sh->script_name;
    sh->script_name = astr_new(argv[1]);
    strvec lines;
    sv_init(&lines);
    split_lines(data, strlen(data), &lines);
    int status = 0;
    /* 与 bash 一致：source 文件 参数... 把位置参数临时换成给定参数，
       脚本执行完恢复调用方原来的 $1/$2/$#。 */
    arc_array *saved_args = sh->args;
    if (argc > 2) {
        sh->args = astrvec_new();
        for (int k = 2; k < argc; k++) astrvec_push(sh->args, argv[k]);
    }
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
    if (argc > 2) {
        arc_release(sh->args);
        sh->args = saved_args;
    }
    sh->return_flag = saved_return;
    sh->return_status = saved_status;
    sh->source_depth--;
    sv_free(&lines);
    xfree(data);
    arc_release(sh->script_name);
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

/* 按分隔符逐字节读一行，处理 limit 限长与 EOF。
 * 返回 1 表示读到过字节（即使没有遇到分隔符）；*terminated 表示是否因
 * 遇到分隔符或读满 limit 而正常结束，调用方据此决定 read 的退出码。
 */
static int read_raw_line_ex(HANDLE h, strbuf *line, int delim, int limit, int *terminated) {
    char stop = (char)delim;
    *terminated = 0;
    DWORD mode;
    if (GetConsoleMode(h, &mode)) {
        wchar_t wbuf[4096];
        DWORD n = 0;
        if (!ReadConsoleW(h, wbuf, 4000, &n, NULL) || n == 0) return 0;
        char *u = w_to_u8_n(wbuf, n);
        sb_adds(line, u);
        xfree(u);
        char *cut = line->len ? (char *)memchr(line->data, stop, line->len) : NULL;
        if (cut) {
            line->len = (size_t)(cut - line->data);
            line->data[line->len] = 0;
            *terminated = 1;
        } else if (limit > 0) {
            if (line->len > (size_t)limit) line->len = (size_t)limit;
            line->data[line->len] = 0;
            if ((int)line->len >= limit) *terminated = 1;
        }
        return line->len > 0 || cut != NULL;
    }
    int got = 0, count = 0;
    for (;;) {
        if (limit > 0 && count >= limit) {
            *terminated = 1;
            break;
        }
        char c;
        DWORD n = 0;
        if (!ReadFile(h, &c, 1, &n, NULL)) {
            DWORD err = GetLastError();
            if (err != ERROR_BROKEN_PIPE) ws_seterr_from_win32(err);
            break;
        }
        if (n == 0) break;
        got = 1;
        if (c == stop) {
            *terminated = 1;
            break;
        }
        sb_addc(line, c);
        count++;
        if (limit > 0 && count >= limit) {
            *terminated = 1;
            break;
        }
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

static int read_ifs_has(const char *ifs, char c) { return c != 0 && strchr(ifs, c) != NULL; }
static int read_ifs_ws(const char *ifs, char c) {
    return (c == ' ' || c == '\t' || c == '\n') && strchr(ifs, c) != NULL;
}

/* read -a 的字段切分：按 IFS 空白合并、非空白 IFS 产生空字段。 */
static void read_split_array_fields(const char *line, const char *ifs, strvec *out) {
    const char *s = line;
    if (!*ifs) {
        sv_push(out, line);
        return;
    }
    while (*s) {
        while (*s && read_ifs_ws(ifs, *s)) s++;
        if (!*s) break;
        const char *start = s;
        while (*s && !read_ifs_has(ifs, *s)) s++;
        char *v = xstrndup(start, (size_t)(s - start));
        sv_push_own(out, v);
        if (*s) {
            if (read_ifs_ws(ifs, *s)) {
                while (*s && read_ifs_ws(ifs, *s)) s++;
                if (*s && read_ifs_has(ifs, *s) && !read_ifs_ws(ifs, *s)) s++;
                while (*s && read_ifs_ws(ifs, *s)) s++;
            } else {
                s++;
                while (*s && read_ifs_ws(ifs, *s)) s++;
            }
        }
    }
}

/* 按 POSIX/Bash 的 IFS 规则切分：IFS 空白合并并忽略首尾；非空白 IFS 字符
 * 产生空字段；最后一个变量拿走剩余文本（去掉尾部 IFS 空白；若末尾是唯一
 * 一个非空白 IFS 分隔符，则把它当终结符去掉）。IFS 为空时整行给第一个变量。
 */
static int read_assign_fields(shell *sh, const char *line, const char *ifs,
                              const char *const *names, int nnames) {
    int err = 0;
#define READ_SET(NM, VAL)                                                       \
    do {                                                                        \
        int _rc = shell_var_assign(sh, (NM), (VAL), 0, 0);                      \
        if (_rc < 0) {                                                          \
            builtin_var_error("read", (NM), _rc);                               \
            builtin_arith_fatal(sh, _rc);                                       \
            err = 1;                                                            \
        }                                                                       \
    } while (0)
    if (!*ifs) {
        READ_SET(names[0], line);
        for (int i = 1; i < nnames; i++) READ_SET(names[i], "");
        return err;
    }
    const char *s = line;
    size_t len = strlen(s), pos = 0;
    for (int i = 0; i < nnames; i++) {
        char *val = NULL;
        if (i == nnames - 1) {
            while (pos < len && read_ifs_ws(ifs, s[pos])) pos++;
            size_t end = len;
            while (end > pos && read_ifs_ws(ifs, s[end - 1])) end--;
            int nonws = 0;
            for (size_t k = pos; k < end; k++)
                if (read_ifs_has(ifs, s[k]) && !read_ifs_ws(ifs, s[k])) nonws++;
            if (end > pos && read_ifs_has(ifs, s[end - 1]) &&
                !read_ifs_ws(ifs, s[end - 1]) && nonws == 1) {
                end--;
                while (end > pos && read_ifs_ws(ifs, s[end - 1])) end--;
            }
            val = xstrndup(s + pos, end - pos);
        } else {
            while (pos < len && read_ifs_ws(ifs, s[pos])) pos++;
            size_t st = pos;
            while (pos < len && !read_ifs_has(ifs, s[pos])) pos++;
            val = xstrndup(s + st, pos - st);
            if (pos < len) {
                if (read_ifs_ws(ifs, s[pos])) {
                    while (pos < len && read_ifs_ws(ifs, s[pos])) pos++;
                    if (pos < len && read_ifs_has(ifs, s[pos]) && !read_ifs_ws(ifs, s[pos]))
                        pos++;
                    while (pos < len && read_ifs_ws(ifs, s[pos])) pos++;
                } else {
                    pos++;
                    while (pos < len && read_ifs_ws(ifs, s[pos])) pos++;
                }
            }
        }
        READ_SET(names[i], val ? val : "");
        xfree(val);
    }
#undef READ_SET
    return err;
}

/* read：从 stdin 读一行，按 IFS 切分后依次赋给变量名，最后一个变量吃掉
 * 剩余字段。支持 -r（不处理反斜杠）、-p 提示、-n 限长、-d 定界符；
 * 无变量名时按 Bash 规则原样（仅去定界符）写入 REPLY。
 */
BI(bi_read) {
    int raw = 0, argi = 1;
    const char *prompt = NULL;
    const char *aname = NULL;
    int limit = 0;
    int delim = '\n';
    for (; argi < argc; argi++) {
        if (strcmp(argv[argi], "-r") == 0) raw = 1;
        else if (strcmp(argv[argi], "-s") == 0) { /* silent: nothing to echo */ }
        else if (strcmp(argv[argi], "-p") == 0 && argi + 1 < argc) prompt = argv[++argi];
        else if (strcmp(argv[argi], "-a") == 0 && argi + 1 < argc) aname = argv[++argi];
        else if (strncmp(argv[argi], "-a", 2) == 0 && argv[argi][2]) aname = argv[argi] + 2;
        else if (strcmp(argv[argi], "-n") == 0 && argi + 1 < argc) limit = atoi(argv[++argi]);
        else if (strncmp(argv[argi], "-n", 2) == 0 && argv[argi][2]) limit = atoi(argv[argi] + 2);
        else if (strcmp(argv[argi], "-d") == 0 && argi + 1 < argc) {
            delim = (unsigned char)argv[++argi][0];
        } else if (strncmp(argv[argi], "-d", 2) == 0 && argv[argi][2]) {
            delim = (unsigned char)argv[argi][2];
        } else break;
    }
    if (prompt) {
        /* bash writes the prompt to stderr, so `read -p x; ...' piping stdout
           still gets a clean stream */
        errout(prompt);
        io_flush(ws_io);
    }
    strbuf line;
    sb_init(&line);
    int terminated = 0;
    int got = read_raw_line_ex(ws_io->in, &line, delim, limit, &terminated);
    if (delim == '\n') {
        while (line.len && line.data[line.len - 1] == '\r') line.data[--line.len] = 0;
    }
    /* 无 -r 时，行尾奇数个反斜杠表示续行：反斜杠与换行一并删除，继续读下一行。
       偶数个反斜杠是转义后的字面反斜杠，由 read_strip_escapes 折叠。 */
    while (!raw && limit == 0 && delim == '\n' && got && line.len) {
        int bs = 0;
        for (size_t i = line.len; i > 0 && line.data[i - 1] == '\\'; i--) bs++;
        if ((bs & 1) == 0) break;
        line.data[--line.len] = 0;
        if (!terminated) break; /* EOF 结尾的单个续行反斜杠：丢弃反斜杠，状态仍为失败 */
        int term2 = 0;
        int got2 = read_raw_line_ex(ws_io->in, &line, delim, 0, &term2);
        if (delim == '\n') {
            while (line.len && line.data[line.len - 1] == '\r') line.data[--line.len] = 0;
        }
        if (!got2) {
            terminated = 0;
            break;
        }
        terminated = term2;
    }
    if (!raw && line.data) read_strip_escapes(&line);
    int status = (got && terminated) ? 0 : 1;
    if (aname) {
        size_t plen = strlen(aname);
        for (size_t i = 0; i < sh->vars.count;) {
            const char *vn = astr_cstr(sh->vars.items[i]->name);
            if (strncmp(vn, aname, plen) == 0 && vn[plen] == '[') {
                var_unset(&sh->vars, vn);
                continue;
            }
            i++;
        }
        var_unset(&sh->vars, aname);
        const char *aifs = var_get(&sh->vars, "IFS");
        if (!aifs) aifs = " \t\n";
        strvec fields;
        sv_init(&fields);
        read_split_array_fields(line.data ? line.data : "", aifs, &fields);
        int aerr = 0;
        for (size_t k = 0; k < fields.count; k++) {
            char key[192];
            snprintf(key, sizeof key, "%s[%zu]", aname, k);
            int rc = shell_var_assign(sh, key, fields.items[k], 0, 0);
            if (rc < 0) {
                builtin_var_error("read", key, rc);
                builtin_arith_fatal(sh, rc);
                aerr = 1;
            }
        }
        sv_free(&fields);
        sb_free(&line);
        return aerr ? 1 : status;
    }
    const char *names[64];
    int nnames = 0;
    for (int i = argi; i < argc && nnames < 64; i++) names[nnames++] = argv[i];
    if (nnames == 0) {
        int rc = shell_var_assign(sh, "REPLY", line.data ? line.data : "", 0, 0);
        if (rc < 0) {
            builtin_var_error("read", "REPLY", rc);
            builtin_arith_fatal(sh, rc);
            status = 1;
        }
        sb_free(&line);
        return status;
    }
    const char *ifs = var_get(&sh->vars, "IFS");
    if (!ifs) ifs = " \t\n";
    if (read_assign_fields(sh, line.data ? line.data : "", ifs, names, nnames) != 0)
        status = 1;
    sb_free(&line);
    return status;
}

/* ------------------------------------------------------------------ test */

typedef struct {
    shell *sh;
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

int shell_test_file(const char *op, const char *path) {
    if (op && strcmp(op, "-a") == 0) op = "-e";
    return file_test(op, path);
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
    if (a[0] == '-' && a[1] && !a[2] && strchr("efdLsrwxbcpSznthRv", a[1])) {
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
        if (strcmp(a, "-v") == 0) {
            c->pos += 2;
            return var_get(&c->sh->vars, arg) != NULL;
        }
        if (strcmp(a, "-R") == 0) {
            c->pos += 2;
            return var_is_nameref(&c->sh->vars, arg);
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
        } else if (strcmp(op, "-ef") == 0) {
            is_bin = 1;
            result = ws_file_same(a, rhs);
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
static int do_test(shell *sh, int argc, char **argv, int bracketed) {
    testctx c;
    c.sh = sh;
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
    return do_test(sh, argc - 1, argv + 1, 0);
}

BI(bi_bracket) {
    return do_test(sh, argc, argv, 1);
}

/* ------------------------------------------------------------------ hash */

/* hash 路径缓存的后端在 core/hash.c；这里只做 Bash 风格选项解析与输出。 */
static void hash_usage(void) {
    errf("hash: usage: hash [-lr] [-p pathname] [-dt] [name ...]\n");
}

BI(bi_hash) {
    int i = 1, list_mode = 0, mode = 0, status = 0, cleared = 0;
    const char *setpath = NULL;
    for (; i < argc; i++) {
        const char *a = argv[i];
        if (strcmp(a, "--") == 0) {
            i++;
            break;
        }
        if (a[0] != '-' || !a[1]) break;
        if (strcmp(a, "-r") == 0) {
            hash_clear(sh);
            cleared = 1;
            continue;
        }
        if (strcmp(a, "-l") == 0) {
            list_mode = 1;
            continue;
        }
        if (strcmp(a, "-d") == 0) {
            mode = 'd';
            continue;
        }
        if (strcmp(a, "-t") == 0) {
            mode = 't';
            continue;
        }
        if (strcmp(a, "-p") == 0) {
            if (i + 1 >= argc) {
                errf("hash: -p: option requires an argument\n");
                hash_usage();
                return 2;
            }
            setpath = argv[++i];
            continue;
        }
        errf("hash: %s: invalid option\n", a);
        hash_usage();
        return 2;
    }
    if (setpath) {
        if (i >= argc) {
            hash_usage();
            return 2;
        }
        for (; i < argc; i++) hash_set(sh, argv[i], setpath, 0);
        return 0;
    }
    if (mode == 't' || mode == 'd') {
        if (i >= argc) {
            errf("hash: -%c: option requires an argument\n", mode);
            return 1;
        }
        int many = (argc - i) > 1;
        for (; i < argc; i++) {
            if (mode == 't') {
                const char *found = hash_lookup_path(sh, argv[i]);
                if (found) {
                    if (many) outf("%s\t%s\n", argv[i], found);
                    else outf("%s\n", found);
                } else {
                    errf("hash: %s: not found\n", argv[i]);
                    status = 1;
                }
            } else if (hash_delete(sh, argv[i]) != 0) {
                errf("hash: %s: not found\n", argv[i]);
                status = 1;
            }
        }
        return status;
    }
    if (list_mode) {
        hash_print_reusable(sh);
        return 0;
    }
    if (i >= argc) {
        if (!cleared) hash_print_standard(sh);
        return 0;
    }
    for (; i < argc; i++) {
        char *found = find_executable_raw(sh, argv[i]);
        if (!found) {
            errf("hash: %s: not found\n", argv[i]);
            status = 1;
            continue;
        }
        hash_set(sh, argv[i], found, 0);
        xfree(found);
    }
    return status;
}

/* ------------------------------------------------------------------ jobs */

BI(bi_jobs) {
    job_list(sh);
    return 0;
}

BI(bi_fg) {
    if (argc > 2) {
        errf("fg: too many arguments\n");
        return 2;
    }
    const char *spec = argc > 1 ? argv[1] : NULL;
    job *j = job_find(sh, spec);
    if (!j) {
        if (spec) errf("fg: %s: no such job\n", spec);
        else errf("fg: no current job\n");
        return 1;
    }
    if (j->done) {
        errf("fg: job %d has terminated\n", j->id);
        return 1;
    }
    if (job_is_stopped(j) && job_set_stopped(j, 0) != 0) {
        errf("fg: cannot resume job %d\n", j->id);
        return 1;
    }
    outf("%s\n", astr_cstr(j->cmdline));
    int st = 0;
    job_wait_id(sh, j->id, &st);
    return st;
}

BI(bi_bg) {
    if (argc > 2) {
        errf("bg: too many arguments\n");
        return 2;
    }
    const char *spec = argc > 1 ? argv[1] : NULL;
    job *j = job_find(sh, spec);
    if (!j) {
        if (spec) errf("bg: %s: no such job\n", spec);
        else errf("bg: no current job\n");
        return 1;
    }
    if (j->done) {
        errf("bg: job %d has terminated\n", j->id);
        return 1;
    }
    if (!job_is_stopped(j)) {
        errf("bg: job %d already in background\n", j->id);
        return 0;
    }
    if (job_set_stopped(j, 0) != 0) {
        errf("bg: cannot resume job %d\n", j->id);
        return 1;
    }
    outf("[%d]+ %s &\n", j->id, astr_cstr(j->cmdline));
    return 0;
}

BI(bi_wait) {
    int st = 0;
    if (argc > 1) {
        int last = 0, any = 0, bad = 0;
        for (int i = 1; i < argc; i++) {
            const char *arg = argv[i];
            long id = 0;
            int one = 0;
            if (arg[0] == '%') {
                job *j = job_find(sh, arg);
                if (!j) {
                    errf("wait: %s: no such job\n", arg);
                    bad = 1;
                    continue;
                }
                id = j->id;
            } else {
                const char *num = arg;
                if (!*num || parse_long(num, &id) != 0) {
                    errf("wait: %s: not a pid or valid job spec\n", arg);
                    bad = 1;
                    continue;
                }
            }
            if (job_wait_id(sh, (int)id, &one) < 0) {
                errf("wait: %s: no such job\n", arg);
                bad = 1;
                continue;
            }
            last = one;
            any = 1;
        }
        if (bad) return 127;
        return any ? last : st;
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
    return 0;
}

/* command：-v/-V 只查询（内建、applet、函数、外部程序），不带选项时跳过
 * 函数查找直接执行，用于在函数体内调用同名的外部命令。
 */
BI(bi_command) {
    int i = 1;
    int opt_v = 0, opt_V = 0;
    for (; i < argc; i++) {
        const char *a = argv[i];
        if (strcmp(a, "--") == 0) {
            i++;
            break;
        }
        if (a[0] != '-' || !a[1]) break;
        if (strcmp(a, "-p") == 0) continue;
        if (a[1] == 'v' || a[1] == 'V') {
            opt_v = 1;
            opt_V = a[1] == 'V';
            continue;
        }
        if (strcmp(a, "-v") == 0) {
            opt_v = 1;
            continue;
        }
        errf("command: invalid option -- '%c'\n", a[1]);
        return 2;
    }
    if (opt_v || opt_V) {
        int verbose = opt_V;
        int status = 0;
        for (; i < argc; i++) {
            const char *n = argv[i];
            const char *al = var_get(&sh->aliases, n);
            if (al) {
                if (verbose) outf("%s is aliased to `%s'\n", n, al);
                else outf("alias %s='%s'\n", n, al);
            } else if (shell_is_keyword(n)) {
                if (verbose) outf("%s is a shell keyword\n", n);
                else {
                    out(n);
                    out("\n");
                }
            } else if (func_find(&sh->funcs, n)) {
                if (verbose) {
                    outf("%s is a function\n", n);
                    char *src = func_source(func_find(&sh->funcs, n));
                    if (src) {
                        out(src);
                        out("\n");
                        xfree(src);
                    }
                } else {
                    out(n);
                    out("\n");
                }
            } else if (builtin_lookup(n) >= 0 || applet_lookup(n)) {
                if (verbose) outf("%s is a shell builtin\n", n);
                else {
                    out(n);
                    out("\n");
                }
            } else {
                char *p = find_executable(sh, n);
                if (p) {
                    if (verbose) outf("%s is %s\n", n, p);
                    else {
                        out(p);
                        out("\n");
                    }
                    xfree(p);
                } else {
                    if (verbose) errf("command: %s: not found\n", n);
                    status = 1;
                }
            }
        }
        return status;
    }
    if (i >= argc) return 0;
    /* 按 bash 语义跳过函数，其余内建/applet/外部程序照常执行 */
    int rest_argc = argc - i;
    char **rest_argv = argv + i;
    if (builtin_lookup(rest_argv[0]) >= 0)
        return builtin_run(sh, rest_argc, rest_argv);
    const applet_def *def = applet_lookup(rest_argv[0]);
    if (def) return def->fn(rest_argc, rest_argv);
    int st = spawn_external(sh, rest_argv, ws_io->in, ws_io->outh, ws_io->errh, 1, NULL, NULL);
    if (st == 127) errf("winshell: %s: command not found\n", rest_argv[0]);
    return st;
}

/* compgen / complete / compopt：可编程补全。
 * 候选引擎集中在 core/complete.c；这里只解析选项、维护规格表与输出。 */
static int comp_action_char(char c, unsigned *actions) {
    switch (c) {
    case 'a': *actions |= COMP_ACT_ALIAS; return 1;
    case 'b': *actions |= COMP_ACT_BUILTIN; return 1;
    case 'c': *actions |= COMP_ACT_COMMAND; return 1;
    case 'd': *actions |= COMP_ACT_DIRECTORY; return 1;
    case 'e': *actions |= COMP_ACT_EXPORT; return 1;
    case 'f': *actions |= COMP_ACT_FILE; return 1;
    case 'k': *actions |= COMP_ACT_KEYWORD; return 1;
    case 'v': *actions |= COMP_ACT_VARIABLE; return 1;
    default: return 0;
    }
}

static int comp_action_name(const char *what, unsigned *actions) {
    if (strcmp(what, "alias") == 0) *actions |= COMP_ACT_ALIAS;
    else if (strcmp(what, "builtin") == 0) *actions |= COMP_ACT_BUILTIN;
    else if (strcmp(what, "command") == 0) *actions |= COMP_ACT_COMMAND;
    else if (strcmp(what, "directory") == 0) *actions |= COMP_ACT_DIRECTORY;
    else if (strcmp(what, "file") == 0) *actions |= COMP_ACT_FILE;
    else if (strcmp(what, "variable") == 0) *actions |= COMP_ACT_VARIABLE;
    else if (strcmp(what, "function") == 0) *actions |= COMP_ACT_FUNCTION;
    else if (strcmp(what, "keyword") == 0) *actions |= COMP_ACT_KEYWORD;
    else if (strcmp(what, "export") == 0) *actions |= COMP_ACT_EXPORT;
    else return 0;
    return 1;
}

static int comp_option_name(const char *what, unsigned *options) {
    if (strcmp(what, "nospace") == 0) *options |= COMP_OPT_NOSPACE;
    else if (strcmp(what, "default") == 0) *options |= COMP_OPT_DEFAULT;
    else if (strcmp(what, "filenames") == 0) *options |= COMP_OPT_FILENAMES;
    else if (strcmp(what, "nosort") == 0) *options |= COMP_OPT_NOSORT;
    else if (strcmp(what, "bashdefault") == 0) *options |= COMP_OPT_BASHDEFAULT;
    else if (strcmp(what, "dirnames") == 0) *options |= COMP_OPT_DIRNAMES;
    else if (strcmp(what, "plusdirs") == 0) *options |= COMP_OPT_PLUSDIRS;
    else if (strcmp(what, "fullquote") == 0) *options |= COMP_OPT_FULLQUOTE;
    else if (strcmp(what, "noquote") == 0) *options |= COMP_OPT_NOQUOTE;
    else return 0;
    return 1;
}

static const struct {
    unsigned bit;
    const char *name;
} g_comp_opts[] = {
    {COMP_OPT_BASHDEFAULT, "bashdefault"}, {COMP_OPT_DEFAULT, "default"},
    {COMP_OPT_DIRNAMES, "dirnames"},       {COMP_OPT_FILENAMES, "filenames"},
    {COMP_OPT_FULLQUOTE, "fullquote"},     {COMP_OPT_NOQUOTE, "noquote"},
    {COMP_OPT_NOSORT, "nosort"},           {COMP_OPT_NOSPACE, "nospace"},
    {COMP_OPT_PLUSDIRS, "plusdirs"},
};

static const struct {
    unsigned bit;
    char ch;
} g_comp_acts[] = {
    {COMP_ACT_ALIAS, 'a'},     {COMP_ACT_BUILTIN, 'b'}, {COMP_ACT_COMMAND, 'c'},
    {COMP_ACT_DIRECTORY, 'd'}, {COMP_ACT_EXPORT, 'e'},  {COMP_ACT_FILE, 'f'},
    {COMP_ACT_KEYWORD, 'k'},   {COMP_ACT_VARIABLE, 'v'},
};

static void comp_replace_str(char **slot, const char *val) {
    xfree(*slot);
    *slot = val ? xstrdup(val) : NULL;
}

/* 取当前选项字符的参数：支持 -Wfoo 和 -W foo；成功时把 pp 停在当前 token 末字符。 */
static int comp_take_value(char opt, const char **pp, int *ai, int argc, char **argv,
                           const char **out) {
    const char *p = *pp;
    if (p[1]) {
        *out = p + 1;
        *pp = p + strlen(p) - 1;
        return 0;
    }
    if (*ai + 1 >= argc) {
        errf("%c%c: option requires an argument\n", argv[*ai][0], opt);
        return -1;
    }
    *out = argv[++(*ai)];
    *pp = p + strlen(p) - 1;
    return 0;
}

BI(bi_compgen) {
    compspec spec;
    memset(&spec, 0, sizeof(spec));
    int any_action = 0;
    int i = 1;
    for (; i < argc; i++) {
        const char *a = argv[i];
        if (strcmp(a, "--") == 0) {
            i++;
            break;
        }
        if (a[0] != '-' || a[1] == 0) break;
        const char *p = a + 1;
        int stop_token = 0;
        for (; *p && !stop_token; p++) {
            char c = *p;
            const char *val = NULL;
            switch (c) {
            case 'A':
                if (comp_take_value(c, &p, &i, argc, argv, &val) != 0) goto fail2;
                if (!comp_action_name(val, &spec.actions)) {
                    errf("compgen: %s: invalid action name\n", val);
                    goto fail2;
                }
                any_action = 1;
                stop_token = 1;
                continue;
            case 'W':
                if (comp_take_value(c, &p, &i, argc, argv, &val) != 0) goto fail2;
                comp_replace_str(&spec.words, val);
                any_action = 1;
                stop_token = 1;
                continue;
            case 'F':
                if (comp_take_value(c, &p, &i, argc, argv, &val) != 0) goto fail2;
                comp_replace_str(&spec.function, val);
                any_action = 1;
                stop_token = 1;
                continue;
            case 'C':
                if (comp_take_value(c, &p, &i, argc, argv, &val) != 0) goto fail2;
                comp_replace_str(&spec.command_c, val);
                any_action = 1;
                stop_token = 1;
                continue;
            case 'P':
                if (comp_take_value(c, &p, &i, argc, argv, &val) != 0) goto fail2;
                comp_replace_str(&spec.prefix, val);
                stop_token = 1;
                continue;
            case 'S':
                if (comp_take_value(c, &p, &i, argc, argv, &val) != 0) goto fail2;
                comp_replace_str(&spec.suffix, val);
                stop_token = 1;
                continue;
            case 'X':
                if (comp_take_value(c, &p, &i, argc, argv, &val) != 0) goto fail2;
                comp_replace_str(&spec.filter, val);
                stop_token = 1;
                continue;
            case 'G':
                if (comp_take_value(c, &p, &i, argc, argv, &val) != 0) goto fail2;
                comp_replace_str(&spec.glob, val);
                any_action = 1;
                stop_token = 1;
                continue;
            case 'o':
                if (comp_take_value(c, &p, &i, argc, argv, &val) != 0) goto fail2;
                if (!comp_option_name(val, &spec.options)) {
                    errf("compgen: %s: invalid option name\n", val);
                    goto fail2;
                }
                stop_token = 1;
                continue;
            default:
                if (comp_action_char(c, &spec.actions)) {
                    any_action = 1;
                    break;
                }
                errf("compgen: invalid option -- '%c'\n", c);
                goto fail2;
            }
        }
    }
    const char *prefix = (i < argc) ? argv[i] : "";
    if (!any_action && !(spec.actions) && spec.words == NULL && spec.function == NULL &&
        spec.command_c == NULL && spec.glob == NULL)
        spec.actions = COMP_ACT_COMMAND;

    char *words_arr[2] = {(char *)"compgen", (char *)prefix};
    char linebuf[1024];
    snprintf(linebuf, sizeof(linebuf), "compgen %s", prefix);
    strvec cand;
    sv_init(&cand);
    shell_complete_candidates(g_shell, &spec, prefix, linebuf, strlen(linebuf), 1, words_arr, 2,
                              &cand, 0);
    for (size_t k = 0; k < cand.count; k++) {
        out(cand.items[k]);
        out("\n");
    }
    int status_rc = cand.count > 0 ? 0 : 1;
    sv_free(&cand);
    compspec_fields_free(&spec);
    return status_rc;
fail2:
    compspec_fields_free(&spec);
    return 2;
}

static void comp_print_sq(strbuf *b, const char *s) {
    sb_addc(b, '\'');
    for (const char *p = s; *p; p++) {
        if (*p == '\'') sb_adds(b, "'\\''");
        else sb_addc(b, *p);
    }
    sb_addc(b, '\'');
}

static void comp_print_spec(const compspec *s) {
    if (!s) return;
    strbuf b;
    sb_init(&b);
    sb_adds(&b, "complete");
    for (size_t i = 0; i < sizeof(g_comp_opts) / sizeof(g_comp_opts[0]); i++) {
        if (s->options & g_comp_opts[i].bit) {
            sb_adds(&b, " -o ");
            sb_adds(&b, g_comp_opts[i].name);
        }
    }
    for (size_t i = 0; i < sizeof(g_comp_acts) / sizeof(g_comp_acts[0]); i++) {
        if (s->actions & g_comp_acts[i].bit) {
            sb_adds(&b, " -");
            sb_addc(&b, g_comp_acts[i].ch);
        }
    }
    if (s->glob) {
        sb_adds(&b, " -G ");
        comp_print_sq(&b, s->glob);
    }
    if (s->words) {
        sb_adds(&b, " -W ");
        comp_print_sq(&b, s->words);
    }
    if (s->prefix) {
        sb_adds(&b, " -P ");
        comp_print_sq(&b, s->prefix);
    }
    if (s->suffix) {
        sb_adds(&b, " -S ");
        comp_print_sq(&b, s->suffix);
    }
    if (s->filter) {
        sb_adds(&b, " -X ");
        comp_print_sq(&b, s->filter);
    }
    if (s->command_c) {
        sb_adds(&b, " -C ");
        comp_print_sq(&b, s->command_c);
    }
    if (s->function) {
        sb_adds(&b, " -F ");
        sb_adds(&b, s->function);
    }
    switch (s->kind) {
    case COMP_SPEC_CMD:
        if (s->command) {
            sb_addc(&b, ' ');
            sb_adds(&b, s->command);
        }
        break;
    case COMP_SPEC_DEFAULT: sb_adds(&b, " -D"); break;
    case COMP_SPEC_EMPTY: sb_adds(&b, " -E"); break;
    case COMP_SPEC_INITIAL: sb_adds(&b, " -I"); break;
    }
    outf("%s\n", sb_cstr(&b));
    sb_free(&b);
}

BI(bi_complete) {
    compspec spec;
    memset(&spec, 0, sizeof(spec));
    spec.kind = COMP_SPEC_CMD;
    compspec_kind kind = COMP_SPEC_CMD;
    int kind_set = 0;
    int any_spec_opt = 0;
    int mode_print = 0, mode_remove = 0;
    int i = 1;
    for (; i < argc; i++) {
        const char *a = argv[i];
        if (strcmp(a, "--") == 0) {
            i++;
            break;
        }
        if (a[0] != '-' || a[1] == 0) break;
        const char *p = a + 1;
        int stop_token = 0;
        for (; *p && !stop_token; p++) {
            char c = *p;
            const char *val = NULL;
            switch (c) {
            case 'D': kind = COMP_SPEC_DEFAULT; kind_set = 1; any_spec_opt = 1; break;
            case 'E': kind = COMP_SPEC_EMPTY; kind_set = 1; any_spec_opt = 1; break;
            case 'I': kind = COMP_SPEC_INITIAL; kind_set = 1; any_spec_opt = 1; break;
            case 'p': mode_print = 1; break;
            case 'r': mode_remove = 1; break;
            case 'A':
                if (comp_take_value(c, &p, &i, argc, argv, &val) != 0) goto comp_fail2;
                if (!comp_action_name(val, &spec.actions)) {
                    errf("complete: %s: invalid action name\n", val);
                    goto comp_fail2;
                }
                any_spec_opt = 1;
                stop_token = 1;
                continue;
            case 'W':
                if (comp_take_value(c, &p, &i, argc, argv, &val) != 0) goto comp_fail2;
                comp_replace_str(&spec.words, val);
                any_spec_opt = 1;
                stop_token = 1;
                continue;
            case 'F':
                if (comp_take_value(c, &p, &i, argc, argv, &val) != 0) goto comp_fail2;
                comp_replace_str(&spec.function, val);
                any_spec_opt = 1;
                stop_token = 1;
                continue;
            case 'C':
                if (comp_take_value(c, &p, &i, argc, argv, &val) != 0) goto comp_fail2;
                comp_replace_str(&spec.command_c, val);
                any_spec_opt = 1;
                stop_token = 1;
                continue;
            case 'P':
                if (comp_take_value(c, &p, &i, argc, argv, &val) != 0) goto comp_fail2;
                comp_replace_str(&spec.prefix, val);
                any_spec_opt = 1;
                stop_token = 1;
                continue;
            case 'S':
                if (comp_take_value(c, &p, &i, argc, argv, &val) != 0) goto comp_fail2;
                comp_replace_str(&spec.suffix, val);
                any_spec_opt = 1;
                stop_token = 1;
                continue;
            case 'X':
                if (comp_take_value(c, &p, &i, argc, argv, &val) != 0) goto comp_fail2;
                comp_replace_str(&spec.filter, val);
                any_spec_opt = 1;
                stop_token = 1;
                continue;
            case 'o':
                if (comp_take_value(c, &p, &i, argc, argv, &val) != 0) goto comp_fail2;
                if (!comp_option_name(val, &spec.options)) {
                    errf("complete: %s: invalid option name\n", val);
                    goto comp_fail2;
                }
                any_spec_opt = 1;
                stop_token = 1;
                continue;
            case 'G':
                if (comp_take_value(c, &p, &i, argc, argv, &val) != 0) goto comp_fail2;
                comp_replace_str(&spec.glob, val);
                any_spec_opt = 1;
                stop_token = 1;
                continue;
            default:
                if (comp_action_char(c, &spec.actions)) {
                    any_spec_opt = 1;
                    break;
                }
                errf("complete: invalid option -- '%c'\n", c);
                goto comp_fail2;
            }
        }
    }

    /* -r：删除规格 */
    if (mode_remove) {
        if (kind_set) {
            compspec_remove(sh, kind, NULL);
        } else if (i >= argc) {
            compspec_free_all(sh->comps);
            sh->comps = NULL;
        } else {
            for (; i < argc; i++) compspec_remove(sh, COMP_SPEC_CMD, argv[i]);
        }
        compspec_fields_free(&spec);
        return 0;
    }

    /* -p 或没有任何规格选项/命令名：打印规格 */
    if (mode_print || (!any_spec_opt && i >= argc)) {
        if (kind_set) {
            compspec *s = compspec_find(sh, kind, NULL);
            if (!s) {
                errf("complete: no completion specification\n");
                compspec_fields_free(&spec);
                return 1;
            }
            comp_print_spec(s);
            compspec_fields_free(&spec);
            return 0;
        }
        if (i >= argc) {
            for (compspec *s = sh->comps; s; s = s->next) comp_print_spec(s);
            compspec_fields_free(&spec);
            return 0;
        }
        int status = 0;
        for (; i < argc; i++) {
            compspec *s = compspec_find(sh, COMP_SPEC_CMD, argv[i]);
            if (!s) {
                errf("complete: %s: no completion specification\n", argv[i]);
                status = 1;
                continue;
            }
            comp_print_spec(s);
        }
        compspec_fields_free(&spec);
        return status;
    }

    /* 没有规格选项时，`complete name...` 安静地打印已有规格；没有就什么也不做。 */
    if (!any_spec_opt) {
        for (; i < argc; i++) {
            compspec *s = compspec_find(sh, COMP_SPEC_CMD, argv[i]);
            if (s) comp_print_spec(s);
        }
        compspec_fields_free(&spec);
        return 0;
    }

    if (kind_set) {
        if (i < argc) {
            errf("complete: cannot specify command names with -D/-E/-I\n");
            goto comp_fail2;
        }
        spec.kind = kind;
        compspec_set(sh, &spec);
        compspec_fields_free(&spec);
        return 0;
    }
    if (i >= argc) {
        errf("complete: no command name given\n");
        goto comp_fail2;
    }
    for (; i < argc; i++) {
        compspec tmp = spec;
        tmp.kind = COMP_SPEC_CMD;
        tmp.command = argv[i];
        compspec_set(sh, &tmp);
        /* tmp 是浅拷贝，只由 spec 持有字符串，不能释放 tmp 的字段 */
    }
    compspec_fields_free(&spec);
    return 0;
comp_fail2:
    compspec_fields_free(&spec);
    return 2;
}

BI(bi_compopt) {
    unsigned add_opts = 0, del_opts = 0;
    compspec_kind kind = COMP_SPEC_CMD;
    int kind_set = 0;
    int i = 1;
    for (; i < argc; i++) {
        const char *a = argv[i];
        if (strcmp(a, "--") == 0) {
            i++;
            break;
        }
        if ((a[0] != '-' && a[0] != '+') || a[1] == 0) break;
        int adding = a[0] == '-';
        const char *p = a + 1;
        for (; *p; p++) {
            char c = *p;
            if (c == 'D') { kind = COMP_SPEC_DEFAULT; kind_set = 1; continue; }
            if (c == 'E') { kind = COMP_SPEC_EMPTY; kind_set = 1; continue; }
            if (c == 'I') { kind = COMP_SPEC_INITIAL; kind_set = 1; continue; }
            if (c != 'o') {
                errf("compopt: invalid option -- '%c'\n", c);
                return 2;
            }
            const char *val = NULL;
            if (comp_take_value(c, &p, &i, argc, argv, &val) != 0) return 2;
            unsigned bits = 0;
            if (!comp_option_name(val, &bits)) {
                errf("compopt: %s: invalid option name\n", val);
                return 2;
            }
            if (adding) add_opts |= bits;
            else del_opts |= bits;
            break;
        }
    }

    /* 当前正在执行的补全钩子：修改本次补全的临时选项。 */
    if (i >= argc && !kind_set && sh->comp_active) {
        sh->comp_active_opts = (sh->comp_active_opts | add_opts) & ~del_opts;
        return 0;
    }

    int status = 0;
    if (i >= argc && !kind_set) {
        errf("compopt: not currently executing completion function\n");
        return 1;
    }
    if (kind_set && i >= argc) {
        compspec *s = compspec_find(sh, kind, NULL);
        if (!s) {
            errf("compopt: no completion specification\n");
            return 1;
        }
        s->options = (s->options | add_opts) & ~del_opts;
        return 0;
    }

    for (; i < argc; i++) {
        compspec *s = compspec_find(sh, COMP_SPEC_CMD, argv[i]);
        if (!s) {
            errf("compopt: %s: no completion specification\n", argv[i]);
            status = 1;
            continue;
        }
        if (add_opts == 0 && del_opts == 0) {
            strbuf b;
            sb_init(&b);
            sb_adds(&b, "compopt");
            for (size_t k = 0; k < sizeof(g_comp_opts) / sizeof(g_comp_opts[0]); k++) {
                sb_adds(&b, (s->options & g_comp_opts[k].bit) ? " -o " : " +o ");
                sb_adds(&b, g_comp_opts[k].name);
            }
            sb_addc(&b, ' ');
            sb_adds(&b, argv[i]);
            outf("%s\n", sb_cstr(&b));
            sb_free(&b);
        } else {
            s->options = (s->options | add_opts) & ~del_opts;
        }
    }
    return status;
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
/* let — 把每个参数当作算术表达式求值，返回最后一个表达式的真假。 */
BI(bi_let) {
    if (argc < 2) {
        errf("let: expression expected\n");
        return 1;
    }
    long long v = 0;
    for (int i = 1; i < argc; i++) {
        int ae = arith_eval(sh, argv[i], &v);
        if (ae != 0) {
            if (ae != -2) errf("let: %s: syntax error in expression\n", argv[i]);
            return 1;
        }
    }
    return v == 0 ? 1 : 0;
}

/* builtin — 只调用内建命令，不走外部可执行文件/别名。 */
BI(bi_builtin) {
    if (argc < 2) return 0;
    int idx = builtin_lookup(argv[1]);
    if (idx < 0) {
        errf("builtin: %s: not a shell builtin\n", argv[1]);
        return 1;
    }
    return builtin_run(sh, argc - 1, argv + 1);
}

/* getopts — 解析位置参数里的短选项，状态通过 OPTIND/OPTARG 暴露。 */
BI(bi_getopts) {
    if (argc < 3) {
        errf("getopts: usage: getopts optstring name [arg ...]\n");
        return 2;
    }
    const char *optstr = argv[1];
    const char *name = argv[2];
    int explicit_args = argc > 3;
    int nargs = explicit_args ? argc - 3 : (int)astrvec_count(sh->args);
    const char *optind_s = var_get(&sh->vars, "OPTIND");
    int ind = optind_s ? atoi(optind_s) : 1;
    if (ind < 1) ind = 1;
    if (sh->getopts_argidx != ind) {
        sh->getopts_sub = 0;
        sh->getopts_argidx = ind;
    }
    if (ind > nargs) {
        char nb[32];
        snprintf(nb, sizeof nb, "%d", ind);
        var_set(&sh->vars, "OPTIND", nb);
        sh->getopts_sub = 0;
        sh->getopts_argidx = ind;
        return 1;
    }
    const char *arg = explicit_args ? argv[3 + ind - 1] : astrvec_get(sh->args, (size_t)(ind - 1));
    if (!arg || arg[0] != '-' || arg[1] == '\0') {
        char nb[32];
        snprintf(nb, sizeof nb, "%d", ind);
        var_set(&sh->vars, "OPTIND", nb);
        sh->getopts_sub = 0;
        sh->getopts_argidx = ind;
        return 1;
    }
    if (strcmp(arg, "--") == 0) {
        ind++;
        char nb[32];
        snprintf(nb, sizeof nb, "%d", ind);
        var_set(&sh->vars, "OPTIND", nb);
        sh->getopts_sub = 0;
        sh->getopts_argidx = ind;
        return 1;
    }
    int silent = optstr[0] == ':';
    int sub = sh->getopts_sub;
    if (sub < 1) sub = 1;
    int alen = (int)strlen(arg);
    char optc = arg[sub];
    const char *pos = optc == ':' ? NULL : strchr(optstr + (silent ? 1 : 0), optc);
    const char *prog = sh->script_name ? astr_cstr(sh->script_name) : "winshell";
    char nb[32];
    if (!pos) {
        if (!silent) errf("%s: illegal option -- %c\n", prog, optc);
        if (silent) {
            char ob[2] = {optc, 0};
            var_set(&sh->vars, "OPTARG", ob);
        }
        if (sub + 1 < alen) {
            sh->getopts_sub = sub + 1;
        } else {
            ind++;
            sh->getopts_sub = 0;
        }
        snprintf(nb, sizeof nb, "%d", ind);
        var_set(&sh->vars, "OPTIND", nb);
        sh->getopts_argidx = ind;
        if (name && *name) var_set(&sh->vars, name, "?");
        return 0;
    }
    int needs = pos[1] == ':';
    if (needs) {
        const char *val = NULL;
        if (sub + 1 < alen) {
            val = arg + sub + 1;
            ind++;
            sub = 0;
        } else if (ind < nargs) {
            val = explicit_args ? argv[3 + ind] : astrvec_get(sh->args, (size_t)ind);
            ind += 2;
            sub = 0;
        } else {
            char ob[2] = {optc, 0};
            if (silent) {
                var_set(&sh->vars, "OPTARG", ob);
            } else {
                errf("%s: option requires an argument -- %c\n", prog, optc);
            }
            ind++;
            sub = 0;
            snprintf(nb, sizeof nb, "%d", ind);
            var_set(&sh->vars, "OPTIND", nb);
            sh->getopts_argidx = ind;
            sh->getopts_sub = 0;
            if (name && *name) var_set(&sh->vars, name, silent ? ":" : "?");
            return 0;
        }
        var_set(&sh->vars, "OPTARG", val ? val : "");
    } else {
        if (sub + 1 < alen) {
            sub++;
        } else {
            ind++;
            sub = 0;
        }
        var_unset(&sh->vars, "OPTARG");
    }
    if (name && *name) var_set(&sh->vars, name, (char[2]){optc, 0});
    snprintf(nb, sizeof nb, "%d", ind);
    var_set(&sh->vars, "OPTIND", nb);
    sh->getopts_argidx = ind;
    sh->getopts_sub = sub;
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
    {"readonly", bi_readonly, "mark shell variables as readonly"},
    {"declare", bi_declare, "declare variables and attributes"},
    {"typeset", bi_typeset, "declare variables and attributes (same as declare)"},
    {"unset", bi_unset, "unset values and attributes of shell variables"},
    {"set", bi_set, "set or unset shell options and positional parameters"},
    {"shopt", bi_shopt, "toggle shell options"},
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
    {"let", bi_let, "evaluate arithmetic expressions"},
    {"getopts", bi_getopts, "parse positional parameters as options"},
    {"builtin", bi_builtin, "execute shell builtins"},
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
    {"complete", bi_complete, "specify how arguments are to be completed"},
    {"compopt", bi_compopt, "modify or display completion options"},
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
