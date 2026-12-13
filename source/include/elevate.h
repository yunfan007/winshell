/* ============================================================================
 * elevate.h — 提权客户端协议与 API
 *
 * 对外能力：探测守护进程、认证并缓存令牌（sudo 300 秒 / su 永久）、
 * 以 SYSTEM 执行一条命令、查询状态、撤销会话、维护 root 上下文。
 *
 * AUTH 帧末尾的 u32 ttl_seconds 是本轮新增字段：0 表示永久，上限 86400；
 * 旧守护进程会忽略多余字节，新守护进程缺省 300 秒，因此前后兼容。
 * ==========================================================================*/
#ifndef WS_ELEVATE_H
#define WS_ELEVATE_H

#include <windows.h>
#include <stdint.h>
#include <stddef.h>

#define WS_EL_PIPE_NAME      L"\\\\.\\pipe\\winshell-elevate-v1"
#define WS_EL_PIPE_SUFFIX    L"winshell-elevate-v1"
#define WS_EL_MAGIC          0x4C455357u  /* 'WSEL' */
#define WS_EL_VERSION        1u

#define WS_EL_MAX_FRAME      (1u << 20)   /* 1 MiB for control frames */
#define WS_EL_STREAM_LIMIT   (480u << 10) /* stdout and stderr are captured up to
                                             this each; the rest is drained and
                                             discarded so a chatty command cannot
                                             exhaust memory or the frame limit */
#define WS_EL_TOKEN_BYTES    32
#define WS_EL_MAX_CONNECTIONS 8
#define WS_EL_SUDO_SECONDS   300         /* a sudo session lives 5 minutes */
#define WS_EL_SESSION_FOREVER 0u         /* `su`: no expiry until revocation */
#define WS_EL_RUN_TIMEOUT_MS  300000      /* one command may run 5 minutes */
#define WS_EL_LOGON_FAIL_MAX  5
#define WS_EL_LOGON_LOCK_SEC  60

/* operations */
enum {
    WS_EL_OP_PING = 1,
    WS_EL_OP_PONG = 2,
    WS_EL_OP_AUTH = 3,
    WS_EL_OP_AUTH_REPLY = 4,
    WS_EL_OP_RUN = 5,
    WS_EL_OP_RUN_REPLY = 6,
    WS_EL_OP_QUIT = 7,
    WS_EL_OP_QUIT_REPLY = 8,
    WS_EL_OP_STATUS = 9,
    WS_EL_OP_STATUS_REPLY = 10
};

/* status codes, shared by every reply */
enum {
    WS_EL_OK = 0,
    WS_EL_ERR_PROTO = 1,   /* malformed frame */
    WS_EL_ERR_AUTH = 2,    /* bad user name or password */
    WS_EL_ERR_LOCKED = 3,  /* too many failures, try again later */
    WS_EL_ERR_SESSION = 4, /* unknown or expired session token */
    WS_EL_ERR_DENIED = 5,  /* authenticated but not allowed to elevate */
    WS_EL_ERR_SPAWN = 6,   /* could not start the child process */
    WS_EL_ERR_LIMIT = 7,   /* too many connections or output too large */
    WS_EL_ERR_IO = 8
};

typedef struct {
    uint16_t op;
    uint32_t length;
    const uint8_t *data;
} ws_el_frame;

/* --- wire.c: framing over a pipe handle, no allocation inside ------------- */
int ws_el_write_frame(HANDLE pipe, uint16_t op, const void *payload, uint32_t length);
/* Reads one frame into `buffer`. 0 ok, -1 io error, -2 protocol error. */
int ws_el_read_frame(HANDLE pipe, uint8_t *buffer, uint32_t capacity, ws_el_frame *out);

/* little endian put/get helpers, bounds checked by the caller */
static __inline void ws_el_put_u16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xFF);
    p[1] = (uint8_t)((v >> 8) & 0xFF);
}
static __inline void ws_el_put_u32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFF);
    p[1] = (uint8_t)((v >> 8) & 0xFF);
    p[2] = (uint8_t)((v >> 16) & 0xFF);
    p[3] = (uint8_t)((v >> 24) & 0xFF);
}
static __inline uint16_t ws_el_get_u16(const uint8_t *p) {
    return (uint16_t)(p[0] | ((uint16_t)p[1] << 8));
}
static __inline uint32_t ws_el_get_u32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

/* --- client side (shell) ------------------------------------------------- */
/* Connects to the daemon and verifies that the server really is our daemon:
   the pipe owner must run as SYSTEM and its image must be the installed (or,
   in a dev tree, the sibling) winshelld.exe. Without that check a local
   attacker could squat the pipe name and harvest passwords. */
int ws_elevate_connect(void);
void ws_elevate_disconnect(void);
int ws_elevate_available(void);
/* 0 on success with a usable token; otherwise the WS_EL_ERR_* code.
   `ttl_seconds` is WS_EL_SUDO_SECONDS for sudo and WS_EL_SESSION_FOREVER for su. */
int ws_elevate_authenticate(const char *user, const char *password,
                            unsigned ttl_seconds,
                            uint8_t token[WS_EL_TOKEN_BYTES]);
/* Win32 code of the last failed LogonUserW (0 when the last attempt worked). */
unsigned ws_elevate_logon_error(void);
int ws_elevate_run(const uint8_t token[WS_EL_TOKEN_BYTES], const char *command_line,
                   int *exit_code, char **out_text, size_t *out_len,
                   char **err_text, size_t *err_len);
int ws_elevate_revoke(const uint8_t token[WS_EL_TOKEN_BYTES]);
/* Fills a human readable status line; returns 0 when the daemon answered. */
int ws_elevate_status(char *buffer, size_t capacity);

/* --- cached session ------------------------------------------------------ */
/* `sudo` / `su` store the token here after a successful AUTH. The token is
   bound to this process id by the daemon. `ttl_seconds` 0 means "never
   expires" (su). */
int ws_session_available(void);                       /* 1 = fresh token cached */
int ws_session_install(const uint8_t token[WS_EL_TOKEN_BYTES], unsigned ttl_seconds);
int ws_session_copy(uint8_t token[WS_EL_TOKEN_BYTES]); /* 0 when none is cached */
void ws_session_forget(int revoke);
unsigned long long ws_session_seconds_left(void);     /* ULLONG_MAX when forever */
int ws_session_forever(void);

/* Root context: set only by `su` (this shell), or detected from a SYSTEM token
   (a command the daemon spawned for `sudo`/`su`).  It controls the prompt and
   `su` bookkeeping, not the forwarding decision; that is ws_forward_allowed. */
int ws_root_context(void);
void ws_root_context_enter(void);
void ws_root_context_leave(void);

/* Re-run `argv[0..argc-1]` through the daemon when a sudo/su session is cached,
   keeping the current directory and printing its output.
   1 = forwarded and *rc holds its exit status; 0 = not forwarded (no session,
   daemon unreachable, or the request was refused). */
int ws_elevate_forward(int argc, char **argv, int *rc);

/* 1 when this shell holds a live sudo/su token and may hand privileged commands
   to the daemon.  A SYSTEM child (the daemon's own winshell -c) has no token in
   its own process, so it is excluded and cannot forward in a loop. */
int ws_forward_allowed(void);

#endif /* WS_ELEVATE_H */
