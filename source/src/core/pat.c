/* ============================================================================
 * pat.c — shell 通配模式匹配（${v#pat}、case、参数匹配共用）
 *
 * 这不是正则：* 匹配任意长度、? 匹配一个字节、[...] 是字符类（支持范围、
 * !/^ 取反、反斜杠转义）。按字节匹配；UTF-8 多字节字符不含 ASCII 字节，
 * 因此只要模式字面量与文本同编码，多字节文本不会被拆坏。? 匹配一个字节，
 * 与 bash 在 C locale 下的行为一致。
 * ==========================================================================*/
#include "shell.h"

static int pat_class(const char *cls, size_t clen, unsigned char c) {
    /* cls/clen describe the inside of [...] without the brackets */
    size_t i = 0;
    int neg = 0, hit = 0;
    if (clen && (cls[0] == '!' || cls[0] == '^')) {
        neg = 1;
        i = 1;
    }
    while (i < clen) {
        unsigned char lo = (unsigned char)cls[i];
        if (lo == '\\' && i + 1 < clen) {
            i++;
            lo = (unsigned char)cls[i];
        }
        if (i + 2 < clen && cls[i + 1] == '-') {
            unsigned char hi = (unsigned char)cls[i + 2];
            if (c >= lo && c <= hi) hit = 1;
            i += 3;
            continue;
        }
        if (c == lo) hit = 1;
        i++;
    }
    return neg ? !hit : hit;
}

/* the inside of a class ends at the first unescaped ']' that is not the first
   character; returns the length or 0 when the class is unterminated */
static size_t class_len(const char *p) {
    size_t i = 0;
    if (p[0] == '!' || p[0] == '^') i = 1;
    if (p[i] == ']') i++;
    for (; p[i]; i++) {
        if (p[i] == '\\' && p[i + 1]) {
            i++;
            continue;
        }
        if (p[i] == ']') return i;
    }
    return 0;
}

/* bounded matcher: `s` is only slen bytes long */
static int pmatch_n(const char *p, const char *s, size_t slen) {
    size_t si = 0;
    while (*p) {
        if (*p == '*') {
            while (*p == '*') p++;
            if (!*p) return 1;
            for (size_t k = si;; k++) {
                if (pmatch_n(p, s + k, slen - k)) return 1;
                if (k == slen) return 0;
            }
        }
        if (si == slen) return 0;
        if (*p == '?') {
            p++;
            si++;
            continue;
        }
        if (*p == '[') {
            size_t cl = class_len(p + 1);
            if (cl) {
                if (!pat_class(p + 1, cl, (unsigned char)s[si])) return 0;
                p += cl + 2;
                si++;
                continue;
            }
        }
        if (*p == '\\' && p[1]) p++;
        if ((unsigned char)*p != (unsigned char)s[si]) return 0;
        p++;
        si++;
    }
    return si == slen;
}

int sh_pat_match(const char *pat, const char *s) {
    return pmatch_n(pat, s, strlen(s));
}

/* ${v#pat} / ${v##pat}: length of the matched prefix, -1 when nothing matches.
   `longest` picks ## over #. */
int sh_pat_prefix(const char *pat, const char *s, int longest) {
    size_t n = strlen(s);
    if (longest) {
        for (size_t k = n + 1; k-- > 0;)
            if (pmatch_n(pat, s, k)) return (int)k;
    } else {
        for (size_t k = 0; k <= n; k++)
            if (pmatch_n(pat, s, k)) return (int)k;
    }
    return -1;
}

/* ${v%pat} / ${v%%pat}: index where the matched suffix starts, -1 when none.
   `longest` picks %% over %. */
int sh_pat_suffix(const char *pat, const char *s, int longest) {
    size_t n = strlen(s);
    if (longest) {
        for (size_t k = 0; k <= n; k++)
            if (pmatch_n(pat, s + k, n - k)) return (int)k;
    } else {
        for (size_t k = n + 1; k-- > 0;)
            if (pmatch_n(pat, s + k, n - k)) return (int)k;
    }
    return -1;
}

/* leftmost-longest match of `pat` anywhere in `s`: returns index and length
   through out parameters; 0 when there is none. An empty pattern never
   matches, which is what bash does for an empty replacement pattern.

   The length loop deliberately runs downwards.  Bash replaces the longest
   match at the leftmost position: replacing every `*` in "abc" yields "X",
   not "XXX", so trying l = 1 first would split a star into one-character
   matches. */
int sh_pat_search(const char *pat, const char *s, size_t *at, size_t *len) {
    size_t n = strlen(s);
    if (!*pat) return 0;
    for (size_t i = 0; i <= n; i++) {
        for (size_t l = n - i; l > 0; l--) {
            if (pmatch_n(pat, s + i, l)) {
                *at = i;
                *len = l;
                return 1;
            }
        }
    }
    return 0;
}
