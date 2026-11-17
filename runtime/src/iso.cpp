#include "iso.h"

#include <cctype>
#include <cstring>

namespace {
constexpr uint32_t SECTOR = 2048;

std::string upper_no_version(std::string s) {
    size_t semi = s.find(';');
    if (semi != std::string::npos) s.resize(semi);
    for (char& c : s) c = (char)std::toupper((unsigned char)c);
    return s;
}

IsoEntry parse_record(const uint8_t* r) {
    IsoEntry e;
    std::memcpy(&e.lba, r + 2, 4);
    std::memcpy(&e.size, r + 10, 4);
    e.dir = (r[25] & 2) != 0;
    return e;
}
}  // namespace

bool Iso::read_sectors(uint32_t lba, uint32_t count, std::vector<uint8_t>& out) {
    out.resize((size_t)count * SECTOR);
    if (_fseeki64(f, (int64_t)lba * SECTOR, SEEK_SET) != 0) return false;
    return std::fread(out.data(), 1, out.size(), f) == out.size();
}

bool Iso::open(const std::string& path) {
    f = std::fopen(path.c_str(), "rb");
    if (!f) return false;
    std::vector<uint8_t> pvd;
    if (!read_sectors(16, 1, pvd) || std::memcmp(&pvd[1], "CD001", 5) != 0) {
        std::fclose(f);
        f = nullptr;
        return false;
    }
    root = parse_record(&pvd[156]);
    return true;
}

bool Iso::lookup(const IsoEntry& dir, const std::string& name, IsoEntry& out) {
    std::vector<uint8_t> d;
    if (!read_sectors(dir.lba, (dir.size + SECTOR - 1) / SECTOR, d)) return false;
    size_t off = 0;
    while (off < d.size()) {
        uint8_t len = d[off];
        if (len == 0) { off = (off / SECTOR + 1) * SECTOR; continue; }   // records don't cross sectors
        uint8_t nlen = d[off + 32];
        std::string n((const char*)&d[off + 33], nlen);
        if (nlen > 1 && upper_no_version(n) == name) { out = parse_record(&d[off]); return true; }
        off += len;
    }
    return false;
}

bool Iso::find(const std::string& path, IsoEntry& out) {
    if (!f) return false;
    IsoEntry cur = root;
    std::string part;
    auto step = [&]() -> bool {
        if (part.empty()) return true;
        IsoEntry next;
        if (!cur.dir || !lookup(cur, upper_no_version(part), next)) return false;
        cur = next;
        part.clear();
        return true;
    };
    for (char c : path) {
        if (c == '\\' || c == '/') { if (!step()) return false; }
        else part += c;
    }
    if (!step()) return false;
    out = cur;
    return !cur.dir;
}

size_t Iso::read(const IsoEntry& e, uint64_t off, void* dst, size_t n) {
    if (!f || off >= e.size) return 0;
    if (off + n > e.size) n = (size_t)(e.size - off);
    if (_fseeki64(f, (int64_t)e.lba * SECTOR + (int64_t)off, SEEK_SET) != 0) return 0;
    return std::fread(dst, 1, n, f);
}
