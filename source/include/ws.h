/* ============================================================================
 * ws.h — 平台运行时：分配、字符串、UTF、路径、IO、文件系统
 *
 * 这是 shell 与 Win32 之间的薄层，目标是让上层代码看不见 CRLF、UTF-16、
 * 句柄继承、共享模式这些细节。约定：
 *   - 分配失败直接 abort，不返回 NULL；
 *   - 路径函数返回新字符串，调用方 xfree；
 *   - 错误统一落到 errno，用 ws_strerror() 取中文文案。
 * ==========================================================================*/
#ifndef WS_H
#define WS_H

#if defined(__MINGW32__) && !defined(MINGW_HAS_SECURE_API)
#define MINGW_HAS_SECURE_API 1
#endif

#include <windows.h>
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <wchar.h>
#include <wctype.h>
#include <time.h>
#include <stdarg.h>
#include <errno.h>
#include <strings.h>

#include "arc.h" /* a HANDLE owner is a counted object, so the header is needed here */

static_assert(sizeof(void *) == 8, "WinShell requires the x86_64 Windows ABI");
static_assert(sizeof(uint64_t) == 8, "WinShell requires an exact 64-bit integer type");

/* GCC branch hints keep exceptional allocator exits out of the hot path. */
#define WS_LIKELY(value) __builtin_expect(!!(value), 1)
#define WS_UNLIKELY(value) __builtin_expect(!!(value), 0)

#define WS_THREAD_LOCAL thread_local
#if defined(_WIN32)
static inline int ws_localtime(struct tm *out, const time_t *value) {
    return localtime_s(out, value) == 0 ? 0 : -1;
}
static inline int ws_gmtime(struct tm *out, const time_t *value) {
    return gmtime_s(out, value) == 0 ? 0 : -1;
}
#else
static inline int ws_localtime(struct tm *out, const time_t *value) {
    return localtime_r(value, out) ? 0 : -1;
}
static inline int ws_gmtime(struct tm *out, const time_t *value) {
    return gmtime_r(value, out) ? 0 : -1;
}
#endif
static inline void ws_tzset(void) { tzset(); }
static inline char *ws_strtok(char *text, const char *delimiters, char **context) {
#if defined(_WIN32) && defined(__MINGW32__)
    return strtok_s(text, delimiters, context);
#else
    return strtok_r(text, delimiters, context);
#endif
}

static inline int ws_wcsicmp(const wchar_t *a, const wchar_t *b) {
    while (*a && *b) {
        wint_t ca = towlower((wint_t)*a++);
        wint_t cb = towlower((wint_t)*b++);
        if (ca != cb) return ca < cb ? -1 : 1;
    }
    return *a ? 1 : (*b ? -1 : 0);
}

static inline int ws_ascii_strcasecmp(const char *a, const char *b) {
    while (*a && *b) {
        unsigned char ca = (unsigned char)*a++;
        unsigned char cb = (unsigned char)*b++;
        if (ca >= 'A' && ca <= 'Z') ca = (unsigned char)(ca + ('a' - 'A'));
        if (cb >= 'A' && cb <= 'Z') cb = (unsigned char)(cb + ('a' - 'A'));
        if (ca != cb) return ca < cb ? -1 : 1;
    }
    return (unsigned char)*a - (unsigned char)*b;
}

static inline int ws_strcpy_trunc(char *dst, size_t capacity, const char *src) {
    if (!dst || !src || !capacity) return EINVAL;
    size_t n = strlen(src);
    if (n >= capacity) n = capacity - 1;
    memcpy(dst, src, n);
    dst[n] = '\0';
    return 0;
}

static inline int ws_wcscpy(wchar_t *dst, size_t capacity, const wchar_t *src) {
    if (!dst || !src || !capacity) return EINVAL;
    size_t n = wcslen(src);
    if (n >= capacity) return ERANGE;
    wmemcpy(dst, src, n + 1);
    return 0;
}

static inline int ws_wcscat(wchar_t *dst, size_t capacity, const wchar_t *src) {
    if (!dst || !src || !capacity) return EINVAL;
    size_t used = 0;
    while (used < capacity && dst[used]) used++;
    size_t add = wcslen(src);
    if (used == capacity || add >= capacity - used) return ERANGE;
    wmemcpy(dst + used, src, add + 1);
    return 0;
}

static inline int ws_strcat(char *dst, size_t capacity, const char *src) {
    if (!dst || !src || !capacity) return EINVAL;
    size_t used = 0;
    while (used < capacity && dst[used]) used++;
    size_t add = strlen(src);
    if (used == capacity || add >= capacity - used) return ERANGE;
    memcpy(dst + used, src, add + 1);
    return 0;
}

static inline int ws_swprintf(wchar_t *dst, size_t capacity, const wchar_t *format, ...) {
    if (!dst || !capacity || !format) return -1;
    va_list args;
    va_start(args, format);
    int result = vswprintf(dst, capacity, format, args);
    va_end(args);
    if (result < 0) dst[capacity - 1] = L'\0';
    return result;
}

static inline int ws_putenv(const char *name, const char *value) {
    if (!name || !*name || !value) return EINVAL;
#if defined(__MINGW32__)
    return _putenv_s(name, value);
#else
    size_t name_len = strlen(name), value_len = strlen(value);
    char *entry = (char *)malloc(name_len + value_len + 2);
    if (!entry) return ENOMEM;
    memcpy(entry, name, name_len);
    entry[name_len] = '=';
    memcpy(entry + name_len + 1, value, value_len + 1);
    if (putenv(entry) != 0) {
        free(entry);
        return errno ? errno : EINVAL;
    }
    /* putenv may retain the caller's buffer for the process lifetime. */
    return 0;
#endif
}

static inline int ws_wputenv(const wchar_t *name, const wchar_t *value) {
    if (!name || !value) return EINVAL;
#if defined(__MINGW32__)
    return _wputenv_s(name, value);
#else
    char narrow_name[128], narrow_value[256];
    if (WideCharToMultiByte(CP_UTF8, 0, name, -1, narrow_name, (int)sizeof(narrow_name), NULL, NULL) == 0 ||
        WideCharToMultiByte(CP_UTF8, 0, value, -1, narrow_value, (int)sizeof(narrow_value), NULL, NULL) == 0)
        return EINVAL;
    return ws_putenv(narrow_name, narrow_value);
#endif
}

#ifndef WS_VERSION
#define WS_VERSION "1.2.0"
#endif

/* ------------------------------------------------------------------ memory */
void *ws_malloc(size_t n, const char *file, int line);
void *ws_calloc(size_t n, size_t sz, const char *file, int line);
void *ws_realloc(void *p, size_t n, const char *file, int line);
char *ws_strdup(const char *s, const char *file, int line);
void ws_free(void *p, const char *file, int line);
void ws_mem_report(int verbose);
void ws_mem_quarantine_release(void);

#define xmalloc(n) ws_malloc((n), __FILE__, __LINE__)
#define xcalloc(n, s) ws_calloc((n), (s), __FILE__, __LINE__)
#define xrealloc(p, n) ws_realloc((p), (n), __FILE__, __LINE__)
#define xstrdup(s) ws_strdup((s), __FILE__, __LINE__)
#define xfree(p) ws_free((p), __FILE__, __LINE__)
#define XNEW(T) ((T *)xcalloc(1, sizeof(T)))

/* ----------------------------------------------------------------- strings */
typedef struct {
    char *data;
    size_t len;
    size_t cap;
} strbuf;

void sb_init(strbuf *sb);
void sb_free(strbuf *sb);
void sb_reset(strbuf *sb);
void sb_reserve(strbuf *sb, size_t need);
void sb_add(strbuf *sb, const char *s, size_t n);
void sb_adds(strbuf *sb, const char *s);
void sb_addc(strbuf *sb, char c);
/* Append one argument quoted for a POSIX shell: safe bytes stay bare, anything
   else is wrapped in single quotes with the usual '\'' dance. */
void sb_add_quoted(strbuf *sb, const char *a);
void sb_printf(strbuf *sb, const char *fmt, ...);
char *sb_steal(strbuf *sb); /* NUL-terminated, caller frees; buffer reset */
const char *sb_cstr(strbuf *sb);

char *xstrndup(const char *s, size_t n);
int ws_strcasecmp(const char *a, const char *b);
int ws_strncasecmp(const char *a, const char *b, size_t n);
int ws_ends_with(const char *s, const char *suffix);
char *ws_trim(char *s);

typedef struct {
    char **items;
    size_t count;
    size_t cap;
} strvec;

void sv_init(strvec *v);
void sv_free(strvec *v);
void sv_push(strvec *v, const char *s);     /* copies */
void sv_push_own(strvec *v, char *s);       /* takes ownership */
void sv_clear(strvec *v);

/* --------------------------------------------------------------------- utf */
wchar_t *u8_to_w(const char *s);
wchar_t *u8_to_w_n(const char *s, size_t n);
char *w_to_u8(const wchar_t *s);
char *w_to_u8_n(const wchar_t *s, size_t n);

/* -------------------------------------------------------------------- path */
wchar_t *path_to_win(const char *path);      /* shell path -> Win32 path (malloc) */
char *path_from_win(const wchar_t *wpath);   /* Win32 path -> /c/... (malloc) */
char *path_norm(const char *path);           /* lexical clean-up, keeps prefix */
char *path_join(const char *dir, const char *name);
char *path_basename(const char *path);
char *path_dirname(const char *path);
int path_is_absolute(const char *p);
char *ws_getcwd(void);
int ws_chdir(const char *path);

/* ---------------------------------------------------------------------- io */
typedef struct {
    HANDLE h;
    char *buf;
    size_t len;
    size_t cap;
    int console;
} outbuf;

typedef struct ioset {
    HANDLE in;
    HANDLE outh;
    HANDLE errh;
    outbuf o;
    outbuf e;
} ioset;

extern WS_THREAD_LOCAL ioset *ws_io;

void io_init(ioset *io);                 /* wraps current standard handles */
void io_bind(ioset *io, HANDLE in, HANDLE outh, HANDLE errh);
void io_free(ioset *io);
void io_flush(ioset *io);
void io_write(ioset *io, int to_err, const char *data, size_t len);
void io_puts(ioset *io, const char *s);
void io_putsn(ioset *io, const char *s, size_t n);
void io_eputs(ioset *io, const char *s);
void io_printf(ioset *io, const char *fmt, ...);
void io_eprintf(ioset *io, const char *fmt, ...);

#define out(s) io_puts(ws_io, (s))
#define outn(s, n) io_putsn(ws_io, (s), (n))
#define outf(...) io_printf(ws_io, __VA_ARGS__)
#define errout(s) io_eputs(ws_io, (s))
#define errf(...) io_eprintf(ws_io, __VA_ARGS__)

/* ------------------------------------------------------------ own handles */
/* An owned Win32 handle as a counted object: release closes it exactly once.
   Borrowed handles (ioset, diriter) are deliberately left raw. */
typedef struct ws_handle {
    arc_hdr h; /* must stay first */
    HANDLE raw;
} ws_handle;

ws_handle *wh_own(HANDLE h); /* takes ownership; NULL for NULL/INVALID */
ws_handle *wh_retain(ws_handle *w);
void wh_release(ws_handle *w);
HANDLE wh_raw(const ws_handle *w); /* borrowed raw handle; NULL if w is NULL */

/* --------------------------------------------------------------------- fds */
int fs_read_all(HANDLE h, strbuf *out);      /* returns 0 ok */
/* One chunk: 1 = data, 0 = end of input, -1 = read error. A console is read
   with ReadConsoleW, everything else with ReadFile, so callers never mix the
   two species of handle. */
int fs_read_chunk(HANDLE h, char *buf, size_t cap, size_t *got);

/* Incremental line reader shared by grep/sed/awk. Reads 64 KiB chunks and
   returns one line at a time (trailing \r stripped, length kept in strbuf so
   embedded NUL bytes survive for grep -a). has_nul records whether any chunk
   seen so far contained a NUL byte. */
typedef struct {
    HANDLE h;
    char buf[65536];
    size_t len, pos;
    int eof;
    int has_nul;
} text_reader;

void text_reader_init(text_reader *r, HANDLE h);
/* 1 = a line was produced, 0 = EOF, -1 = read error. had_nl reports whether
   the line ended with a real newline; it may be NULL. */
int text_reader_line(text_reader *r, strbuf *line, int *had_nl);
char *fs_read_all_str(HANDLE h);             /* malloc'd, NULL on error */
int fs_open_read(const char *path, HANDLE *out);     /* "-" => stdin */
int fs_open_write(const char *path, int append, HANDLE *out);
int fs_open_write_flags(const char *path, int append, int notrunc, HANDLE *out);
int fs_open_rdwr(const char *path, HANDLE *out);
int ws_file_same(const char *a, const char *b);
void fs_close(HANDLE h);
int fs_write_all(HANDLE h, const char *data, size_t len);
int fs_is_stdout_console(void);
int xwrite_str(const char *path, const char *data, size_t len, int append);

/* Pipes and Ctrl+C: Windows has neither SIGPIPE nor a per-thread interrupt, so
   both are modelled as flags the producers poll. */
int ws_pipe_broken(void);   /* this thread's stdout/stderr hit a closed pipe */
int ws_interrupted(void);   /* Ctrl+C was pressed since the last clear */
int ws_cancel_requested(void); /* Ctrl+C or the containing job's kill flag */
void ws_interrupt(void);
void ws_interrupt_clear(void);
void ws_enable_console_vt(HANDLE h); /* turn on ANSI escape handling when possible */

/* --------------------------------------------------------------- directory */
typedef struct {
    HANDLE h;
    WIN32_FIND_DATAW fd;
    int first;
    int done;
    char *pattern;
} diriter;

typedef struct {
    char *name;
    unsigned long long size;
    int is_dir;
    int is_link;
    unsigned attrs;
    FILETIME mtime;
} direntry;

int dir_open(diriter *it, const char *path);       /* 0 ok */
int dir_next(diriter *it, direntry *ent);          /* 1 entry, 0 end, -1 error */
void dir_close(diriter *it);

/* -------------------------------------------------------------------- misc */
void ws_seterr_from_win32(DWORD err);
const char *ws_strerror(void);                     /* errno text */
int ws_file_exists(const char *path);
int ws_is_dir(const char *path);
int ws_is_named_pipe_path(const char *path);
unsigned long long ws_file_size(const char *path);
int ws_entry_info(const char *path, direntry *e);
int ws_glob(const char *pattern, strvec *out);     /* pathname expansion */

/* ---------------------------------------------------- identity and umask */
/* Windows has no uid/gid and dozens of unPOSIX group names, so the whole
   account is folded into one POSIX identity: uid 1000 / gid 100 with the group
   name "users". The account name is what actually identifies the user. */
#define WS_MAP_UID 1000u
#define WS_MAP_GID 100u
#define WS_MAP_GROUP "users"
typedef struct {
    unsigned long uid;
    unsigned long gid;
    char user[128];
    char domain[128];
    char gname[128];
} ws_identity;

int ws_ident(ws_identity *out);          /* 0 ok; -1 when the token is unreadable */
const char *ws_user_name(void);   /* account name of the token user, never NULL */
const char *ws_group_name(void);  /* primary group name, never NULL */
int ws_groups(unsigned long *rids, strvec *names, int max);

unsigned ws_umask_get(void);
void ws_umask_set(unsigned value);
void ws_umask_apply(const char *path);   /* honour the owner write bit on create */

/* time helpers */
long long filetime_to_unix(FILETIME ft);
void fmt_time(time_t t, const char *fmt, strbuf *sb);  /* localtime + strftime */

#endif /* WS_H */
