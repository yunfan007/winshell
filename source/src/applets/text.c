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
    if (drop_lines == 0) return pos;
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
    int drop_lines_mode = 0, drop_bytes_mode = 0;
    int i = 1;
    for (; i < argc; i++) {
        if (argv[i][0] != '-' || !argv[i][1]) break;
        if (strcmp(argv[i], "-n") == 0 && i + 1 < argc) {
            const char *v = argv[++i];
            drop_lines_mode = v[0] == '-';
            nlines = atol(v);
            continue;
        }
        if (strncmp(argv[i], "-n", 2) == 0 && argv[i][2]) {
            const char *v = argv[i] + 2;
            drop_lines_mode = v[0] == '-';
            nlines = atol(v);
            continue;
        }
        if (strcmp(argv[i], "-c") == 0 && i + 1 < argc) {
            const char *v = argv[++i];
            drop_bytes_mode = v[0] == '-';
            nbytes = atol(v);
            bytes_set = 1;
            continue;
        }
        if (strncmp(argv[i], "-c", 2) == 0 && argv[i][2]) {
            const char *v = argv[i] + 2;
            drop_bytes_mode = v[0] == '-';
            nbytes = atol(v);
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
    long drop_lines = (drop_lines_mode && nlines < 0) ? -nlines : 0;
    long drop_bytes = (drop_bytes_mode && nbytes < 0) ? -nbytes : 0;
    int drop_any = (drop_lines_mode && nlines <= 0) || (drop_bytes_mode && bytes_set && nbytes <= 0);
    int status = 0;
    int nfiles = argc - i;
    do {
        const char *path = (i < argc) ? argv[i] : "-";
        /* /dev/zero 是无限零字节流：-c 有明确字节数时直接生成，避免把无穷流读进内存 */
        if (strcmp(path, "/dev/zero") == 0 && bytes_set && nbytes >= 0 && !drop_bytes) {
            if ((nfiles > 1 || verbose) && !quiet) outf("==> %s <==\n", path);
            char zeros[4096];
            memset(zeros, 0, sizeof zeros);
            long left = nbytes;
            while (left > 0) {
                long chunk = left > (long)sizeof zeros ? (long)sizeof zeros : left;
                io_write(ws_io, 0, zeros, (size_t)chunk);
                left -= chunk;
            }
            i++;
            if (i < argc && nfiles > 1 && !quiet) out("\n");
            continue;
        }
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
        if (drop_lines || drop_bytes || drop_any) {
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

/* 只保存最后 N 行的环形行缓冲：按块扫描输入，内存占用与输入总大小无关，
 * 只与 N 行（加上单行长度）有关。N 很大但文件行数较少时按实际行数增长。 */
typedef struct {
    strbuf *slots;
    size_t cap, count, head, limit;
} tail_lines;

static void tail_lines_free(tail_lines *t) {
    if (t->slots) {
        for (size_t i = 0; i < t->count; i++) sb_free(&t->slots[i]);
        xfree(t->slots);
    }
    memset(t, 0, sizeof(*t));
}

static void tail_lines_push(tail_lines *t, const char *data, size_t len) {
    if (t->limit == 0) return;
    if (t->count < t->limit) {
        if (t->count == t->cap) {
            size_t ncap = t->cap ? t->cap * 2 : 16;
            if (ncap > t->limit) ncap = t->limit;
            t->slots = (strbuf *)xrealloc(t->slots, ncap * sizeof(strbuf));
            memset(t->slots + t->cap, 0, (ncap - t->cap) * sizeof(strbuf));
            t->cap = ncap;
        }
        strbuf *s = &t->slots[t->count++];
        sb_init(s);
        sb_add(s, data, len);
    } else {
        strbuf *s = &t->slots[t->head];
        sb_reset(s);
        sb_add(s, data, len);
        t->head = (t->head + 1) % t->count;
    }
}

static void tail_lines_emit(tail_lines *t) {
    for (size_t i = 0; i < t->count; i++) {
        size_t idx = (t->count == t->limit) ? (t->head + i) % t->count : i;
        strbuf *s = &t->slots[idx];
        if (s->len) io_write(ws_io, 0, s->data, s->len);
    }
}

/* tail — 输出末尾行或末尾字节。
 * 用法：tail [-n N|-c N] [文件...]
 * 要点：-n +N / -c +N 从第 N 行/字节开始并边读边输出；-n N / -c N 只保留
 * 固定窗口，不再把整个输入读入内存；-f 在输出已有末尾后轮询文件增长。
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
        if ((nfiles > 1 || verbose) && !quiet) outf("==> %s <==\n", path);
        tail_lines tl;
        memset(&tl, 0, sizeof(tl));
        tl.limit = nlines > 0 ? (size_t)nlines : 0;
        strbuf partial;
        sb_init(&partial);
        strbuf win;
        sb_init(&win);
        size_t win_start = 0;
        /* tail -n +N：跳过前 N-1 行；N<=1（含 +0）直接从头输出。
           tail -c +N：跳过前 N-1 个字节；N<=1 直接从头输出。 */
        long lines_skip = (from_start && nlines > 1) ? nlines - 1 : 0;
        int line_started = (lines_skip == 0);
        unsigned long long byte_skip =
            (bytes_from_start && nbytes > 0) ? (unsigned long long)(nbytes - 1) : 0;
        int byte_started = (byte_skip == 0);
        int mode_bytes_start = bytes_from_start && nbytes >= 0;
        int mode_bytes_end = !bytes_from_start && nbytes >= 0;
        int mode_lines_start = !mode_bytes_start && !mode_bytes_end && from_start;
        int mode_lines_end = !mode_bytes_start && !mode_bytes_end && !from_start;
        unsigned long long total = 0;
        char buf[65536];
        for (;;) {
            size_t got = 0;
            int rc = fs_read_chunk(h, buf, sizeof(buf), &got);
            if (rc < 0) {
                status = 1;
                break;
            }
            if (rc == 0) break;
            total += got;
            if (mode_bytes_start) {
                size_t off = 0;
                if (!byte_started) {
                    if (byte_skip >= got) {
                        byte_skip -= got;
                        continue;
                    }
                    off = (size_t)byte_skip;
                    byte_skip = 0;
                    byte_started = 1;
                }
                if (off < got) io_write(ws_io, 0, buf + off, got - off);
            } else if (nbytes == 0) {
                /* tail -c 0：不输出内容，但仍把文件读完以确定 -f 的起始位置。 */
            } else if (mode_bytes_end) {
                sb_add(&win, buf, got);
                if (win.len - win_start > (size_t)nbytes) win_start = win.len - (size_t)nbytes;
                if (win_start >= 65536 && win_start * 2 >= win.len) {
                    size_t keep = win.len - win_start;
                    memmove(win.data, win.data + win_start, keep);
                    win.len = keep;
                    win.data[keep] = 0;
                    win_start = 0;
                }
            } else if (mode_lines_start) {
                if (!line_started) {
                    size_t off = 0;
                    while (off < got && lines_skip > 0) {
                        char *nl = (char *)memchr(buf + off, '\n', got - off);
                        if (!nl) {
                            off = got;
                            break;
                        }
                        lines_skip--;
                        off = (size_t)(nl - buf) + 1;
                    }
                    if (lines_skip == 0) {
                        line_started = 1;
                        if (off < got) io_write(ws_io, 0, buf + off, got - off);
                    }
                } else {
                    io_write(ws_io, 0, buf, got);
                }
            } else if (mode_lines_end && tl.limit > 0) {
                size_t pos = 0;
                while (pos < got) {
                    char *nl = (char *)memchr(buf + pos, '\n', got - pos);
                    if (!nl) {
                        sb_add(&partial, buf + pos, got - pos);
                        break;
                    }
                    size_t seg = (size_t)(nl - (buf + pos)) + 1;
                    if (partial.len) {
                        sb_add(&partial, buf + pos, seg);
                        tail_lines_push(&tl, partial.data, partial.len);
                        sb_reset(&partial);
                    } else {
                        tail_lines_push(&tl, buf + pos, seg);
                    }
                    pos += seg;
                }
            }
        }
        if (mode_lines_end) {
            if (partial.len) {
                tail_lines_push(&tl, partial.data, partial.len);
                sb_reset(&partial);
            }
            tail_lines_emit(&tl);
        } else if (mode_bytes_end) {
            if (nbytes > 0 && win.len > win_start)
                io_write(ws_io, 0, win.data + win_start, win.len - win_start);
        }
        sb_free(&partial);
        sb_free(&win);
        tail_lines_free(&tl);
        if (follow && h != ws_io->in) {
            io_flush(ws_io); /* 先把已有末尾推给调用方，否则管道/文件看不到头几行 */
            /* GNU tail -f：先输出已有末尾，再轮询文件增长。使用 Share 模式
               打开的文件在写入方追加时能看到新字节；文件被截断则从头再来。 */
            LARGE_INTEGER pos;
            pos.QuadPart = (LONGLONG)total;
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
        } else if (h != ws_io->in) {
            fs_close(h);
        }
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

/* GNU sizes the count columns from the sum of regular input sizes.  When an
   operand is `-` (or there are no operands) and stdin is a redirected regular
   file, its size participates too; a pipe/console has no known size and GNU
   falls back to a fixed 7-column width. */
static int wc_stdin_disk_size(unsigned long long *size) {
    HANDLE h = (ws_io && ws_io->in) ? ws_io->in : GetStdHandle(STD_INPUT_HANDLE);
    if (!h || h == INVALID_HANDLE_VALUE || GetFileType(h) != FILE_TYPE_DISK) return 0;
    BY_HANDLE_FILE_INFORMATION info;
    if (!GetFileInformationByHandle(h, &info)) return 0;
    *size = ((unsigned long long)info.nFileSizeHigh << 32) | info.nFileSizeLow;
    return 1;
}

static int wc_column_width(int nfiles, char **argv, int first) {
    unsigned long long sum = 0;
    int known = 0;
    if (nfiles == 0) {
        unsigned long long sz = 0;
        if (wc_stdin_disk_size(&sz)) return wc_digits(sz);
        return 7;
    }
    for (int k = 0; k < nfiles; k++) {
        const char *path = argv[first + k];
        if (strcmp(path, "-") == 0) {
            unsigned long long sz = 0;
            if (wc_stdin_disk_size(&sz)) {
                sum += sz;
                known = 1;
            }
            continue;
        }
        wchar_t *w = path_to_win(path);
        WIN32_FILE_ATTRIBUTE_DATA fad;
        if (GetFileAttributesExW(w, GetFileExInfoStandard, &fad) &&
            !(fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
            ULARGE_INTEGER u;
            u.LowPart = fad.nFileSizeLow;
            u.HighPart = fad.nFileSizeHigh;
            sum += u.QuadPart;
            known = 1;
        }
        xfree(w);
    }
    if (!known) return 7;
    return wc_digits(sum);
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
    int ncols = lines + words + bytes + chars;
    int nout = ncols + (maxlen ? 1 : 0);
    /* GNU wc pads only when more than one column is printed; a pipe/console
       stdin that has no stat size falls back to 7 columns inside the helper. */
    int width = (nout > 1) ? wc_column_width(nfiles, argv, i) : 0;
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
    int treat_binary; /* -a: 把二进制文件当文本处理 */
    int ignore_binary; /* -I: 跳过含 NUL 的二进制文件 */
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

/* text_reader 声明在 ws.h、实现在 helpers.c：grep/sed/awk 共用分块逐行读取。 */

static void grep_s_print(const char *label, long lineno, int line_no, char sep,
                         const char *text, size_t len) {
    if (label) outf("%s%c", label, sep);
    if (line_no) outf("%ld%c", lineno, sep);
    io_write(ws_io, 0, text, len);
    out("\n");
}

static void grep_s_only(regex *re, const char *line, size_t len, const char *label, long lineno,
                        const grepopts *o) {
    size_t from = 0;
    re_match m;
    while (from <= len && re_search(re, line, len, from, &m, 1)) {
        if (o->word && !word_boundary_ok(line, len, &m)) {
            from = (size_t)m.start + 1;
            continue;
        }
        if (m.end <= m.start) {
            from = (size_t)m.start + 1;
            continue;
        }
        if (label) outf("%s:", label);
        if (o->line_no) outf("%ld:", lineno);
        io_write(ws_io, 0, line + m.start, (size_t)(m.end - m.start));
        out("\n");
        from = (size_t)m.end;
    }
}

typedef struct {
    regex *re;
    grepopts *o;
    const char *label;
    int ctx;
    int found;
    long lineno;
    long last_printed; /* 上次显示的行号；-1 表示还没显示过 */
    int after_left;
    int stopped; /* -m 已到上限，只再读 -A 的尾随上下文 */
    char **before;
    size_t *before_len;
    long *before_no;
    int before_cap, before_head, before_cnt;
} grep_s_state;

static void grep_s_push_before(grep_s_state *g, const char *text, size_t len, long num) {
    if (!g->ctx || g->before_cap <= 0) return;
    int slot;
    if (g->before_cnt < g->before_cap) {
        slot = (g->before_head + g->before_cnt) % g->before_cap;
        g->before_cnt++;
    } else {
        slot = g->before_head;
        xfree(g->before[slot]);
        g->before_head = (g->before_head + 1) % g->before_cap;
    }
    g->before[slot] = xstrndup(text, len);
    g->before_len[slot] = len;
    g->before_no[slot] = num;
}

static void grep_s_context(grep_s_state *g, long num, const char *text, size_t len, char sep) {
    if (g->last_printed >= 0 && num > g->last_printed + 1) out("--\n");
    grep_s_print(g->label, num, g->o->line_no, sep, text, len);
    g->last_printed = num;
}

/* 逐行处理一个句柄，不把整段输入读入内存；遇到 -m/-q/-l 足够时立即停止读取，
 * 这样管道上游会收到断管而不是继续向无限流写入。-a 保留 NUL 字节，-I 在
 * 当前块看到 NUL 后停止并把该文件按 0 匹配处理（与 GNU 的分块判定一致）。 */
static int grep_handle_stream(HANDLE h, regex *re, const char *label, grepopts *o) {
    if (o->max == 0) return 0;
    grep_s_state g;
    memset(&g, 0, sizeof(g));
    g.re = re;
    g.o = o;
    g.label = label;
    g.last_printed = -1;
    g.ctx = (o->before > 0 || o->after > 0) && !o->count && !o->quiet && !o->files_with &&
            !o->files_without && !o->only;
    if (g.ctx && o->before > 0) {
        g.before_cap = o->before;
        g.before = (char **)xcalloc((size_t)g.before_cap, sizeof(char *));
        g.before_len = (size_t *)xcalloc((size_t)g.before_cap, sizeof(size_t));
        g.before_no = (long *)xcalloc((size_t)g.before_cap, sizeof(long));
    }
    text_reader r;
    text_reader_init(&r, h);
    strbuf line;
    sb_init(&line);
    int binary_skip = 0;
    for (;;) {
        int rr = text_reader_line(&r, &line, NULL);
        if (rr < 0) {
            if (label) errf("grep: %s: %s\n", label, ws_strerror());
            else errf("grep: %s\n", ws_strerror());
            o->err = 1;
            break;
        }
        if (rr == 0) break;
        if (o->ignore_binary && r.has_nul) {
            g.found = 0;
            binary_skip = 1;
            break;
        }
        g.lineno++;
        const char *text = sb_cstr(&line);
        /* -a 按字节长度匹配与输出，NUL 不再截断；普通文本模式保持原语义 */
        size_t llen = o->treat_binary ? line.len : strlen(text);
        if (g.stopped) {
            if (g.after_left > 0) {
                grep_s_context(&g, g.lineno, text, llen, '-');
                g.after_left--;
            }
            if (g.after_left <= 0) break;
            continue;
        }
        re_match m;
        int hline = grep_find(re, text, llen, o->word, o->line_regex, &m);
        if (o->invert) hline = !hline;
        int stop_now = 0;
        if (hline) {
            g.found++;
            if (g.ctx) {
                for (int k = 0; k < g.before_cnt; k++) {
                    int slot = (g.before_head + k) % g.before_cap;
                    long bn = g.before_no[slot];
                    if (bn <= g.last_printed) continue;
                    grep_s_context(&g, bn, g.before[slot], g.before_len[slot], '-');
                }
                grep_s_context(&g, g.lineno, text, llen, ':');
                g.after_left = o->after;
            } else if (!o->quiet && !o->count && !o->files_with && !o->files_without) {
                if (o->only) grep_s_only(re, text, llen, label, g.lineno, o);
                else grep_s_print(label, g.lineno, o->line_no, ':', text, llen);
            }
            if (o->quiet || o->files_with || o->files_without) stop_now = 1;
            if (o->max > 0 && g.found >= o->max) {
                if (g.ctx && o->after > 0) g.stopped = 1;
                else stop_now = 1;
            }
        } else if (g.ctx && g.after_left > 0) {
            grep_s_context(&g, g.lineno, text, llen, '-');
            g.after_left--;
        }
        if (g.ctx && !g.stopped) grep_s_push_before(&g, text, llen, g.lineno);
        if (stop_now) break;
    }
    for (int k = 0; k < g.before_cap; k++) xfree(g.before[k]);
    xfree(g.before);
    xfree(g.before_len);
    xfree(g.before_no);
    sb_free(&line);
    if (binary_skip) g.found = 0;
    if (o->count && !o->quiet) {
        if (label) outf("%s:", label);
        outf("%d\n", g.found);
    }
    return g.found;
}

static int grep_path(regex *re, const char *path, grepopts *o, int show_names, int explicit_arg,
                     int depth) {
    if (depth > 64) return 0; /* -R 跟随链接时的兜底，防 junction 自环 */
    /* Do not stat/GetFileAttributesW a process-substitution pipe path: a
       file-attribute query opens the named-pipe device and consumes the single
       listener instance before fs_open_read can connect. */
    if (!ws_is_named_pipe_path(path)) {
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
    }
    HANDLE h;
    if (fs_open_read(path, &h) < 0) {
        if (!o->silent) errf("grep: %s: %s\n", path, ws_strerror());
        o->err = 1;
        return 0;
    }
    int matches = grep_handle_stream(h, re, show_names ? path : NULL, o);
    if (h != ws_io->in) fs_close(h);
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
    o.max = -1; /* 未指定 -m：不限制 */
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
            if (o.max < 0) o.max = 0;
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
            case 'a': o.treat_binary = 1; o.ignore_binary = 0; break;
            case 'I': o.ignore_binary = 1; o.treat_binary = 0; break;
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
        total = grep_handle_stream(ws_io ? ws_io->in : GetStdHandle(STD_INPUT_HANDLE), re, NULL, &o);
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

typedef enum { SED_S, SED_D, SED_P, SED_Q, SED_EQ, SED_NOP, SED_A, SED_I, SED_C, SED_Y,
               SED_H, SED_HAPP, SED_G, SED_GAPP, SED_X, SED_NEXT, SED_BOPEN, SED_BCLOSE } sedkind;

typedef struct {
    int a1_type, a2_type;
    long a1_num, a2_num, a1_step;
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
            if (*p == '~') { /* 步进地址 first~step，如 2~2 匹配 2,4,6... */
                p++;
                c.a1_step = atol(p);
                while (isdigit((unsigned char)*p)) p++;
                if (c.a1_step <= 0) goto fail;
            }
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
        case 'h': c.kind = SED_H; break;
        case 'H': c.kind = SED_HAPP; break;
        case 'g': c.kind = SED_G; break;
        case 'G': c.kind = SED_GAPP; break;
        case 'x': c.kind = SED_X; break;
        case 'N': c.kind = SED_NEXT; break;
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
    int prev_nonempty_end = -1;
    re_match m[10];
    while (pos <= len && re_search(c->re, line, len, pos, m, 10)) {
        int ms = m[0].start, me = m[0].end;
        if (me < ms || (size_t)ms < pos) break;
        /* GNU sed：紧邻上一处非空匹配结尾的空匹配不算新匹配，直接跳过一个字符 */
        if (ms == prev_nonempty_end && me == ms) {
            if (pos < len) {
                sb_addc(outb, line[pos]);
                pos++;
                prev_nonempty_end = -1;
                continue;
            }
            break;
        }
        count++;
        int do_it = (c->nth > 0) ? (c->global ? count >= c->nth : count == c->nth) : 1;
        sb_add(outb, line + pos, (size_t)(ms - (int)pos));
        if (do_it) {
            expand_replacement(outb, c->rep, line, m, ngroups);
            changed = 1;
        } else {
            sb_add(outb, line + ms, (size_t)(me - ms));
        }
        int stop_after = (c->nth > 0) ? (!c->global && count >= c->nth) : !c->global;
        if (stop_after) {
            sb_add(outb, line + me, len - (size_t)me);
            return changed;
        }
        if (me == ms) {
            prev_nonempty_end = -1;
            if (pos < len) {
                sb_addc(outb, line[ms]);
                pos = (size_t)ms + 1;
            } else {
                pos = len + 1;
            }
        } else {
            pos = (size_t)me;
            prev_nonempty_end = me;
        }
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
    } else if (c->a1_type == 1 && c->a1_step > 0) {
        if (c->a1_num <= 0) selected = (lineno % c->a1_step) == 0;
        else selected = lineno >= c->a1_num && ((lineno - c->a1_num) % c->a1_step) == 0;
    } else {
        selected = sed_addr_one(c->a1_type, c->a1_re_c, c->a1_num, cur, lineno, total);
    }
    if (c->negate) selected = !selected;
    return selected;
}

/* 多文件输入源：按顺序惰性打开每个操作数，前一个文件读完后自动切到下一个。
 * 文件名只借用 argv 指针，不持有所有权；打开/读取失败按 GNU 约定报错并继续
 * 处理后续文件，最终状态码记为 2。npaths==0 表示读取标准输入。 */
typedef struct {
    char **paths;
    int npaths;
    int idx;
    HANDLE cur;
    int cur_owned;
    int used_stdin;
    const char *cur_name;
    int status;
} sed_src;

static void sed_src_init(sed_src *src, char **paths, int npaths) {
    memset(src, 0, sizeof(*src));
    src->paths = paths;
    src->npaths = npaths;
    src->cur = INVALID_HANDLE_VALUE;
}

static void sed_src_close_cur(sed_src *src) {
    if (src->cur != INVALID_HANDLE_VALUE && src->cur_owned) fs_close(src->cur);
    src->cur = INVALID_HANDLE_VALUE;
    src->cur_owned = 0;
    src->cur_name = NULL;
}

static HANDLE sed_src_next(sed_src *src) {
    sed_src_close_cur(src);
    if (src->npaths == 0) {
        if (src->used_stdin) return INVALID_HANDLE_VALUE;
        src->used_stdin = 1;
        src->cur_name = "-";
        src->cur = ws_io ? ws_io->in : GetStdHandle(STD_INPUT_HANDLE);
        src->cur_owned = 0;
        return src->cur;
    }
    while (src->idx < src->npaths) {
        const char *path = src->paths[src->idx++];
        HANDLE h = INVALID_HANDLE_VALUE;
        if (fs_open_read(path, &h) < 0) {
            errf("sed: can't read %s: %s\n", path, ws_strerror());
            src->status = 2;
            continue;
        }
        src->cur = h;
        src->cur_owned = 1;
        src->cur_name = path;
        return h;
    }
    return INVALID_HANDLE_VALUE;
}

/* 增量 sed：只预读一行，脚本里没有 `$` 时不做额外前瞻，保证交互/管道逐行
 * 输出；`q` 或 `N` 到末行后立即停止读取，上游写入端会收到断管。
 * 多文件按一条连续流处理：行号与 `$` 跨文件连续，但前一个文件缺末尾换行时
 * 在文件边界补一个记录分隔，避免把两个文件的行粘在一起（与 GNU 一致）。 */
typedef struct {
    sed_src *src;
    text_reader r;
    int reader_active;
    int pending_valid;
    int pending_had_nl;
    long pending_no;
    long next_no;
    strbuf pending;
} sed_stream;

static int sed_stream_raw_line(sed_stream *s, strbuf *line, int *had_nl) {
    for (;;) {
        if (!s->reader_active) {
            HANDLE h = sed_src_next(s->src);
            if (h == INVALID_HANDLE_VALUE) return 0;
            text_reader_init(&s->r, h);
            s->reader_active = 1;
        }
        int rc = text_reader_line(&s->r, line, had_nl);
        if (rc > 0) return 1;
        if (rc < 0) {
            errf("sed: can't read %s: %s\n",
                 s->src->cur_name ? s->src->cur_name : "-", ws_strerror());
            s->src->status = 2;
        }
        s->reader_active = 0;
        sed_src_close_cur(s->src);
        /* rc<0 或文件 EOF 都继续尝试下一个操作数 */
    }
}

static int sed_stream_fill(sed_stream *s) {
    if (s->pending_valid) return 1;
    sb_reset(&s->pending);
    int had = 0;
    int rc = sed_stream_raw_line(s, &s->pending, &had);
    if (rc <= 0) return rc;
    s->pending_valid = 1;
    s->pending_had_nl = had;
    s->pending_no = s->next_no++;
    return 1;
}

static int sed_stream_take(sed_stream *s, strbuf *line, int *had_nl, int *is_last, long *lineno,
                           int need_last) {
    *had_nl = 0;
    *is_last = 0;
    int rc = sed_stream_fill(s);
    if (rc <= 0) return rc;
    sb_reset(line);
    sb_add(line, s->pending.data ? s->pending.data : "", s->pending.len);
    int had = s->pending_had_nl;
    *lineno = s->pending_no;
    s->pending_valid = 0;
    if (need_last || !had) {
        rc = sed_stream_fill(s);
        if (rc < 0) return -1;
        int more = rc > 0;
        /* 本行所在文件无末尾换行但后面还有记录：按文件边界补一个换行，
           与整读路径在文件之间插入分隔换行的行为一致。 */
        if (more && !had) had = 1;
        if (need_last) *is_last = !more;
    }
    *had_nl = had;
    return 1;
}

/* sed 输出缓冲状态：与 GNU 一样，若刚输出的记录来自“末尾没有换行”的最后一行，
   暂不补换行；若后续还有任何输出（再次 p、追加文本等）先补一个换行再输出。
   这样 `printf z | sed -n p` 不再多出末尾换行，而 `p;p` / `aX` 仍对齐 GNU。 */
typedef struct {
    int pending_nl;
} sed_writer;

static void sed_w_line(sed_writer *w, const char *data, size_t len, int had_nl) {
    if (w->pending_nl) {
        out("\n");
        w->pending_nl = 0;
    }
    if (len) io_write(ws_io, 0, data, len);
    if (had_nl) out("\n");
    else w->pending_nl = 1;
}

static void sed_w_text(sed_writer *w, const char *text) {
    if (w->pending_nl) {
        out("\n");
        w->pending_nl = 0;
    }
    out(text ? text : "");
    out("\n");
}

static int sed_run_stream(sedcmd *cmds, int ncmds, sed_src *src, int quiet, int *quit) {
    int need_last = 0;
    for (int k = 0; k < ncmds; k++)
        if (cmds[k].a1_type == 3 || cmds[k].a2_type == 3) need_last = 1;
    for (int k = 0; k < ncmds; k++) cmds[k].range_on = 0;
    sed_stream st;
    memset(&st, 0, sizeof(st));
    st.src = src;
    st.next_no = 1;
    sb_init(&st.pending);
    strbuf hold;
    sb_init(&hold);
    strbuf cur_line, next_line;
    sb_init(&cur_line);
    sb_init(&next_line);
    int cur_nl = 0, cur_last = 0;
    long cur_no = 0;
    sed_writer outw;
    memset(&outw, 0, sizeof(outw));
    int have = sed_stream_take(&st, &cur_line, &cur_nl, &cur_last, &cur_no, need_last);
    while (have > 0) {
        strbuf cur;
        sb_init(&cur);
        sb_adds(&cur, sb_cstr(&cur_line));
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
                if (bsp < 16) {
                    long total = cur_last ? cur_no : -1;
                    bstack[bsp++] =
                        active ? sed_selected(c, sb_cstr(&cur), cur_no, total) : 0;
                }
                continue;
            }
            if (!active) continue;
            long total = cur_last ? cur_no : -1;
            if (!sed_selected(c, sb_cstr(&cur), cur_no, total)) continue;
            if (c->kind == SED_S) {
                strbuf nb;
                sb_init(&nb);
                if (sed_substitute(c, sb_cstr(&cur), cur.len, &nb)) {
                    sb_free(&cur);
                    cur = nb;
                    if (c->print_flag) {
                        sed_w_line(&outw, cur.data, cur.len, cur_nl);
                    }
                } else {
                    sb_free(&nb);
                }
            } else if (c->kind == SED_D) {
                deleted = 1;
            } else if (c->kind == SED_P) {
                sed_w_line(&outw, cur.data, cur.len, cur_nl);
            } else if (c->kind == SED_EQ) {
                if (outw.pending_nl) {
                    out("\n");
                    outw.pending_nl = 0;
                }
                outf("%ld\n", cur_no);
            } else if (c->kind == SED_Q) {
                *quit = 1;
            } else if (c->kind == SED_Y) {
                if (c->ymap)
                    for (size_t b = 0; b < cur.len; b++)
                        cur.data[b] = (char)c->ymap[(unsigned char)cur.data[b]];
            } else if (c->kind == SED_I) {
                sed_w_text(&outw, c->text);
            } else if (c->kind == SED_A) {
                pending_after = c->text;
            } else if (c->kind == SED_C) {
                deleted = 1;
                int mid_range = (c->a2_type != 0 && c->range_on);
                if (!mid_range) sed_w_text(&outw, c->text);
            } else if (c->kind == SED_H) {
                sb_free(&hold);
                sb_init(&hold);
                sb_add(&hold, cur.data ? cur.data : "", cur.len);
            } else if (c->kind == SED_HAPP) {
                sb_addc(&hold, '\n');
                sb_add(&hold, cur.data ? cur.data : "", cur.len);
            } else if (c->kind == SED_G) {
                sb_free(&cur);
                sb_init(&cur);
                sb_add(&cur, hold.data ? hold.data : "", hold.len);
            } else if (c->kind == SED_GAPP) {
                sb_addc(&cur, '\n');
                sb_add(&cur, hold.data ? hold.data : "", hold.len);
            } else if (c->kind == SED_X) {
                strbuf tmp = cur;
                cur = hold;
                hold = tmp;
            } else if (c->kind == SED_NEXT) {
                int next_nl = 0, next_last = 0;
                long next_no = 0;
                int nrc = sed_stream_take(&st, &next_line, &next_nl, &next_last, &next_no,
                                          need_last);
                if (nrc > 0) {
                    cur_no = next_no;
                    cur_nl = next_nl;
                    cur_last = next_last;
                    sb_addc(&cur, '\n');
                    sb_adds(&cur, sb_cstr(&next_line));
                } else {
                    *quit = 1; /* 没有下一行：N 结束脚本，按默认规则输出当前模式空间 */
                }
            }
            if (deleted || *quit) break;
        }
        if (!quiet && !deleted) sed_w_line(&outw, cur.data, cur.len, cur_nl);
        if (pending_after) sed_w_text(&outw, pending_after);
        sb_free(&cur);
        if (*quit) break;
        have = sed_stream_take(&st, &cur_line, &cur_nl, &cur_last, &cur_no, need_last);
    }
    if (st.reader_active) sed_src_close_cur(src);
    sb_free(&st.pending);
    sb_free(&cur_line);
    sb_free(&next_line);
    sb_free(&hold);
    return src->status;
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
        sed_src src;
        sed_src_init(&src, NULL, 0);
        int quit = 0;
        status = sed_run_stream(cmds, ncmds, &src, quiet, &quit);
    } else if (!inplace) {
        /* 不加 -s/-i 时 GNU sed 把多个文件当一条连续的流：行号与 $ 都跨文件；
           多文件流式读取由 sed_src 按需逐个打开，不再把全部内容拼进内存。 */
        sed_src src;
        sed_src_init(&src, argv + i, argc - i);
        int quit = 0;
        status = sed_run_stream(cmds, ncmds, &src, quiet, &quit);
    } else {
        for (; i < argc; i++) {
            wchar_t tmpdir[MAX_PATH + 1], tmpfile[MAX_PATH + 1];
            DWORD tn = GetTempPathW(MAX_PATH, tmpdir);
            if (!tn || !GetTempFileNameW(tmpdir, L"wse", 0, tmpfile)) {
                errf("sed: can't create temporary file for %s: %s\n", argv[i], ws_strerror());
                status = 2;
                continue;
            }
            HANDLE th = CreateFileW(tmpfile, GENERIC_READ | GENERIC_WRITE,
                                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                                    CREATE_ALWAYS, FILE_ATTRIBUTE_TEMPORARY, NULL);
            if (th == INVALID_HANDLE_VALUE) {
                DeleteFileW(tmpfile);
                errf("sed: can't create temporary file for %s: %s\n", argv[i], ws_strerror());
                status = 2;
                continue;
            }
            sed_src src;
            sed_src_init(&src, &argv[i], 1);
            ioset io;
            io_bind(&io, ws_io->in, th, ws_io->errh);
            ioset *saved = ws_io;
            ws_io = &io;
            int quit = 0;
            int run_status = sed_run_stream(cmds, ncmds, &src, quiet, &quit);
            io_flush(&io);
            ws_io = saved;
            io_free(&io);
            if (run_status != 0) {
                CloseHandle(th);
                DeleteFileW(tmpfile);
                status = 2;
                continue;
            }
            if (SetFilePointer(th, 0, NULL, FILE_BEGIN) == INVALID_SET_FILE_POINTER) {
                ws_seterr_from_win32(GetLastError());
                errf("sed: can't rewind temporary file for %s: %s\n", argv[i], ws_strerror());
                CloseHandle(th);
                DeleteFileW(tmpfile);
                status = 2;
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
                    CloseHandle(th);
                    DeleteFileW(tmpfile);
                    continue;
                }
            }
            HANDLE out = INVALID_HANDLE_VALUE;
            if (fs_open_write(argv[i], 0, &out) < 0) {
                errf("sed: can't write %s: %s\n", argv[i], ws_strerror());
                status = 2;
            } else {
                /* 直接把临时输出按块抄回目标文件，内存只占固定缓冲区。 */
                char cbuf[65536];
                for (;;) {
                    size_t got = 0;
                    int rc = fs_read_chunk(th, cbuf, sizeof(cbuf), &got);
                    if (rc < 0) {
                        errf("sed: can't read temporary output for %s: %s\n", argv[i],
                             ws_strerror());
                        status = 2;
                        break;
                    }
                    if (rc == 0) break;
                    if (got && fs_write_all(out, cbuf, got) < 0) {
                        errf("sed: can't write %s: %s\n", argv[i], ws_strerror());
                        status = 2;
                        break;
                    }
                }
                fs_close(out);
            }
            CloseHandle(th);
            DeleteFileW(tmpfile);
        }
    }
    sed_free(cmds, ncmds);
    return status;
}
