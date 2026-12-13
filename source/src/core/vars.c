/* ============================================================================
 * vars.c — shell 变量表与环境块生成
 *
 * 变量按名称线性查找（变量数量是脚本级，不需要哈希）。导出变量先拼成
 * "K=V" 字符串数组，再由执行层组成 CreateProcessW 的环境块；值里的 NUL 不允许出现，拼接时统一
 * 用 UTF-16 再转回，避免 ANSI 代码页破坏中文。
 * ==========================================================================*/
#include "shell.h"
#include <ctype.h>

void vars_init(varset *vs) {
    vs->items = NULL;
    vs->count = 0;
    vs->cap = 0;
}

void vars_free(varset *vs) {
    for (size_t i = 0; i < vs->count; i++) {
        if (vs->items[i].name) xfree(vs->items[i].name);
        if (vs->items[i].value) xfree(vs->items[i].value);
    }
    if (vs->items) xfree(vs->items);
    vars_init(vs);
}

/* 线性查找：变量数量是脚本级（几十到几百），哈希的复杂度不值得。
 * 返回指向表内元素的指针，调用方不得保存——扩容会让它失效。
 */
static var *find_var(varset *vs, const char *name) {
    for (size_t i = 0; i < vs->count; i++)
        if (strcmp(vs->items[i].name, name) == 0) return &vs->items[i];
    return NULL;
}

const char *var_get(varset *vs, const char *name) {
    var *v = find_var(vs, name);
    return v ? v->value : NULL;
}

/* 写入或新建变量。已存在时先释放旧值、保留导出与只读标志；
 * 只读变量拒绝赋值并返回 -1。名称必须是合法标识符。
 */
int var_set_exported(varset *vs, const char *name, const char *value, int exported) {
    if (!valid_name(name)) return -1;
    return var_set_exported_raw(vs, name, value, exported);
}

/* Same as var_set_exported but without the identifier check.  The environment
 * block Windows hands us contains names such as `ProgramFiles(x86)` that no
 * shell can reference as $name, yet child processes still expect them; they
 * must be exported verbatim instead of being dropped at startup. */
int var_set_exported_raw(varset *vs, const char *name, const char *value, int exported) {
    if (!name || !*name) return -1;
    var *v = find_var(vs, name);
    if (v) {
        if (v->readonly) return -1;
        /* Duplicate before freeing: callers are allowed to pass v->value back
           (e.g. `x=$x` lowered to var_set(v, "x", var_get(v, "x"))`). */
        char *copy = xstrdup(value ? value : "");
        if (v->value) xfree(v->value);
        v->value = copy;
        if (exported) v->exported = 1;
        return 0;
    }
    if (vs->count == vs->cap) {
        vs->cap = vs->cap ? vs->cap * 2 : 32;
        vs->items = (var *)xrealloc(vs->items, vs->cap * sizeof(var));
    }
    v = &vs->items[vs->count++];
    v->name = xstrdup(name);
    v->value = xstrdup(value ? value : "");
    v->exported = exported;
    v->readonly = 0;
    return 0;
}

int var_set(varset *vs, const char *name, const char *value) {
    return var_set_exported(vs, name, value, 0);
}

int var_export(varset *vs, const char *name) {
    var *v = find_var(vs, name);
    if (!v) return -1;
    v->exported = 1;
    return 0;
}

int var_unset(varset *vs, const char *name) {
    for (size_t i = 0; i < vs->count; i++) {
        if (strcmp(vs->items[i].name, name) == 0) {
            if (vs->items[i].readonly) return -1;
            xfree(vs->items[i].name);
            xfree(vs->items[i].value);
            vs->items[i] = vs->items[vs->count - 1];
            vs->count--;
            return 0;
        }
    }
    return 0;
}
/* 为 `VAR=value 命令` 保存旧值：命令只在这个命令期间看到新值，
 * 结束后必须原样恢复（包括“原本不存在”的情况）。
 * 快照里的字符串是副本，调用方用 var_restore 释放。
 */
int var_snapshot(varset *vs, const char *name, var_saved *out) {
    var *v = find_var(vs, name);
    out->name = NULL;
    out->value = NULL;
    out->had = 0;
    out->exported = 0;
    if (!v) return 0;
    out->name = xstrdup(v->name);
    out->value = v->value ? xstrdup(v->value) : NULL;
    out->had = 1;
    out->exported = v->exported;
    return 0;
}

/* 恢复快照：原先不存在就删掉临时变量，原先存在就写回旧值与导出标志。
 * 无论哪种情况都释放快照里的副本，避免每次临时赋值泄漏两个字符串。
 */
void var_restore(varset *vs, var_saved *sv) {
    if (!sv->had) {
        if (sv->name) var_unset(vs, sv->name);
    } else if (sv->name) {
        /* Restore the exact previous state, including a cleared export flag.
           var_set_exported(..., 0) keeps the flag on purpose (a plain assignment
           must not unexport), so it cannot be used for a snapshot rollback. */
        var *v = find_var(vs, sv->name);
        if (!v) {
            /* The command unset a variable that existed before a temporary
               prefix assignment; bash brings the old value back. */
            var_set_exported_raw(vs, sv->name, sv->value ? sv->value : "",
                                 sv->exported);
        } else if (!v->readonly) {
            if (v->value) xfree(v->value);
            v->value = xstrdup(sv->value ? sv->value : "");
            v->exported = sv->exported;
        }
    }
    if (sv->name) xfree(sv->name);
    if (sv->value) xfree(sv->value);
    sv->name = NULL;
    sv->value = NULL;
}

/* 导出变量拼成 "K=V" 字符串数组（以 NULL 结尾），由执行层再拼成
 * CreateProcessW 的环境块。只含 exported 的项，顺序与变量表一致。
 */
char **vars_build_env(varset *vs, size_t *count) {
    char **env = (char **)xcalloc(vs->count + 1, sizeof(char *));
    size_t n = 0;
    for (size_t i = 0; i < vs->count; i++) {
        var *v = &vs->items[i];
        if (!v->exported) continue;
        size_t len = strlen(v->name) + strlen(v->value) + 2;
        char *s = (char *)xmalloc(len);
        snprintf(s, len, "%s=%s", v->name, v->value);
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
