/* ============================================================================
 * handle.c — Win32 句柄的受管包装
 *
 * Windows 句柄不是文件描述符：关闭后同一个数值可能立刻被系统复用。因此
 * 这里把 HANDLE 包成带引用计数的对象，谁持有谁 retain，最后一个 release
 * 负责 CloseHandle；任何跨线程传递都必须走这个包装，不能传裸句柄。
 * ==========================================================================*/
#include "ws.h"

static void wh_dtor(hnd self) {
    ws_handle *w = (ws_handle *)self;
    if (w->raw && w->raw != INVALID_HANDLE_VALUE) CloseHandle(w->raw);
    w->raw = NULL;
}

ws_handle *wh_own(HANDLE h) {
    if (!h || h == INVALID_HANDLE_VALUE) return NULL;
    ws_handle *w = arc_new_obj(ws_handle, ARC_T_FILE);
    w->raw = h;
    arc_hooks((hnd)w, wh_dtor, NULL); /* a HANDLE owns nothing else */
    return w;
}
ws_handle *wh_retain(ws_handle *w) {
    if (!w) return NULL;
    return arc_retain_as(ws_handle, w);
}
void wh_release(ws_handle *w) { arc_release(w); }
HANDLE wh_raw(const ws_handle *w) { return w ? w->raw : NULL; }
