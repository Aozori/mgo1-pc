// Decompiled game functions: hand-written C++ that replaces a function of the game's code.
//
// A function is written against the game's own state, as the MIPS code sees it: arguments in
// a0-a3 / t0-t3, the result in v0, game memory by address. It is registered at its entry
// address with DECOMP() and then:
//   - runs instead of the original with --decomp (MGO_DECOMP=1), in any build (as an HLE hook);
//   - is checked against the original with MGO_DECOMP_CHECK=N in a recompiler build: at its
//     first N calls (then one call in 1000), the recompiled original and this function both
//     run from the same state, what the caller can see is compared (the declared results,
//     the registers a call must preserve, all memory but the callee's stack frame), and the
//     game goes on with the original's results, so the run stays exact. See docs/DECOMP.md.
//
// Decompiled functions are this project's own code, written from what the game's code does
// (Ghidra's pseudocode is a starting point); no game data goes in them.
#pragma once
#include <cstdint>
#include <cstring>
#include <initializer_list>

#include "../emu.h"

namespace decomp {

void call_game(Emu& e, uint32_t target);   // (decomp.cpp: Ctx::call)

// What the function hands back, compared in check mode.
enum Returns : uint32_t {
    RET_NONE = 0,
    RET_V0 = 1,      // v0 (the full 64-bit register)
    RET_V1 = 2,      // v1 as well
    RET_V0V1 = 3,    // both (a tail call: whatever the callee returns)
    RET_F0 = 4,      // f0 (a float result)
};

struct Ctx {
    Emu& e;

    // Arguments (EE ABI: a0-a3, then t0-t3).
    uint32_t arg(int i) const { return (uint32_t)e.cpu.gpr[4 + i].lo; }
    int32_t sarg(int i) const { return (int32_t)arg(i); }
    uint64_t arg64(int i) const { return e.cpu.gpr[4 + i].lo; }   // (a 64-bit argument: the whole register)
    float farg(int i) const { return e.cpu.fpr[12 + i]; }   // f12-f19

    // Results. 32-bit values are sign-extended into the 64-bit register, as the EE's 32-bit
    // instructions leave them.
    void ret(uint32_t v) { e.cpu.gpr[2].lo = (uint64_t)(int64_t)(int32_t)v; }
    void ret64(uint64_t v) { e.cpu.gpr[2].lo = v; }
    void ret_f(float v) { e.cpu.fpr[0] = v; }

    // Calls into the game's other functions: arguments into a0-a3 / t0-t3 (32-bit values
    // sign-extended, as the game's own code leaves them), then the call; the result is v0.
    // The callee runs as the game's code (recompiled, the JIT or the interpreter; another
    // decompiled function with --decomp) on the game's stack below sp, and may clobber what
    // a MIPS callee may (at, v0-v1, a0-a3, t0-t9, ra, hi/lo, f0-f19). A callee must not
    // block (wait for another thread): see docs/DECOMP.md.
    void set_arg(int i, uint32_t v) { e.cpu.gpr[4 + i].lo = (uint64_t)(int64_t)(int32_t)v; }
    void set_arg64(int i, uint64_t v) { e.cpu.gpr[4 + i].lo = v; }
    void set_farg(int i, float v) { e.cpu.fpr[12 + i] = v; }
    uint32_t call(uint32_t target, std::initializer_list<uint32_t> args = {}) {
        int i = 0;
        for (uint32_t a : args) set_arg(i++, a);
        call_game(e, target);
        return v0();
    }
    // A tail call (`j` to another function): its results (v0, v1, f0) are this function's.
    void tail(uint32_t target, std::initializer_list<uint32_t> args = {}) {
        int i = 0;
        for (uint32_t a : args) set_arg(i++, a);
        call_game(e, target);
    }
    uint32_t v0() const { return (uint32_t)e.cpu.gpr[2].lo; }
    uint64_t v0_64() const { return e.cpu.gpr[2].lo; }
    uint64_t v1_64() const { return e.cpu.gpr[3].lo; }
    float f0() const { return e.cpu.fpr[0]; }

    // Game memory by address (RAM and scratchpad directly; anything else through Memory).
    uint8_t* ptr(uint32_t a) const {
        if (a < RAM_SIZE) return e.mem.ram.data() + a;
        if (a - SPR_BASE < SPR_SIZE) return &e.mem.spr[a - SPR_BASE];
        return e.mem.ptr(a);
    }
    template <class T> T rd(uint32_t a) const {
        static_assert(sizeof(T) == 1 || sizeof(T) == 2 || sizeof(T) == 4 || sizeof(T) == 8);
        T v;
        if (uint8_t* p = ptr(a)) { std::memcpy(&v, p, sizeof v); return v; }
        uint64_t raw = sizeof(T) == 1 ? e.mem.read8(a) : sizeof(T) == 2 ? e.mem.read16(a) : sizeof(T) == 4 ? e.mem.read32(a) : e.mem.read64(a);
        std::memcpy(&v, &raw, sizeof v);   // (little-endian: the low bytes)
        return v;
    }
    template <class T> void wr(uint32_t a, T v) const {
        static_assert(sizeof(T) == 1 || sizeof(T) == 2 || sizeof(T) == 4 || sizeof(T) == 8);
        if (uint8_t* p = ptr(a)) { std::memcpy(p, &v, sizeof v); return; }
        uint64_t raw = 0;
        std::memcpy(&raw, &v, sizeof v);
        if constexpr (sizeof(T) == 1) e.mem.write8(a, (uint8_t)raw);
        else if constexpr (sizeof(T) == 2) e.mem.write16(a, (uint16_t)raw);
        else if constexpr (sizeof(T) == 4) e.mem.write32(a, (uint32_t)raw);
        else e.mem.write64(a, raw);
    }
    uint8_t u8(uint32_t a) const { return rd<uint8_t>(a); }
    uint16_t u16(uint32_t a) const { return rd<uint16_t>(a); }
    uint32_t u32(uint32_t a) const { return rd<uint32_t>(a); }
    int8_t s8(uint32_t a) const { return rd<int8_t>(a); }
    int16_t s16(uint32_t a) const { return rd<int16_t>(a); }
    int32_t s32(uint32_t a) const { return rd<int32_t>(a); }
    uint64_t u64(uint32_t a) const { return rd<uint64_t>(a); }
    float f32(uint32_t a) const { return rd<float>(a); }
    void w8(uint32_t a, uint8_t v) const { wr(a, v); }
    void w16(uint32_t a, uint16_t v) const { wr(a, v); }
    void w32(uint32_t a, uint32_t v) const { wr(a, v); }
    void w64(uint32_t a, uint64_t v) const { wr(a, v); }
    void wf32(uint32_t a, float v) const { wr(a, v); }
};

// Room on the game's stack (for what the original keeps in its stack frame and passes by
// address): sp goes down by n (rounded up to 16) while the Frame lives. at(off) = address.
struct Frame {
    Ctx& ctx;
    uint32_t size;
    Frame(Ctx& c, uint32_t n) : ctx(c), size((n + 15) & ~15u) { ctx.e.cpu.gpr[29].lo -= size; }
    ~Frame() { ctx.e.cpu.gpr[29].lo += size; }
    uint32_t at(uint32_t off) const { return (uint32_t)ctx.e.cpu.gpr[29].lo + off; }
    Frame(const Frame&) = delete;
    Frame& operator=(const Frame&) = delete;
};

using Fn = void (*)(Ctx&);

struct Decomp {
    uint32_t entry;          // in the executable (overlay functions come later, by stage map)
    const char* name;
    uint32_t returns;        // Returns flags
    Fn fn;
    // Check mode counters.
    uint64_t calls = 0, checked = 0, passed = 0, failed = 0, inconclusive = 0;
    bool skip = false;       // (MGO_DECOMP_ONLY names others)
    uint64_t rerun = 0;      // (checks whose original ran again past the instruction budget)
    uint64_t deferred = 0;   // (checks that followed the original through its syscalls)
};

// All registered functions (filled by DECOMP() before main runs).
Decomp* registry(uint32_t* count);
const Decomp* find(uint32_t entry);
Decomp* find_mut(uint32_t entry);

struct Reg {
    Reg(uint32_t entry, const char* name, uint32_t returns, Fn fn);
};

// Check mode (called by the recompiled code's dispatch in interp.cpp).
uint32_t check_calls();                        // MGO_DECOMP_CHECK (0: off)
bool check_begin(Emu& e, Decomp& d);           // counts the call; true: check this one (state saved)
void check_end(Emu& e, Decomp& d, bool ref_ok);   // after the original ran: run ours, compare, keep the original's
// After the original stopped short of returning without touching hardware (the instruction
// budget: the next device event): the state where it stopped is kept for the game, and for
// the comparison run_original runs it again from the start with no budget.
void check_retry(Emu& e, Decomp& d, bool (*run_original)(Emu&, void*), void* arg);

// Deferred checks: the original stopped at a syscall (the recompiled code leaves them to the
// interpreter). The game goes on as it would; while the check is open (g_deferred) ee_run
// runs one instruction at a time and calls deferred_step after each, which records the
// thread's syscalls and, when the original returns on the same thread with nothing else in
// between (no interrupt, thread switch or DMA), runs the decompiled function from the saved
// state with those syscalls replayed (syscall_hook) and compares.
extern bool g_deferred;
bool at_syscall(Emu& e);              // the instruction at pc is a syscall
void check_defer(Emu& e, Decomp& d);  // instead of check_end: follow the original to its return
                                      // (also when a budget rerun stops short)
void deferred_step(Emu& e);
bool syscall_hook(Emu& e);            // Kernel::syscall: true when it was replayed (don't run it)

}  // namespace decomp

// DECOMP(0x00123150, Stage_NameHash, RET_V0) { ... ctx.arg(0) ... ctx.ret(h); }
#define DECOMP(addr, name, returns)                                                                   \
    static void decomp_##name(::decomp::Ctx& ctx);                                                    \
    static ::decomp::Reg decomp_reg_##name(addr, #name, ::decomp::returns, decomp_##name);           \
    static void decomp_##name([[maybe_unused]] ::decomp::Ctx& ctx)

struct Hle;
void decomp_install(Hle& h);   // --decomp: every registered function runs instead of the original
void decomp_report();          // counters at the end of a run (check mode)
struct Emu;
void decomp_feed(Emu& e);      // MGO_DECOMP_FEED (check mode, after --load-state): see decomp.cpp
