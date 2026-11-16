"""Find every jal to given functions in a RAM/EE image and recover the constant
loaded into an argument register at each call site.

Checks the branch delay slot first (it runs before the call), then walks back up
to --back instructions for the last write to the register. Understands
addiu/ori rX, zero, imm and lui+addiu/ori pairs; anything else prints '?'.

Usage:
    python tools/call_args.py <image> <base hex> <reg> <target hex> [target ...] [--back N]
    e.g. python tools/call_args.py disc/savestates/after/eeMemory.bin 0 a1 19a120 18fcb8
"""
import struct
import sys

REGS = ["zero", "at", "v0", "v1", "a0", "a1", "a2", "a3", "t0", "t1", "t2", "t3", "t4", "t5", "t6", "t7",
        "s0", "s1", "s2", "s3", "s4", "s5", "s6", "s7", "t8", "t9", "k0", "k1", "gp", "sp", "fp", "ra"]


def s16(x):
    return x - 0x10000 if x & 0x8000 else x


def writes(w):
    """Return (dest_reg, kind, info) for instructions that write a GPR, else None."""
    op = w >> 26
    rs, rt, rd = (w >> 21) & 31, (w >> 16) & 31, (w >> 11) & 31
    imm = w & 0xFFFF
    if op == 0x09 or op == 0x19:          # addiu / daddiu
        return rt, "addiu", (rs, s16(imm))
    if op == 0x0D:                        # ori
        return rt, "ori", (rs, imm)
    if op == 0x0F:                        # lui
        return rt, "lui", imm << 16
    if op in (0x20, 0x21, 0x23, 0x24, 0x25, 0x27, 0x37, 0x1E):   # loads
        return rt, "load", None
    if op == 0 and (w & 0x3F) not in (0x08, 0x09, 0x0C, 0x0D, 0x18, 0x19, 0x1A, 0x1B):
        return rd, "rtype", (rs, rt, w & 0x3F)
    if op == 0x03:                        # jal clobbers v0/v1 etc.; treat as barrier
        return None, "call", None
    return None


def resolve(img, base, site, reg, back):
    W = lambda a: struct.unpack_from("<I", img, a - base)[0]
    order = [site + 4] + [site - 4 * k for k in range(1, back + 1)]
    for i, a in enumerate(order):
        if a - base < 0:
            break
        r = writes(W(a))
        if r is None:
            continue
        dest, kind, info = r
        if kind == "call" and i > 0:
            return "?", f"call at {a:08X} before set"
        if dest != reg:
            continue
        if kind in ("addiu", "ori"):
            src, imm = info
            if src == 0:
                return imm & 0xFFFFFFFF, f"{kind} @{a:08X}"
            # look for lui src just before
            for k in range(1, 8):
                b = a - 4 * k
                rr = writes(W(b))
                if rr and rr[0] == src:
                    if rr[1] == "lui":
                        return (rr[2] + imm) & 0xFFFFFFFF, f"lui+{kind} @{b:08X}"
                    break
            return "?", f"{kind} from {REGS[src]} @{a:08X}"
        if kind == "rtype":
            rs, rt, fn = info
            if fn in (0x21, 0x25, 0x2D) and (rs == 0 or rt == 0):   # move
                return "?", f"move from {REGS[rs or rt]} @{a:08X}"
            return "?", f"rtype @{a:08X}"
        if kind == "lui":
            return info, f"lui @{a:08X}"
        return "?", f"{kind} @{a:08X}"
    return "?", "not found"


def main(argv):
    back = 16
    if "--back" in argv:
        i = argv.index("--back")
        back = int(argv[i + 1])
        argv = argv[:i] + argv[i + 2:]
    if len(argv) < 5:
        print(__doc__)
        return 1
    img = open(argv[1], "rb").read()
    base = int(argv[2], 16)
    reg = REGS.index(argv[3])
    for t in (int(x, 16) for x in argv[4:]):
        jal = 0x0C000000 | ((t >> 2) & 0x03FFFFFF)
        j = 0x08000000 | ((t >> 2) & 0x03FFFFFF)
        sites = []
        for o in range(0, len(img) - 3, 4):
            w = struct.unpack_from("<I", img, o)[0]
            if w == jal or w == j:
                sites.append((base + o, "jal" if w == jal else "j"))
        print(f"== target 0x{t:08X}: {len(sites)} call sites ({argv[3]})")
        for site, kind in sites:
            val, how = resolve(img, base, site, reg, back)
            v = f"0x{val:04X}" if isinstance(val, int) else val
            print(f"   {kind:3s} @0x{site:08X}  {argv[3]}={v:>10s}   ({how})")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
