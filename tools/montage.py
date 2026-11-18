"""Tile PNG screenshots (e.g. runtime --shots output) into one half-size montage.

Usage: python tools/montage.py <out.png> <in1.png> [in2.png ...]
"""
import struct
import sys
import zlib


def load(path):
    d = open(path, 'rb').read()
    i, idat = 8, b''
    while i < len(d):
        n = struct.unpack('>I', d[i:i + 4])[0]
        t, c = d[i + 4:i + 8], d[i + 8:i + 8 + n]
        if t == b'IHDR':
            w, h = struct.unpack('>II', c[:8])
        elif t == b'IDAT':
            idat += c
        i += 12 + n
    raw = zlib.decompress(idat)
    return w, h, [raw[y * (w * 3 + 1) + 1:(y + 1) * (w * 3 + 1)] for y in range(h)]


def main(argv):
    out, files = argv[1], argv[2:]
    W, H, cols = 256, 224, 4
    rows_n = (len(files) + cols - 1) // cols
    img = [bytearray(W * cols * 3) for _ in range(H * rows_n)]
    for k, f in enumerate(files):
        w, h, rows = load(f)
        cx, cy = (k % cols) * W, (k // cols) * H
        for y in range(H):
            src = rows[min(h - 1, y * 2)]
            for x in range(W):
                s = min(w - 1, x * 2) * 3
                img[cy + y][(cx + x) * 3:(cx + x) * 3 + 3] = src[s:s + 3]
    raw = b''.join(b'\0' + bytes(r) for r in img)

    def chunk(t, c):
        return struct.pack('>I', len(c)) + t + c + struct.pack('>I', zlib.crc32(t + c))

    png = b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', W * cols, H * rows_n, 8, 2, 0, 0, 0))
    png += chunk(b'IDAT', zlib.compress(raw)) + chunk(b'IEND', b'')
    open(out, 'wb').write(png)


if __name__ == '__main__':
    main(sys.argv)
