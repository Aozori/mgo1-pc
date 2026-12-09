// Decompiled functions: registry, --decomp (run them instead of the original) and check mode
// (run both and compare; the recompiler's side is in interp.cpp). See decomp.h.
#include "decomp.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "../devices.h"
#include "../hle.h"
#include "../kernel.h"

namespace decomp {

namespace {
std::vector<Decomp>& list() {
    static std::vector<Decomp> v;   // (filled by static constructors, so created on first use)
    return v;
}
}  // namespace

Reg::Reg(uint32_t entry, const char* name, uint32_t returns, Fn fn) {
    Decomp d;
    d.entry = entry;
    d.name = name;
    d.returns = returns;
    d.fn = fn;
    list().push_back(d);
}

Decomp* registry(uint32_t* count) {
    *count = (uint32_t)list().size();
    return list().data();
}

Decomp* find_mut(uint32_t entry) {
    for (Decomp& d : list())
        if (d.entry == entry) return &d;
    return nullptr;
}

const Decomp* find(uint32_t entry) { return find_mut(entry); }

// ---------------------------------------------------------------------------------------------
// Check mode. The caller (interp.cpp) runs the original between check_begin and check_end.
namespace {
struct Check {
    uint32_t every_first = 0;              // MGO_DECOMP_CHECK=N: the first N calls of each function
    bool active = false;                   // (a check in progress: none inside another)
    bool ours = false;                     // (the decompiled function is running in a check)
    uint64_t limit = 0;                    // (then: where e.steps must stay below, the original's end)
    Cpu c0, c1, c2;
    Vu0 u0, u1, u2;                        // (VU0's registers and memory: not the CPU's, saved with it)
    std::vector<uint8_t> ram0, ram1, ram2;
    uint8_t spr0[SPR_SIZE], spr1[SPR_SIZE], spr2[SPR_SIZE];
    uint32_t ra0 = 0, sp0 = 0;
    uint64_t steps0 = 0, steps2 = 0;
    int64_t stray = 0;                     // (a syscall the decompiled function made in a plain check)
    bool strayed = false;
};
Check& chk() {
    static Check c;
    return c;
}

// dst = src, copying only the 4 KB pages that differ (most of RAM is write-protected code
// pages or untouched: no copy, no write faults).
void restore(uint8_t* dst, const uint8_t* src, size_t n) {
    for (size_t o = 0; o < n; o += 4096) {
        const size_t k = n - o < 4096 ? n - o : 4096;
        if (std::memcmp(dst + o, src + o, k)) std::memcpy(dst + o, src + o, k);
    }
}

// A call from the decompiled function that didn't return within the original's instruction
// count (check mode): the check stops there.
struct Abort {
    uint32_t target;
};

// The syscalls of a deferred check: the original's (number, arguments, results), replayed to
// the decompiled function in order.
struct SyscallRec {
    uint64_t num, a[4], r0 = 0, r1 = 0;
    uint64_t hw0 = 0;            // (hardware accesses before it: the kernel's own don't count)
    bool done = false, counted = false;
    std::vector<std::pair<uint32_t, std::vector<uint8_t>>> out;   // (what it wrote for its caller)
};
struct Deferred {
    Decomp* d = nullptr;
    int thread = 0;
    size_t irqs = 0, frames = 0;   // (the kernel's handler / user-syscall depth at the call)
    uint64_t dma = 0;
    uint64_t hw = 0;   // (hardware accesses outside its syscalls: none allowed)
    std::vector<SyscallRec> recs;
    bool replaying = false;
    size_t pos = 0;
    std::string error;   // (a replay that didn't match)
    // A syscall that switched threads ends the comparison there: the decompiled function is
    // stopped when it makes it, and memory is compared with the original's at that point.
    size_t cut_at = SIZE_MAX;
    bool cut_reached = false;
};
Deferred& dfr() {
    static Deferred x;
    return x;
}
// The arguments a syscall reads (the others are whatever the caller left: not compared).
int syscall_args(int64_t num) {
    switch (num < 0 ? -num : num) {
        case 0x23: case 0x24: case 0x2F: case 0x32: return 0;   // ExitThread, ExitDeleteThread, GetThreadId, SleepThread
        case 0x14: case 0x15: case 0x16: case 0x17:                 // En/DisableIntc, En/DisableDmac
        case 0x20: case 0x21: case 0x25: case 0x2B:                 // Create/DeleteThread, TerminateThread, RotateThreadReadyQueue
        case 0x33: case 0x34:                                       // (i)WakeupThread
        case 0x40: case 0x41: case 0x42: case 0x43: case 0x44: case 0x45: case 0x46:   // semaphores
        case 0x64: return 1;                                        // FlushCache
        case 0x22: case 0x29: case 0x2A: case 0x30: case 0x47: return 2;   // StartThread, (i)ChangeThreadPriority, ReferThreadStatus, ReferSemaStatus
        default: return 4;
    }
}

// The memory a syscall writes for its caller (a status block, a setting): kept with its results
// and written again when it's replayed.
struct Span {
    uint32_t addr, size;
};
int syscall_out(int64_t num, const uint64_t a[4], Span out[2]) {
    const uint32_t a0 = (uint32_t)a[0], a1 = (uint32_t)a[1];
    switch (num) {
        case 0x30: case -0x31: out[0] = {a1, 0x30}; return 1;   // (i)ReferThreadStatus
        case 0x47: case -0x48: out[0] = {a1, 0x18}; return 1;   // (i)ReferSemaStatus
        case 0x4B: out[0] = {a0, 4}; return 1;                  // GetOsdConfigParam
        case 0x4C: case 0x4D: out[0] = {a0, 4}; out[1] = {a1, 4}; return 2;   // GetGsH/VParam
        case 0x6F: out[0] = {a0, a1}; return 1;   // GetOsdConfigParam2
        default: return 0;
    }
}

uint64_t hw_accesses(Emu& e) { return e.mem.hw_reads + e.mem.hw_writes; }

uint64_t dma_transfers(Emu& e) {
    uint64_t n = 0;
    for (const DmaChannel& ch : e.dev->dma) n += ch.transfers;
    return n;
}

const char* reg_name(int r) {
    static const char* n[32] = {"zero", "at", "v0", "v1", "a0", "a1", "a2", "a3", "t0", "t1", "t2", "t3", "t4", "t5", "t6", "t7",
                                "s0", "s1", "s2", "s3", "s4", "s5", "s6", "s7", "t8", "t9", "k0", "k1", "gp", "sp", "fp", "ra"};
    return n[r];
}
}  // namespace

// Ctx::call. In a check, the callees of the decompiled function must finish within the
// instructions the original took in all (its callees were part of them): nothing it runs
// can then reach a device event the original didn't, and the state goes back after.
void call_game(Emu& e, uint32_t target) {
    Check& k = chk();
    const uint64_t ra = e.cpu.gpr[31].lo;
    const uint32_t pc = e.cpu.pc;   // (the function's entry: an HLE hook returns to ra from there)
    // (In a check, no device syncs: what they'd change isn't restored after.)
    const bool ok = ee_call(e, target, k.ours ? k.limit : UINT64_MAX, !k.ours);
    e.cpu.gpr[31].lo = ra;
    if (ok) e.cpu.pc = pc;
    if (!ok && k.ours) throw Abort{target};
}

uint32_t check_calls() {
    static int init = -1;
    if (init < 0) {
        const char* v = std::getenv("MGO_DECOMP_CHECK");
        chk().every_first = v ? (uint32_t)std::strtoul(v, nullptr, 10) : 0;
        init = 1;
        // MGO_DECOMP_ONLY=name,0xADDRESS,...: check only these.
        if (const char* only = std::getenv("MGO_DECOMP_ONLY"); only && *only) {
            const std::string names = std::string(",") + only + ",";
            for (Decomp& d : list()) {
                char addr[16];
                std::snprintf(addr, sizeof addr, "0x%08X", d.entry);
                d.skip = names.find("," + std::string(d.name) + ",") == std::string::npos &&
                         names.find("," + std::string(addr) + ",") == std::string::npos;
            }
        }
    }
    return chk().every_first;
}

bool g_feed_pending = false;   // MGO_DECOMP_FEED: run at the next entry (decomp_feed)
void run_feed(Emu& e);

bool check_begin(Emu& e, Decomp& d) {
    Check& k = chk();
    if (g_feed_pending && !k.active) run_feed(e);
    d.calls++;
    if (k.active || !k.every_first || d.skip) return false;   // (calls inside another check don't use up the first N)
    if (d.checked + d.inconclusive >= k.every_first && d.calls % 1000) return false;
    k.active = true;
    k.c0 = e.cpu;
    k.u0 = e.vu0;
    k.ra0 = e.cpu.r32(31);
    k.sp0 = e.cpu.r32(29);
    k.steps0 = e.steps;
    k.ram0.assign(e.mem.ram.begin(), e.mem.ram.end());
    std::memcpy(k.spr0, e.mem.spr, SPR_SIZE);
    return true;
}

namespace {
// The original has run from the saved state and returned: its results, then the same call
// with this function, compared. Leaves ours's state.
void compare(Emu& e, Decomp& d, bool cut = false) {
    Check& k = chk();
    // (Still active while this function runs: its callees' own checks would overwrite what's saved.)
    k.c1 = e.cpu;
    k.u1 = e.vu0;
    k.ram1.assign(e.mem.ram.begin(), e.mem.ram.end());
    std::memcpy(k.spr1, e.mem.spr, SPR_SIZE);
    const uint64_t steps1 = e.steps;
    restore(e.mem.ram.data(), k.ram0.data(), RAM_SIZE);
    std::memcpy(e.mem.spr, k.spr0, SPR_SIZE);
    e.cpu = k.c0;
    e.vu0 = k.u0;
    e.steps = k.steps0;
    Ctx ctx{e};
    k.ours = true;
    k.limit = steps1;
    uint32_t aborted = 0;
    bool halted = false;
    const uint64_t hw0 = hw_accesses(e);
    try {
        d.fn(ctx);
    } catch (const Abort& a) {
        aborted = a.target ? a.target : 1;
        halted = e.halted;
    }
    const uint64_t hw = hw_accesses(e) - hw0;
    Deferred& df = dfr();
    const bool reached = df.replaying && df.cut_reached;
    const bool strayed = k.strayed;
    if (strayed) {   // (stopped at a syscall the original didn't make: not run)
        e.halted = false;
        k.strayed = false;
    }
    if (reached) {   // (stopped at the cut, as it should)
        e.halted = false;
        aborted = 0;
    }
    k.ours = false;
    e.cpu.pc = k.ra0;

    // What the caller can see.
    char why[512];
    int n = 0;
    auto add = [&](const char* fmt, auto... a) {
        if (n < (int)sizeof why - 64) n += std::snprintf(why + n, sizeof why - n, fmt, a...);
    };
    if (strayed) add(" made syscall %d, the original made none", (int)k.stray);
    else if (aborted) add(" its call to 0x%08X %s", aborted, halted ? "stopped the emulator" : "ran past the original's instruction count");
    if (hw) add(" touched hardware registers (%llu accesses) the original didn't", (unsigned long long)hw);
    if (df.replaying) {
        if (!df.error.empty()) add(" %s", df.error.c_str());
        else if (cut && !reached) add(" didn't make the original's syscall %zu (where its thread switched)", df.cut_at);
        else if (!cut && df.pos != df.recs.size()) add(" %zu syscalls of the original's not made", df.recs.size() - df.pos);
    }
    const Cpu& a = k.c1;   // the original
    const Cpu& b = e.cpu;  // ours
    auto cmp_gpr = [&](int r) {
        if (a.gpr[r].lo != b.gpr[r].lo || a.gpr[r].hi != b.gpr[r].hi)
            add(" %s %016llX/%016llX", reg_name(r), (unsigned long long)a.gpr[r].lo, (unsigned long long)b.gpr[r].lo);
    };
    if (!cut) {   // (at a cut both are in the middle: memory only)
        if (d.returns & RET_V0) cmp_gpr(2);
        if (d.returns & RET_V1) cmp_gpr(3);
        if ((d.returns & RET_F0) && std::memcmp(&a.fpr[0], &b.fpr[0], 4)) add(" f0 %g/%g", a.fpr[0], b.fpr[0]);
        for (int r : {16, 17, 18, 19, 20, 21, 22, 23, 28, 29, 30}) cmp_gpr(r);
        for (int f = 20; f < 32; f++)
            if (std::memcmp(&a.fpr[f], &b.fpr[f], 4)) add(" f%d", f);
        if (std::memcmp(&k.u1, &e.vu0, sizeof(Vu0))) add(" VU0 state");
    }
    // Memory, but the callee's stack frame (below sp at the call).
    const uint32_t frame_lo = k.sp0 - 0x10000, frame_hi = k.sp0;
    int diffs = 0;
    for (uint32_t o = 0; o < RAM_SIZE; o += 4096) {
        if (!std::memcmp(k.ram1.data() + o, e.mem.ram.data() + o, 4096)) continue;
        for (uint32_t x = o; x < o + 4096; x++) {
            if (k.ram1[x] == e.mem.ram[x] || (x >= frame_lo && x < frame_hi)) continue;
            if (diffs++ < 4) add(" [%08X] %02X/%02X", x, k.ram1[x], e.mem.ram[x]);
        }
    }
    for (uint32_t x = 0; x < SPR_SIZE; x++) {
        const uint32_t va = SPR_BASE + x;
        if (k.spr1[x] == e.mem.spr[x] || (va >= frame_lo && va < frame_hi)) continue;
        if (diffs++ < 4) add(" [%08X] %02X/%02X", va, k.spr1[x], e.mem.spr[x]);
    }
    if (diffs > 4) add(" (%d bytes differ)", diffs);
    d.checked++;
    if (n) {
        d.failed++;
        if (d.failed <= 5)
            std::printf("decomp check: %s (0x%08X) call %llu differs (original/ours):%s\n", d.name, d.entry,
                        (unsigned long long)d.calls, why);
    } else {
        d.passed++;
    }
}
}  // namespace

void check_end(Emu& e, Decomp& d, bool ref_ok) {
    Check& k = chk();
    if (!ref_ok || e.cpu.pc != k.ra0) {   // (the original stopped: a syscall, hardware, code that isn't recompiled)
        d.inconclusive++;
        k.active = false;
        return;
    }
    compare(e, d);
    // The game goes on with the original's results.
    restore(e.mem.ram.data(), k.ram1.data(), RAM_SIZE);
    std::memcpy(e.mem.spr, k.spr1, SPR_SIZE);
    e.cpu = k.c1;
    e.vu0 = k.u1;
    e.steps = k.limit;   // (the original's end)
    k.active = false;
}

void check_retry(Emu& e, Decomp& d, bool (*run_original)(Emu&, void*), void* arg) {
    Check& k = chk();
    // Where the original stopped: the game goes on from there, whatever the outcome.
    k.c2 = e.cpu;
    k.u2 = e.vu0;
    k.ram2.assign(e.mem.ram.begin(), e.mem.ram.end());
    std::memcpy(k.spr2, e.mem.spr, SPR_SIZE);
    k.steps2 = e.steps;
    restore(e.mem.ram.data(), k.ram0.data(), RAM_SIZE);
    std::memcpy(e.mem.spr, k.spr0, SPR_SIZE);
    e.cpu = k.c0;
    e.vu0 = k.u0;
    e.steps = k.steps0;
    const bool ok = run_original(e, arg) && e.cpu.pc == k.ra0;
    if (ok) {
        d.rerun++;
        compare(e, d);
    }
    restore(e.mem.ram.data(), k.ram2.data(), RAM_SIZE);
    std::memcpy(e.mem.spr, k.spr2, SPR_SIZE);
    e.cpu = k.c2;
    e.vu0 = k.u2;
    e.steps = k.steps2;
    if (ok) {
        k.active = false;
        return;
    }
    // (It stopped again, at a syscall say: followed as the game goes on from where the
    // budgeted run stopped, as a deferred check.)
    check_defer(e, d);
}

bool g_deferred = false;

bool at_syscall(Emu& e) {
    const uint32_t pc = e.cpu.pc;
    if (pc & 3 || e.cpu.branch_pending) return false;
    const uint32_t w = e.mem.read32(pc);
    return (w & 0xFC00003F) == 0x0000000C;
}

void check_defer(Emu& e, Decomp& d) {
    Deferred& df = dfr();
    df.d = &d;
    df.thread = e.kernel->current;
    df.irqs = e.kernel->irq_frames.size();
    df.frames = e.kernel->syscall_frames.size();
    df.dma = dma_transfers(e);
    df.hw = hw_accesses(e);
    df.recs.clear();
    df.error.clear();
    df.pos = 0;
    df.cut_at = SIZE_MAX;
    df.cut_reached = false;
    g_deferred = true;   // (chk().active stays set: no other check meanwhile)
}

// A check left open by a call that was cut short (MGO_DECOMP_FEED): dropped.
void check_drop() {
    Check& k = chk();
    g_deferred = false;
    k.active = false;
    k.ours = false;
}

void deferred_step(Emu& e) {
    Deferred& df = dfr();
    Check& k = chk();
    Decomp& d = *df.d;
    auto give_up = [&] {
        d.inconclusive++;
        g_deferred = false;
        k.active = false;
    };
    if (!df.recs.empty() && !df.recs.back().counted) {   // (the syscall just made: the kernel's accesses)
        df.hw += hw_accesses(e) - df.recs.back().hw0;
        df.recs.back().counted = true;
    }
    if (e.halted || e.kernel->irq_frames.size() != df.irqs || e.kernel->syscall_frames.size() != df.frames ||
        dma_transfers(e) != df.dma || hw_accesses(e) != df.hw || e.steps - k.steps0 > 20000000)
        return give_up();
    if (e.kernel->current != df.thread) {
        // Its syscall switched threads (a semaphore woke a higher-priority one): compared up to
        // there, and the game goes on from here.
        if (df.recs.empty() || df.recs.back().done) return give_up();   // (not its syscall)
        df.cut_at = df.recs.size() - 1;
        g_deferred = false;
        d.deferred++;
        df.replaying = true;
        compare(e, d, true);
        df.replaying = false;
        restore(e.mem.ram.data(), k.ram1.data(), RAM_SIZE);
        std::memcpy(e.mem.spr, k.spr1, SPR_SIZE);
        e.cpu = k.c1;
        e.vu0 = k.u1;
        e.steps = k.limit;
        k.active = false;
        return;
    }
    if (!df.recs.empty() && !df.recs.back().done) {   // (the syscall just made: its results)
        df.recs.back().r0 = e.cpu.gpr[2].lo;
        df.recs.back().r1 = e.cpu.gpr[3].lo;
        df.recs.back().done = true;
        Span sp[2];
        for (int i = 0, n = syscall_out((int64_t)df.recs.back().num, df.recs.back().a, sp); i < n; i++) {
            std::vector<uint8_t> b(sp[i].size);
            for (uint32_t j = 0; j < sp[i].size; j++) b[j] = e.mem.read8(sp[i].addr + j);
            df.recs.back().out.emplace_back(sp[i].addr, std::move(b));
        }
    }
    if (e.cpu.pc != k.ra0 || e.cpu.r32(29) != k.sp0 || e.cpu.branch_pending) return;
    // The original has returned: compare, with its syscalls replayed.
    g_deferred = false;
    d.deferred++;
    df.replaying = true;
    check_end(e, d, true);
    df.replaying = false;
}

bool syscall_hook(Emu& e) {
    Deferred& df = dfr();
    if (chk().ours && !df.replaying) {   // (a plain check: the original made none, so it isn't run)
        Check& k = chk();
        k.stray = (int64_t)(int32_t)e.cpu.gpr[3].lo;
        k.strayed = true;
        e.halted = true;
        return true;
    }
    if (df.replaying && chk().ours) {
        const uint64_t num = e.cpu.gpr[3].lo, a[4] = {e.cpu.gpr[4].lo, e.cpu.gpr[5].lo, e.cpu.gpr[6].lo, e.cpu.gpr[7].lo};
        char m[160] = "";
        if (df.pos >= df.recs.size()) {
            std::snprintf(m, sizeof m, "made syscall %d the original didn't", (int)(int32_t)num);
        } else {
            const SyscallRec& r = df.recs[df.pos];
            if (r.num != num || std::memcmp(r.a, a, sizeof a[0] * syscall_args((int64_t)num)))
                std::snprintf(m, sizeof m, "syscall %zu: %d(%llX, %llX, %llX, %llX), the original's %d(%llX, %llX, %llX, %llX)", df.pos,
                              (int)(int32_t)num, (unsigned long long)a[0], (unsigned long long)a[1], (unsigned long long)a[2],
                              (unsigned long long)a[3], (int)(int32_t)r.num, (unsigned long long)r.a[0], (unsigned long long)r.a[1],
                              (unsigned long long)r.a[2], (unsigned long long)r.a[3]);
            e.cpu.gpr[2].lo = r.r0;
            e.cpu.gpr[3].lo = r.r1;
            for (const auto& [addr, b] : r.out)
                for (size_t j = 0; j < b.size(); j++) e.mem.write8(addr + (uint32_t)j, b[j]);
        }
        if (*m && df.error.empty()) df.error = m;
        if (df.pos == df.cut_at) {   // (where the original's thread switched: ours stops here)
            df.cut_reached = true;
            e.halted = true;
        }
        df.pos++;
        return true;   // (pc is already past it)
    }
    if (g_deferred && e.kernel->current == df.thread && e.kernel->irq_frames.size() == df.irqs &&
        e.kernel->syscall_frames.size() == df.frames) {
        SyscallRec r;
        r.num = e.cpu.gpr[3].lo;
        r.hw0 = hw_accesses(e);
        for (int i = 0; i < 4; i++) r.a[i] = e.cpu.gpr[4 + i].lo;
        df.recs.push_back(r);
    }
    return false;
}

}  // namespace decomp

void decomp_install(Hle& h) {
    uint32_t n = 0;
    decomp::Decomp* all = decomp::registry(&n);
    for (uint32_t i = 0; i < n; i++) {
        decomp::Decomp* d = &all[i];
        h.install(d->entry, std::string("decomp:") + d->name, [d](Emu& e) {
            d->calls++;
            decomp::Ctx ctx{e};
            d->fn(ctx);
        });
    }
    std::printf("decomp: %u functions run as decompiled code\n", n);
}

// MGO_DECOMP_FEED=FN:ID:FILE[;FN:ID:FILE...] (hex FN and ID; check mode, after --load-state):
// for resources the runs never load (a match stage's, say), each file is copied into RAM at
// 0x01800000 and FN called with (that address, ID), as the cache calls a resource kind's load
// handler, so a check compares the decompiled handler with the original on it. RAM, the
// scratchpad, the registers and the instruction count go back after each: the run goes on as
// if nothing had happened. The files are the user's (extracted from their disc), not the
// repository's. The calls are made at the first entry of a decompiled function after the
// state is loaded (check_begin), so that a thread is running: in a saved state every thread
// may be waiting, and a call with the devices stopped would idle forever.
void decomp_feed(Emu&) {
    const char* spec = std::getenv("MGO_DECOMP_FEED");
    if (!spec || !*spec) return;
    if (!decomp::check_calls()) {
        std::printf("decomp feed: needs MGO_DECOMP_CHECK\n");
        return;
    }
    decomp::g_feed_pending = true;
}

namespace decomp {
void run_feed(Emu& e) {
    g_feed_pending = false;
    const char* spec = std::getenv("MGO_DECOMP_FEED");
    constexpr uint32_t AT = 0x01800000;
    std::string s = spec;
    for (size_t pos = 0; pos <= s.size();) {
        size_t end = s.find(';', pos);
        if (end == std::string::npos) end = s.size();
        const std::string item = s.substr(pos, end - pos);
        pos = end + 1;
        const size_t c1 = item.find(':'), c2 = c1 == std::string::npos ? c1 : item.find(':', c1 + 1);
        if (c2 == std::string::npos) continue;
        const uint32_t fn = (uint32_t)std::strtoul(item.substr(0, c1).c_str(), nullptr, 16);
        const uint32_t id = (uint32_t)std::strtoul(item.substr(c1 + 1, c2 - c1 - 1).c_str(), nullptr, 16);
        const std::string path = item.substr(c2 + 1);
        std::vector<uint8_t> data;
        if (FILE* f = std::fopen(path.c_str(), "rb")) {
            uint8_t buf[65536];
            for (size_t n; (n = std::fread(buf, 1, sizeof buf, f)) > 0;) data.insert(data.end(), buf, buf + n);
            std::fclose(f);
        }
        if (data.empty() || AT + data.size() > RAM_SIZE) {
            std::printf("decomp feed: can't use %s\n", path.c_str());
            continue;
        }
        const std::vector<uint8_t> ram(e.mem.ram.begin(), e.mem.ram.end()), spr(e.mem.spr, e.mem.spr + SPR_SIZE);
        const Cpu cpu = e.cpu;
        const uint64_t steps = e.steps;
        decomp::restore(e.mem.ram.data() + AT, data.data(), data.size());
        // Through `j fn; nop` just below: ee_run interprets the first instruction it's given,
        // and the check hooks the recompiled function's entry, reached by the jump.
        const uint32_t stub[2] = {0x08000000u | (fn >> 2 & 0x03FFFFFFu), 0};
        decomp::restore(e.mem.ram.data() + AT - 16, reinterpret_cast<const uint8_t*>(stub), sizeof stub);
        e.cpu.set32s(4, AT);
        e.cpu.set32s(5, id);
        // (A budget: a function that waits for an interrupt never returns with the devices
        // stopped. A check cut short is dropped, not counted.)
        const bool ok = ee_call(e, AT - 16, e.steps + 300000000, false);
        if (!ok) check_drop();
        std::printf("decomp feed: 0x%08X(%08X, %s): %s, v0 %08X, sp %08X\n", fn, id, path.c_str(), ok ? "returned" : "didn't return",
                    (uint32_t)e.cpu.gpr[2].lo, (uint32_t)e.cpu.gpr[29].lo);
        decomp::restore(e.mem.ram.data(), ram.data(), RAM_SIZE);
        std::memcpy(e.mem.spr, spr.data(), SPR_SIZE);
        e.cpu = cpu;
        e.steps = steps;
    }
    std::fflush(stdout);
}
}  // namespace decomp

void decomp_report() {
    uint32_t n = 0;
    decomp::Decomp* all = decomp::registry(&n);
    bool any = false;
    for (uint32_t i = 0; i < n; i++) any |= all[i].checked || all[i].inconclusive;
    if (!any) return;
    std::printf("  decompiled functions checked against the original (MGO_DECOMP_CHECK):\n");
    for (uint32_t i = 0; i < n; i++) {
        const decomp::Decomp& d = all[i];
        char rerun[96] = "";
        if (d.rerun && d.deferred)
            std::snprintf(rerun, sizeof rerun, " (%llu past the budget, %llu through syscalls)", (unsigned long long)d.rerun,
                          (unsigned long long)d.deferred);
        else if (d.rerun) std::snprintf(rerun, sizeof rerun, " (%llu past the budget)", (unsigned long long)d.rerun);
        else if (d.deferred) std::snprintf(rerun, sizeof rerun, " (%llu through syscalls)", (unsigned long long)d.deferred);
        std::printf("    %-28s 0x%08X: %llu calls, %llu checked%s: %llu same, %llu differ, %llu inconclusive\n", d.name, d.entry,
                    (unsigned long long)d.calls, (unsigned long long)d.checked, rerun, (unsigned long long)d.passed,
                    (unsigned long long)d.failed, (unsigned long long)d.inconclusive);
    }
}
