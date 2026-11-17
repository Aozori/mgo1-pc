#include "devices.h"

#include <algorithm>
#include <cstdio>

#include "emu.h"

namespace {
constexpr uint32_t ZRET = 1u << 6, CUE = 1u << 7, CMPE = 1u << 8, OVFE = 1u << 9;
constexpr uint32_t EQUF = 1u << 10, OVFF = 1u << 11;
constexpr uint32_t INTC_STAT = 0x1000F000u, INTC_MASK = 0x1000F010u;
constexpr int CAUSE_VBLANK_START = 2, CAUSE_VBLANK_END = 3, CAUSE_TIMER0 = 9;
}  // namespace

uint64_t Devices::timer_divisor(int n) const {
    switch (timer[n].mode & 3) {
        case 0: return 2;          // bus clock
        case 1: return 2 * 16;
        case 2: return 2 * 256;
        default: return 18742;     // HBLANK (~15.73 kHz)
    }
}

// Advance timer n by `inc` counts, raising compare / overflow events on the way.
void Devices::step_timer(int n, uint64_t inc) {
    EeTimer& t = timer[n];
    while (inc > 0 && (t.mode & CUE)) {
        uint32_t c = t.count & 0xFFFF, cmp = t.comp & 0xFFFF;
        uint64_t to_cmp = cmp > c ? cmp - c : (uint64_t)cmp + 0x10000 - c;   // until count == comp
        uint64_t to_ovf = 0x10000 - c;                                        // until wrap to 0
        uint64_t d = std::min(to_cmp, to_ovf);
        if (inc < d) { t.count = (uint32_t)(c + inc); return; }
        inc -= d;
        uint64_t nc = c + d;
        if (nc >= 0x10000) {                      // overflow
            t.count = 0;
            t.mode |= OVFF;
            if (t.mode & OVFE) { raise(CAUSE_TIMER0 + n); timer_irqs++; }
            if (cmp == 0) goto compare;           // comp 0 reached at the wrap
            continue;
        }
        t.count = (uint32_t)nc;
    compare:
        t.mode |= EQUF;
        if (t.mode & CMPE) { raise(CAUSE_TIMER0 + n); timer_irqs++; }
        if (t.mode & ZRET) t.count = 0;
        if (inc == 0) return;
    }
}

void Devices::advance(uint64_t n) {
    cycles += n;
    for (int i = 0; i < 4; i++) {
        EeTimer& t = timer[i];
        if (!(t.mode & CUE)) continue;
        t.acc += n;
        uint64_t div = timer_divisor(i);
        if (t.acc >= div) {
            uint64_t inc = t.acc / div;
            t.acc -= inc * div;
            step_timer(i, inc);
        }
    }
    while (cycles >= next_vblank_start) {
        raise(CAUSE_VBLANK_START);
        vblanks++;
        next_vblank_end = next_vblank_start + VBLANK_LENGTH;
        next_vblank_start += VBLANK_PERIOD;
    }
    if (next_vblank_end && cycles >= next_vblank_end) {
        raise(CAUSE_VBLANK_END);
        next_vblank_end = 0;
    }
}

uint64_t Devices::cycles_to_next_irq() const {
    uint64_t best = UINT64_MAX;
    for (int i = 0; i < 4; i++) {
        const EeTimer& t = timer[i];
        if (!(t.mode & CUE) || !(intc_mask & (1u << (CAUSE_TIMER0 + i)))) continue;
        uint32_t c = t.count & 0xFFFF, cmp = t.comp & 0xFFFF;
        uint64_t inc = UINT64_MAX;
        if (t.mode & CMPE) inc = cmp > c ? cmp - c : (uint64_t)cmp + 0x10000 - c;
        if (t.mode & OVFE) inc = std::min<uint64_t>(inc, 0x10000 - c);
        if (inc == UINT64_MAX) continue;
        uint64_t div = timer_divisor(i);
        uint64_t cyc = inc * div - std::min(t.acc, inc * div);
        best = std::min(best, cyc ? cyc : 1);
    }
    if (intc_mask & (1u << CAUSE_VBLANK_START)) best = std::min(best, next_vblank_start - cycles);
    if (next_vblank_end && (intc_mask & (1u << CAUSE_VBLANK_END)))
        best = std::min(best, next_vblank_end > cycles ? next_vblank_end - cycles : 1);
    return best;
}

bool Devices::hw_read(uint32_t phys, uint64_t& v) {
    if (phys == INTC_STAT) { v = intc_stat; return true; }
    if (phys == INTC_MASK) { v = intc_mask; return true; }
    if (phys >= 0x10000000u && phys < 0x10002000u) {
        int n = (int)((phys >> 11) & 3);
        EeTimer& t = timer[n];
        switch (phys & 0x7F0) {
            case 0x00: v = t.count & 0xFFFF; return true;
            case 0x10: v = t.mode; return true;
            case 0x20: v = t.comp & 0xFFFF; return true;
            case 0x30: v = t.hold & 0xFFFF; return true;
        }
    }
    return false;
}

bool Devices::hw_write(uint32_t phys, uint64_t value) {
    uint32_t v = (uint32_t)value;
    if (phys == INTC_STAT) { intc_stat &= ~v; return true; }
    if (phys == INTC_MASK) { intc_mask ^= v; return true; }
    if (phys >= 0x10000000u && phys < 0x10002000u) {
        int n = (int)((phys >> 11) & 3);
        EeTimer& t = timer[n];
        switch (phys & 0x7F0) {
            case 0x00: t.count = v & 0xFFFF; t.acc = 0; return true;
            case 0x10:   // flags are write-1-to-clear; everything else is set
                t.mode = (v & 0x3FF) | (t.mode & (EQUF | OVFF) & ~(v & (EQUF | OVFF)));
                return true;
            case 0x20: t.comp = v & 0xFFFF; return true;
            case 0x30: t.hold = v & 0xFFFF; return true;
        }
    }
    return false;
}
