"""Write every stage's code overlay (section 0x7F010000, loaded at 0x002DA680) to a folder,
as input for the static recompiler (tools/ee_recomp.py, docs/RECOMP.md):

    python -I tools/extract_overlays.py <image.iso> [--archive MGS/NET/STAGE_N.DAT] [--out disc/overlays]
        [--min-size 65536]

One file per stage, <stage>.bin. Stages whose overlay is a stub (the r_* stages' 4 KB) are
skipped unless --min-size 0. The output is game data: it stays under disc/ (git-ignored).
"""
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from iso9660 import Iso, SECTOR  # noqa: E402
from dat_toc import read_toc  # noqa: E402
from stage_extract import stage_sections  # noqa: E402

OVERLAY_SECTION = 0x7F010000


def main(argv):
    args = list(argv[1:])
    opts = {"--archive": "MGS/NET/STAGE_N.DAT", "--out": os.path.join("disc", "overlays"), "--min-size": "65536"}
    for k in list(opts):
        if k in args:
            i = args.index(k)
            opts[k] = args[i + 1]
            del args[i:i + 2]
    if len(args) != 1:
        print(__doc__)
        return 1
    iso = Iso(args[0])
    e = iso.find(opts["--archive"])

    def read(off, n):
        iso.f.seek(e["lba"] * SECTOR + off)
        return iso.f.read(n)
    (k, *_), ents = read_toc(read)
    os.makedirs(opts["--out"], exist_ok=True)
    for stage, sector in ents:
        base = sector * SECTOR
        for sid, data, info in stage_sections(lambda off, n, b=base: read(b + off, n), stage, k):
            if sid != OVERLAY_SECTION:
                continue
            if len(data) < int(opts["--min-size"]):
                print(f"{stage}: overlay {len(data):,} bytes (skipped)")
                break
            with open(os.path.join(opts["--out"], stage + ".bin"), "wb") as f:
                f.write(data)
            print(f"{stage}: overlay {len(data):,} bytes")
            break
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
