/* ============================================================================
 * arc.c — 引用计数运行时（ARC）：强引用、弱引用、环收集
 *
 * 设计
 *   - 每个受管对象把 arc_hdr 放在结构体第一个成员，因此“对象指针”和
 *     “头指针”是同一个地址，业务代码仍然写 obj->field，生命周期交给运行时。
 *   - strong 计数归零即析构；析构函数只释放非 ARC 资源（字符串、句柄），
 *     子对象由运行时按 scan 钩子递归释放，避免“父先死、子悬垂”。
 *   - weak 不增加强计数；arc_weak_lock 要么返回一个新的强句柄，要么返回
 *     NULL，绝不返回可能已释放的裸指针——这是弱引用能防 UAF 的全部理由。
 *
 * 易错点
 *   - retain/release 必须成对，且 release 的次数要与 retain 完全一致；
 *     多释放会被识别成 bad release 并忽略，不会破坏堆，但仍属逻辑错误。
 *   - 对象标记 DYING 之后不再接受 retain；销毁中的对象计数不允许被减成负数。
 *   - 环收集要求对象图静止：只能在两条命令之间、后台作业归零后调用，
 *     绝不能在别的线程还在改图时扫描。
 *
 * 相关文档：《技术说明书》第 7 章；《工程手册》第 5 章内存矩阵。
 * ==========================================================================*/
#include "arc.h"
#include "ws.h"
#include <string.h>

/* One recursive lock protects the registry, the tombstones and the counters.
 * A critical section is used instead of an SRW lock because the hot paths nest:
 * arc_weak_lock checks the tombstone while holding the lock, and a bad release
 * is reported from inside another locked section. */
static CRITICAL_SECTION g_arc_cs;
static INIT_ONCE g_arc_once = INIT_ONCE_STATIC_INIT;

static BOOL CALLBACK arc_init_once(PINIT_ONCE once, PVOID param, PVOID *ctx) {
    (void)once;
    (void)param;
    (void)ctx;
    InitializeCriticalSection(&g_arc_cs);
    return TRUE;
}

static void arc_lock(void) {
    InitOnceExecuteOnce(&g_arc_once, arc_init_once, NULL, NULL);
    EnterCriticalSection(&g_arc_cs);
}

static void arc_unlock(void) { LeaveCriticalSection(&g_arc_cs); }
static arc_hdr *g_live; /* registry of every live object */
static size_t g_live_count;
static size_t g_new_count;
static size_t g_free_count;
static size_t g_bad_release;
static size_t g_cycle_count;
static int g_collecting;

static const char *const g_type_names[ARC_T_COUNT] = {
    "none", "shell", "job",    "cmdlist", "andor", "pipeline", "cmd",
    "word", "wseg",  "redir",  "token",   "case",  "file",
    "str",  "array", "flag", "var", "vsave", "func", "hash", "procsub",
};

const char *arc_type_name(uint16_t type) {
    return type < ARC_T_COUNT ? g_type_names[type] : "?";
}

/* ------------------------------------------------------------- tombstones */
/* Recently freed headers stay remembered here so a stale handle is rejected by
   address alone. The table is fixed size and never allocates; when a bucket
   overflows the oldest entry is forgotten, which only weakens detection, never
   correctness. */
#define ARC_GRAVE_BUCKETS 512u
#define ARC_GRAVE_PER_BUCKET 16u

static arc_hdr *g_grave[ARC_GRAVE_BUCKETS][ARC_GRAVE_PER_BUCKET];
static unsigned char g_grave_pos[ARC_GRAVE_BUCKETS];

static unsigned grave_bucket(const void *p) {
    return (unsigned)(((uintptr_t)p >> 4) % ARC_GRAVE_BUCKETS);
}

static int grave_has(const void *p) {
    unsigned b = grave_bucket(p);
    int found = 0;
    arc_lock();
    for (unsigned i = 0; i < ARC_GRAVE_PER_BUCKET; i++)
        if (g_grave[b][i] == (arc_hdr *)p) {
            found = 1;
            break;
        }
    arc_unlock();
    return found;
}

static void grave_add(arc_hdr *h) {
    unsigned b = grave_bucket(h);
    arc_lock();
    g_grave[b][g_grave_pos[b]++ % ARC_GRAVE_PER_BUCKET] = h;
    arc_unlock();
}

/* An address that gets handed out again is alive once more, so its tombstone
   must go: otherwise a fresh object at a recycled address would be mistaken
   for a dead handle (address reuse would turn the guard into a false positive). */
static void grave_recycle(arc_hdr *h) {
    unsigned b = grave_bucket(h);
    arc_lock();
    for (unsigned i = 0; i < ARC_GRAVE_PER_BUCKET; i++)
        if (g_grave[b][i] == h) g_grave[b][i] = NULL;
    arc_unlock();
}

/* ------------------------------------------------------------------ registry */

static void registry_add(arc_hdr *h) {
    arc_lock();
    h->prev = NULL;
    h->next = g_live;
    if (g_live) g_live->prev = h;
    g_live = h;
    g_live_count++;
    arc_unlock();
}

/* 从活动表摘除。表是带 prev/next 的双向链表，删除是 O(1)；表内顺序不稳定，
 * 报告顺序不代表创建顺序。
 */
static void registry_del(arc_hdr *h) {
    arc_lock();
    if (h->prev) h->prev->next = h->next;
    else if (g_live == h) g_live = h->next;
    if (h->next) h->next->prev = h->prev;
    h->prev = h->next = NULL;
    if (g_live_count) g_live_count--;
    arc_unlock();
}

/* 分配一个受管对象：头部 + payload 一次分配，返回头指针（也就是对象指针）。
 * 计数从 1 开始，调用方拿到即拥有一个强引用；注册进全局表以便泄漏报告，
 * 并记录创建位置（file:line）——泄漏时能直接指到 new 的那一行。
 * payload 为 0 也允许，用于纯标记对象。
 */

hnd arc_new(size_t payload, arc_type type, const char *file, int line) {
    /* sizeof(arc_hdr) + payload 不能回绕：否则 ws_malloc 只拿到一个小块，
       后面的 memset 却按回绕前的长度写，直接踩穿堆。 */
    if (payload > (size_t)-1 - sizeof(arc_hdr)) {
        fputs("winshell: ARC payload size overflow\n", stderr);
        ExitProcess(127);
    }
    arc_hdr *h = (arc_hdr *)ws_malloc(sizeof(arc_hdr) + payload, file, line);
    grave_recycle(h);
    memset(h, 0, sizeof(arc_hdr) + payload);
    h->magic = ARC_MAGIC_LIVE;
    h->strong = 1;
    h->type = (uint16_t)type;
    h->payload = payload;
    h->file = file;
    h->line = line;
    registry_add(h);
    arc_lock();
    g_new_count++;
    arc_unlock();
    return h;
}

/* 给对象挂析构与扫描钩子。必须在对象发布给其他模块之前调用，
 * 之后再改会让收集器看到不一致的图。
 */
void arc_hooks(hnd h, arc_dtor_fn dtor, arc_scan_fn scan) {
    if (!h) return;
    arc_lock();
    if (!grave_has(h) && h->magic == ARC_MAGIC_LIVE && !(h->flags & ARC_F_DYING)) {
        h->dtor = dtor;
        h->scan = scan;
    }
    arc_unlock();
}

/* ---------------------------------------------------- strings / arrays / flags */

static void astr_dtor(hnd self) {
    arc_str *s = (arc_str *)self;
    if (s->data) xfree(s->data);
    s->data = NULL;
    s->len = s->cap = 0;
}

arc_str *astr_new_n(const char *text, size_t n) {
    if (!text) return NULL;
    arc_str *s = arc_new_obj(arc_str, ARC_T_STR);
    arc_hooks((hnd)s, astr_dtor, NULL);
    s->data = (char *)xmalloc(n + 1);
    if (n) memcpy(s->data, text, n);
    s->data[n] = 0;
    s->len = n;
    s->cap = n + 1;
    return s;
}

arc_str *astr_new(const char *text) {
    return text ? astr_new_n(text, strlen(text)) : NULL;
}

arc_str *astr_steal(char *owned) {
    if (!owned) return NULL;
    arc_str *s = arc_new_obj(arc_str, ARC_T_STR);
    arc_hooks((hnd)s, astr_dtor, NULL);
    s->data = owned;
    s->len = strlen(owned);
    s->cap = s->len + 1;
    return s;
}

const char *astr_cstr(const arc_str *s) { return (s && s->data) ? s->data : ""; }
size_t astr_len(const arc_str *s) { return s ? s->len : 0; }

void astr_set_steal(arc_str **slot, char *owned) {
    if (!slot) {
        if (owned) xfree(owned);
        return;
    }
    arc_str *ns = astr_steal(owned);
    if (*slot) arc_release(*slot);
    *slot = ns;
}

void astr_set_n(arc_str **slot, const char *text, size_t n) {
    if (!slot) return;
    if (!text) {
        if (*slot) arc_release(*slot);
        *slot = NULL;
        return;
    }
    arc_str *ns = astr_new_n(text, n);
    if (*slot) arc_release(*slot);
    *slot = ns;
}

void astr_set(arc_str **slot, const char *text) {
    if (!text) {
        if (slot && *slot) {
            arc_release(*slot);
            *slot = NULL;
        }
        return;
    }
    astr_set_n(slot, text, strlen(text));
}

void astr_append(arc_str **slot, const char *s, size_t n) {
    if (!slot || !s) return;
    if (!*slot) *slot = astr_new("");
    arc_str *a = *slot;
    if (n == 0) return;
    /* s 可能指向正在被 realloc 的旧缓冲区：先记下偏移，扩容后修正。 */
    size_t off = (size_t)-1;
    if (a->data && s >= a->data && s <= a->data + a->len) off = (size_t)(s - a->data);
    size_t need = a->len + n + 1;
    if (need > a->cap) {
        size_t cap = a->cap ? a->cap : 16;
        while (cap < need) cap *= 2;
        a->data = (char *)xrealloc(a->data, cap);
        a->cap = cap;
    }
    if (off != (size_t)-1) s = a->data + off;
    memcpy(a->data + a->len, s, n);
    a->len += n;
    a->data[a->len] = 0;
}

static void arcarr_dtor(hnd self) {
    arc_array *a = (arc_array *)self;
    if (a->items) xfree(a->items);
    a->items = NULL;
    a->count = a->cap = 0;
}

static void arcarr_scan(hnd self, arc_visit_fn visit, void *ctx) {
    arc_array *a = (arc_array *)self;
    for (size_t i = 0; i < a->count; i++)
        if (a->items[i]) visit(a->items[i], ctx);
}

arc_array *arcarr_new(void) {
    arc_array *a = arc_new_obj(arc_array, ARC_T_ARRAY);
    arc_hooks((hnd)a, arcarr_dtor, arcarr_scan);
    return a;
}

void arcarr_push(arc_array *v, hnd item) {
    if (!v || !item) return;
    if (v->count == v->cap) {
        size_t cap = v->cap ? v->cap * 2 : 4;
        v->items = (hnd *)xrealloc(v->items, cap * sizeof(*v->items));
        v->cap = cap;
    }
    v->items[v->count++] = item;
}

void arcarr_clear(arc_array *v) {
    if (!v) return;
    for (size_t i = 0; i < v->count; i++)
        if (v->items[i]) arc_release(v->items[i]);
    v->count = 0;
}

size_t arcarr_count(const arc_array *v) { return v ? v->count : 0; }
hnd arcarr_get(const arc_array *v, size_t i) {
    return (v && i < v->count) ? v->items[i] : NULL;
}

hnd arcarr_take(arc_array *v, size_t i) {
    if (!v || i >= v->count) return NULL;
    hnd h = v->items[i];
    if (i + 1 < v->count)
        memmove(&v->items[i], &v->items[i + 1], (v->count - i - 1) * sizeof(*v->items));
    v->count--;
    return h;
}

arc_array *astrvec_new(void) { return arcarr_new(); }
void astrvec_clear(arc_array *v) { arcarr_clear(v); }
void astrvec_push(arc_array *v, const char *s) {
    if (!v) return;
    arcarr_push(v, (hnd)astr_new(s ? s : ""));
}

void astrvec_push_steal(arc_array *v, char *owned) {
    if (!v) {
        if (owned) xfree(owned);
        return;
    }
    arc_str *s = astr_steal(owned);
    arcarr_push(v, (hnd)(s ? s : astr_new("")));
}

const char *astrvec_get(const arc_array *v, size_t i) {
    return astr_cstr((const arc_str *)arcarr_get(v, i));
}

size_t astrvec_count(const arc_array *v) { return arcarr_count(v); }

void astrvec_remove(arc_array *v, size_t i) {
    hnd h = arcarr_take(v, i);
    if (h) arc_release(h);
}

arc_flag *aflag_new(int32_t initial) {
    arc_flag *f = arc_new_obj(arc_flag, ARC_T_FLAG);
    arc_hooks((hnd)f, NULL, NULL); /* no children, no external resource */
    f->value = initial;
    return f;
}

int aflag_get(const arc_flag *f) {
    if (!f) return 0;
    return (int)InterlockedCompareExchange((volatile LONG *)&f->value, 0, 0);
}

void aflag_set(arc_flag *f, int32_t value) {
    if (f) InterlockedExchange((volatile LONG *)&f->value, (LONG)value);
}

int aflag_exchange(arc_flag *f, int32_t value) {
    if (!f) return 0;
    return (int)InterlockedExchange((volatile LONG *)&f->value, (LONG)value);
}

/* -------------------------------------------------------------------- weak */

struct arc_weak {
    arc_hdr *target;
    struct arc_weak *next;
    int alive;
};

/* 为一个对象建立弱引用。弱引用登记在对象的弱链表里，对象销毁时统一
 * 置空，因此 weak_lock 永远不会返回已释放的指针。
 */
wref *arc_weak(hnd h) {
    if (!h) return NULL;
    arc_lock();
    if (grave_has(h) || h->magic != ARC_MAGIC_LIVE || (h->flags & ARC_F_DYING)) {
        arc_unlock();
        return NULL;
    }
    wref *w = (wref *)ws_calloc(1, sizeof(*w), __FILE__, __LINE__);
    w->target = h;
    w->alive = 1;
    w->next = h->weaks;
    h->weaks = w;
    h->weak++;
    arc_unlock();
    return w;
}

/* 尝试把弱引用提升为强引用：对象仍存活则计数加一并返回句柄，否则返回
 * NULL。整个检查与加计数在同一把锁内完成，避免“检查后被释放”的竞态。
 */
hnd arc_weak_lock(wref *w) {
    if (!w) return NULL;
    arc_lock();
    arc_hdr *t = w->target;
    hnd out = NULL;
    if (t && w->alive && !grave_has(t) && t->magic == ARC_MAGIC_LIVE &&
        !(t->flags & ARC_F_DYING) && t->strong > 0 && t->strong < INT32_MAX) {
        InterlockedIncrement((volatile LONG *)&t->strong);
        out = t;
    }
    arc_unlock();
    return out;
}

/* 只查询弱引用是否仍指向存活对象，不提升、不加计数，因此结果只具有
 * 瞬时参考价值。
 */
int arc_weak_alive(wref *w) {
    if (!w) return 0;
    arc_lock();
    int alive = w->alive && w->target != NULL;
    arc_unlock();
    return alive;
}

/* 释放弱引用本身（不是对象），从对象的弱链表里摘除并释放 wref。
 */
void arc_weak_drop(wref *w) {
    if (!w) return;
    arc_lock();
    arc_hdr *t = w->target;
    if (t) {
        wref **link = &t->weaks;
        while (*link) {
            if (*link == w) {
                *link = w->next;
                break;
            }
            link = &(*link)->next;
        }
        if (t->weak > 0) t->weak--;
    }
    w->target = NULL;
    w->alive = 0;
    w->next = NULL;
    arc_unlock();
    ws_free(w, __FILE__, __LINE__);
}

/* the object is going away: every weak ref must stop pointing at it */
static void detach_weaks(arc_hdr *h) {
    arc_lock();
    for (wref *w = h->weaks; w; w = w->next) {
        w->target = NULL;
        w->alive = 0;
    }
    h->weaks = NULL;
    h->weak = 0;
    arc_unlock();
}

/* ------------------------------------------------------------------- vector */
/* Small teardowns must not allocate, so the first N slots live on the stack. */
#define ARC_VEC_INLINE 16

typedef struct {
    arc_hdr *inl[ARC_VEC_INLINE];
    arc_hdr **items;
    size_t count;
    size_t cap;
} arc_vec;

static void vec_init(arc_vec *v) {
    v->items = v->inl;
    v->count = 0;
    v->cap = ARC_VEC_INLINE;
}

static void vec_push(arc_vec *v, arc_hdr *h) {
    if (v->count == v->cap) {
        size_t cap = v->cap * 2;
        arc_hdr **p;
        if (v->items == v->inl) {
            p = (arc_hdr **)ws_malloc(cap * sizeof(arc_hdr *), __FILE__, __LINE__);
            memcpy(p, v->inl, sizeof(v->inl));
        } else {
            p = (arc_hdr **)ws_realloc(v->items, cap * sizeof(arc_hdr *), __FILE__, __LINE__);
        }
        v->items = p;
        v->cap = cap;
    }
    v->items[v->count++] = h;
}

static void vec_free(arc_vec *v) {
    if (v->items && v->items != v->inl) ws_free(v->items, __FILE__, __LINE__);
    v->items = NULL;
    v->count = v->cap = 0;
}

/* --------------------------------------------------------------- teardown */

static void bad_release_ptr(const void *p, const char *file, int line) {
    arc_lock();
    g_bad_release++;
    arc_unlock();
    fprintf(stderr, "winshell: arc: release/retain of dead handle %p at %s:%d\n", p,
            file ? file : "?", line);
}

static void bad_release(arc_hdr *h, const char *file, int line) {
    arc_lock();
    g_bad_release++;
    arc_unlock();
    fprintf(stderr, "winshell: arc: release/retain of dead %s handle %s:%d at %s:%d\n",
            arc_type_name(h->type), h->file ? h->file : "?", h->line, file ? file : "?", line);
}

static void drain(arc_vec *pending);

/* 强计数减一。归零时不立刻递归析构，而是把对象推进 pending 队列，
 * 由 drain 循环处理——递归析构长链表会把栈打爆，迭代才安全。
 * 计数已经为 0 或对象处于 DYING 时再次 release 属于逻辑错误：
 * 记一次 bad release 并忽略，绝不把计数减成负数。
 */
static void dec_ref(arc_hdr *h, arc_vec *pending, const char *file, int line) {
    if (!h) return;
    if (grave_has(h)) { /* remembered dead address: never dereference it */
        bad_release_ptr(h, file, line);
        return;
    }
    if (h->magic != ARC_MAGIC_LIVE) {
        bad_release(h, file, line);
        return;
    }
    if (h->flags & ARC_F_DYING) {
        /* a back edge into a subgraph that is already being torn down: the
           counter is informational from here on, but it must not go negative
           or the collector's "outside ref" test would read nonsense */
        LONG left = InterlockedDecrement((volatile LONG *)&h->strong);
        if (left < 0) InterlockedIncrement((volatile LONG *)&h->strong);
        return;
    }
    LONG left = InterlockedDecrement((volatile LONG *)&h->strong);
    if (left > 0) return;
    if (left < 0) {
        InterlockedIncrement((volatile LONG *)&h->strong);
        bad_release(h, file, line);
        return;
    }
    vec_push(pending, h);
}

static void visit_dec(hnd child, void *ctx) { dec_ref((arc_hdr *)child, (arc_vec *)ctx, __FILE__, __LINE__); }

/* 析构单个对象：先标记 DYING，断开所有弱引用（让 weak_lock 立刻返回 NULL），
 * 再把对象的出边逐个 dec_ref 放进 pending，最后调用户 dtor 释放非 ARC 资源。
 * 出边只是“记账”并进入 pending，真正的析构由 drain 在下一轮迭代完成，所以
 * dtor 看到的子对象此刻仍然存活；反过来，先记出边也能防止 dtor 里的 retain
 * 把一个已经进入待销毁队列的对象又“复活”成半死状态。
 */
static void destroy_one(arc_hdr *o, arc_vec *pending) {
    o->flags |= ARC_F_DYING;
    registry_del(o);
    detach_weaks(o);
    if (o->scan) o->scan(o, visit_dec, pending);
    if (o->dtor) o->dtor(o);
    o->magic = ARC_MAGIC_DEAD;
    o->strong = 0;
    o->dtor = NULL;
    o->scan = NULL;
    grave_add(o);
    arc_lock();
    g_free_count++;
    arc_unlock();
    ws_free(o, __FILE__, __LINE__);
}

/* A plain index loop gives breadth-first teardown, so a 100k-long sibling
   chain cannot overflow the C stack the way a recursive release would. */
static void drain(arc_vec *pending) {
    for (size_t i = 0; i < pending->count; i++) {
        arc_hdr *o = pending->items[i];
        if (o->magic != ARC_MAGIC_LIVE) continue;
        destroy_one(o, pending);
    }
    vec_free(pending);
}

hnd arc_retain_(hnd h, const char *file, int line) {
    if (!h) return NULL;
    arc_lock();
    if (grave_has(h)) {
        arc_unlock();
        bad_release_ptr(h, file, line);
        return NULL; /* never hand a dead handle back to the caller */
    }
    if (h->magic != ARC_MAGIC_LIVE || (h->flags & ARC_F_DYING) || h->strong <= 0) {
        arc_unlock();
        bad_release_ptr(h, file, line);
        return NULL;
    }
    if (h->strong == INT32_MAX) { /* absurd, but never wrap into a negative */
        arc_unlock();
        bad_release_ptr(h, file, line);
        return NULL;
    }
    h->strong++;
    arc_unlock();
    return h;
}

void arc_release_(hnd h, const char *file, int line) {
    if (!h) return;
    arc_vec pending;
    vec_init(&pending);
    dec_ref(h, &pending, file, line);
    if (pending.count) drain(&pending);
}

/* ----------------------------------------------------------------- cycles */

static void visit_count(hnd child, void *ctx) {
    (void)ctx;
    arc_hdr *c = child;
    if (c && c->magic == ARC_MAGIC_LIVE && !(c->flags & ARC_F_DYING)) c->gc_refs++;
}

static void visit_mark(hnd child, void *ctx) {
    arc_hdr *c = child;
    arc_vec *stack = (arc_vec *)ctx;
    if (!c || c->magic != ARC_MAGIC_LIVE || (c->flags & ARC_F_DYING)) return;
    if (c->flags & ARC_F_MARK) return;
    c->flags |= ARC_F_MARK;
    vec_push(stack, c);
}



static void visit_release_live(hnd child, void *ctx) {
    arc_hdr *c = (arc_hdr *)child;
    if (!c || (c->flags & ARC_F_GARBAGE)) return;
    dec_ref(c, (arc_vec *)ctx, __FILE__, __LINE__);
}

/* 环收集：先对所有对象做一次“外部引用计数”统计（visit_count），
 * 计数为 0 的说明只被环内部引用，标记后统一回收。
 * 采用标记-清扫而非引用计数，是因为环无法靠计数归零发现；
 * 要求对象图静止（没有其他线程在改图），否则统计结果不可信。
 * 返回回收的对象数，供诊断输出。
 */
size_t arc_collect(void) {
    if (InterlockedCompareExchange((volatile LONG *)&g_collecting, 1, 0) != 0) return 0;

    arc_vec all, stack, garbage;
    vec_init(&all);
    vec_init(&stack);
    vec_init(&garbage);

    arc_lock();
    for (arc_hdr *h = g_live; h; h = h->next) vec_push(&all, h);
    arc_unlock();

    for (size_t i = 0; i < all.count; i++) {
        all.items[i]->gc_refs = 0;
        all.items[i]->flags &= (uint16_t)~ARC_F_MARK;
    }
    for (size_t i = 0; i < all.count; i++) {
        arc_hdr *h = all.items[i];
        if (h->scan) h->scan(h, visit_count, NULL);
    }

    /* an object with more strong refs than internal edges has an outside owner */
    for (size_t i = 0; i < all.count; i++) {
        arc_hdr *h = all.items[i];
        if (h->strong > h->gc_refs && !(h->flags & ARC_F_MARK)) {
            h->flags |= ARC_F_MARK;
            vec_push(&stack, h);
        }
    }
    while (stack.count) {
        arc_hdr *h = stack.items[--stack.count];
        if (h->scan) h->scan(h, visit_mark, &stack);
    }

    for (size_t i = 0; i < all.count; i++)
        if (!(all.items[i]->flags & ARC_F_MARK)) vec_push(&garbage, all.items[i]);

    size_t freed = 0;
    if (garbage.count) {
        /* Mark every member before touching any edge. A plain visit_dec sweep
           would push cycle members with zeroed counts into drain(), free them,
           and then the loop below would dereference the freed headers. */
        for (size_t i = 0; i < garbage.count; i++)
            garbage.items[i]->flags |= ARC_F_DYING | ARC_F_GARBAGE;

        /* Release only edges that leave the cycle. Edges inside it die with the
           objects and must not be decremented individually. */
        arc_vec pending;
        vec_init(&pending);
        for (size_t i = 0; i < garbage.count; i++) {
            arc_hdr *g = garbage.items[i];
            if (g->scan) g->scan(g, visit_release_live, &pending);
        }
        if (pending.count) drain(&pending);

        /* No scan() here: their outgoing edges are either already released
           (live targets) or intentionally dropped with the cycle itself. */
        for (size_t i = 0; i < garbage.count; i++) {
            arc_hdr *g = garbage.items[i];
            if (g->magic != ARC_MAGIC_LIVE) continue;
            registry_del(g);
            detach_weaks(g);
            if (g->dtor) g->dtor(g);
            g->magic = ARC_MAGIC_DEAD;
            g->strong = 0;
            grave_add(g);
            ws_free(g, __FILE__, __LINE__);
            freed++;
        }
    }
    vec_free(&stack);
    vec_free(&garbage);
    vec_free(&all);

    arc_lock();
    g_cycle_count += freed;
    g_free_count += freed;
    arc_unlock();
    InterlockedExchange((volatile LONG *)&g_collecting, 0);
    return freed;
}

/* ------------------------------------------------------------ diagnostics */

size_t arc_live_objects(void) { return g_live_count; }
size_t arc_total_free(void) { return g_free_count; }
size_t arc_bad_releases(void) { return g_bad_release; }
size_t arc_collected_cycles(void) { return g_cycle_count; }

/* 打印诊断：活动对象数、按类型统计、坏释放次数；verbose 时逐条列出
 * 存活对象的类型与创建位置。只在调试与退出时调用。
 */
void arc_report(int verbose) {
    size_t per_type[ARC_T_COUNT];
    memset(per_type, 0, sizeof(per_type));
    /* A fixed snapshot of *values*, never of pointers: printing a header after
       the lock is dropped would be a use-after-free if the object died in
       between (the file/line strings are static, so copying them is enough). */
    struct {
        uint16_t type;
        int32_t strong;
        int32_t weak;
        const char *file;
        int line;
    } sample[40];
    size_t nsample = 0;
    arc_lock();
    for (arc_hdr *h = g_live; h; h = h->next) {
        if (h->type < ARC_T_COUNT) per_type[h->type]++;
        if (verbose && nsample < 40) {
            sample[nsample].type = h->type;
            sample[nsample].strong = h->strong;
            sample[nsample].weak = h->weak;
            sample[nsample].file = h->file;
            sample[nsample].line = h->line;
            nsample++;
        }
    }
    size_t total = g_live_count;
    size_t news = g_new_count;
    size_t freed = g_free_count;
    size_t bad = g_bad_release;
    size_t cyc = g_cycle_count;
    arc_unlock();

    if (verbose) {
        for (size_t i = 0; i < nsample; i++) {
            fprintf(stderr, "  live %-8s strong=%d weak=%d %s:%d\n",
                    arc_type_name(sample[i].type), (int)sample[i].strong,
                    (int)sample[i].weak, sample[i].file ? sample[i].file : "?",
                    sample[i].line);
        }
    }
    fprintf(stderr, "[winshell] arc: %zu live, %zu new, %zu freed, %zu bad, %zu cyclic\n", total,
            news, freed, bad, cyc);
    for (int t = 1; t < ARC_T_COUNT; t++)
        if (per_type[t]) fprintf(stderr, "  %-8s: %zu\n", arc_type_name((uint16_t)t), per_type[t]);
}
