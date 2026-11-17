// EE timers (T0-T3), the interrupt controller (INTC_STAT/INTC_MASK) and a VBlank
// generator, clocked from the emulated EE cycle count (1 cycle per instruction;
// bus clock = EE clock / 2).
//
// Timer n registers at 0x10000000 + n*0x800: COUNT +0x00, MODE +0x10, COMP +0x20,
// HOLD +0x30. MODE: 0-1 clock (bus, bus/16, bus/256, hblank), 6 ZRET (count resets
// on compare), 7 CUE (count enable), 8 CMPE / 9 OVFE (compare / overflow interrupt
// enable), 10 EQUF / 11 OVFF (flags, write 1 to clear). INTC causes: 2 VBLANK_START,
// 3 VBLANK_END, 9-12 TIMER0-3. INTC_STAT 0x1000F000 (write 1 clears), INTC_MASK
// 0x1000F010 (write 1 toggles).
#pragma once
#include <cstdint>

#include "memory.h"

struct Emu;

struct EeTimer {
    uint32_t count = 0, mode = 0, comp = 0, hold = 0;
    uint64_t acc = 0;   // EE cycles accumulated toward the next count
};

struct Devices : HwHandler {
    Emu& emu;
    EeTimer timer[4];
    uint32_t intc_stat = 0, intc_mask = 0;
    uint64_t cycles = 0;                       // EE cycles since boot
    // NTSC: 294.912 MHz / 59.94 Hz; VBlank lasts ~22.5 of 262.5 lines.
    static constexpr uint64_t VBLANK_PERIOD = 4920152;
    static constexpr uint64_t VBLANK_LENGTH = 421727;
    uint64_t next_vblank_start = VBLANK_PERIOD, next_vblank_end = 0;
    uint64_t vblanks = 0, timer_irqs = 0;

    explicit Devices(Emu& e) : emu(e) {}

    void advance(uint64_t ee_cycles);          // run timers and VBlank forward
    // EE cycles until the next event that raises an *enabled* interrupt
    // (UINT64_MAX if none) - used to skip idle time when every thread waits.
    uint64_t cycles_to_next_irq() const;

    bool hw_read(uint32_t phys, uint64_t& value) override;
    bool hw_write(uint32_t phys, uint64_t value) override;

    void raise(int cause) { intc_stat |= 1u << cause; }

  private:
    void step_timer(int n, uint64_t increments);
    uint64_t timer_divisor(int n) const;       // EE cycles per count
};
