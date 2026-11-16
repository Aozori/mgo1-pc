"""Summarise a PS2 (MIPS32 little-endian) ELF: entry, segments, sections, symbols.

Usage: python tools/elfinfo.py <file.elf>
"""
import struct
import sys


def main(path):
    d = open(path, "rb").read()
    if d[:4] != b"\x7fELF":
        print("not an ELF")
        return 1
    (e_type, e_machine, _ver, entry, phoff, shoff, flags, _ehsize,
     phentsize, phnum, shentsize, shnum, shstrndx) = struct.unpack_from("<HHIIIIIHHHHHH", d, 16)
    print(f"{path}\n  type={e_type} machine={e_machine} entry=0x{entry:08X} flags=0x{flags:08X}")

    print(f"  program headers ({phnum}):")
    for i in range(phnum):
        p_type, off, vaddr, _paddr, filesz, memsz, pflags, align = struct.unpack_from(
            "<8I", d, phoff + i * phentsize)
        print(f"    type={p_type:#x} off=0x{off:06X} vaddr=0x{vaddr:08X} "
              f"filesz=0x{filesz:06X} memsz=0x{memsz:06X} flags={pflags:#x}")

    if not shnum:
        print("  no section headers (stripped)")
        return 0
    secs = [struct.unpack_from("<10I", d, shoff + i * shentsize) for i in range(shnum)]
    strtab_off = secs[shstrndx][4]

    def name_at(base, idx):
        end = d.index(b"\0", base + idx)
        return d[base + idx:end].decode("ascii", "replace")

    print(f"  sections ({shnum}):")
    symtab = None
    for s in secs:
        nm = name_at(strtab_off, s[0])
        print(f"    {nm:<20} type={s[1]:<3} addr=0x{s[3]:08X} size=0x{s[5]:06X}")
        if s[1] == 2:  # SHT_SYMTAB
            symtab = s
    if symtab:
        sym_off, sym_size, link, entsize = symtab[4], symtab[5], symtab[6], symtab[9] or 16
        str_off = secs[link][4]
        syms = []
        for i in range(sym_size // entsize):
            st_name, value, size, info, _o, _shndx = struct.unpack_from("<IIIBBH", d, sym_off + i * entsize)
            if st_name and (info & 0xF) == 2:  # STT_FUNC
                syms.append((value, name_at(str_off, st_name)))
        print(f"  function symbols: {len(syms)}")
        for v, n in sorted(syms)[:25]:
            print(f"    0x{v:08X} {n}")
    else:
        print("  no .symtab")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1]) if len(sys.argv) > 1 else print(__doc__))
