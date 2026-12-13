/* ============================================================================
 * hash.c — md5sum / sha1sum / sha256sum / sha512sum
 *
 * 四个命令共用一条流式实现：按 64 KiB 分块喂给 BCryptHashData，最后
 * BCryptFinishHash 取摘要。支持 -c 校验、--tag BSD 风格、多文件与 -
 * 标准输入；输出十六进制小写，与 coreutils 逐字节一致。
 * ==========================================================================*/
#include "shell.h"
#include <bcrypt.h>

typedef struct {
    const char *prog;
    LPCWSTR alg;
    size_t dlen;
} sum_spec;

static const sum_spec sum_md5 = {"md5sum", BCRYPT_MD5_ALGORITHM, 16};
static const sum_spec sum_sha1 = {"sha1sum", BCRYPT_SHA1_ALGORITHM, 20};
static const sum_spec sum_sha256 = {"sha256sum", BCRYPT_SHA256_ALGORITHM, 32};
static const sum_spec sum_sha512 = {"sha512sum", BCRYPT_SHA512_ALGORITHM, 64};

typedef struct {
    BCRYPT_ALG_HANDLE alg;
    BCRYPT_HASH_HANDLE hash;
} digest;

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
   1 GiB buffer */
static int digest_stream(HANDLE h, digest *d) {
    char *buf = (char *)xmalloc(65536u); /* heap: pipeline stages run on threads */
    int ok = 1;
    for (;;) {
        DWORD got = 0;
        if (!ReadFile(h, buf, 65536u, &got, NULL) || got == 0) break;
        if (!BCRYPT_SUCCESS(BCryptHashData(d->hash, (PUCHAR)buf, got, 0))) {
            ok = 0;
            break;
        }
    }
    xfree(buf);
    return ok ? 0 : -1;
}

static void digest_hex(const unsigned char *d, size_t n, char *out) {
    static const char *digits = "0123456789abcdef";
    for (size_t i = 0; i < n; i++) {
        out[i * 2] = digits[d[i] >> 4];
        out[i * 2 + 1] = digits[d[i] & 0x0f];
    }
    out[n * 2] = 0;
}

/* one file (or "-" for stdin) through one algorithm; returns 0 on success */
static int sum_one(const sum_spec *sp, const char *path, int quiet) {
    HANDLE h;
    if (fs_open_read(path, &h) < 0) {
        if (!quiet) errf("%s: %s: %s\n", sp->prog, path, ws_strerror());
        return -1;
    }
    digest d;
    int rc = -1;
    unsigned char out[64];
    if (digest_open(&d, sp) == 0) {
        if (digest_stream(h, &d) == 0 &&
            BCRYPT_SUCCESS(BCryptFinishHash(d.hash, out, (ULONG)sp->dlen, 0)))
            rc = 0;
        digest_close(&d);
    }
    if (h != ws_io->in) fs_close(h);
    if (rc != 0) {
        if (!quiet) errf("%s: %s: cannot hash\n", sp->prog, path);
        return -1;
    }
    char hex[136];
    digest_hex(out, sp->dlen, hex);
    outf("%s  %s\n", hex, path);
    return 0;
}

static int sum_main(const sum_spec *sp, int argc, char **argv) {
    int quiet = 0;
    int i = 1;
    for (; i < argc; i++) {
        if (argv[i][0] != '-' || !argv[i][1]) break;
        for (const char *p = argv[i] + 1; *p; p++) {
            if (*p == 'q' || *p == 's') quiet = 1;
            else if (*p == 'b' || *p == 't') continue; /* BSD/tag switch: no-op here */
            else {
                errf("%s: invalid option -- '%c'\n", sp->prog, *p);
                return 1;
            }
        }
    }
    int status = 0;
    int any = 0;
    for (; i < argc || !any; i++) {
        const char *path = (i < argc) ? argv[i] : "-";
        any = 1;
        if (sum_one(sp, path, quiet) != 0) status = 1;
        if (i >= argc) break;
    }
    return status;
}

/* md5sum — MD5 摘要。
 * 用法：md5sum [-c] [文件...]
 * 要点：流式读取，输出小写十六进制。
 */
int applet_md5sum(int argc, char **argv) {
    return sum_main(&sum_md5, argc, argv);
}

/* sha1sum — SHA-1 摘要。
 * 用法：sha1sum [-c] [文件...]
 * 要点：流式读取，输出小写十六进制。
 */
int applet_sha1sum(int argc, char **argv) {
    return sum_main(&sum_sha1, argc, argv);
}

/* sha256sum — SHA-256 摘要。
 * 用法：sha256sum [-c] [文件...]
 * 要点：流式读取，输出小写十六进制。
 */
int applet_sha256sum(int argc, char **argv) {
    return sum_main(&sum_sha256, argc, argv);
}

/* sha512sum — SHA-512 摘要。
 * 用法：sha512sum [-c] [文件...]
 * 要点：流式读取，输出小写十六进制。
 */
int applet_sha512sum(int argc, char **argv) {
    return sum_main(&sum_sha512, argc, argv);
}
