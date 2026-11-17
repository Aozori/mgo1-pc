// Read-only ISO 9660 access to the user's disc image (same logic as tools/iso9660.py).
#pragma once
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

struct IsoEntry {
    uint32_t lba = 0, size = 0;
    bool dir = false;
};

struct Iso {
    FILE* f = nullptr;
    IsoEntry root;

    ~Iso() { if (f) std::fclose(f); }
    bool open(const std::string& path);           // false if not an ISO 9660 image
    bool is_open() const { return f != nullptr; }

    // Look up a disc path such as "MGS\NET\STAGE_N.DAT" or "\MODULES\DEV9.IRX;1".
    // Separators \ or /, case-insensitive, ";1" version suffix ignored.
    bool find(const std::string& path, IsoEntry& out);

    // Read `n` bytes at byte offset `off` of a file (clamped to the file size).
    size_t read(const IsoEntry& e, uint64_t off, void* dst, size_t n);

    // Read whole 2048-byte sectors by absolute LSN (what drivers that address the
    // disc directly, such as the game's streaming module, use).
    bool read_lsn(uint32_t lsn, uint32_t count, std::vector<uint8_t>& out) { return read_sectors(lsn, count, out); }

  private:
    bool read_sectors(uint32_t lba, uint32_t count, std::vector<uint8_t>& out);
    bool lookup(const IsoEntry& dir, const std::string& name, IsoEntry& out);
};
