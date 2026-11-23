#include "mc.h"
#include "emu.h"

#include <cstdio>
#include <cstring>
#include <ctime>

namespace {
// PS2 memory card ECC (Hamming code per 128-byte chunk, 3 bytes each), as used
// by the PS2 and by PCSX2/mymc for .ps2 images.
uint8_t parity_tab[256], colmask_tab[256];
void ecc_tables() {
    static bool done = false;
    if (done) return;
    done = true;
    for (int b = 0; b < 256; b++) { int p = 0; for (int k = 0; k < 8; k++) p ^= (b >> k) & 1; parity_tab[b] = (uint8_t)p; }
    const uint8_t cpm[7] = {0x55, 0x33, 0x0F, 0x00, 0xAA, 0xCC, 0xF0};
    for (int b = 0; b < 256; b++) {
        uint8_t m = 0;
        for (int k = 0; k < 7; k++) m |= (uint8_t)(parity_tab[b & cpm[k]] << k);
        colmask_tab[b] = m;
    }
}
void ecc128(const uint8_t* d, uint8_t out[3]) {
    uint8_t col = 0x77, lp0 = 0x7F, lp1 = 0x7F;
    for (int i = 0; i < 128; i++) {
        col ^= colmask_tab[d[i]];
        if (parity_tab[d[i]]) { lp0 ^= (uint8_t)~i; lp1 ^= (uint8_t)i; }
    }
    out[0] = col; out[1] = lp0 & 0x7F; out[2] = lp1;
}
void put16(uint8_t* p, uint16_t v) { std::memcpy(p, &v, 2); }
void put32(uint8_t* p, uint32_t v) { std::memcpy(p, &v, 4); }

// Directory entry time: {0, sec, min, hour, day, month, year16}.
void put_tod(uint8_t* p) {
    std::time_t t = host_time() + 9 * 3600;   // the PS2 keeps Japan time
    std::tm tm = *std::gmtime(&t);
    p[0] = 0; p[1] = (uint8_t)tm.tm_sec; p[2] = (uint8_t)tm.tm_min; p[3] = (uint8_t)tm.tm_hour;
    p[4] = (uint8_t)tm.tm_mday; p[5] = (uint8_t)(tm.tm_mon + 1); put16(p + 6, (uint16_t)(tm.tm_year + 1900));
}
}  // namespace

void MemCard::read_page(uint32_t page, uint8_t* dst) const {
    std::memcpy(dst, &img[(size_t)(page % PAGES) * RAW_PAGE], PAGE);
}

void MemCard::write_page(uint32_t page, const uint8_t* src) {
    ecc_tables();
    uint8_t* p = &img[(size_t)(page % PAGES) * RAW_PAGE];
    std::memcpy(p, src, PAGE);
    std::memset(p + PAGE, 0, SPARE);
    for (int c = 0; c < 4; c++) ecc128(p + c * 128, p + PAGE + c * 3);
    dirty = true;
    pages_written++;
}

void MemCard::erase_block(uint32_t block) {
    size_t off = (size_t)((block * PAGES_PER_BLOCK) % PAGES) * RAW_PAGE;
    std::memset(&img[off], 0xFF, (size_t)PAGES_PER_BLOCK * RAW_PAGE);
    dirty = true;
    blocks_erased++;
}

// Layout used by the PS2 browser / mymc for an 8 MB card: 2 pages per 1 KB
// cluster, superblock in cluster 0, indirect FAT cluster 8, FAT clusters 9..40,
// allocatable clusters from 41 (root directory = allocatable cluster 0), two
// backup erase blocks at the end.
void MemCard::format() {
    ecc_tables();
    img.assign((size_t)PAGES * RAW_PAGE, 0xFF);
    auto cluster_write = [&](uint32_t cluster, const uint8_t* data1024) {
        write_page(cluster * 2, data1024);
        write_page(cluster * 2 + 1, data1024 + 512);
    };
    const uint32_t clusters = 8192, alloc_offset = 41, alloc_end = 8135, ifc = 8, fat0 = 9, fat_clusters = 32;
    uint8_t c[1024];

    std::memset(c, 0, sizeof c);   // superblock
    std::memcpy(c, "Sony PS2 Memory Card Format ", 28);
    std::memcpy(c + 28, "1.2.0.0", 7);
    put16(c + 0x28, 512);          // page length
    put16(c + 0x2A, 2);            // pages per cluster
    put16(c + 0x2C, 16);           // pages per erase block
    put16(c + 0x2E, 0xFF00);
    put32(c + 0x30, clusters);
    put32(c + 0x34, alloc_offset);
    put32(c + 0x38, alloc_end);
    put32(c + 0x3C, 0);            // root directory cluster (relative)
    put32(c + 0x40, 1023);         // backup erase blocks
    put32(c + 0x44, 1022);
    put32(c + 0x50, ifc);          // indirect FAT cluster list
    for (int k = 0; k < 32; k++) put32(c + 0xD0 + k * 4, 0xFFFFFFFF);   // bad erase blocks: none
    c[0x150] = 2;                  // card type: PS2
    c[0x151] = 0x52;               // card flags
    cluster_write(0, c);

    std::memset(c, 0, sizeof c);   // indirect FAT: the FAT clusters
    for (uint32_t k = 0; k < fat_clusters; k++) put32(c + k * 4, fat0 + k);
    cluster_write(ifc, c);

    for (uint32_t k = 0; k < fat_clusters; k++) {   // FAT: everything free except the root directory
        for (uint32_t e = 0; e < 256; e++) {
            uint32_t n = k * 256 + e;
            put32(c + e * 4, n == 0 ? 0xFFFFFFFFu : 0x7FFFFFFFu);
        }
        cluster_write(fat0 + k, c);
    }

    std::memset(c, 0, sizeof c);   // root directory: "." and ".."
    put16(c + 0x00, 0x8427);       // exists | directory | rwx
    put32(c + 0x04, 2);            // entries
    put_tod(c + 0x08);
    put32(c + 0x10, 0);
    put32(c + 0x14, 0);
    put_tod(c + 0x18);
    std::strcpy((char*)c + 0x40, ".");
    put16(c + 0x200 + 0x00, 0xA426);   // ".." (hidden)
    put32(c + 0x200 + 0x04, 0);
    put_tod(c + 0x200 + 0x08);
    put_tod(c + 0x200 + 0x18);
    std::strcpy((char*)c + 0x200 + 0x40, "..");
    cluster_write(alloc_offset, c);
    pages_written = 0;
}

bool MemCard::open(const std::string& file) {
    path = file;
    img.assign((size_t)PAGES * RAW_PAGE, 0xFF);
    if (FILE* f = std::fopen(file.c_str(), "rb")) {
        size_t n = std::fread(img.data(), 1, img.size(), f);
        std::fclose(f);
        if (n == img.size()) { present = true; return true; }
        std::fprintf(stderr, "memory card %s: unexpected size (%zu bytes); expected an 8 MB .ps2 image\n", file.c_str(), n);
        return false;
    }
    format();
    present = true;
    created = true;
    dirty = true;
    return flush();
}

bool MemCard::flush() {
    if (!dirty || path.empty()) return true;
    FILE* f = std::fopen(path.c_str(), "wb");
    if (!f) return false;
    std::fwrite(img.data(), 1, img.size(), f);
    std::fclose(f);
    dirty = false;
    return true;
}
