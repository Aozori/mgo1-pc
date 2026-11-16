"""Tiny MIPS (R5900 integer subset) disassembler for quick looks at stubs.

Not a replacement for Ghidra: covers the common integer/branch/load/store ops,
prints `.word` for anything else.

Usage: python tools/mipsdis.py <file> <file_offset_hex> <vaddr_hex> <count>
"""
import struct
import sys

R = ["zero", "at", "v0", "v1", "a0", "a1", "a2", "a3",
     "t0", "t1", "t2", "t3", "t4", "t5", "t6", "t7",
     "s0", "s1", "s2", "s3", "s4", "s5", "s6", "s7",
     "t8", "t9", "k0", "k1", "gp", "sp", "fp", "ra"]

SPECIAL = {0x20: "add", 0x21: "addu", 0x22: "sub", 0x23: "subu", 0x24: "and",
           0x25: "or", 0x26: "xor", 0x27: "nor", 0x2A: "slt", 0x2B: "sltu",
           0x2D: "daddu", 0x2F: "dsubu", 0x04: "sllv", 0x06: "srlv", 0x07: "srav",
           0x14: "dsllv", 0x16: "dsrlv", 0x0A: "movz", 0x0B: "movn"}
SHIFTS = {0x00: "sll", 0x02: "srl", 0x03: "sra", 0x38: "dsll", 0x3A: "dsrl",
          0x3B: "dsra", 0x3C: "dsll32", 0x3E: "dsrl32", 0x3F: "dsra32"}
IMM_ARITH = {0x08: "addi", 0x09: "addiu", 0x0A: "slti", 0x0B: "sltiu",
             0x0C: "andi", 0x0D: "ori", 0x0E: "xori", 0x18: "daddi", 0x19: "daddiu"}
MEM = {0x20: "lb", 0x21: "lh", 0x23: "lw", 0x24: "lbu", 0x25: "lhu", 0x27: "lwu",
       0x37: "ld", 0x1E: "lq", 0x28: "sb", 0x29: "sh", 0x2B: "sw", 0x3F: "sd",
       0x1F: "sq", 0x22: "lwl", 0x26: "lwr", 0x2A: "swl", 0x2E: "swr",
       0x2F: "cache", 0x31: "lwc1", 0x39: "swc1"}
BRANCH = {0x04: "beq", 0x05: "bne", 0x14: "beql", 0x15: "bnel"}
BRANCHZ = {0x06: "blez", 0x07: "bgtz", 0x16: "blezl", 0x17: "bgtzl"}
REGIMM = {0x00: "bltz", 0x01: "bgez", 0x02: "bltzl", 0x03: "bgezl",
          0x10: "bltzal", 0x11: "bgezal"}


def s16(x):
    return x - 0x10000 if x & 0x8000 else x


def dis(w, pc):
    op, rs, rt = w >> 26, (w >> 21) & 31, (w >> 16) & 31
    rd, sa, fn, imm = (w >> 11) & 31, (w >> 6) & 31, w & 63, w & 0xFFFF
    if w == 0:
        return "nop", None
    if op == 0:
        if fn in SHIFTS:
            return f"{SHIFTS[fn]} {R[rd]}, {R[rt]}, {sa}", None
        if fn == 0x08:
            return f"jr {R[rs]}", ("jr", R[rs])
        if fn == 0x09:
            return f"jalr {R[rd]}, {R[rs]}", ("jalr", R[rs])
        if fn == 0x0C:
            return "syscall", ("syscall", None)
        if fn == 0x0F:
            return "sync", None
        if fn in (0x10, 0x12):
            return f"{'mfhi' if fn == 0x10 else 'mflo'} {R[rd]}", None
        if fn in (0x18, 0x19, 0x1A, 0x1B):
            return f"{['mult','multu','div','divu'][fn-0x18]} {R[rs]}, {R[rt]}", None
        if fn in SPECIAL:
            return f"{SPECIAL[fn]} {R[rd]}, {R[rs]}, {R[rt]}", None
    elif op == 1 and rt in REGIMM:
        t = pc + 4 + (s16(imm) << 2)
        return f"{REGIMM[rt]} {R[rs]}, 0x{t:08X}", ("b", t)
    elif op in (2, 3):
        t = ((pc + 4) & 0xF0000000) | ((w & 0x3FFFFFF) << 2)
        return f"{'j' if op == 2 else 'jal'} 0x{t:08X}", ("j" if op == 2 else "jal", t)
    elif op in BRANCH:
        t = pc + 4 + (s16(imm) << 2)
        return f"{BRANCH[op]} {R[rs]}, {R[rt]}, 0x{t:08X}", ("b", t)
    elif op in BRANCHZ:
        t = pc + 4 + (s16(imm) << 2)
        return f"{BRANCHZ[op]} {R[rs]}, 0x{t:08X}", ("b", t)
    elif op == 0x0F:
        return f"lui {R[rt]}, 0x{imm:04X}", None
    elif op in IMM_ARITH:
        v = imm if op in (0x0C, 0x0D, 0x0E) else s16(imm)
        return f"{IMM_ARITH[op]} {R[rt]}, {R[rs]}, {v:#x}", None
    elif op in MEM:
        return f"{MEM[op]} {R[rt]}, {s16(imm):#x}({R[rs]})", None
    elif op == 0x10:
        if rs == 0:
            return f"mfc0 {R[rt]}, ${rd}", None
        if rs == 4:
            return f"mtc0 {R[rt]}, ${rd}", None
        if w & 0x3F == 0x18:
            return "eret", None
        if w & 0x3F in (0x38, 0x39):
            return ("ei" if w & 0x3F == 0x38 else "di"), None
    return f".word 0x{w:08X}", None


def main(path, foff, vaddr, count):
    d = open(path, "rb").read()
    for i in range(count):
        o = foff + i * 4
        if o + 4 > len(d):
            break
        w = struct.unpack_from("<I", d, o)[0]
        txt, _ = dis(w, vaddr + i * 4)
        print(f"{vaddr + i * 4:08X}:  {w:08X}  {txt}")


if __name__ == "__main__":
    if len(sys.argv) != 5:
        print(__doc__)
        sys.exit(1)
    main(sys.argv[1], int(sys.argv[2], 16), int(sys.argv[3], 16), int(sys.argv[4]))
