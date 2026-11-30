#include "memory.h"

#include <cstdlib>
#include <cstring>
#include <new>
#include <string>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
void* page_alloc(size_t bytes) {
    void* p = VirtualAlloc(nullptr, bytes ? bytes : 1, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!p) throw std::bad_alloc();
    return p;
}
void page_free(void* p) { if (p) VirtualFree(p, 0, MEM_RELEASE); }
#else
void* page_alloc(size_t bytes) {
    void* p = std::aligned_alloc(4096, (bytes + 4095) & ~(size_t)4095);
    if (!p) throw std::bad_alloc();
    std::memset(p, 0, bytes);
    return p;
}
void page_free(void* p) { std::free(p); }
#endif

uint8_t* Memory::ptr(uint32_t addr) {
    if (addr >= SPR_BASE && addr < SPR_BASE + SPR_SIZE) return &spr[addr - SPR_BASE];
    uint32_t p = ee_phys(addr);
    if (p < 0x10000000u) return &ram[p & (RAM_SIZE - 1)];   // RAM (mirrored)
    return nullptr;
}

uint64_t Memory::hw_read(uint32_t phys, int size) {
    hw_reads++;
    hw_read_count[phys]++;
    uint64_t v = 0;
    if (devices && devices->hw_read(phys, v)) {
        if (trace_hw) std::printf("  [hw] read%d  0x%08X -> 0x%llX (device)\n", size * 8, phys, (unsigned long long)v);
        return v;
    }
    auto it = hwreg.find(phys);
    v = it == hwreg.end() ? 0 : it->second;
    if (trace_hw) std::printf("  [hw] read%d  0x%08X -> 0x%llX\n", size * 8, phys, (unsigned long long)v);
    return v;
}

void Memory::hw_write(uint32_t phys, uint64_t v, int size) {
    hw_writes++;
    if (devices && devices->hw_write(phys, v)) {
        if (trace_hw) std::printf("  [hw] write%d 0x%08X <- 0x%llX (device)\n", size * 8, phys, (unsigned long long)v);
        return;
    }
    hwreg[phys] = v;
    if (trace_hw) std::printf("  [hw] write%d 0x%08X <- 0x%llX\n", size * 8, phys, (unsigned long long)v);
}

#define RW(bits, T)                                                              \
    T Memory::read##bits(uint32_t a) {                                           \
        if (uint8_t* p = ptr(a)) { T v; std::memcpy(&v, p, sizeof v); return v; } \
        return (T)hw_read(ee_phys(a), sizeof(T));                                \
    }                                                                            \
    void Memory::write##bits(uint32_t a, T v) {                                  \
        if (uint8_t* p = ptr(a)) { std::memcpy(p, &v, sizeof v); return; }       \
        hw_write(ee_phys(a), v, sizeof(T));                                      \
    }
RW(8, uint8_t)
RW(16, uint16_t)
RW(32, uint32_t)
RW(64, uint64_t)

std::string Memory::str(uint32_t a, size_t max) {
    std::string s;
    for (size_t i = 0; i < max; i++) {
        uint8_t* p = ptr(a + (uint32_t)i);
        if (!p || !*p) break;
        s += (char)*p;
    }
    return s;
}
