// Decompiled functions: registry, --decomp (run them instead of the original) and check mode
// (run both and compare; the recompiler's side is in interp.cpp). See decomp.h.
#include "decomp.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "../hle.h"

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
    Cpu c0, c1;
    std::vector<uint8_t> ram0, ram1;
    uint8_t spr0[SPR_SIZE], spr1[SPR_SIZE];
    uint32_t ra0 = 0, sp0 = 0;
    uint64_t steps0 = 0;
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

const char* reg_name(int r) {
    static const char* n[32] = {"zero", "at", "v0", "v1", "a0", "a1", "a2", "a3", "t0", "t1", "t2", "t3", "t4", "t5", "t6", "t7",
                                "s0", "s1", "s2", "s3", "s4", "s5", "s6", "s7", "t8", "t9", "k0", "k1", "gp", "sp", "fp", "ra"};
    return n[r];
}
}  // namespace

uint32_t check_calls() {
    static int init = -1;
    if (init < 0) {
        const char* v = std::getenv("MGO_DECOMP_CHECK");
        chk().every_first = v ? (uint32_t)std::strtoul(v, nullptr, 10) : 0;
        init = 1;
    }
    return chk().every_first;
}

bool check_begin(Emu& e, Decomp& d) {
    Check& k = chk();
    d.calls++;
    if (k.active || !k.every_first) return false;
    if (d.calls > k.every_first && d.calls % 1000) return false;
    k.active = true;
    k.c0 = e.cpu;
    k.ra0 = e.cpu.r32(31);
    k.sp0 = e.cpu.r32(29);
    k.steps0 = e.steps;
    k.ram0.assign(e.mem.ram.begin(), e.mem.ram.end());
    std::memcpy(k.spr0, e.mem.spr, SPR_SIZE);
    return true;
}

void check_end(Emu& e, Decomp& d, bool ref_ok) {
    Check& k = chk();
    k.active = false;
    if (!ref_ok || e.cpu.pc != k.ra0) {   // (the original stopped: a syscall, hardware, code that isn't recompiled)
        d.inconclusive++;
        return;
    }
    // The original's results, then the same call with this function.
    k.c1 = e.cpu;
    k.ram1.assign(e.mem.ram.begin(), e.mem.ram.end());
    std::memcpy(k.spr1, e.mem.spr, SPR_SIZE);
    const uint64_t steps1 = e.steps;
    restore(e.mem.ram.data(), k.ram0.data(), RAM_SIZE);
    std::memcpy(e.mem.spr, k.spr0, SPR_SIZE);
    e.cpu = k.c0;
    Ctx ctx{e};
    d.fn(ctx);
    e.cpu.pc = k.ra0;

    // What the caller can see.
    char why[512];
    int n = 0;
    auto add = [&](const char* fmt, auto... a) {
        if (n < (int)sizeof why - 64) n += std::snprintf(why + n, sizeof why - n, fmt, a...);
    };
    const Cpu& a = k.c1;   // the original
    const Cpu& b = e.cpu;  // ours
    auto cmp_gpr = [&](int r) {
        if (a.gpr[r].lo != b.gpr[r].lo || a.gpr[r].hi != b.gpr[r].hi)
            add(" %s %016llX/%016llX", reg_name(r), (unsigned long long)a.gpr[r].lo, (unsigned long long)b.gpr[r].lo);
    };
    if (d.returns & RET_V0) cmp_gpr(2);
    if (d.returns & RET_V1) cmp_gpr(3);
    if ((d.returns & RET_F0) && std::memcmp(&a.fpr[0], &b.fpr[0], 4)) add(" f0 %g/%g", a.fpr[0], b.fpr[0]);
    for (int r : {16, 17, 18, 19, 20, 21, 22, 23, 28, 29, 30}) cmp_gpr(r);
    for (int f = 20; f < 32; f++)
        if (std::memcmp(&a.fpr[f], &b.fpr[f], 4)) add(" f%d", f);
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
    // The game goes on with the original's results.
    restore(e.mem.ram.data(), k.ram1.data(), RAM_SIZE);
    std::memcpy(e.mem.spr, k.spr1, SPR_SIZE);
    e.cpu = k.c1;
    e.steps = steps1;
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

void decomp_report() {
    uint32_t n = 0;
    decomp::Decomp* all = decomp::registry(&n);
    bool any = false;
    for (uint32_t i = 0; i < n; i++) any |= all[i].checked || all[i].inconclusive;
    if (!any) return;
    std::printf("  decompiled functions checked against the original (MGO_DECOMP_CHECK):\n");
    for (uint32_t i = 0; i < n; i++) {
        const decomp::Decomp& d = all[i];
        std::printf("    %-28s 0x%08X: %llu calls, %llu checked: %llu same, %llu differ, %llu inconclusive\n", d.name, d.entry,
                    (unsigned long long)d.calls, (unsigned long long)d.checked, (unsigned long long)d.passed,
                    (unsigned long long)d.failed, (unsigned long long)d.inconclusive);
    }
}
