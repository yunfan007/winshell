/* ============================================================================
 * arc.h — 引用计数句柄的公开契约
 *
 * 所有权规则
 *   - 强句柄 hnd 维持对象存活；retain 与 release 必须严格配对；
 *   - 弱引用 wref 不维持存活，arc_weak_lock 返回新的强句柄或 NULL，
 *     绝不返回悬垂指针；
 *   - 对象的出边通过 scan 钩子声明，收集器据此找环；析构函数只释放
 *     非 ARC 资源，子对象由运行时释放。
 *
 * 这些规则是内存安全的基础：违反它们不会立刻崩溃，但会在压力下变成
 * UAF 或泄漏，因此新增对象类型时必须同时提供 dtor 与 scan。
 * ==========================================================================*/
#ifndef ARC_H
#define ARC_H

#include <stdint.h>
#include <stddef.h>

#define ARC_MAGIC_LIVE 0x4C435241u /* 'ARCL' */
#define ARC_MAGIC_DEAD 0x44434552u /* 'RECD' */

typedef struct arc_hdr arc_hdr;
typedef arc_hdr *hnd; /* a strong handle */
typedef struct arc_weak wref;

typedef void (*arc_dtor_fn)(hnd self);
typedef void (*arc_visit_fn)(hnd child, void *ctx);
typedef void (*arc_scan_fn)(hnd self, arc_visit_fn visit, void *ctx);

enum {
    ARC_F_MARK = 1u << 0,  /* reachable from an external root (cycle GC) */
    ARC_F_DYING = 1u << 1, /* being torn down: refcount no longer honoured */
    ARC_F_GARBAGE = 1u << 2, /* cycle collector decided this object dies */
};

typedef enum {
    ARC_T_NONE = 0,
    ARC_T_SHELL,
    ARC_T_JOB,
    ARC_T_CMDLIST,
    ARC_T_ANDOR,
    ARC_T_PIPELINE,
    ARC_T_CMD,
    ARC_T_WORD,
    ARC_T_WSEG,
    ARC_T_REDIR,
    ARC_T_TOKEN,
    ARC_T_CASE,
    ARC_T_FILE,
    ARC_T_COUNT
} arc_type;

struct arc_hdr {
    uint32_t magic;
    volatile int32_t strong;
    int32_t weak;
    int32_t gc_refs; /* refs coming from other live objects, per collection */
    uint16_t type;
    uint16_t flags;
    arc_dtor_fn dtor;
    arc_scan_fn scan;
    struct arc_hdr *prev;
    struct arc_hdr *next;
    struct arc_weak *weaks;
    size_t payload;
    const char *file; /* creation site, for leak reports */
    int line;
};

/* payload of a handle, as the concrete object type */
#define ARC_OBJ(T, h) ((T *)(h))
#define ARC_PAYLOAD(h) ((void *)((arc_hdr *)(h) + 1))

/* --- lifetime ------------------------------------------------------------ */
hnd arc_new(size_t payload, arc_type type, const char *file, int line);
void arc_hooks(hnd h, arc_dtor_fn dtor, arc_scan_fn scan);
hnd arc_retain_(hnd h, const char *file, int line);
void arc_release_(hnd h, const char *file, int line);

/* Allocate a T whose first member is an arc_hdr. The header is allocated by the
   runtime, so the payload is everything that follows it. */
#define arc_new_obj(T, kind) \
    ((T *)arc_new(sizeof(T) - sizeof(arc_hdr), (kind), __FILE__, __LINE__))
#define arc_retain(h) arc_retain_((hnd)(h), __FILE__, __LINE__)
#define arc_retain_as(T, h) ((T *)arc_retain_((hnd)(h), __FILE__, __LINE__))
#define arc_release(h) arc_release_((hnd)(h), __FILE__, __LINE__)

/* --- weak references ----------------------------------------------------- */
wref *arc_weak(hnd h);
hnd arc_weak_lock(wref *w); /* new strong handle, or NULL once dead */
void arc_weak_drop(wref *w); /* always safe, also after the target died */
int arc_weak_alive(wref *w);

/* --- cycle collection ---------------------------------------------------- */
/* Requires a quiescent graph (no other thread is mutating it): call between
   commands, after background jobs have been waited for, and at shutdown. */
size_t arc_collect(void);

/* --- diagnostics --------------------------------------------------------- */
size_t arc_live_objects(void);
size_t arc_total_free(void);
size_t arc_bad_releases(void);
size_t arc_collected_cycles(void);
const char *arc_type_name(uint16_t type);
void arc_report(int verbose);

#endif /* ARC_H */
