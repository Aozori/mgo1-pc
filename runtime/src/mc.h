// A PS2 memory card as a raw 8 MB image in PCSX2's .ps2 layout: 16384 pages of
// 512 data bytes + 16 spare bytes (ECC), erase blocks of 16 pages. The game's
// libmc2 implements the card filesystem itself on the EE and only asks the IOP
// for page reads/writes/erases (through libdbc/dbcman, see iop.cpp), so this
// class only deals with pages. A missing image is created already formatted
// (empty root directory), the way the PS2 browser formats a card.
#pragma once
#include <cstdint>
#include <string>
#include <vector>

struct MemCard {
    static constexpr uint32_t PAGE = 512, SPARE = 16, RAW_PAGE = PAGE + SPARE;
    static constexpr uint32_t PAGES = 16384, PAGES_PER_BLOCK = 16;

    std::string path;
    std::vector<uint8_t> img;      // PAGES * RAW_PAGE bytes
    bool present = false, dirty = false, created = false;
    uint64_t pages_read = 0, pages_written = 0, blocks_erased = 0;

    bool open(const std::string& file);   // load, or create a formatted card
    bool flush();                          // write back if changed
    void read_page(uint32_t page, uint8_t* dst512) const;
    void write_page(uint32_t page, const uint8_t* src512);
    void erase_block(uint32_t block);

  private:
    void format();
};
