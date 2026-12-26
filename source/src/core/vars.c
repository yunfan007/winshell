/* ============================================================================
 * vars.c — shell 变量表、变量属性（export/readonly/nameref）与环境块生成
 *
 * 变量条目本身是 ARC 对象（var），名字和值是 arc_str 句柄；表数组里保存
 * 强引用，删表时逐个 arc_release，由 scan 钩子释放字符串。变量按名称线性
 * 查找（变量数量是脚本级，不需要哈希）。
 *
 * nameref（declare -n / local -n）把目标变量名存在 value 字段里：读/写/
 * 导出/只读/删除通过 resolve_name() 沿引用链解析到真正的变量名，解析时
 * 保留原下标（r[1] 在 r -> arr 时解析为 arr[1]）。空引用的第一次赋值
 * 用来设置目标名，非法目标、只读目标与循环引用分别返回不同错误码。
 * 导出变量拼成 "K=V" 字符串数组（跳过 nameref 自身），由执行层组成
 * CreateProcessW 的环境块。
 * ==========================================================================*/
#include "shell.h"
#include <ctype.h>

enum { REF_RESOLVED = 0, REF_EMPTY = 1, REF_ERROR = -1 };

static void var_scan(hnd self, arc_visit_fn visit, void *ctx) {
    var *v = (var *)self;
    if (v->name) visit((hnd)v->name, ctx);
    if (v->value) visit((hnd)v->value, ctx);
}

static void var_saved_scan(hnd self, arc_visit_fn visit, void *ctx) {
    var_saved *sv = (var_saved *)self;
    if (sv->name) visit((hnd)sv->name, ctx);
    if (sv->value) visit((hnd)sv->value, ctx);
}

static var *var_new_entry(const char *name) {
    var *v = arc_new_obj(var, ARC_T_VAR);
    arc_hooks((hnd)v, NULL, var_scan);
    v->name = astr_new(name);
    v->value = NULL;
    v->exported = 0;
    v->readonly = 0;
    v->nameref = 0;
    v->integer = 0;
    v->lower = 0;
    v->upper = 0;
    v->trace = 0;
    v->array = 0;
    v->array_init = 0;
    return v;
}

/* 应用 declare 属性位。大小写属性互斥：只给 -l 设 lower 并清 upper，只给
 * -u 设 upper 并清 lower；同一次声明同时给 -l 与 -u 时按 bash 行为两个都清掉。 */
static void apply_attr_bits(var *v, int attrs) {
    if (attrs & VAR_F_EXPORTED) v->exported = 1;
    if (attrs & VAR_F_READONLY) v->readonly = 1;
    if (attrs & VAR_F_INTEGER) v->integer = 1;
    if (attrs & VAR_F_TRACE) v->trace = 1;
    if (attrs & VAR_F_ASSOC) v->array = 2;
    else if (attrs & VAR_F_INDEXED) v->array = 1;
    if ((attrs & (VAR_F_LOWER | VAR_F_UPPER)) == (VAR_F_LOWER | VAR_F_UPPER)) {
        v->lower = 0;
        v->upper = 0;
    } else if (attrs & VAR_F_LOWER) {
        v->lower = 1;
        v->upper = 0;
    } else if (attrs & VAR_F_UPPER) {
        v->upper = 1;
        v->lower = 0;
    }
}

void vars_init(varset *vs) {
    vs->items = NULL;
    vs->count = 0;
    vs->cap = 0;
}

void vars_free(varset *vs) {
    for (size_t i = 0; i < vs->count; i++)
        if (vs->items[i]) arc_release(vs->items[i]);
    if (vs->items) xfree(vs->items);
    vars_init(vs);
}

/* 线性查找：变量数量是脚本级（几十到几百），哈希的复杂度不值得。
 * 返回表内强引用的借用指针，调用方不得保存——删表/扩容会改变它。
 */
static var *find_var(varset *vs, const char *name) {
    if (!vs || !name) return NULL;
    for (size_t i = 0; i < vs->count; i++)
        if (vs->items[i] && strcmp(astr_cstr(vs->items[i]->name), name) == 0)
            return vs->items[i];
    return NULL;
}

static var *ensure_var(varset *vs, const char *name) {
    var *v = find_var(vs, name);
    if (v) return v;
    if (vs->count == vs->cap) {
        vs->cap = vs->cap ? vs->cap * 2 : 32;
        vs->items = (var **)xrealloc(vs->items, vs->cap * sizeof(var *));
    }
    v = var_new_entry(name);
    vs->items[vs->count++] = v;
    return v;
}

static void remove_exact(varset *vs, const char *name) {
    for (size_t i = 0; i < vs->count;) {
        var *v = vs->items[i];
        if (!v || strcmp(astr_cstr(v->name), name) != 0) { i++; continue; }
        vs->items[i] = vs->items[--vs->count];
        arc_release(v);
    }
}

/* 变量名或带下标的数组元素名。nameref 目标只接受这两种形式。 */
int var_valid_ref_target(const char *name) {
    if (!name || !*name) return 0;
    const char *br = strchr(name, '[');
    if (!br) return valid_name(name);
    size_t bl = (size_t)(br - name);
    if (bl == 0 || bl >= 128) return 0;
    char base[128];
    memcpy(base, name, bl);
    base[bl] = '\0';
    if (!valid_name(base)) return 0;
    size_t len = strlen(name);
    if (len < bl + 3 || name[len - 1] != ']') return 0; /* base[x] 至少 3 字符后缀 */
    /* 只接受一个简单下标：base[...]；嵌套/多余内容拒绝。 */
    for (size_t i = bl + 1; i + 1 < len; i++)
        if (name[i] == '[' || name[i] == ']') return 0;
    return 1;
}

/* 沿 nameref 链解析变量名。name 可能是 r 或 r[1]；若 r 引用 arr，
 * r[1] 解析为 arr[1]。out 在 REF_EMPTY 时返回空引用的原名。
 */
static int resolve_name(varset *vs, const char *name, char *out, size_t outsz) {
    if (!name || !*name || !out || outsz == 0) return REF_ERROR;
    char cur[VAR_NAME_MAX];
    if (strlen(name) >= sizeof cur) return REF_ERROR;
    strcpy(cur, name);
    for (int depth = 0; depth < 32; depth++) {
        const char *sub = strchr(cur, '[');
        size_t bl = sub ? (size_t)(sub - cur) : strlen(cur);
        if (bl == 0 || bl >= 128) return REF_ERROR;
        char base[128];
        memcpy(base, cur, bl);
        base[bl] = '\0';
        var *v = find_var(vs, base);
        if (!v || !v->nameref) {
            if (strlen(cur) >= outsz) return REF_ERROR;
            strcpy(out, cur);
            return REF_RESOLVED;
        }
        const char *target = (v->value && *astr_cstr(v->value)) ? astr_cstr(v->value) : "";
        if (!*target) {
            if (sub) return REF_ERROR; /* r[1] 对空引用没有目标 */
            if (strlen(cur) >= outsz) return REF_ERROR;
            strcpy(out, cur);
            return REF_EMPTY;
        }
        if (sub && strchr(target, '[')) return REF_ERROR; /* 引用已指向元素时不再叠下标 */
        char next[VAR_NAME_MAX];
        size_t tl = strlen(target);
        size_t sl = sub ? strlen(sub) : 0;
        if (tl + sl >= sizeof next) return REF_ERROR;
        memcpy(next, target, tl);
        if (sl) memcpy(next + tl, sub, sl);
        next[tl + sl] = '\0';
        if (strcmp(next, cur) == 0) return REF_ERROR; /* 自引用 */
        strcpy(cur, next);
    }
    return REF_ERROR; /* 引用链成环或过深 */
}

int var_resolve_name(varset *vs, const char *name, char *out, size_t outsz) {
    return resolve_name(vs, name, out, outsz);
}

static char *array_elem_key(const char *base, const char *key) {
    size_t n = strlen(base) + strlen(key) + 3;
    char *k = (char *)xmalloc(n);
    snprintf(k, n, "%s[%s]", base, key);
    return k;
}

static int name_is_elem_of(const char *full, const char *base) {
    size_t bl = strlen(base);
    size_t fl = strlen(full);
    return fl > bl + 2 && strncmp(full, base, bl) == 0 && full[bl] == '[' &&
           full[fl - 1] == ']';
}

static void remove_array_elements(varset *vs, const char *base) {
    for (size_t i = 0; i < vs->count;) {
        var *v = vs->items[i];
        const char *vn = v ? astr_cstr(v->name) : NULL;
        if (!vn || !name_is_elem_of(vn, base)) { i++; continue; }
        vs->items[i] = vs->items[--vs->count];
        arc_release(v);
    }
}

void var_drop_elements(varset *vs, const char *base) {
    if (vs && base && *base) remove_array_elements(vs, base);
}

int var_array_kind(varset *vs, const char *name) {
    if (!vs || !name || !*name) return 0;
    char resolved[VAR_NAME_MAX];
    const char *lookup = name;
    if (resolve_name(vs, name, resolved, sizeof resolved) == REF_RESOLVED) lookup = resolved;
    var *v = find_var(vs, lookup);
    if (v && v->array) return v->array;
    if (strchr(lookup, '[')) return 0;
    /* 兼容没有标记条目的历史数组元素：有 base[...] 就按索引数组。 */
    for (size_t i = 0; i < vs->count; i++) {
        var *e = vs->items[i];
        if (e && name_is_elem_of(astr_cstr(e->name), lookup)) return 1;
    }
    return 0;
}

int var_array_ensure(varset *vs, const char *base, int kind) {
    if (!valid_name(base)) return VAR_ERR_NAME;
    if (kind != 1 && kind != 2) kind = 1;
    char resolved[VAR_NAME_MAX];
    const char *nm = base;
    if (resolve_name(vs, base, resolved, sizeof resolved) == REF_RESOLVED) nm = resolved;
    var *v = find_var(vs, nm);
    if (v && v->array) return v->array;
    if (v && v->readonly) return VAR_ERR_READONLY;
    char *old = (v && v->value) ? xstrdup(astr_cstr(v->value)) : NULL;
    if (v) {
        astr_set(&v->value, NULL);
        v->array = kind;
        v->array_init = old ? 1 : 0;
    } else {
        v = ensure_var(vs, nm);
        v->array = kind;
        v->array_init = 0;
    }
    if (old) {
        char *key = array_elem_key(nm, "0");
        int rc = var_set_exported_raw(vs, key, old, 0);
        xfree(key);
        xfree(old);
        if (rc < 0) return rc;
        var *m = find_var(vs, nm);
        if (m) m->array_init = 1;
    }
    return kind;
}

void var_set_readonly_flag(varset *vs, const char *name, int ro) {
    if (!vs || !name) return;
    char resolved[VAR_NAME_MAX];
    const char *nm = name;
    if (resolve_name(vs, name, resolved, sizeof resolved) == REF_RESOLVED) nm = resolved;
    var *v = find_var(vs, nm);
    if (v) v->readonly = ro ? 1 : 0;
}

void var_array_mark_init(varset *vs, const char *name) {
    if (!vs || !name) return;
    char resolved[VAR_NAME_MAX];
    const char *nm = name;
    if (resolve_name(vs, name, resolved, sizeof resolved) == REF_RESOLVED) nm = resolved;
    var *v = find_var(vs, nm);
    if (v && v->array) v->array_init = 1;
}

int var_array_reset(varset *vs, const char *name, int kind) {
    if (!valid_name(name)) return VAR_ERR_NAME;
    if (kind != 1 && kind != 2) kind = 1;
    char resolved[VAR_NAME_MAX];
    const char *nm = name;
    if (resolve_name(vs, name, resolved, sizeof resolved) == REF_RESOLVED) nm = resolved;
    var *v = find_var(vs, nm);
    if (v && v->readonly) return VAR_ERR_READONLY;
    if (v && v->array && v->array != kind)
        return kind == 2 ? VAR_ERR_IDX_TO_ASSOC : VAR_ERR_ASSOC_TO_IDX;
    if (!v) {
        v = ensure_var(vs, nm);
        v->exported = 0;
        v->readonly = 0;
        v->nameref = 0;
        v->integer = 0;
        v->lower = 0;
        v->upper = 0;
        v->trace = 0;
    } else if (!v->array) {
        v->exported = 0;
        v->nameref = 0;
        v->integer = 0;
        v->lower = 0;
        v->upper = 0;
        v->trace = 0;
    }
    astr_set(&v->value, NULL);
    v->array = kind;
    remove_array_elements(vs, nm);
    v = find_var(vs, nm);
    if (v) v->array_init = 1;
    return VAR_OK;
}

const char *var_get_raw(varset *vs, const char *name) {
    var *v = find_var(vs, name);
    return (v && v->value) ? astr_cstr(v->value) : NULL;
}

int var_is_nameref(varset *vs, const char *name) {
    var *v = find_var(vs, name);
    return v ? v->nameref : 0;
}

int var_is_readonly(varset *vs, const char *name) {
    var *v = find_var(vs, name);
    return v ? v->readonly : 0;
}

/* 目标变量（跟随 nameref）当前属性位；名字不存在返回 0。 */
int var_attr_mask(varset *vs, const char *name) {
    char resolved[VAR_NAME_MAX];
    const char *lookup = name;
    int rr = resolve_name(vs, name, resolved, sizeof resolved);
    if (rr == REF_RESOLVED) lookup = resolved;
    else if (rr < 0) return 0;
    var *v = find_var(vs, lookup);
    if (!v) return 0;
    int f = 0;
    if (v->exported) f |= VAR_F_EXPORTED;
    if (v->readonly) f |= VAR_F_READONLY;
    if (v->nameref) f |= VAR_F_NAMEREF;
    if (v->integer) f |= VAR_F_INTEGER;
    if (v->lower) f |= VAR_F_LOWER;
    if (v->upper) f |= VAR_F_UPPER;
    if (v->trace) f |= VAR_F_TRACE;
    if (v->array == 2) f |= VAR_F_ASSOC;
    else if (v->array == 1) f |= VAR_F_INDEXED;
    return f;
}

/* declare +x/+i/+l/+u/+t 清除属性（跟随 nameref 目标）；`+n` 则把引用
 * 条目本身转换为普通变量（保留指向目标名的文本），不触碰目标变量。
 * 只读变量拒绝改动。 */
int var_clear_attrs(varset *vs, const char *name, int attrs) {
    if (!valid_name(name)) return VAR_ERR_NAME;
    if (attrs & VAR_F_NAMEREF) {
        var *ref = find_var(vs, name);
        if (ref) {
            if (ref->readonly) return VAR_ERR_READONLY;
            ref->nameref = 0;
        }
        attrs &= ~VAR_F_NAMEREF;
        if (!attrs) return VAR_OK;
    }
    /* bash clears the trace bit on a nameref entry itself as well when its
       target exists (`declare +t r` on `declare -nt r=x`). */
    if (attrs & VAR_F_TRACE) {
        var *exact = find_var(vs, name);
        if (exact && exact->nameref) {
            char rb[VAR_NAME_MAX];
            if (resolve_name(vs, name, rb, sizeof rb) == REF_RESOLVED && find_var(vs, rb))
                exact->trace = 0;
        }
    }
    char resolved[VAR_NAME_MAX];
    int rr = resolve_name(vs, name, resolved, sizeof resolved);
    if (rr == REF_EMPTY) return VAR_ERR_REF;
    if (rr < 0) return VAR_ERR_CIRCULAR;
    var *v = find_var(vs, resolved);
    if (!v) return VAR_OK;
    /* bash permits clearing export/trace on a readonly variable, but refuses
       to remove readonly/integer/lower/upper attributes. */
    if (v->readonly && (attrs & (VAR_F_READONLY | VAR_F_INTEGER | VAR_F_LOWER | VAR_F_UPPER)))
        return VAR_ERR_READONLY;
    /* bash refuses to destroy array variables via `declare +a/+A`. */
    if ((attrs & (VAR_F_INDEXED | VAR_F_ASSOC)) && rr == REF_RESOLVED) {
        var *av = find_var(vs, resolved);
        if (av && ((av->array == 1 && (attrs & VAR_F_INDEXED)) ||
                   (av->array == 2 && (attrs & VAR_F_ASSOC))))
            return VAR_ERR_ARRAY_CLEAR;
    }
    if (attrs & VAR_F_EXPORTED) v->exported = 0;
    if (attrs & VAR_F_INTEGER) v->integer = 0;
    if (attrs & VAR_F_LOWER) v->lower = 0;
    if (attrs & VAR_F_UPPER) v->upper = 0;
    if (attrs & VAR_F_TRACE) v->trace = 0;
    return VAR_OK;
}

/* export -n：取消导出（跟随 nameref 目标；空引用/不存在的名字静默成功）。 */
int var_unexport(varset *vs, const char *name) {
    if (!valid_name(name)) return VAR_ERR_NAME;
    char resolved[VAR_NAME_MAX];
    int rr = resolve_name(vs, name, resolved, sizeof resolved);
    if (rr == REF_EMPTY) return VAR_OK;
    if (rr < 0) return VAR_ERR_CIRCULAR;
    var *v = find_var(vs, resolved);
    if (v) v->exported = 0;
    return VAR_OK;
}

const char *var_get(varset *vs, const char *name) {
    char resolved[VAR_NAME_MAX];
    if (resolve_name(vs, name, resolved, sizeof resolved) != REF_RESOLVED) return NULL;
    var *v = find_var(vs, resolved);
    if (v && v->value) return astr_cstr(v->value);
    /* 数组的标量访问（$a、[[ -v a ]]）等价于 a[0]；稀疏数组没有下标 0
       时仍为未设置，与 bash 一致。 */
    if (!strchr(resolved, '[')) {
        char key[VAR_NAME_MAX + 8];
        snprintf(key, sizeof key, "%s[0]", resolved);
        var *e = find_var(vs, key);
        if (e && e->value) return astr_cstr(e->value);
    }
    return NULL;
}

/* 写入或新建变量。已存在时先构造新 arc_str 再释放旧值（调用方允许把
 * v->value 传回来，如 `x=$x`）；只读变量拒绝赋值；nameref 写入目标。
 */
int var_set_exported(varset *vs, const char *name, const char *value, int exported) {
    if (!valid_name(name)) return VAR_ERR_NAME;
    return var_set_exported_raw(vs, name, value, exported);
}

int var_set_exported_raw(varset *vs, const char *name, const char *value, int exported) {
    if (!name || !*name) return VAR_ERR_NAME;
    char resolved[VAR_NAME_MAX];
    int rr = resolve_name(vs, name, resolved, sizeof resolved);
    if (rr == REF_EMPTY) {
        /* 空 nameref 的第一次赋值设置引用目标（bash: declare -n r; r=x）。 */
        if (!var_valid_ref_target(value ? value : "")) return VAR_ERR_REF;
        var *ref = find_var(vs, resolved);
        if (!ref) return VAR_ERR_REF;
        if (ref->readonly) return VAR_ERR_READONLY;
        astr_set(&ref->value, value);
        return VAR_OK;
    }
    if (rr < 0) return VAR_ERR_CIRCULAR;
    const char *br = strchr(resolved, '[');
    if (br) {
        size_t bl = (size_t)(br - resolved);
        if (bl > 0 && bl < VAR_NAME_MAX) {
            char bn[VAR_NAME_MAX];
            memcpy(bn, resolved, bl);
            bn[bl] = '\0';
            var *m = find_var(vs, bn);
            if (m && m->array && m->readonly) return VAR_ERR_READONLY;
        }
    }
    var *v = find_var(vs, resolved);
    /* 数组基名的裸赋值写 a[0]，而不是在标记条目上生成标量值。 */
    if (v && v->array && !strchr(resolved, '[')) {
        if (v->readonly) return VAR_ERR_READONLY;
        char *key = array_elem_key(resolved, "0");
        int rc = var_set_exported_raw(vs, key, value, exported);
        xfree(key);
        if (rc == VAR_OK) {
            var *m = find_var(vs, resolved);
            if (m && m->array) m->array_init = 1;
        }
        return rc;
    }
    if (v) {
        if (v->readonly) return VAR_ERR_READONLY;
        astr_set(&v->value, value ? value : "");
        if (exported) v->exported = 1;
        return VAR_OK;
    }
    v = ensure_var(vs, resolved);
    v->value = astr_new(value ? value : "");
    v->exported = exported ? 1 : 0;
    v->readonly = 0;
    v->nameref = 0;
    v->integer = 0;
    v->lower = 0;
    v->upper = 0;
    v->trace = 0;
    v->array = 0;
    v->array_init = 0;
    return VAR_OK;
}

int var_set(varset *vs, const char *name, const char *value) {
    return var_set_exported(vs, name, value, 0);
}

int var_export(varset *vs, const char *name) {
    if (!valid_name(name)) return VAR_ERR_NAME;
    char resolved[VAR_NAME_MAX];
    int rr = resolve_name(vs, name, resolved, sizeof resolved);
    if (rr == REF_EMPTY) return VAR_ERR_REF;
    if (rr < 0) return VAR_ERR_CIRCULAR;
    var *v = ensure_var(vs, resolved);
    v->exported = 1;
    return VAR_OK;
}

/* 声明/转换语义：
 *   - 普通 declare 在已存在的 nameref 上操作目标（`declare r=9` 写目标）；
 *   - 带 VAR_F_NAMEREF 时操作引用自身（建/改/转换 nameref）；
 *   - 无值声明创建“未设置”条目（value == NULL），不是空串；
 *   - 已有只读变量拒绝改值/改属性。
 */
int var_declare(varset *vs, const char *name, const char *value, int has_value, int attrs) {
    if (!valid_name(name)) return VAR_ERR_NAME;
    int want_ref = (attrs & VAR_F_NAMEREF) != 0;
    int want_arr = (attrs & VAR_F_ASSOC) ? 2 : ((attrs & VAR_F_INDEXED) ? 1 : 0);
    var *v = find_var(vs, name);

    if (want_arr && !want_ref) {
        if (want_arr == 2 && (attrs & VAR_F_INDEXED) && (attrs & VAR_F_ASSOC))
            return VAR_ERR_IDX_TO_ASSOC;
        if (v && v->nameref) {
            char resolved[VAR_NAME_MAX];
            int rr = resolve_name(vs, name, resolved, sizeof resolved);
            if (rr == REF_EMPTY) return VAR_ERR_REF;
            if (rr < 0) return VAR_ERR_CIRCULAR;
            return var_declare(vs, resolved, value, has_value, attrs);
        }
        if (v && v->array && v->array != want_arr)
            return want_arr == 2 ? VAR_ERR_IDX_TO_ASSOC : VAR_ERR_ASSOC_TO_IDX;
        if (v && v->readonly) {
            if (has_value) return VAR_ERR_READONLY;
            if (!v->array) return VAR_ERR_READONLY;
            return VAR_OK;
        }
        if (!v) {
            v = ensure_var(vs, name);
            v->value = NULL;
            v->exported = 0;
            v->readonly = 0;
            v->nameref = 0;
            v->integer = 0;
            v->lower = 0;
            v->upper = 0;
            v->trace = 0;
            v->array = want_arr;
            v->array_init = 0;
        } else if (!v->array) {
            char *old = v->value ? xstrdup(astr_cstr(v->value)) : NULL;
            astr_set(&v->value, NULL);
            v->array = want_arr;
            v->array_init = old ? 1 : 0;
            if (old) {
                char *key = array_elem_key(name, "0");
                int rc = var_set_exported_raw(vs, key, old, 0);
                xfree(key);
                xfree(old);
                if (rc < 0) return rc;
                v = find_var(vs, name);
                if (v) v->array_init = 1;
            }
        }
        apply_attr_bits(v, attrs);
        if (has_value) {
            if (v && v->readonly) return VAR_ERR_READONLY;
            char *key = array_elem_key(name, "0");
            int rc = var_set_exported_raw(vs, key, value ? value : "", 0);
            xfree(key);
            if (rc < 0) return rc;
            v = find_var(vs, name);
            if (v) v->array_init = 1;
        }
        return VAR_OK;
    }

    if (v && v->nameref && !want_ref) {
        char resolved[VAR_NAME_MAX];
        int rr = resolve_name(vs, name, resolved, sizeof resolved);
        if (rr == REF_EMPTY) {
            /* 空引用上做无值 declare 只应用属性；带值应使用 -n。 */
            if (has_value) return VAR_ERR_REF;
            if (v->readonly) return VAR_ERR_READONLY;
            apply_attr_bits(v, attrs);
            return VAR_OK;
        }
        if (rr < 0) return VAR_ERR_CIRCULAR;
        var *t = find_var(vs, resolved);
        if (!t) {
            if (has_value) {
                int rc = var_set_exported_raw(vs, resolved, value, 0);
                if (rc < 0) return rc;
                t = find_var(vs, resolved);
            } else if (attrs & (VAR_F_EXPORTED | VAR_F_READONLY | VAR_F_INTEGER |
                                VAR_F_LOWER | VAR_F_UPPER)) {
                t = ensure_var(vs, resolved);
                t->value = NULL;
                t->nameref = 0;
            }
        }
        if (t) {
            if (t->readonly) {
                if (has_value) return VAR_ERR_READONLY;
                if ((attrs & VAR_F_EXPORTED) && !t->exported) return VAR_ERR_READONLY;
                return VAR_OK;
            }
            if (has_value) astr_set(&t->value, value ? value : "");
            apply_attr_bits(t, attrs);
        }
        return VAR_OK;
    }

    if (want_ref) {
        if (v && v->readonly) {
            if (!has_value && v->nameref) return VAR_OK;
            return VAR_ERR_READONLY;
        }
        if (!has_value && v) {
            if (!v->nameref) {
                const char *old = v->value ? astr_cstr(v->value) : "";
                if (!var_valid_ref_target(old)) return VAR_ERR_REF;
                v->nameref = 1; /* 原值作为引用目标 */
            }
            apply_attr_bits(v, attrs);
            return VAR_OK;
        }
        if (has_value && !var_valid_ref_target(value)) return VAR_ERR_REF;
        if (v) {
            astr_set(&v->value, has_value ? value : NULL);
            v->nameref = 1;
            apply_attr_bits(v, attrs);
            return VAR_OK;
        }
        v = ensure_var(vs, name);
        v->value = has_value ? astr_new(value) : NULL;
        v->nameref = 1;
        v->exported = 0;
        v->readonly = 0;
        v->integer = 0;
        v->lower = 0;
        v->upper = 0;
        v->trace = 0;
        apply_attr_bits(v, attrs);
        return VAR_OK;
    }

    if (v) {
        if (v->readonly) {
            if (has_value) return VAR_ERR_READONLY;
            if ((attrs & VAR_F_EXPORTED) && !v->exported) return VAR_ERR_READONLY;
            return VAR_OK;
        }
        if (v->array) {
            if (has_value) {
                char *key = array_elem_key(name, "0");
                int rc = var_set_exported_raw(vs, key, value ? value : "", 0);
                xfree(key);
                if (rc < 0) return rc;
                v = find_var(vs, name);
                if (v) v->array_init = 1;
            }
            if (v) apply_attr_bits(v, attrs & ~(VAR_F_INDEXED | VAR_F_ASSOC));
            return VAR_OK;
        }
        if (has_value) astr_set(&v->value, value ? value : "");
        apply_attr_bits(v, attrs);
        return VAR_OK;
    }
    v = ensure_var(vs, name);
    v->value = has_value ? astr_new(value ? value : "") : NULL;
    v->exported = 0;
    v->readonly = 0;
    v->nameref = 0;
    v->integer = 0;
    v->lower = 0;
    v->upper = 0;
    v->trace = 0;
    v->array = 0;
    v->array_init = 0;
    apply_attr_bits(v, attrs);
    return VAR_OK;
}

int var_declare_fresh(varset *vs, const char *name, const char *value,
                      int has_value, int attrs) {
    if (!valid_name(name)) return VAR_ERR_NAME;
    if ((attrs & VAR_F_NAMEREF) && has_value && !var_valid_ref_target(value))
        return VAR_ERR_REF;
    int want_ref = (attrs & VAR_F_NAMEREF) != 0;
    int want_arr = (attrs & VAR_F_ASSOC) ? 2 : ((attrs & VAR_F_INDEXED) ? 1 : 0);
    /* 新的局部遮蔽同名全局数组：清掉可见的旧元素（快照已在 frame_note 保存）。 */
    remove_array_elements(vs, name);
    var *v = ensure_var(vs, name);
    astr_set(&v->value, NULL);
    v->nameref = 0;
    v->exported = 0;
    v->readonly = 0;
    v->integer = 0;
    v->lower = 0;
    v->upper = 0;
    v->trace = 0;
    v->array = 0;
    v->array_init = 0;
    if (want_ref) {
        astr_set(&v->value, has_value ? value : NULL);
        v->nameref = 1;
        apply_attr_bits(v, attrs);
        return VAR_OK;
    }
    if (want_arr) {
        v->array = want_arr;
        if (has_value) {
            char *key = array_elem_key(name, "0");
            int rc = var_set_exported_raw(vs, key, value ? value : "", 0);
            xfree(key);
            if (rc < 0) return rc;
            v = find_var(vs, name);
            if (v) v->array_init = 1;
        }
    } else {
        astr_set(&v->value, has_value ? (value ? value : "") : NULL);
    }
    if (v) apply_attr_bits(v, attrs);
    return VAR_OK;
}

int var_mark_readonly(varset *vs, const char *name, const char *value, int has_value) {
    if (!valid_name(name)) return VAR_ERR_NAME;
    char resolved[VAR_NAME_MAX];
    int rr = resolve_name(vs, name, resolved, sizeof resolved);
    if (rr == REF_EMPTY) return VAR_ERR_REF;
    if (rr < 0) return VAR_ERR_CIRCULAR;
    var *v = find_var(vs, resolved);
    if (!v) {
        v = ensure_var(vs, resolved);
        v->value = has_value ? astr_new(value ? value : "") : NULL;
        v->exported = 0;
        v->readonly = 1;
        v->nameref = 0;
        v->integer = 0;
        v->lower = 0;
        v->upper = 0;
        v->trace = 0;
        return VAR_OK;
    }
    if (v->readonly) {
        if (has_value) return VAR_ERR_READONLY;
        return VAR_OK;
    }
    if (has_value) astr_set(&v->value, value ? value : "");
    v->readonly = 1;
    return VAR_OK;
}

/* 删除解析后的变量名：基础名连 arr[0]/arr[1]… 一起清掉；只读检查先做，
 * 避免只删了一半才发现某个元素只读。 */
static int unset_resolved(varset *vs, const char *name) {
    var *exact = find_var(vs, name);
    if (exact && exact->readonly) return VAR_ERR_READONLY;
    int base = strchr(name, '[') == NULL;
    if (!base) {
        size_t bl = (size_t)(strchr(name, '[') - name);
        if (bl > 0 && bl < VAR_NAME_MAX) {
            char bn[VAR_NAME_MAX];
            memcpy(bn, name, bl);
            bn[bl] = '\0';
            var *m = find_var(vs, bn);
            if (m && m->array && m->readonly) return VAR_ERR_READONLY;
        }
    }
    if (base) {
        size_t nl = strlen(name);
        for (size_t i = 0; i < vs->count; i++) {
            var *v = vs->items[i];
            const char *vn = v ? astr_cstr(v->name) : NULL;
            if (!vn || strncmp(vn, name, nl) != 0 || vn[nl] != '[') continue;
            if (v->readonly) return VAR_ERR_READONLY;
        }
    }
    remove_exact(vs, name);
    if (base) {
        size_t nl = strlen(name);
        for (size_t i = 0; i < vs->count;) {
            var *v = vs->items[i];
            const char *vn = v ? astr_cstr(v->name) : NULL;
            if (!vn || strncmp(vn, name, nl) != 0 || vn[nl] != '[') { i++; continue; }
            vs->items[i] = vs->items[--vs->count];
            arc_release(v);
        }
    }
    return VAR_OK;
}

/* 带 nameref 的 unset：默认删目标并同时删掉引用条目本身（bash 行为）；
 * 引用指向元素时（e -> arr[1]）只删目标元素和引用本身。 */
int var_unset(varset *vs, const char *name) {
    if (!name || !*name) return VAR_OK;
    char resolved[VAR_NAME_MAX];
    int rr = resolve_name(vs, name, resolved, sizeof resolved);
    var *exact = find_var(vs, name);
    int exact_ref = exact && exact->nameref;
    if (rr == REF_EMPTY) {
        if (exact && exact->readonly) return VAR_ERR_READONLY;
        remove_exact(vs, name);
        return VAR_OK;
    }
    if (rr < 0) return VAR_ERR_CIRCULAR;
    int rc = unset_resolved(vs, resolved);
    if (rc < 0) return rc;
    if (exact_ref) remove_exact(vs, name);
    return VAR_OK;
}

/* unset -n：只删除 nameref 条目本身，不跟随目标；普通变量不受影响
 * （bash: `x=1; unset -n x` 之后 x 仍是 1）。 */
int var_unset_n(varset *vs, const char *name) {
    if (!name || !*name) return VAR_OK;
    var *v = find_var(vs, name);
    if (!v || !v->nameref) return VAR_OK;
    if (v->readonly) return VAR_ERR_READONLY;
    remove_exact(vs, name);
    return VAR_OK;
}

void var_copy_entry(varset *vs, const char *name, const char *value, int has_value,
                    int exported, int readonly, int nameref,
                    int integer, int lower, int upper, int trace,
                    int array, int array_init) {
    var *v = ensure_var(vs, name);
    astr_set(&v->value, has_value ? (value ? value : "") : NULL);
    v->exported = exported ? 1 : 0;
    v->readonly = readonly ? 1 : 0;
    v->nameref = nameref ? 1 : 0;
    v->integer = integer ? 1 : 0;
    v->lower = lower ? 1 : 0;
    v->upper = upper ? 1 : 0;
    v->trace = trace ? 1 : 0;
    v->array = array;
    v->array_init = array_init ? 1 : 0;
}

const char *var_error_reason(int rc) {
    switch (rc) {
    case VAR_ERR_READONLY: return "readonly variable";
    case VAR_ERR_NAME: return "not a valid identifier";
    case VAR_ERR_REF: return "invalid variable name for name reference";
    case VAR_ERR_CIRCULAR: return "circular name reference";
    case VAR_ERR_ARITH: return "arithmetic syntax error";
    case VAR_ERR_IDX_TO_ASSOC: return "cannot convert indexed to associative array";
    case VAR_ERR_ASSOC_TO_IDX: return "cannot convert associative to indexed array";
    case VAR_ERR_ARRAY_CLEAR: return "cannot destroy array variables in this way";
    default: return "invalid variable operation";
    }
}

/* 为 `VAR=value 命令` / `local` 保存旧值。返回新的 var_saved 强句柄，调用方用
 * arc_release 释放；名字/值都是独立的 arc_str 副本，属性也一并保存。
 */
var_saved *var_snapshot(varset *vs, const char *name) {
    if (!name) return NULL;
    var_saved *sv = arc_new_obj(var_saved, ARC_T_VAR_SAVED);
    arc_hooks((hnd)sv, NULL, var_saved_scan);
    sv->name = astr_new(name);
    var *v = find_var(vs, name);
    if (!v) return sv;
    sv->value = v->value ? astr_new(astr_cstr(v->value)) : NULL;
    sv->had = 1;
    sv->exported = v->exported;
    sv->readonly = v->readonly;
    sv->nameref = v->nameref;
    sv->integer = v->integer;
    sv->lower = v->lower;
    sv->upper = v->upper;
    sv->trace = v->trace;
    sv->array = v->array;
    sv->array_init = v->array_init;
    return sv;
}

/* 恢复快照：原先不存在就删掉临时变量，原先存在就连属性一起写回。
 * 必须能覆盖局部只读变量，因此直接用无条件条目写入/删除。
 */
void var_restore(varset *vs, var_saved *sv) {
    if (!sv) return;
    const char *name = astr_cstr(sv->name);
    if (!*name) return;
    if (!sv->had) {
        remove_exact(vs, name);
        return;
    }
    var_copy_entry(vs, name, sv->value ? astr_cstr(sv->value) : NULL,
                   sv->value != NULL, sv->exported, sv->readonly, sv->nameref,
                   sv->integer, sv->lower, sv->upper, sv->trace,
                   sv->array, sv->array_init);
}

/* 导出变量拼成 "K=V" 字符串数组（以 NULL 结尾）；nameref 自身不进环境。 */
char **vars_build_env(varset *vs, size_t *count) {
    char **env = (char **)xcalloc(vs->count + 1, sizeof(char *));
    size_t n = 0;
    for (size_t i = 0; i < vs->count; i++) {
        var *v = vs->items[i];
        if (!v || !v->exported || !v->value || v->nameref) continue;
        const char *name = astr_cstr(v->name);
        const char *value = astr_cstr(v->value);
        size_t len = strlen(name) + strlen(value) + 2;
        char *s = (char *)xmalloc(len);
        snprintf(s, len, "%s=%s", name, value);
        env[n++] = s;
    }
    env[n] = NULL;
    if (count) *count = n;
    return env;
}

int valid_name(const char *name) {
    if (!name || !*name) return 0;
    if (!(isalpha((unsigned char)name[0]) || name[0] == '_')) return 0;
    for (const char *p = name + 1; *p; p++)
        if (!(isalnum((unsigned char)*p) || *p == '_')) return 0;
    return 1;
}