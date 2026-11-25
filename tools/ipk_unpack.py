"""Unpack a Konami .IPK IOP module package (MODNCD.IPK, MODULE.IPK; read-only on the input).

Format (from PLD.IRX, which reads the package out of EE memory with sceSifGetOtherData):
    repeated: 16-byte header {u32 size, u32 str_offset, u32 str_len, u32 0}, then `size` bytes:
              the module (an IRX ELF), with its name and arguments (NUL-separated) at
              str_offset inside it; a header with size 0 ends the package.
    Each module's header and body are XOR-ed word by word with a running key that
    starts at 0x7E8A6B4C for every module: w ^= key; key += 0xA84E6B2E.
PLD loads each module with LoadModuleBuffer and starts it with that name and arguments.

Usage:
    python tools/ipk_unpack.py <package.ipk> [--out DIR]
Writes DIR/NN_<name> (keep under disc/: game code, git-ignored).
"""
import os
import struct
import sys


def unpack(d):
    pos = 0
    mods = []
    while pos + 16 <= len(d):
        key = 0x7E8A6B4C

        def dec(n):
            nonlocal pos, key
            out = bytearray()
            for i in range(0, n, 4):
                w = struct.unpack_from("<I", d, pos + i)[0] ^ key
                key = (key + 0xA84E6B2E) & 0xFFFFFFFF
                out += struct.pack("<I", w)
            pos += n
            return bytes(out)

        size, soff, slen, _ = struct.unpack("<4I", dec(16))
        if size == 0 or size > len(d) - pos:
            break
        body = dec(size)
        strs = body[soff:soff + slen].split(b"\0")
        mods.append((strs[0].decode("latin1"), [s.decode("latin1") for s in strs[1:] if s], body))
    return mods


def main(argv):
    if len(argv) < 2:
        print(__doc__)
        return 1
    mods = unpack(open(argv[1], "rb").read())
    out = argv[argv.index("--out") + 1] if "--out" in argv else None
    if out:
        os.makedirs(out, exist_ok=True)
    for i, (name, args, body) in enumerate(mods):
        base = name.replace("\\", "/").split("/")[-1] or "module"
        print(f"{i:2d}  {base:20s} {len(body):>8,} bytes  magic {body[:4]!r}  args {args}")
        if out:
            open(os.path.join(out, f"{i:02d}_{base}"), "wb").write(body)
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
