#include <cstdlib>
#include "devices.h"

#include <algorithm>
#include <cstdio>
#include <cstring>

#include "emu.h"
#include "gs.h"
#include "gs_gpu.h"   // (g_seg_vblank)
#include "hle.h"
#include "iop.h"

namespace {
constexpr uint32_t ZRET = 1u << 6, CUE = 1u << 7, CMPE = 1u << 8, OVFE = 1u << 9;
constexpr uint32_t EQUF = 1u << 10, OVFF = 1u << 11;
constexpr uint32_t INTC_STAT = 0x1000F000u, INTC_MASK = 0x1000F010u;
constexpr int CAUSE_VBLANK_START = 2, CAUSE_VBLANK_END = 3, CAUSE_TIMER0 = 9;
constexpr uint32_t D_CTRL = 0x1000E000u, D_STAT = 0x1000E010u, D_PCR = 0x1000E020u, D_SQWC = 0x1000E030u,
                   D_RBSR = 0x1000E040u, D_RBOR = 0x1000E050u, D_STADR = 0x1000E060u;
constexpr uint32_t D_ENABLER = 0x1000F520u, D_ENABLEW = 0x1000F590u;
constexpr uint32_t CHCR_STR = 1u << 8, CHCR_TIE = 1u << 7, CHCR_TTE = 1u << 6;
constexpr int CH_VIF0 = 0, CH_VIF1 = 1, CH_GIF = 2, CH_SPR_FROM = 8, CH_SPR_TO = 9;
constexpr uint32_t MAX_CHAIN_TAGS = 1u << 20;
}  // namespace

const uint32_t DMA_CHANNEL_BASE[DMA_CHANNELS] = {0x10008000u, 0x10009000u, 0x1000A000u, 0x1000B000u, 0x1000B400u,
                                                 0x1000C000u, 0x1000C400u, 0x1000C800u, 0x1000D000u, 0x1000D400u};
const char* const DMA_CHANNEL_NAME[DMA_CHANNELS] = {"VIF0", "VIF1", "GIF", "IPU_FROM", "IPU_TO",
                                                     "SIF0", "SIF1", "SIF2", "SPR_FROM", "SPR_TO"};

bool Devices::qword_ptr(uint32_t addr, uint8_t*& p) {
    if (addr & 0x80000000u) { p = &emu.mem.spr[addr & (SPR_SIZE - 16)]; return true; }   // scratchpad
    p = &emu.mem.ram[(addr & 0x1FFFFFF0u) & (RAM_SIZE - 1)];
    return true;
}

// Move one block. Scratchpad channels really copy; the others feed peripherals
// (GIF/VIF/IPU/SIF) that are not emulated yet, so their data is only counted.
void Devices::dma_move(int ch, uint32_t addr, uint32_t qwc) {
    DmaChannel& c = dma[ch];
    c.qwords += qwc;
    if (emu.gs && (c.chcr & 1) && (ch == CH_VIF0 || ch == CH_VIF1 || ch == CH_GIF)) {   // to the peripheral (DIR = from memory)
        if (ch == CH_GIF && emu.gs->gif_async && !emu.gs->cap) {   // (contiguous runs, as for the VIFs below)
            for (uint32_t i = 0; i < qwc;) {
                const uint32_t a = addr + i * 16;
                uint8_t* q;
                qword_ptr(a, q);
                const uint32_t room = (a & 0x80000000u) ? (SPR_SIZE - (a & (SPR_SIZE - 16))) / 16
                                                        : (RAM_SIZE - ((a & 0x1FFFFFF0u) & (RAM_SIZE - 1))) / 16;
                const uint32_t n = std::min(qwc - i, room);
                emu.gs->gif_put(2, q, n);
                i += n;
            }
        } else if (ch == CH_GIF) {
            for (uint32_t i = 0; i < qwc; i++) {
                uint8_t* q;
                qword_ptr(addr + i * 16, q);
                emu.gs->gif_qword(2, q);
            }
        } else {
            // VIF: whole contiguous runs (up to the end of RAM / scratchpad, where the
            // address wraps), so UNPACK payloads can be expanded in place.
            for (uint32_t i = 0; i < qwc;) {
                const uint32_t a = addr + i * 16;
                uint8_t* q;
                qword_ptr(a, q);
                const uint32_t room = (a & 0x80000000u) ? (SPR_SIZE - (a & (SPR_SIZE - 16))) / 16
                                                        : (RAM_SIZE - ((a & 0x1FFFFFF0u) & (RAM_SIZE - 1))) / 16;
                const uint32_t n = std::min(qwc - i, room);
                if (ch == CH_VIF1) emu.gs->vif1_words(q, (size_t)n * 16);
                else emu.gs->vif0_words(q, (size_t)n * 16);
                i += n;
            }
        }
    }
    if (ch == CH_SPR_TO || ch == CH_SPR_FROM) {
        for (uint32_t i = 0; i < qwc; i++) {
            uint8_t* ram;
            qword_ptr(addr + i * 16, ram);
            uint8_t* spr = &emu.mem.spr[(c.sadr + i * 16) & (SPR_SIZE - 16)];
            if (ch == CH_SPR_TO) std::memcpy(spr, ram, 16);
            else std::memcpy(ram, spr, 16);
        }
        c.sadr = (c.sadr + qwc * 16) & (SPR_SIZE - 16);
    }
}

void Devices::dma_start(int ch) {
    DmaChannel& c = dma[ch];
    c.transfers++;
    uint32_t mode = (c.chcr >> 2) & 3;
    if (mode != 1) {                                    // normal / interleave: one block
        dma_move(ch, c.madr, c.qwc);
        c.madr += c.qwc * 16;
        c.qwc = 0;
    } else {                                            // source chain (tags in memory)
        if (c.qwc) { dma_move(ch, c.madr, c.qwc); c.madr += c.qwc * 16; c.qwc = 0; }
        uint32_t asp = (c.chcr >> 4) & 3;
        for (uint32_t n = 0;; n++) {
            if (n >= MAX_CHAIN_TAGS) {
                dma_errors++;
                std::printf("[dma] %s: chain longer than %u tags at TADR 0x%08X, stopping\n",
                            DMA_CHANNEL_NAME[ch], MAX_CHAIN_TAGS, c.tadr);
                break;
            }
            uint8_t* t;
            qword_ptr(c.tadr, t);
            uint32_t lo, hi;
            std::memcpy(&lo, t, 4);
            std::memcpy(&hi, t + 4, 4);
            uint32_t qwc = lo & 0xFFFF, id = (lo >> 28) & 7;
            bool irq = (lo >> 31) & 1;
            c.chcr = (c.chcr & 0xFFFF) | (lo & 0xFFFF0000u);
            if (c.chcr & CHCR_TTE) {                    // the tag's upper 64 bits go to the VIF (two VIF codes)
                c.qwords++;
                if (emu.gs && ch == CH_VIF1 && (c.chcr & 1)) emu.gs->vif1_words(t + 8, 8);
                if (emu.gs && ch == CH_VIF0 && (c.chcr & 1)) emu.gs->vif0_words(t + 8, 8);
            }
            bool end = false;
            switch (id) {
                case 0: c.madr = hi; dma_move(ch, hi, qwc); c.tadr += 16; end = true; break;          // refe
                case 1: c.madr = c.tadr + 16; dma_move(ch, c.madr, qwc); c.tadr = c.madr + qwc * 16; break;  // cnt
                case 2: c.madr = c.tadr + 16; dma_move(ch, c.madr, qwc); c.tadr = hi; break;          // next
                case 3: case 4: c.madr = hi; dma_move(ch, hi, qwc); c.tadr += 16; break;              // ref / refs
                case 5: {                                                                              // call
                    c.madr = c.tadr + 16;
                    dma_move(ch, c.madr, qwc);
                    uint32_t ret_addr = c.madr + qwc * 16;
                    if (asp == 0) c.asr0 = ret_addr; else c.asr1 = ret_addr;
                    asp = asp < 2 ? asp + 1 : 2;
                    c.tadr = hi;
                    break;
                }
                case 6:                                                                                // ret
                    c.madr = c.tadr + 16;
                    dma_move(ch, c.madr, qwc);
                    if (asp == 0) { end = true; break; }
                    asp--;
                    c.tadr = asp == 0 ? c.asr0 : c.asr1;
                    break;
                case 7: c.madr = c.tadr + 16; dma_move(ch, c.madr, qwc); end = true; break;           // end
            }
            if (id != 0 && id != 3 && id != 4) c.madr += qwc * 16;
            if (end || (irq && (c.chcr & CHCR_TIE))) break;
        }
        c.chcr = (c.chcr & ~(3u << 4)) | (asp << 4);
    }
    c.chcr &= ~CHCR_STR;                                // transfer complete
    d_stat |= 1u << ch;                                 // channel interrupt status
}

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
    irq_epoch++;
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
        g_seg_vblank.store(vblanks, std::memory_order_relaxed);
        if (emu.iop) emu.iop->vblank();   // IOP-side drivers that run per frame (sound)
        if (emu.gs) emu.gs->vblank();     // GS VSync event, FIELD
        if (emu.hle) emu.hle->vblank(emu);
        next_vblank_end = next_vblank_start + VBLANK_LENGTH;
        next_vblank_start += VBLANK_PERIOD;
    }
    if (next_vblank_end && cycles >= next_vblank_end) {
        raise(CAUSE_VBLANK_END);
        next_vblank_end = 0;
    }
}

uint64_t Devices::emu_steps() const { return emu.steps; }

uint64_t Devices::cycles_to_next_event() const {
    uint64_t best = cycles_to_next_irq();
    best = std::min(best, next_vblank_start > cycles ? next_vblank_start - cycles : 1);   // (the IOP, GS and HLE run at VBlank too)
    if (next_vblank_end) best = std::min(best, next_vblank_end > cycles ? next_vblank_end - cycles : 1);
    return best;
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
    sync();
    irq_epoch++;
    if (emu.gs && emu.gs->hw_read(phys, v)) return true;
    switch (phys) {
        case D_CTRL: v = d_ctrl; return true;
        case D_STAT: v = d_stat; return true;
        case D_PCR: v = d_pcr; return true;
        case D_SQWC: v = d_sqwc; return true;
        case D_RBSR: v = d_rbsr; return true;
        case D_RBOR: v = d_rbor; return true;
        case D_STADR: v = d_stadr; return true;
        case D_ENABLER: v = d_enable; return true;
    }
    for (int ch = 0; ch < DMA_CHANNELS; ch++) {
        if (phys < DMA_CHANNEL_BASE[ch] || phys >= DMA_CHANNEL_BASE[ch] + 0x100) continue;
        const DmaChannel& c = dma[ch];
        switch (phys - DMA_CHANNEL_BASE[ch]) {
            case 0x00: v = c.chcr; return true;
            case 0x10: v = c.madr; return true;
            case 0x20: v = c.qwc; return true;
            case 0x30: v = c.tadr; return true;
            case 0x40: v = c.asr0; return true;
            case 0x50: v = c.asr1; return true;
            case 0x80: v = c.sadr; return true;
            default: v = 0; return true;
        }
    }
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
    sync();
    irq_epoch++;
    if (emu.gs && emu.gs->hw_write(phys, value)) return true;
    uint32_t v = (uint32_t)value;
    switch (phys) {
        case D_CTRL: d_ctrl = v; return true;
        case D_STAT: d_stat = (d_stat & ~(v & 0xFFFF)) ^ (v & 0xFFFF0000u); return true;   // clear status / toggle mask
        case D_PCR: d_pcr = v; return true;
        case D_SQWC: d_sqwc = v; return true;
        case D_RBSR: d_rbsr = v; return true;
        case D_RBOR: d_rbor = v; return true;
        case D_STADR: d_stadr = v; return true;
        case D_ENABLEW: d_enable = v; return true;
    }
    for (int ch = 0; ch < DMA_CHANNELS; ch++) {
        if (phys < DMA_CHANNEL_BASE[ch] || phys >= DMA_CHANNEL_BASE[ch] + 0x100) continue;
        DmaChannel& c = dma[ch];
        switch (phys - DMA_CHANNEL_BASE[ch]) {
            case 0x00:
                c.chcr = v;
                if (v & CHCR_STR) dma_start(ch);
                return true;
            case 0x10: c.madr = v & 0x8FFFFFF0u; return true;
            case 0x20: c.qwc = v & 0xFFFF; return true;
            case 0x30: c.tadr = v & 0x8FFFFFF0u; return true;
            case 0x40: c.asr0 = v & 0x8FFFFFF0u; return true;
            case 0x50: c.asr1 = v & 0x8FFFFFF0u; return true;
            case 0x80: c.sadr = v & 0x3FF0u; return true;
            default: return true;
        }
    }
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
