/* ============================================================================
 * extra.c — 文本排版与批处理类 applet
 *
 * 包含：column、comm、fmt、hexdump、paste、xargs。
 *
 * 注意点
 *   - xargs 的引号/反斜杠解析必须与 GNU 一致：默认按空白切分、支持单双引号
 *     与反斜杠转义，-0 与 -d 则完全不做引号处理；
 *   - fmt 按 GNU coreutils fmt.c 的代价模型（行宽偏差、相邻行差、行数、标点与
 *     孤寡行代价）做动态规划断行；
 *   - column/comm 需要先把输入读完才能对齐，内存占用与输入成正比。
 * ==========================================================================*/
#include "shell.h"
#include <ctype.h>
#include <limits.h>

/* ------------------------------------------------------------------ xargs */

/* single-quote a word for the shell parser: ' -> '\'' */
static void sh_quote(strbuf *b, const char *s) {
    sb_addc(b, '\'');
    for (const char *p = s; *p; p++) {
        if (*p == '\'') sb_adds(b, "'\\''");
        else sb_addc(b, *p);
    }
    sb_addc(b, '\'');
}

/* default mode: split on blanks, honour quotes and backslash like GNU xargs */
static void xargs_split(const char *data, size_t len, int nul, int delim, strvec *out) {
    if (nul) {
        size_t start = 0;
        for (size_t i = 0; i <= len; i++) {
            if (i == len || data[i] == 0) {
                if (i > start) sv_push_own(out, xstrndup(data + start, i - start));
                start = i + 1;
            }
        }
        return;
    }
    if (delim > 0) {
        /* -d：单字符分隔，不做引号/转义处理，分隔符以外的字节原样保留 */
        size_t start = 0;
        for (size_t i = 0; i <= len; i++) {
            if (i == len || (unsigned char)data[i] == (unsigned char)delim) {
                if (i > start) sv_push_own(out, xstrndup(data + start, i - start));
                start = i + 1;
            }
        }
        return;
    }
    strbuf w;
    sb_init(&w);
    char quote = 0;
    for (size_t i = 0; i < len; i++) {
        char ch = data[i];
        if (quote) {
            if (ch == quote) quote = 0;
            else sb_addc(&w, ch);
            continue;
        }
        if (ch == '\'' || ch == '"') {
            quote = ch;
            continue;
        }
        if (ch == '\\' && i + 1 < len) {
            sb_addc(&w, data[++i]);
            continue;
        }
        if (ch == ' ' || ch == '\t' || ch == '\n' || ch == '\r') {
            if (w.len) {
                sv_push(out, sb_cstr(&w));
                sb_reset(&w);
            }
            continue;
        }
        sb_addc(&w, ch);
    }
    if (w.len) sv_push(out, sb_cstr(&w));
    sb_free(&w);
}

static int xargs_exec(strbuf *line) {
    int st = g_shell ? shell_exec_line(g_shell, sb_cstr(line)) : 127;
    sb_free(line);
    if (st == 127) return 127;
    return st == 0 ? 0 : 123;
}

static int xargs_run(strvec *base, strvec *items, size_t from, size_t to) {
    strbuf line;
    sb_init(&line);
    for (size_t i = 0; i < base->count; i++) {
        if (i) sb_addc(&line, ' ');
        sh_quote(&line, base->items[i]);
    }
    for (size_t i = from; i < to; i++) {
        if (line.len) sb_addc(&line, ' ');
        sh_quote(&line, items->items[i]);
    }
    return xargs_exec(&line);
}

/* -I：把基础参数里出现的替换串换成当前输入项，一次只跑一项 */
static int xargs_run_repl(strvec *base, const char *repl, const char *item) {
    strbuf line, piece;
    sb_init(&line);
    sb_init(&piece);
    for (size_t i = 0; i < base->count; i++) {
        if (i) sb_addc(&line, ' ');
        const char *s = base->items[i];
        if (!strstr(s, repl)) {
            sh_quote(&line, s);
            continue;
        }
        sb_reset(&piece);
        for (const char *p = s; *p;) {
            const char *hit = strstr(p, repl);
            if (!hit) {
                sb_adds(&piece, p);
                break;
            }
            sb_add(&piece, p, (size_t)(hit - p));
            sb_adds(&piece, item);
            p = hit + strlen(repl);
        }
        sh_quote(&line, sb_cstr(&piece));
    }
    sb_free(&piece);
    return xargs_exec(&line);
}

/* -I 模式下输入按行切分，行首空白丢弃，行尾 \r 去掉 */
static void xargs_split_lines(const char *data, size_t len, strvec *out) {
    size_t start = 0;
    for (size_t i = 0; i <= len; i++) {
        if (i == len || data[i] == '\n') {
            size_t a = start, b = i;
            while (a < b && (data[a] == ' ' || data[a] == '\t')) a++;
            while (b > a && (data[b - 1] == '\r' || data[b - 1] == ' ' || data[b - 1] == '\t')) b--;
            if (b > a) sv_push_own(out, xstrndup(data + a, b - a));
            start = i + 1;
        }
    }
}

/* xargs — 由标准输入构造命令行。
 * 用法：xargs [-0] [-n N] 命令...
 * 要点：默认按空白切分并处理引号与反斜杠。
 */
static void xargs_truncate_eof(strvec *v, const char *eof_str) {
    if (!eof_str || !*eof_str) return;
    for (size_t i = 0; i < v->count; i++) {
        if (strcmp(v->items[i], eof_str) == 0) {
            for (size_t j = i; j < v->count; j++) {
                xfree(v->items[j]);
                v->items[j] = NULL;
            }
            v->count = i;
            return;
        }
    }
}

static int xargs_decode_delim(const char *v) {
    if (v[0] == '\\' && v[1] && !v[2]) {
        switch (v[1]) {
        case 'n': return '\n';
        case 't': return '\t';
        case 'r': return '\r';
        case '0': return '\0';
        case '\\': return '\\';
        case 'a': return '\a';
        case 'b': return '\b';
        case 'f': return '\f';
        case 'v': return '\v';
        default: return (unsigned char)v[1];
        }
    }
    if (v[1]) return -1;
    return (unsigned char)v[0];
}

int applet_xargs(int argc, char **argv) {
    int nul = 0, batch = 0, run_empty = 1, delim = 0, line_max = 0;
    const char *repl = NULL;
    const char *infile = NULL;
    const char *eof_str = NULL;
    int i = 1;
    for (; i < argc; i++) {
        const char *a = argv[i];
        if (strcmp(a, "--") == 0) {
            i++;
            break;
        }
        if (strncmp(a, "-n", 2) == 0) {
            const char *v = a[2] ? a + 2 : (i + 1 < argc ? argv[++i] : NULL);
            if (!v) {
                errf("xargs: option requires an argument -- 'n'\n");
                return 2;
            }
            batch = atoi(v);
            if (batch <= 0) {
                errf("xargs: invalid number '%s'\n", v);
                return 2;
            }
            continue;
        }
        if (strncmp(a, "-L", 2) == 0 || strncmp(a, "-l", 2) == 0) {
            const char *v = a[2] ? a + 2 : (i + 1 < argc ? argv[++i] : "1");
            line_max = atoi(v);
            if (line_max <= 0) {
                errf("xargs: invalid number '%s'\n", v);
                return 2;
            }
            continue;
        }
        if (strncmp(a, "-I", 2) == 0) {
            const char *v = a[2] ? a + 2 : (i + 1 < argc ? argv[++i] : NULL);
            if (!v || !*v) {
                errf("xargs: option requires an argument -- 'I'\n");
                return 2;
            }
            repl = v;
            continue;
        }
        if (a[0] == '-' && a[1] == 'i') {
            repl = a[2] ? a + 2 : "{}";
            continue;
        }
        if (strcmp(a, "-0") == 0 || strcmp(a, "--null") == 0) {
            nul = 1;
            continue;
        }
        if (strncmp(a, "-E", 2) == 0) {
            const char *v = a[2] ? a + 2 : (i + 1 < argc ? argv[++i] : NULL);
            if (!v) {
                errf("xargs: option requires an argument -- 'E'\n");
                return 2;
            }
            eof_str = v;
            continue;
        }
        if (strncmp(a, "-d", 2) == 0) {
            const char *v = a[2] ? a + 2 : (i + 1 < argc ? argv[++i] : NULL);
            if (!v || !*v) {
                errf("xargs: option requires an argument -- 'd'\n");
                return 2;
            }
            int d = xargs_decode_delim(v);
            if (d < 0) {
                errf("xargs: multi-character delimiter '%s'\n", v);
                return 2;
            }
            delim = d;
            if (delim == 0) nul = 1; /* -d '\0' 等价于按 NUL 切分 */
            continue;
        }
        if (strcmp(a, "-r") == 0 || strcmp(a, "--no-run-if-empty") == 0) {
            run_empty = 0;
            continue;
        }
        if (strncmp(a, "-a", 2) == 0) {
            const char *v = a[2] ? a + 2 : (i + 1 < argc ? argv[++i] : NULL);
            if (!v) {
                errf("xargs: option requires an argument -- 'a'\n");
                return 2;
            }
            infile = v;
            continue;
        }
        if (strncmp(a, "-P", 2) == 0 || strcmp(a, "--max-procs") == 0) {
            /* 接受 -P：本实现串行执行，输出顺序与 GNU 的并行版本一致（GNU 本身
               也不保证并行时的输出顺序），参数只做合法性检查 */
            const char *v;
            if (a[1] == '-') v = (i + 1 < argc) ? argv[++i] : NULL;
            else v = a[2] ? a + 2 : (i + 1 < argc ? argv[++i] : NULL);
            if (!v) {
                errf("xargs: option requires an argument -- 'P'\n");
                return 2;
            }
            if (atoi(v) < 0) {
                errf("xargs: value for -P should be >= 0\n");
                return 2;
            }
            continue;
        }
        if (a[0] == '-' && a[1]) {
            errf("xargs: invalid option -- '%c'\n", a[1]);
            return 2;
        }
        break;
    }

    strvec base, items;
    sv_init(&base);
    sv_init(&items);
    if (i < argc) {
        for (int k = i; k < argc; k++) sv_push(&base, argv[k]);
    } else {
        sv_push(&base, "echo");
    }

    strbuf in;
    sb_init(&in);
    if (infile) {
        size_t n = 0;
        char *data = read_file_all("xargs", infile, &n);
        if (!data) {
            sv_free(&base);
            sv_free(&items);
            return 1;
        }
        sb_add(&in, data, n);
        xfree(data);
    } else if (read_stdin_all(&in) < 0) {
        sb_free(&in);
        sv_free(&base);
        sv_free(&items);
        return 1;
    }
    if (repl) xargs_split_lines(in.data ? in.data : "", in.len, &items);
    else xargs_split(in.data ? in.data : "", in.len, nul, delim, &items);
    xargs_truncate_eof(&items, eof_str);
    /* -L：每个命令最多吃 N 行输入（先把词按行分组再执行） */
    if (line_max > 0 && !repl) {
        strvec lines;
        sv_init(&lines);
        xargs_split_lines(in.data ? in.data : "", in.len, &lines);
        sb_free(&in);
        int st_total = 0;
        for (size_t from = 0; from < lines.count; from += (size_t)line_max) {
            size_t to = from + (size_t)line_max;
            if (to > lines.count) to = lines.count;
            strbuf chunk;
            sb_init(&chunk);
            for (size_t k = from; k < to; k++) {
                if (k > from) sb_addc(&chunk, ' ');
                sb_adds(&chunk, lines.items[k]);
            }
            strvec words;
            sv_init(&words);
            xargs_split(chunk.data ? chunk.data : "", chunk.len, nul, delim, &words);
            xargs_truncate_eof(&words, eof_str);
            sb_free(&chunk);
            if (words.count) {
                int st = xargs_run(&base, &words, 0, words.count);
                if (st == 127) st_total = 127;
                else if (st) st_total = 123;
            }
            sv_free(&words);
        }
        if (lines.count == 0 && run_empty) st_total = xargs_run(&base, &items, 0, 0);
        sv_free(&lines);
        sv_free(&base);
        sv_free(&items);
        return st_total;
    }
    sb_free(&in);

    int status = 0;
    if (items.count == 0) {
        if (run_empty && !repl) status = xargs_run(&base, &items, 0, 0);
        sv_free(&base);
        sv_free(&items);
        return status;
    }
    if (repl) {
        for (size_t k = 0; k < items.count; k++) {
            int st = xargs_run_repl(&base, repl, items.items[k]);
            if (st == 127) {
                status = 127;
                break;
            }
            if (st) status = 123;
        }
        sv_free(&base);
        sv_free(&items);
        return status;
    }
    size_t step = batch ? (size_t)batch : items.count;
    for (size_t from = 0; from < items.count; from += step) {
        size_t to = from + step;
        if (to > items.count) to = items.count;
        int st = xargs_run(&base, &items, from, to);
        if (st == 127) {
            status = 127;
            break;
        }
        if (st) status = 123;
    }
    sv_free(&base);
    sv_free(&items);
    return status;
}

/* ------------------------------------------------------------------ paste */

/* decode the -d list: \t \n \0 \\ are understood, everything else is literal */
static char *paste_delims(const char *spec, size_t *len) {
    strbuf b;
    sb_init(&b);
    for (const char *p = spec; *p; p++) {
        if (*p == '\\' && p[1]) {
            p++;
            switch (*p) {
            case 't': sb_addc(&b, '\t'); break;
            case 'n': sb_addc(&b, '\n'); break;
            case '0': sb_addc(&b, 0); break;
            case '\\': sb_addc(&b, '\\'); break;
            default: sb_addc(&b, *p); break;
            }
        } else {
            sb_addc(&b, *p);
        }
    }
    if (!b.len) sb_addc(&b, 0);
    *len = b.len;
    return sb_steal(&b);
}

static char paste_delim_at(const char *delims, size_t len, size_t pos) {
    return delims[pos % len];
}

static void paste_load(const char *path, strvec *lines, int zero) {
    size_t len = 0;
    char *data = read_file_all("paste", path, &len);
    if (!data) return;
    if (zero) {
        size_t start = 0;
        for (size_t k = 0; k < len; k++) {
            if (data[k] == '\0') {
                if (k > start) {
                    char *s = (char *)xmalloc(k - start + 1);
                    memcpy(s, data + start, k - start);
                    s[k - start] = '\0';
                    sv_push_own(lines, s);
                } else {
                    sv_push(lines, "");
                }
                start = k + 1;
            }
        }
        if (start < len) {
            char *s = (char *)xmalloc(len - start + 1);
            memcpy(s, data + start, len - start);
            s[len - start] = '\0';
            sv_push_own(lines, s);
        }
    } else {
        split_lines(data, len, lines);
    }
    xfree(data);
}

/* paste — 按行合并多个文件。
 * 用法：paste [-d 分隔符] 文件...
 * 要点：某个文件先结束时用空字段补齐。
 */
int applet_paste(int argc, char **argv) {
    const char *spec = "\t";
    char *delims = NULL;
    size_t ndelim = 1;
    int serial = 0, zero = 0, i = 1;
    for (; i < argc; i++) {
        if (argv[i][0] == '-' && argv[i][1] == '-') {
            if (strcmp(argv[i], "--") == 0) {
                i++;
                break;
            }
            if (strcmp(argv[i], "--serial") == 0) {
                serial = 1;
                continue;
            }
            if (strcmp(argv[i], "--zero-terminated") == 0) {
                zero = 1;
                continue;
            }
            if (strcmp(argv[i], "--delimiters") == 0 && i + 1 < argc) {
                spec = argv[++i];
                continue;
            }
            if (strncmp(argv[i], "--delimiters=", 13) == 0) {
                spec = argv[i] + 13;
                continue;
            }
            errf("paste: unrecognized option '%s'\n", argv[i]);
            return 2;
        }
        if (argv[i][0] == '-' && argv[i][1]) {
            /* 支持 -sd'-,' 这类合并写法 */
            for (const char *p = argv[i] + 1; *p; p++) {
                if (*p == 's') {
                    serial = 1;
                    continue;
                }
                if (*p == 'z') {
                    zero = 1;
                    continue;
                }
                if (*p == 'd') {
                    const char *v = p[1] ? p + 1 : (i + 1 < argc ? argv[++i] : NULL);
                    if (!v) {
                        errf("paste: option requires an argument -- 'd'\n");
                        return 2;
                    }
                    spec = v;
                    break;
                }
                errf("paste: invalid option -- '%c'\n", *p);
                return 2;
            }
            continue;
        }
        break;
    }
    delims = paste_delims(spec, &ndelim);
    if (ndelim == 0) ndelim = 1; /* an empty -d list means "no delimiter" */

    /* without operands paste reads standard input, like every other filter */
    int nfiles = argc - i > 0 ? argc - i : 1, rc = 0;
    int ndash = 0;
    for (int k = 0; k < nfiles; k++) {
        const char *fname = (i + k < argc) ? argv[i + k] : "-";
        if (strcmp(fname, "-") == 0) ndash++;
    }
    /* 多个 "-" 共用一个 stdin：按操作数顺序轮流取行（GNU 的行为），
       不能各自读一遍——第二次读只会得到 EOF */
    /* GNU paste 先打开全部操作数再输出；有文件打不开时不得吐出部分结果 */
    for (int k = 0; k < nfiles; k++) {
        const char *fname = (i + k < argc) ? argv[i + k] : "-";
        if (strcmp(fname, "-") == 0) continue;
        HANDLE h;
        if (fs_open_read(fname, &h) < 0) {
            errf("paste: %s: %s\n", fname, ws_strerror());
            xfree(delims);
            return 1;
        }
        if (h != ws_io->in) fs_close(h);
    }
    strvec stdin_all;
    sv_init(&stdin_all);
    if (ndash > 0) paste_load("-", &stdin_all, zero);
    strvec *sets = (strvec *)xcalloc((size_t)nfiles, sizeof(strvec));
    int dash_seen = 0;
    for (int k = 0; k < nfiles; k++) {
        const char *fname = (i + k < argc) ? argv[i + k] : "-";
        sv_init(&sets[k]);
        if (strcmp(fname, "-") == 0) {
            int slot = dash_seen++;
            if (ndash > 1) {
                for (size_t j = (size_t)slot; j < stdin_all.count; j += (size_t)ndash)
                    sv_push(&sets[k], stdin_all.items[j]);
            } else {
                for (size_t j = 0; j < stdin_all.count; j++) sv_push(&sets[k], stdin_all.items[j]);
            }
            continue;
        }
        paste_load(fname, &sets[k], zero);
        if (sets[k].count == 0 && !ws_file_exists(fname)) rc = 1;
    }
    sv_free(&stdin_all);
    size_t pos = 0;
    if (serial) {
        for (int k = 0; k < nfiles; k++) {
            pos = 0;
            for (size_t l = 0; l < sets[k].count; l++) {
                if (l) {
                    char d = paste_delim_at(delims, ndelim, pos++);
                    if (d) outn(&d, 1);
                }
                out(sets[k].items[l]);
            }
            if (zero) io_write(ws_io, 0, "\0", 1);
            else out("\n");
        }
    } else {
        size_t max = 0;
        for (int k = 0; k < nfiles; k++)
            if (sets[k].count > max) max = sets[k].count;
        for (size_t l = 0; l < max; l++) {
            for (int k = 0; k < nfiles; k++) {
                if (k) {
                    /* 分隔符按“列序号”轮转，每行都从头开始（GNU 行为） */
                    char d = paste_delim_at(delims, ndelim, (size_t)(k - 1));
                    if (d) outn(&d, 1);
                }
                if (l < sets[k].count) out(sets[k].items[l]);
            }
            if (zero) io_write(ws_io, 0, "\0", 1);
            else out("\n");
        }
    }
    for (int k = 0; k < nfiles; k++) sv_free(&sets[k]);
    xfree(sets);
    xfree(delims);
    (void)ndelim;
    return rc;
}

/* comm — 比较两个已排序文件的三列。
 * 用法：comm [-123] 文件1 文件2
 * 要点：输入必须有序，否则结果无意义。
 */

int applet_comm(int argc, char **argv) {
    int show[3] = {1, 1, 1};
    const char *outdelim = "\t";
    int i = 1;
    for (; i < argc; i++) {
        const char *a = argv[i];
        if (a[0] != '-' || !a[1]) break;
        if (strcmp(a, "--") == 0) {
            i++;
            break;
        }
        if (strncmp(a, "--output-delimiter=", 19) == 0) {
            outdelim = a + 19;
            continue;
        }
        if (strcmp(a, "--output-delimiter") == 0) {
            if (i + 1 >= argc) {
                errf("comm: option '--output-delimiter' requires an argument\n");
                return 1;
            }
            outdelim = argv[++i];
            continue;
        }
        for (const char *p = a + 1; *p; p++) {
            if (*p == '1') show[0] = 0;
            else if (*p == '2') show[1] = 0;
            else if (*p == '3') show[2] = 0;
            else {
                errf("comm: invalid option -- '%c'\n", *p);
                return 2;
            }
        }
    }
    if (argc - i < 2) {
        errf("comm: missing operand\n");
        return 1; /* GNU comm reports a usage error, not a "serious trouble" 2 */
    }
    int rc = 0;
    strvec a, b;
    sv_init(&a);
    sv_init(&b);
    size_t la = 0, lb = 0;
    char *da = read_file_all("comm", argv[i], &la);
    char *db = read_file_all("comm", argv[i + 1], &lb);
    if (!da) rc = 1;
    if (!db) rc = 1;
    if (da) split_lines(da, la, &a);
    if (db) split_lines(db, lb, &b);
    xfree(da);
    xfree(db);
    /* GNU pads a line by the number of preceding columns it actually prints, so
       `comm -12` emits the common lines with no prefix at all; each suppressed
       column's separator is replaced by --output-delimiter as a whole string. */
    size_t pad2 = show[0] ? 1 : 0;
    size_t pad3n = (show[0] ? 1 : 0) + (show[1] ? 1 : 0);
    size_t x = 0, y = 0;
    /* GNU comm insists on sorted input: it warns once per file and exits 1 */
    int order_bad_a = 0, order_bad_b = 0;
    while (x < a.count || y < b.count) {
        if (!order_bad_a && x > 0 && x < a.count &&
            strcmp(a.items[x - 1], a.items[x]) > 0) {
            errf("comm: file 1 is not in sorted order\n");
            order_bad_a = 1;
            rc = 1;
        }
        if (!order_bad_b && y > 0 && y < b.count && strcmp(b.items[y - 1], b.items[y]) > 0) {
            errf("comm: file 2 is not in sorted order\n");
            order_bad_b = 1;
            rc = 1;
        }
        int cmp;
        if (x >= a.count) cmp = 1;
        else if (y >= b.count) cmp = -1;
        else cmp = strcmp(a.items[x], b.items[y]);
        if (cmp < 0) {
            if (show[0]) {
                out(a.items[x]);
                out("\n");
            }
            x++;
        } else if (cmp > 0) {
            if (show[1]) {
                for (size_t t = 0; t < pad2; t++) out(outdelim);
                out(b.items[y]);
                out("\n");
            }
            y++;
        } else {
            if (show[2]) {
                for (size_t t = 0; t < pad3n; t++) out(outdelim);
                out(a.items[x]);
                out("\n");
            }
            x++;
            y++;
        }
    }
    sv_free(&a);
    sv_free(&b);
    return rc;
}

/* -------------------------------------------------------------------- fmt */

/* GNU fmt 不是贪心填行：它在一段文字上做代价最优的断行，同时惩罚行偏离 goal、
   相邻行长度差（raggedness）、过多行数、句中断行与孤行/寡行。这里按 GNU fmt.c
   的代价模型实现同样的动态规划（见 coreutils src/fmt.c 的 fmt_paragraph/line_cost/
   base_cost），输入按单个空格分隔时与 GNU 逐字节一致。 */
typedef struct {
    const char *text;
    int len;
    int space; /* 此词后面的空格数 */
    unsigned paren : 1; /* 以开括号/引号开头 */
    unsigned period : 1; /* 以 [.?!][])"']* 结尾 */
    unsigned punct : 1; /* 以标点结尾 */
    unsigned final : 1; /* 句尾 */
} fmtword;

typedef struct {
    char **items;
    int *spaces;
    unsigned char *finals;
    size_t count, cap;
} fmtpara;

static void fp_init(fmtpara *p) { memset(p, 0, sizeof(*p)); }

static void fp_push(fmtpara *p, char *word, int space, unsigned char final) {
    if (p->count == p->cap) {
        p->cap = p->cap ? p->cap * 2 : 16;
        p->items = (char **)xrealloc(p->items, p->cap * sizeof(char *));
        p->spaces = (int *)xrealloc(p->spaces, p->cap * sizeof(int));
        p->finals = (unsigned char *)xrealloc(p->finals, p->cap * sizeof(unsigned char));
    }
    p->items[p->count] = word;
    p->spaces[p->count] = space;
    p->finals[p->count] = final;
    p->count++;
}

static void fp_clear(fmtpara *p) {
    for (size_t i = 0; i < p->count; i++) xfree(p->items[i]);
    p->count = 0;
}

static void fp_free(fmtpara *p) {
    fp_clear(p);
    xfree(p->items);
    xfree(p->spaces);
    xfree(p->finals);
    memset(p, 0, sizeof(*p));
}

static int fmt_word_period(const char *s, int len) {
    int last = len > 0 ? len - 1 : 0;
    while (last > 0 && strchr(")]'\"", s[last]) != NULL) last--;
    return len > 0 && strchr(".?!", s[last]) != NULL;
}

/* 按行收集单词，保留词间空格数，并按 GNU 规则判定句尾（word->final）：
   句尾 = 以 .?! 结尾且位于原行末或后面至少两个空格；原行末的空格数归一为 1 或 2。 */
static void fmt_collect_line(const char *line, size_t ll, size_t indent, fmtpara *para) {
    size_t k = indent;
    while (k < ll) {
        while (k < ll && (line[k] == ' ' || line[k] == '\t' || line[k] == '\r')) k++;
        if (k >= ll) break;
        size_t j = k;
        while (j < ll && line[j] != ' ' && line[j] != '\t' && line[j] != '\r') j++;
        char *word = xstrndup(line + k, j - k);
        int period = fmt_word_period(word, (int)(j - k));
        size_t s = j;
        while (s < ll && (line[s] == ' ' || line[s] == '\t' || line[s] == '\r')) s++;
        int at_line_end = (s >= ll);
        int raw = (int)(s - j);
        int final = period && (at_line_end || raw > 1);
        int space = at_line_end ? (final ? 2 : 1) : (raw > 0 ? raw : 1);
        fp_push(para, word, space, (unsigned char)final);
        k = s;
    }
}

static long long fmt_sq(long long n) { return n * n; }
static long long fmt_short_cost(long long n) { return fmt_sq(n * 10); }
static long long fmt_line_cost(const fmtword *w, const size_t *nxt, const size_t *line_len,
                               size_t next, size_t n, int len, int goal) {
    if (next == n) return 0; /* 最后一行不计长度代价 */
    long long cost = fmt_short_cost((long long)goal - len);
    if (nxt[next] != n) cost += fmt_short_cost((long long)len - line_len[next]) / 2;
    (void)w;
    return cost;
}

static long long fmt_base_cost(const fmtword *w, size_t i) {
    const long long line_cost = 4900; /* EQUIV(70) */
    const long long sentence_bonus = 2500; /* EQUIV(50) */
    const long long nobreak_cost = 360000; /* EQUIV(600) */
    const long long punct_bonus = 1600; /* EQUIV(40) */
    long long cost = line_cost;
    if (i > 0) {
        const fmtword *prev = &w[i - 1];
        if (prev->period) {
            if (prev->final) cost -= sentence_bonus;
            else cost += nobreak_cost;
        } else if (prev->punct) {
            cost -= punct_bonus;
        } else if (i > 1 && w[i - 2].final) {
            cost += 40000 / (prev->len + 2); /* WIDOW_COST */
        }
    }
    if (w[i].paren) cost -= punct_bonus; /* PAREN_BONUS */
    else if (w[i].final) cost += 22500 / (w[i].len + 2); /* ORPHAN_COST */
    return cost;
}

static void fmt_emit_line(fmtpara *para, size_t from, size_t to, const char *prefix) {
    out(prefix ? prefix : "");
    for (size_t k = from; k < to; k++) {
        if (k > from) {
            int sp = para->spaces[k - 1];
            if (sp < 1) sp = 1;
            while (sp-- > 0) out(" ");
        }
        out(para->items[k]);
    }
    out("\n");
}

static void fmt_paragraph(fmtpara *para, int width, int goal, const char *prefix) {
    size_t n = para->count;
    if (!n) return;
    const char *pfx = prefix ? prefix : "";
    size_t plen = strlen(pfx);
    fmtword *w = (fmtword *)xcalloc(n, sizeof(fmtword));
    for (size_t i = 0; i < n; i++) {
        const char *s = para->items[i];
        int len = (int)strlen(s);
        w[i].text = s;
        w[i].len = len;
        w[i].space = para->spaces[i];
        w[i].paren = (len > 0 && strchr("(['`\"", s[0]) != NULL);
        int last = len > 0 ? len - 1 : 0;
        w[i].punct = len > 0 && ispunct((unsigned char)s[last]);
        while (last > 0 && strchr(")]'\"", s[last]) != NULL) last--;
        w[i].period = len > 0 && strchr(".?!", s[last]) != NULL;
        w[i].final = para->finals[i] ? 1 : 0;
    }
    /* GNU 在读完段落后强制把最后一个词标成句尾 */
    w[n - 1].period = 1;
    w[n - 1].final = 1;

    long long *best = (long long *)xmalloc(sizeof(long long) * (n + 1));
    size_t *nxt = (size_t *)xmalloc(sizeof(size_t) * (n + 1));
    size_t *line_len = (size_t *)xmalloc(sizeof(size_t) * (n + 1));
    best[n] = 0;
    nxt[n] = n;
    line_len[n] = 0;
    for (size_t i = n; i-- > 0;) {
        long long bestcost = LLONG_MAX;
        int len = (int)plen + w[i].len;
        size_t br = i;
        for (;;) {
            br++;
            long long wcost = fmt_line_cost(w, nxt, line_len, br, n, len, goal) + best[br];
            if (wcost < bestcost) {
                bestcost = wcost;
                nxt[i] = br;
                line_len[i] = (size_t)len;
            }
            if (br == n) break;
            len += w[br - 1].space + w[br].len; /* 达到/超过宽度则不再考虑更长的行 */
            if (len >= width) break;
        }
        best[i] = bestcost + fmt_base_cost(w, i);
    }
    for (size_t i = 0; i < n; i = nxt[i]) fmt_emit_line(para, i, nxt[i], pfx);
    xfree(w);
    xfree(best);
    xfree(nxt);
    xfree(line_len);
}

static void fmt_split_line(const char *line, size_t ll, int width, int goal, int split_only) {
    size_t indent = 0;
    while (indent < ll && (line[indent] == ' ' || line[indent] == '\t')) indent++;
    int blank = 1;
    for (size_t k = indent; k < ll; k++)
        if (line[k] != ' ' && line[k] != '\t' && line[k] != '\r') { blank = 0; break; }
    (void)split_only;
    if (blank) return;
    /* prefix 用堆上的小串，避免指向输入数据的临时区 */
    char *prefix = xstrndup(line, indent);
    fmtpara para;
    fp_init(&para);
    fmt_collect_line(line, ll, indent, &para);
    if (para.count) fmt_paragraph(&para, width, goal, prefix);
    fp_free(&para);
    xfree(prefix);
}

/* 按原行处理：-s 只折长行不合并；普通模式把连续非空行并成段落并沿用首行缩进 */
static void fmt_text(const char *data, size_t len, int width, int goal, int split_only) {
    if (split_only) {
        const char *p = data, *end = data + len;
        while (p < end) {
            const char *nl = memchr(p, '\n', (size_t)(end - p));
            size_t ll = nl ? (size_t)(nl - p) : (size_t)(end - p);
            size_t indent = 0;
            while (indent < ll && (p[indent] == ' ' || p[indent] == '\t' || p[indent] == '\r')) indent++;
            if (indent == ll) out("\n");
            else fmt_split_line(p, ll, width, goal, 1);
            if (!nl) {
                out("\n");
                break;
            }
            p = nl + 1;
            if (p == end) break;
        }
        return;
    }
    fmtpara para;
    fp_init(&para);
    char *prefix = NULL;
    size_t para_indent = 0;
    const char *p = data, *end = data + len;
    while (p < end) {
        const char *nl = memchr(p, '\n', (size_t)(end - p));
        size_t ll = nl ? (size_t)(nl - p) : (size_t)(end - p);
        size_t indent = 0;
        while (indent < ll && (p[indent] == ' ' || p[indent] == '\t' || p[indent] == '\r')) indent++;
        if (indent == ll) {
            if (para.count) {
                fmt_paragraph(&para, width, goal, prefix ? prefix : "");
                fp_clear(&para);
            }
            if (prefix) { xfree(prefix); prefix = NULL; }
            para_indent = 0;
            out("\n");
        } else {
            /* GNU 普通模式下缩进不同的行属于新段落，不能并进当前段落 */
            if (para.count && indent != para_indent) {
                fmt_paragraph(&para, width, goal, prefix ? prefix : "");
                fp_clear(&para);
                xfree(prefix);
                prefix = NULL;
            }
            if (!prefix) {
                prefix = xstrndup(p, indent);
                para_indent = indent;
            }
            fmt_collect_line(p, ll, indent, &para);
        }
        if (!nl) break;
        p = nl + 1;
    }
    if (para.count) fmt_paragraph(&para, width, goal, prefix ? prefix : "");
    if (prefix) xfree(prefix);
    fp_free(&para);
}

/* fmt — 重新断行。
 * 用法：fmt [-w 宽度] [文件...]
 * 要点：按 GNU 同款代价最优算法断行（行宽偏差、相邻行差、标点与孤寡行）。
 */
int applet_fmt(int argc, char **argv) {
    int width = 75, goal = 0, split_only = 0, width_set = 0, i = 1;
    for (; i < argc; i++) {
        if (strncmp(argv[i], "-g", 2) == 0) {
            const char *v = argv[i][2] ? argv[i] + 2 : (i + 1 < argc ? argv[++i] : NULL);
            if (!v) {
                errf("fmt: option requires an argument -- 'g'\n");
                return 2;
            }
            goal = atoi(v);
            if (goal <= 0) {
                errf("fmt: invalid width: '%s'\n", v);
                return 2;
            }
            continue;
        }
        if (strcmp(argv[i], "-s") == 0) {
            split_only = 1;
            continue;
        }
        if (strcmp(argv[i], "-u") == 0 || strcmp(argv[i], "-c") == 0) continue;
        if (strncmp(argv[i], "-w", 2) == 0) {
            const char *v = argv[i][2] ? argv[i] + 2 : (i + 1 < argc ? argv[++i] : NULL);
            if (!v) {
                errf("fmt: option requires an argument -- 'w'\n");
                return 2;
            }
            width = atoi(v);
            if (width <= 0) {
                errf("fmt: invalid width: '%s'\n", v);
                return 2;
            }
            width_set = 1;
            continue;
        }
        if (argv[i][0] != '-' || !argv[i][1]) break;
        errf("fmt: invalid option -- '%c'\n", argv[i][1]);
        return 2;
    }
    /* GNU：只给 -g 时宽度取 goal+10；默认 goal 是宽度的 93.5%（187/200） */
    if (goal > 0 && !width_set) width = goal + 10;
    if (goal <= 0) goal = width * 187 / 200;
    if (goal > width) {
        errf("fmt: invalid goal: '%d'\n", goal);
        return 2;
    }
    if (i >= argc) {
        strbuf in;
        sb_init(&in);
        if (read_stdin_all(&in) < 0) {
            sb_free(&in);
            return 1;
        }
        fmt_text(in.data ? in.data : "", in.len, width, goal, split_only);
        sb_free(&in);
        return 0;
    }
    int rc = 0;
    for (; i < argc; i++) {
        size_t len = 0;
        char *data = read_file_all("fmt", argv[i], &len);
        if (!data) {
            rc = 1;
            continue;
        }
        fmt_text(data, len, width, goal, split_only);
        xfree(data);
    }
    return rc;
}

/* ----------------------------------------------------------------- column */

/* CJK and fullwidth forms occupy two terminal cells */
static size_t disp_width(const char *s) {
    size_t w = 0;
    for (const unsigned char *p = (const unsigned char *)s; *p;) {
        unsigned cp = *p;
        int extra = 0;
        if (cp < 0x80) {
            /* the shared p++ below advances it */
        } else if ((cp & 0xE0) == 0xC0) {
            extra = 1;
            cp &= 0x1F;
        } else if ((cp & 0xF0) == 0xE0) {
            extra = 2;
            cp &= 0x0F;
        } else {
            extra = 3;
            cp &= 0x07;
        }
        for (int k = 0; k < extra && p[1]; k++) cp = (cp << 6) | (*(++p) & 0x3F);
        p++;
        int wide = (cp >= 0x1100 && cp <= 0x115F) || (cp >= 0x2E80 && cp <= 0xA4CF) ||
                   (cp >= 0xAC00 && cp <= 0xD7A3) || (cp >= 0xF900 && cp <= 0xFAFF) ||
                   (cp >= 0xFE30 && cp <= 0xFE6F) || (cp >= 0xFF00 && cp <= 0xFF60) ||
                   (cp >= 0xFFE0 && cp <= 0xFFE6) || (cp >= 0x20000 && cp <= 0x3FFFD);
        w += wide ? 2 : 1;
    }
    return w;
}

static void column_split(const char *line, const char *sep, strvec *cells) {
    if (!sep || !*sep) {
        const char *p = line;
        while (*p) {
            while (*p == ' ' || *p == '\t') p++;
            if (!*p) break;
            const char *start = p;
            while (*p && *p != ' ' && *p != '\t') p++;
            sv_push_own(cells, xstrndup(start, (size_t)(p - start)));
        }
        return;
    }
    const char *start = line;
    for (const char *p = line;; p++) {
        if (*p == 0) {
            sv_push_own(cells, xstrdup(start));
            break;
        }
        if (strchr(sep, *p)) {
            sv_push_own(cells, xstrndup(start, (size_t)(p - start)));
            start = p + 1;
        }
    }
}

static int column_load(const char *path, strbuf *in) {
    size_t len = 0;
    char *data = read_file_all("column", path, &len);
    if (!data) return -1;
    sb_add(in, data, len);
    xfree(data);
    return 0;
}

/* column — 按列对齐输出。
 * 用法：column [-t] [-s 分隔符]
 * 要点：需要先读完输入才能算列宽，内存占用与输入成正比。
 */
int applet_column(int argc, char **argv) {
    int table = 0, i = 1;
    const char *sep = NULL, *outsep = "  ";
    for (; i < argc; i++) {
        if (strcmp(argv[i], "-t") == 0) {
            table = 1;
            continue;
        }
        if ((argv[i][1] == 's' || argv[i][1] == 'o' || argv[i][1] == 'c') &&
            (argv[i][2] || i + 1 < argc)) {
            char opt = argv[i][1];
            const char *v = argv[i][2] ? argv[i] + 2 : argv[++i];
            if (opt == 's') sep = v;
            else if (opt == 'o') outsep = v;
            else {
                errf("column: -c is not supported\n");
                return 2;
            }
            continue;
        }
        if (argv[i][0] == '-' && argv[i][1]) {
            errf("column: invalid option -- '%c'\n", argv[i][1]);
            return 2;
        }
        break;
    }
    strbuf in;
    sb_init(&in);
    if (i >= argc) {
        if (read_stdin_all(&in) < 0) {
            sb_free(&in);
            return 1;
        }
    } else {
        for (int k = i; k < argc; k++) {
            if (column_load(argv[k], &in) < 0) {
                sb_free(&in);
                return 1;
            }
        }
    }
    strvec lines;
    sv_init(&lines);
    split_lines(in.data ? in.data : "", in.len, &lines);
    sb_free(&in);

    if (!table) {
        for (size_t k = 0; k < lines.count; k++) {
            out(lines.items[k]);
            out("\n");
        }
        sv_free(&lines);
        return 0;
    }

    /* GNU column -t ignores blank input lines entirely and pads every non-blank
       row out to the table's full column count; the final column is never
       right-padded, so a missing trailing field only leaves the preceding
       separator visible. */
    size_t nrows = 0, ncols = 0;
    for (size_t r = 0; r < lines.count; r++)
        if (lines.items[r][0]) nrows++;
    strvec *rows = (strvec *)xcalloc(nrows ? nrows : 1, sizeof(strvec));
    size_t ri = 0;
    for (size_t r = 0; r < lines.count; r++) {
        if (!lines.items[r][0]) continue;
        sv_init(&rows[ri]);
        column_split(lines.items[r], sep, &rows[ri]);
        if (rows[ri].count > ncols) ncols = rows[ri].count;
        ri++;
    }
    size_t *w = (size_t *)xcalloc(ncols ? ncols : 1, sizeof(size_t));
    for (size_t r = 0; r < nrows; r++)
        for (size_t c = 0; c < rows[r].count; c++) {
            size_t dw = disp_width(rows[r].items[c]);

            if (dw > w[c]) w[c] = dw;
        }

    for (size_t r = 0; r < nrows; r++) {
        for (size_t c = 0; c < ncols; c++) {
            const char *cell = (c < rows[r].count) ? rows[r].items[c] : "";
            size_t dw = disp_width(cell);
            out(cell);
            if (c + 1 < ncols) {
                for (size_t k = dw; k < w[c]; k++) out(" ");
                out(outsep);
            }
        }
        out("\n");
    }
    for (size_t r = 0; r < nrows; r++) sv_free(&rows[r]);
    xfree(rows);
    xfree(w);
    sv_free(&lines);
    return 0;
}

/* ---------------------------------------------------------------- hexdump */

static void hexdump_canonical(const unsigned char *p, size_t n, unsigned long long off) {
    outf("%08llx  ", off);
    for (size_t i = 0; i < 16; i++) {
        if (i == 8) out(" ");
        if (i < n) outf("%02x ", p[i]);
        else out("   ");
    }
    out(" |");
    for (size_t i = 0; i < n; i++) {
        char c = (p[i] >= 0x20 && p[i] < 0x7f) ? (char)p[i] : '.';
        outn(&c, 1);
    }
    out("|\n");
}

static void hexdump_line(const unsigned char *p, size_t n, unsigned long long off, char style) {
    if (style == 'C') {
        hexdump_canonical(p, n, off);
        return;
    }
    outf("%07llx", off);
    if (style == 'c') {
        for (size_t i = 0; i < n; i++) {
            unsigned char c = p[i];
            if (c >= 0x20 && c < 0x7f) outf("   %c", c);
            else if (c == '\n') out("  \\n");
            else if (c == '\t') out("  \\t");
            else outf(" %03o", c);
        }
    } else if (style == 'b') {
        for (size_t i = 0; i < n; i++) outf(" %03o", p[i]);
    } else {
        /* default / -x: 16-bit little-endian words, like GNU hexdump */
        for (size_t i = 0; i < n; i += 2) {
            unsigned v = p[i];
            if (i + 1 < n) v |= (unsigned)p[i + 1] << 8;
            outf(" %04x", v);
        }
    }
    out("\n");
}

/* hexdump — 十六进制转储。
 * 用法：hexdump [-C] [文件...]
 * 要点：默认两字节一组，-C 为规范格式。
 */
int applet_hexdump(int argc, char **argv) {
    char style = 'x';
    long long skip = 0, limit = -1;
    int i = 1;
    for (; i < argc; i++) {
        const char *a = argv[i];
        if (strcmp(a, "-C") == 0) {
            style = 'C';
            continue;
        }
        if (strcmp(a, "-b") == 0) {
            style = 'b';
            continue;
        }
        if (strcmp(a, "-c") == 0) {
            style = 'c';
            continue;
        }
        if (strcmp(a, "-x") == 0 || strcmp(a, "-d") == 0 || strcmp(a, "-o") == 0) {
            style = 'x';
            continue;
        }
        if (strcmp(a, "-n") == 0 && i + 1 < argc) {
            limit = atoll(argv[++i]);
            continue;
        }
        if (strcmp(a, "-s") == 0 && i + 1 < argc) {
            skip = atoll(argv[++i]);
            continue;
        }
        if (a[0] == '-' && a[1]) {
            errf("hexdump: invalid option -- '%c'\n", a[1]);
            return 2;
        }
        break;
    }
    strbuf in;
    sb_init(&in);
    if (i >= argc) {
        if (read_stdin_all(&in) < 0) {
            sb_free(&in);
            return 1;
        }
    } else {
        size_t len = 0;
        char *data = read_file_all("hexdump", argv[i], &len);
        if (!data) {
            sb_free(&in);
            return 1;
        }
        sb_add(&in, data, len);
        xfree(data);
    }
    const unsigned char *buf = (const unsigned char *)(in.data ? in.data : "");
    size_t len = in.len;
    if (skip > 0) {
        if ((size_t)skip >= len) len = 0;
        else {
            len -= (size_t)skip;
            buf += skip;
        }
        if (len == 0) skip = 0;
    }
    if (limit >= 0 && (size_t)limit < len) len = (size_t)limit;
    for (size_t off = 0; off < len; off += 16) {
        size_t n = len - off < 16 ? len - off : 16;
        hexdump_line(buf + off, n, (unsigned long long)skip + off, style);
    }
    outf("%07llx\n", (unsigned long long)skip + (unsigned long long)len);
    sb_free(&in);
    return 0;
}
