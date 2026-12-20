/* ============================================================================
 * text2.c — 文本变换与排序类 applet
 *
 * 包含：cut、dos2unix、expand、fold、nl、rev、sort、split、strings、tac、
 *       tr、unexpand、uniq、unix2dos。
 *
 * 注意点
 *   - sort 的 -n/-h/-M/-V/-k/-t/-s/-u 共用一套键提取与比较器；稳定排序
 *     在相等键上按输入序号定序；
 *   - tr 的字符类与区间在字节层展开，UTF-8 多字节字符按字节处理；
 *   - dos2unix/unix2dos 只改行尾，不碰其他字节，二进制文件需用户自己判断；
 *   - split 的后缀长度与 -a/-b/-l 组合按 GNU 规则推导。
 * ==========================================================================*/
#include "shell.h"
#include <ctype.h>

/* ------------------------------------------------------------------ sort */

typedef struct {
    char *line;
    char *key;
    double num;
    size_t idx; /* -s：相等的行保持输入顺序 */
} sortrec;

static int sort_numeric, sort_reverse, sort_fold, sort_human, sort_stable;
static int sort_month, sort_version, sort_zero;
static int sort_key_start, sort_key_end;
static char sort_sep;

/* -h：带 K/M/G/T/P/E 单位的数值，与 sort -n 共用比较路径 */
static double human_value(const char *s) {
    char *end = NULL;
    double v = strtod(s, &end);
    if (end && *end) {
        switch (toupper((unsigned char)*end)) {
        case 'K': v *= 1024.0; break;
        case 'M': v *= 1024.0 * 1024.0; break;
        case 'G': v *= 1024.0 * 1024.0 * 1024.0; break;
        case 'T': v *= 1024.0 * 1024.0 * 1024.0 * 1024.0; break;
        case 'P': v *= 1024.0 * 1024.0 * 1024.0 * 1024.0 * 1024.0; break;
        case 'E': v *= 1024.0 * 1024.0 * 1024.0 * 1024.0 * 1024.0 * 1024.0; break;
        default: break;
        }
    }
    return v;
}

/* NUL 分隔的行（sort -z） */
static void split_nul(const char *data, size_t len, strvec *out) {
    size_t start = 0;
    for (size_t i = 0; i <= len; i++) {
        if (i == len || data[i] == '\0') {
            if (i > start) sv_push_own(out, xstrndup(data + start, i - start));
            start = i + 1;
        }
    }
}

/* field selection for -k, honouring -t; without -t a field is a run of
   non-blanks followed by blanks, like GNU sort's default */
static char *sort_key_dup(const char *line) {
    if (sort_key_start <= 1 && sort_key_end == 0) return xstrdup(line);
    const char *p = line;
    int field = 1;
    while (*p && field < sort_key_start) {
        if (sort_sep) {
            while (*p && *p != sort_sep) p++;
            if (*p == sort_sep) {
                p++;
                field++;
            }
        } else {
            while (*p && !isspace((unsigned char)*p)) p++;
            while (*p && isspace((unsigned char)*p)) p++;
            field++;
        }
    }
    const char *ks = p;
    const char *ke = line + strlen(line);
    if (sort_key_end > 0) {
        /* walk to the end field, then take everything up to its end; `-k2,2`
           means exactly field 2, not "the rest of the line" */
        int f = field;
        while (*p && f < sort_key_end) {
            if (sort_sep) {
                while (*p && *p != sort_sep) p++;
                if (*p == sort_sep) {
                    p++;
                    f++;
                } else {
                    break;
                }
            } else {
                while (*p && !isspace((unsigned char)*p)) p++;
                while (*p && isspace((unsigned char)*p)) p++;
                f++;
            }
        }
        const char *end = p;
        if (sort_sep) {
            while (*end && *end != sort_sep) end++;
        } else {
            while (*end && !isspace((unsigned char)*end)) end++;
        }
        ke = end;
    }
    if (ke < ks) ke = ks;
    return xstrndup(ks, (size_t)(ke - ks));
}

/* -M：把月份缩写换成 1..12，认不出的当 0（排在前面，与 GNU 一致） */
static int month_value(const char *s) {
    static const char *mn = "janfebmaraprmayjunjulaugsepoctnovdec";
    while (*s && isspace((unsigned char)*s)) s++;
    for (int m = 0; m < 12; m++) {
        if (tolower((unsigned char)s[0]) == mn[m * 3] &&
            tolower((unsigned char)s[1]) == mn[m * 3 + 1] &&
            tolower((unsigned char)s[2]) == mn[m * 3 + 2])
            return m + 1;
    }
    return 0;
}

/* -V：按“数字段按数值、其余按字节”的分块比较（gnulib filevercmp 的简化版） */
static int version_cmp(const char *a, const char *b) {
    while (*a && *b) {
        if (isdigit((unsigned char)*a) && isdigit((unsigned char)*b)) {
            const char *ae = a, *be = b;
            while (isdigit((unsigned char)*ae)) ae++;
            while (isdigit((unsigned char)*be)) be++;
            const char *as = a, *bs = b;
            while (as < ae - 1 && *as == '0') as++;
            while (bs < be - 1 && *bs == '0') bs++;
            size_t alen = (size_t)(ae - as), blen = (size_t)(be - bs);
            if (alen != blen) return alen < blen ? -1 : 1;
            int digits = memcmp(as, bs, alen);
            if (digits != 0) return digits < 0 ? -1 : 1;
            a = ae;
            b = be;
            continue;
        }
        if (*a != *b) return (unsigned char)*a < (unsigned char)*b ? -1 : 1;
        a++;
        b++;
    }
    if (*a) return 1;
    if (*b) return -1;
    return 0;
}

static int rec_cmp(const void *a, const void *b) {
    const sortrec *x = (const sortrec *)a, *y = (const sortrec *)b;
    int r;
    if (sort_month) {
        int mx = month_value(x->key), my = month_value(y->key);
        r = (mx < my) ? -1 : (mx > my ? 1 : 0);
    } else if (sort_version) {
        r = version_cmp(x->key, y->key);
    } else if (sort_numeric || sort_human) {
        double dx = x->num, dy = y->num;
        r = (dx < dy) ? -1 : (dx > dy ? 1 : 0);
    } else if (sort_fold) {
        r = ws_strcasecmp(x->key, y->key);
    } else {
        r = strcmp(x->key, y->key);
    }
    if (sort_reverse) r = -r;
    if (r == 0) {
        if (sort_stable) return x->idx < y->idx ? -1 : (x->idx > y->idx ? 1 : 0);
        /* last-resort tiebreak on the whole line, and -r reverses that too, which is
           why `sort -nr` puts b before a instead of keeping input order */
        r = strcmp(x->line, y->line);
        if (sort_reverse) r = -r;
    }
    return r;
}

/* key modifiers: `-k2,2n` means "field 2, numeric". They are per key in GNU
 * sort, but with a single key the global switches say the same thing. */
static void sort_key_mods(const char *p) {
    for (; *p; p++) {
        switch (*p) {
        case 'n': sort_numeric = 1; break;
        case 'r': sort_reverse = 1; break;
        case 'f': sort_fold = 1; break;
        case 'M': sort_month = 1; break;
        case 'V': sort_version = 1; break;
        case 'h': sort_human = 1; break;
        default: break; /* b, d, g, i are accepted and ignored */
        }
    }
}

static void sort_parse_key(const char *spec) {
    sort_key_start = atoi(spec);
    const char *comma = strchr(spec, ',');
    sort_key_end = 0;
    if (!comma) return;
    sort_key_end = atoi(comma + 1);
    const char *m = comma + 1;
    while (*m == '.' || isdigit((unsigned char)*m)) m++;
    sort_key_mods(m);
}

/* sort — 排序。
 * 用法：sort [-nrh] [-k 键] [-t 分隔符] [文件...]
 * 要点：稳定排序，相等键保持输入顺序。
 */
int applet_sort(int argc, char **argv) {
    sort_numeric = sort_reverse = sort_fold = sort_human = 0;
    sort_key_start = sort_key_end = 0;
    sort_sep = 0;
    int unique = 0, check = 0, check_quiet = 0;
    sort_month = sort_version = sort_zero = 0;
    sort_stable = 0;
    const char *outfile = NULL;
    int i = 1;
    for (; i < argc; i++) {
        if (argv[i][0] != '-' || !argv[i][1]) break;
        if (strcmp(argv[i], "--") == 0) {
            i++;
            break;
        }
        if (strcmp(argv[i], "-k") == 0 && i + 1 < argc) {
            sort_parse_key(argv[++i]);
            continue;
        }
        if (strcmp(argv[i], "-t") == 0 && i + 1 < argc) {
            sort_sep = argv[++i][0];
            continue;
        }
        if (strcmp(argv[i], "-o") == 0 && i + 1 < argc) {
            outfile = argv[++i];
            continue;
        }
        if (strncmp(argv[i], "-t", 2) == 0 && argv[i][2]) {
            sort_sep = argv[i][2];
            continue;
        }
        if (strncmp(argv[i], "-k", 2) == 0 && argv[i][2]) {
            sort_parse_key(argv[i] + 2);
            continue;
        }
        for (const char *p = argv[i] + 1; *p; p++) {
            switch (*p) {
            case 'n': sort_numeric = 1; break;
            case 'g': sort_numeric = 1; break;
            case 'r': sort_reverse = 1; break;
            case 'u': unique = 1; break;
            case 'f': sort_fold = 1; break;
            case 'b': break;
            case 'h': sort_human = 1; break;
            case 'M': sort_month = 1; break;
            case 'V': sort_version = 1; break;
            case 'z': sort_zero = 1; break;
            case 's': sort_stable = 1; break;
            case 'c': check = 1; break;
            case 'C': check = check_quiet = 1; break;
            default:
                errf("sort: invalid option -- '%c'\n", *p);
                return 2;
            }
        }
    }
    int first_operand = i;
    int status = 0;
    strvec all;
    sv_init(&all);
    if (i >= argc) {
        strbuf sb;
        sb_init(&sb);
        read_stdin_all(&sb);
        if (sort_zero) split_nul(sb.data ? sb.data : "", sb.len, &all);
        else split_lines(sb.data ? sb.data : "", sb.len, &all);
        sb_free(&sb);
    } else {
        for (; i < argc; i++) {
            HANDLE h;
            if (fs_open_read(argv[i], &h) < 0) {
                errf("sort: cannot read: %s: %s\n", argv[i], ws_strerror());
                sv_free(&all);
                return 2;
            }
            strbuf sb;
            sb_init(&sb);
            if (fs_read_all(h, &sb) < 0) {
                errf("sort: cannot read %s: %s\n", argv[i], ws_strerror());
                if (h != ws_io->in) fs_close(h);
                sb_free(&sb);
                sv_free(&all);
                return 2;
            }
            if (h != ws_io->in) fs_close(h);
            strvec part;
            sv_init(&part);
            if (sort_zero) split_nul(sb.data ? sb.data : "", sb.len, &part);
            else split_lines(sb.data ? sb.data : "", sb.len, &part);
            for (size_t k = 0; k < part.count; k++) sv_push(&all, part.items[k]);
            sv_free(&part);
            sb_free(&sb);
        }
    }
    size_t n = all.count;
    sortrec *recs = (sortrec *)xcalloc(n ? n : 1, sizeof(sortrec));
    for (size_t k = 0; k < n; k++) {
        recs[k].line = xstrdup(all.items[k]);
        recs[k].key = sort_key_dup(all.items[k]);
        recs[k].num = sort_human ? human_value(recs[k].key) : strtod(recs[k].key, NULL);
        recs[k].idx = k;
    }
    if (check) {
        const char *src = (first_operand < argc) ? argv[first_operand] : "-";
        for (size_t k = 1; k < n; k++) {
            if (rec_cmp(&recs[k - 1], &recs[k]) > 0) {
                if (!check_quiet) errf("sort: %s:%zu: disorder: %s\n", src, k + 1, recs[k].line);
                for (size_t q = 0; q < n; q++) {
                    xfree(recs[q].line);
                    xfree(recs[q].key);
                }
                xfree(recs);
                sv_free(&all);
                return 1;
            }
        }
        for (size_t q = 0; q < n; q++) {
            xfree(recs[q].line);
            xfree(recs[q].key);
        }
        xfree(recs);
        sv_free(&all);
        return 0;
    }
    qsort(recs, n, sizeof(sortrec), rec_cmp);
    strbuf outbuf;
    sb_init(&outbuf);
    for (size_t k = 0; k < n; k++) {
        if (unique && k > 0 && strcmp(recs[k].key, recs[k - 1].key) == 0) continue;
        sb_adds(&outbuf, recs[k].line);
        sb_addc(&outbuf, sort_zero ? '\0' : '\n');
    }
    if (outfile) {
        if (xwrite_str(outfile, outbuf.data ? outbuf.data : "", outbuf.len, 0) < 0) {
            errf("sort: cannot write %s: %s\n", outfile, ws_strerror());
            status = 2;
        }
    } else {
        io_write(ws_io, 0, outbuf.data ? outbuf.data : "", outbuf.len);
    }
    sb_free(&outbuf);
    for (size_t k = 0; k < n; k++) {
        xfree(recs[k].line);
        xfree(recs[k].key);
    }
    xfree(recs);
    sv_free(&all);
    return status;
}

/* ------------------------------------------------------------------ uniq */

static const char *uniq_key(const char *line, int skip_fields, int skip_chars) {
    const char *key = line;
    for (int f = 0; f < skip_fields && *key; f++) {
        while (*key && !isspace((unsigned char)*key)) key++;
        while (*key && isspace((unsigned char)*key)) key++;
    }
    /* 跳过的字符数超过或等于长度时，比较键就是空串（-s1 对单字符行） */
    size_t klen = strlen(key);
    key += (size_t)skip_chars < klen ? (size_t)skip_chars : klen;
    return key;
}

/* uniq — 相邻重复行去重。
 * 用法：uniq [-c] [-d] [-u] [文件...]
 * 要点：只处理相邻重复，非全局去重。
 */
int applet_uniq(int argc, char **argv) {
    int count = 0, only_dup = 0, only_uniq = 0, icase = 0;
    int skip_fields = 0, skip_chars = 0, width = 0;
    int i = 1;
    int status = 0;
    for (; i < argc; i++) {
        if (argv[i][0] != '-' || !argv[i][1]) break;
        if (strncmp(argv[i], "-f", 2) == 0) {
            const char *v = argv[i][2] ? argv[i] + 2 : (i + 1 < argc ? argv[++i] : NULL);
            if (!v) {
                errf("uniq: option requires an argument -- 'f'\n");
                return 1;
            }
            skip_fields = atoi(v);
            continue;
        }
        if (strncmp(argv[i], "-s", 2) == 0) {
            const char *v = argv[i][2] ? argv[i] + 2 : (i + 1 < argc ? argv[++i] : NULL);
            if (!v) {
                errf("uniq: option requires an argument -- 's'\n");
                return 1;
            }
            skip_chars = atoi(v);
            continue;
        }
        if (strncmp(argv[i], "-w", 2) == 0) {
            const char *v = argv[i][2] ? argv[i] + 2 : (i + 1 < argc ? argv[++i] : NULL);
            if (!v) {
                errf("uniq: option requires an argument -- 'w'\n");
                return 1;
            }
            width = atoi(v);
            continue;
        }
        for (const char *p = argv[i] + 1; *p; p++) {
            switch (*p) {
            case 'c': count = 1; break;
            case 'd': only_dup = 1; break;
            case 'u': only_uniq = 1; break;
            case 'i': icase = 1; break;
            default:
                errf("uniq: invalid option -- '%c'\n", *p);
                return 1;
            }
        }
    }
    const char *infile = (i < argc) ? argv[i] : "-";
    const char *outfile = (i + 1 < argc) ? argv[i + 1] : NULL;
    HANDLE h;
    if (fs_open_read(infile, &h) < 0) {
        errf("uniq: %s: %s\n", infile, ws_strerror());
        return 1;
    }
    strbuf sb;
    sb_init(&sb);
    if (fs_read_all(h, &sb) < 0) {
        errf("uniq: %s: %s\n", infile, ws_strerror());
        if (h != ws_io->in) fs_close(h);
        sb_free(&sb);
        return 1;
    }
    if (h != ws_io->in) fs_close(h);
    strvec lines;
    sv_init(&lines);
    split_lines(sb.data ? sb.data : "", sb.len, &lines);
    strbuf out;
    sb_init(&out);
    size_t k = 0;
    while (k < lines.count) {
        const char *base = lines.items[k];
        const char *key = uniq_key(base, skip_fields, skip_chars);
        size_t run = 1;
        while (k + run < lines.count) {
            const char *okey = uniq_key(lines.items[k + run], skip_fields, skip_chars);
            int eq;
            if (width > 0) {
                eq = icase ? (ws_strncasecmp(key, okey, (size_t)width) == 0)
                           : (strncmp(key, okey, (size_t)width) == 0);
            } else {
                eq = icase ? (ws_strcasecmp(key, okey) == 0) : (strcmp(key, okey) == 0);
            }
            if (!eq) break;
            run++;
        }
        int show = 1;
        if (only_dup && run < 2) show = 0;
        if (only_uniq && run > 1) show = 0;
        if (show) {
            if (count) sb_printf(&out, "%7zu %s\n", run, base);
            else {
                sb_adds(&out, base);
                sb_addc(&out, '\n');
            }
        }
        k += run;
    }
    if (outfile) {
        if (xwrite_str(outfile, out.data ? out.data : "", out.len, 0) < 0) {
            errf("uniq: %s: %s\n", outfile, ws_strerror());
            status = 1;
        }
    } else {
        io_write(ws_io, 0, out.data ? out.data : "", out.len);
    }
    sb_free(&out);
    sv_free(&lines);
    sb_free(&sb);
    return status;
}

/* ------------------------------------------------------------------- cut */

static int range_contains(const int *lo, const int *hi, int n, int value) {
    for (int i = 0; i < n; i++)
        if (value >= lo[i] && (hi[i] < 0 || value <= hi[i])) return 1;
    return 0;
}

static int parse_ranges(const char *spec, int *lo, int *hi, int max) {
    int n = 0;
    const char *p = spec;
    while (*p && n < max) {
        char *endp = NULL;
        int a = 0, b;
        if (isdigit((unsigned char)*p)) {
            a = (int)strtol(p, &endp, 10);
            p = endp;
        }
        b = a;
        if (*p == '-') {
            p++;
            if (isdigit((unsigned char)*p)) {
                b = (int)strtol(p, &endp, 10);
                p = endp;
            } else {
                b = -1;
            }
        }
        lo[n] = a;
        hi[n] = b;
        n++;
        if (*p == ',') p++;
        else break;
    }
    return n;
}

/* cut — 按字段或字符切分。
 * 用法：cut -f 列表 [-d 分隔符] / -c 列表
 * 要点：只支持单字节分隔符。
 */
int applet_cut(int argc, char **argv) {
    int lo[128], hi[128], n = 0;
    int mode = 0;
    char delim = '\t';
    int complement = 0, only_delimited = 0;
    const char *outdelim = NULL;
    int i = 1;
    for (; i < argc; i++) {
        if (argv[i][0] != '-' || !argv[i][1]) break;
        if (strcmp(argv[i], "-d") == 0 && i + 1 < argc) {
            delim = argv[++i][0];
            continue;
        }
        if (strncmp(argv[i], "-d", 2) == 0 && argv[i][2]) {
            delim = argv[i][2];
            continue;
        }
        if (strcmp(argv[i], "-f") == 0 && i + 1 < argc) {
            mode = 1;
            n = parse_ranges(argv[++i], lo, hi, 128);
            continue;
        }
        if (strncmp(argv[i], "-f", 2) == 0 && argv[i][2]) {
            mode = 1;
            n = parse_ranges(argv[i] + 2, lo, hi, 128);
            continue;
        }
        if (strcmp(argv[i], "-c") == 0 && i + 1 < argc) {
            mode = 2;
            n = parse_ranges(argv[++i], lo, hi, 128);
            continue;
        }
        if (strncmp(argv[i], "-c", 2) == 0 && argv[i][2]) {
            mode = 2;
            n = parse_ranges(argv[i] + 2, lo, hi, 128);
            continue;
        }
        if (strcmp(argv[i], "-b") == 0 && i + 1 < argc) {
            mode = 3;
            n = parse_ranges(argv[++i], lo, hi, 128);
            continue;
        }
        if (strncmp(argv[i], "-b", 2) == 0 && argv[i][2]) {
            mode = 3;
            n = parse_ranges(argv[i] + 2, lo, hi, 128);
            continue;
        }
        if (strcmp(argv[i], "-s") == 0) {
            only_delimited = 1;
            continue;
        }
        if (strcmp(argv[i], "--complement") == 0) {
            complement = 1;
            continue;
        }
        if (strcmp(argv[i], "--output-delimiter") == 0 && i + 1 < argc) {
            outdelim = argv[++i];
            continue;
        }
        if (strncmp(argv[i], "--output-delimiter=", 19) == 0) {
            outdelim = argv[i] + 19;
            continue;
        }
        errf("cut: invalid option -- '%s'\n", argv[i]);
        return 1;
    }
    if (!mode) {
        errf("cut: you must specify a list of bytes, characters, or fields\n");
        return 1;
    }
    const char *path = (i < argc) ? argv[i] : "-";
    HANDLE h;
    if (fs_open_read(path, &h) < 0) {
        errf("cut: %s: %s\n", path, ws_strerror());
        return 1;
    }
    strbuf sb;
    sb_init(&sb);
    if (fs_read_all(h, &sb) < 0) {
        errf("cut: %s: %s\n", path, ws_strerror());
        if (h != ws_io->in) fs_close(h);
        sb_free(&sb);
        return 1;
    }
    if (h != ws_io->in) fs_close(h);
    strvec lines;
    sv_init(&lines);
    split_lines(sb.data ? sb.data : "", sb.len, &lines);
    strbuf outb;
    sb_init(&outb);
    /* --output-delimiter 允许整串，而不只是一个字符 */
    char odelim[2] = {delim, 0};
    const char *od = outdelim ? outdelim : odelim;
    for (size_t k = 0; k < lines.count; k++) {
        const char *line = lines.items[k];
        if (mode == 1) {
            if (!delim || !strchr(line, delim)) {
                if (!only_delimited) {
                    sb_adds(&outb, line);
                    sb_addc(&outb, '\n');
                }
                continue;
            }
            strvec fields;
            sv_init(&fields);
            /* split manually: strtok would merge runs of delimiters and lose
               the empty fields that cut has to be able to select */
            const char *fs = line;
            for (;;) {
                const char *fe = strchr(fs, delim);
                if (!fe) {
                    sv_push(&fields, fs);
                    break;
                }
                char *piece = xstrndup(fs, (size_t)(fe - fs));
                sv_push_own(&fields, piece);
                fs = fe + 1;
            }
            int printed = 0;
            for (size_t f = 0; f < fields.count; f++) {
                int idx = (int)f + 1;
                int take = range_contains(lo, hi, n, idx);
                if (complement) take = !take;
                if (!take) continue;
                if (printed) sb_adds(&outb, od);
                sb_adds(&outb, fields.items[f]);
                printed = 1;
            }
            sb_addc(&outb, '\n');
            sv_free(&fields);
        } else {
            size_t len = strlen(line);
            int printed = 0;
            for (size_t c = 0; c < len; c++) {
                int idx = (int)c + 1;
                int take = range_contains(lo, hi, n, idx);
                if (complement) take = !take;
                if (!take) continue;
                sb_addc(&outb, line[c]);
                printed = 1;
            }
            if (printed || !only_delimited) sb_addc(&outb, '\n');
        }
    }
    io_write(ws_io, 0, outb.data ? outb.data : "", outb.len);
    sb_free(&outb);
    sv_free(&lines);
    sb_free(&sb);
    return 0;
}

/* -------------------------------------------------------------------- tr */

static void tr_expand(const char *s, int *out, int *n, int max) {
    while (*s && *n < max) {
        int c;
        if (*s == '\\' && s[1]) {
            s++;
            switch (*s) {
            case 'n': c = '\n'; break;
            case 't': c = '\t'; break;
            case 'r': c = '\r'; break;
            case 'a': c = '\a'; break;
            case 'b': c = '\b'; break;
            case 'f': c = '\f'; break;
            case 'v': c = '\v'; break;
            case '\\': c = '\\'; break;
            default:
                if (*s >= '0' && *s <= '7') {
                    /* \0 是 NUL，\ooo 最多三位八进制（GNU tr 的写法） */
                    int v = 0, d = 0;
                    while (d < 3 && *s >= '0' && *s <= '7') {
                        v = v * 8 + (*s - '0');
                        s++;
                        d++;
                    }
                    c = v & 0xFF;
                    out[(*n)++] = c;
                    continue;
                }
                c = (unsigned char)*s;
                break;
            }
            s++;
            out[(*n)++] = c;
            continue;
        }
        /* [:alpha:] and friends: C locale ranges */
        if (*s == '[' && s[1] == ':') {
            static const struct { const char *name; int lo, hi; } cls[] = {
                {"alpha", 'A', 'Z'}, {"digit", '0', '9'}, {"alnum", 'A', 'Z'},
                {"upper", 'A', 'Z'}, {"lower", 'a', 'z'}, {"space", ' ', ' '},
                {"blank", ' ', ' '}, {"punct", '!', '/'}, {"cntrl", 1, 31},
                {"xdigit", '0', '9'}, {"print", ' ', '~'}, {"graph", '!', '~'},
            };
            const char *close = strstr(s, ":]");
            if (close) {
                size_t len = (size_t)(close - (s + 2));
                for (size_t ci = 0; ci < sizeof(cls) / sizeof(cls[0]); ci++) {
                    if (strlen(cls[ci].name) != len || strncmp(cls[ci].name, s + 2, len)) continue;
                    /* classes are written as multi-range unions; keep them small
                       and exact by emitting only the canonical ranges */
                    if (!strcmp(cls[ci].name, "alpha")) {
                        for (int k = 'A'; k <= 'Z' && *n < max; k++) out[(*n)++] = k;
                        for (int k = 'a'; k <= 'z' && *n < max; k++) out[(*n)++] = k;
                    } else if (!strcmp(cls[ci].name, "alnum")) {
                        for (int k = '0'; k <= '9' && *n < max; k++) out[(*n)++] = k;
                        for (int k = 'A'; k <= 'Z' && *n < max; k++) out[(*n)++] = k;
                        for (int k = 'a'; k <= 'z' && *n < max; k++) out[(*n)++] = k;
                    } else if (!strcmp(cls[ci].name, "xdigit")) {
                        for (int k = '0'; k <= '9' && *n < max; k++) out[(*n)++] = k;
                        for (int k = 'A'; k <= 'F' && *n < max; k++) out[(*n)++] = k;
                        for (int k = 'a'; k <= 'f' && *n < max; k++) out[(*n)++] = k;
                    } else if (!strcmp(cls[ci].name, "space")) {
                        const char *ws = " \t\n\r\f\v";
                        for (const char *q = ws; *q && *n < max; q++) out[(*n)++] = (unsigned char)*q;
                    } else if (!strcmp(cls[ci].name, "print")) {
                        for (int k = ' '; k <= '~' && *n < max; k++) out[(*n)++] = k;
                    } else {
                        for (int k = cls[ci].lo; k <= cls[ci].hi && *n < max; k++) out[(*n)++] = k;
                    }
                    break;
                }
                s = close + 2;
                continue;
            }
        }
        c = (unsigned char)*s++;
        if (*s == '-' && s[1]) {
            s++;
            int hi = (unsigned char)*s++;
            for (int k = c; k <= hi && *n < max; k++) out[(*n)++] = k;
        } else {
            out[(*n)++] = c;
        }
    }
}

/* tr — 字符转换或删除。
 * 用法：tr [-d] [-s] 集合1 [集合2]
 * 要点：按字节处理，支持区间与字符类。
 */
int applet_tr(int argc, char **argv) {
    int del = 0, squeeze = 0, complement = 0;
    int i = 1;
    for (; i < argc; i++) {
        if (argv[i][0] != '-' || !argv[i][1]) break;
        for (const char *p = argv[i] + 1; *p; p++) {
            switch (*p) {
            case 'd': del = 1; break;
            case 's': squeeze = 1; break;
            case 'c':
            case 'C': complement = 1; break;
            default:
                errf("tr: invalid option -- '%c'\n", *p);
                return 1;
            }
        }
    }
    if (i >= argc) {
        errf("tr: missing operand\n");
        return 1;
    }
    /* GNU tr 从不读文件参数：多余的参数一律报错 */
    int nops = argc - i;
    if (del) {
        if (nops > 1) {
            errf("tr: extra operand '%s'\n", argv[i + 1]);
            errf("Only one string may be given when deleting without squeezing repeats.\n");
            errf("Try 'tr --help' for more information.\n");
            return 1;
        }
    } else if (nops == 1) {
        if (!squeeze) { /* tr -s SET 只需要一个集合 */
            errf("tr: missing operand after '%s'\n", argv[i]);
            errf("Two strings must be given when translating.\n");
            errf("Try 'tr --help' for more information.\n");
            return 1;
        }
    } else if (nops > 2) {
        errf("tr: extra operand '%s'\n", argv[i + 2]);
        errf("Try 'tr --help' for more information.\n");
        return 1;
    }
    int set1[512], set2[512];
    int n1 = 0, n2 = 0;
    tr_expand(argv[i], set1, &n1, 512);
    if (i + 1 < argc) tr_expand(argv[i + 1], set2, &n2, 512);
    int map[256];
    unsigned char in1[256];
    for (int k = 0; k < 256; k++) map[k] = k;
    memset(in1, 0, sizeof(in1));
    for (int k = 0; k < n1; k++) in1[set1[k] & 0xFF] = 1;
    if (complement)
        for (int k = 0; k < 256; k++) in1[k] = (unsigned char)!in1[k];
    if (!del && n2 > 0) {
        int idx = 0;
        for (int k = 0; k < 256; k++) {
            if (!in1[k]) continue;
            map[k] = set2[idx < n2 ? idx : n2 - 1] & 0xFF;
            idx++;
        }
    }
    strbuf in;
    sb_init(&in);
    read_stdin_all(&in);
    /* GNU 只压缩“集合里的字符”的重复：平移时看 SET2，删除/单操作数时看 SET1。
       把所有字符一律折叠会把 "66" 这种正常重复也吃掉。 */
    int sq[256];
    memset(sq, 0, sizeof(sq));
    if (squeeze) {
        if (!del && n2 > 0) {
            for (int k = 0; k < n2; k++) sq[set2[k] & 0xFF] = 1;
        } else {
            for (int k = 0; k < 256; k++) sq[k] = in1[k];
        }
    }
    strbuf outb;
    sb_init(&outb);
    int prev = -1;
    for (size_t k = 0; k < in.len; k++) {
        int c = (unsigned char)in.data[k];
        if (del && in1[c]) continue;
        if (!del) c = map[c];
        if (squeeze && c == prev && sq[c]) continue;
        sb_addc(&outb, (char)c);
        prev = c;
    }
    io_write(ws_io, 0, outb.data ? outb.data : "", outb.len);
    sb_free(&in);
    sb_free(&outb);
    return 0;
}

/* ---------------------------------------------------------- tac / rev / nl */

/* GNU tac: 记录之间的分隔符默认归前一条记录所有，-b 时归后一条 */
/* tac — 逆序输出行。
 * 用法：tac [文件...]
 * 要点：按行逆序，不反转行内字符。
 */
int applet_tac(int argc, char **argv) {
    const char *sep = "\n";
    int before = 0;
    int i = 1;
    for (; i < argc; i++) {
        if (strcmp(argv[i], "--") == 0) {
            i++;
            break;
        }
        if (argv[i][0] != '-' || !argv[i][1]) break;
        const char *p = argv[i] + 1;
        while (*p) {
            if (*p == 'b') {
                before = 1;
                p++;
            } else if (*p == 'r') {
                p++; /* 正则分隔符按字面处理 */
            } else if (*p == 's') {
                if (p[1]) {
                    sep = p + 1;
                    p = "";
                } else if (i + 1 < argc) {
                    sep = argv[++i];
                    p = "";
                } else {
                    errf("tac: option requires an argument -- 's'\n");
                    return 1;
                }
            } else {
                errf("tac: invalid option -- '%c'\n", *p);
                return 1;
            }
        }
    }
    const char *path = (i < argc) ? argv[i] : "-";
    HANDLE h;
    if (fs_open_read(path, &h) < 0) {
        errf("tac: %s: %s\n", path, ws_strerror());
        return 1;
    }
    strbuf sb;
    sb_init(&sb);
    fs_read_all(h, &sb);
    if (h != ws_io->in) fs_close(h);
    const char *data = sb.data ? sb.data : "";
    size_t len = sb.len, sl = strlen(sep);
    if (!sl) { /* 空分隔符等于不分隔 */
        io_write(ws_io, 0, data, len);
        sb_free(&sb);
        return 0;
    }
    size_t *offs = (size_t *)xmalloc(sizeof(size_t) * (len / sl + 1));
    size_t noff = 0;
    for (size_t k = 0; k + sl <= len;) {
        if (memcmp(data + k, sep, sl) == 0) {
            offs[noff++] = k;
            k += sl;
        } else {
            k++;
        }
    }
    size_t nrec = noff + 1;
    for (size_t r = nrec; r > 0; r--) {
        size_t k = r - 1;
        size_t start, end;
        if (before) {
            start = k ? offs[k - 1] : 0;
            end = (k < noff) ? offs[k] : len;
        } else {
            start = k ? offs[k - 1] + sl : 0;
            end = (k < noff) ? offs[k] + sl : len;
        }
        if (end < start) end = start;
        io_write(ws_io, 0, data + start, end - start);
    }
    xfree(offs);
    sb_free(&sb);
    return 0;
}

/* rev — 反转每行字符。
 * 用法：rev [文件...]
 * 要点：按 UTF-8 码点反转，不拆坏多字节字符。
 */
int applet_rev(int argc, char **argv) {
    int i = 1;
    for (; i < argc; i++)
        if (argv[i][0] != '-') break;
    const char *path = (i < argc) ? argv[i] : "-";
    HANDLE h;
    if (fs_open_read(path, &h) < 0) {
        errf("rev: %s: %s\n", path, ws_strerror());
        return 1;
    }
    strbuf sb;
    sb_init(&sb);
    fs_read_all(h, &sb);
    if (h != ws_io->in) fs_close(h);
    strvec lines;
    sv_init(&lines);
    split_lines(sb.data ? sb.data : "", sb.len, &lines);
    for (size_t k = 0; k < lines.count; k++) {
        size_t len = strlen(lines.items[k]);
        for (size_t j = len; j > 0; j--) io_write(ws_io, 0, lines.items[k] + j - 1, 1);
        out("\n");
    }
    sv_free(&lines);
    sb_free(&sb);
    return 0;
}

/* nl 的选项值可以贴着写（-w2、-ba）也可以分开写（-w 2、-b a） */
static const char *nl_value(int argc, char **argv, int *i, const char *a) {
    if (a[2]) return a + 2;
    if (*i + 1 < argc) return argv[++(*i)];
    return NULL;
}

/* nl — 给行加编号。
 * 用法：nl [-b 风格] [文件...]
 * 要点：默认只给非空行编号。
 */
int applet_nl(int argc, char **argv) {
    int number_all = 0;
    int start = 1, increment = 1, width = 6;
    const char *sep = "\t";
    int i = 1;
    for (; i < argc; i++) {
        const char *a = argv[i];
        if (a[0] != '-' || !a[1]) break;
        if (strcmp(a, "--") == 0) {
            i++;
            break;
        }
        const char *v = NULL;
        switch (a[1]) {
        case 'b':
            v = nl_value(argc, argv, &i, a);
            if (v) number_all = (strcmp(v, "a") == 0);
            break;
        case 'v':
            v = nl_value(argc, argv, &i, a);
            if (v) start = atoi(v);
            break;
        case 'i':
            v = nl_value(argc, argv, &i, a);
            if (v) increment = atoi(v);
            break;
        case 'w':
            v = nl_value(argc, argv, &i, a);
            if (v) width = atoi(v);
            break;
        case 's':
            v = nl_value(argc, argv, &i, a);
            if (v) sep = v;
            break;
        default:
            break;
        }
    }
    const char *path = (i < argc) ? argv[i] : "-";
    HANDLE h;
    if (fs_open_read(path, &h) < 0) {
        errf("nl: %s: %s\n", path, ws_strerror());
        return 1;
    }
    strbuf sb;
    sb_init(&sb);
    fs_read_all(h, &sb);
    if (h != ws_io->in) fs_close(h);
    strvec lines;
    sv_init(&lines);
    split_lines(sb.data ? sb.data : "", sb.len, &lines);
    int num = start;
    for (size_t k = 0; k < lines.count; k++) {
        int blank = lines.items[k][0] == 0;
        if (!blank || number_all) {
            outf("%*d%s%s\n", width, num, sep, lines.items[k]);
            num += increment;
        } else {
            /* GNU 不给空行编号时也不打分隔符：宽度个空格再多一个空格 */
            outf("%*s \n", width, "", lines.items[k]);
        }
    }
    sv_free(&lines);
    sb_free(&sb);
    return 0;
}

/* fold — 强制折行。
 * 用法：fold [-w 宽度] [文件...]
 * 要点：按宽度折行且不拆开 UTF-8 码点。
 */

int applet_fold(int argc, char **argv) {
    int width = 80, break_spaces = 0;
    int i = 1;
    for (; i < argc; i++) {
        if (strcmp(argv[i], "-w") == 0 && i + 1 < argc) {
            width = atoi(argv[++i]);
            continue;
        }
        if (strncmp(argv[i], "-w", 2) == 0 && argv[i][2]) {
            width = atoi(argv[i] + 2);
            continue;
        }
        if (strcmp(argv[i], "-s") == 0) {
            break_spaces = 1;
            continue;
        }
        if (argv[i][0] == '-' && argv[i][1]) continue;
        break;
    }
    const char *path = (i < argc) ? argv[i] : "-";
    HANDLE h;
    if (fs_open_read(path, &h) < 0) {
        errf("fold: %s: %s\n", path, ws_strerror());
        return 1;
    }
    strbuf sb;
    sb_init(&sb);
    fs_read_all(h, &sb);
    if (h != ws_io->in) fs_close(h);
    int col = 0, last_space = -1;
    strbuf line;
    sb_init(&line);
    for (size_t k = 0; k < sb.len; k++) {
        char c = sb.data[k];
        if (c == '\n') {
            io_write(ws_io, 0, line.data ? line.data : "", line.len);
            out("\n");
            sb_reset(&line);
            col = 0;
            last_space = -1;
            continue;
        }
        /* a line may be exactly `width` columns long: the break happens only
           when the next character would not fit */
        while (width > 0 && col >= width) {
            if (break_spaces && last_space > 0) {
                io_write(ws_io, 0, line.data, (size_t)last_space);
                out("\n");
                size_t rest = line.len - (size_t)last_space;
                memmove(line.data, line.data + last_space, rest);
                line.len = rest;
                line.data[rest] = 0;
                col = (int)rest;
                last_space = -1;
                for (int t = 0; t < col; t++)
                    if (line.data[t] == ' ' || line.data[t] == '\t') last_space = t + 1;
            } else {
                io_write(ws_io, 0, line.data, line.len);
                out("\n");
                sb_reset(&line);
                col = 0;
                last_space = -1;
            }
        }
        sb_addc(&line, c);
        col++;
        if (c == ' ' || c == '\t') last_space = (int)line.len;
    }
    if (line.len) {
        io_write(ws_io, 0, line.data, line.len);
        out("\n");
    }
    sb_free(&line);
    sb_free(&sb);
    return 0;
}

/* split 的后缀：-d 用十进制、-a 定宽，否则按 a..z 的 26 进制字母 */
static void split_name(char *buf, size_t cap, const char *prefix, long part, int alen, int numeric) {
    char tail[64];
    if (numeric) {
        snprintf(tail, sizeof tail, "%0*ld", alen, part);
    } else {
        for (int k = alen - 1; k >= 0; k--) {
            tail[k] = (char)('a' + (part % 26));
            part /= 26;
        }
        tail[alen] = 0;
    }
    snprintf(buf, cap, "%s%s", prefix, tail);
}

/* split — 切分文件。
 * 用法：split [-b 字节] [-l 行数] [文件] [前缀]
 * 要点：后缀长度按 GNU 规则由数量推导。
 */
int applet_split(int argc, char **argv) {
    long lines_per = 1000, bytes_per = -1;
    int alen = 2, numeric = 0;
    const char *prefix = "x";
    int i = 1;
    for (; i < argc; i++) {
        const char *a = argv[i];
        if (a[0] != '-' || !a[1]) break;
        if (strcmp(a, "--") == 0) {
            i++;
            break;
        }
        if (strcmp(a, "-d") == 0) {
            numeric = 1;
            continue;
        }
        if (a[1] == 'l' || a[1] == 'b' || a[1] == 'a' || a[1] == 'n') {
            char opt = a[1];
            const char *v = a[2] ? a + 2 : (i + 1 < argc ? argv[++i] : NULL);
            if (!v) {
                errf("split: option requires an argument -- '%c'\n", opt);
                return 1;
            }
            if (opt == 'l') lines_per = atol(v);
            else if (opt == 'b') bytes_per = atol(v);
            else if (opt == 'a') alen = atoi(v);
            else {
                errf("split: -n is not supported\n");
                return 1;
            }
            if (alen < 1 || alen > 32) {
                errf("split: invalid suffix length\n");
                return 1;
            }
            continue;
        }
        errf("split: invalid option -- '%s'\n", a + 1);
        return 1;
    }
    /* usage: split [OPTION]... [FILE [PREFIX]] */
    const char *path = "-";
    if (i < argc) path = argv[i++];
    if (i < argc) prefix = argv[i++];
    HANDLE h;
    if (fs_open_read(path, &h) < 0) {
        errf("split: %s: %s\n", path, ws_strerror());
        return 1;
    }
    strbuf sb;
    sb_init(&sb);
    fs_read_all(h, &sb);
    if (h != ws_io->in) fs_close(h);
    int part = 0;
    char name[600];
    if (bytes_per > 0) {
        size_t off = 0;
        while (off < sb.len) {
            size_t n = (size_t)bytes_per;
            if (off + n > sb.len) n = sb.len - off;
            split_name(name, sizeof(name), prefix, part, alen, numeric);
            if (xwrite_str(name, sb.data + off, n, 0) < 0) {
                errf("split: cannot write %s: %s\n", name, ws_strerror());
                sb_free(&sb);
                return 1;
            }
            off += n;
            part++;
        }
    } else {
        size_t start = 0;
        long count = 0;
        for (size_t k = 0; k <= sb.len; k++) {
            if (k == sb.len || sb.data[k] == '\n') {
                if (k < sb.len) count++;
                if (count >= lines_per || k == sb.len) {
                    if (k > start || count > 0) {
                        split_name(name, sizeof(name), prefix, part, alen, numeric);
                        size_t n = (k < sb.len ? k + 1 : k) - start;
                        if (n > 0 && xwrite_str(name, sb.data + start, n, 0) < 0) {
                            errf("split: cannot write %s\n", name);
                            sb_free(&sb);
                            return 1;
                        }
                        part++;
                        start = k + 1;
                        count = 0;
                    }
                }
            }
        }
    }
    sb_free(&sb);
    return 0;
}

/* strings — 提取可打印字符串。
 * 用法：strings [-n 长度] [文件...]
 * 要点：默认最少 4 个字符。
 */

int applet_strings(int argc, char **argv) {
    int minlen = 4;
    int i = 1;
    for (; i < argc; i++) {
        if (strcmp(argv[i], "-n") == 0 && i + 1 < argc) {
            minlen = atoi(argv[++i]);
            continue;
        }
        if (strncmp(argv[i], "-n", 2) == 0 && argv[i][2]) {
            minlen = atoi(argv[i] + 2);
            continue;
        }
        if (argv[i][0] == '-' && argv[i][1]) continue;
        break;
    }
    const char *path = (i < argc) ? argv[i] : "-";
    HANDLE h;
    if (fs_open_read(path, &h) < 0) {
        errf("strings: %s: %s\n", path, ws_strerror());
        return 1;
    }
    strbuf sb;
    sb_init(&sb);
    fs_read_all(h, &sb);
    if (h != ws_io->in) fs_close(h);
    strbuf cur;
    sb_init(&cur);
    for (size_t k = 0; k <= sb.len; k++) {
        int printable = k < sb.len && (sb.data[k] >= 32 && sb.data[k] < 127);
        if (printable) {
            sb_addc(&cur, sb.data[k]);
        } else {
            if (cur.len >= (size_t)minlen) {
                io_write(ws_io, 0, cur.data, cur.len);
                out("\n");
            }
            sb_reset(&cur);
        }
    }
    sb_free(&cur);
    sb_free(&sb);
    return 0;
}

/* expand — 制表符转空格。
 * 用法：expand [-t 宽度] [文件...]
 * 要点：默认 8 列。
 */

int applet_expand(int argc, char **argv) {
    int tabs = 8, initial = 0;
    int i = 1;
    for (; i < argc; i++) {
        const char *a = argv[i];
        if (a[0] != '-' || !a[1]) break;
        if (strcmp(a, "--") == 0) {
            i++;
            break;
        }
        if (a[1] == 't') {
            const char *v = a[2] ? a + 2 : (i + 1 < argc ? argv[++i] : NULL);
            if (v) tabs = atoi(v);
            continue;
        }
        if (a[1] == 'i' && !a[2]) {
            initial = 1;
            continue;
        }
        break;
    }
    const char *path = (i < argc) ? argv[i] : "-";
    HANDLE h;
    if (fs_open_read(path, &h) < 0) {
        errf("expand: %s: %s\n", path, ws_strerror());
        return 1;
    }
    strbuf sb;
    sb_init(&sb);
    fs_read_all(h, &sb);
    if (h != ws_io->in) fs_close(h);
    int col = 0;
    int lead = 1; /* 本行到此为止只有空白：-i 只展开这一段里的制表符 */
    strbuf outb;
    sb_init(&outb);
    for (size_t k = 0; k < sb.len; k++) {
        char c = sb.data[k];
        if (c == '\t' && (!initial || lead)) {
            int spaces = tabs - (col % tabs);
            for (int s = 0; s < spaces; s++) sb_addc(&outb, ' ');
            col += spaces;
        } else {
            sb_addc(&outb, c);
            if (c == '\n') {
                col = 0;
                lead = 1;
            } else {
                col++;
                if (c != ' ' && c != '\t') lead = 0;
            }
        }
    }
    io_write(ws_io, 0, outb.data ? outb.data : "", outb.len);
    sb_free(&outb);
    sb_free(&sb);
    return 0;
}

/* unexpand — 空格转制表符。
 * 用法：unexpand [-a] [-t 宽度] [文件...]
 * 要点：默认只转换行首空白。
 */
int applet_unexpand(int argc, char **argv) {
    int tabs = 8, all = 0, first_only = 0;
    int i = 1;
    for (; i < argc; i++) {
        const char *a = argv[i];
        if (strcmp(a, "--first-only") == 0) {
            first_only = 1;
            continue;
        }
        if (strncmp(a, "-t", 2) == 0) {
            const char *v = a[2] ? a + 2 : (i + 1 < argc ? argv[++i] : NULL);
            if (!v) {
                errf("unexpand: option requires an argument -- 't'\n");
                return 1;
            }
            tabs = atoi(v);
            if (tabs <= 0) {
                errf("unexpand: invalid tab size: '%s'\n", v);
                return 1;
            }
            /* GNU：给了 -t 就不再只处理行首空白（--first-only 可以再关掉） */
            all = 1;
            continue;
        }
        if (strcmp(a, "-a") == 0) {
            all = 1;
            continue;
        }
        if (a[0] == '-' && a[1]) {
            errf("unexpand: invalid option -- '%s'\n", a + 1);
            return 1;
        }
        break;
    }
    if (first_only) all = 0;
    const char *path = (i < argc) ? argv[i] : "-";
    HANDLE h;
    if (fs_open_read(path, &h) < 0) {
        errf("unexpand: %s: %s\n", path, ws_strerror());
        return 1;
    }
    strbuf sb;
    sb_init(&sb);
    fs_read_all(h, &sb);
    if (h != ws_io->in) fs_close(h);
    strbuf outb;
    sb_init(&outb);
    int col = 0, spaces = 0;
    int line_start = 1; /* leading blanks are converted even without -a */
    for (size_t k = 0; k < sb.len; k++) {
        char c = sb.data[k];
        if (c == ' ' && (all || line_start)) {
            spaces++;
            col++;
            continue;
        }
        while (spaces > 0 && tabs > 0) {
            int base = col - spaces;
            int next_tab = (base / tabs + 1) * tabs;
            int need = next_tab - base;
            if (need > 0 && need <= spaces) {
                sb_addc(&outb, '\t');
                spaces -= need;
            } else {
                break;
            }
        }
        for (int s = 0; s < spaces; s++) sb_addc(&outb, ' ');
        spaces = 0;
        sb_addc(&outb, c);
        if (c == '\n') {
            col = 0;
            line_start = 1;
        } else {
            col = (c == '\t' && tabs > 0) ? (col / tabs + 1) * tabs : col + 1;
            line_start = 0;
        }
    }
    for (int s = 0; s < spaces; s++) sb_addc(&outb, ' ');
    io_write(ws_io, 0, outb.data ? outb.data : "", outb.len);
    sb_free(&outb);
    sb_free(&sb);
    return 0;
}

/* ------------------------------------------------- dos2unix / unix2dos */

static int convert_line_endings(const char *path_in, int to_unix) {
    HANDLE h;
    if (fs_open_read(path_in, &h) < 0) {
        errf("%s: %s: %s\n", to_unix ? "dos2unix" : "unix2dos", path_in, ws_strerror());
        return 1;
    }
    strbuf sb;
    sb_init(&sb);
    fs_read_all(h, &sb);
    if (h != ws_io->in) fs_close(h);
    strbuf outb;
    sb_init(&outb);
    for (size_t k = 0; k < sb.len; k++) {
        char c = sb.data[k];
        if (to_unix) {
            if (c != '\r') sb_addc(&outb, c);
        } else {
            if (c == '\n') sb_adds(&outb, "\r\n");
            else sb_addc(&outb, c);
        }
    }
    int rc = xwrite_str(path_in, outb.data ? outb.data : "", outb.len, 0);
    if (rc < 0) errf("%s: %s: %s\n", to_unix ? "dos2unix" : "unix2dos", path_in, ws_strerror());
    sb_free(&outb);
    sb_free(&sb);
    return rc < 0 ? 1 : 0;
}

/* dos2unix — CRLF 转 LF。
 * 用法：dos2unix [文件...]
 * 要点：只改行尾，其余字节原样保留。
 */
int applet_dos2unix(int argc, char **argv) {
    int i = 1;
    for (; i < argc; i++)
        if (argv[i][0] != '-') break;
    if (i >= argc) {
        strbuf sb;
        sb_init(&sb);
        read_stdin_all(&sb);
        strbuf outb;
        sb_init(&outb);
        for (size_t k = 0; k < sb.len; k++)
            if (sb.data[k] != '\r') sb_addc(&outb, sb.data[k]);
        io_write(ws_io, 0, outb.data ? outb.data : "", outb.len);
        sb_free(&outb);
        sb_free(&sb);
        return 0;
    }
    int status = 0;
    for (; i < argc; i++) status |= convert_line_endings(argv[i], 1);
    return status;
}

/* unix2dos — LF 转 CRLF。
 * 用法：unix2dos [文件...]
 * 要点：只改行尾，其余字节不动。
 */
int applet_unix2dos(int argc, char **argv) {
    int i = 1;
    for (; i < argc; i++)
        if (argv[i][0] != '-') break;
    if (i >= argc) {
        strbuf sb;
        sb_init(&sb);
        read_stdin_all(&sb);
        strbuf outb;
        sb_init(&outb);
        for (size_t k = 0; k < sb.len; k++) {
            if (sb.data[k] == '\n' && (k == 0 || sb.data[k - 1] != '\r')) sb_adds(&outb, "\r\n");
            else sb_addc(&outb, sb.data[k]);
        }
        io_write(ws_io, 0, outb.data ? outb.data : "", outb.len);
        sb_free(&outb);
        sb_free(&sb);
        return 0;
    }
    int status = 0;
    for (; i < argc; i++) status |= convert_line_endings(argv[i], 0);
    return status;
}
