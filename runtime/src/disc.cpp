#include "disc.h"

#include "iso.h"

#define NOMINMAX
#include <windows.h>
#include <bcrypt.h>

#include <algorithm>
#include <cstring>

namespace {

struct ManifestFile { const char* path; uint64_t size; const char* sha1; };
const ManifestFile MANIFEST[] = {
#define DISC_FILE(p, s, h) {p, s, h},
#define DISC_EXE(s, h)
#include "disc_manifest.inc"
#undef DISC_FILE
#undef DISC_EXE
};
struct ManifestExe { uint32_t size; const char* sha1; };
const ManifestExe EXE = {
#define DISC_FILE(p, s, h)
#define DISC_EXE(s, h) s, h
#include "disc_manifest.inc"
#undef DISC_FILE
#undef DISC_EXE
};

struct Sha1 {
    BCRYPT_ALG_HANDLE alg = nullptr;
    BCRYPT_HASH_HANDLE h = nullptr;
    Sha1() {
        if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA1_ALGORITHM, nullptr, 0) == 0) BCryptCreateHash(alg, &h, nullptr, 0, nullptr, 0, 0);
    }
    ~Sha1() {
        if (h) BCryptDestroyHash(h);
        if (alg) BCryptCloseAlgorithmProvider(alg, 0);
    }
    void update(const void* p, size_t n) { if (h) BCryptHashData(h, (PUCHAR)p, (ULONG)n, 0); }
    std::string hex() {
        uint8_t d[20] = {};
        if (h) BCryptFinishHash(h, d, 20, 0);
        static const char* x = "0123456789abcdef";
        std::string s;
        for (uint8_t b : d) { s += x[b >> 4]; s += x[b & 15]; }
        return s;
    }
};

// ---- inflate (RFC 1951), enough for one zlib stream held in memory ----
struct Inflate {
    const uint8_t* in; size_t n, pos = 0;
    uint32_t bitbuf = 0; int bitcnt = 0;
    std::vector<uint8_t>& out;
    bool bad = false;
    Inflate(const uint8_t* p, size_t len, std::vector<uint8_t>& o) : in(p), n(len), out(o) {}
    int bits(int need) {
        while (bitcnt < need) {
            if (pos >= n) { bad = true; return 0; }
            bitbuf |= (uint32_t)in[pos++] << bitcnt;
            bitcnt += 8;
        }
        int v = (int)(bitbuf & ((1u << need) - 1));
        bitbuf >>= need; bitcnt -= need;
        return v;
    }
    struct Huff { int16_t count[16] = {}; std::vector<int16_t> symbol; };
    static bool build(Huff& h, const uint8_t* len, int n) {
        std::fill(std::begin(h.count), std::end(h.count), 0);
        for (int s = 0; s < n; s++) h.count[len[s]]++;
        h.symbol.assign(n, 0);
        int16_t offs[16] = {};   // (as zlib's puff: symbols ordered by code length, then value)
        for (int l = 1; l < 15; l++) offs[l + 1] = offs[l] + h.count[l];
        for (int s = 0; s < n; s++) if (len[s]) h.symbol[offs[len[s]]++] = (int16_t)s;
        return true;
    }
    int decode(const Huff& h) {
        int code = 0, first = 0, index = 0;
        for (int l = 1; l < 16; l++) {
            code |= bits(1);
            if (bad) return -1;
            int c = h.count[l];
            if (code - c < first) return h.symbol[index + (code - first)];
            index += c; first += c; first <<= 1; code <<= 1;
        }
        bad = true;
        return -1;
    }
    bool codes(const Huff& lit, const Huff& dist) {
        static const int16_t lbase[29] = {3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
        static const int16_t lext[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
        static const int16_t dbase[30] = {1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
        static const int16_t dext[30] = {0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};
        for (;;) {
            int s = decode(lit);
            if (s < 0 || bad) return false;
            if (s < 256) { out.push_back((uint8_t)s); continue; }
            if (s == 256) return true;
            s -= 257;
            if (s >= 29) return false;
            int len = lbase[s] + bits(lext[s]);
            int d = decode(dist);
            if (d < 0 || d >= 30) return false;
            size_t back = (size_t)(dbase[d] + bits(dext[d]));
            if (bad || back > out.size()) return false;
            size_t from = out.size() - back;
            for (int k = 0; k < len; k++) out.push_back(out[from + k]);
        }
    }
    bool run() {
        int last;
        do {
            last = bits(1);
            int type = bits(2);
            if (bad) return false;
            if (type == 0) {   // stored
                bitbuf = 0; bitcnt = 0;
                if (pos + 4 > n) return false;
                uint32_t len = in[pos] | in[pos + 1] << 8;
                pos += 4;
                if (pos + len > n) return false;
                out.insert(out.end(), in + pos, in + pos + len);
                pos += len;
            } else if (type == 1) {   // fixed codes
                uint8_t l[288];
                for (int s = 0; s < 144; s++) l[s] = 8;
                for (int s = 144; s < 256; s++) l[s] = 9;
                for (int s = 256; s < 280; s++) l[s] = 7;
                for (int s = 280; s < 288; s++) l[s] = 8;
                Huff lit, dist;
                build(lit, l, 288);
                uint8_t dl[30];
                std::fill(dl, dl + 30, 5);
                build(dist, dl, 30);
                if (!codes(lit, dist)) return false;
            } else if (type == 2) {   // dynamic codes
                int nlen = bits(5) + 257, ndist = bits(5) + 1, ncode = bits(4) + 4;
                if (bad || nlen > 286 || ndist > 30) return false;
                static const uint8_t order[19] = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};
                uint8_t l[320] = {};
                for (int k = 0; k < ncode; k++) l[order[k]] = (uint8_t)bits(3);
                Huff lencode;
                build(lencode, l, 19);
                std::memset(l, 0, sizeof l);
                for (int k = 0; k < nlen + ndist;) {
                    int s = decode(lencode);
                    if (s < 0 || bad) return false;
                    if (s < 16) { l[k++] = (uint8_t)s; continue; }
                    int rep, v = 0;
                    if (s == 16) { if (k == 0) return false; v = l[k - 1]; rep = 3 + bits(2); }
                    else if (s == 17) rep = 3 + bits(3);
                    else rep = 11 + bits(7);
                    if (k + rep > nlen + ndist) return false;
                    while (rep--) l[k++] = (uint8_t)v;
                }
                Huff lit, dist;
                build(lit, l, nlen);
                build(dist, l + nlen, ndist);
                if (!codes(lit, dist)) return false;
            } else {
                return false;
            }
        } while (!last);
        return !bad;
    }
};

uint32_t le32(const uint8_t* p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }

}  // namespace

std::string sha1_hex(const void* data, size_t n) {
    Sha1 h;
    h.update(data, n);
    return h.hex();
}

bool disc_identify(Iso& iso, std::string& err) {
    IsoEntry e;
    if (!iso.find("SYSTEM.CNF", e)) { err = "not a PlayStation 2 disc image (no SYSTEM.CNF)"; return false; }
    std::string cnf(std::min<uint32_t>(e.size, 4096), '\0');
    cnf.resize(iso.read(e, 0, cnf.data(), cnf.size()));
    if (cnf.find("SLUS_212.43") == std::string::npos) {
        err = "this isn't Metal Gear Solid 3: Subsistence disc 2 (USA, SLUS-21243)";
        return false;
    }
    if (!iso.find("MGS/NET/MGS3_N.ELF", e)) { err = "MGS/NET/MGS3_N.ELF is missing from the disc image"; return false; }
    return true;
}

bool disc_verify(Iso& iso, std::vector<DiscCheck>& out, const DiscProgress& progress) {
    uint64_t total = 0, done = 0;
    for (const ManifestFile& m : MANIFEST) total += m.size;
    out.clear();
    bool all = true;
    std::vector<uint8_t> buf(4u << 20);
    for (const ManifestFile& m : MANIFEST) {
        DiscCheck c;
        c.path = m.path;
        IsoEntry e;
        c.found = iso.find(m.path, e);
        c.size_ok = c.found && e.size == m.size;
        if (c.size_ok) {
            Sha1 h;
            for (uint64_t off = 0; off < e.size;) {
                size_t n = iso.read(e, off, buf.data(), (size_t)std::min<uint64_t>(buf.size(), e.size - off));
                if (!n) break;
                h.update(buf.data(), n);
                off += n; done += n;
                if (progress) progress(done, total);
            }
            c.hash_ok = h.hex() == m.sha1;
        } else {
            done += m.size;
            if (progress) progress(done, total);
        }
        all = all && c.hash_ok;
        out.push_back(c);
    }
    return all;
}

bool disc_build_exe(Iso& iso, std::vector<uint8_t>& image, std::string& err) {
    IsoEntry e;
    if (!iso.find("MGS/NET/MGS3_N.ELF", e)) { err = "MGS/NET/MGS3_N.ELF is missing"; return false; }
    std::vector<uint8_t> elf(e.size);
    if (iso.read(e, 0, elf.data(), elf.size()) != elf.size() || elf.size() < 0x100 || std::memcmp(elf.data(), "\x7F" "ELF", 4) != 0) {
        err = "MGS3_N.ELF couldn't be read";
        return false;
    }
    // One PT_LOAD: [u32 size][zlib stream] ... and the loader stub at the entry point,
    // whose instructions hold the addresses (as tools/unpack_elf.py reads them).
    uint32_t entry = le32(&elf[0x18]), phoff = le32(&elf[0x1C]);
    if (phoff + 32 > elf.size()) { err = "MGS3_N.ELF: bad program header"; return false; }
    uint32_t off = le32(&elf[phoff + 4]), vaddr = le32(&elf[phoff + 8]), filesz = le32(&elf[phoff + 16]);
    if ((uint64_t)off + filesz > elf.size() || filesz < 8) { err = "MGS3_N.ELF: bad segment"; return false; }
    auto word = [&](uint32_t va, bool& ok) -> uint32_t {
        if (va < vaddr || va + 4 > vaddr + filesz) { ok = false; return 0; }
        return le32(&elf[off + (va - vaddr)]);
    };
    bool ok = true;
    auto lui = [&](uint32_t va, uint32_t rt) { uint32_t w = word(va, ok); if (w >> 26 != 0x0F || ((w >> 16) & 31) != rt) ok = false; return (w & 0xFFFF) << 16; };
    auto imm = [&](uint32_t va, uint32_t op, uint32_t rt, uint32_t rs) {
        uint32_t w = word(va, ok);
        if (w >> 26 != op || ((w >> 16) & 31) != rt || ((w >> 21) & 31) != rs) ok = false;
        return (uint32_t)(int32_t)(int16_t)(w & 0xFFFF);
    };
    const uint32_t T5 = 13, T6 = 14, T7 = 15, ADDIU = 0x09;
    uint32_t csum_start = lui(entry + 0x90, T7) + imm(entry + 0x98, ADDIU, T5, T7);
    uint32_t csum_end = lui(entry + 0x94, T6) + imm(entry + 0x9C, ADDIU, T6, T6);
    if (!ok) { err = "MGS3_N.ELF: unexpected loader (a different build of the game?)"; return false; }
    uint32_t size = word(vaddr, ok);
    image.clear();
    image.reserve(size);
    Inflate inf(&elf[off + 4 + 2], filesz - 4 - 2, image);   // (after the 2-byte zlib header)
    if (!inf.run() || image.size() != size) { err = "MGS3_N.ELF: the packed executable didn't unpack"; return false; }
    uint32_t csum = 0;
    for (uint32_t va = csum_start; va < csum_end; va += 4) csum += word(va, ok);
    if (!ok || image.size() < 8) { err = "MGS3_N.ELF: checksum range outside the file"; return false; }
    uint32_t w1 = le32(&image[4]) ^ csum;
    std::memcpy(&image[4], &w1, 4);
    if (image.size() != EXE.size || sha1_hex(image.data(), image.size()) != EXE.sha1) {
        err = "the unpacked executable doesn't match the expected one (damaged or different disc image)";
        return false;
    }
    return true;
}
