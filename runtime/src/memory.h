// EE address space: 32 MB RAM, 16 KB scratchpad, hardware registers (logged stubs).
#pragma once
#include <cstdint>
#include <cstddef>
#include <cstdio>
#include <map>
#include <string>
#include <vector>

constexpr uint32_t RAM_SIZE = 32u * 1024 * 1024;
constexpr uint32_t SPR_BASE = 0x70000000u, SPR_SIZE = 0x4000u;

// A device that owns some hardware registers (timers, INTC, ...). Return true if
// the access was handled.
struct HwHandler {
    virtual ~HwHandler() = default;
    virtual bool hw_read(uint32_t phys, uint64_t& value) = 0;
    virtual bool hw_write(uint32_t phys, uint64_t value) = 0;
};

// Whole-page allocations (EE RAM: its code pages are write-protected to notice code
// changes, see ee_code_release in emu.h).
void* page_alloc(size_t bytes);
void page_free(void* p);
template <class T> struct PageAlloc {
    using value_type = T;
    PageAlloc() = default;
    template <class U> PageAlloc(const PageAlloc<U>&) {}
    T* allocate(size_t n) { return static_cast<T*>(page_alloc(n * sizeof(T))); }
    void deallocate(T* p, size_t) { page_free(p); }
    template <class U> bool operator==(const PageAlloc<U>&) const { return true; }
    template <class U> bool operator!=(const PageAlloc<U>&) const { return false; }
};

struct Memory {
    HwHandler* devices = nullptr;
    std::vector<uint8_t, PageAlloc<uint8_t>> ram = std::vector<uint8_t, PageAlloc<uint8_t>>(RAM_SIZE, 0);
    uint8_t spr[SPR_SIZE] = {};
    std::map<uint32_t, uint64_t> hwreg;     // hardware register values (by physical address)
    bool trace_hw = false;
    uint64_t hw_reads = 0, hw_writes = 0;
    std::map<uint32_t, uint64_t> hw_read_count;  // for spotting polling loops

    // Returns a host pointer for RAM/scratchpad, or nullptr for hardware/unmapped.
    uint8_t* ptr(uint32_t addr);

    uint8_t  read8(uint32_t a);
    uint16_t read16(uint32_t a);
    uint32_t read32(uint32_t a);
    uint64_t read64(uint32_t a);
    void write8(uint32_t a, uint8_t v);
    void write16(uint32_t a, uint16_t v);
    void write32(uint32_t a, uint32_t v);
    void write64(uint32_t a, uint64_t v);

    // C string from guest memory (for logging); stops at NUL or max.
    std::string str(uint32_t a, size_t max = 256);

  private:
    uint64_t hw_read(uint32_t phys, int size);
    void hw_write(uint32_t phys, uint64_t v, int size);
};

// Translate an EE virtual address to a physical one (kseg0/1 and the
// uncached RAM mirrors at 0x20000000/0x30000000 map onto RAM).
inline uint32_t ee_phys(uint32_t a) {
    uint32_t seg = a >> 28;
    if (seg == 0x2 || seg == 0x3) return a & 0x0FFFFFFF;       // uncached / accelerated RAM mirrors
    if (seg >= 0x8 && seg <= 0xB) return a & 0x1FFFFFFF;       // kseg0 / kseg1
    return a;
}
