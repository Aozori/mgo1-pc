"""Unpack MGS3 Subsistence PS2 executables (SLUS_212.43, MGS/NET/MGS3_N.ELF).

Packed layout (one PT_LOAD at 0x00800000):
    0x00800000  u32 LE  uncompressed size
    0x00800004  zlib stream
    after it    u32 dest_addr, u32 real_entry   (read by the stub via lui/lw)
    ELF entry   unpacker stub: inflate -> dest_addr, then
                checksum = sum of u32 words in [csum_start, csum_end)
                *(u32*)(dest_addr + 4) ^= checksum
                jump to real_entry

Every address is read from the stub's own instructions, and the instruction
patterns are checked first, so a different build fails loudly instead of
unpacking wrongly.

Usage:
    python tools/unpack_elf.py <packed.elf> <out.bin> [--elf <out.elf>]

--elf also writes a minimal ELF with the right load address and entry point,
ready to import into Ghidra or another disassembler.
"""
import struct
import sys
import zlib

R_T5, R_T6, R_T7, R_S1 = 13, 14, 15, 17


def s16(x):
    return x - 0x10000 if x & 0x8000 else x


class Image:
    def __init__(self, data):
        self.d = data
        (self.entry,) = struct.unpack_from("<I", data, 0x18)
        phoff = struct.unpack_from("<I", data, 0x1C)[0]
        _t, self.off, self.vaddr, _p, self.filesz = struct.unpack_from("<5I", data, phoff)

    def word(self, va):
        o = va - self.vaddr + self.off
        if not (self.off <= o < self.off + self.filesz):
            raise ValueError(f"address 0x{va:08X} outside the loaded segment")
        return struct.unpack_from("<I", self.d, o)[0]

    def lui(self, va, rt):
        w = self.word(va)
        if w >> 26 != 0x0F or (w >> 16) & 31 != rt:
            raise ValueError(f"expected lui r{rt} at 0x{va:08X}, got 0x{w:08X}")
        return (w & 0xFFFF) << 16

    def imm(self, va, op, rt, rs):
        w = self.word(va)
        if w >> 26 != op or (w >> 16) & 31 != rt or (w >> 21) & 31 != rs:
            raise ValueError(f"unexpected instruction 0x{w:08X} at 0x{va:08X}")
        return s16(w & 0xFFFF)


def parse_stub(img):
    e = img.entry
    LW, ADDIU = 0x23, 0x09
    dest_ptr = img.lui(e + 0x1C, R_T6) + img.imm(e + 0x38, LW, R_S1, R_T6)
    csum_start = img.lui(e + 0x90, R_T7) + img.imm(e + 0x98, ADDIU, R_T5, R_T7)
    csum_end = img.lui(e + 0x94, R_T6) + img.imm(e + 0x9C, ADDIU, R_T6, R_T6)
    entry_ptr = img.lui(e + 0xD0, R_T6) + img.imm(e + 0xDC, LW, R_T7, R_T6)
    return {
        "dest": img.word(dest_ptr),
        "real_entry": img.word(entry_ptr),
        "csum_start": csum_start,
        "csum_end": csum_end,
    }


def write_elf(path, payload, load, entry):
    """Minimal MIPS LE ELF: one RWX PT_LOAD of the payload. No sections."""
    ehsize, phsize, data_off = 52, 32, 0x1000
    eh = b"\x7fELF" + bytes([1, 1, 1, 0]) + bytes(8)
    eh += struct.pack("<HHIIIIIHHHHHH", 2, 8, 1, entry, ehsize, 0,
                      0x20920001, ehsize, phsize, 1, 40, 0, 0)
    ph = struct.pack("<8I", 1, data_off, load, load, len(payload), len(payload), 7, 0x10)
    with open(path, "wb") as f:
        f.write(eh + ph)
        f.write(bytes(data_off - ehsize - phsize))
        f.write(payload)


def main(argv):
    if len(argv) not in (3, 5) or (len(argv) == 5 and argv[3] != "--elf"):
        print(__doc__)
        return 1
    src, dst = argv[1], argv[2]
    img = Image(open(src, "rb").read())
    stub = parse_stub(img)

    size = img.word(img.vaddr)
    z = zlib.decompressobj()
    out = bytearray(z.decompress(img.d[img.off + 4: img.off + img.filesz]))
    if len(out) != size:
        print(f"size mismatch: header {size:,}, got {len(out):,}")
        return 2

    csum = 0
    for va in range(stub["csum_start"], stub["csum_end"], 4):
        csum = (csum + img.word(va)) & 0xFFFFFFFF
    w1 = struct.unpack_from("<I", out, 4)[0]
    struct.pack_into("<I", out, 4, w1 ^ csum)

    dest, entry = stub["dest"], stub["real_entry"]
    print(f"{src}")
    print(f"  unpacked {len(out):,} bytes -> load 0x{dest:08X}..0x{dest + len(out):08X}")
    print(f"  real entry 0x{entry:08X} (image offset 0x{entry - dest:06X})")
    print(f"  stub checksum over 0x{stub['csum_start']:08X}..0x{stub['csum_end']:08X} "
          f"= 0x{csum:08X}; word[1] 0x{w1:08X} -> 0x{w1 ^ csum:08X}")
    if not (dest <= entry < dest + len(out)):
        print("  WARNING: real entry is outside the unpacked image")

    open(dst, "wb").write(out)
    if len(argv) == 5:
        write_elf(argv[4], bytes(out), dest, entry)
        print(f"  wrote ELF {argv[4]}")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
