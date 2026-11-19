"""Compare two RGB/RGBA PNG frames (e.g. the Vulkan renderer against the software one).

    python -I tools/png_diff.py <a.png> <b.png> [diff.png]

Prints how many pixels differ, by how much, and their bounding box; with a third
argument writes an image with the differing pixels in white over a dimmed copy of a.
"""
import struct
import sys
import zlib


def read_png(path):
    data = open(path, 'rb').read()
    assert data[:8] == b'\x89PNG\r\n\x1a\n', path + ': not a PNG'
    pos, idat, w, h, ctype = 8, b'', 0, 0, 0
    while pos < len(data):
        n, typ = struct.unpack('>I4s', data[pos:pos + 8])
        body = data[pos + 8:pos + 8 + n]
        if typ == b'IHDR':
            w, h, depth, ctype = struct.unpack('>IIBB', body[:10])
            assert depth == 8 and ctype in (2, 6), path + ': only 8-bit RGB/RGBA'
        elif typ == b'IDAT':
            idat += body
        pos += 12 + n
    bpp = 3 if ctype == 2 else 4
    raw = zlib.decompress(idat)
    stride = w * bpp
    out = bytearray(w * h * 3)
    prev = bytearray(stride)
    for y in range(h):
        f = raw[y * (stride + 1)]
        line = bytearray(raw[y * (stride + 1) + 1:(y + 1) * (stride + 1)])
        for i in range(stride):
            a = line[i - bpp] if i >= bpp else 0
            b = prev[i]
            c = prev[i - bpp] if i >= bpp else 0
            if f == 1: line[i] = (line[i] + a) & 255
            elif f == 2: line[i] = (line[i] + b) & 255
            elif f == 3: line[i] = (line[i] + (a + b) // 2) & 255
            elif f == 4:
                p = a + b - c
                pa, pb, pc = abs(p - a), abs(p - b), abs(p - c)
                line[i] = (line[i] + (a if pa <= pb and pa <= pc else b if pb <= pc else c)) & 255
        prev = line
        for x in range(w):
            out[(y * w + x) * 3:(y * w + x) * 3 + 3] = line[x * bpp:x * bpp + 3]
    return w, h, out


def write_png(path, w, h, rgb):
    raw = b''.join(b'\x00' + bytes(rgb[y * w * 3:(y + 1) * w * 3]) for y in range(h))
    def chunk(t, b):
        return struct.pack('>I', len(b)) + t + b + struct.pack('>I', zlib.crc32(t + b) & 0xffffffff)
    open(path, 'wb').write(b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', w, h, 8, 2, 0, 0, 0)) +
                           chunk(b'IDAT', zlib.compress(raw)) + chunk(b'IEND', b''))


def main(argv):
    wa, ha, a = read_png(argv[1])
    wb, hb, b = read_png(argv[2])
    if (wa, ha) != (wb, hb):
        print(f'sizes differ: {wa}x{ha} vs {wb}x{hb}')
        return 1
    n, worst, total = 0, 0, 0
    x0, y0, x1, y1 = wa, ha, -1, -1
    mask = bytearray(wa * ha)
    for i in range(wa * ha):
        d = max(abs(a[i * 3 + k] - b[i * 3 + k]) for k in range(3))
        if d:
            n += 1
            total += d
            worst = max(worst, d)
            mask[i] = 1
            x, y = i % wa, i // wa
            x0, y0, x1, y1 = min(x0, x), min(y0, y), max(x1, x), max(y1, y)
    if not n:
        print(f'identical ({wa}x{ha})')
    else:
        print(f'{n} of {wa * ha} pixels differ ({100.0 * n / (wa * ha):.3f}%), mean {total / n:.1f}, max {worst}; '
              f'box ({x0},{y0})-({x1},{y1})')
    if len(argv) > 3:
        out = bytearray(a[i] // 3 for i in range(len(a)))
        for i in range(wa * ha):
            if mask[i]: out[i * 3:i * 3 + 3] = b'\xff\xff\xff'
        write_png(argv[3], wa, ha, out)
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv))
