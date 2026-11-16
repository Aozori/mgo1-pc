"""List the table of contents of an MGS3 Subsistence .DAT archive (read-only).

Archive format (from Archive_LoadToc 0x001013B8 / Archive_DecryptWords 0x00100CA0):
    sector 0:
      +0x00  u32 K                  (plain) seeds the keystream
      +0x04  12 bytes header        (encrypted)  word1 >> 16 = TOC size in sectors,
                                                 word2 & 0xFFFF = entry count
      +0x10  entries[count]         (encrypted, keystream continues)
             each 0x14 bytes: char name[16]; u32 offset (sectors, relative to archive start)
    keystream: s = K, c = K ^ 0xF0F0; per 4-byte LE word: w ^= s; s = s*0x02E90EDD + c

Usage:
    python tools/dat_toc.py <image.iso> <path-on-disc>          e.g. MGS/NET/STAGE_N.DAT
    python tools/dat_toc.py --file <extracted.dat>
"""
import os
import struct
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from iso9660 import Iso, SECTOR  # noqa: E402

MUL = 0x02E90EDD


class Keystream:
    def __init__(self, k):
        self.s = k & 0xFFFFFFFF
        self.c = (k ^ 0xF0F0) & 0xFFFFFFFF

    def decrypt(self, data):
        """XOR whole 4-byte words; a trailing partial word is XORed with the
        low bytes of the current state (the game treats it as a full word)."""
        out = bytearray(data)
        n4 = len(out) - len(out) % 4
        for i in range(0, n4, 4):
            w = struct.unpack_from("<I", out, i)[0] ^ self.s
            struct.pack_into("<I", out, i, w)
            self.s = (self.s * MUL + self.c) & 0xFFFFFFFF
        if n4 < len(out):
            ks = struct.pack("<I", self.s)
            for j in range(len(out) - n4):
                out[n4 + j] ^= ks[j]
            self.s = (self.s * MUL + self.c) & 0xFFFFFFFF
        return bytes(out)


def read_toc(read):
    """read(offset, size) -> bytes. Returns (header_words, entries)."""
    sec0 = read(0, SECTOR)
    k = struct.unpack_from("<I", sec0, 0)[0]
    ks = Keystream(k)
    hdr = ks.decrypt(sec0[4:16])
    w1, w2, w3 = struct.unpack("<III", hdr)
    toc_sectors = (w1 >> 16) & 0xFFFF
    count = w2 & 0xFFFF
    raw = read(0, max(toc_sectors, 1) * SECTOR)
    body = ks.decrypt(raw[16:16 + count * 0x14])
    entries = []
    for i in range(count):
        name = body[i * 0x14:i * 0x14 + 16].split(b"\0")[0].decode("latin1")
        off = struct.unpack_from("<I", body, i * 0x14 + 16)[0]
        entries.append((name, off))
    return (k, w1, w2, w3, toc_sectors, count), entries


def main(argv):
    if len(argv) == 3 and argv[1] == "--file":
        f = open(argv[2], "rb")
        size = os.path.getsize(argv[2])

        def read(off, n):
            f.seek(off)
            return f.read(n)
    elif len(argv) == 3:
        iso = Iso(argv[1])
        e = iso.find(argv[2])
        size = e["size"]

        def read(off, n):
            iso.f.seek(e["lba"] * SECTOR + off)
            return iso.f.read(n)
    else:
        print(__doc__)
        return 1
    (k, w1, w2, w3, toc_sectors, count), entries = read_toc(read)
    print(f"K=0x{k:08X} hdr=[{w1:08X} {w2:08X} {w3:08X}] toc_sectors={toc_sectors} entries={count} file_size={size:,}")
    offs = sorted(o for _, o in entries)
    for name, off in entries:
        nxt = next((o for o in offs if o > off), size // SECTOR)
        print(f"  {name:16s} sector {off:7d}  (~{(nxt - off) * SECTOR:>11,} bytes)")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))


# ---------------------------------------------------------------------------
# Stage entries (second layer), from Stage_ReadCallback 0x00101810 /
# Stage_NameHash 0x00123150. Same LCG XOR cipher, keyed by the stage name and
# the archive's K:
#   h = name hash (24-bit: h = ((h<<5 | h>>19) + ch) & 0xFFFFFF; 0 -> 1)
#   c = h*0x81 + 0x7A88FB59
#   s = h*0x81 + K - 0x5876DA27
# Decrypted stage: u32 count; count * 8-byte entries; (a first entry of
# 0x7F000000 is a marker); data follows, keystream continuous.

def stage_name_hash(name):
    h = 0
    for ch in name.encode("latin1"):
        h = (((h << 5) | (h >> 19)) + ch) & 0xFFFFFF
    return h or 1


def stage_keystream(name, archive_k):
    h = stage_name_hash(name)
    ks = Keystream(0)
    ks.c = (h * 0x81 + 0x7A88FB59) & 0xFFFFFFFF
    ks.s = (h * 0x81 + archive_k - 0x5876DA27) & 0xFFFFFFFF
    return ks


def decrypt_stage(raw, name, archive_k):
    """Decrypt a whole stage entry (bytes as stored in the archive)."""
    return stage_keystream(name, archive_k).decrypt(raw)
