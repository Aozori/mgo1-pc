#include "hle.h"

#include <cstdio>

#include "emu.h"

void Hle::install(uint32_t addr, const std::string& name, Fn fn, Guard guard) {
    uint32_t phys = addr & 0x01FFFFFFu;
    hooks[phys] = Hook{name, std::move(fn), std::move(guard), 0, 0};
    uint32_t w = phys >> 2;
    mark[w >> 6] |= 1ull << (w & 63);
}

uint32_t Hle::arg(Emu& e, int i) { return e.cpu.r32(4 + i); }
void Hle::ret(Emu& e, uint32_t v) { e.cpu.set32s(2, v); }

bool Hle::code_is(Emu& e, uint32_t addr, std::initializer_list<uint32_t> words) {
    for (uint32_t w : words) { if (e.mem.read32(addr) != w) return false; addr += 4; }
    return true;
}

bool Hle::call(Emu& e, uint32_t pc) {
    auto it = hooks.find(pc & 0x01FFFFFFu);
    if (it == hooks.end()) return false;
    Hook& h = it->second;
    if (h.guard && !h.guard(e)) { h.declined++; return false; }
    h.calls++;
    uint32_t ra = e.cpu.r32(31);
    retry = false;
    h.fn(e);
    if (retry) { retry = false; return true; }   // (parked: the thread re-runs the call when it wakes)
    if (e.cpu.pc == pc) e.cpu.pc = ra;   // a hook may redirect pc itself (e.g. to block); otherwise return
    return true;
}
