"""Summarise KMsg request builders / reply handlers from Ghidra decompiler output.

For each decompiled file, prints the ordered payload operations:
SetCommand, Put*/Get* (with fixed sizes), HasMore loops, Blowfish, request
state/result updates, and unnamed helpers in the KMsg library range.

Usage: python tools/kmsg_layout.py <decomp dir> <glob> [<glob> ...]
   e.g. python tools/kmsg_layout.py ghidra/out/decomp "*KMsg_Req_4*" "*KMsg_On_S2_4*"
"""
import glob
import os
import re
import sys

OPS = [
    (r"KMsg_SetCommand\([^,]+,(0x[0-9a-f]+|\d+)\)", lambda m: f"CMD {int(m.group(1), 0):#06x}"),
    (r"KMsg_PutU8(?:_B)?\(", lambda m: "u8"),
    (r"KMsg_PutU16\(", lambda m: "u16"),
    (r"KMsg_PutU32\(", lambda m: "u32"),
    (r"KMsg_PutFixed\([^;]*,(0x[0-9a-f]+|\d+)\)", lambda m: f"bytes[{int(m.group(1), 0)}]"),
    (r"KMsg_GetU8(?:_B)?\(", lambda m: "u8"),
    (r"KMsg_GetU16(?:_A)?\(", lambda m: "u16"),
    (r"KMsg_GetU32(?:_B)?\(", lambda m: "u32"),
    (r"KMsg_GetFixedStr\([^;]*,(0x[0-9a-f]+|\d+)\)", lambda m: f"str[{int(m.group(1), 0)}]"),
    (r"KMsg_GetCStr\(", lambda m: "cstr"),
    (r"KMsg_HasMore\(", lambda m: "LOOP(records until end)"),
    (r"KMsg_BlowfishPayload\([^;]*,(\d)\)", lambda m: "BLOWFISH-" + ("enc" if m.group(1) == "0" else "dec")),
    (r"KMsg_SetReqState\([^,]+,(0x[0-9a-f]+|\d+|[^,]+),(\d)\)", lambda m: f"req[{m.group(1)}]={m.group(2)}"),
    (r"KMsg_SetReqResult\([^,]+,(0x[0-9a-f]+|\d+|[^,]+),", lambda m: f"result[{m.group(1)}]"),
    (r"\b(FUN_0019[0-9a-f]{4})\(", lambda m: f"?{m.group(1)}"),
    (r"\+ (0x[0-9a-f]{3,5})\) = ", lambda m: f"store@ctx+{m.group(1)}"),
    (r"\* (0x[0-9a-f]+) \+ \w+ \+ (0x[0-9a-f]+)\)", lambda m: f"table[i*{m.group(1)}]@ctx+{m.group(2)}"),
]
PAT = re.compile("|".join(f"(?:{p})" for p, _ in OPS))


def summarise(path):
    src = open(path, encoding="utf-8").read()
    body = src.split("{", 1)[1] if "{" in src else src
    out = []
    pos = 0
    while True:
        best = None
        for p, f in OPS:
            m = re.compile(p).search(body, pos)
            if m and (best is None or m.start() < best[0].start()):
                best = (m, f)
        if not best:
            break
        m, f = best
        out.append(f(m))
        pos = m.end()
    return out


def main(argv):
    if len(argv) < 3:
        print(__doc__)
        return 1
    files = sorted({f for g in argv[2:] for f in glob.glob(os.path.join(argv[1], g))})
    for f in files:
        name = os.path.basename(f)[:-2]
        ops = summarise(f)
        print(f"{name:42s} {' '.join(ops)}")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
