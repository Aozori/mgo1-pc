"""Minimal read-only ISO9660 reader for PS2 disc images.

Usage:
    python tools/iso9660.py ls      <image.iso>
    python tools/iso9660.py extract <image.iso> <path-on-disc> <out-file>
    python tools/iso9660.py cnf     <image.iso>      # print SYSTEM.CNF

Only reads the image; never modifies it.
"""
import struct
import sys

SECTOR = 2048


class Iso:
    def __init__(self, path):
        self.f = open(path, "rb")
        pvd = self.read(16, 1)
        if pvd[1:6] != b"CD001":
            raise ValueError("not an ISO9660 image (no CD001 at sector 16)")
        self.volume_id = pvd[40:72].decode("ascii", "replace").strip()
        self.root = self._parse_record(pvd[156:156 + 34])

    def read(self, lba, count):
        self.f.seek(lba * SECTOR)
        return self.f.read(count * SECTOR)

    @staticmethod
    def _parse_record(rec):
        lba = struct.unpack_from("<I", rec, 2)[0]
        size = struct.unpack_from("<I", rec, 10)[0]
        flags = rec[25]
        name_len = rec[32]
        name = rec[33:33 + name_len].decode("ascii", "replace")
        return {"lba": lba, "size": size, "dir": bool(flags & 2), "name": name}

    def listdir(self, entry):
        data = self.read(entry["lba"], (entry["size"] + SECTOR - 1) // SECTOR)
        off = 0
        out = []
        while off < len(data):
            length = data[off]
            if length == 0:
                off = (off // SECTOR + 1) * SECTOR  # records don't cross sectors
                continue
            rec = self._parse_record(data[off:off + length])
            off += length
            if rec["name"] in ("\x00", "\x01"):
                continue
            rec["name"] = rec["name"].split(";")[0]
            out.append(rec)
        return out

    def walk(self, entry=None, prefix=""):
        entry = entry or self.root
        for e in self.listdir(entry):
            path = f"{prefix}/{e['name']}"
            yield path, e
            if e["dir"]:
                yield from self.walk(e, path)

    def find(self, path):
        want = path.strip("/").upper()
        for p, e in self.walk():
            if p.strip("/").upper() == want:
                return e
        raise FileNotFoundError(path)

    def read_file(self, e):
        return self.read(e["lba"], (e["size"] + SECTOR - 1) // SECTOR)[: e["size"]]


def main(argv):
    if len(argv) < 3:
        print(__doc__)
        return 1
    cmd, iso = argv[1], Iso(argv[2])
    if cmd == "ls":
        print(f"Volume: {iso.volume_id}")
        for p, e in iso.walk():
            kind = "<DIR>" if e["dir"] else f"{e['size']:>12,}"
            print(f"{kind:>14}  lba={e['lba']:<8} {p}")
    elif cmd == "cnf":
        print(iso.read_file(iso.find("SYSTEM.CNF")).decode("ascii", "replace"))
    elif cmd == "extract":
        e = iso.find(argv[3])
        with open(argv[4], "wb") as out:
            out.write(iso.read_file(e))
        print(f"wrote {e['size']:,} bytes to {argv[4]}")
    else:
        print(__doc__)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
