/* ============================================================================
 * bin.c — 二进制查看与校验类 applet
 *
 * 包含：base64、cksum、cmp、diff、od、tee、xxd。
 *
 * 共同约定
 *   - 输入既可以是文件也可以是 -（stdin），输出走 ws_io，保证管道与重定向；
 *   - 二进制模式：不做 CRLF 转换，不把 0x1A 当 EOF；
 *   - 比较类命令在“不同”时返回 1、“出错”时返回 2，与 GNU 一致；
 *   - 大文件按块流式处理，od/xxd 只在需要回看时才保留窗口。
 * ==========================================================================*/
#include "shell.h"
#include <stdint.h>
#include <ctype.h>
#include <time.h>

/* -------------------------------------------------------------------- od */

typedef struct {
    char kind; /* a c d o u x */
    int size;  /* 1 2 4 8 */
    int ascii; /* 末尾附加可打印字符列（-t ...z） */
} odspec;

/* GNU od 的字段宽度由类型宽度推出：最大幅度数字位 + 1 个前导空格 */
static int od_spec_width(char kind, int size) {
    if (kind == 'a' || kind == 'c') return 4;
    if (kind == 'd') return size == 1 ? 5 : size == 2 ? 7 : size == 4 ? 12 : 21;
    if (kind == 'u') return size == 1 ? 4 : size == 2 ? 6 : size == 4 ? 11 : 21;
    if (kind == 'o') return size == 1 ? 4 : size == 2 ? 7 : size == 4 ? 12 : 23;
    return size == 1 ? 3 : size == 2 ? 5 : size == 4 ? 9 : 17; /* x */
}

/* 解析一个 -t 类型串（如 "x1"、"c"、"d2"），返回 0 成功 */
static int od_parse_spec(const char *s, odspec *out) {
    static const char kinds[] = "acdoux";
    if (!*s || !strchr(kinds, *s)) return -1;
    if (*s == 'f') return -1;
    out->kind = *s++;
    out->ascii = 0;
    out->size = (out->kind == 'a' || out->kind == 'c') ? 1 : 4;
    if (*s >= '1' && *s <= '8') {
        int n = *s++ - '0';
        if (n != 1 && n != 2 && n != 4 && n != 8) return -1;
        out->size = n;
    } else if (*s == 'C') {
        out->size = 1;
        s++;
    } else if (*s == 'S') {
        out->size = 2;
        s++;
    } else if (*s == 'I') {
        out->size = 4;
        s++;
    } else if (*s == 'L') {
        out->size = 8;
        s++;
    }
    if (*s == 'z') {
        out->ascii = 1;
        s++;
    }
    return *s ? -1 : 0;
}

/* 把 "x1,c" 这样的逗号串拆成若干 spec，返回实际条数，-1 表示语法错 */
static int od_parse_types(const char *list, odspec *specs, int nspec, int max) {
    char buf[64];
    if (strlen(list) >= sizeof buf) return -1;
    strcpy(buf, list);
    char *p = buf;
    while (p && *p) {
        char *comma = strchr(p, ',');
        if (comma) *comma = 0;
        if (nspec >= max) return -1;
        if (od_parse_spec(p, &specs[nspec]) < 0) return -1;
        nspec++;
        p = comma ? comma + 1 : NULL;
    }
    return nspec;
}

static unsigned long long od_word(const unsigned char *p, size_t avail, int size) {
    unsigned long long v = 0;
    for (int k = size - 1; k >= 0; k--) {
        unsigned char b = ((size_t)k < avail) ? p[k] : 0;
        v = (v << 8) | b;
    }
    return v;
}

static const char *od_named(unsigned char c) {
    static const char *names[33] = {
        "nul", "soh", "stx", "etx", "eot", "enq", "ack", "bel", "bs",  "ht",  "nl",
        "vt",  "ff",  "cr",  "so",  "si",  "dle", "dc1", "dc2", "dc3", "dc4", "nak",
        "syn", "etb", "can", "em",  "sub", "esc", "fs",  "gs",  "rs",  "us",  "sp"};
    if (c <= 32) return names[c];
    if (c == 127) return "del";
    return NULL;
}

static void od_field(const odspec *sp, const unsigned char *p, size_t avail, int w) {
    unsigned long long u = od_word(p, avail, sp->size);
    char buf[32];
    switch (sp->kind) {
    case 'a': {
        const char *nm = od_named((unsigned char)u);
        if (nm) {
            snprintf(buf, sizeof buf, "%s", nm);
        } else if (u >= 33 && u < 127) {
            snprintf(buf, sizeof buf, "%c", (int)u);
        } else {
            snprintf(buf, sizeof buf, "%03llo", u);
        }
        outf("%*s", w, buf);
        return;
    }
    case 'c': {
        unsigned char c = (unsigned char)u;
        const char *esc = NULL;
        switch (c) {
        case 0: esc = "\\0"; break;
        case 7: esc = "\\a"; break;
        case 8: esc = "\\b"; break;
        case 9: esc = "\\t"; break;
        case 10: esc = "\\n"; break;
        case 11: esc = "\\v"; break;
        case 12: esc = "\\f"; break;
        case 13: esc = "\\r"; break;
        default: break;
        }
        if (esc) snprintf(buf, sizeof buf, "%s", esc);
        else if (c >= 32 && c < 127) snprintf(buf, sizeof buf, "%c", c);
        else snprintf(buf, sizeof buf, "%03o", c);
        outf("%*s", w, buf);
        return;
    }
    case 'd': {
        long long sv = (sp->size == 1)   ? (long long)(int8_t)u
                       : (sp->size == 2) ? (long long)(int16_t)u
                       : (sp->size == 4) ? (long long)(int32_t)u
                                         : (long long)u;
        outf(" %*lld", w - 1, sv);
        return;
    }
    case 'u': outf(" %*llu", w - 1, u); return;
    case 'o':
    case 'x': {
        /* 八/十六进制自身零填充，多格式共存时再按统一列宽右对齐 */
        int own = od_spec_width(sp->kind, sp->size) - 1;
        if (sp->kind == 'o') snprintf(buf, sizeof buf, "%0*llo", own, u);
        else snprintf(buf, sizeof buf, "%0*llx", own, u);
        outf("%*s", w, buf);
        return;
    }
    }
}

static void od_emit_block(const odspec *specs, int nspec, const unsigned char *blk, size_t n,
                          size_t off, int addr_kind, int base_none) {
    int addrw = (addr_kind == 'x') ? 6 : 7;
    int wmax = 0;
    for (int s = 0; s < nspec; s++) {
        int w = od_spec_width(specs[s].kind, specs[s].size);
        if (w > wmax) wmax = w;
    }
    for (int s = 0; s < nspec; s++) {
        if (!base_none) {
            if (s == 0) {
                if (addr_kind == 'x') outf("%0*llx", addrw, (unsigned long long)off);
                else if (addr_kind == 'd') outf("%0*lld", addrw, (long long)off);
                else outf("%0*llo", addrw, (unsigned long long)off);
            } else {
                for (int k = 0; k < addrw; k++) out(" ");
            }
        }
        int size = specs[s].size;
        int words = (int)((n + (size_t)size - 1) / (size_t)size);
        for (size_t k = 0; k < n; k += (size_t)size) {
            size_t avail = (n - k < (size_t)size) ? n - k : (size_t)size;
            od_field(&specs[s], blk + k, avail, wmax);
        }
        if (specs[s].ascii) {
            /* GNU od 的字符列从固定列开始（地址列 + 16*3 列宽 + 2 个空格） */
            int base = base_none ? 0 : addrw;
            int target = base + 50;
            int printed = base + words * wmax;
            for (; printed < target; printed++) out(" ");
            out(">");
            for (size_t k = 0; k < n; k++) {
                unsigned char c = blk[k];
                if (c == 0) out("\\0");
                else if (c == 7) out("\\a");
                else if (c == 8) out("\\b");
                else if (c == 9) out("\\t");
                else if (c == 10) out("\\n");
                else if (c == 11) out("\\v");
                else if (c == 12) out("\\f");
                else if (c == 13) out("\\r");
                else if (c >= 32 && c < 127) outf("%c", c);
                else outf("\\%03o", c);
            }
            out("<");
        }
        out("\n");
    }
}

static long long od_count(const char *s) {
    char *end = NULL;
    long long v = strtoll(s, &end, 0);
    if (end && *end) {
        long long mul = 1;
        if (*end == 'b') mul = 512;
        else if (*end == 'k' || *end == 'K') mul = 1024;
        else if (*end == 'm' || *end == 'M') mul = 1024 * 1024;
        if (mul > 1) v *= mul;
    }
    return v;
}

/* od — 八进制转储。
 * 用法：od [-A 进制] [-t 类型] [文件...]
 * 要点：默认八进制双字节。
 */
int applet_od(int argc, char **argv) {
    odspec specs[8];
    int nspec = 0, addr_none = 0, collapse = 1;
    char addr_kind = 'o';
    long long skip = 0, limit = -1;
    int i = 1;
    for (; i < argc; i++) {
        const char *a = argv[i];
        if (a[0] != '-' || !a[1] || strcmp(a, "--") == 0) {
            if (strcmp(a, "--") == 0) i++;
            break;
        }
        int handled = 1;
        for (const char *p = a + 1; *p && handled; p++) {
            switch (*p) {
            case 'A': {
                const char *v = p[1] ? p + 1 : (i + 1 < argc ? argv[++i] : NULL);
                if (!v) { errf("od: option requires an argument -- 'A'\n"); return 1; }
                if (*v == 'n') addr_none = 1;
                else if (*v == 'x') addr_kind = 'x';
                else if (*v == 'd') addr_kind = 'd';
                else addr_kind = 'o';
                p = v + strlen(v) - 1;
                break;
            }
            case 'j':
            case 'N': {
                char opt = *p;
                const char *v = p[1] ? p + 1 : (i + 1 < argc ? argv[++i] : NULL);
                if (!v) { errf("od: option requires an argument -- '%c'\n", opt); return 1; }
                if (opt == 'j') skip = od_count(v);
                else limit = od_count(v);
                p = v + strlen(v) - 1;
                break;
            }
            case 't': {
                const char *v = p[1] ? p + 1 : (i + 1 < argc ? argv[++i] : NULL);
                if (!v) { errf("od: option requires an argument -- 't'\n"); return 1; }
                int got = od_parse_types(v, specs, nspec, 8);
                if (got < 0) { errf("od: invalid type string '%s'\n", v); return 1; }
                nspec = got;
                p = v + strlen(v) - 1;
                break;
            }
            case 'v': collapse = 0; break;
            case 'a': case 'b': case 'c': case 'd': case 'h': case 'i': case 'l':
            case 'o': case 's': case 'x': {
                /* 历史简写：-a -b -c -d -h -i -l -o -s -x */
                odspec one;
                one.kind = (*p == 'b') ? 'o' : (*p == 'h') ? 'x' : (*p == 'd') ? 'u' : (*p == 'i') ? 'd'
                          : (*p == 'l') ? 'd' : (*p == 's') ? 'd' : *p;
                one.size = (*p == 'a' || *p == 'c' || *p == 'b') ? 1
                           : (*p == 'h' || *p == 'o' || *p == 'd' || *p == 's') ? 2
                           : (*p == 'i') ? 4
                           : 8; /* -l 是 8 字节整型 */
                one.ascii = 0;
                if (nspec >= 8) { errf("od: too many output formats\n"); return 1; }
                specs[nspec++] = one;
                break;
            }
            case 'f':
                errf("od: floating point formats are not supported\n");
                return 1;
            default:
                errf("od: invalid option -- '%c'\n", *p);
                return 1;
            }
        }
    }
    if (nspec == 0) {
        specs[0].kind = 'o';
        specs[0].size = 2; /* GNU 默认 -t o2 */
        nspec = 1;
    }
    const char *path = (i < argc) ? argv[i] : "-";
    HANDLE h;
    if (fs_open_read(path, &h) < 0) {
        errf("od: %s: %s\n", path, ws_strerror());
        return 1;
    }
    strbuf sb;
    sb_init(&sb);
    fs_read_all(h, &sb);
    if (h != ws_io->in) fs_close(h);
    size_t total = sb.len;
    if (skip > 0) {
        if ((size_t)skip >= total) total = 0;
        else {
            memmove(sb.data, sb.data + skip, total - (size_t)skip);
            total -= (size_t)skip;
        }
    }
    if (limit >= 0 && (size_t)limit < total) total = (size_t)limit;
    const unsigned char *base = (const unsigned char *)(sb.data ? sb.data : "");
    unsigned char prev[16];
    int have_prev = 0, star_shown = 0;
    for (size_t off = 0; off < total; off += 16) {
        size_t n = total - off;
        if (n > 16) n = 16;
        if (collapse && n == 16 && have_prev && memcmp(prev, base + off, 16) == 0) {
            if (!star_shown) out("*\n");
            star_shown = 1;
            continue;
        }
        if (n == 16) {
            memcpy(prev, base + off, 16);
            have_prev = 1;
        } else {
            have_prev = 0;
        }
        star_shown = 0;
        od_emit_block(specs, nspec, base + off, n, off + (size_t)skip, addr_kind, addr_none);
    }
    if (!addr_none) {
        unsigned long long fin = (unsigned long long)(total + (size_t)skip);
        if (addr_kind == 'x') outf("%0*llx\n", 6, fin);
        else if (addr_kind == 'd') outf("%0*lld\n", 7, (long long)fin);
        else outf("%0*llo\n", 7, fin);
    }
    sb_free(&sb);
    return 0;
}

/* ------------------------------------------------------------------- xxd */

static int xxd_hexval(int c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* xxd — 十六进制转储或还原。
 * 用法：xxd [-r] [文件...]
 * 要点：默认 16 字节一行。
 */
int applet_xxd(int argc, char **argv) {
    int reverse = 0, plain = 0, cols = 16, upper = 0, group = 2;
    int c_include = 0;
    long long limit = -1, seek = 0;
    int seek_rel = 0;
    int i = 1;
    for (; i < argc; i++) {
        const char *a = argv[i];
        if (a[0] != '-' || !a[1]) break;
        if (strcmp(a, "--") == 0) {
            i++;
            break;
        }
        if (strcmp(a, "-r") == 0) {
            reverse = 1;
            continue;
        }
        if (strcmp(a, "-p") == 0) {
            plain = 1;
            continue;
        }
        if (strcmp(a, "-u") == 0) {
            upper = 1;
            continue;
        }
        if (strcmp(a, "-i") == 0) {
            c_include = 1;
            continue;
        }
        if (a[1] == 'c' || a[1] == 'l' || a[1] == 's' || a[1] == 'g' || a[1] == 'o') {
            char opt = a[1];
            const char *v = a[2] ? a + 2 : (i + 1 < argc ? argv[++i] : NULL);
            if (!v) {
                errf("xxd: option requires an argument -- '%c'\n", opt);
                return 1;
            }
            if (opt == 'c') cols = atoi(v);
            else if (opt == 'g') group = atoi(v);
            else if (opt == 'l') limit = atoll(v);
            else if (opt == 's') {
                if (*v == '-') {
                    seek_rel = 1;
                    seek = atoll(v + 1);
                } else if (*v == '+') {
                    seek = atoll(v + 1);
                } else {
                    seek = atoll(v);
                }
            } else if (opt == 'o') {
                seek = atoll(v); /* 老写法：-o 偏移 */
            }
            continue;
        }
        errf("xxd: invalid option -- '%s'\n", a + 1);
        return 1;
    }
    if (cols <= 0 || cols > 256) {
        errf("xxd: invalid number of columns (max. 256)\n");
        return 1;
    }
    if (group <= 0) group = 1;
    const char *path = (i < argc) ? argv[i] : "-";
    strbuf sb;
    sb_init(&sb);
    {
        HANDLE h;
        if (fs_open_read(path, &h) < 0) {
            errf("xxd: %s: %s\n", path, ws_strerror());
            sb_free(&sb);
            return 1;
        }
        fs_read_all(h, &sb);
        if (h != ws_io->in) fs_close(h);
    }
    /* -s：正数从头偏移，-s -N 取末尾 N 字节 */
    size_t begin = 0;
    if (seek > 0) {
        if (!seek_rel) begin = (size_t)seek < sb.len ? (size_t)seek : sb.len;
        else begin = (size_t)seek < sb.len ? sb.len - (size_t)seek : 0;
    }
    size_t len = sb.len - begin;
    if (limit >= 0 && (size_t)limit < len) len = (size_t)limit;
    if (c_include) {
        /* vim xxd -i：C 语言数组形式，标准输出只有缩进的字节，文件输入带变量头 */
        int from_file = strcmp(path, "-") != 0;
        char varname[256];
        varname[0] = 0;
        if (from_file) {
            const char *base = path;
            for (const char *q = path; *q; q++)
                if (*q == '/' || *q == '\\') base = q + 1;
            size_t vi = 0;
            for (; base[vi] && vi + 1 < sizeof varname; vi++) {
                unsigned char c = (unsigned char)base[vi];
                varname[vi] = (isalnum(c) || c == '_') ? (char)c : '_';
            }
            varname[vi] = 0;
            outf("unsigned char %s[] = {\n", varname);
        }
        const unsigned char *bytes = (const unsigned char *)sb.data + begin;
        for (size_t k = 0; k < len; k++) {
            if (k % 12 == 0) out("  ");
            outf("0x%02x", bytes[k]);
            if (k + 1 < len) out(",");
            if (k % 12 == 11 || k + 1 == len) out("\n");
            else out(" ");
        }
        if (from_file) outf("};\nunsigned int %s_len = %llu;\n", varname, (unsigned long long)len);
        sb_free(&sb);
        return 0;
    }
    if (reverse) {
        strbuf raw;
        sb_init(&raw);
        int hi = -1;
        int seen_colon = plain ? 1 : 0; /* -p output has no offset column */
        int in_ascii = 0; /* past the double space that starts the text column */
        for (size_t k = 0; k < sb.len; k++) {
            int c = (unsigned char)sb.data[k];
            if (c == '\n') {
                hi = -1;
                seen_colon = plain ? 1 : 0;
                in_ascii = 0;
                continue;
            }
            if (!seen_colon) {
                if (c == ':') seen_colon = 1;
                continue;
            }
            if (in_ascii) continue; /* skip the printable column, keep decoding later lines */
            if (!plain && c == ' ') {
                if (k + 1 < sb.len && sb.data[k + 1] == ' ') in_ascii = 1;
                continue;
            }
            int v = xxd_hexval(c);
            if (v < 0) continue;
            if (hi < 0) hi = v;
            else {
                sb_addc(&raw, (char)((hi << 4) | v));
                hi = -1;
            }
        }
        io_write(ws_io, 0, raw.data ? raw.data : "", raw.len);
        sb_free(&raw);
        sb_free(&sb);
        return 0;
    }
    const char *hexfmt = upper ? "%02X" : "%02x";
    for (size_t off = 0; off < len; off += (size_t)cols) {
        size_t n = len - off;
        if ((int)n > cols) n = (size_t)cols;
        const unsigned char *row = (const unsigned char *)sb.data + begin + off;
        if (plain) {
            for (size_t k = 0; k < n; k++) outf(hexfmt, row[k]);
        } else {
            outf("%08llx: ", (unsigned long long)(begin + off));
            for (size_t k = 0; k < (size_t)cols; k++) {
                if (k < n) outf(hexfmt, row[k]);
                else out("  ");
                if ((int)(k + 1) % group == 0) out(" ");
            }
            out(" ");
            for (size_t k = 0; k < n; k++) {
                unsigned char c = row[k];
                outf("%c", (c >= 32 && c < 127) ? c : '.');
            }
        }
        out("\n");
    }
    sb_free(&sb);
    return 0;
}

/* ----------------------------------------------------------------- base64 */

static const char b64chars[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

/* base64 — Base64 编解码。
 * 用法：base64 [-d] [文件...]
 * 要点：默认按 76 列折行；-d 解码时忽略空白。
 */
int applet_base64(int argc, char **argv) {
    int decode = 0, wrap = 76, ignore_garbage = 0;
    int i = 1;
    for (; i < argc; i++) {
        if (strcmp(argv[i], "--decode") == 0) {
            decode = 1;
            continue;
        }
        if (strcmp(argv[i], "-w") == 0 && i + 1 < argc) {
            wrap = atoi(argv[++i]);
            continue;
        }
        if (argv[i][0] == '-' && argv[i][1]) {
            if (strncmp(argv[i], "-w", 2) == 0 && argv[i][2]) {
                wrap = atoi(argv[i] + 2);
                continue;
            }
            int okopt = 1;
            for (const char *p = argv[i] + 1; *p; p++) {
                if (*p == 'd') decode = 1;
                else if (*p == 'i') ignore_garbage = 1;
                else okopt = 0;
            }
            if (!okopt) continue;
            continue;
        }
        break;
    }
    strbuf in;
    sb_init(&in);
    if (i < argc) {
        HANDLE h;
        if (fs_open_read(argv[i], &h) < 0) {
            errf("base64: %s: %s\n", argv[i], ws_strerror());
            sb_free(&in);
            return 1;
        }
        fs_read_all(h, &in);
        if (h != ws_io->in) fs_close(h);
    } else {
        read_stdin_all(&in);
    }
    if (decode) {
        strbuf outb;
        sb_init(&outb);
        int quad[4], qn = 0, bad = 0, stopped = 0;
        for (size_t k = 0; k < in.len && !stopped; k++) {
            int c = (unsigned char)in.data[k];
            /* GNU base64 -d 只忽略换行；空格/制表符等属于非法输入 */
            if (c == '\n') continue;
            if (c == '=') {
                if (qn < 2 && !ignore_garbage) bad = 1; /* 填充只能出现在第三、四位 */
                if (ignore_garbage && qn < 2) continue;
                quad[qn++] = -2;
            } else {
                const char *pos = c ? strchr(b64chars, c) : NULL;
                if (!pos) {
                    if (!ignore_garbage) {
                        /* 报错前先吐出已凑够位数的部分字节，与 GNU 一致 */
                        if (qn > 1) {
                            unsigned long v = 0;
                            for (int q = 0; q < 4; q++)
                                v = (v << 6) | (unsigned long)((q < qn && quad[q] >= 0) ? quad[q] : 0);
                            sb_addc(&outb, (char)((v >> 16) & 0xFF));
                            if (qn > 2) sb_addc(&outb, (char)((v >> 8) & 0xFF));
                        }
                        qn = 0;
                        bad = 1;
                        stopped = 1;
                        break;
                    }
                    continue;
                }
                quad[qn++] = (int)(pos - b64chars);
            }
            if (qn == 4) {
                unsigned long v = 0;
                for (int q = 0; q < 4; q++) v = (v << 6) | (unsigned long)(quad[q] < 0 ? 0 : quad[q]);
                sb_addc(&outb, (char)((v >> 16) & 0xFF));
                if (quad[2] != -2) sb_addc(&outb, (char)((v >> 8) & 0xFF));
                if (quad[3] != -2) sb_addc(&outb, (char)(v & 0xFF));
                qn = 0;
            }
        }
        if (!stopped && qn != 0) {
            /* 末尾残组：GNU 先吐出能还原的字节，再报 invalid input */
            if (qn > 1) {
                unsigned long v = 0;
                for (int q = 0; q < 4; q++)
                    v = (v << 6) | (unsigned long)((q < qn && quad[q] >= 0) ? quad[q] : 0);
                sb_addc(&outb, (char)((v >> 16) & 0xFF));
                if (qn > 2) sb_addc(&outb, (char)((v >> 8) & 0xFF));
            }
            bad = 1;
        }
        io_write(ws_io, 0, outb.data ? outb.data : "", outb.len);
        sb_free(&outb);
        if (bad) {
            errf("base64: invalid input\n");
            sb_free(&in);
            return 1;
        }
    } else {
        strbuf outb;
        sb_init(&outb);
        int col = 0;
        for (size_t k = 0; k < in.len; k += 3) {
            size_t n = in.len - k;
            if (n > 3) n = 3;
            unsigned long v = (unsigned long)(unsigned char)in.data[k] << 16;
            if (n > 1) v |= (unsigned long)(unsigned char)in.data[k + 1] << 8;
            if (n > 2) v |= (unsigned long)(unsigned char)in.data[k + 2];
            char q[4];
            q[0] = b64chars[(v >> 18) & 63];
            q[1] = b64chars[(v >> 12) & 63];
            q[2] = (n > 1) ? b64chars[(v >> 6) & 63] : '=';
            q[3] = (n > 2) ? b64chars[v & 63] : '=';
            for (int x = 0; x < 4; x++) {
                sb_addc(&outb, q[x]);
                col++;
                if (wrap > 0 && col >= wrap) {
                    sb_addc(&outb, '\n');
                    col = 0;
                }
            }
        }
        if (col > 0 && wrap > 0) sb_addc(&outb, '\n');
        io_write(ws_io, 0, outb.data ? outb.data : "", outb.len);
        sb_free(&outb);
    }
    sb_free(&in);
    return 0;
}

/* ------------------------------------------------------------------ cksum */

static uint32_t crc_table[256];
static int crc_ready = 0;

static void crc_init(void) {
    for (uint32_t i = 0; i < 256; i++) {
        uint32_t c = i << 24;
        for (int k = 0; k < 8; k++) c = (c & 0x80000000u) ? (c << 1) ^ 0x04C11DB7u : (c << 1);
        crc_table[i] = c;
    }
    crc_ready = 1;
}

/* cksum — CRC32 校验。
 * 用法：cksum [文件...]
 * 要点：输出 CRC、字节数、文件名，算法与 POSIX cksum 一致。
 */
int applet_cksum(int argc, char **argv) {
    int i = 1;
    for (; i < argc; i++)
        if (argv[i][0] != '-' || !argv[i][1]) break;
    if (!crc_ready) crc_init();
    int status = 0;
    int any = 0;
    for (; i < argc || !any; i++) {
        int from_stdin = (i >= argc);
        const char *path = from_stdin ? "-" : argv[i];
        any = 1;
        HANDLE h;
        if (fs_open_read(path, &h) < 0) {
            errf("cksum: %s: %s\n", path, ws_strerror());
            status = 1;
            if (i >= argc) break;
            continue;
        }
        strbuf sb;
        sb_init(&sb);
        fs_read_all(h, &sb);
        if (h != ws_io->in) fs_close(h);
        uint32_t crc = 0;
        for (size_t k = 0; k < sb.len; k++)
            crc = (crc << 8) ^ crc_table[((crc >> 24) ^ (unsigned char)sb.data[k]) & 0xFF];
        unsigned long long len = sb.len;
        while (len) {
            crc = (crc << 8) ^ crc_table[((crc >> 24) ^ (unsigned)(len & 0xFF)) & 0xFF];
            len >>= 8;
        }
        crc = ~crc;
        /* GNU 只在真有文件参数时打印文件名；标准输入只有两列 */
        if (from_stdin) outf("%lu %llu\n", (unsigned long)crc, (unsigned long long)sb.len);
        else outf("%lu %llu %s\n", (unsigned long)crc, (unsigned long long)sb.len, path);
        sb_free(&sb);
        if (i >= argc) break;
    }
    return status;
}

/* cmp — 逐字节比较两个文件。
 * 用法：cmp [-l] [-s] 文件1 文件2
 * 要点：相同返回 0，不同返回 1，出错返回 2。
 */

static void cmp_show_char(char *buf, size_t cap, unsigned char c) {
    if (c >= 32 && c < 127) snprintf(buf, cap, "%c", c);
    else if (c < 32) snprintf(buf, cap, "^%c", c + 64);
    else if (c == 127) snprintf(buf, cap, "^?");
    else if (c >= 160) snprintf(buf, cap, "M-%c", c - 128);
    else snprintf(buf, cap, "M-^%c", c - 128 + 64);
}

int applet_cmp(int argc, char **argv) {
    int silent = 0, verbose = 0, brief = 0;
    long skip1 = 0, skip2 = 0, limit = -1;
    int i = 1;
    for (; i < argc; i++) {
        if (argv[i][0] != '-' || !argv[i][1]) break;
        if (strcmp(argv[i], "--") == 0) { i++; break; }
        if (strncmp(argv[i], "-i", 2) == 0 || strncmp(argv[i], "-n", 2) == 0) {
            char which = argv[i][1];
            const char *v = argv[i][2] ? argv[i] + 2 : (i + 1 < argc ? argv[++i] : NULL);
            if (!v) {
                errf("cmp: option requires an argument -- '%c'\n", which);
                return 2;
            }
            if (which == 'n') {
                limit = strtol(v, NULL, 10);
                if (limit < 0) limit = 0;
            } else {
                const char *colon = strchr(v, ':');
                skip1 = strtol(v, NULL, 10);
                if (colon) skip2 = strtol(colon + 1, NULL, 10);
                else skip2 = skip1;
                if (skip1 < 0) skip1 = 0;
                if (skip2 < 0) skip2 = 0;
            }
            continue;
        }
        for (const char *p = argv[i] + 1; *p; p++) {
            if (*p == 's') silent = 1;
            else if (*p == 'l') verbose = 1;
            else if (*p == 'b') brief = 1;
            else {
                errf("cmp: invalid option -- '%c'\n", *p);
                return 2;
            }
        }
    }
    if (argc - i < 2) {
        errf("cmp: missing operand\n");
        return 2;
    }
    HANDLE h1, h2;
    if (fs_open_read(argv[i], &h1) < 0) {
        errf("cmp: %s: %s\n", argv[i], ws_strerror());
        return 2;
    }
    if (fs_open_read(argv[i + 1], &h2) < 0) {
        errf("cmp: %s: %s\n", argv[i + 1], ws_strerror());
        if (h1 != ws_io->in) fs_close(h1);
        return 2;
    }
    strbuf a, b;
    sb_init(&a);
    sb_init(&b);
    fs_read_all(h1, &a);
    fs_read_all(h2, &b);
    if (h1 != ws_io->in) fs_close(h1);
    if (h2 != ws_io->in) fs_close(h2);
    if ((size_t)skip1 > a.len) skip1 = (long)a.len;
    if ((size_t)skip2 > b.len) skip2 = (long)b.len;
    const char *pa = a.data ? a.data + skip1 : "";
    const char *pb = b.data ? b.data + skip2 : "";
    size_t la = a.len - (size_t)skip1, lb = b.len - (size_t)skip2;
    size_t n = la < lb ? la : lb;
    if (limit >= 0 && (size_t)limit < n) n = (size_t)limit;
    int diff = 0;
    for (size_t k = 0; k < n; k++) {
        if (pa[k] != pb[k]) {
            diff = 1;
            if (!silent) {
                if (verbose) {
                    outf("%zu %3o %3o\n", k + 1, (unsigned char)pa[k], (unsigned char)pb[k]);
                } else if (brief) {
                    size_t line = 1;
                    for (size_t q = 0; q < k; q++)
                        if (pa[q] == '\n') line++;
                    char sa[16], sbuf[16];
                    cmp_show_char(sa, sizeof(sa), (unsigned char)pa[k]);
                    cmp_show_char(sbuf, sizeof(sbuf), (unsigned char)pb[k]);
                    outf("%s %s differ: byte %zu, line %zu is %3o %s %3o %s\n", argv[i],
                         argv[i + 1], k + 1, line, (unsigned char)pa[k], sa,
                         (unsigned char)pb[k], sbuf);
                    break;
                } else {
                    outf("%s %s differ: char %zu, line ", argv[i], argv[i + 1], k + 1);
                    size_t line = 1;
                    for (size_t q = 0; q < k; q++)
                        if (pa[q] == '\n') line++;
                    outf("%zu\n", line);
                    break;
                }
            }
        }
    }
    if (!diff && limit < 0 && la != lb) {
        size_t na = la, nb = lb;
        diff = 1;
        if (!silent) {
            if (verbose && na > n) {
                for (size_t k = n; k < na; k++)
                    outf("%zu %3o\n", k + 1, (unsigned char)pa[k]);
            } else if (verbose) {
                for (size_t k = n; k < nb; k++)
                    outf("%zu      %3o\n", k + 1, (unsigned char)pb[k]);
            }
            if (verbose) {
                /* -l 时不带行号 */
                errf("cmp: EOF on '%s' after byte %zu\n",
                     na < nb ? argv[i] : argv[i + 1], n);
            } else {
                /* GNU：cmp: EOF on 'f1' after byte 3, in line 1 */
                const char *shortp = (na < nb) ? pa : pb;
                const char *sn = (na < nb) ? argv[i] : argv[i + 1];
                size_t line = 1;
                for (size_t q = 0; q < n; q++)
                    if (shortp[q] == '\n') line++;
                errf("cmp: EOF on '%s' after byte %zu, in line %zu\n", sn, n, line);
            }
        }
    }
    sb_free(&a);
    sb_free(&b);
    return diff ? 1 : 0;
}

/* ------------------------------------------------------------------- diff */

typedef struct {
    char type; /* ' ', '-', '+' */
    int ai, bi;
} diffop;

/* diff 的文件头时间戳：GNU 是 "YYYY-MM-DD HH:MM:SS.nnnnnnnnn +ZZZZ" */
static void diff_stamp(const char *path, strbuf *b) {
    wchar_t *w = path_to_win(path);
    WIN32_FILE_ATTRIBUTE_DATA fad;
    BOOL ok = GetFileAttributesExW(w, GetFileExInfoStandard, &fad);
    xfree(w);
    if (!ok) return;
    ULARGE_INTEGER u;
    u.LowPart = fad.ftLastWriteTime.dwLowDateTime;
    u.HighPart = fad.ftLastWriteTime.dwHighDateTime;
    long long secs = (long long)(u.QuadPart / 10000000ULL) - 11644473600LL;
    int nsec = (int)((u.QuadPart % 10000000ULL) * 100);
    time_t t = (time_t)secs;
    struct tm tmv;
    if (ws_localtime(&tmv, &t) != 0) return;
    long off = 0;
    TIME_ZONE_INFORMATION tzi;
    DWORD r = GetTimeZoneInformation(&tzi);
    if (r != TIME_ZONE_ID_INVALID)
        off = -(tzi.Bias + (r == TIME_ZONE_ID_DAYLIGHT ? tzi.DaylightBias : tzi.StandardBias)) * 60;
    char sign = off < 0 ? '-' : '+';
    long ao = off < 0 ? -off : off;
    sb_printf(b, "%04d-%02d-%02d %02d:%02d:%02d.%09d %c%02ld%02ld", tmv.tm_year + 1900,
              tmv.tm_mon + 1, tmv.tm_mday, tmv.tm_hour, tmv.tm_min, tmv.tm_sec, nsec, sign,
              ao / 3600, (ao % 3600) / 60);
}

static void diff_file_hdr(const char *mark, const char *name) {
    strbuf st;
    sb_init(&st);
    diff_stamp(name, &st);
    if (st.len) outf("%s %s\t%s\n", mark, name, sb_cstr(&st));
    else outf("%s %s\n", mark, name);
    sb_free(&st);
}

/* context format (-c) prints the mtime in ctime style: `Sun Dec 13 09:04:05 2026` */
static void diff_stamp_ctime(const char *path, strbuf *b) {
    wchar_t *w = path_to_win(path);
    WIN32_FILE_ATTRIBUTE_DATA fad;
    BOOL ok = GetFileAttributesExW(w, GetFileExInfoStandard, &fad);
    xfree(w);
    if (!ok) return;
    static const char *const wday[] = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
    static const char *const mon[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                      "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
    ULARGE_INTEGER u;
    u.LowPart = fad.ftLastWriteTime.dwLowDateTime;
    u.HighPart = fad.ftLastWriteTime.dwHighDateTime;
    long long secs = (long long)(u.QuadPart / 10000000ULL) - 11644473600LL;
    time_t t = (time_t)secs;
    struct tm tmv;
    if (ws_localtime(&tmv, &t) != 0) return;
    int wd = tmv.tm_wday, mo = tmv.tm_mon;
    if (wd < 0 || wd > 6 || mo < 0 || mo > 11) return;
    sb_printf(b, "%s %s %2d %02d:%02d:%02d %04d", wday[wd], mon[mo], tmv.tm_mday, tmv.tm_hour,
              tmv.tm_min, tmv.tm_sec, tmv.tm_year + 1900);
}

static void diff_file_hdr_ctime(const char *mark, const char *name) {
    strbuf st;
    sb_init(&st);
    diff_stamp_ctime(name, &st);
    if (st.len) outf("%s %s\t%s\n", mark, name, sb_cstr(&st));
    else outf("%s %s\n", mark, name);
    sb_free(&st);
}

static void diff_range(const char *mark, int from, int count, const char *tail) {
    if (count > 1) outf("%s %d,%d %s\n", mark, from, from + count - 1, tail);
    else outf("%s %d %s\n", mark, from, tail);
}

static int diff_text_eq(strvec *A, size_t ai, size_t n, int no_nl_a,
                        strvec *B, size_t bi, size_t m, int no_nl_b, int icase,
                        int ignore_ws) {
    int has_nl_a = !(no_nl_a && ai + 1 == n);
    int has_nl_b = !(no_nl_b && bi + 1 == m);
    if (has_nl_a != has_nl_b) return 0;
    if (ignore_ws) {
        const char *x = A->items[ai], *y = B->items[bi];
        for (;;) {
            while (*x && isspace((unsigned char)*x)) x++;
            while (*y && isspace((unsigned char)*y)) y++;
            if (!*x || !*y) break;
            int xc = (unsigned char)*x, yc = (unsigned char)*y;
            if (icase) { xc = tolower(xc); yc = tolower(yc); }
            if (xc != yc) return 0;
            x++;
            y++;
        }
        return *x == '\0' && *y == '\0';
    }
    return icase ? (ws_strcasecmp(A->items[ai], B->items[bi]) == 0)
                 : (strcmp(A->items[ai], B->items[bi]) == 0);
}

static int diff_line_blank(const char *s) {
    /* GNU diff -B 只把完全空的行当作 blank；只含空格的行仍算有内容 */
    return *s == '\0';
}

static int diff_block_blank(const strvec *A, const strvec *B, const diffop *ops,
                            size_t start, size_t end) {
    for (size_t q = start; q < end; q++) {
        if (ops[q].type == '-' && !diff_line_blank(A->items[ops[q].ai])) return 0;
        if (ops[q].type == '+' && !diff_line_blank(B->items[ops[q].bi])) return 0;
    }
    return 1;
}

/* 输出一行 diff 内容；如果这一行是原文件末尾且原文件没有换行，补 GNU 的标记 */
static void diff_emit_marked(const char *prefix, const char *line, int no_nl) {
    outf("%s%s\n", prefix, line);
    if (no_nl) out("\\ No newline at end of file\n");
}

/* -c 的上下文格式：整个改动块用 ! 标，纯增/删用 + / - */
static void diff_emit_context(strvec *A, strvec *B, diffop *ops, size_t nops,
                              size_t n, size_t m, int no_nl_a, int no_nl_b) {
    size_t k = 0;
    while (k < nops) {
        if (ops[k].type == ' ') {
            k++;
            continue;
        }
        size_t first = k, last = k, scan = k;
        while (scan < nops) {
            if (ops[scan].type != ' ') {
                last = scan;
                scan++;
                continue;
            }
            size_t gap = 0;
            while (scan + gap < nops && ops[scan + gap].type == ' ') gap++;
            if (gap > 6 || scan + gap >= nops) break;
            scan += gap;
        }
        size_t hs = first > 3 ? first - 3 : 0;
        size_t he = last + 3 < nops ? last + 3 : nops - 1;
        int astart = ops[hs].ai, bstart = ops[hs].bi;
        int acount = 0, bcount = 0, nd = 0, ni = 0;
        for (size_t q = hs; q <= he; q++) {
            if (ops[q].type != '+') acount++;
            if (ops[q].type != '-') bcount++;
            if (ops[q].type == '-') nd++;
            if (ops[q].type == '+') ni++;
        }
        int both = (nd > 0 && ni > 0);
        out("***************\n");
        diff_range("***", acount ? astart + 1 : astart, acount, "****");
        for (size_t q = nd ? hs : he + 1; q <= he; q++) {
            if (ops[q].type == '+') continue;
            const char *pfx = ops[q].type == '-' ? (both ? "! " : "- ") : "  ";
            diff_emit_marked(pfx, A->items[ops[q].ai],
                             no_nl_a && (size_t)ops[q].ai + 1 == n);
        }
        diff_range("---", bcount ? bstart + 1 : bstart, bcount, "----");
        for (size_t q = ni ? hs : he + 1; q <= he; q++) {
            if (ops[q].type == '-') continue;
            const char *pfx = ops[q].type == '+' ? (both ? "! " : "+ ") : "  ";
            diff_emit_marked(pfx, B->items[ops[q].bi],
                             no_nl_b && (size_t)ops[q].bi + 1 == m);
        }
        k = he + 1;
    }
}

static int diff_emit(const char *na, const char *nb, strvec *A, strvec *B, diffop *ops, size_t nops,
                     int mode, size_t n, size_t m, int no_nl_a, int no_nl_b, int ignore_blank) {
    if (mode == 2) {
        diff_file_hdr_ctime("***", na);
        diff_file_hdr_ctime("---", nb);
        diff_emit_context(A, B, ops, nops, n, m, no_nl_a, no_nl_b);
        return 0;
    }
    if (mode != 1) {
        size_t k = 0;
        while (k < nops) {
            if (ops[k].type == ' ') {
                k++;
                continue;
            }
            size_t start = k;
            while (k < nops && ops[k].type != ' ')
                k++;
            size_t end = k;
            if (ignore_blank && diff_block_blank(A, B, ops, start, end)) continue;
            int a1 = ops[start].ai, b1 = ops[start].bi;
            int alast = a1, blast = b1, nd = 0, ni = 0;
            for (size_t q = start; q < end; q++) {
                if (ops[q].type == '-') {
                    nd++;
                    alast = ops[q].ai;
                } else {
                    ni++;
                    blast = ops[q].bi;
                }
            }
            if (nd && ni) {
                if (nd == 1 && ni == 1) outf("%dc%d\n", a1 + 1, b1 + 1);
                else outf("%d,%dc%d,%d\n", a1 + 1, alast + 1, b1 + 1, blast + 1);
            } else if (nd) {
                if (nd == 1) outf("%dd%d\n", a1 + 1, b1);
                else outf("%d,%dd%d\n", a1 + 1, alast + 1, b1);
            } else {
                if (ni == 1) outf("%da%d\n", a1, b1 + 1);
                else outf("%da%d,%d\n", a1, b1 + 1, blast + 1);
            }
            for (size_t q = start; q < end; q++)
                if (ops[q].type == '-')
                    diff_emit_marked("< ", A->items[ops[q].ai],
                                     no_nl_a && (size_t)ops[q].ai + 1 == n);
            if (nd && ni) out("---\n");
            for (size_t q = start; q < end; q++)
                if (ops[q].type == '+')
                    diff_emit_marked("> ", B->items[ops[q].bi],
                                     no_nl_b && (size_t)ops[q].bi + 1 == m);
        }
        return 0;
    }
    /* unified */
    diff_file_hdr("---", na);
    diff_file_hdr("+++", nb);
    size_t k = 0;
    while (k < nops) {
        if (ops[k].type == ' ') {
            k++;
            continue;
        }
        size_t first = k;
        size_t last = k;
        size_t scan = k;
        while (scan < nops) {
            if (ops[scan].type != ' ') {
                last = scan;
                scan++;
                continue;
            }
            size_t gap = 0;
            while (scan + gap < nops && ops[scan + gap].type == ' ') gap++;
            if (gap > 6 || scan + gap >= nops) break;
            scan += gap;
        }
        size_t hs = first > 3 ? first - 3 : 0;
        size_t he = last + 3 < nops ? last + 3 : nops - 1;
        int astart = ops[hs].ai, bstart = ops[hs].bi;
        int acount = 0, bcount = 0;
        for (size_t q = hs; q <= he; q++) {
            if (ops[q].type != '+') acount++;
            if (ops[q].type != '-') bcount++;
        }
        int afrom = acount ? astart + 1 : astart;
        int bfrom = bcount ? bstart + 1 : bstart;
        if (acount == 1 && bcount == 1) outf("@@ -%d +%d @@\n", afrom, bfrom);
        else if (acount == 1) outf("@@ -%d +%d,%d @@\n", afrom, bfrom, bcount);
        else if (bcount == 1) outf("@@ -%d,%d +%d @@\n", afrom, acount, bfrom);
        else outf("@@ -%d,%d +%d,%d @@\n", afrom, acount, bfrom, bcount);
        for (size_t q = hs; q <= he; q++) {
            char c = ops[q].type;
            const char *line = (c == '+') ? B->items[ops[q].bi] : A->items[ops[q].ai];
            int no_nl = (c == '+') ? (no_nl_b && (size_t)ops[q].bi + 1 == m)
                                   : (no_nl_a && (size_t)ops[q].ai + 1 == n);
            char pfx[3] = {c, 0, 0};
            diff_emit_marked(pfx, line, no_nl);
        }
        k = he + 1;
    }
    return 0;
}

/* diff — 行级比较两个文件。
 * 用法：diff [-u] 文件1 文件2
 * 要点：实现常用子集，不保证 hunk 边界与 GNU 逐字节相同。
 */
int applet_diff(int argc, char **argv);

static int diff_files_same_bytes(const char *a, const char *b) {
    HANDLE h1, h2;
    if (fs_open_read(a, &h1) < 0) return 0;
    if (fs_open_read(b, &h2) < 0) {
        if (h1 != ws_io->in) fs_close(h1);
        return 0;
    }
    strbuf sa, sb;
    sb_init(&sa);
    sb_init(&sb);
    fs_read_all(h1, &sa);
    fs_read_all(h2, &sb);
    if (h1 != ws_io->in) fs_close(h1);
    if (h2 != ws_io->in) fs_close(h2);
    int same = sa.len == sb.len && (sa.len == 0 || memcmp(sa.data, sb.data, sa.len) == 0);
    sb_free(&sa);
    sb_free(&sb);
    return same;
}

static int diff_invoke(const char *optletters, const char *a, const char *b) {
    char optbuf[40];
    char *av[5];
    int ac = 0;
    av[ac++] = (char *)"diff";
    if (optletters && *optletters) {
        optbuf[0] = '-';
        snprintf(optbuf + 1, sizeof(optbuf) - 1, "%s", optletters);
        av[ac++] = optbuf;
    }
    av[ac++] = (char *)a;
    av[ac++] = (char *)b;
    av[ac] = NULL;
    return applet_diff(ac, av);
}

static int diff_name_cmp(const void *a, const void *b) {
    return strcmp(*(const char *const *)a, *(const char *const *)b);
}

static int diff_recursive(const char *da, const char *db, const char *optletters, int new_file) {
    int status = 0;
    diriter it;
    direntry e;
    strvec names;
    sv_init(&names);
    if (dir_open(&it, da) == 0) {
        while (dir_next(&it, &e) > 0) {
            if (strcmp(e.name, ".") != 0 && strcmp(e.name, "..") != 0) sv_push(&names, e.name);
            xfree(e.name);
        }
        dir_close(&it);
    }
    if (names.count > 1) qsort(names.items, names.count, sizeof(char *), diff_name_cmp);
    for (size_t k = 0; k < names.count; k++) {
        const char *name = names.items[k];
        char *pa = path_join(da, name);
        char *pb = path_join(db, name);
        if (!ws_file_exists(pb)) {
            if (new_file) {
                if (ws_is_dir(pa)) {
                    status = 1;
                } else {
                    outf("diff -r%s%s %s %s\n", new_file ? "N" : "", optletters, pa, pb);
                    if (diff_invoke(optletters, pa, "/dev/null") != 0) status = 1;
                }
            } else {
                outf("Only in %s: %s\n", da, name);
                status = 1;
            }
        } else if (ws_is_dir(pa) && ws_is_dir(pb)) {
            if (diff_recursive(pa, pb, optletters, new_file) != 0) status = 1;
        } else if (ws_is_dir(pa) || ws_is_dir(pb)) {
            outf("File %s is a directory while file %s is a regular file\n", pa, pb);
            status = 1;
        } else if (!diff_files_same_bytes(pa, pb)) {
            outf("diff -r%s%s %s %s\n", new_file ? "N" : "", optletters, pa, pb);
            diff_invoke(optletters, pa, pb);
            status = 1;
        }
        xfree(pa);
        xfree(pb);
    }
    sv_free(&names);
    strvec onlyb;
    sv_init(&onlyb);
    if (dir_open(&it, db) == 0) {
        while (dir_next(&it, &e) > 0) {
            if (strcmp(e.name, ".") != 0 && strcmp(e.name, "..") != 0) sv_push(&onlyb, e.name);
            xfree(e.name);
        }
        dir_close(&it);
    }
    if (onlyb.count > 1) qsort(onlyb.items, onlyb.count, sizeof(char *), diff_name_cmp);
    for (size_t k = 0; k < onlyb.count; k++) {
        const char *name = onlyb.items[k];
        char *pa = path_join(da, name);
        char *pb = path_join(db, name);
        if (!ws_file_exists(pa)) {
            if (new_file) {
                if (ws_is_dir(pb)) {
                    status = 1;
                } else {
                    outf("diff -r%s%s %s %s\n", new_file ? "N" : "", optletters, pa, pb);
                    if (diff_invoke(optletters, "/dev/null", pb) != 0) status = 1;
                }
            } else {
                outf("Only in %s: %s\n", db, name);
                status = 1;
            }
        }
        xfree(pa);
        xfree(pb);
    }
    sv_free(&onlyb);
    return status;
}

int applet_diff(int argc, char **argv) {
    int unified = 0, context = 0, brief = 0, ignore_case = 0, report_same = 0;
    int ignore_ws = 0, ignore_blank = 0, recursive = 0, new_file = 0;
    char optletters[32] = {0};
    size_t nopt = 0;
    int i = 1;
    for (; i < argc; i++) {
        if (argv[i][0] != '-' || !argv[i][1]) break;
        if (strcmp(argv[i], "--") == 0) { i++; break; }
        if (strcmp(argv[i], "-u") == 0 || strcmp(argv[i], "-U") == 0) {
            unified = 1;
            continue;
        }
        if (strcmp(argv[i], "--report-identical-files") == 0) {
            report_same = 1;
            continue;
        }
        for (const char *p = argv[i] + 1; *p; p++) {
            switch (*p) {
            case 'u': unified = 1; break;
            case 'c': context = 1; break;
            case 'q': brief = 1; break;
            case 'i': ignore_case = 1; break;
            case 's': report_same = 1; break;
            case 'w': ignore_ws = 1; break;
            case 'B': ignore_blank = 1; break;
            case 'r': recursive = 1; break;
            case 'N': new_file = 1; break;
            default:
                errf("diff: invalid option -- '%c'\n", *p);
                return 2;
            }
            if (*p != 'r' && *p != 'N' && nopt + 1 < sizeof(optletters)) {
                int seen = 0;
                for (size_t q = 0; q < nopt; q++) if (optletters[q] == *p) seen = 1;
                if (!seen) optletters[nopt++] = *p;
            }
        }
    }
    if (argc - i < 2) {
        errf("diff: missing operand\n");
        return 2;
    }
    const char *na = argv[i], *nb = argv[i + 1];
    if (recursive && (ws_is_dir(na) || ws_is_dir(nb)))
        return diff_recursive(na, nb, optletters, new_file);
    HANDLE h1, h2;
    if (fs_open_read(na, &h1) < 0) {
        errf("diff: %s: %s\n", na, ws_strerror());
        return 2;
    }
    if (fs_open_read(nb, &h2) < 0) {
        errf("diff: %s: %s\n", nb, ws_strerror());
        if (h1 != ws_io->in) fs_close(h1);
        return 2;
    }
    strbuf sa, sb;
    sb_init(&sa);
    sb_init(&sb);
    fs_read_all(h1, &sa);
    fs_read_all(h2, &sb);
    if (h1 != ws_io->in) fs_close(h1);
    if (h2 != ws_io->in) fs_close(h2);
    strvec A, B;
    sv_init(&A);
    sv_init(&B);
    split_lines(sa.data ? sa.data : "", sa.len, &A);
    split_lines(sb.data ? sb.data : "", sb.len, &B);
    int no_nl_a = sa.len > 0 && sa.data[sa.len - 1] != '\n';
    int no_nl_b = sb.len > 0 && sb.data[sb.len - 1] != '\n';
    size_t n = A.count, m = B.count;
    if (brief) {
        int same = n == m && no_nl_a == no_nl_b;
        if (same) {
            for (size_t k = 0; k < n; k++) {
                if (!diff_text_eq(&A, k, n, no_nl_a, &B, k, m, no_nl_b, ignore_case, ignore_ws)) {
                    same = 0;
                    break;
                }
            }
        }
        if (!same) outf("Files %s and %s differ\n", na, nb);
        sv_free(&A);
        sv_free(&B);
        sb_free(&sa);
        sb_free(&sb);
        return same ? 0 : 1;
    }
    if (n * m > 4000000u) {
        /* the LCS table would need gigabytes: fall back to a byte compare */
        int same;
        if (ignore_case) {
            same = n == m && no_nl_a == no_nl_b;
            for (size_t k = 0; same && k < n; k++)
                if (!diff_text_eq(&A, k, n, no_nl_a, &B, k, m, no_nl_b, 1, ignore_ws)) same = 0;
        } else if (sa.len != sb.len) {
            same = 0;
        } else if (sa.len == 0) {
            same = 1;
        } else if (!sa.data || !sb.data) {
            same = 0;
        } else {
            same = memcmp(sa.data, sb.data, sa.len) == 0;
        }
        if (!same) outf("Files %s and %s differ (too large for detailed diff)\n", na, nb);
        sv_free(&A);
        sv_free(&B);
        sb_free(&sa);
        sb_free(&sb);
        return same ? 0 : 1;
    }
    size_t cols = m + 1;
    int *lcs = (int *)xcalloc((n + 1) * cols, sizeof(int));
    for (size_t a = n; a > 0; a--) {
        for (size_t b = m; b > 0; b--) {
            int eq = diff_text_eq(&A, a - 1, n, no_nl_a, &B, b - 1, m, no_nl_b, ignore_case, ignore_ws);
            if (eq) lcs[(a - 1) * cols + (b - 1)] = lcs[a * cols + b] + 1;
            else {
                int x = lcs[a * cols + (b - 1)], y = lcs[(a - 1) * cols + b];
                lcs[(a - 1) * cols + (b - 1)] = x > y ? x : y;
            }
        }
    }
    diffop *ops = (diffop *)xcalloc(n + m + 1, sizeof(diffop));
    size_t nops = 0, a = 0, b = 0;
    while (a < n && b < m) {
        int eq = diff_text_eq(&A, a, n, no_nl_a, &B, b, m, no_nl_b, ignore_case, ignore_ws);
        if (eq) {
            ops[nops].type = ' ';
            ops[nops].ai = (int)a;
            ops[nops].bi = (int)b;
            nops++;
            a++;
            b++;
        } else if (lcs[(a + 1) * cols + b] >= lcs[a * cols + (b + 1)]) {
            ops[nops].type = '-';
            ops[nops].ai = (int)a;
            ops[nops].bi = (int)b;
            nops++;
            a++;
        } else {
            ops[nops].type = '+';
            ops[nops].ai = (int)a;
            ops[nops].bi = (int)b;
            nops++;
            b++;
        }
    }
    while (a < n) {
        ops[nops].type = '-';
        ops[nops].ai = (int)a++;
        ops[nops].bi = (int)b;
        nops++;
    }
    while (b < m) {
        ops[nops].type = '+';
        ops[nops].ai = (int)a;
        ops[nops].bi = (int)b++;
        nops++;
    }
    int changed = 0;
    for (size_t k = 0; k < nops;) {
        if (ops[k].type == ' ') {
            k++;
            continue;
        }
        size_t e = k;
        while (e < nops && ops[e].type != ' ') e++;
        if (!ignore_blank || !diff_block_blank(&A, &B, ops, k, e)) changed = 1;
        k = e;
    }
    if (changed)
        diff_emit(na, nb, &A, &B, ops, nops, context ? 2 : (unified ? 1 : 0), n, m, no_nl_a, no_nl_b,
                  ignore_blank);
    else if (report_same)
        outf("Files %s and %s are identical\n", na, nb);
    xfree(ops);
    xfree(lcs);
    sv_free(&A);
    sv_free(&B);
    sb_free(&sa);
    sb_free(&sb);
    return changed ? 1 : 0;
}

/* tee — 分流输出。
 * 用法：tee [-a] [文件...]
 * 要点：同时写标准输出与文件，任一写失败返回 1。
 */

int applet_tee(int argc, char **argv) {
    int append = 0;
    int i = 1;
    for (; i < argc; i++) {
        if (argv[i][0] != '-' || !argv[i][1]) break;
        for (const char *p = argv[i] + 1; *p; p++) {
            if (*p == 'a') append = 1;
            else {
                errf("tee: invalid option -- '%c'\n", *p);
                return 1;
            }
        }
    }
    strbuf in;
    sb_init(&in);
    read_stdin_all(&in);
    int status = 0;
    for (; i < argc; i++) {
        if (xwrite_str(argv[i], in.data ? in.data : "", in.len, append ? 1 : 0) < 0) {
            errf("tee: %s: %s\n", argv[i], ws_strerror());
            status = 1;
        }
    }
    io_write(ws_io, 0, in.data ? in.data : "", in.len);
    sb_free(&in);
    return status;
}
