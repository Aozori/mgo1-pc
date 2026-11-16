"""Scan files inside the ISO for MIPS jal/j instructions targeting given addresses.

Finds code that calls into the main executable from data archives (e.g. overlays).

Usage: python tools/scan_jal.py <image.iso> <path-on-disc> <hex addr> [hex addr ...]
"""
import os
import struct
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from iso9660 import Iso, SECTOR  # noqa: E402

CHUNK = 64 * 1024 * 1024


def main(argv):
    if len(argv) < 4:
        print(__doc__)
        return 1
    iso = Iso(argv[1])
    entry = iso.find(argv[2])
    targets = [int(a, 16) for a in argv[3:]]
    pats = {}
    for t in targets:
        pats[struct.pack("<I", 0x0C000000 | (t >> 2))] = f"jal 0x{t:08X}"
        pats[struct.pack("<I", 0x08000000 | (t >> 2))] = f"j   0x{t:08X}"
    print(f"{argv[2]}: {entry['size']:,} bytes")
    hits = 0
    pos, size = 0, entry["size"]
    while pos < size:
        n = min(CHUNK + 4, size - pos)
        iso.f.seek(entry["lba"] * SECTOR + pos)
        buf = iso.f.read(n)
        for pat, label in pats.items():
            i = buf.find(pat)
            while i != -1:
                if i < CHUNK or pos + CHUNK >= size:
                    aligned = "aligned" if (pos + i) % 4 == 0 else "UNALIGNED"
                    print(f"  {label} at file offset 0x{pos + i:08X} ({aligned})")
                    hits += 1
                i = buf.find(pat, i + 1)
        pos += CHUNK
    print(f"  {hits} hits")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
