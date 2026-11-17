#include "hle.h"

#include <cstdio>

#include "emu.h"

void Hle::install(uint32_t addr, const std::string& name, Fn fn) {
    uint32_t phys = addr & 0x01FFFFFFu;
    hooks[phys] = Hook{name, std::move(fn), 0};
    uint32_t w = phys >> 2;
    mark[w >> 6] |= 1ull << (w & 63);
}

uint32_t Hle::arg(Emu& e, int i) { return e.cpu.r32(4 + i); }
void Hle::ret(Emu& e, uint32_t v) { e.cpu.set32s(2, v); }

void Hle::call(Emu& e, uint32_t pc) {
    auto it = hooks.find(pc & 0x01FFFFFFu);
    if (it == hooks.end()) return;
    Hook& h = it->second;
    h.calls++;
    uint32_t ra = e.cpu.r32(31);
    h.fn(e);
    if (e.cpu.pc == pc) e.cpu.pc = ra;   // a hook may redirect pc itself (e.g. to block); otherwise return
}
