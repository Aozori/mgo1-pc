"""Names for a stage overlay's command table, from the actor-name strings its constructors use.

Every actor constructor loads the address of its own name ("NewOnlineItemMan") before it
creates the actor, so the code itself says what most command IDs build.

Usage: python tools/overlay_names.py <image.bin> [--all] [--base 100000]
  image   a stage image from tools/build_stage_image.py (or a 32 MB RAM dump with --base 0)
  --all   also list the constructors that aren't in the command table
"""
import argparse
import bisect
import re
import struct

HDR = 0x002DA680


def name_refs(d, base, entries):
    """{function start: name} for every 'New...' string whose address the code builds.

    Function starts are `entries` (the command table) plus every `jal` target."""
    n = len(d) // 4
    w = struct.unpack("<%dI" % n, d[:n * 4])
    # (the byte before a name can be the end of a float constant, so only the end is checked)
    strs = {base + m.start(1): m.group(1).decode() for m in re.finditer(rb"(New[A-Z]\w{2,60})\x00", d)}
    starts = sorted({(x & 0x3FFFFFF) << 2 for x in w if x >> 26 == 3} | set(entries))
    out = {}
    for i, x in enumerate(w):
        if x >> 26 != 0x0F:                    # lui rt, hi ... addiu rd, rt, lo
            continue
        rt, hi = x >> 16 & 31, (x & 0xFFFF) << 16
        for y in w[i + 1:i + 12]:
            if y >> 26 == 0x09 and (y >> 21 & 31) == rt:
                lo = y & 0xFFFF
                s = strs.get(hi + lo - (0x10000 if lo & 0x8000 else 0))
                if s:
                    out.setdefault(starts[bisect.bisect_right(starts, base + i * 4) - 1], s)
                break
    return out


def command_table(d, base):
    tab, out = struct.unpack_from("<I", d, HDR + 0xC - base)[0], []
    while True:
        i, f = struct.unpack_from("<II", d, tab - base + 8 * len(out))
        if not f:
            return out
        out.append((i, f))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("image")
    ap.add_argument("--all", action="store_true")
    ap.add_argument("--base", default="100000")
    a = ap.parse_args()
    base = int(a.base, 16)
    d = open(a.image, "rb").read()
    tab = command_table(d, base)
    refs = name_refs(d, base, [f for _, f in tab])
    for i, f in tab:
        print("%08X  %08X  %s" % (i, f, refs.get(f, "-")))
    print("%d of %d commands named" % (sum(f in refs for _, f in tab), len(tab)))
    if a.all:
        for f in sorted(set(refs) - {f for _, f in tab}):
            print("          %08X  %s" % (f, refs[f]))


if __name__ == "__main__":
    main()
