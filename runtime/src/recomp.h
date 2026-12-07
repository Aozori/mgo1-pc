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

namespace decomp { struct Decomp; }

// A function: its entry, code (entered at `at`, the entry or any block start in it), and
// the code it was made from (word spans and their hash), checked before it runs.
struct RcFn {
    uint32_t entry;
    int (*fn)(Emu& e, uint32_t at);
    const uint32_t* spans;   // (first address, word count) pairs
    uint32_t nspans;
    const uint16_t* pages;   // 4 KB RAM pages its code is on
    uint32_t npages;
    uint32_t* seen;          // per page: the code-watch version it was last checked at
    uint64_t hash;           // of the span words (rc_hash)
    uint16_t module;
    uint8_t state;           // 0 unchecked, 1 usable, 2 disabled (an HLE hook inside)
    decomp::Decomp* decomp;  // MGO_DECOMP_CHECK: its decompiled version, checked against it (set at run time)
};
struct RcEntry { uint32_t pc; uint32_t fn; };   // a block start -> its function (index into the module's fns)

// A module: the executable, or one stage's code overlay. Overlays share one address range
// (one stage is loaded at a time): the one whose header words are in RAM is the candidate.
struct RcModule {
    const char* name;
    uint32_t base, words;
    RcFn* fns;
    uint32_t nfns;
    const RcEntry* entries;  // sorted by pc
    uint32_t nentries;
    bool overlay;
    uint32_t header[6];      // its first words (an overlay's header: load / end addresses, entries)
};

// Generated (rc_table.cpp).
extern const RcModule rc_modules[];
extern const uint32_t rc_nmodules;

// Runtime side (interp.cpp).
extern uint64_t rc_target;   // run while e.steps < rc_target (the interpreter's budget)
extern uint64_t rc_ep;       // Devices::irq_epoch when entered: a change means stop
bool rc_usable(Emu& e, RcFn& f);                            // the code in RAM is still what f was made from
int rc_call(Emu& e, uint32_t target, uint32_t ret);         // call target (a function entry), expecting a return to ret
int rc_tail(Emu& e, uint32_t target);                       // go on at target, returning what it returns
int rc_interp(Emu& e, uint32_t pc, uint32_t w);             // one instruction through the interpreter; nonzero: stop
bool rc_hooked(Emu& e, uint32_t pc);                        // an HLE hook there (the interpreter runs it)

// A tail call (`j` to another function, falling into one, `jr` to an address in a register):
// a jump, so a loop through several functions doesn't grow the C stack.
#if defined(__clang__)
#define RC_TAIL(t) [[clang::musttail]] return rc_tail(e, t)
#else
#define RC_TAIL(t) return rc_tail(e, t)
#endif

inline int64_t rc_sx32(uint32_t v) { return (int64_t)(int32_t)v; }
inline int64_t rc_sx16(uint32_t v) { return (int64_t)(int16_t)(uint16_t)v; }

// Loads and stores. Plain RAM (the first 32 MB, unmapped) and the scratchpad are done inline;
// anything else (mirrors, hardware registers) out of line, as Memory does it. d = how many
// steps the block has counted beyond this instruction's own position: hardware accesses
// (whose devices read Emu::steps) run with the count the interpreter would have. `stop` is
// set when such an access changed what the interpreter checks between instructions
// (Devices::irq_epoch): the caller stops after the instruction.
#define RC_RW(bits, T)                                                                         \
    T rc_r##bits##_x(Emu& e, uint32_t a, uint32_t d, bool& stop);                              \
    void rc_w##bits##_x(Emu& e, uint32_t a, T v, uint32_t d, bool& stop);                      \
    inline T rc_r##bits(Emu& e, uint32_t a, uint32_t d, bool& stop) {                          \
        T v;                                                                                   \
        if (a < RAM_SIZE) { std::memcpy(&v, e.mem.ram.data() + a, sizeof v); return v; }       \
        if (a - SPR_BASE < SPR_SIZE) { std::memcpy(&v, &e.mem.spr[a - SPR_BASE], sizeof v); return v; } \
        return rc_r##bits##_x(e, a, d, stop);                                                  \
    }                                                                                          \
    inline void rc_w##bits(Emu& e, uint32_t a, T v, uint32_t d, bool& stop) {                  \
        if (a < RAM_SIZE) { std::memcpy(e.mem.ram.data() + a, &v, sizeof v); return; }        \
        if (a - SPR_BASE < SPR_SIZE) { std::memcpy(&e.mem.spr[a - SPR_BASE], &v, sizeof v); return; } \
        rc_w##bits##_x(e, a, v, d, stop);                                                      \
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
