/* ============================================================================
 * helpers.c — applet 共用的小工具：整段读 stdin、按路径打开输入、整文件读取
 *
 * 这些函数统一了错误文案与资源释放顺序，避免每个 applet 各写一套 open/read/
 * close。失败时返回 -1/NULL 并已打印“程序名: 路径: 原因”，调用方只需返回 1。
 * 所有读操作都走 fs_read_all 的分块循环，遇到断管按正常结束处理。
 * ==========================================================================*/
#include "shell.h"
#include <ctype.h>

/* 把标准输入读到底并追加到 sb。断管按 EOF 处理，真正的读错误返回 -1；
 * 用于 cat/grep 这类需要整段输入的命令。
 */
int read_stdin_all(strbuf *sb) {
    HANDLE h = ws_io ? ws_io->in : GetStdHandle(STD_INPUT_HANDLE);
    return fs_read_all(h, sb);
}

/* 打开 applet 的输入：path 为 NULL 或 "-" 时用 stdin，否则 fs_open_read。
 * 失败时统一打印“程序名: 路径: 原因”并返回 -1，调用方只需返回 1。
 */
int open_input(const char *prog, const char *path, HANDLE *h) {
    if (fs_open_read(path, h) < 0) {
        errf("%s: %s: %s\n", prog, path, ws_strerror());
        return -1;
    }
    return 0;
}

char *read_file_all(const char *prog, const char *path, size_t *len_out) {
    HANDLE h;
    if (open_input(prog, path, &h) < 0) return NULL;
    strbuf sb;
    sb_init(&sb);
    if (fs_read_all(h, &sb) < 0) {
        errf("%s: %s: %s\n", prog, path, ws_strerror());
        if (h != (ws_io ? ws_io->in : NULL)) fs_close(h);
        sb_free(&sb);
        return NULL;
    }
    if (h != (ws_io ? ws_io->in : NULL)) fs_close(h);
    if (len_out) *len_out = sb.len;
    return sb_steal(&sb);
}
/* 就地按 \n 切分并去掉行尾 \r，把每行指针压入 out。不复制字符串，
 * 因此 data 必须活得比 out 久；末尾没有换行的最后一行同样计入。
 */
int split_lines(char *data, size_t len, strvec *out) {
    size_t start = 0;
    for (size_t i = 0; i < len; i++) {
        if (data[i] == '\n') {
            size_t end = i;
            while (end > start && data[end - 1] == '\r') end--;
            sv_push_own(out, xstrndup(data + start, end - start));
            start = i + 1;
        }
    }
    if (start < len) {
        size_t end = len;
        while (end > start && data[end - 1] == '\r') end--;
        sv_push_own(out, xstrndup(data + start, end - start));
    }
    return (int)out->count;
}

void text_reader_init(text_reader *r, HANDLE h) {
    memset(r, 0, sizeof(*r));
    r->h = h;
}

int text_reader_line(text_reader *r, strbuf *line, int *had_nl) {
    sb_reset(line);
    if (had_nl) *had_nl = 0;
    for (;;) {
        size_t avail = r->len - r->pos;
        if (avail) {
            const char *start = r->buf + r->pos;
            const char *nl = (const char *)memchr(start, '\n', avail);
            if (nl) {
                size_t n = (size_t)(nl - start);
                sb_add(line, start, n);
                r->pos += n + 1;
                if (line->len && line->data[line->len - 1] == '\r') {
                    line->len--;
                    line->data[line->len] = 0;
                }
                if (had_nl) *had_nl = 1;
                return 1;
            }
            sb_add(line, start, avail);
            r->pos = r->len = 0;
        }
        if (r->eof) {
            if (line->len == 0) return 0;
            if (line->data[line->len - 1] == '\r') {
                line->len--;
                line->data[line->len] = 0;
            }
            return 1;
        }
        size_t got = 0;
        int rc = fs_read_chunk(r->h, r->buf, sizeof(r->buf), &got);
        if (rc < 0) return -1;
        if (rc == 0) {
            r->eof = 1;
            continue;
        }
        if (memchr(r->buf, '\0', got)) r->has_nul = 1;
        r->len = got;
        r->pos = 0;
    }
}
