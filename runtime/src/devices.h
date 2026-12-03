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
#include <cstdlib>

#include "memory.h"

struct Emu;

struct EeTimer {
    uint32_t count = 0, mode = 0, comp = 0, hold = 0;
    uint64_t acc = 0;   // EE cycles accumulated toward the next count
};

// DMA controller channels: 0 VIF0, 1 VIF1, 2 GIF, 3 IPU_FROM, 4 IPU_TO, 5 SIF0,
// 6 SIF1, 7 SIF2, 8 SPR_FROM, 9 SPR_TO. Registers at the channel base: CHCR +0x00,
// MADR +0x10, QWC +0x20, TADR +0x30, ASR0 +0x40, ASR1 +0x50, SADR +0x80.
// CHCR: 0 DIR, 2-3 MOD (0 normal, 1 chain, 2 interleave), 4-5 ASP, 6 TTE, 7 TIE,
// 8 STR (start / busy), 16-31 TAG.
struct DmaChannel {
    uint32_t chcr = 0, madr = 0, qwc = 0, tadr = 0, asr0 = 0, asr1 = 0, sadr = 0;
    uint64_t transfers = 0, qwords = 0;
};
constexpr int DMA_CHANNELS = 10;
extern const uint32_t DMA_CHANNEL_BASE[DMA_CHANNELS];
extern const char* const DMA_CHANNEL_NAME[DMA_CHANNELS];

struct Devices : HwHandler {
    Emu& emu;
    EeTimer timer[4];
    DmaChannel dma[DMA_CHANNELS];
    // D_STAT: 0-9 channel interrupt status (write 1 clears), 16-25 channel interrupt
    // mask (write 1 toggles). D_ENABLER bit 16 = all DMA suspended.
    uint32_t d_ctrl = 0, d_stat = 0, d_pcr = 0, d_sqwc = 0, d_rbsr = 0, d_rbor = 0, d_stadr = 0;
    uint32_t d_enable = 0x1201;
    uint64_t dma_errors = 0;
    uint32_t intc_stat = 0, intc_mask = 0;
    uint64_t cycles = 0;                       // EE cycles since boot
    // Bumped by anything that can change whether an interrupt is deliverable
    // (device time, register accesses, syscalls, HLE calls, kernel entry/exit):
    // the kernel caches irq_pending() until it changes.
    uint64_t irq_epoch = 0;
    // NTSC: 294.912 MHz / 59.94 Hz; VBlank lasts ~22.5 of 262.5 lines.
    static constexpr uint64_t VBLANK_PERIOD = 4920152;
    static constexpr uint64_t VBLANK_LENGTH = 421727;
    uint64_t next_vblank_start = VBLANK_PERIOD, next_vblank_end = 0;
    uint64_t vblanks = 0, timer_irqs = 0;

    explicit Devices(Emu& e) : emu(e) {}

    void advance(uint64_t ee_cycles);          // run timers and VBlank forward
    // Device time follows the instruction count in steps of 16: advance(16) has run
    // for every multiple of 16 up to tick_steps. sync() catches up to the current
    // count (emu.steps rounded down to 16), exactly as if advance(16) had run at each
    // of those boundaries. The main loop lets the EE run several ticks at once (up to
    // the next event below) and syncs afterwards; anything that can observe or change
    // device state (register accesses, syscalls, kernel entry, HLE calls) syncs first.
    uint64_t tick_steps = 0;
    // Catch the devices up to the EE, in one step: the run loop stops wherever an event
    // matters (an enabled interrupt, a VBlank edge, a kernel alarm), and advance() handles
    // any span (timers count through compares and wraps; the same counts as 16 at a time).
    // MGO_DEV_TICKS=1: 16 cycles at a time, as before.
    void sync() {
        const uint64_t t = emu_steps() & ~15ull;
        if (tick_steps >= t) return;
        static const bool ticks = std::getenv("MGO_DEV_TICKS") != nullptr;
        if (ticks) { while (tick_steps < t) { advance(16); tick_steps += 16; } return; }
        advance(t - tick_steps);
        tick_steps = t;
    }
    uint64_t emu_steps() const;
    // EE cycles until the next time-driven change that must not be skipped: an enabled
    // timer interrupt, VBlank start or end (UINT64_MAX if none).
    uint64_t cycles_to_next_event() const;
    // EE cycles until the next event that raises an *enabled* interrupt
    // (UINT64_MAX if none) - used to skip idle time when every thread waits.
    uint64_t cycles_to_next_irq() const;

    bool hw_read(uint32_t phys, uint64_t& value) override;
    bool hw_write(uint32_t phys, uint64_t value) override;

    void raise(int cause) { intc_stat |= 1u << cause; }

  private:
    void dma_start(int ch);                    // CHCR written with STR: run the whole transfer now
    void dma_move(int ch, uint32_t addr, uint32_t qwc);   // one block to/from the channel's peripheral
    bool qword_ptr(uint32_t addr, uint8_t*& p);           // RAM or scratchpad (bit 31) qword
    void step_timer(int n, uint64_t increments);
    uint64_t timer_divisor(int n) const;       // EE cycles per count
};
