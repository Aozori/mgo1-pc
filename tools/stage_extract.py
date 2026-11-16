"""Extract the sections of stages inside an MGS3 Subsistence STAGE*.DAT archive.

Three layers (see docs/NOTES.md "Archives and overlays"):
  1. archive TOC          LCG-XOR keyed by the archive's first word K
  2. stage header         LCG-XOR keyed by hash(stage name) and K:
                            u32 count; count x {u32 id, u32 value}
                            id 0x7Fxxxxxx (except 0x7F000000) = section, value = uncompressed size
                            a following id 0x7Exxxxxx = compressed, low 24 bits = compressed size
                            id 0x01/0x03... = files (offsets inside the decompressed section)
  3. compressed section   LCG-XOR keyed by its own first u16 (k = u16 ^ 0x9385,
                          s = k | (k ^ 0x6576) << 16, c = k * 0x116), first u16 += 0x8F3,
                          then zlib (1.1.3) inflate
Sections follow the header (header rounded up to a sector) back to back, each
taking ceil(disk_size / 0x800) sectors.

Usage:
    python tools/stage_extract.py <image.iso> <archive-on-disc> [stage ...] [--out DIR] [--list]
Read-only on the ISO. Writes <out>/<stage>/<section-id>.bin (keep under disc/, git-ignored).
"""
import os
import struct
import sys
import zlib

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from iso9660 import Iso, SECTOR  # noqa: E402
from dat_toc import Keystream, read_toc, stage_keystream  # noqa: E402


def round_sec(n):
    return (n + SECTOR - 1) // SECTOR * SECTOR


def decode_section(raw):
    k = (struct.unpack_from("<H", raw, 0)[0] ^ 0x9385) & 0xFFFF
    ks = Keystream(0)
    ks.s = (k | ((k ^ 0x6576) << 16)) & 0xFFFFFFFF
    ks.c = (k * 0x116) & 0xFFFFFFFF
    dec = bytearray(ks.decrypt(raw))
    struct.pack_into("<H", dec, 0, (struct.unpack_from("<H", dec, 0)[0] + 0x8F3) & 0xFFFF)
    return zlib.decompress(bytes(dec))


def stage_sections(read_stage, name, archive_k):
    """read_stage(off, n) reads relative to the stage start. Yields (id, data, info)."""
    first = read_stage(0, SECTOR)
    ks = stage_keystream(name, archive_k)
    sec0 = ks.decrypt(first)
    count = struct.unpack_from("<I", sec0, 0)[0]
    hdr_len = round_sec(4 + count * 8)
    if hdr_len > SECTOR:
        sec0 += ks.decrypt(read_stage(SECTOR, hdr_len - SECTOR))
    ents = [struct.unpack_from("<II", sec0, 4 + i * 8) for i in range(count)]
    cursor = hdr_len
    for i, (eid, val) in enumerate(ents):
        if eid >> 24 != 0x7F or eid == 0x7F000000:
            continue
        comp = i + 1 < count and ents[i + 1][0] >> 24 == 0x7E
        if comp:
            csize = ents[i + 1][0] & 0xFFFFFF
            raw = read_stage(cursor, csize)
            data = decode_section(raw)
            info = f"compressed {csize:,} -> {len(data):,}"
            cursor += round_sec(csize)
        else:
            data = read_stage(cursor, val)
            info = f"raw {val:,}"
            cursor += round_sec(val)
        yield eid, data, info
    return


def main(argv):
    args = [a for a in argv[1:]]
    out_dir, list_only = None, False
    if "--out" in args:
        i = args.index("--out")
        out_dir = args[i + 1]
        del args[i:i + 2]
    if "--list" in args:
        list_only = True
        args.remove("--list")
    if len(args) < 2:
        print(__doc__)
        return 1
    iso = Iso(args[0])
    e = iso.find(args[1])

    def read(off, n):
        iso.f.seek(e["lba"] * SECTOR + off)
        return iso.f.read(n)
    (k, *_), ents = read_toc(read)
    wanted = set(args[2:])
    for name, sec in ents:
        if wanted and name not in wanted:
            continue
        print(f"{name}  (sector {sec})")
        if list_only and not out_dir:
            pass

        def read_stage(off, n, base=sec * SECTOR):
            return read(base + off, n)
        try:
            for eid, data, info in stage_sections(read_stage, name, k):
                print(f"   section {eid:08X}: {info}")
                if out_dir:
                    d = os.path.join(out_dir, name)
                    os.makedirs(d, exist_ok=True)
                    with open(os.path.join(d, f"{eid:08X}.bin"), "wb") as f:
                        f.write(data)
        except Exception as ex:
            print(f"   ERROR: {type(ex).__name__}: {ex}")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
