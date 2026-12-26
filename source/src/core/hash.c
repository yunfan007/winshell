/* ==========================================================================
 * hash.c — 命令路径缓存（hash 内建的后端）
 *
 * 设计要点：
 *   - 缓存链是 shell->hashes 强引用的 ARC 链，节点本身与 name/path 都由
 *     ARC 托管；shell_scan 访问链头，节点 scan 访问 next，析构时释放 name
 *     与 path，不需要手写 free；
 *   - 缓存与 PATH 快照绑定：PATH 被赋值/取消后，下一次查找、显示或 hash -p
 *     会先发现快照不一致并整表清空，行为与 Bash 对齐；
 *   - find_executable 会先查缓存，显式路径（含 / 或 \）不进入缓存；
 *     which/whereis 使用 find_executable_raw 强制按当前 PATH 搜索。
 * ==========================================================================*/
#include "shell.h"
#include <ctype.h>

static void hash_entry_dtor(hnd self) {
    hash_entry *e = (hash_entry *)self;
    arc_release(e->name);
    arc_release(e->path);
}

static void hash_entry_scan(hnd self, arc_visit_fn visit, void *ctx) {
    hash_entry *e = (hash_entry *)self;
    if (e->next) visit((hnd)e->next, ctx);
}

static hash_entry *hash_new(const char *name, const char *path, unsigned long hits) {
    hash_entry *e = arc_new_obj(hash_entry, ARC_T_HASH);
    arc_hooks((hnd)e, hash_entry_dtor, hash_entry_scan);
    e->next = NULL;
    e->name = astr_new(name ? name : "");
    e->path = astr_new(path ? path : "");
    e->hits = hits;
    return e;
}

void hash_clear(shell *sh) {
    if (!sh || !sh->hashes) return;
    hash_entry *e = sh->hashes;
    sh->hashes = NULL;
    arc_release(e); /* scan 钩子递归释放后续节点 */
}

void hash_sync_path(shell *sh) {
    if (!sh) return;
    const char *cur = var_get(&sh->vars, "PATH");
    if (!cur) cur = "";
    const char *sig = sh->hash_path ? astr_cstr(sh->hash_path) : "";
    if (strcmp(sig, cur) == 0 && (sh->hash_path || !*cur)) return;
    hash_clear(sh);
    arc_release(sh->hash_path);
    sh->hash_path = astr_new(cur);
}

static hash_entry *hash_find_nosync(shell *sh, const char *name) {
    for (hash_entry *e = sh->hashes; e; e = e->next)
        if (strcmp(astr_cstr(e->name), name) == 0) return e;
    return NULL;
}

hash_entry *hash_find(shell *sh, const char *name) {
    if (!sh || !name) return NULL;
    hash_sync_path(sh);
    return hash_find_nosync(sh, name);
}

const char *hash_lookup_path(shell *sh, const char *name) {
    if (!sh || !name) return NULL;
    hash_sync_path(sh);
    hash_entry *e = hash_find_nosync(sh, name);
    return e ? astr_cstr(e->path) : NULL;
}

void hash_set(shell *sh, const char *name, const char *path, unsigned long hits) {
    if (!sh || !name || !*name) return;
    hash_sync_path(sh);
    if (!path) path = "";
    hash_entry *e = hash_find_nosync(sh, name);
    if (e) {
        if (strcmp(astr_cstr(e->path), path) != 0) {
            arc_release(e->path);
            e->path = astr_new(path);
        }
        e->hits = hits;
        return;
    }
    e = hash_new(name, path, hits);
    if (!sh->hashes) {
        sh->hashes = e;
        return;
    }
    hash_entry *tail = sh->hashes;
    while (tail->next) tail = tail->next;
    tail->next = e; /* 把新对象的创建引用转交给链尾的 next 边 */
}

void hash_record_exec(shell *sh, const char *name, const char *path) {
    if (!sh || !name || !path) return;
    hash_sync_path(sh);
    hash_entry *e = hash_find_nosync(sh, name);
    if (e) {
        if (strcmp(astr_cstr(e->path), path) != 0) {
            arc_release(e->path);
            e->path = astr_new(path);
        }
        e->hits++;
        return;
    }
    e = hash_new(name, path, 1); /* 首次执行即记 1 次命中 */
    if (!sh->hashes) {
        sh->hashes = e;
        return;
    }
    hash_entry *tail = sh->hashes;
    while (tail->next) tail = tail->next;
    tail->next = e;
}

int hash_delete(shell *sh, const char *name) {
    if (!sh || !name) return -1;
    hash_sync_path(sh);
    hash_entry **link = &sh->hashes;
    while (*link) {
        if (strcmp(astr_cstr((*link)->name), name) == 0) {
            hash_entry *e = *link;
            hash_entry *next = e->next;
            if (next) arc_retain_as(hash_entry, next);
            *link = next;
            arc_release(e);
            return 0;
        }
        link = &(*link)->next;
    }
    return -1;
}

void hash_dup_from(shell *dst, const shell *src) {
    if (!dst || !src) return;
    hash_clear(dst);
    arc_release(dst->hash_path);
    dst->hash_path = NULL;
    if (src->hash_path) dst->hash_path = astr_new(astr_cstr(src->hash_path));
    hash_entry *tail = NULL;
    for (hash_entry *s = src->hashes; s; s = s->next) {
        hash_entry *e = hash_new(astr_cstr(s->name), astr_cstr(s->path), s->hits);
        if (!tail) dst->hashes = e;
        else tail->next = e;
        tail = e;
    }
}

void hash_print_standard(shell *sh) {
    if (!sh) return;
    hash_sync_path(sh);
    if (!sh->hashes) {
        out("hash: hash table empty\n");
        return;
    }
    out("hits\tcommand\n");
    for (hash_entry *e = sh->hashes; e; e = e->next)
        outf("%5lu\t%s\n", e->hits, astr_cstr(e->path));
}

static int hash_safe_char(unsigned char c) {
    if (isalnum(c)) return 1;
    return c == '/' || c == '.' || c == '_' || c == '-' || c == '+' || c == ':' ||
           c == ',' || c == '@' || c == '%';
}

static void hash_print_word(const char *s) {
    if (!s || !*s) {
        out("''");
        return;
    }
    int quote = 0;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++)
        if (!hash_safe_char(*p)) {
            quote = 1;
            break;
        }
    if (!quote) {
        out(s);
        return;
    }
    out("'");
    for (const char *p = s; *p; p++) {
        if (*p == '\'') out("'\\''");
        else outf("%c", *p);
    }
    out("'");
}

void hash_print_reusable(shell *sh) {
    if (!sh) return;
    hash_sync_path(sh);
    for (hash_entry *e = sh->hashes; e; e = e->next) {
        out("builtin hash -p ");
        hash_print_word(astr_cstr(e->path));
        out(" ");
        hash_print_word(astr_cstr(e->name));
        out("\n");
    }
}