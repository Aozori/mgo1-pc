// Static recompiler: the interface between generated code (tools/ee_recomp.py, written into
// the build directory from the user's own disc; never committed) and the runtime.
//
// A recompiled function is the game's code translated to C++ at build time. It runs on the
// same state as the interpreter (Cpu, Memory, Emu::steps) and leaves exactly the state the
// interpreter would: anything it can't do the same way (a syscall, an indirect jump it can't
// follow, a call into code that isn't recompiled or is hooked, the end of the instruction
// budget, a hardware access that changed what the interpreter checks between instructions)
// makes it stop at that instruction with cpu.pc set ("bail"), and the interpreter goes on
// from there. See docs/RECOMP.md.
#pragma once
#include <climits>
#include <cstdint>
#include <cstring>

#include "devices.h"
#include "emu.h"

enum : int { RC_RET = 0, RC_BAIL = 1 };

// A function: its entry, code (entered at `at`, the entry or any block start in it), and
// the code it was made from (word spans in the image), checked before it runs.
struct RcFn {
    uint32_t entry;
    int (*fn)(Emu& e, uint32_t at);
    const uint32_t* spans;   // (first address, word count) pairs
    uint32_t nspans;
    const uint16_t* pages;   // 4 KB RAM pages its code is on
    uint32_t npages;
    uint32_t* seen;          // per page: the code-watch version it was last checked at
    uint8_t state;           // 0 unchecked, 1 usable, 2 disabled (an HLE hook inside)
};
struct RcEntry { uint32_t pc; uint32_t fn; };   // a block start -> its function (index into rc_fns)

// Generated (rc_table.cpp): functions sorted by entry, block starts sorted by pc, the image.
extern RcFn rc_fns[];
extern const uint32_t rc_nfns;
extern const RcEntry rc_entries[];
extern const uint32_t rc_nentries;
extern const uint32_t rc_image_base, rc_image_words;
extern const uint32_t rc_image[];

// Runtime side (interp.cpp).
extern uint64_t rc_target;   // run while e.steps < rc_target (the interpreter's budget)
extern uint64_t rc_ep;       // Devices::irq_epoch when entered: a change means stop
bool rc_usable(Emu& e, RcFn& f);                            // the code in RAM is still what f was made from
int rc_call(Emu& e, uint32_t target, uint32_t ret);         // call target (a function entry), expecting a return to ret
int rc_interp(Emu& e, uint32_t pc, uint32_t w);             // one instruction through the interpreter; nonzero: stop
bool rc_hooked(Emu& e, uint32_t pc);                        // an HLE hook there (the interpreter runs it)

inline int64_t rc_sx32(uint32_t v) { return (int64_t)(int32_t)v; }
inline int64_t rc_sx16(uint32_t v) { return (int64_t)(int16_t)(uint16_t)v; }
inline bool rc_ep_changed(Emu& e) { return e.dev->irq_epoch != rc_ep; }

// RAM / scratchpad pointer (as Memory::ptr), else nullptr (hardware: Memory's slow path).
inline uint8_t* rc_ptr(Memory& m, uint32_t a) {
    if (a - SPR_BASE < SPR_SIZE) return &m.spr[a - SPR_BASE];
    uint32_t p = ee_phys(a);
    if (p < 0x10000000u) return &m.ram[p & (RAM_SIZE - 1)];
    return nullptr;
}

// Loads and stores. d = how many steps the block has counted beyond this instruction's own
// position: the slow path (hardware registers, whose devices read Emu::steps) runs with the
// count the interpreter would have. `slow` tells the caller to check for a stop.
#define RC_RW(bits, T)                                                                    \
    inline T rc_r##bits(Emu& e, uint32_t a, uint32_t d, bool& slow) {                     \
        if (uint8_t* p = rc_ptr(e.mem, a)) { T v; std::memcpy(&v, p, sizeof v); return v; } \
        slow = true;                                                                      \
        e.steps -= d;                                                                     \
        T v = e.mem.read##bits(a);                                                        \
        e.steps += d;                                                                     \
        return v;                                                                         \
    }                                                                                     \
    inline void rc_w##bits(Emu& e, uint32_t a, T v, uint32_t d, bool& slow) {             \
        if (uint8_t* p = rc_ptr(e.mem, a)) { std::memcpy(p, &v, sizeof v); return; }      \
        slow = true;                                                                      \
        e.steps -= d;                                                                     \
        e.mem.write##bits(a, v);                                                          \
        e.steps += d;                                                                     \
    }
RC_RW(8, uint8_t)
RC_RW(16, uint16_t)
RC_RW(32, uint32_t)
RC_RW(64, uint64_t)
#undef RC_RW

// Multiply / divide (as the interpreter's SPECIAL 0x18-0x1B).
inline void rc_mult(Cpu& c, int rs, int rt, int rd) {
    int64_t p = (int64_t)(int32_t)c.gpr[rs].lo * (int32_t)c.gpr[rt].lo;
    c.lo = rc_sx32((uint32_t)p); c.hi = rc_sx32((uint32_t)(p >> 32)); c.gpr[rd].lo = c.lo;
}
inline void rc_multu(Cpu& c, int rs, int rt, int rd) {
    uint64_t p = (uint64_t)(uint32_t)c.gpr[rs].lo * (uint32_t)c.gpr[rt].lo;
    c.lo = rc_sx32((uint32_t)p); c.hi = rc_sx32((uint32_t)(p >> 32)); c.gpr[rd].lo = c.lo;
}
inline void rc_div(Cpu& c, int rs, int rt) {
    int32_t a = (int32_t)c.gpr[rs].lo, b = (int32_t)c.gpr[rt].lo;
    if (b == 0) { c.lo = a < 0 ? 1 : (uint64_t)-1; c.hi = rc_sx32((uint32_t)a); }
    else if (a == INT32_MIN && b == -1) { c.lo = rc_sx32((uint32_t)a); c.hi = 0; }
    else { c.lo = rc_sx32((uint32_t)(a / b)); c.hi = rc_sx32((uint32_t)(a % b)); }
}
inline void rc_divu(Cpu& c, int rs, int rt) {
    uint32_t a = (uint32_t)c.gpr[rs].lo, b = (uint32_t)c.gpr[rt].lo;
    if (b == 0) { c.lo = (uint64_t)-1; c.hi = rc_sx32(a); }
    else { c.lo = rc_sx32(a / b); c.hi = rc_sx32(a % b); }
}
