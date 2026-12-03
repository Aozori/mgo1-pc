// VU recompiler (see vu_jit.h). x86-64, Windows calling convention.
//
// Register use inside a block: rbx = Vu1*, r12 = tick at block entry, r13 =
// branch destination, r14 = data memory, r15 = constant table. The upper result
// is held in xmm0 while the lower op runs (inline lower code uses xmm1-xmm5).
#include "vu_jit.h"

#include <cstddef>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <memory>
#include <vector>

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include "vu1.h"
#include "x64_asm.h"

namespace {

using namespace x64;

constexpr uint8_t REV4[16] = {0, 8, 4, 12, 2, 10, 6, 14, 1, 9, 5, 13, 3, 11, 7, 15};

struct alignas(16) Consts {
    uint32_t exp[4], sign[4], fmaxb[4], abs[4], zero[4];
    float two31[4];
    float itof[4][4];
    float ftoi[4][4];
    uint32_t mask[16][4];     // dest field -> lane mask (x = lane 0 = dest bit 3)
    uint8_t rev8[256];        // lane-order zero bits | sign bits << 4 -> MAC
    uint8_t clipbits[64];     // (x,y,z > +w lanes) | (x,y,z < -w lanes) << 3 -> CLIP flags
    uint8_t sticky[256];      // zero lanes | sign lanes << 4 -> status sticky Z (0x40) / S (0x80, negative non-zero)
    uint8_t landst[256];      // MAC -> status Z/S bits and their sticky copies (st | st << 6)
};

Consts make_consts() {
    Consts c{};
    static const float itof[4] = {1.0f, 1.0f / 16, 1.0f / 4096, 1.0f / 32768};
    static const float ftoi[4] = {1.0f, 16.0f, 4096.0f, 32768.0f};
    for (int k = 0; k < 4; k++) {
        c.exp[k] = 0x7F800000u; c.sign[k] = 0x80000000u; c.fmaxb[k] = 0x7F7FFFFFu; c.abs[k] = 0x7FFFFFFFu;
        c.two31[k] = 2147483648.0f;
        for (int s = 0; s < 4; s++) { c.itof[s][k] = itof[s]; c.ftoi[s][k] = ftoi[s]; }
    }
    for (int dmask = 0; dmask < 16; dmask++)
        for (int k = 0; k < 4; k++) c.mask[dmask][k] = (dmask & (8 >> k)) ? 0xFFFFFFFFu : 0;
    for (int i = 0; i < 256; i++) c.rev8[i] = (uint8_t)(REV4[i & 15] | REV4[i >> 4] << 4);
    auto spread = [](int v) { return (v & 1) | ((v & 2) << 1) | ((v & 4) << 2); };   // lane bits 0-2 -> 0, 2, 4
    for (int i = 0; i < 64; i++) c.clipbits[i] = (uint8_t)(spread(i & 7) | spread(i >> 3) << 1);
    for (int i = 0; i < 256; i++) {
        int z = i & 15, sg = i >> 4;
        c.sticky[i] = (uint8_t)((z ? 0x40 : 0) | ((sg & ~z & 15) ? 0x80 : 0));
        int st = ((i & 0x0F) ? 1 : 0) | ((i & 0xF0) ? 2 : 0);
        c.landst[i] = (uint8_t)(st | st << 6);
    }
    return c;
}
const Consts K = make_consts();
#define KOFF(f) ((int32_t)offsetof(Consts, f))

// Upper ops the compiler knows (same decoding as exec_upper in vu1.cpp).
enum UpKind { U_NOP, U_ARITH, U_ITOF, U_FTOI, U_ABS, U_CLIP, U_OPM, U_HELPER };   // U_OPM: op 0 OPMULA, 1 OPMSUB
struct UpDec { UpKind k; int kind = 0, op = 0; bool acc = false; int sc = 0; };

UpDec decode_upper(uint32_t upper) {
    auto A = [](int kind, int op, bool acc) { UpDec d{U_ARITH}; d.kind = kind; d.op = op; d.acc = acc; return d; };
    // Kind: 0 ft, 1 broadcast, 2 Q, 3 I. Op: 0 add 1 sub 2 madd 3 msub 4 mul 5 max 6 min.
    uint32_t fn = upper & 63;
    if (fn < 0x3C) {
        if (fn < 0x1C) { static const int ops[7] = {0, 1, 2, 3, 5, 6, 4}; return A(1, ops[fn >> 2], false); }
        switch (fn) {
            case 0x1C: return A(2, 4, false);
            case 0x1D: return A(3, 5, false);
            case 0x1E: return A(3, 4, false);
            case 0x1F: return A(3, 6, false);
            case 0x20: return A(2, 0, false);
            case 0x21: return A(2, 2, false);
            case 0x22: return A(3, 0, false);
            case 0x23: return A(3, 2, false);
            case 0x24: return A(2, 1, false);
            case 0x25: return A(2, 3, false);
            case 0x26: return A(3, 1, false);
            case 0x27: return A(3, 3, false);
            case 0x28: return A(0, 0, false);
            case 0x29: return A(0, 2, false);
            case 0x2A: return A(0, 4, false);
            case 0x2B: return A(0, 5, false);
            case 0x2C: return A(0, 1, false);
            case 0x2D: return A(0, 3, false);
            case 0x2F: return A(0, 6, false);
            case 0x2E: { UpDec d{U_OPM}; d.op = 1; return d; }   // OPMSUB
            default: return UpDec{U_HELPER};   // unknown
        }
    }
    uint32_t op2 = (((upper >> 6) & 0x1F) << 2) | (upper & 3);
    if (op2 < 0x10) return A(1, (int)(op2 >> 2), true);
    switch (op2) {
        case 0x10: case 0x11: case 0x12: case 0x13: { UpDec d{U_ITOF}; d.sc = (int)(op2 & 3); return d; }
        case 0x14: case 0x15: case 0x16: case 0x17: { UpDec d{U_FTOI}; d.sc = (int)(op2 & 3); return d; }
        case 0x18: case 0x19: case 0x1A: case 0x1B: return A(1, 4, true);
        case 0x1C: return A(2, 4, true);
        case 0x1D: return UpDec{U_ABS};
        case 0x1E: return A(3, 4, true);
        case 0x1F: return UpDec{U_CLIP};
        case 0x20: return A(2, 0, true);
        case 0x21: return A(2, 2, true);
        case 0x22: return A(3, 0, true);
        case 0x23: return A(3, 2, true);
        case 0x24: return A(2, 1, true);
        case 0x25: return A(2, 3, true);
        case 0x26: return A(3, 1, true);
        case 0x27: return A(3, 3, true);
        case 0x28: return A(0, 0, true);
        case 0x29: return A(0, 2, true);
        case 0x2A: return A(0, 4, true);
        case 0x2C: return A(0, 1, true);
        case 0x2D: return A(0, 3, true);
        case 0x2B: case 0x2F: return UpDec{U_NOP};
        case 0x2E: { UpDec d{U_OPM}; d.op = 0; return d; }   // OPMULA
        default: return UpDec{U_HELPER};   // unknown
    }
}

bool is_branch(uint32_t lower) {
    uint32_t op = lower >> 25;
    return op == 0x20 || op == 0x21 || op == 0x24 || op == 0x25 || op == 0x28 || op == 0x29 || (op >= 0x2C && op <= 0x2F);
}

constexpr uint32_t MAX_PAIRS = 128;
constexpr int32_t SPILL = 32;    // [rsp+32]: xmm0 across a call
constexpr int32_t WR = 48;       // [rsp+48]: a Vu1::Write for upper ops left to the interpreter
constexpr int32_t XSAVE = 96;     // [rsp+96]: xmm6-xmm15 (callee-saved) used by the register cache
constexpr int32_t FRAME = 96 + 160;
static_assert(sizeof(Vu1::Write) <= FRAME - WR, "Write must fit the frame");
static_assert(sizeof(Vu1::Slot) == 16, "slot layout");

struct Block {
    void* fn = nullptr;
    uint32_t size = 0, pc0 = 0;   // code bytes, first pc (profiling map)
    uint32_t n = 0, gen = 0;
    bool interp = false;
    std::vector<uint32_t> src;   // lower, upper per pair this block was made from
};

struct Off {
    int32_t vf, vi, acc, q, i, status, mac, clip, clip_shadow, ring, tick, q_next, q_ready, q_pending, data_mem, pc;
    int32_t instructions, jit_pairs, code_gen;   // (counters a block adds its pairs to; code generation)
    int32_t runs, mapp;                          // VuJit::stats.runs, VuJit::mapp (from rdi)
};

}  // namespace

struct VuJit {
    Vu1& u;
    uint8_t* arena = nullptr;
    size_t size = 0, used = 0;
    std::vector<Block*> map;                       // by pc / 8
    // Earlier versions of the code at each pc (by pc / 8, newest last): games swap
    // microprograms in and out of the same addresses (MPG) many times a frame, so a block
    // that went stale often matches again a little later; it's taken back instead of
    // compiled again.
    static constexpr size_t MAX_ALTS = 8;
    std::vector<std::vector<Block*>> alts;
    std::vector<std::unique_ptr<Block>> blocks;
    Off o{};
    VuJitStats stats;
    // Blocks run inside one trampoline (vu_jit_new) that saves registers once and goes
    // from block to block: a block ends by jumping back to `back`, the trampoline looks
    // up the next pc in mapp and returns to C++ only for a missing / stale / interpreted
    // block, the end of the program (E-bit) or the step limit.
    Block** mapp = nullptr;                        // map.data()
    uint8_t* tramp = nullptr;                      // trampoline code (own buffer: not flushed)
    uint8_t* back = nullptr;                       // where a block jumps when done (eax = ended)
    int (*enter)(Vu1*, uint32_t*, VuJit*) = nullptr;

    explicit VuJit(Vu1& v) : u(v) {
        auto off = [&](const void* f) { return (int32_t)((const uint8_t*)f - (const uint8_t*)&u); };
        o.vf = off(&u.vf); o.vi = off(&u.vi); o.acc = off(&u.acc); o.q = off(&u.q); o.i = off(&u.i);
        o.status = off(&u.status); o.mac = off(&u.mac); o.clip = off(&u.clip); o.clip_shadow = off(&u.clip_shadow); o.ring = off(&u.ring); o.tick = off(&u.tick);
        o.q_next = off(&u.q_next); o.q_ready = off(&u.q_ready); o.q_pending = off(&u.q_pending);
        o.data_mem = off(&u.data_mem); o.pc = off(&u.pc);
        o.instructions = off(&u.instructions); o.jit_pairs = off(&u.jit_pairs); o.code_gen = off(&u.code_gen);
        o.runs = (int32_t)((const uint8_t*)&stats.runs - (const uint8_t*)this);
        o.mapp = (int32_t)((const uint8_t*)&mapp - (const uint8_t*)this);
    }

    void flush() {
        map.assign((u.code_mask + 1) / 8, nullptr);
        alts.assign(map.size(), {});
        mapp = map.data();
        blocks.clear();
        used = 0;
        stats.flushes++;
    }

    uint32_t word(uint32_t addr) const {
        uint32_t w;
        std::memcpy(&w, u.code_mem + (addr & u.code_mask), 4);
        return w;
    }

    bool still_valid(Block& b, uint32_t pc0) {
        for (size_t k = 0; k < b.src.size(); k++)
            if (word(pc0 + (uint32_t)k * 4) != b.src[k]) return false;
        b.gen = u.code_gen;
        return true;
    }

    Block* compile(uint32_t pc0);

    // The block to run at pc: the mapped one if the code is unchanged, else a kept version
    // that matches the code now there, else a new one.
    Block* find(uint32_t pc) {
        Block*& slot = map[pc >> 3];
        if (slot && (slot->gen == u.code_gen || still_valid(*slot, pc))) return slot;
        std::vector<Block*>& v = alts[pc >> 3];
        for (size_t k = v.size(); k-- > 0;) {
            if (!still_valid(*v[k], pc)) continue;
            Block* hit = v[k];
            if (slot) v[k] = slot;
            else v.erase(v.begin() + (ptrdiff_t)k);
            slot = hit;
            stats.reuses++;
            return hit;
        }
        return compile(pc);
    }
};

namespace {

struct Pair { uint32_t pc, lower, upper; bool ibit, ebit, br; };

// Emits one block. Returns false if it didn't fit (the caller flushes and retries).
struct Compiler {
    VuJit& j;
    Asm& a;
    const Off& o;
    uint32_t mask;
    std::vector<uint8_t> pushes;   // per pair: what lands 4 pairs later (1 MAC, 2 clip, 4 FSSET, 8 unknown)
    // MAC flag elimination. A dry run of the block records, per pair, whether
    // anything there may read MAC / status or reset the sticky bits (`observed`:
    // FS*/FM* lower ops, upper helpers other than CLIP, landings of FSSET or helper
    // results, and the first 4 pairs' landings of earlier results) and whether its
    // upper op sets the FMAC flags
    // (`flagop`). An op's MAC result is dead (`dead`) when the next flag op's result
    // lands inside the block with no observer from the pair after it up to that
    // landing: its MAC and status bits are overwritten unseen. Only its sticky
    // status bits (zero / sign, ORed in by every landing) still count, so a dead op
    // ORs them in at once instead of pushing a result to land 4 pairs later.
    std::vector<uint8_t> dead = {}, observed = {}, flagop = {};
    uint32_t cur = 0;   // pair being compiled
    void observe() { if (!observed.empty()) observed[cur] = 1; }

    Mem VF(uint32_t r, uint32_t lane = 0) const { return at(RBX, o.vf + (int32_t)(r * 16 + lane * 4)); }

    // Register cache: VF0-VF31 and ACC (index 32) live in xmm6-xmm15 within a block.
    // A register is loaded on first use; writes go to the cached copy (dirty) and
    // reach memory at eviction, before helpers that read VU registers (writeback),
    // and at the block's end. Helpers that may write them drop the cache
    // (invalidate). xmm0-xmm5 stay scratch, as before.
    int8_t creg[33] = {};     // cached in xmm creg[r] (or -1; set by cache_reset)
    bool cdirty[33] = {};
    int8_t owner[16] = {};    // register held by xmm k (or -1)
    uint32_t lru[16] = {};
    uint32_t clock = 0;
    uint16_t xused = 0;       // xmm6-xmm15 touched (saved in the prologue)
    void cache_reset() {
        for (int r = 0; r < 33; r++) { creg[r] = -1; cdirty[r] = false; }
        for (int k = 0; k < 16; k++) owner[k] = -1;
    }
    Mem RM(uint32_t r) const { return r == 32 ? at(RBX, o.acc) : VF(r); }
    int take(uint32_t r) {   // an xmm for r (not loaded)
        int x = -1;
        for (int k = 6; k < 16 && x < 0; k++) if (owner[k] < 0) x = k;
        if (x < 0) {
            x = 6;
            for (int k = 7; k < 16; k++) if (lru[k] < lru[x]) x = k;
            uint32_t old = (uint32_t)owner[x];
            if (cdirty[old]) a.movups(RM(old), x);
            creg[old] = -1; cdirty[old] = false;
        }
        owner[x] = (int8_t)r; creg[r] = (int8_t)x; cdirty[r] = false;
        lru[x] = ++clock;
        xused |= (uint16_t)(1u << x);
        return x;
    }
    int get(uint32_t r) {   // xmm holding r's current value
        if (creg[r] >= 0) { lru[creg[r]] = ++clock; return creg[r]; }
        int x = take(r);
        a.movups(x, RM(r));
        return x;
    }
    void put(uint32_t r, int src, uint32_t dest) {   // r.lanes(dest) = xmm src (src in xmm0-xmm3; uses xmm4/xmm5)
        if (!dest) return;
        int x;
        if (dest == 15) {
            x = creg[r] >= 0 ? creg[r] : take(r);
            a.movaps(x, src);
        } else {
            x = get(r);
            a.ps(0x28, 4, KM(KOFF(mask) + (int32_t)dest * 16));
            a.ps(0x55, 4, x);                                    // old & ~mask
            a.movaps(5, src);
            a.ps(0x54, 5, KM(KOFF(mask) + (int32_t)dest * 16));  // new & mask
            a.ps(0x56, 4, 5);
            a.movaps(x, 4);
        }
        cdirty[r] = true;
        lru[x] = ++clock;
    }
    void sync(uint32_t r) {   // memory up to date for r (stays cached)
        if (creg[r] >= 0 && cdirty[r]) { a.movups(RM(r), creg[r]); cdirty[r] = false; }
    }
    void writeback() { for (uint32_t r = 0; r < 33; r++) sync(r); }
    void invalidate() { writeback(); cache_reset(); }
    Mem VI(uint32_t r) const { return at(RBX, o.vi + (int32_t)(r * 2)); }
    static Mem KM(int32_t off) { return at(R15, off); }

    void store_tick(uint32_t k) { a.lea64(RAX, at(R12, (int32_t)k + 1)); a.mov64(at(RBX, o.tick), RAX); }

    // dst.lanes(dest) = xmm x (uses xmm4/xmm5, keeps x and every GPR).
    void store_masked(Mem dst, int x, uint32_t dest) {
        if (!dest) return;
        if (dest == 15) { a.movups(dst, x); return; }
        a.movups(5, dst);
        a.ps(0x28, 4, KM(KOFF(mask) + (int32_t)dest * 16));
        a.ps(0x55, 4, 5);                                    // old & ~mask
        a.movaps(5, x);
        a.ps(0x54, 5, KM(KOFF(mask) + (int32_t)dest * 16));  // new & mask
        a.ps(0x56, 4, 5);
        a.movups(dst, 4);
    }

    void slot_offset(uint32_t rel) {   // r9 = ring offset of the slot for tick (entry + rel)
        a.lea(R9, at(R12, (int32_t)rel));
        a.alui(4, R9, 7);
        a.shl(R9, 4);
    }

    // Vu1::apply_slot, generated (r9 = the slot's offset; uses rax, rcx, r8): MAC (and the
    // status Z/S bits), clip, then FSSET, in that order.
    void call_land() {
        a.mov(RAX, at(RBX, R9, o.ring));                 // has
        a.testi(RAX, 1);
        uint8_t* no_mac = a.jcc(C_E);
        a.mov(RCX, at(RBX, R9, o.ring + 4));
        a.mov(at(RBX, o.mac), RCX);
        a.movzx8r(RCX, RCX);                             // (MAC values are 8 bits)
        a.movzx8(RCX, at(R15, RCX, KOFF(landst)));
        a.mov(R8, at(RBX, o.status));
        a.alui(4, R8, 0xFC0);
        a.alu(0x09, R8, RCX);
        a.mov(at(RBX, o.status), R8);
        a.bind(no_mac);
        a.testi(RAX, 2);
        uint8_t* no_clip = a.jcc(C_E);
        a.mov(RCX, at(RBX, R9, o.ring + 8));
        a.mov(at(RBX, o.clip), RCX);
        a.bind(no_clip);
        a.testi(RAX, 4);
        uint8_t* no_fs = a.jcc(C_E);
        a.mov(R8, at(RBX, o.status));
        a.alui(4, R8, 0x3F);
        a.m(0, false, {0x0B}, R8, at(RBX, R9, o.ring + 12));   // or r8d, [slot.fsset]
        a.mov(at(RBX, o.status), R8);
        a.bind(no_fs);
        a.movi(at(RBX, R9, o.ring), 0);
    }

    // Results landing at pair k (tick entry + k + 1), as Vu1::run does before the pair.
    void land(uint32_t k) {
        if (k < 4) {   // may hold results from before this block
            observe();   // (unknown contents: may be an FSSET)
            slot_offset(k + 1);
            a.alumi8(7, at(RBX, R9, o.ring), 0);
            uint8_t* skip = a.jcc(C_E);
            call_land();
            a.bind(skip);
            return;
        }
        uint8_t what = pushes[k - 4];
        if (!what) return;
        slot_offset(k + 1);
        if (what & 0xC) observe();   // FSSET or a helper's result lands here
        if (what & ~3) { call_land(); return; }
        if (what & 2) {   // clip = slot.clip
            a.mov(RAX, at(RBX, R9, o.ring + 8));
            a.mov(at(RBX, o.clip), RAX);
            if (!(what & 1)) { a.movi(at(RBX, R9, o.ring), 0); return; }
        }
        // MAC: mac = slot.mac; status = sticky | st | st << 6; slot.has = 0 (MAC values are 8 bits).
        a.mov(RAX, at(RBX, R9, o.ring + 4));
        a.mov(at(RBX, o.mac), RAX);
        a.movzx8r(RAX, RAX);
        a.movzx8(RAX, at(R15, RAX, KOFF(landst)));
        a.mov(R8, at(RBX, o.status));
        a.alui(4, R8, 0xFC0);
        a.alu(0x09, R8, RAX);
        a.mov(at(RBX, o.status), R8);
        a.movi(at(RBX, R9, o.ring), 0);
    }

    void q_ready_check(uint32_t k) {   // Q lands when tick >= q_ready (read lazily: only Q readers look)
        a.cmp8i(at(RBX, o.q_pending), 0);
        uint8_t* j1 = a.jcc(C_E);
        a.lea64(RAX, at(R12, (int32_t)k + 1));
        a.cmp64(RAX, at(RBX, o.q_ready));
        uint8_t* j2 = a.jcc(C_B);
        a.mov(RAX, at(RBX, o.q_next));
        a.mov(at(RBX, o.q), RAX);
        a.mov8i(at(RBX, o.q_pending), 0);
        a.bind(j1);
        a.bind(j2);
    }

    void q_force() {   // WAITQ
        a.cmp8i(at(RBX, o.q_pending), 0);
        uint8_t* j1 = a.jcc(C_E);
        a.mov(RAX, at(RBX, o.q_next));
        a.mov(at(RBX, o.q), RAX);
        a.mov8i(at(RBX, o.q_pending), 0);
        a.bind(j1);
    }

    void clamp_xmm0() {   // non-finite -> +-FLT_MAX by sign: x -= (|x| > FLT_MAX bits) ? |x| - FLT_MAX bits : 0
        a.movaps(2, 0);
        a.ps(0x54, 2, KM(KOFF(abs)));      // |x| bits
        a.movaps(3, 2);
        a.pi(0x66, 3, KM(KOFF(fmaxb)));    // pcmpgtd: non-finite lanes
        a.pi(0xFA, 2, KM(KOFF(fmaxb)));    // psubd
        a.pi(0xDB, 2, 3);                  // pand
        a.pi(0xFA, 0, 2);                  // psubd
    }

    struct UpRes { int type = 0; int target = -1; uint32_t dest = 0; bool flags = false; };   // type 1: xmm0, 2: Write on the stack

    void call_upper(uint32_t k, uint32_t upper, uint32_t pc) {
        if (decode_upper(upper).k != U_CLIP) observe();   // (CLIP only touches the clip flags)
        writeback();   // (reads VF / ACC; results go to the Write, applied by jit_commit)
        store_tick(k);
        a.movrr64(RCX, RBX);
        a.movri(RDX, upper);
        a.movri(R8, pc);
        a.lea64(R9, at(RSP, WR));
        a.call((const void*)&Vu1::jit_upper);
    }

    UpRes upper(uint32_t k, const Pair& p) {
        uint32_t up = p.upper;
        uint32_t dest = (up >> 21) & 15, ft = (up >> 16) & 31, fs = (up >> 11) & 31, fd = (up >> 6) & 31;
        UpDec d = decode_upper(up);
        UpRes r;
        switch (d.k) {
            case U_NOP: return r;
            case U_ARITH: {
                a.movaps(0, get(fs));
                if (d.kind == 0) a.movaps(1, get(ft));
                else if (d.kind == 1) { a.movaps(1, get(ft)); a.shufps(1, 1, (int)(up & 3) * 0x55); }   // broadcast lane
                else if (d.kind == 2) { q_ready_check(k); a.movss(1, at(RBX, o.q)); a.shufps(1, 1, 0); }
                else { a.movss(1, at(RBX, o.i)); a.shufps(1, 1, 0); }
                switch (d.op) {
                    case 0: a.ps(0x58, 0, 1); break;
                    case 1: a.ps(0x5C, 0, 1); break;
                    case 2: a.ps(0x59, 0, 1); a.movaps(2, get(32)); a.ps(0x58, 2, 0); a.movaps(0, 2); break;
                    case 3: a.ps(0x59, 0, 1); a.movaps(2, get(32)); a.ps(0x5C, 2, 0); a.movaps(0, 2); break;
                    case 4: a.ps(0x59, 0, 1); break;
                    case 5: a.ps(0x5F, 0, 1); break;
                    default: a.ps(0x5D, 0, 1); break;
                }
                clamp_xmm0();
                r.type = 1; r.target = d.acc ? 32 : (int)fd; r.dest = dest; r.flags = d.op <= 4;
                return r;
            }
            case U_OPM: {
                // Outer product (as up_opmula / up_opmsub): products fs.yzx * ft.zxy in x, y, z;
                // OPMULA: ACC = (products, ACC.w); OPMSUB: fd = (ACC.xyz - products, 0). Clamped.
                a.movaps(0, get(fs));
                a.shufps(0, 0, 0xC9);                  // y z x w
                a.movaps(1, get(ft));
                a.shufps(1, 1, 0xD2);                  // z x y w
                a.ps(0x59, 0, 1);
                a.movaps(2, get(32));
                if (d.op == 0) {
                    a.ps(0x28, 3, KM(KOFF(mask) + 14 * 16));   // xyz lanes
                    a.ps(0x54, 0, 3);
                    a.ps(0x55, 3, 2);                  // ACC.w alone
                    a.ps(0x56, 0, 3);
                } else {
                    a.ps(0x5C, 2, 0);
                    a.ps(0x54, 2, KM(KOFF(mask) + 14 * 16));   // w = 0
                    a.movaps(0, 2);
                }
                clamp_xmm0();
                r.type = 1; r.target = d.op == 0 ? 32 : (int)fd; r.dest = dest; r.flags = true;
                return r;
            }
            case U_ITOF:
                a.movaps(0, get(fs));
                a.ps(0x5B, 0, 0);
                if (d.sc) a.ps(0x59, 0, KM(KOFF(itof) + d.sc * 16));
                r.type = 1; r.target = (int)ft; r.dest = dest;
                return r;
            case U_FTOI:   // truncate; >= 2^31 saturates to INT32_MAX (cvttps2dq gives 0x80000000 there)
                a.movaps(1, get(fs));
                if (d.sc) a.ps(0x59, 1, KM(KOFF(ftoi) + d.sc * 16));
                a.cvttps2dq(0, 1);
                a.ps(0x28, 2, KM(KOFF(two31)));
                a.cmpps(2, 1, 2);
                a.pi(0xEF, 0, 2);
                r.type = 1; r.target = (int)ft; r.dest = dest;
                return r;
            case U_ABS:
                a.movaps(0, get(fs));
                a.ps(0x54, 0, KM(KOFF(abs)));
                r.type = 1; r.target = (int)ft; r.dest = dest;
                return r;
            case U_CLIP: {
                // f: x > w 0x01, x < -w 0x02, y 0x04 / 0x08, z 0x10 / 0x20 with w = |ft.w|
                // (packed compares under the same MXCSR as up_clip's scalar ones).
                a.movaps(1, get(fs));
                a.movaps(2, get(ft));
                a.shufps(2, 2, 0xFF);
                a.ps(0x54, 2, KM(KOFF(abs)));          // w
                a.movaps(3, 2);
                a.cmpps(3, 1, 1);                      // w < s
                a.movaps(4, 2);
                a.ps(0x57, 4, KM(KOFF(sign)));         // -w
                a.movaps(5, 1);
                a.cmpps(5, 4, 1);                      // s < -w
                a.movmskps(RAX, 3);
                a.movmskps(RCX, 5);
                a.alui(4, RAX, 7);
                a.alui(4, RCX, 7);
                a.shl(RCX, 3);
                a.alu(0x09, RAX, RCX);
                a.movzx8(RAX, at(R15, RAX, KOFF(clipbits)));
                a.mov(RCX, at(RBX, o.clip_shadow));    // shadow = (shadow << 6 | f) & 0xFFFFFF
                a.shl(RCX, 6);
                a.alu(0x09, RCX, RAX);
                a.alui(4, RCX, 0xFFFFFF);
                a.mov(at(RBX, o.clip_shadow), RCX);
                slot_offset(k + 5);                    // push_clip: lands at tick + 4
                a.alumi8(1, at(RBX, R9, o.ring), 2);
                a.mov(at(RBX, R9, o.ring + 8), RCX);
                pushes[k] |= 2;
                return r;
            }
            case U_HELPER:
                call_upper(k, up, p.pc);
                pushes[k] |= 8;
                r.type = 2;
                return r;
        }
        return r;
    }

    void call_lower(uint32_t k, const Pair& p, bool spill) {
        // Only FSEQ / FSSET / FSAND / FSOR (0x14-0x17) and FMEQ / FMAND / FMOR (0x18,
        // 0x1A, 0x1B) read or set MAC / status (see Vu1::exec_lower).
        uint32_t lop = p.lower >> 25;
        if ((lop >= 0x14 && lop <= 0x18) || lop == 0x1A || lop == 0x1B) observe();
        invalidate();   // (may read or write any VF)
        if (spill) a.movups(at(RSP, SPILL), 0);
        store_tick(k);
        a.movrr64(RCX, RBX);
        a.movri(RDX, p.lower);
        a.movri(R8, p.pc);
        a.call((const void*)&Vu1::jit_lower);
        if (spill) a.movups(0, at(RSP, SPILL));
    }

    // rax = data address (qw & mask) * 16 from vi[r] + imm.
    void data_addr(uint32_t r, int32_t imm) {
        a.movzx16(RAX, VI(r));
        if (imm) a.alui(0, RAX, (uint32_t)imm);
        a.alui(4, RAX, j.u.data_qw_mask);
        a.shl(RAX, 4);
    }
    static int first_comp(uint32_t dest) { int k = 0; while (k < 3 && !(dest & (8u >> k))) k++; return k; }

    void vi_add(uint32_t r, int32_t v) {   // vi[r] += v (r != 0)
        a.movzx16(RAX, VI(r));
        a.alui(0, RAX, (uint32_t)v);
        a.mov16(VI(r), RAX);
    }

    void lower(uint32_t k, const Pair& p, bool spill) {
        uint32_t w = p.lower;
        if (w == 0x8000033Cu) return;   // NOP
        uint32_t op = w >> 25;
        uint32_t dest = (w >> 21) & 15, it = (w >> 16) & 15, is = (w >> 11) & 15, id = (w >> 6) & 15;
        uint32_t ftr = (w >> 16) & 31, fsr = (w >> 11) & 31;
        int32_t imm11 = (int32_t)(w << 21) >> 21;
        uint32_t fall = (p.pc + 16) & mask, tgt = (uint32_t)((int32_t)p.pc + 8 + imm11 * 8) & mask;
        auto cond_branch = [&](int cc, bool signed_is) {
            if (signed_is) {
                a.movsx16(RAX, VI(is));
                a.movri(R13, fall);
                a.movri(RDX, tgt);
                a.alu(0x85, RAX, RAX);
            } else {
                a.movzx16(RAX, VI(it));
                a.movzx16(RCX, VI(is));
                a.movri(R13, fall);
                a.movri(RDX, tgt);
                a.alu(0x39, RAX, RCX);
            }
            a.cmov(cc, R13, RDX);
        };
        switch (op) {
            case 0x00:   // LQ
                if (!ftr) return;
                data_addr(is, imm11);
                a.movups(1, at(R14, RAX, 0));
                put(ftr, 1, dest);
                return;
            case 0x01:   // SQ
                data_addr(it, imm11);
                a.movaps(1, get(fsr));
                store_masked(at(R14, RAX, 0), 1, dest);
                return;
            case 0x04:   // ILW
                if (!it) return;
                data_addr(is, imm11);
                a.movzx16(RCX, at(R14, RAX, first_comp(dest) * 4));
                a.mov16(VI(it), RCX);
                return;
            case 0x05:   // ISW
                data_addr(is, imm11);
                a.movzx16(RCX, VI(it));
                for (int c = 0; c < 4; c++) if (dest & (8u >> c)) a.mov(at(R14, RAX, c * 4), RCX);
                return;
            case 0x08: case 0x09: {   // IADDIU / ISUBIU
                if (!it) return;
                uint32_t imm15 = ((w >> 10) & 0x7800) | (w & 0x7FF);
                a.movzx16(RAX, VI(is));
                a.alui(op == 0x08 ? 0 : 5, RAX, imm15);
                a.mov16(VI(it), RAX);
                return;
            }
            case 0x15:   // FSSET (interpreted; lands with the FMAC flags)
                pushes[k] |= 4;
                call_lower(k, p, spill);
                return;
            case 0x10: case 0x11: case 0x12: case 0x13: {   // FCEQ / FCSET / FCAND / FCOR (imm24)
                const uint32_t imm24 = w & 0xFFFFFF;
                if (op == 0x11) { a.movi(at(RBX, o.clip), imm24); a.movi(at(RBX, o.clip_shadow), imm24); return; }
                a.mov(RAX, at(RBX, o.clip));
                if (op == 0x10) { a.alui(4, RAX, 0xFFFFFF); a.alui(7, RAX, imm24); a.setcc(C_E, RAX); }
                else if (op == 0x12) { a.testi(RAX, imm24); a.setcc(C_NE, RAX); }
                else { a.alui(1, RAX, imm24); a.alui(4, RAX, 0xFFFFFF); a.alui(7, RAX, 0xFFFFFF); a.setcc(C_E, RAX); }
                a.movzx8r(RAX, RAX);
                a.mov16(VI(1), RAX);
                return;
            }
            case 0x1C:   // FCGET
                if (!it) return;
                a.mov(RAX, at(RBX, o.clip));
                a.alui(4, RAX, 0xFFF);
                a.mov16(VI(it), RAX);
                return;
            case 0x14: case 0x16: case 0x17: {   // FSEQ / FSAND / FSOR (imm12)
                observe();
                if (!it) return;
                const uint32_t imm12 = ((w >> 10) & 0x800) | (w & 0x7FF);
                a.mov(RAX, at(RBX, o.status));
                if (op == 0x16) a.alui(4, RAX, imm12);
                else {
                    if (op == 0x17) a.alui(1, RAX, imm12);
                    a.alui(4, RAX, 0xFFF);
                    a.alui(7, RAX, op == 0x14 ? imm12 : 0xFFF);
                    a.setcc(C_E, RAX);
                    a.movzx8r(RAX, RAX);
                }
                a.mov16(VI(it), RAX);
                return;
            }
            case 0x18: case 0x1A: case 0x1B: {   // FMEQ / FMAND / FMOR
                observe();
                if (!it) return;
                a.mov(RAX, at(RBX, o.mac));
                a.movzx16(RCX, VI(is));
                if (op == 0x1A) a.alu(0x21, RAX, RCX);
                else {
                    if (op == 0x1B) a.alu(0x09, RAX, RCX);
                    a.alui(4, RAX, 0xFFFF);
                    if (op == 0x18) a.alu(0x39, RAX, RCX);
                    else a.alui(7, RAX, 0xFFFF);
                    a.setcc(C_E, RAX);
                    a.movzx8r(RAX, RAX);
                }
                a.mov16(VI(it), RAX);
                return;
            }
            case 0x20: a.movri(R13, tgt); return;                                            // B
            case 0x21: if (it) a.mov16i(VI(it), (p.pc + 16) / 8); a.movri(R13, tgt); return;   // BAL
            case 0x24: case 0x25:                                                            // JR / JALR
                a.movzx16(RAX, VI(is));
                a.shl(RAX, 3);
                a.alui(4, RAX, mask);
                a.movrr(R13, RAX);
                if (op == 0x25 && it) a.mov16i(VI(it), (p.pc + 16) / 8);
                return;
            case 0x28: cond_branch(C_E, false); return;    // IBEQ
            case 0x29: cond_branch(C_NE, false); return;   // IBNE
            case 0x2C: cond_branch(C_L, true); return;     // IBLTZ
            case 0x2D: cond_branch(C_G, true); return;     // IBGTZ
            case 0x2E: cond_branch(C_LE, true); return;    // IBLEZ
            case 0x2F: cond_branch(C_GE, true); return;    // IBGEZ
            case 0x40: break;
            default: call_lower(k, p, spill); return;
        }
        uint32_t fn = w & 63;
        switch (fn) {
            case 0x30: case 0x31: case 0x34: case 0x35:   // IADD / ISUB / IAND / IOR
                if (!id) return;
                a.movzx16(RAX, VI(is));
                a.movzx16(RCX, VI(it));
                a.alu(fn == 0x30 ? 0x01 : fn == 0x31 ? 0x29 : fn == 0x34 ? 0x21 : 0x09, RAX, RCX);
                a.mov16(VI(id), RAX);
                return;
            case 0x32:   // IADDI
                if (!it) return;
                a.movzx16(RAX, VI(is));
                a.alui(0, RAX, (uint32_t)((int32_t)(((w >> 6) & 31) << 27) >> 27));
                a.mov16(VI(it), RAX);
                return;
            case 0x3C: case 0x3D: case 0x3E: case 0x3F: break;
            default: call_lower(k, p, spill); return;
        }
        uint32_t op2 = (((w >> 6) & 0x1F) << 2) | (w & 3);
        uint32_t fsf = (w >> 21) & 3;
        switch (op2) {
            case 0x30:   // MOVE
                if (!ftr) return;
                a.movaps(1, get(fsr));
                put(ftr, 1, dest);
                return;
            case 0x31:   // MR32
                if (!ftr) return;
                a.movaps(1, get(fsr));
                a.shufps(1, 1, 0x39);
                put(ftr, 1, dest);
                return;
            case 0x34: case 0x36:   // LQI / LQD
                if (op2 == 0x36 && is) vi_add(is, -1);
                data_addr(is, 0);
                if (ftr) { a.movups(1, at(R14, RAX, 0)); put(ftr, 1, dest); }
                if (op2 == 0x34 && is) vi_add(is, 1);
                return;
            case 0x35: case 0x37:   // SQI / SQD
                if (op2 == 0x37 && it) vi_add(it, -1);
                data_addr(it, 0);
                a.movaps(1, get(fsr));
                store_masked(at(R14, RAX, 0), 1, dest);
                if (op2 == 0x35 && it) vi_add(it, 1);
                return;
            case 0x38: {   // DIV: Q = safe_div(fs.fsf, ft.ftf), visible 7 ticks later
                const uint32_t ftf = (w >> 23) & 3;
                sync(fsr); sync(ftr);   // (lanes read from memory)
                a.mov(RDX, VF(fsr, fsf));                      // a bits
                a.mov(RCX, VF(ftr, ftf));                      // b bits
                // (xmm1-xmm2 only: xmm0 may hold the pending upper result)
                a.movd(1, RCX);
                a.pi(0xEF, 2, 2);                              // xmm2 = 0
                a.r(0, false, {0x0F, 0x2E}, 1, 2);             // ucomiss b, 0 (under the same MXCSR as safe_div)
                uint8_t* nz1 = a.jcc(C_NE);
                uint8_t* nz2 = a.jcc(0xA);                     // jp: unordered (NaN) is != 0 too
                a.movrr(RAX, RDX);                             // b == 0: +-FLT_MAX by the sign difference
                a.alu(0x31, RAX, RCX);
                a.alui(4, RAX, 0x80000000u);
                a.alui(1, RAX, 0x7F7FFFFFu);
                uint8_t* done1 = a.jmp();
                a.bind(nz1);
                a.bind(nz2);
                a.movd(2, RDX);
                a.r(0xF3, false, {0x0F, 0x5E}, 2, 1);          // divss xmm2 (a), xmm1 (b)
                a.r(0x66, false, {0x0F, 0x7E}, 2, RAX);        // movd eax, xmm2
                a.movrr(RCX, RAX);                             // non-finite -> +-FLT_MAX by sign
                a.alui(4, RCX, 0x7F800000u);
                a.alui(7, RCX, 0x7F800000u);
                uint8_t* done2 = a.jcc(C_NE);
                a.alui(4, RAX, 0x80000000u);
                a.alui(1, RAX, 0x7F7FFFFFu);
                a.bind(done1);
                a.bind(done2);
                // set_q(v, 7): a pending Q becomes visible now; the new one at tick + 7.
                a.cmp8i(at(RBX, o.q_pending), 0);
                uint8_t* none = a.jcc(C_E);
                a.mov(RCX, at(RBX, o.q_next));
                a.mov(at(RBX, o.q), RCX);
                a.bind(none);
                a.mov(at(RBX, o.q_next), RAX);
                a.lea64(RCX, at(R12, (int32_t)k + 1 + 7));
                a.mov64(at(RBX, o.q_ready), RCX);
                a.mov8i(at(RBX, o.q_pending), 1);
                return;
            }
            case 0x3B: return;   // WAITQ (done before the upper op)
            case 0x3C:           // MTIR
                if (!it) return;
                sync(fsr);   // (a lane read from memory)
                a.movzx16(RAX, VF(fsr, fsf));
                a.mov16(VI(it), RAX);
                return;
            case 0x3D:           // MFIR
                if (!ftr) return;
                a.movsx16(RAX, VI(is));
                a.movd(1, RAX);
                a.shufps(1, 1, 0);
                put(ftr, 1, dest);
                return;
            case 0x3E:           // ILWR
                if (!it) return;
                data_addr(is, 0);
                a.movzx16(RCX, at(R14, RAX, first_comp(dest) * 4));
                a.mov16(VI(it), RCX);
                return;
            case 0x3F:           // ISWR
                data_addr(is, 0);
                a.movzx16(RCX, VI(it));
                for (int c = 0; c < 4; c++) if (dest & (8u >> c)) a.mov(at(R14, RAX, c * 4), RCX);
                return;
            case 0x7B: return;   // WAITP
            default: call_lower(k, p, spill); return;
        }
    }

    void commit(uint32_t k, const UpRes& r) {
        if (r.type == 2) {
            observe();
            invalidate();   // (writes VF / ACC)
            store_tick(k);
            a.movrr64(RCX, RBX);
            a.lea64(RDX, at(RSP, WR));
            a.call((const void*)&Vu1::jit_commit);
            return;
        }
        if (r.type != 1) return;
        if (r.target > 0) put((uint32_t)r.target, 0, r.dest);
        if (!r.flags) return;
        if (!flagop.empty()) flagop[k] = 1;
        uint32_t lanes = REV4[r.dest];
        if (!dead.empty() && dead[k]) {
            // status |= (any zero lane) << 6 | (any negative non-zero lane) << 7, dest lanes only
            a.movaps(4, 0);
            a.ps(0x54, 4, KM(KOFF(abs)));
            a.pi(0x76, 4, KM(KOFF(zero)));
            a.movmskps(RAX, 4);                    // zero lanes
            a.movmskps(RCX, 0);                    // sign lanes
            a.shl(RCX, 4);
            a.alu(0x09, RAX, RCX);
            a.alui(4, RAX, lanes | lanes << 4);
            a.movzx8(RAX, at(R15, RAX, KOFF(sticky)));
            a.m(0, false, {0x09}, RAX, at(RBX, o.status));   // or [status], eax
            return;
        }
        // MAC: zero (either sign) bits 0-3, negative non-zero bits 4-7 (x = bit 3), dest lanes only.
        a.movaps(4, 0);
        a.ps(0x54, 4, KM(KOFF(abs)));
        a.pi(0xEF, 5, 5);
        a.pi(0x76, 4, 5);
        a.movmskps(RAX, 4);
        a.movmskps(RCX, 0);
        a.movrr(RDX, RAX);
        a.alui(6, RDX, 0xF);
        a.alu(0x21, RCX, RDX);
        a.alui(4, RAX, lanes);
        a.alui(4, RCX, lanes);
        a.shl(RCX, 4);
        a.alu(0x09, RAX, RCX);
        a.movzx8(RAX, at(R15, RAX, KOFF(rev8)));
        slot_offset(k + 5);
        a.alumi8(1, at(RBX, R9, o.ring), 1);
        a.mov(at(RBX, R9, o.ring + 4), RAX);
        pushes[k] |= 1;
    }
};

}  // namespace

Block* VuJit::compile(uint32_t pc0) {
    if (map.size() != (u.code_mask + 1) / 8 || size - used < 256 * 1024) flush();
    Block*& slot = map[pc0 >> 3];
    if (slot) {   // (another version of the code here: kept in case it comes back)
        std::vector<Block*>& v = alts[pc0 >> 3];
        if (v.size() >= MAX_ALTS) v.erase(v.begin());
        v.push_back(slot);
    }
    blocks.push_back(std::make_unique<Block>());
    slot = blocks.back().get();
    Block& b = *slot;
    b.gen = u.code_gen;

    const uint32_t mask = u.code_mask;
    auto fetch = [&](uint32_t pc) {
        Pair p;
        p.pc = pc & mask;
        p.lower = word(p.pc);
        p.upper = word(p.pc + 4);
        p.ibit = (p.upper >> 31) & 1;
        p.ebit = (p.upper >> 30) & 1;
        p.br = !p.ibit && is_branch(p.lower);
        return p;
    };
    std::vector<Pair> ps;
    bool special_end = false;
    uint32_t pc = pc0;
    while (ps.size() + 2 <= MAX_PAIRS) {
        Pair p = fetch(pc);
        if (p.br || p.ebit) {
            // Branch or E-bit: include the delay slot. A delay slot that itself
            // branches or ends is left to the interpreter.
            Pair n = fetch(pc + 8);
            if (n.br || n.ebit) break;
            ps.push_back(p);
            ps.push_back(n);
            special_end = true;
            break;
        }
        ps.push_back(p);
        pc += 8;
    }
    if (ps.empty()) {
        b.interp = true;
        for (uint32_t k = 0; k < 4; k++) b.src.push_back(word(pc0 + k * 4));
        return &b;
    }
    for (const Pair& p : ps) { b.src.push_back(p.lower); b.src.push_back(p.upper); }
    b.n = (uint32_t)ps.size();

    auto pairs = [&](Compiler& c, Asm& a) {
        for (uint32_t k = 0; k < b.n; k++) {
            const Pair& p = ps[k];
            c.cur = k;
            c.land(k);
            bool waitq = !p.ibit && (p.lower & 0x800007FFu) == 0x800003BFu;
            if (waitq) c.q_force();
            Compiler::UpRes r = c.upper(k, p);
            if (p.ibit) a.movi(at(RBX, o.i), p.lower);   // LOI (after the upper op read the old I)
            else c.lower(k, p, r.type == 1);
            c.commit(k, r);
        }
    };
    // Dry run (scratch buffer): which pairs call helpers and which set FMAC flags.
    std::vector<uint8_t> dead(ps.size(), 0);
    uint16_t xsave = 0;   // xmm6-xmm15 the block uses (saved / restored)
    {
        thread_local std::vector<uint8_t> scratch(256 * 1024);   // (VU0 and VU1 compile on different threads)
        Asm da{scratch.data(), scratch.data() + scratch.size()};
        Compiler dc{*this, da, o, mask, std::vector<uint8_t>(ps.size(), 0)};
        dc.cache_reset();
        dc.observed.assign(ps.size(), 0);
        dc.flagop.assign(ps.size(), 0);
        pairs(dc, da);
        dc.writeback();
        xsave = dc.xused;
        if (!da.full) {
            for (uint32_t k = 0; k < b.n; k++) {
                if (!dc.flagop[k] || k + 4 >= b.n) continue;
                uint32_t nx = k + 1;
                while (nx < b.n && !dc.flagop[nx]) nx++;
                if (nx >= b.n || nx + 4 >= b.n) continue;   // the newer result must land inside the block
                bool seen = false;
                for (uint32_t t = k + 1; t <= nx + 4 && !seen; t++) seen = dc.observed[t] != 0;
                if (!seen) { dead[k] = 1; stats.dead_flags++; }
            }
        }
    }

    Asm a{arena + used, arena + size};
    uint8_t* start = a.p;
    Compiler c{*this, a, o, mask, std::vector<uint8_t>(ps.size(), 0)};
    c.dead = dead;
    c.cache_reset();

    // (entered from the trampoline: rbx = Vu1, rsi = steps, rdi = VuJit, r14 = data, r15 = constants)
    (void)xsave;
    a.mov64(R12, at(RBX, o.tick));

    pairs(c, a);
    c.writeback();   // (the cached registers reach memory before the block returns)

    bool ended = false;
    if (special_end) {
        const Pair& s = ps[b.n - 2];
        if (s.br) a.mov(at(RBX, o.pc), R13);
        else a.movi(at(RBX, o.pc), (ps[b.n - 1].pc + 8) & mask);
        ended = s.ebit;
    } else {
        a.movi(at(RBX, o.pc), (ps[b.n - 1].pc + 8) & mask);
    }
    a.lea64(RAX, at(R12, (int32_t)b.n));
    a.mov64(at(RBX, o.tick), RAX);
    // What vu_jit_step did per block: steps, instructions, jit_pairs += n; stats.runs++.
    a.m(0, false, {0x81}, 0, at(RSI, 0)); a.d(b.n);
    a.m(0, true, {0x81}, 0, at(RBX, o.instructions)); a.d(b.n);
    a.m(0, true, {0x81}, 0, at(RBX, o.jit_pairs)); a.d(b.n);
    a.m(0, true, {0x81}, 0, at(RDI, o.runs)); a.d(1);
    a.movri(RAX, ended ? 1 : 0);
    a.movri64(RCX, (uint64_t)back);
    a.r(0, false, {0xFF}, 4, RCX);   // jmp rcx

    if (a.full) {   // (can't happen with 256 KB free; stay correct anyway)
        b.interp = true;
        b.n = 0;
        return &b;
    }
    b.fn = start;
    b.size = (uint32_t)(a.p - start);
    b.pc0 = pc0;
    used = ((size_t)(a.p - arena) + 15) & ~(size_t)15;
    FlushInstructionCache(GetCurrentProcess(), start, (size_t)(a.p - start));
    stats.blocks++;
    return &b;
}

VuJit* vu_jit_new(Vu1& u) {
    size_t size = (u.code_mask + 1) >= 16 * 1024 ? 16u << 20 : 4u << 20;
    void* mem = VirtualAlloc(nullptr, size, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE);
    if (!mem) {
        std::printf("[vu] no executable memory for the recompiler; interpreting\n");
        return nullptr;
    }
    VuJit* j = new VuJit(u);
    j->arena = (uint8_t*)mem;
    j->size = size;
    j->flush();
    j->stats.flushes = 0;
    j->tramp = (uint8_t*)VirtualAlloc(nullptr, 4096, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE);
    if (!j->tramp) {
        std::printf("[vu] no executable memory for the recompiler; interpreting\n");
        VirtualFree(mem, 0, MEM_RELEASE);
        delete j;
        return nullptr;
    }
    {
        // int enter(Vu1* u, uint32_t* steps, VuJit* j): 8 pushes + return address = 72 bytes,
        // so FRAME + 8 keeps rsp aligned; the blocks use the same frame layout as before.
        const Off& o = j->o;
        Asm a{j->tramp, j->tramp + 4096};
        for (int r : {RBX, RBP, RSI, RDI, R12, R13, R14, R15}) a.push(r);
        a.r(0, true, {0x81}, 5, RSP); a.d(FRAME + 8);
        for (int x = 6; x < 16; x++) a.movups(at(RSP, XSAVE + (x - 6) * 16), x);
        a.movrr64(RBX, RCX);
        a.movrr64(RSI, RDX);
        a.movrr64(RDI, R8);
        a.mov64(R14, at(RBX, o.data_mem));
        a.movri64(R15, (uint64_t)&K);
        uint8_t* loop = a.p;
        a.m(0, false, {0x81}, 7, at(RSI, 0)); a.d(1'000'000);   // cmp dword [steps], limit (Vu1::run's guard)
        uint8_t* limit = a.jcc(3);                               // jae
        a.mov(RAX, at(RBX, o.pc));
        a.alui(4, RAX, u.code_mask & ~7u);                       // (pc / 8) * 8: the map entry's offset
        a.mov64(RDX, at(RDI, o.mapp));
        a.mov64(RDX, at(RDX, RAX, 0));
        a.alu64(0x85, RDX, RDX);
        uint8_t* need1 = a.jcc(C_E);                             // no block yet
        a.mov(RCX, at(RDX, (int32_t)offsetof(Block, gen)));
        a.m(0, false, {0x3B}, RCX, at(RBX, o.code_gen));
        uint8_t* need2 = a.jcc(C_NE);                            // code memory changed since
        a.cmp8i(at(RDX, (int32_t)offsetof(Block, interp)), 0);
        uint8_t* need3 = a.jcc(C_NE);                            // interpreted
        a.mov64(RAX, at(RDX, (int32_t)offsetof(Block, fn)));
        a.r(0, false, {0xFF}, 4, RAX);                           // jmp rax
        j->back = a.p;
        a.alu(0x85, RAX, RAX);
        uint8_t* ended = a.jcc(C_NE);
        a.b(0xE9); a.d((uint32_t)(loop - (a.p + 4)));            // jmp loop
        a.bind(limit);
        a.alu(0x31, RAX, RAX);                                   // 0: step limit
        uint8_t* out1 = a.jmp();
        a.bind(ended);
        a.movri(RAX, 1);                                         // 1: E-bit end
        uint8_t* out2 = a.jmp();
        a.bind(need1); a.bind(need2); a.bind(need3);
        a.movri(RAX, 2);                                         // 2: C++ looks at this pc
        a.bind(out1); a.bind(out2);
        for (int x = 6; x < 16; x++) a.movups(x, at(RSP, XSAVE + (x - 6) * 16));
        a.r(0, true, {0x81}, 0, RSP); a.d(FRAME + 8);
        for (int r : {R15, R14, R13, R12, RDI, RSI, RBP, RBX}) a.pop(r);
        a.b(0xC3);
        j->enter = (int (*)(Vu1*, uint32_t*, VuJit*))j->tramp;
        FlushInstructionCache(GetCurrentProcess(), j->tramp, 4096);
    }
    return j;
}

void vu_jit_free(VuJit* j) {
    if (!j) return;
    VirtualFree(j->arena, 0, MEM_RELEASE);
    if (j->tramp) VirtualFree(j->tramp, 0, MEM_RELEASE);
    delete j;
}

int vu_jit_step(VuJit& j, uint32_t& steps) {
    // Same as running one block per call: the trampoline checks the step limit before
    // each block, and each block counts itself (steps, instructions, jit_pairs, runs).
    Vu1& u = j.u;
    for (;;) {
        int r = j.enter(&u, &steps, &j);
        if (r != 2) return r;   // 1: E-bit end; 0: step limit (Vu1::run's loop ends)
        uint32_t pc = u.pc & u.code_mask;
        Block* b = j.map[pc >> 3];
        if (!b || b->gen != u.code_gen) b = j.find(pc);
        if (b->interp) return -1;
    }
}

VuJitStats vu_jit_stats(const VuJit* j) { return j ? j->stats : VuJitStats{}; }

void vu_jit_dump(const VuJit* j, const std::string& prefix) {
    if (!j || !j->arena) return;
    if (FILE* f = std::fopen((prefix + ".vumap").c_str(), "w")) {
        std::fprintf(f, "# arena 0x%llx used %zu\n", (unsigned long long)(uintptr_t)j->arena, j->used);
        for (const auto& b : j->blocks)
            if (b->fn && !b->interp) {
                std::fprintf(f, "0x%llx 0x%llx %u %u", (unsigned long long)(uintptr_t)b->fn,
                             (unsigned long long)(uintptr_t)b->fn + b->size, b->pc0, b->n);
                for (uint32_t w : b->src) std::fprintf(f, " %08X", w);   // (lower, upper per pair)
                std::fputc('\n', f);
            }
        std::fclose(f);
    }
    if (FILE* f = std::fopen((prefix + ".vucode").c_str(), "wb")) {
        std::fwrite(j->arena, 1, j->used, f);
        std::fclose(f);
    }
}
