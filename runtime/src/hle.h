// High-level replacements for game/SDK functions. When execution reaches a
// hooked address (a function entry, not in a branch delay slot), the C++
// handler runs instead: it reads its arguments from a0..a3 / t0..t3, sets v0
// and returns to ra. The static recompiler will use the same hooks.
#pragma once
#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <vector>

struct Emu;

struct Hle {
    using Fn = std::function<void(Emu&)>;
    struct Hook { std::string name; Fn fn; uint64_t calls = 0; };

    std::map<uint32_t, Hook> hooks;               // by physical address
    std::vector<uint64_t> mark = std::vector<uint64_t>(32 * 1024 * 1024 / 4 / 64, 0);   // one bit per word of RAM
    bool trace = true;

    void install(uint32_t addr, const std::string& name, Fn fn);
    bool hooked(uint32_t pc) const {
        uint32_t w = (pc & 0x01FFFFFFu) >> 2;
        return (mark[w >> 6] >> (w & 63)) & 1;
    }
    void call(Emu& e, uint32_t pc);               // run the hook at pc, then return to ra

    // Argument / return helpers (EE ABI: a0-a3 = $4-$7, then t0-t3 = $8-$11).
    static uint32_t arg(Emu& e, int i);
    static void ret(Emu& e, uint32_t v);
};

void install_net_hooks(Emu& e, Hle& h);           // net.cpp
