"""Turn the generated icon PNG into the Windows asset set.

No Pillow on this machine and no network, so the PNG is decoded with the
standard library only (8-bit, non-interlaced, filters 0-4) and re-encoded by
hand:

  assets/winshell.ico          multi-size icon (BMP entries 16-128, PNG 256)
  assets/winshell-64.png       small PNG for docs / previews
  installer/assets/icon_rgba.bin   64x64 RGBA bytes for egui's window icon
  installer/assets/icon_rgba.txt   the width/height constants (kept in sync)
"""
import io, os, struct, zlib

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SRC = os.path.join(ROOT, 'assets', 'icon-source.png')


def read_png(path):
    data = open(path, 'rb').read()
    assert data[:8] == b'\x89PNG\r\n\x1a\n', 'not a png'
    pos = 8
    idat = bytearray()
    w = h = bitdepth = color = interlace = None
    while pos < len(data):
        ln = struct.unpack('>I', data[pos:pos + 4])[0]
        typ = data[pos + 4:pos + 8]
        body = data[pos + 8:pos + 8 + ln]
        pos += 12 + ln
        if typ == b'IHDR':
            w, h, bitdepth, color, _comp, _filt, interlace = struct.unpack('>IIBBBBB', body)
        elif typ == b'IDAT':
            idat += body
        elif typ == b'IEND':
            break
    assert bitdepth == 8 and interlace == 0, (bitdepth, interlace)
    assert color in (2, 6), 'need RGB or RGBA, got color type %d' % color
    bpp = 3 if color == 2 else 4
    raw = zlib.decompress(bytes(idat))
    stride = w * bpp
    out = bytearray(h * stride)
    prev = bytearray(stride)
    p = 0
    for y in range(h):
        f = raw[p]
        p += 1
        line = bytearray(raw[p:p + stride])
        p += stride
        if f == 0:
            pass
        elif f == 1:
            for i in range(bpp, stride):
                line[i] = (line[i] + line[i - bpp]) & 0xFF
        elif f == 2:
            for i in range(stride):
                line[i] = (line[i] + prev[i]) & 0xFF
        elif f == 3:
            for i in range(stride):
                left = line[i - bpp] if i >= bpp else 0
                line[i] = (line[i] + ((left + prev[i]) >> 1)) & 0xFF
        elif f == 4:
            for i in range(stride):
                a = line[i - bpp] if i >= bpp else 0
                b = prev[i]
                c = prev[i - bpp] if i >= bpp else 0
                pa, pb, pc = abs(b - c), abs(a - c), abs(a + b - 2 * c)
                pr = a if (pa <= pb and pa <= pc) else (b if pb <= pc else c)
                line[i] = (line[i] + pr) & 0xFF
        else:
            raise ValueError('bad filter %d' % f)
        out[y * stride:(y + 1) * stride] = line
        prev = line
    # normalise to RGBA
    rgba = bytearray(w * h * 4)
    if bpp == 4:
        rgba[:] = out
    else:
        for i in range(w * h):
            rgba[i * 4:i * 4 + 3] = out[i * 3:i * 3 + 3]
            rgba[i * 4 + 3] = 255
    return w, h, rgba


def resize(w, h, rgba, nw, nh):
    """Box filter downscale (good enough for an icon, and it keeps edges crisp
    when the ratio is an integer)."""
    out = bytearray(nw * nh * 4)
    for y in range(nh):
        y0 = y * h // nh
        y1 = max(y0 + 1, (y + 1) * h // nh)
        for x in range(nw):
            x0 = x * w // nw
            x1 = max(x0 + 1, (x + 1) * w // nw)
            r = g = b = a = 0
            n = 0
            for yy in range(y0, y1):
                base = (yy * w + x0) * 4
                for _ in range(x0, x1):
                    r += rgba[base]
                    g += rgba[base + 1]
                    b += rgba[base + 2]
                    a += rgba[base + 3]
                    base += 4
                    n += 1
            o = (y * nw + x) * 4
            out[o] = r // n
            out[o + 1] = g // n
            out[o + 2] = b // n
            out[o + 3] = a // n
    return out


def png_bytes(nw, nh, rgba):
    raw = bytearray()
    for y in range(nh):
        raw.append(0)
        raw += rgba[y * nw * 4:(y + 1) * nw * 4]

    def chunk(typ, body):
        return (struct.pack('>I', len(body)) + typ + body +
                struct.pack('>I', zlib.crc32(typ + body) & 0xFFFFFFFF))

    ihdr = struct.pack('>IIBBBBB', nw, nh, 8, 6, 0, 0, 0)
    return (b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', ihdr) +
            chunk(b'IDAT', zlib.compress(bytes(raw), 9)) + chunk(b'IEND', b''))


def dib_bytes(nw, nh, rgba):
    """32-bit bottom-up BMP with an AND mask, the classic icon entry."""
    hdr = struct.pack('<IiiHHIIiiII', 40, nw, nh * 2, 1, 32, 0, 0, 0, 0, 0, 0)
    pixels = bytearray()
    for y in range(nh - 1, -1, -1):
        row = rgba[y * nw * 4:(y + 1) * nw * 4]
        for x in range(nw):
            r, g, b, a = row[x * 4:x * 4 + 4]
            pixels += bytes((b, g, r, a))
    mask_stride = ((nw + 31) // 32) * 4
    mask = bytearray(mask_stride * nh)
    for y in range(nh):
        for x in range(nw):
            if rgba[(y * nw + x) * 4 + 3] == 0:
                mask[y * mask_stride + (x // 8)] |= 0x80 >> (x % 8)
    return hdr + bytes(pixels) + bytes(mask)


def build_ico(entries):
    head = struct.pack('<HHH', 0, 1, len(entries))
    body = b''
    offset = 6 + 16 * len(entries)
    dirs = b''
    for nw, nh, blob in entries:
        dirs += struct.pack('<BBBBHHII', nw & 0xFF, nh & 0xFF, 0, 0, 1, 32,
                            len(blob), offset)
        offset += len(blob)
        body += blob
    return head + dirs + body


def main():
    w, h, rgba = read_png(SRC)
    print('source %dx%d' % (w, h))
    corner = tuple(rgba[3::4][0:1]) + tuple(rgba[(w - 1) * 4 + 3:(w - 1) * 4 + 4])
    print('alpha corners:', rgba[3], rgba[((h - 1) * w + w - 1) * 4 + 3])

    sizes = [16, 32, 48, 64, 256]
    cache = {}
    for s in sizes:
        cache[s] = resize(w, h, rgba, s, s)

    entries = []
    for s in sizes:
        if s == 256:
            entries.append((s, s, png_bytes(s, s, cache[s])))
        else:
            entries.append((s, s, dib_bytes(s, s, cache[s])))
    ico = build_ico(entries)
    out_ico = os.path.join(ROOT, 'assets', 'winshell.ico')
    open(out_ico, 'wb').write(ico)
    print('wrote %s (%d bytes)' % (out_ico, len(ico)))

    preview = png_bytes(64, 64, cache[64])
    open(os.path.join(ROOT, 'assets', 'winshell-64.png'), 'wb').write(preview)
    preview256 = png_bytes(256, 256, cache[256])
    open(os.path.join(ROOT, 'assets', 'winshell.png'), 'wb').write(preview256)

    inst = os.path.join(ROOT, 'installer', 'assets')
    os.makedirs(inst, exist_ok=True)
    open(os.path.join(inst, 'icon_rgba.bin'), 'wb').write(bytes(cache[64]))
    open(os.path.join(inst, 'icon_size.txt'), 'w', newline='\n').write('64 64\n')
    print('wrote installer/assets/icon_rgba.bin')


main()
