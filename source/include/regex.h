/* ============================================================================
 * regex.h — 内置正则引擎的公开接口
 *
 * 编译（regex_compile）→ 匹配（regex_search）→ 释放（regex_free）。
 * 支持 BRE/ERE 的常用语法与反向引用；匹配结果以起止偏移返回，不分配子串。
 * 编译错误带位置，便于 grep/sed 报“第 N 个字符处正则无效”。
 * ==========================================================================*/
#ifndef WS_REGEX_H
#define WS_REGEX_H

#include <stddef.h>

typedef struct {
    int start;
    int end;
} re_match;

typedef struct regex regex;

/* extended: 0 = BRE, 1 = ERE */
regex *re_compile(const char *pattern, int extended, int icase);
void re_free(regex *re);
/* search in s[0..len) starting at from; fills up to nmatch spans */
int re_search(regex *re, const char *s, size_t len, size_t from, re_match *m, int nmatch);
int re_group_count(regex *re);

#endif
