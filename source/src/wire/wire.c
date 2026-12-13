/* ============================================================================
 * wire.c — 客户端与守护进程共用的帧编解码
 *
 * 帧格式：12 字节定长头（magic 'WSEL'、u32 长度、u16 版本、u16 操作码）
 * 加负载，全部小端，单帧上限 1 MiB。先验 magic/版本/长度再读负载，
 * 任何不符立即返回协议错误并断开，避免对端用超大长度耗尽内存。
 * 两端共用同一份实现，防止“各写一遍、理解不一致”。
 * ==========================================================================*/
#include "elevate.h"

static int write_all(HANDLE h, const void *data, uint32_t len) {
    const uint8_t *p = (const uint8_t *)data;
    while (len) {
        DWORD chunk = len > 0x10000u ? 0x10000u : len;
        DWORD wrote = 0;
        if (!WriteFile(h, p, chunk, &wrote, NULL) || wrote == 0) return -1;
        p += wrote;
        len -= wrote;
    }
    return 0;
}

static int read_all(HANDLE h, void *data, uint32_t len) {
    uint8_t *p = (uint8_t *)data;
    while (len) {
        DWORD chunk = len > 0x10000u ? 0x10000u : len;
        DWORD got = 0;
        if (!ReadFile(h, p, chunk, &got, NULL) || got == 0) return -1;
        p += got;
        len -= got;
    }
    return 0;
}

int ws_el_write_frame(HANDLE pipe, uint16_t op, const void *payload, uint32_t length) {
    if (!pipe || pipe == INVALID_HANDLE_VALUE) return -1;
    if (length > WS_EL_MAX_FRAME || (length && !payload)) return -2;
    uint8_t header[12];
    ws_el_put_u32(header + 0, WS_EL_MAGIC);
    ws_el_put_u32(header + 4, length);
    ws_el_put_u16(header + 8, WS_EL_VERSION);
    ws_el_put_u16(header + 10, op);
    if (write_all(pipe, header, sizeof(header)) != 0) return -1;
    if (length && write_all(pipe, payload, length) != 0) return -1;
    return 0;
}

int ws_el_read_frame(HANDLE pipe, uint8_t *buffer, uint32_t capacity,
                     ws_el_frame *out) {
    if (!pipe || pipe == INVALID_HANDLE_VALUE || !buffer || !out) return -1;
    uint8_t header[12];
    if (read_all(pipe, header, sizeof(header)) != 0) return -1;
    uint32_t magic = ws_el_get_u32(header + 0);
    uint32_t length = ws_el_get_u32(header + 4);
    uint16_t version = ws_el_get_u16(header + 8);
    uint16_t op = ws_el_get_u16(header + 10);
    if (magic != WS_EL_MAGIC || version != WS_EL_VERSION) return -2;
    if (length > WS_EL_MAX_FRAME || length > capacity) return -2;
    if (length && read_all(pipe, buffer, length) != 0) return -1;
    out->op = op;
    out->length = length;
    out->data = buffer;
    return 0;
}
