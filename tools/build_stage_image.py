"""Build a flat EE memory image (base 0x00100000) for one stage, entirely from the disc:

    0x00100000  MGS3_N.ELF image (unpacked)
    ...         zeros (.bss and heap gap)
    0x002DA680  the stage's code overlay (section 0x7F010000)

The result can be imported with ghidra\\analyze_ram.cmd like a savestate RAM cut,
but it contains no runtime state, so analysis no longer depends on savestates.

Usage:
    python tools/build_stage_image.py <image.iso> <archive-on-disc> <stage> <out.bin>
        [--elf disc/MGS3_N.unpacked.bin]
    e.g. python tools/build_stage_image.py "<iso>" MGS/NET/STAGE_N.DAT ntmenu2 disc/stage_ntmenu2.bin
"""
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from iso9660 import Iso, SECTOR  # noqa: E402
from dat_toc import read_toc  # noqa: E402
from stage_extract import stage_sections  # noqa: E402

BASE = 0x00100000
OVERLAY_BASE = 0x002DA680
OVERLAY_SECTION = 0x7F010000


def main(argv):
    args = list(argv[1:])
    elf = os.path.join("disc", "MGS3_N.unpacked.bin")
    if "--elf" in args:
        i = args.index("--elf")
        elf = args[i + 1]
        del args[i:i + 2]
    if len(args) != 4:
        print(__doc__)
        return 1
    iso_path, archive, stage, out = args
    iso = Iso(iso_path)
    e = iso.find(archive)

    def read(off, n):
        iso.f.seek(e["lba"] * SECTOR + off)
        return iso.f.read(n)
    (k, *_), ents = read_toc(read)
    sectors = dict(ents)
    if stage not in sectors:
        print(f"stage {stage!r} not in {archive}")
        return 2
    base = sectors[stage] * SECTOR
    overlay = None
    for sid, data, info in stage_sections(lambda off, n: read(base + off, n), stage, k):
        if sid == OVERLAY_SECTION:
            overlay = data
            print(f"{stage}: overlay section {sid:08X} ({info})")
            break
    if overlay is None:
        print(f"{stage}: no {OVERLAY_SECTION:08X} section")
        return 3
    image = open(elf, "rb").read()
    if BASE + len(image) > OVERLAY_BASE:
        print("ELF image overlaps the overlay base")
        return 4
    buf = bytearray(OVERLAY_BASE - BASE + len(overlay))
    buf[:len(image)] = image
    buf[OVERLAY_BASE - BASE:] = overlay
    with open(out, "wb") as f:
        f.write(buf)
    print(f"wrote {out}: 0x{BASE:08X}-0x{BASE + len(buf):08X} ({len(buf):,} bytes); "
          f"overlay 0x{OVERLAY_BASE:08X}-0x{OVERLAY_BASE + len(overlay):08X}")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
