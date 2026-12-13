/* ============================================================================
 * ident.c — POSIX 身份与 umask 在 Windows 上的映射
 *
 * Windows 没有 uid/gid，一个账户可能属于几十个语义不明的组。为了让
 * id、ls -l、stat 的输出稳定可读，这里把账户折叠成单一身份：
 *   uid=1000、user=Windows 账户名、gid=100、group=users、附加组仅 users。
 * 数字是常量，保证跨机器一致；真正的身份由账户名承载。
 *
 * umask 同样只做能兑现的部分：Windows 只有 FILE_ATTRIBUTE_READONLY 一个
 * 写位，因此只有 owner-write 位能落地，group/other 的 w 位只能报告、不能
 * 分别表达。这个差异在手册里明写，不假装与 POSIX 一致。
 * ==========================================================================*/
#include "shell.h"

/* --------------------------------------------------------------- identity */

typedef struct {
    unsigned long uid;
    unsigned long gid;
    char user[128];
    char domain[128];
    char gname[128];
} ident_cache;

static __declspec(thread) ident_cache t_ident;
static __declspec(thread) int t_ident_state; /* 0 unseen, 1 ok, -1 failed */

static int sid_rid(PSID sid, unsigned long *rid) {
    if (!sid || !IsValidSid(sid)) return -1;
    UINT n = *GetSidSubAuthorityCount(sid);
    if (n == 0) return -1;
    *rid = *GetSidSubAuthority(sid, (DWORD)(n - 1));
    return 0;
}

static void sid_name(PSID sid, char *name, size_t n, char *dom, size_t dn,
                     unsigned long rid) {
    wchar_t wname[128];
    wchar_t wdom[128];
    DWORD nl = (DWORD)(sizeof(wname) / sizeof(wname[0]));
    DWORD dl = (DWORD)(sizeof(wdom) / sizeof(wdom[0]));
    SID_NAME_USE use;
    name[0] = 0;
    if (dom && dn) dom[0] = 0;
    if (LookupAccountSidW(NULL, sid, wname, &nl, wdom, &dl, &use)) {
        char *u = w_to_u8(wname);
        if (u) {
            strncpy_s(name, n, u, _TRUNCATE);
            xfree(u);
        }
        if (dom && dn) {
            char *d = w_to_u8(wdom);
            if (d) {
                strncpy_s(dom, dn, d, _TRUNCATE);
                xfree(d);
            }
        }
        return;
    }
    /* well known groups (SYSTEM, Users, ...) still resolve; the rest get the
       numeric RID so the output is never empty */
    snprintf(name, n, "%lu", rid);
}

static int token_blob(HANDLE tok, TOKEN_INFORMATION_CLASS cls, void **out) {
    DWORD need = 0;
    *out = NULL;
    GetTokenInformation(tok, cls, NULL, 0, &need);
    if (need == 0) return -1;
    void *buf = xmalloc(need);
    if (!GetTokenInformation(tok, cls, buf, need, &need)) {
        xfree(buf);
        return -1;
    }
    *out = buf;
    return 0;
}

static int ident_load(ident_cache *ic) {
    HANDLE tok = NULL;
    memset(ic, 0, sizeof(*ic));
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok)) return -1;
    int rc = -1;
    TOKEN_USER *tu = NULL;
    TOKEN_PRIMARY_GROUP *tg = NULL;
    if (token_blob(tok, TokenUser, (void **)&tu) == 0) {
        if (sid_rid(tu->User.Sid, &ic->uid) == 0) {
            sid_name(tu->User.Sid, ic->user, sizeof(ic->user), ic->domain,
                     sizeof(ic->domain), ic->uid);
            rc = 0;
        }
        xfree(tu);
    }
    if (token_blob(tok, TokenPrimaryGroup, (void **)&tg) == 0) xfree(tg);
    CloseHandle(tok);
    if (rc == 0) {
        ic->uid = WS_MAP_UID;
        ic->gid = WS_MAP_GID;
        strncpy_s(ic->gname, sizeof(ic->gname), WS_MAP_GROUP, _TRUNCATE);
    }
    return rc;
}

int ws_ident(ws_identity *out) {
    if (t_ident_state == 0) t_ident_state = ident_load(&t_ident) == 0 ? 1 : -1;
    if (t_ident_state < 0) return -1;
    out->uid = t_ident.uid;
    out->gid = t_ident.gid;
    strncpy_s(out->user, sizeof(out->user), t_ident.user, _TRUNCATE);
    strncpy_s(out->domain, sizeof(out->domain), t_ident.domain, _TRUNCATE);
    strncpy_s(out->gname, sizeof(out->gname), t_ident.gname, _TRUNCATE);
    return 0;
}
/* the account name of the current user, or "unknown" */
const char *ws_user_name(void) {
    ws_identity id;
    if (ws_ident(&id) == 0 && id.user[0]) {
        strncpy_s(t_ident.user, sizeof(t_ident.user), id.user, _TRUNCATE);
        return t_ident.user;
    }
    return "unknown";
}

/* the primary group name of the current user, or "unknown" */
const char *ws_group_name(void) {
    if (t_ident_state == 0) t_ident_state = ident_load(&t_ident) == 0 ? 1 : -1;
    if (t_ident_state < 0 || !t_ident.gname[0]) return "unknown";
    return t_ident.gname;
}

/* 单一映射：本机身份只属于一个 POSIX 组，Windows 组列表不对外暴露 */
int ws_groups(unsigned long *rids, strvec *names, int max) {
    if (max < 1) return 0;
    rids[0] = WS_MAP_GID;
    if (names) sv_push(names, WS_MAP_GROUP);
    return 1;
}

/* ------------------------------------------------------------------ umask */

/* POSIX says the mask is per process, and a pipeline stage is a thread inside
   this process, so a plain process wide value is the right scope. */
static unsigned g_umask = 022;

unsigned ws_umask_get(void) {
    return g_umask;
}

void ws_umask_set(unsigned value) {
    g_umask = value & 0777u;
}

/* Called right after a file is created: only the owner write bit has a place to
   land (FILE_ATTRIBUTE_READONLY), and setting it clears w for all three classes
   because that is the only write bit Windows has. */
void ws_umask_apply(const char *path) {
    if (!path || !*path) return;
    /* a set bit means "take this permission away", so 0200 clears owner write */
    if (!(g_umask & 0200u)) return;
    wchar_t *w = path_to_win(path);
    DWORD attr = GetFileAttributesW(w);
    if (attr != INVALID_FILE_ATTRIBUTES && !(attr & FILE_ATTRIBUTE_DIRECTORY))
        SetFileAttributesW(w, attr | FILE_ATTRIBUTE_READONLY);
    xfree(w);
}
