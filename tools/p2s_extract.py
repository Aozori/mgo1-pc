"""Extract entries from a PCSX2 savestate (.p2s).

A .p2s is a ZIP archive whose entries use compression method 93 (Zstandard),
which Python's zipfile module cannot decompress, so this reads each entry's
raw data and decompresses it with the standard library (Python 3.14+).

Usage:
    python tools/p2s_extract.py <state.p2s> <out_dir> [entry ...]
    (default entries: eeMemory.bin iopMemory.bin Scratchpad.bin)
"""
import os
import struct
import sys
import zipfile
from compression import zstd

DEFAULT = ["eeMemory.bin", "iopMemory.bin", "Scratchpad.bin"]


def read_entry(path, info):
    with open(path, "rb") as f:
        f.seek(info.header_offset)
        hdr = f.read(30)
        if hdr[:4] != b"PK\x03\x04":
            raise ValueError(f"bad local header for {info.filename}")
        name_len, extra_len = struct.unpack_from("<HH", hdr, 26)
        f.seek(info.header_offset + 30 + name_len + extra_len)
        raw = f.read(info.compress_size)
    if info.compress_type == 0:
        data = raw
    elif info.compress_type == 93:
        data = zstd.decompress(raw)
    else:
        raise ValueError(f"{info.filename}: unsupported method {info.compress_type}")
    if len(data) != info.file_size:
        raise ValueError(f"{info.filename}: size {len(data)} != {info.file_size}")
    return data


def main(argv):
    if len(argv) < 3:
        print(__doc__)
        return 1
    src, out_dir = argv[1], argv[2]
    wanted = argv[3:] or DEFAULT
    os.makedirs(out_dir, exist_ok=True)
    z = zipfile.ZipFile(src)
    for info in z.infolist():
        if info.filename in wanted:
            data = read_entry(src, info)
            out = os.path.join(out_dir, info.filename)
            with open(out, "wb") as f:
                f.write(data)
            print(f"  {info.filename}: {len(data):,} bytes -> {out}")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
