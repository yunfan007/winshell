/* ============================================================================
 * hash.c — md5sum / sha1sum / sha256sum / sha512sum
 *
 * 四个命令共用一条流式实现：按 64 KiB 分块喂给 BCryptHashData，最后
 * BCryptFinishHash 取摘要。支持 -c/--check 校验、--status、-q/--quiet、
 * --tag BSD 风格、多文件与 - 标准输入；输出十六进制小写，与 coreutils 对齐。
 * ==========================================================================*/
#include "shell.h"
#include <bcrypt.h>
#include <ctype.h>

typedef struct {
    const char *prog;
    LPCWSTR alg;
    size_t dlen;
    const char *tag; /* BSD 风格标签：MD5 / SHA1 / SHA256 / SHA512 */
} sum_spec;

static const sum_spec sum_md5 = {"md5sum", BCRYPT_MD5_ALGORITHM, 16, "MD5"};
static const sum_spec sum_sha1 = {"sha1sum", BCRYPT_SHA1_ALGORITHM, 20, "SHA1"};
static const sum_spec sum_sha256 = {"sha256sum", BCRYPT_SHA256_ALGORITHM, 32, "SHA256"};
static const sum_spec sum_sha512 = {"sha512sum", BCRYPT_SHA512_ALGORITHM, 64, "SHA512"};

typedef struct {
    BCRYPT_ALG_HANDLE alg;
    BCRYPT_HASH_HANDLE hash;
} digest;

typedef struct {
    int check, quiet, silent, tag, bmode;
} sum_opts;

static int digest_open(digest *d, const sum_spec *sp) {
    d->alg = NULL;
    d->hash = NULL;
    if (!BCRYPT_SUCCESS(BCryptOpenAlgorithmProvider(&d->alg, sp->alg, NULL, 0))) return -1;
    /* a NULL object buffer lets CNG size the hash state itself */
    if (!BCRYPT_SUCCESS(BCryptCreateHash(d->alg, &d->hash, NULL, 0, NULL, 0, 0))) {
        BCryptCloseAlgorithmProvider(d->alg, 0);
        d->alg = NULL;
        return -1;
    }
    return 0;
}

static void digest_close(digest *d) {
    if (d->hash) BCryptDestroyHash(d->hash);
    if (d->alg) BCryptCloseAlgorithmProvider(d->alg, 0);
    d->hash = NULL;
    d->alg = NULL;
}

/* stream the source in 64 KiB chunks: hashing a 1 GiB file must not need a
   1 GiB buffer. Anonymous pipes report ERROR_BROKEN_PIPE on a clean EOF. */
static int digest_stream(HANDLE h, digest *d) {
    char *buf = (char *)xmalloc(65536u); /* heap: pipeline stages run on threads */
    int rc = 0;
    for (;;) {
        DWORD got = 0;
        if (!ReadFile(h, buf, 65536u, &got, NULL)) {
            DWORD e = GetLastError();
            if (e == ERROR_BROKEN_PIPE || e == ERROR_HANDLE_EOF || e == ERROR_NO_DATA) break;
            rc = -1;
            break;
        }
        if (got == 0) break;
        if (!BCRYPT_SUCCESS(BCryptHashData(d->hash, (PUCHAR)buf, got, 0))) {
            rc = -1;
            break;
        }
    }
    xfree(buf);
    return rc;
}

static void digest_hex(const unsigned char *d, size_t n, char *out) {
    static const char *digits = "0123456789abcdef";
    for (size_t i = 0; i < n; i++) {
        out[i * 2] = digits[d[i] >> 4];
        out[i * 2 + 1] = digits[d[i] & 0x0f];
    }
    out[n * 2] = 0;
}

static int hash_handle(HANDLE h, const sum_spec *sp, char hex[136]) {
    digest d;
    unsigned char out[64];
    if (digest_open(&d, sp) != 0) return -2;
    int ok = digest_stream(h, &d) == 0 &&
             BCRYPT_SUCCESS(BCryptFinishHash(d.hash, out, (ULONG)sp->dlen, 0));
    digest_close(&d);
    if (!ok) return -2;
    digest_hex(out, sp->dlen, hex);
    return 0;
}

/* 0 成功；-1 打开失败；-2 读取/摘要失败 */
static int hash_path(const sum_spec *sp, const char *path, char hex[136]) {
    HANDLE h;
    if (fs_open_read(path, &h) < 0) return -1;
    int rc = hash_handle(h, sp, hex);
    if (h != ws_io->in) fs_close(h);
    return rc;
}

static int slurp_handle(HANDLE h, strbuf *out) {
    char buf[8192];
    for (;;) {
        DWORD got = 0;
        if (!ReadFile(h, buf, (DWORD)sizeof buf, &got, NULL)) {
            DWORD e = GetLastError();
            if (e == ERROR_BROKEN_PIPE || e == ERROR_HANDLE_EOF || e == ERROR_NO_DATA) break;
            return -1;
        }
        if (got == 0) break;
        sb_add(out, buf, got);
    }
    return 0;
}

static int hex_n_valid(const char *s, size_t n) {
    for (size_t k = 0; k < n; k++)
        if (!isxdigit((unsigned char)s[k])) return 0;
    return 1;
}

static int hex_n_equal(const char *a, const char *b, size_t n) {
    for (size_t k = 0; k < n; k++)
        if (tolower((unsigned char)a[k]) != tolower((unsigned char)b[k])) return 0;
    return 1;
}

/* 比较 BSD 标签：允许 SHA256 与 SHA-256 两种写法，大小写不敏感 */
static int tag_matches(const char *s, size_t n, const char *tag) {
    char norm[32];
    size_t j = 0;
    for (size_t k = 0; k < n && j + 1 < sizeof norm; k++) {
        if (s[k] == '-') continue;
        norm[j++] = (char)toupper((unsigned char)s[k]);
    }
    norm[j] = 0;
    return strcmp(norm, tag) == 0;
}

/* 解析一行校验清单。成功返回 1，格式错误返回 0。
 * 支持两种格式：
 *   <hex>  <path>    /  <hex> *<path>       （核心工具默认输出）
 *   MD5 (<path>) = <hex>                    （BSD --tag 输出） */
static int manifest_parse(const sum_spec *sp, const char *line, char expected[136], char **path) {
    size_t hl = sp->dlen * 2;
    const char *p = line;
    while (*p == ' ' || *p == '\t') p++;
    if (!*p) return -1; /* 空行：忽略 */

    const char *lp = strstr(p, " (");
    if (lp) {
        const char *close = strstr(lp + 2, ") = ");
        if (close && tag_matches(p, (size_t)(lp - p), sp->tag)) {
            const char *h = close + 4;
            if (strlen(h) == hl && hex_n_valid(h, hl)) {
                memcpy(expected, h, hl);
                expected[hl] = 0;
                size_t plen = (size_t)(close - (lp + 2));
                *path = xstrndup(lp + 2, plen);
                return 1;
            }
        }
    }

    if (strlen(p) > hl + 2 && hex_n_valid(p, hl) && p[hl] == ' ' &&
        (p[hl + 1] == ' ' || p[hl + 1] == '*')) {
        memcpy(expected, p, hl);
        expected[hl] = 0;
        const char *pp = p + hl + 2;
        if (!*pp) return 0;
        /* 拒绝把第二个字段当成空路径（"hash  " 这类空行） */
        *path = xstrdup(pp);
        return 1;
    }
    return 0;
}

static int check_manifest(const sum_spec *sp, const sum_opts *o, const char *manifest,
                          int *out_openfail) {
    HANDLE h;
    if (fs_open_read(manifest, &h) < 0) {
        if (!o->silent) errf("%s: %s: %s\n", sp->prog, manifest, ws_strerror());
        return 1;
    }
    strbuf blob;
    sb_init(&blob);
    int rr = slurp_handle(h, &blob);
    if (h != ws_io->in) fs_close(h);
    if (rr < 0) {
        sb_free(&blob);
        if (!o->silent) errf("%s: %s: read error\n", sp->prog, manifest);
        return 1;
    }

    const char *src = blob.len ? sb_cstr(&blob) : "";
    char *data = xstrdup(src);
    sb_free(&blob);

    size_t lineno = 0, nlines = 0, bad = 0, mismatch = 0, openfail = 0;
    int failed = 0;
    char *line = data;
    while (line) {
        char *nl = strchr(line, '\n');
        if (nl) *nl = 0;
        size_t len = strlen(line);
        if (len && line[len - 1] == '\r') line[len - 1] = 0;
        lineno++;

        char expected[136];
        char *path = NULL;
        int pr = manifest_parse(sp, line, expected, &path);
        if (pr < 0) {
            line = nl ? nl + 1 : NULL;
            continue;
        }
        if (pr == 0) {
            bad++;
            if (!o->silent)
                errf("%s: %s:%lu: improperly formatted checksum line\n", sp->prog, manifest,
                     (unsigned long)lineno);
            line = nl ? nl + 1 : NULL;
            continue;
        }
        nlines++;

        char actual[136];
        int rc = hash_path(sp, path, actual);
        if (rc == -1) {
            openfail++;
            failed = 1;
            if (!o->silent) {
                errf("%s: %s: %s\n", sp->prog, path, ws_strerror());
                outf("%s: FAILED open or read\n", path);
            }
        } else if (rc != 0) {
            failed = 1;
            if (!o->silent) outf("%s: FAILED\n", path);
        } else if (hex_n_equal(expected, actual, sp->dlen * 2)) {
            if (!o->silent && !o->quiet) outf("%s: OK\n", path);
        } else {
            mismatch++;
            failed = 1;
            if (!o->silent) outf("%s: FAILED\n", path);
        }
        xfree(path);
        line = nl ? nl + 1 : NULL;
    }
    xfree(data);

    if (nlines == 0) {
        failed = 1;
        if (!o->silent)
            errf("%s: %s: no properly formatted checksum lines found\n", sp->prog, manifest);
    }
    if (!o->silent && mismatch)
        errf("%s: WARNING: %lu computed checksum%s did NOT match\n", sp->prog,
             (unsigned long)mismatch, mismatch == 1 ? "" : "s");
    if (!o->silent && bad)
        errf("%s: WARNING: %lu line%s %s improperly formatted\n", sp->prog, (unsigned long)bad,
             bad == 1 ? "" : "s", bad == 1 ? "is" : "are");
    if (out_openfail) *out_openfail = openfail ? 1 : 0;
    return failed ? 1 : 0;
}

static int sum_main(const sum_spec *sp, int argc, char **argv) {
    sum_opts o;
    memset(&o, 0, sizeof o);
    int i = 1;
    for (; i < argc; i++) {
        const char *a = argv[i];
        if (a[0] != '-' || !a[1]) break;
        if (strcmp(a, "--") == 0) {
            i++;
            break;
        }
        if (a[1] == '-') {
            if (strcmp(a, "--check") == 0) o.check = 1;
            else if (strcmp(a, "--quiet") == 0) o.quiet = 1;
            else if (strcmp(a, "--status") == 0) o.silent = 1;
            else if (strcmp(a, "--tag") == 0) o.tag = 1;
            else if (strcmp(a, "--binary") == 0) o.bmode = 1;
            else if (strcmp(a, "--text") == 0) o.bmode = 0;
            else {
                errf("%s: unrecognized option '%s'\n", sp->prog, a);
                return 1;
            }
            continue;
        }
        for (const char *p = a + 1; *p; p++) {
            switch (*p) {
            case 'c': o.check = 1; break;
            case 'q': o.quiet = 1; break;
            case 's': o.silent = 1; break;
            case 'b': o.bmode = 1; break;
            case 't': o.bmode = 0; break;
            default:
                errf("%s: invalid option -- '%c'\n", sp->prog, *p);
                return 1;
            }
        }
    }
    if (o.silent && !o.check) {
        errf("%s: the --status option is meaningful only when verifying checksums\n", sp->prog);
        return 1;
    }

    int status = 0;
    int any = 0;
    if (o.check) {
        for (; i < argc || !any; i++) {
            const char *manifest = (i < argc) ? argv[i] : "-";
            any = 1;
            if (check_manifest(sp, &o, manifest, NULL) != 0) status = 1;
            if (i >= argc) break;
        }
        return status;
    }

    for (; i < argc || !any; i++) {
        const char *path = (i < argc) ? argv[i] : "-";
        any = 1;
        char hex[136];
        int rc = hash_path(sp, path, hex);
        if (rc == -1) {
            errf("%s: %s: %s\n", sp->prog, path, ws_strerror());
            status = 1;
        } else if (rc != 0) {
            errf("%s: %s: cannot hash\n", sp->prog, path);
            status = 1;
        } else if (o.tag) {
            outf("%s (%s) = %s\n", sp->tag, path, hex);
        } else if (o.bmode) {
            outf("%s *%s\n", hex, path);
        } else {
            outf("%s  %s\n", hex, path);
        }
        if (i >= argc) break;
    }
    return status;
}

/* md5sum — MD5 摘要。
 * 用法：md5sum [-bctq] [--status] [--tag] [文件...]
 * 要点：流式读取，输出小写十六进制；-c 校验清单。
 */
int applet_md5sum(int argc, char **argv) {
    return sum_main(&sum_md5, argc, argv);
}

/* sha1sum — SHA-1 摘要。
 * 用法：sha1sum [-bctq] [--status] [--tag] [文件...]
 * 要点：流式读取，输出小写十六进制。
 */
int applet_sha1sum(int argc, char **argv) {
    return sum_main(&sum_sha1, argc, argv);
}

/* sha256sum — SHA-256 摘要。
 * 用法：sha256sum [-bctq] [--status] [--tag] [文件...]
 * 要点：流式读取，输出小写十六进制。
 */
int applet_sha256sum(int argc, char **argv) {
    return sum_main(&sum_sha256, argc, argv);
}

/* sha512sum — SHA-512 摘要。
 * 用法：sha512sum [-bctq] [--status] [--tag] [文件...]
 * 要点：流式读取，输出小写十六进制。
 */
int applet_sha512sum(int argc, char **argv) {
    return sum_main(&sum_sha512, argc, argv);
}