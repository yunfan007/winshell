/* ============================================================================
 * text.c — 文本处理核心 applet
 *
 * 包含：grep、head、sed、tail、wc。
 *
 * 注意点
 *   - grep 支持 BRE/ERE、-i/-v/-c/-l/-n/-o/-q/-r，递归时跳过重解析点；
 *   - sed 的脚本先编译成指令表，s 命令的分隔符可自定义，-i 先写临时文件
 *     再替换，备份后缀按 -i.bak 处理；
 *   - head/tail 的 -n -N 与 -c -N 必须读完全部输入才知道边界；
 *   - wc 的 -l/-w/-c/-m 一次遍历同时统计，UTF-8 字符数按码点计。
 * ==========================================================================*/
#include "shell.h"
#include "regex.h"
#include <ctype.h>

/* read just enough of a stream for `head`: stops at EOF, byte limit or line limit */
static int read_prefix(HANDLE h, long nlines, long nbytes, strbuf *sb) {
    char tmp[4096];
    DWORD got = 0;
    long lines = 0;
    while (ReadFile(h, tmp, sizeof(tmp), &got, NULL) && got > 0) {
        sb_add(sb, tmp, got);
        for (DWORD i = 0; i < got; i++)
            if (tmp[i] == '\n') lines++;
        if (nbytes >= 0) {
            if ((long)sb->len >= nbytes) break;
        } else if (lines >= nlines) {
            break;
        }
    }
    return 0;
}

/* ------------------------------------------------------------------ head */

/* `head -n -N` and `head -c -N` mean everything but the last N units, which is
   only knowable once the whole input has been read */
static size_t head_keep_len(const strbuf *sb, long drop_lines, long drop_bytes) {
    if (drop_bytes > 0) {
        if ((unsigned long long)drop_bytes >= (unsigned long long)sb->len) return 0;
        return sb->len - (size_t)drop_bytes;
    }
    size_t pos = sb->len;
    if (pos && sb->data[pos - 1] == '\n') pos--;
    long seen = 0;
    while (pos > 0 && seen < drop_lines) {
        pos--;
        if (sb->data[pos] == '\n') seen++;
    }
    if (seen < drop_lines) return 0;
    return pos ? pos + 1 : 0;
}

/* head — 输出前若干行。
 * 用法：head [-n N] [文件...]
 * 要点：-n -N 表示除末尾 N 行外的全部。
 */
int applet_head(int argc, char **argv) {
    long nlines = 10, nbytes = -1;
    int quiet = 0, verbose = 0, bytes_set = 0;
    int i = 1;
    for (; i < argc; i++) {
        if (argv[i][0] != '-' || !argv[i][1]) break;
        if (strcmp(argv[i], "-n") == 0 && i + 1 < argc) {
            nlines = atol(argv[++i]);
            continue;
        }
        if (strncmp(argv[i], "-n", 2) == 0 && argv[i][2]) {
            nlines = atol(argv[i] + 2);
            continue;
        }
        if (strcmp(argv[i], "-c") == 0 && i + 1 < argc) {
            nbytes = atol(argv[++i]);
            bytes_set = 1;
            continue;
        }
        if (strncmp(argv[i], "-c", 2) == 0 && argv[i][2]) {
            nbytes = atol(argv[i] + 2);
            bytes_set = 1;
            continue;
        }
        if (isdigit((unsigned char)argv[i][1])) { /* GNU 老写法：head -20 */
            nlines = atol(argv[i] + 1);
            continue;
        }
        for (const char *p = argv[i] + 1; *p; p++) {
            switch (*p) {
            case 'q': quiet = 1; break;
            case 'v': verbose = 1; break;
            default:
                errf("head: invalid option -- '%c'\n", *p);
                return 1;
            }
        }
    }
    long drop_lines = (!bytes_set && nlines < 0) ? -nlines : 0;
    long drop_bytes = (bytes_set && nbytes < 0) ? -nbytes : 0;
    int status = 0;
    int nfiles = argc - i;
    do {
        const char *path = (i < argc) ? argv[i] : "-";
        HANDLE h;
        if (fs_open_read(path, &h) < 0) {
            errf("head: cannot open '%s' for reading: %s\n", path, ws_strerror());
            status = 1;
            i++;
            continue;
        }
        strbuf sb;
        sb_init(&sb);
        DWORD mode = 0;
        if (drop_lines || drop_bytes) {
            fs_read_all(h, &sb);
            if (h != ws_io->in) fs_close(h);
            if ((nfiles > 1 || verbose) && !quiet) outf("==> %s <==\n", path);
            size_t keep = head_keep_len(&sb, drop_lines, drop_bytes);
            io_write(ws_io, 0, sb.data ? sb.data : "", keep);
            sb_free(&sb);
            i++;
            if (i < argc && nfiles > 1 && !quiet) out("\n");
            continue;
        }
        if (h == ws_io->in && GetConsoleMode(h, &mode)) fs_read_all(h, &sb);
        else read_prefix(h, nlines, nbytes, &sb);
        if (h != ws_io->in) fs_close(h);
        if ((nfiles > 1 || verbose) && !quiet) outf("==> %s <==\n", path);
        if (nbytes >= 0) {
            size_t n = (size_t)nbytes < sb.len ? (size_t)nbytes : sb.len;
            io_write(ws_io, 0, sb.data ? sb.data : "", n);
        } else {
            long count = 0;
            size_t k = 0;
            for (; k < sb.len && count < nlines; k++)
                if (sb.data[k] == '\n') count++;
            io_write(ws_io, 0, sb.data ? sb.data : "", k);
        }
        sb_free(&sb);
        i++;
        if (i < argc && nfiles > 1 && !quiet) out("\n");
    } while (i < argc);
    return status;
}

/* ------------------------------------------------------------------ tail */

/* tail 的 -n/-c 允许负数，含义与正数相同（都是“最后 N 个”） */
static long tail_num(const char *v) {
    long n = atol(v);
    return n < 0 ? -n : n;
}

/* tail — 输出末尾行。
 * 用法：tail [-n N] [文件...]
 * 要点：-n +N 表示从第 N 行开始。
 */
int applet_tail(int argc, char **argv) {
    long nlines = 10, nbytes = -1;
    int quiet = 0, verbose = 0, from_start = 0, bytes_from_start = 0, follow = 0;
    int i = 1;
    for (; i < argc; i++) {
        if (argv[i][0] != '-' || !argv[i][1]) break;
        if (strcmp(argv[i], "-n") == 0 && i + 1 < argc) {
            const char *v = argv[++i];
            if (*v == '+') {
                from_start = 1;
                nlines = atol(v + 1);
            } else {
                nlines = tail_num(v);
            }
            continue;
        }
        if (strncmp(argv[i], "-n", 2) == 0 && argv[i][2]) {
            const char *v = argv[i] + 2;
            if (*v == '+') {
                from_start = 1;
                nlines = atol(v + 1);
            } else {
                nlines = tail_num(v);
            }
            continue;
        }
        if (strcmp(argv[i], "-c") == 0 && i + 1 < argc) {
            const char *v = argv[++i];
            if (*v == '+') {
                bytes_from_start = 1;
                nbytes = atol(v + 1);
            } else {
                nbytes = tail_num(v);
            }
            continue;
        }
        if (strncmp(argv[i], "-c", 2) == 0 && argv[i][2]) {
            const char *v = argv[i] + 2;
            if (*v == '+') {
                bytes_from_start = 1;
                nbytes = atol(v + 1);
            } else {
                nbytes = tail_num(v);
            }
            continue;
        }
        if (isdigit((unsigned char)argv[i][1])) { /* GNU 老写法：tail -20 */
            nlines = atol(argv[i] + 1);
            continue;
        }
        for (const char *p = argv[i] + 1; *p; p++) {
            switch (*p) {
            case 'q': quiet = 1; break;
            case 'v': verbose = 1; break;
            case 'f': follow = 1; break;
            default:
                errf("tail: invalid option -- '%c'\n", *p);
                return 1;
            }
        }
    }
    int status = 0;
    int nfiles = argc - i;
    do {
        const char *path = (i < argc) ? argv[i] : "-";
        HANDLE h;
        if (fs_open_read(path, &h) < 0) {
            errf("tail: cannot open '%s' for reading: %s\n", path, ws_strerror());
            status = 1;
            i++;
            continue;
        }
        strbuf sb;
        sb_init(&sb);
        fs_read_all(h, &sb);
        if (h != ws_io->in && !follow) fs_close(h);
        if ((nfiles > 1 || verbose) && !quiet) outf("==> %s <==\n", path);
        if (nbytes >= 0 && bytes_from_start) {
            /* tail -c +N：从第 N 个字节开始（1 基），与 GNU 一致 */
            size_t skip = nbytes > 0 ? (size_t)(nbytes - 1) : 0;
            if (skip < sb.len) io_write(ws_io, 0, sb.data + skip, sb.len - skip);
        } else if (nbytes >= 0) {
            size_t n = (size_t)nbytes < sb.len ? (size_t)nbytes : sb.len;
            if (n) io_write(ws_io, 0, sb.data + sb.len - n, n);
        } else if (from_start) {
            long line = 0;
            size_t k = 0;
            for (; k < sb.len; k++) {
                if (line >= nlines - 1) break;
                if (sb.data[k] == '\n') line++;
            }
            if (k < sb.len) io_write(ws_io, 0, sb.data + k, sb.len - k);
        } else {
            long count = 0;
            size_t k = sb.len;
            while (k > 0) {
                k--;
                if (sb.data[k] == '\n') {
                    count++;
                    if (count > nlines) {
                        k++;
                        break;
                    }
                }
            }
            if (k < sb.len) io_write(ws_io, 0, sb.data + k, sb.len - k);
        }
        if (follow && h != ws_io->in) {
            io_flush(ws_io); /* 先把已有末尾推给调用方，否则管道/文件看不到头几行 */
            /* GNU tail -f：先输出已有末尾，再轮询文件增长。使用 Share 模式
               打开的文件在写入方追加时能看到新字节；文件被截断则从头再来。 */
            LARGE_INTEGER pos;
            pos.QuadPart = (LONGLONG)sb.len;
            SetFilePointerEx(h, pos, NULL, FILE_BEGIN);
            while (!ws_cancel_requested() && !ws_pipe_broken()) {
                Sleep(200);
                LARGE_INTEGER size;
                if (!GetFileSizeEx(h, &size)) break;
                if (size.QuadPart < pos.QuadPart) {
                    pos.QuadPart = 0;
                    SetFilePointerEx(h, pos, NULL, FILE_BEGIN);
                }
                if (size.QuadPart <= pos.QuadPart) continue;
                char chunk[65536];
                DWORD want = (DWORD)((size.QuadPart - pos.QuadPart) < (LONGLONG)sizeof(chunk)
                                         ? (size.QuadPart - pos.QuadPart)
                                         : (LONGLONG)sizeof(chunk));
                DWORD got = 0;
                if (!ReadFile(h, chunk, want, &got, NULL) || got == 0) break;
                io_write(ws_io, 0, chunk, got);
                io_flush(ws_io);
                pos.QuadPart += got;
            }
            fs_close(h);
        }
        sb_free(&sb);
        i++;
        if (i < argc && nfiles > 1 && !quiet) out("\n");
    } while (i < argc);
    return status;
}

/* -------------------------------------------------------------------- wc */

/* GNU wc layout: with several operands every count is right-aligned in a column as
   wide as the sum of the input sizes; a single operand or stdin uses one space. */
static void wc_put(int width, unsigned long long v) {
    if (width > 0) outf("%*llu", width, v);
    else outf("%llu", v);
}

static void print_counts(int width, int lines, int words, int bytes, int chars,
                         unsigned long long nl, unsigned long long nw, unsigned long long nb,
                         unsigned long long nc) {
    int first = 1;
    if (lines) {
        wc_put(width, nl);
        first = 0;
    }
    if (words) {
        if (!first) out(" ");
        wc_put(width, nw);
        first = 0;
    }
    if (bytes) {
        if (!first) out(" ");
        wc_put(width, nb);
        first = 0;
    }
    if (chars) {
        if (!first) out(" ");
        wc_put(width, nc);
    }
}

/* 解一个 UTF-8 码点：返回占用的字节数，非法序列按 1 字节、码点即该字节处理 */
static int utf8_decode(const unsigned char *p, size_t n, unsigned *cp) {
    if (!n) return 0;
    unsigned c = p[0];
    if (c < 0x80) {
        *cp = c;
        return 1;
    }
    int len = (c >= 0xF0) ? 4 : (c >= 0xE0) ? 3 : (c >= 0xC0) ? 2 : 0;
    if (!len || (size_t)len > n) {
        *cp = c;
        return 1;
    }
    unsigned v = c & (0xFFu >> (len + 1));
    for (int k = 1; k < len; k++) {
        if ((p[k] & 0xC0) != 0x80) {
            *cp = c;
            return 1;
        }
        v = (v << 6) | (p[k] & 0x3F);
    }
    *cp = v;
    return len;
}

/* 终端里占几列：CJK、全角标点等宽字符按 2 列算 */
static int utf8_cell_width(unsigned cp) {
    if (cp == 0) return 0;
    if (cp < 32 || (cp >= 0x7F && cp < 0xA0)) return 0;
    if ((cp >= 0x1100 && cp <= 0x115F) || (cp >= 0x2E80 && cp <= 0xA4CF) ||
        (cp >= 0xAC00 && cp <= 0xD7A3) || (cp >= 0xF900 && cp <= 0xFAFF) ||
        (cp >= 0xFE30 && cp <= 0xFE6F) || (cp >= 0xFF00 && cp <= 0xFF60) ||
        (cp >= 0xFFE0 && cp <= 0xFFE6) || (cp >= 0x1F300 && cp <= 0x1F64F) ||
        (cp >= 0x20000 && cp <= 0x3FFFD))
        return 2;
    return 1;
}

static int wc_digits(unsigned long long v) {
    int d = 1;
    while (v >= 10) {
        v /= 10;
        d++;
    }
    return d;
}

/* GNU sizes the columns from the sum of the input sizes, which it can only know in
   advance for regular files; anything else falls back to the fixed stdin width. */
static int wc_column_width(int nfiles, char **argv, int first) {
    if (nfiles < 2) return 0;
    unsigned long long sum = 0;
    for (int k = 0; k < nfiles; k++) {
        wchar_t *w = path_to_win(argv[first + k]);
        WIN32_FILE_ATTRIBUTE_DATA fad;
        if (GetFileAttributesExW(w, GetFileExInfoStandard, &fad) &&
            !(fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
            ULARGE_INTEGER u;
            u.LowPart = fad.nFileSizeLow;
            u.HighPart = fad.nFileSizeHigh;
            sum += u.QuadPart;
        }
        xfree(w);
    }
    return sum ? wc_digits(sum) : 7;
}

/* wc — 统计行数、词数、字节数。
 * 用法：wc [-lwcm] [文件...]
 * 要点：字符数按 UTF-8 码点统计。
 */
int applet_wc(int argc, char **argv) {
    int lines = 0, words = 0, bytes = 0, chars = 0, maxlen = 0;
    int i = 1;
    for (; i < argc; i++) {
        if (argv[i][0] != '-' || !argv[i][1]) break;
        if (strcmp(argv[i], "--") == 0) {
            i++;
            break;
        }
        for (const char *p = argv[i] + 1; *p; p++) {
            switch (*p) {
            case 'l': lines = 1; break;
            case 'w': words = 1; break;
            case 'c': bytes = 1; break;
            case 'm': chars = 1; break;
            case 'L': maxlen = 1; break;
            default:
                errf("wc: invalid option -- '%c'\n", *p);
                return 1;
            }
        }
    }
    if (!lines && !words && !bytes && !chars && !maxlen) lines = words = bytes = 1;
    int other_cols = lines || words || bytes || chars;
    unsigned long long tl = 0, tw = 0, tc = 0, tch = 0, tmax = 0;
    int status = 0;
    int nfiles = argc - i;
    int width = wc_column_width(nfiles, argv, i);
    do {
        const char *path = (i < argc) ? argv[i] : "-";
        HANDLE h;
        if (fs_open_read(path, &h) < 0) {
            errf("wc: %s: %s\n", path, ws_strerror());
            status = 1;
            i++;
            continue;
        }
        strbuf sb;
        sb_init(&sb);
        fs_read_all(h, &sb);
        if (h != ws_io->in) fs_close(h);
        unsigned long long nl = 0, nw = 0, mxl = 0, nchars = 0;
        unsigned long long col = 0;
        int inword = 0;
        const unsigned char *u = (const unsigned char *)(sb.data ? sb.data : "");
        for (size_t k = 0; k < sb.len;) {
            unsigned cp = 0;
            int step = utf8_decode(u + k, sb.len - k, &cp);
            if (cp == '\n') {
                nl++;
                if (col > mxl) mxl = col;
                col = 0;
                inword = 0;
                nchars++;
                k += (size_t)step;
                continue;
            }
            nchars++;
            if (cp == '\t') col += 8 - (col % 8);
            else col += (unsigned long long)utf8_cell_width(cp);
            if (cp == ' ' || cp == '\t' || cp == '\r' || cp == '\v' || cp == '\f') inword = 0;
            else if (!inword) {
                inword = 1;
                nw++;
            }
            k += (size_t)step;
        }
        if (col > mxl) mxl = col; /* 末行没有换行 */
        print_counts(width, lines, words, bytes, chars, nl, nw, (unsigned long long)sb.len, nchars);
        if (maxlen) {
            if (other_cols) out(" ");
            wc_put(width, mxl);
        }
        if (i < argc) outf(" %s", path);
        out("\n");
        tl += nl;
        tw += nw;
        tc += sb.len;
        tch += nchars;
        if (mxl > tmax) tmax = mxl;
        sb_free(&sb);
        i++;
    } while (i < argc);
    if (nfiles > 1) {
        print_counts(width, lines, words, bytes, chars, tl, tw, tc, tch);
        if (maxlen) {
            if (other_cols) out(" ");
            wc_put(width, tmax);
        }
        out(" total\n");
    }
    return status;
}

/* ------------------------------------------------------------------ grep */

typedef struct {
    int ignore_case, invert, count, line_no, files_with, files_without, recursive, extended,
        fixed, quiet, word, line_regex, only, no_name, with_name, before, after, max;
    int follow; /* -R：递归时跟随符号链接；-r 只把命令行上的链接当普通参数 */
    int silent; /* -s: 打开失败时不打印诊断 */
    int err;    /* 曾经有文件打开失败，退出码要变成 2 */
} grepopts;

/* translate a POSIX basic regular expression into the extended form this engine
   understands: \( \) \| \+ \? \{ \} become operators, unescaped ones stay literal */
/* sed 的正则里 \t 等是控制字符本身；其余反斜杠序列原样留给正则编译器 */
static char *sed_unescape(const char *p) {
    strbuf b;
    sb_init(&b);
    for (const char *s = p; *s; s++) {
        if (*s == '\\' && s[1]) {
            char c = 0;
            switch (s[1]) {
            case 't': c = '\t'; break;
            case 'n': c = '\n'; break;
            case 'r': c = '\r'; break;
            case 'f': c = '\f'; break;
            case 'v': c = '\v'; break;
            case 'a': c = '\a'; break;
            default: break;
            }
            if (c) {
                sb_addc(&b, c);
                s++;
                continue;
            }
        }
        sb_addc(&b, *s);
    }
    return sb_steal(&b);
}

static char *bre_to_ere(const char *p) {
    strbuf b;
    sb_init(&b);
    for (const char *s = p; *s; s++) {
        if (*s == '\\' && s[1]) {
            char n = s[1];
            if (strchr("()|+?{}", n)) {
                sb_addc(&b, n);
            } else if (isalnum((unsigned char)n) && !strchr("wWsSbB", n)) {
                /* GNU grep 的 BRE 里 `\t` 就是字面 t（不是制表符） */
                sb_addc(&b, n);
            } else {
                sb_addc(&b, '\\');
                sb_addc(&b, n);
            }
            s++;
            continue;
        }
        if (strchr("()|+?{}", *s)) sb_addc(&b, '\\');
        sb_addc(&b, *s);
    }
    return sb_steal(&b);
}

static char *regex_escape(const char *s) {
    strbuf b;
    sb_init(&b);
    for (const char *p = s; *p; p++) {
        if (strchr(".[]()*+?{}|^$\\", *p)) sb_addc(&b, '\\');
        sb_addc(&b, *p);
    }
    return sb_steal(&b);
}

static int word_boundary_ok(const char *line, size_t len, re_match *m) {
    int before_ok = (m->start == 0) || !(isalnum((unsigned char)line[m->start - 1]) ||
                                         line[m->start - 1] == '_');
    int after_ok = (m->end >= (int)len) ||
                   !(isalnum((unsigned char)line[m->end]) || line[m->end] == '_');
    return before_ok && after_ok;
}

static int grep_find(regex *re, const char *line, size_t len, int word, int line_regex,
                     re_match *out) {
    re_match m;
    if (!re) { /* empty pattern: every line matches */
        (void)line;
        (void)len;
        (void)word;
        (void)line_regex;
        out->start = 0;
        out->end = 0;
        return 1;
    }
    if (line_regex) {
        if (!re_search(re, line, len, 0, &m, 1)) return 0;
        if (m.start != 0 || m.end != (int)len) return 0;
        *out = m;
        return 1;
    }
    if (!word) {
        if (!re_search(re, line, len, 0, &m, 1)) return 0;
        *out = m;
        return 1;
    }
    size_t from = 0;
    while (from <= len && re_search(re, line, len, from, &m, 1)) {
        if (word_boundary_ok(line, len, &m)) {
            *out = m;
            return 1;
        }
        from = (size_t)m.start + 1;
    }
    return 0;
}

static int grep_stream(regex *re, const char *data, size_t len, const char *label, grepopts *o) {
    strvec lines;
    sv_init(&lines);
    char *copy = xstrndup(data, len);
    split_lines(copy, len, &lines);
    char *hit = (char *)xcalloc(lines.count ? lines.count : 1, 1);
    int found = 0;
    for (size_t i = 0; i < lines.count; i++) {
        const char *line = lines.items[i];
        size_t llen = strlen(line);
        re_match m;
        int h = grep_find(re, line, llen, o->word, o->line_regex, &m);
        if (o->invert) h = !h;
        hit[i] = (char)(h != 0);
        if (h) {
            found++;
            if (o->max > 0 && found >= o->max) break; /* -m：达到上限即停止读取 */
        }
    }

    int context = (o->before > 0 || o->after > 0) && !o->count && !o->quiet && !o->files_with &&
                  !o->files_without && !o->only;
    if (context) {
        char *show = (char *)xcalloc(lines.count ? lines.count : 1, 1);
        for (size_t i = 0; i < lines.count; i++) {
            if (!hit[i]) continue;
            size_t lo = ((long)i - o->before < 0) ? 0 : (size_t)((long)i - o->before);
            size_t hi = i + (size_t)o->after;
            if (hi >= lines.count) hi = lines.count - 1;
            for (size_t k = lo; k <= hi; k++) show[k] = 1;
        }
        long prev = -2;
        for (size_t i = 0; i < lines.count; i++) {
            if (!show[i]) continue;
            if (prev >= 0 && (long)i > prev + 1) out("--\n");
            prev = (long)i;
            char sep = hit[i] ? ':' : '-'; /* GNU 用 ':' 标命中行、'-' 标上下文行 */
            if (label) outf("%s%c", label, sep);
            if (o->line_no) outf("%d%c", (int)i + 1, sep);
            out(lines.items[i]);
            out("\n");
        }
        xfree(show);
    } else {
        for (size_t i = 0; i < lines.count; i++) {
            if (!hit[i]) continue;
            const char *line = lines.items[i];
            size_t llen = strlen(line);
            if (o->quiet) break;
            if (o->files_with || o->files_without) continue;
            if (o->count) continue;
            if (o->only) {
                size_t from = 0;
                re_match m;
                while (from <= llen && re_search(re, line, llen, from, &m, 1)) {
                    if (o->word && !word_boundary_ok(line, llen, &m)) {
                        from = (size_t)m.start + 1;
                        continue;
                    }
                    if (m.end <= m.start) { /* 空匹配不产出空行，与 GNU 一致 */
                        from = (size_t)m.start + 1;
                        continue;
                    }
                    if (label) outf("%s:", label);
                    if (o->line_no) outf("%d:", (int)i + 1);
                    io_write(ws_io, 0, line + m.start, (size_t)(m.end - m.start));
                    out("\n");
                    from = (size_t)m.end;
                }
                continue;
            }
            if (label) outf("%s:", label);
            if (o->line_no) outf("%d:", (int)i + 1);
            out(line);
            out("\n");
        }
    }
    if (o->count && !o->quiet) {
        if (label) outf("%s:", label);
        outf("%d\n", found);
    }
    xfree(hit);
    sv_free(&lines);
    xfree(copy);
    return found;
}

static int grep_path(regex *re, const char *path, grepopts *o, int show_names, int explicit_arg,
                     int depth) {
    if (depth > 64) return 0; /* -R 跟随链接时的兜底，防 junction 自环 */
    wchar_t *wpath = path_to_win(path);
    DWORD attrs = wpath ? GetFileAttributesW(wpath) : INVALID_FILE_ATTRIBUTES;
    xfree(wpath);
    if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) &&
        (attrs & FILE_ATTRIBUTE_REPARSE_POINT) && !explicit_arg && !o->follow)
        return 0; /* 递归中遇到目录链接：grep -r 不跟随，grep -R 才跟随 */
    if (ws_is_dir(path)) {
        int total = 0;
        diriter it;
        if (dir_open(&it, path) == 0) {
            direntry e;
            while (dir_next(&it, &e) > 0) {
                if (strcmp(e.name, ".") == 0 || strcmp(e.name, "..") == 0) {
                    xfree(e.name);
                    continue;
                }
                char *sub = path_join(path, e.name);
                /* GNU grep -r 不跟随递归中遇到的符号链接（无论文件还是目录），
                   只有 -R 才跟随；以前文件链接被当成普通文件读，内容重复出现。
                   命令行上显式给出的链接仍然按 explicit_arg 处理。 */
                if (!o->follow && e.is_link) {
                    xfree(sub);
                    xfree(e.name);
                    continue;
                }
                /* 目录链接只允许 -R；即使 -R 也用深度上限兜底，避免 junction 环。 */
                if (!(e.is_dir && e.is_link && !o->follow))
                    total += grep_path(re, sub, o, 1, 0, depth + 1);
                xfree(sub);
                xfree(e.name);
            }
            dir_close(&it);
        }
        return total;
    }
    HANDLE h;
    if (fs_open_read(path, &h) < 0) {
        if (!o->silent) errf("grep: %s: %s\n", path, ws_strerror());
        o->err = 1;
        return 0;
    }
    strbuf sb;
    sb_init(&sb);
    fs_read_all(h, &sb);
    if (h != ws_io->in) fs_close(h);
    int matches = grep_stream(re, sb.data ? sb.data : "", sb.len, show_names ? path : NULL, o);
    sb_free(&sb);
    if (o->files_with && matches) {
        out(path);
        out("\n");
    }
    if (o->files_without && !matches) {
        out(path);
        out("\n");
    }
    return matches;
}

/* grep — 按模式筛选行。
 * 用法：grep [-ivclnoq] [-E] 模式 [文件...]
 * 要点：支持 BRE/ERE、递归与 -r 跳过重解析点。
 */
int applet_grep(int argc, char **argv) {
    grepopts o;
    memset(&o, 0, sizeof(o));
    const char *pattern = NULL;
    strvec pats;
    sv_init(&pats);
    int i = 1;
    for (; i < argc; i++) {
        if (argv[i][0] != '-' || !argv[i][1]) break;
        if (strcmp(argv[i], "--") == 0) {
            i++;
            break;
        }
        if (argv[i][0] == '-' && isdigit((unsigned char)argv[i][1])) {
            int n = atoi(argv[i] + 1); /* -NUM = -C NUM */
            o.before = o.after = n;
            continue;
        }
        if (strcmp(argv[i], "-e") == 0 && i + 1 < argc) {
            sv_push(&pats, argv[++i]);
            continue;
        }
        if (strcmp(argv[i], "-f") == 0 && i + 1 < argc) {
            const char *pf = argv[++i];
            HANDLE ph;
            if (fs_open_read(pf, &ph) < 0) {
                errf("grep: %s: %s\n", pf, ws_strerror());
                sv_free(&pats);
                return 2;
            }
            strbuf pb;
            sb_init(&pb);
            fs_read_all(ph, &pb);
            if (ph != ws_io->in) fs_close(ph);
            strvec fl;
            sv_init(&fl);
            split_lines(pb.data ? pb.data : "", pb.len, &fl);
            for (size_t k = 0; k < fl.count; k++) sv_push(&pats, fl.items[k]);
            sv_free(&fl);
            sb_free(&pb);
            continue;
        }
        if (argv[i][1] == 'm' && (argv[i][2] || i + 1 < argc)) {
            const char *v = argv[i][2] ? argv[i] + 2 : argv[++i];
            o.max = atoi(v);
            continue;
        }
        if ((argv[i][1] == 'A' || argv[i][1] == 'B' || argv[i][1] == 'C') &&
            (argv[i][2] || i + 1 < argc)) {
            char which = argv[i][1];
            const char *v = argv[i][2] ? argv[i] + 2 : argv[++i];
            int n = atoi(v);
            if (which == 'A' || which == 'C') o.after = n;
            if (which == 'B' || which == 'C') o.before = n;
            continue;
        }
        for (const char *p = argv[i] + 1; *p; p++) {
            switch (*p) {
            case 'i': o.ignore_case = 1; break;
            case 'v': o.invert = 1; break;
            case 'c': o.count = 1; break;
            case 'n': o.line_no = 1; break;
            case 'l': o.files_with = 1; break;
            case 'L': o.files_without = 1; break;
            case 'r': o.recursive = 1; break;
            case 'R': o.recursive = 1; o.follow = 1; break;
            case 'E': o.extended = 1; break;
            case 'F': o.fixed = 1; break;
            case 'G': o.extended = 0; break;
            case 'q': o.quiet = 1; break;
            case 'w': o.word = 1; break;
            case 'x': o.line_regex = 1; break;
            case 'o': o.only = 1; break;
            case 'h': o.no_name = 1; break;
            case 'H': o.with_name = 1; break;
            case 's': o.silent = 1; break;
            default:
                errf("grep: invalid option -- '%c'\n", *p);
                return 2;
            }
        }
    }
    if (pats.count == 0) {
        if (i >= argc) {
            errf("grep: missing pattern\n");
            return 2;
        }
        sv_push(&pats, argv[i++]);
    }
    /* 多个 -e/-f 合成一条或串 `(p1)|(p2)`，先各自转成 ERE 再拼，
       这样 BRE 里的 | 仍然是字面量，语义与 GNU 一致 */
    strbuf combined;
    sb_init(&combined);
    int empty_pat = 0;
    for (size_t k = 0; k < pats.count; k++) {
        const char *one = pats.items[k];
        char *conv = NULL;
        if (o.fixed) {
            conv = regex_escape(one);
        } else if (!o.extended) {
            conv = bre_to_ere(one);
        }
        const char *use = conv ? conv : one;
        if (use[0] == 0) empty_pat = 1;
        if (k) sb_addc(&combined, '|');
        sb_addc(&combined, '(');
        sb_adds(&combined, use);
        sb_addc(&combined, ')');
        xfree(conv);
    }
    sv_free(&pats);
    pattern = sb_cstr(&combined);
    regex *re = re_compile(pattern, 1, o.ignore_case);
    if (!re && !empty_pat) {
        errf("grep: invalid regular expression\n");
        sb_free(&combined);
        return 2;
    }
    int total = 0;
    if (i >= argc) {
        strbuf sb;
        sb_init(&sb);
        read_stdin_all(&sb);
        total = grep_stream(re, sb.data ? sb.data : "", sb.len, NULL, &o);
        sb_free(&sb);
    } else {
        int show_names = ((argc - i) > 1 || o.with_name) && !o.no_name;
        for (; i < argc; i++) total += grep_path(re, argv[i], &o, show_names, 1, 0);
    }
    re_free(re);
    sb_free(&combined);
    if (o.quiet && total > 0) return 0;
    if (o.err) return 2;
    return total > 0 ? 0 : 1;
}

/* ------------------------------------------------------------------- sed */

typedef enum { SED_S, SED_D, SED_P, SED_Q, SED_EQ, SED_NOP, SED_A, SED_I, SED_C, SED_Y, SED_BOPEN, SED_BCLOSE } sedkind;

typedef struct {
    int a1_type, a2_type;
    long a1_num, a2_num;
    char *a1_re, *a2_re;
    regex *a1_re_c, *a2_re_c; /* addresses compiled once, not per input line */
    int negate;
    sedkind kind;
    char *pat;
    char *rep;
    int global, print_flag, icase, nth;
    int range_on; /* per-command range state, not global */
    regex *re;
    char *text;             /* a / i / c 的文本 */
    unsigned char *ymap;    /* y/// 的 256 字节映射 */
} sedcmd;

static void sed_cmd_clear(sedcmd *c) {
    if (c->a1_re) xfree(c->a1_re);
    if (c->a2_re) xfree(c->a2_re);
    if (c->pat) xfree(c->pat);
    if (c->rep) xfree(c->rep);
    if (c->re) re_free(c->re);
    if (c->a1_re_c) re_free(c->a1_re_c);
    if (c->a2_re_c) re_free(c->a2_re_c);
    if (c->text) xfree(c->text);
    if (c->ymap) xfree(c->ymap);
    memset(c, 0, sizeof(*c));
}

static void sed_free(sedcmd *cmds, int n) {
    for (int i = 0; i < n; i++) sed_cmd_clear(&cmds[i]);
    if (cmds) xfree(cmds);
}

static int sed_delim_end(const char *s, char delim, size_t *end) {
    for (size_t i = 0; s[i]; i++) {
        if (s[i] == '\\' && s[i + 1]) {
            i++;
            continue;
        }
        if (s[i] == delim) {
            *end = i;
            return 0;
        }
    }
    return -1;
}

/* GNU sed：空的正则（`s//x/`、`//p`）表示"复用上一个正则" */
static char *sed_last_regex(char **last, const char *pat) {
    if (!*pat) {
        if (!*last) return NULL;
        return xstrdup(*last);
    }
    xfree(*last);
    *last = xstrdup(pat);
    return xstrdup(pat);
}

static int sed_parse_script(const char *script, int ere, sedcmd **out, int *count) {
    sedcmd *cmds = NULL;
    char *last_pat = NULL;
    int n = 0, cap = 0;
    const char *p = script;

    int no_prev = 0;
    sedcmd c; /* kept at function scope so `fail:` can release the command
                 that was being parsed when the error hit */
    while (*p) {
        while (*p == ';' || *p == '\n' || *p == ' ' || *p == '\t') p++;
        if (!*p) break;
        memset(&c, 0, sizeof(c));
        c.kind = SED_NOP;
        if (isdigit((unsigned char)*p)) {
            c.a1_type = 1;
            c.a1_num = atol(p);
            while (isdigit((unsigned char)*p)) p++;
        } else if (*p == '$') {
            c.a1_type = 3;
            p++;
        } else if (*p == '/') {
            p++;
            size_t end;
            if (sed_delim_end(p, '/', &end) < 0) goto fail;
            c.a1_type = 2;
            char *tmp = xstrndup(p, end);
            c.a1_re = sed_last_regex(&last_pat, tmp);
            xfree(tmp);
            p += end + 1;
            if (!c.a1_re) { no_prev = 1; goto fail; }
        }
        if (c.a1_type && *p == ',') {
            p++;
            if (isdigit((unsigned char)*p)) {
                c.a2_type = 1;
                c.a2_num = atol(p);
                while (isdigit((unsigned char)*p)) p++;
            } else if (*p == '$') {
                c.a2_type = 3;
                p++;
            } else if (*p == '/') {
                p++;
                size_t end;
                if (sed_delim_end(p, '/', &end) < 0) goto fail;
                c.a2_type = 2;
                char *tmp2 = xstrndup(p, end);
                c.a2_re = sed_last_regex(&last_pat, tmp2);
                xfree(tmp2);
                p += end + 1;
                if (!c.a2_re) { no_prev = 1; goto fail; }
            }
        }
        while (*p == ' ' || *p == '\t') p++;
        if (*p == '!') {
            c.negate = 1;
            p++;
        }
        while (*p == ' ' || *p == '\t') p++;
        char cmd = *p++;
        /* `{ }` 编译成一对 BOPEN/BCLOSE 指令：块地址只在进入时求值一次，
           块内命令不再各自继承地址（GNU 语义，继承会让 `p` 二次判定失配） */
        if (cmd == '{') {
            c.kind = SED_BOPEN;
        } else if (cmd == '}') {
            c.kind = SED_BCLOSE;
        }
        if (c.kind != SED_BOPEN && c.kind != SED_BCLOSE) switch (cmd) {
        case 's': {
            char delim = *p++;
            size_t end, rend;
            if (sed_delim_end(p, delim, &end) < 0) goto fail;
            char *ptmp = xstrndup(p, end);
            c.pat = sed_last_regex(&last_pat, ptmp);
            xfree(ptmp);
            p += end + 1;
            if (!c.pat) { no_prev = 1; goto fail; }
            if (sed_delim_end(p, delim, &rend) < 0) goto fail;
            c.rep = xstrndup(p, rend);
            p += rend + 1;
            c.kind = SED_S;
            while (*p && *p != ';' && *p != '\n') {
                if (*p == 'g') c.global = 1;
                else if (*p == 'p') c.print_flag = 1;
                else if (*p == 'i' || *p == 'I') c.icase = 1;
                else if (isdigit((unsigned char)*p)) c.nth = atoi(p);
                p++;
            }
            {
                /* GNU sed 把 \t \n \r \f \v 当字面控制字符，BRE 翻译前先落成真实字节 */
                char *lit = sed_unescape(c.pat);
                char *re_src = ere ? xstrdup(lit) : bre_to_ere(lit);
                c.re = re_compile(re_src, 1, c.icase);
                xfree(re_src);
                xfree(lit);
            }
            if (!c.re) goto fail;
            break;
        }
        case 'd': c.kind = SED_D; break;
        case 'p': c.kind = SED_P; break;
        case 'q': c.kind = SED_Q; break;
        case '=': c.kind = SED_EQ; break;
        case 'a':
        case 'i':
        case 'c': {
            c.kind = (cmd == 'a') ? SED_A : (cmd == 'i') ? SED_I : SED_C;
            if (*p == '\\') p++; /* POSIX 的 a\ / i\ 写法 */
            if (*p == ' ' || *p == '\t') p++;
            const char *start = p;
            while (*p && *p != '\n' && *p != ';') p++;
            strbuf t;
            sb_init(&t);
            for (const char *q = start; q < p; q++) {
                if (*q == '\\' && q[1]) {
                    q++;
                    if (*q == 't') sb_addc(&t, '\t');
                    else if (*q == 'n') sb_addc(&t, '\n');
                    else sb_addc(&t, *q);
                } else {
                    sb_addc(&t, *q);
                }
            }
            c.text = xstrdup(sb_cstr(&t));
            sb_free(&t);
            break;
        }
        case 'y': {
            char delim = *p++;
            size_t e1, e2;
            if (sed_delim_end(p, delim, &e1) < 0) goto fail;
            char *from = xstrndup(p, e1);
            p += e1 + 1;
            if (sed_delim_end(p, delim, &e2) < 0) {
                xfree(from);
                goto fail;
            }
            char *to = xstrndup(p, e2);
            p += e2 + 1;
            if (strlen(from) != strlen(to)) {
                xfree(from);
                xfree(to);
                goto fail;
            }
            c.kind = SED_Y;
            c.ymap = (unsigned char *)xmalloc(256);
            for (int k = 0; k < 256; k++) c.ymap[k] = (unsigned char)k;
            for (size_t k = 0; from[k]; k++) c.ymap[(unsigned char)from[k]] = (unsigned char)to[k];
            xfree(from);
            xfree(to);
            break;
        }
        case 0: goto done;
        default:
            while (*p && *p != ';' && *p != '\n') p++;
            sed_cmd_clear(&c);
            continue;
        }
        if (c.a1_type == 2 && c.a1_re && !c.a1_re_c) {
            char *src = ere ? xstrdup(c.a1_re) : bre_to_ere(c.a1_re);
            c.a1_re_c = re_compile(src, 1, 0);
            xfree(src);
            if (!c.a1_re_c) goto fail;
        }
        if (c.a2_type == 2 && c.a2_re && !c.a2_re_c) {
            char *src = ere ? xstrdup(c.a2_re) : bre_to_ere(c.a2_re);
            c.a2_re_c = re_compile(src, 1, 0);
            xfree(src);
            if (!c.a2_re_c) goto fail;
        }
        if (n == cap) {
            cap = cap ? cap * 2 : 16;
            cmds = (sedcmd *)xrealloc(cmds, (size_t)cap * sizeof(sedcmd));
        }
        cmds[n++] = c;
        memset(&c, 0, sizeof(c)); /* ownership moved into cmds */
    }
done:
    xfree(last_pat);
    *out = cmds;
    *count = n;
    return 0;
fail:
    xfree(last_pat);
    sed_cmd_clear(&c);
    sed_free(cmds, n);
    return no_prev ? -2 : -1;
}

static int sed_addr_one(int type, regex *re, long num, const char *line, long lineno, long lastline) {
    if (type == 0) return 0;
    if (type == 1) return lineno == num;
    if (type == 3) return lineno == lastline;
    if (type == 2) return re ? re_search(re, line, strlen(line), 0, NULL, 0) : 0;
    return 0;
}

static void expand_replacement(strbuf *outb, const char *rep, const char *line, re_match *m,
                               int ngroups) {
    for (const char *p = rep; *p; p++) {
        if (*p == '\\' && p[1]) {
            p++;
            if (*p >= '0' && *p <= '9') {
                int g = *p - '0';
                if (g <= ngroups) {
                    int s = m[g].start, e = m[g].end;
                    if (s >= 0 && e >= s) sb_add(outb, line + s, (size_t)(e - s));
                }
            } else if (*p == 'n') sb_addc(outb, '\n');
            else if (*p == 't') sb_addc(outb, '\t');
            else sb_addc(outb, *p);
        } else if (*p == '&') {
            sb_add(outb, line + m[0].start, (size_t)(m[0].end - m[0].start));
        } else {
            sb_addc(outb, *p);
        }
    }
}

static int sed_substitute(sedcmd *c, const char *line, size_t len, strbuf *outb) {
    int ngroups = re_group_count(c->re);
    size_t pos = 0;
    int changed = 0, count = 0;
    re_match m[10];
    while (pos <= len && re_search(c->re, line, len, pos, m, 10)) {
        if (m[0].end < m[0].start) break;
        count++;
        int do_it = (c->nth > 0) ? (count == c->nth) : 1;
        sb_add(outb, line + pos, (size_t)(m[0].start - (int)pos));
        if (do_it) {
            expand_replacement(outb, c->rep, line, m, ngroups);
            changed = 1;
        } else {
            sb_add(outb, line + m[0].start, (size_t)(m[0].end - m[0].start));
        }
        if (c->nth > 0 && count >= c->nth) {
            sb_add(outb, line + m[0].end, len - (size_t)m[0].end);
            return changed;
        }
        if (m[0].end == (int)pos) {
            if (pos < len) sb_addc(outb, line[pos]);
            pos++;
            continue;
        }
        pos = (size_t)m[0].end;
        /* 无 g 时只替换第一处；带数字后缀时要继续扫到第 N 处 */
        if (!c->global && !(c->nth > 0 && count < c->nth)) break;
    }
    if (pos <= len) sb_add(outb, line + pos, len - pos);
    return changed;
}

/* 地址选择（含范围状态与 ! 取反）；块内命令不再重复判定块地址 */
static int sed_selected(sedcmd *c, const char *cur, long lineno, long total) {
    int selected = 0;
    if (c->a1_type == 0) {
        selected = 1;
    } else if (c->a2_type != 0) {
        if (!c->range_on) {
            if (sed_addr_one(c->a1_type, c->a1_re_c, c->a1_num, cur, lineno, total)) {
                selected = 1;
                c->range_on = 1;
            }
        } else {
            selected = 1;
            if (sed_addr_one(c->a2_type, c->a2_re_c, c->a2_num, cur, lineno, total)) c->range_on = 0;
        }
    } else {
        selected = sed_addr_one(c->a1_type, c->a1_re_c, c->a1_num, cur, lineno, total);
    }
    if (c->negate) selected = !selected;
    return selected;
}

static int sed_run(sedcmd *cmds, int ncmds, const char *data, size_t len, int quiet, int *quit) {
    strvec lines;
    sv_init(&lines);
    char *copy = xstrndup(data, len);
    split_lines(copy, len, &lines);
    long total = (long)lines.count;
    for (int k = 0; k < ncmds; k++) cmds[k].range_on = 0;
    for (int idx = 0; idx < (int)lines.count; idx++) {
        const char *line = lines.items[idx];
        strbuf cur;
        sb_init(&cur);
        sb_adds(&cur, line);
        int deleted = 0;
        const char *pending_after = NULL;
        int bstack[16];
        int bsp = 0;
        for (int k = 0; k < ncmds; k++) {
            sedcmd *c = &cmds[k];
            int active = 1;
            for (int b = 0; b < bsp; b++)
                if (!bstack[b]) active = 0;
            if (c->kind == SED_BCLOSE) {
                if (bsp > 0) bsp--;
                continue;
            }
            if (c->kind == SED_BOPEN) {
                if (bsp < 16) bstack[bsp++] = active ? sed_selected(c, sb_cstr(&cur), idx + 1, total) : 0;
                continue;
            }
            if (!active) continue;
            if (!sed_selected(c, sb_cstr(&cur), idx + 1, total)) continue;
            if (c->kind == SED_S) {
                strbuf nb;
                sb_init(&nb);
                if (sed_substitute(c, sb_cstr(&cur), cur.len, &nb)) {
                    sb_free(&cur);
                    cur = nb;
                    if (c->print_flag) {
                        io_write(ws_io, 0, cur.data, cur.len);
                        out("\n");
                    }
                } else {
                    sb_free(&nb);
                }
            } else if (c->kind == SED_D) {
                deleted = 1;
            } else if (c->kind == SED_P) {
                io_write(ws_io, 0, cur.data, cur.len);
                out("\n");
            } else if (c->kind == SED_EQ) {
                outf("%d\n", idx + 1);
            } else if (c->kind == SED_Q) {
                *quit = 1;
            } else if (c->kind == SED_Y) {
                if (c->ymap)
                    for (size_t b = 0; b < cur.len; b++)
                        cur.data[b] = (char)c->ymap[(unsigned char)cur.data[b]];
            } else if (c->kind == SED_I) {
                out(c->text ? c->text : "");
                out("\n");
            } else if (c->kind == SED_A) {
                pending_after = c->text; /* 自动输出之后才落到下一行 */
            } else if (c->kind == SED_C) {
                deleted = 1;
                /* 范围地址上的 c 只在整段范围结束时输出一次文本 */
                int mid_range = (c->a2_type != 0 && c->range_on);
                if (!mid_range) {
                    out(c->text ? c->text : "");
                    out("\n");
                }
            }
            if (deleted || *quit) break;
        }
        if (!quiet && !deleted) {
            io_write(ws_io, 0, cur.data, cur.len);
            out("\n");
        }
        if (pending_after) {
            out(pending_after);
            out("\n");
        }
        sb_free(&cur);
        if (*quit) break;
    }
    sv_free(&lines);
    xfree(copy);
    return 0;
}

/* sed — 流编辑器。
 * 用法：sed [-n] [-e 脚本] [文件...]
 * 要点：支持 s///、地址、d/p 与 -i 就地编辑。
 */
int applet_sed(int argc, char **argv) {
    strbuf script;
    sb_init(&script);
    int quiet = 0, inplace = 0, ere = 0;
    const char *backup = NULL; /* -i.bak 的后缀：改写前先留一份备份 */
    int i = 1;
    for (; i < argc; i++) {
        const char *a = argv[i];
        if (a[0] != '-' || !a[1]) break;
        if (strcmp(a, "--") == 0) {
            i++;
            break;
        }
        if (strcmp(a, "-n") == 0) {
            quiet = 1;
            continue;
        }
        if (strcmp(a, "-E") == 0 || strcmp(a, "-r") == 0) {
            ere = 1;
            continue;
        }
        if (strcmp(a, "-i") == 0 || strncmp(a, "-i", 2) == 0) {
            inplace = 1;
            if (a[2]) backup = a + 2; /* -i.bak / -i.bak/ 之类 */
            continue;
        }
        if (strcmp(a, "-e") == 0 && i + 1 < argc) {
            if (script.len) sb_addc(&script, '\n');
            sb_adds(&script, argv[++i]);
            continue;
        }
        errf("sed: invalid option -- '%c'\n", a[1]);
        sb_free(&script);
        return 1;
    }
    if (script.len == 0) {
        if (i >= argc) {
            errf("sed: no script specified\n");
            sb_free(&script);
            return 1;
        }
        sb_adds(&script, argv[i++]);
    }
    sedcmd *cmds = NULL;
    int ncmds = 0;
    int prc = sed_parse_script(sb_cstr(&script), ere, &cmds, &ncmds);
    if (prc < 0) {
        if (prc == -2)
            errf("sed: -e expression #1, char 0: no previous regular expression\n");
        else
            errf("sed: invalid script\n");
        sb_free(&script);
        return 1;
    }
    sb_free(&script);
    int status = 0;
    if (i >= argc) {
        strbuf in;
        sb_init(&in);
        read_stdin_all(&in);
        int quit = 0;
        sed_run(cmds, ncmds, in.data ? in.data : "", in.len, quiet, &quit);
        sb_free(&in);
    } else if (!inplace) {
        /* 不加 -s/-i 时 GNU sed 把多个文件当一条连续的流：行号与 $ 都跨文件 */
        strbuf all;
        sb_init(&all);
        for (; i < argc; i++) {
            HANDLE h;
            if (fs_open_read(argv[i], &h) < 0) {
                errf("sed: can't read %s: %s\n", argv[i], ws_strerror());
                status = 2;
                continue;
            }
            if (fs_read_all(h, &all) < 0) {
                errf("sed: can't read %s: %s\n", argv[i], ws_strerror());
                status = 2;
            }
            if (h != ws_io->in) fs_close(h);
        }
        int quit = 0;
        sed_run(cmds, ncmds, all.data ? all.data : "", all.len, quiet, &quit);
        sb_free(&all);
    } else {
        for (; i < argc; i++) {
            HANDLE h;
            if (fs_open_read(argv[i], &h) < 0) {
                errf("sed: can't read %s: %s\n", argv[i], ws_strerror());
                status = 2;
                continue;
            }
            strbuf in;
            sb_init(&in);
            if (fs_read_all(h, &in) < 0) {
                errf("sed: can't read %s: %s\n", argv[i], ws_strerror());
                if (h != ws_io->in) fs_close(h);
                sb_free(&in);
                status = 2;
                continue;
            }
            if (h != ws_io->in) fs_close(h);
            {
                wchar_t tmpdir[MAX_PATH + 1], tmpfile[MAX_PATH + 1];
                DWORD tn = GetTempPathW(MAX_PATH, tmpdir);
                if (tn && GetTempFileNameW(tmpdir, L"wse", 0, tmpfile)) {
                    HANDLE th = CreateFileW(tmpfile, GENERIC_READ | GENERIC_WRITE,
                                            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                            NULL, CREATE_ALWAYS,
                                            FILE_ATTRIBUTE_TEMPORARY, NULL);
                    if (th != INVALID_HANDLE_VALUE) {
                        ioset io;
                        io_bind(&io, ws_io->in, th, ws_io->errh);
                        ioset *saved = ws_io;
                        ws_io = &io;
                        int quit = 0;
                        sed_run(cmds, ncmds, in.data ? in.data : "", in.len, quiet, &quit);
                        io_flush(&io);
                        ws_io = saved;
                        io_free(&io);
                        if (SetFilePointer(th, 0, NULL, FILE_BEGIN) == INVALID_SET_FILE_POINTER) {
                            ws_seterr_from_win32(GetLastError());
                            errf("sed: can't rewind temporary file for %s: %s\n", argv[i],
                                 ws_strerror());
                            CloseHandle(th);
                            DeleteFileW(tmpfile);
                            status = 2;
                            sb_free(&in);
                            continue;
                        }
                        strbuf res;
                        sb_init(&res);
                        int read_ok = fs_read_all(th, &res) == 0;
                        CloseHandle(th);
                        DeleteFileW(tmpfile);
                        if (!read_ok) {
                            errf("sed: can't read temporary output for %s: %s\n", argv[i],
                                 ws_strerror());
                            sb_free(&res);
                            status = 2;
                            sb_free(&in);
                            continue;
                        }
                        if (backup) {
                            char *bk = (char *)xmalloc(strlen(argv[i]) + strlen(backup) + 2);
                            sprintf(bk, backup[0] == '.' ? "%s%s" : "%s.%s", argv[i], backup);
                            wchar_t *w1 = path_to_win(argv[i]), *w2 = path_to_win(bk);
                            int backup_ok = CopyFileW(w1, w2, FALSE) != 0;
                            if (!backup_ok) {
                                ws_seterr_from_win32(GetLastError());
                                errf("sed: cannot backup %s: %s\n", argv[i], ws_strerror());
                                status = 2;
                            }
                            xfree(w1);
                            xfree(w2);
                            xfree(bk);
                            if (!backup_ok) {
                                sb_free(&res);
                                sb_free(&in);
                                continue;
                            }
                        }
                        if (xwrite_str(argv[i], res.data ? res.data : "", res.len, 0) < 0) {
                            errf("sed: can't write %s: %s\n", argv[i], ws_strerror());
                            status = 2;
                        }
                        sb_free(&res);
                    } else {
                        DeleteFileW(tmpfile);
                        errf("sed: can't create temporary file for %s: %s\n", argv[i],
                             ws_strerror());
                        status = 2;
                    }
                } else {
                    errf("sed: can't create temporary file for %s: %s\n", argv[i],
                         ws_strerror());
                    status = 2;
                }
            }
            sb_free(&in);
        }
    }
    sed_free(cmds, ncmds);
    return status;
}
