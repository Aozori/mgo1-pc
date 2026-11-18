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

namespace {

enum Reg { RAX, RCX, RDX, RBX, RSP, RBP, RSI, RDI, R8, R9, R10, R11, R12, R13, R14, R15 };
enum Cond { C_B = 2, C_E = 4, C_NE = 5, C_L = 12, C_GE = 13, C_LE = 14, C_G = 15 };

struct Mem { int base, index; int32_t disp; };
Mem at(int base, int32_t disp) { return {base, -1, disp}; }
Mem at(int base, int index, int32_t disp) { return {base, index, disp}; }

// A minimal x86-64 encoder: memory operands are always [base (+ index) + disp32].
struct Asm {
    uint8_t* p;
    uint8_t* end;
    bool full = false;
    void b(uint32_t v) { if (p < end) *p++ = (uint8_t)v; else full = true; }
    void d(uint32_t v) { for (int k = 0; k < 4; k++) b(v >> (8 * k)); }
    void q(uint64_t v) { d((uint32_t)v); d((uint32_t)(v >> 32)); }
    void rex(bool w, int reg, int index, int base) {
        uint32_t r = 0x40 | (w ? 8 : 0) | ((reg & 8) ? 4 : 0) | ((index >= 0 && (index & 8)) ? 2 : 0) | ((base & 8) ? 1 : 0);
        if (r != 0x40) b(r);
    }
    void m(int pfx, bool w, std::initializer_list<uint8_t> opc, int reg, Mem a) {
        if (pfx) b(pfx);
        rex(w, reg, a.index, a.base);
        for (uint8_t c : opc) b(c);
        if (a.index >= 0 || (a.base & 7) == 4) {
            b(0x84 | (reg & 7) << 3);
            b(((a.index >= 0 ? a.index : 4) & 7) << 3 | (a.base & 7));
        } else {
            b(0x80 | (reg & 7) << 3 | (a.base & 7));
        }
        d((uint32_t)a.disp);
    }
    void r(int pfx, bool w, std::initializer_list<uint8_t> opc, int reg, int rm) {
        if (pfx) b(pfx);
        rex(w, reg, -1, rm);
        for (uint8_t c : opc) b(c);
        b(0xC0 | (reg & 7) << 3 | (rm & 7));
    }

    // General purpose (32-bit unless named 64).
    void mov(int dst, Mem a) { m(0, false, {0x8B}, dst, a); }
    void mov(Mem a, int src) { m(0, false, {0x89}, src, a); }
    void mov64(int dst, Mem a) { m(0, true, {0x8B}, dst, a); }
    void mov64(Mem a, int src) { m(0, true, {0x89}, src, a); }
    void movrr(int dst, int src) { r(0, false, {0x89}, src, dst); }
    void movrr64(int dst, int src) { r(0, true, {0x89}, src, dst); }
    void movzx16(int dst, Mem a) { m(0, false, {0x0F, 0xB7}, dst, a); }
    void movsx16(int dst, Mem a) { m(0, false, {0x0F, 0xBF}, dst, a); }
    void movzx8(int dst, Mem a) { m(0, false, {0x0F, 0xB6}, dst, a); }
    void mov16(Mem a, int src) { m(0x66, false, {0x89}, src, a); }
    void mov16i(Mem a, uint32_t v) { m(0x66, false, {0xC7}, 0, a); b(v); b(v >> 8); }
    void movi(Mem a, uint32_t v) { m(0, false, {0xC7}, 0, a); d(v); }
    void mov8i(Mem a, uint32_t v) { m(0, false, {0xC6}, 0, a); b(v); }
    void cmp8i(Mem a, uint32_t v) { m(0, false, {0x80}, 7, a); b(v); }
    void alumi8(int digit, Mem a, int8_t v) { m(0, false, {0x83}, digit, a); b((uint8_t)v); }   // 1 or, 7 cmp
    void movri(int dst, uint32_t v) { rex(false, 0, -1, dst); b(0xB8 + (dst & 7)); d(v); }
    void movri64(int dst, uint64_t v) { rex(true, 0, -1, dst); b(0xB8 + (dst & 7)); q(v); }
    void lea(int dst, Mem a) { m(0, false, {0x8D}, dst, a); }
    void lea64(int dst, Mem a) { m(0, true, {0x8D}, dst, a); }
    void alu(uint8_t op, int dst, int src) { r(0, false, {op}, src, dst); }   // 01 add, 09 or, 21 and, 29 sub, 31 xor, 39 cmp, 85 test
    void alui(int digit, int dst, uint32_t v) { r(0, false, {0x81}, digit, dst); d(v); }   // 0 add, 1 or, 4 and, 5 sub, 6 xor
    void testi(int dst, uint32_t v) { r(0, false, {0xF7}, 0, dst); d(v); }
    void shl(int dst, int n) { r(0, false, {0xC1}, 4, dst); b(n); }
    void setcc(int cc, int dst) { r(0, false, {0x0F, (uint8_t)(0x90 + cc)}, 0, dst); }
    void cmov(int cc, int dst, int src) { r(0, false, {0x0F, (uint8_t)(0x40 + cc)}, dst, src); }
    void cmp64(int reg, Mem a) { m(0, true, {0x3B}, reg, a); }
    uint8_t* jcc(int cc) { b(0x0F); b(0x80 + cc); uint8_t* a = p; d(0); return a; }
    void bind(uint8_t* a) {
        if (full) return;
        int32_t rel = (int32_t)(p - (a + 4));
        std::memcpy(a, &rel, 4);
    }
    void call(const void* fn) { movri64(RAX, (uint64_t)fn); r(0, false, {0xFF}, 2, RAX); }
    void push(int reg) { if (reg & 8) b(0x41); b(0x50 + (reg & 7)); }
    void pop(int reg) { if (reg & 8) b(0x41); b(0x58 + (reg & 7)); }

    // SSE (register operands; memory operands of arithmetic only for the aligned constant table).
    void movups(int x, Mem a) { m(0, false, {0x0F, 0x10}, x, a); }
    void movups(Mem a, int x) { m(0, false, {0x0F, 0x11}, x, a); }
    void movss(int x, Mem a) { m(0xF3, false, {0x0F, 0x10}, x, a); }
    void movaps(int dx, int sx) { r(0, false, {0x0F, 0x28}, dx, sx); }
    void ps(uint8_t op, int dx, int sx) { r(0, false, {0x0F, op}, dx, sx); }   // 54 and, 55 andn, 56 or, 58 add, 59 mul, 5C sub, 5D min, 5F max, 5B cvtdq2ps
    void ps(uint8_t op, int dx, Mem a) { m(0, false, {0x0F, op}, dx, a); }
    void pi(uint8_t op, int dx, int sx) { r(0x66, false, {0x0F, op}, dx, sx); }   // 76 pcmpeqd, EF pxor
    void pi(uint8_t op, int dx, Mem a) { m(0x66, false, {0x0F, op}, dx, a); }
    void shufps(int dx, int sx, int imm) { r(0, false, {0x0F, 0xC6}, dx, sx); b(imm); }
    void cmpps(int dx, int sx, int imm) { r(0, false, {0x0F, 0xC2}, dx, sx); b(imm); }
    void cvttps2dq(int dx, int sx) { r(0xF3, false, {0x0F, 0x5B}, dx, sx); }
    void movmskps(int dst, int x) { r(0, false, {0x0F, 0x50}, dst, x); }
    void movd(int x, int src) { r(0x66, false, {0x0F, 0x6E}, x, src); }
};

constexpr uint8_t REV4[16] = {0, 8, 4, 12, 2, 10, 6, 14, 1, 9, 5, 13, 3, 11, 7, 15};

struct alignas(16) Consts {
    uint32_t exp[4], sign[4], fmaxb[4], abs[4];
    float two31[4];
    float itof[4][4];
    float ftoi[4][4];
    uint32_t mask[16][4];     // dest field -> lane mask (x = lane 0 = dest bit 3)
    uint8_t rev8[256];        // lane-order zero bits | sign bits << 4 -> MAC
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
    return c;
}
const Consts K = make_consts();
#define KOFF(f) ((int32_t)offsetof(Consts, f))

// Upper ops the compiler knows (same decoding as exec_upper in vu1.cpp).
enum UpKind { U_NOP, U_ARITH, U_ITOF, U_FTOI, U_ABS, U_CLIP, U_HELPER };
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
            default: return UpDec{U_HELPER};   // OPMSUB, unknown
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
        default: return UpDec{U_HELPER};   // OPMULA, unknown
    }
}

bool is_branch(uint32_t lower) {
    uint32_t op = lower >> 25;
    return op == 0x20 || op == 0x21 || op == 0x24 || op == 0x25 || op == 0x28 || op == 0x29 || (op >= 0x2C && op <= 0x2F);
}

constexpr uint32_t MAX_PAIRS = 128;
constexpr int32_t SPILL = 32;    // [rsp+32]: xmm0 across a call
constexpr int32_t WR = 48;       // [rsp+48]: a Vu1::Write for upper ops left to the interpreter
constexpr int32_t FRAME = 96;
static_assert(sizeof(Vu1::Write) <= FRAME - WR, "Write must fit the frame");
static_assert(sizeof(Vu1::Slot) == 16, "slot layout");

struct Block {
    void* fn = nullptr;
    uint32_t n = 0, gen = 0;
    bool interp = false;
    std::vector<uint32_t> src;   // lower, upper per pair this block was made from
};

struct Off {
    int32_t vf, vi, acc, q, i, status, mac, ring, tick, q_next, q_ready, q_pending, data_mem, pc;
};

}  // namespace

struct VuJit {
    Vu1& u;
    uint8_t* arena = nullptr;
    size_t size = 0, used = 0;
    std::vector<Block*> map;                       // by pc / 8
    std::vector<std::unique_ptr<Block>> blocks;
    Off o{};
    VuJitStats stats;

    explicit VuJit(Vu1& v) : u(v) {
        auto off = [&](const void* f) { return (int32_t)((const uint8_t*)f - (const uint8_t*)&u); };
        o.vf = off(&u.vf); o.vi = off(&u.vi); o.acc = off(&u.acc); o.q = off(&u.q); o.i = off(&u.i);
        o.status = off(&u.status); o.mac = off(&u.mac); o.ring = off(&u.ring); o.tick = off(&u.tick);
        o.q_next = off(&u.q_next); o.q_ready = off(&u.q_ready); o.q_pending = off(&u.q_pending);
        o.data_mem = off(&u.data_mem); o.pc = off(&u.pc);
    }

    void flush() {
        map.assign((u.code_mask + 1) / 8, nullptr);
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

    Mem VF(uint32_t r, uint32_t lane = 0) const { return at(RBX, o.vf + (int32_t)(r * 16 + lane * 4)); }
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

    void call_land() {
        a.lea64(RDX, at(RBX, R9, o.ring));
        a.movrr64(RCX, RBX);
        a.call((const void*)&Vu1::jit_land);
    }

    // Results landing at pair k (tick entry + k + 1), as Vu1::run does before the pair.
    void land(uint32_t k) {
        if (k < 4) {   // may hold results from before this block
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
        if (what != 1) { call_land(); return; }
        // MAC only: mac = slot.mac; status = sticky | st | st << 6; slot.has = 0.
        a.mov(RAX, at(RBX, R9, o.ring + 4));
        a.mov(at(RBX, o.mac), RAX);
        a.alu(0x31, RDX, RDX);
        a.testi(RAX, 0x0F);
        a.setcc(C_NE, RDX);
        a.alu(0x31, R8, R8);
        a.testi(RAX, 0xF0);
        a.setcc(C_NE, R8);
        a.shl(R8, 1);
        a.alu(0x09, RDX, R8);
        a.movrr(R8, RDX);
        a.shl(R8, 6);
        a.alu(0x09, RDX, R8);
        a.mov(R8, at(RBX, o.status));
        a.alui(4, R8, 0xFC0);
        a.alu(0x09, R8, RDX);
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

    void clamp_xmm0() {   // non-finite -> +-FLT_MAX by sign
        a.movaps(2, 0);
        a.ps(0x54, 2, KM(KOFF(exp)));
        a.pi(0x76, 2, KM(KOFF(exp)));
        a.movaps(3, 0);
        a.ps(0x54, 3, KM(KOFF(sign)));
        a.ps(0x56, 3, KM(KOFF(fmaxb)));
        a.ps(0x54, 3, 2);
        a.ps(0x55, 2, 0);
        a.ps(0x56, 2, 3);
        a.movaps(0, 2);
    }

    struct UpRes { int type = 0; int target = -1; uint32_t dest = 0; bool flags = false; };   // type 1: xmm0, 2: Write on the stack

    void call_upper(uint32_t k, uint32_t upper, uint32_t pc) {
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
                a.movups(0, VF(fs));
                if (d.kind == 0) a.movups(1, VF(ft));
                else if (d.kind == 1) { a.movss(1, VF(ft, up & 3)); a.shufps(1, 1, 0); }
                else if (d.kind == 2) { q_ready_check(k); a.movss(1, at(RBX, o.q)); a.shufps(1, 1, 0); }
                else { a.movss(1, at(RBX, o.i)); a.shufps(1, 1, 0); }
                switch (d.op) {
                    case 0: a.ps(0x58, 0, 1); break;
                    case 1: a.ps(0x5C, 0, 1); break;
                    case 2: a.ps(0x59, 0, 1); a.movups(2, at(RBX, o.acc)); a.ps(0x58, 2, 0); a.movaps(0, 2); break;
                    case 3: a.ps(0x59, 0, 1); a.movups(2, at(RBX, o.acc)); a.ps(0x5C, 2, 0); a.movaps(0, 2); break;
                    case 4: a.ps(0x59, 0, 1); break;
                    case 5: a.ps(0x5F, 0, 1); break;
                    default: a.ps(0x5D, 0, 1); break;
                }
                clamp_xmm0();
                r.type = 1; r.target = d.acc ? 32 : (int)fd; r.dest = dest; r.flags = d.op <= 4;
                return r;
            }
            case U_ITOF:
                a.movups(0, VF(fs));
                a.ps(0x5B, 0, 0);
                if (d.sc) a.ps(0x59, 0, KM(KOFF(itof) + d.sc * 16));
                r.type = 1; r.target = (int)ft; r.dest = dest;
                return r;
            case U_FTOI:   // truncate; >= 2^31 saturates to INT32_MAX (cvttps2dq gives 0x80000000 there)
                a.movups(1, VF(fs));
                if (d.sc) a.ps(0x59, 1, KM(KOFF(ftoi) + d.sc * 16));
                a.cvttps2dq(0, 1);
                a.ps(0x28, 2, KM(KOFF(two31)));
                a.cmpps(2, 1, 2);
                a.pi(0xEF, 0, 2);
                r.type = 1; r.target = (int)ft; r.dest = dest;
                return r;
            case U_ABS:
                a.movups(0, VF(fs));
                a.ps(0x54, 0, KM(KOFF(abs)));
                r.type = 1; r.target = (int)ft; r.dest = dest;
                return r;
            case U_CLIP:
                call_upper(k, up, p.pc);
                pushes[k] |= 2;
                return r;
            case U_HELPER:
                call_upper(k, up, p.pc);
                pushes[k] |= 8;
                r.type = 2;
                return r;
        }
        return r;
    }

    void call_lower(uint32_t k, const Pair& p, bool spill) {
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
                store_masked(VF(ftr), 1, dest);
                return;
            case 0x01:   // SQ
                data_addr(it, imm11);
                a.movups(1, VF(fsr));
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
                a.movups(1, VF(fsr));
                store_masked(VF(ftr), 1, dest);
                return;
            case 0x31:   // MR32
                if (!ftr) return;
                a.movups(1, VF(fsr));
                a.shufps(1, 1, 0x39);
                store_masked(VF(ftr), 1, dest);
                return;
            case 0x34: case 0x36:   // LQI / LQD
                if (op2 == 0x36 && is) vi_add(is, -1);
                data_addr(is, 0);
                if (ftr) { a.movups(1, at(R14, RAX, 0)); store_masked(VF(ftr), 1, dest); }
                if (op2 == 0x34 && is) vi_add(is, 1);
                return;
            case 0x35: case 0x37:   // SQI / SQD
                if (op2 == 0x37 && it) vi_add(it, -1);
                data_addr(it, 0);
                a.movups(1, VF(fsr));
                store_masked(at(R14, RAX, 0), 1, dest);
                if (op2 == 0x35 && it) vi_add(it, 1);
                return;
            case 0x3B: return;   // WAITQ (done before the upper op)
            case 0x3C:           // MTIR
                if (!it) return;
                a.movzx16(RAX, VF(fsr, fsf));
                a.mov16(VI(it), RAX);
                return;
            case 0x3D:           // MFIR
                if (!ftr) return;
                a.movsx16(RAX, VI(is));
                a.movd(1, RAX);
                a.shufps(1, 1, 0);
                store_masked(VF(ftr), 1, dest);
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
            store_tick(k);
            a.movrr64(RCX, RBX);
            a.lea64(RDX, at(RSP, WR));
            a.call((const void*)&Vu1::jit_commit);
            return;
        }
        if (r.type != 1) return;
        if (r.target > 0) store_masked(r.target == 32 ? at(RBX, o.acc) : VF((uint32_t)r.target), 0, r.dest);
        if (!r.flags) return;
        // MAC: zero (either sign) bits 0-3, negative non-zero bits 4-7 (x = bit 3), dest lanes only.
        uint32_t lanes = REV4[r.dest];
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
    if (!slot) { blocks.push_back(std::make_unique<Block>()); slot = blocks.back().get(); }
    Block& b = *slot;
    b = Block{};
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

    Asm a{arena + used, arena + size};
    uint8_t* start = a.p;
    Compiler c{*this, a, o, mask, std::vector<uint8_t>(ps.size(), 0)};

    a.push(RBX); a.push(R12); a.push(R13); a.push(R14); a.push(R15);
    a.r(0, true, {0x81}, 5, RSP); a.d(FRAME);   // sub rsp, FRAME
    a.movrr64(RBX, RCX);
    a.mov64(R12, at(RBX, o.tick));
    a.mov64(R14, at(RBX, o.data_mem));
    a.movri64(R15, (uint64_t)&K);

    for (uint32_t k = 0; k < b.n; k++) {
        const Pair& p = ps[k];
        c.land(k);
        bool waitq = !p.ibit && (p.lower & 0x800007FFu) == 0x800003BFu;
        if (waitq) c.q_force();
        Compiler::UpRes r = c.upper(k, p);
        if (p.ibit) a.movi(at(RBX, o.i), p.lower);   // LOI (after the upper op read the old I)
        else c.lower(k, p, r.type == 1);
        c.commit(k, r);
    }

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
    a.movri(RAX, ended ? 1 : 0);
    a.r(0, true, {0x81}, 0, RSP); a.d(FRAME);   // add rsp, FRAME
    a.pop(R15); a.pop(R14); a.pop(R13); a.pop(R12); a.pop(RBX);
    a.b(0xC3);

    if (a.full) {   // (can't happen with 256 KB free; stay correct anyway)
        b.interp = true;
        b.n = 0;
        return &b;
    }
    b.fn = start;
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
    return j;
}

void vu_jit_free(VuJit* j) {
    if (!j) return;
    VirtualFree(j->arena, 0, MEM_RELEASE);
    delete j;
}

int vu_jit_step(VuJit& j, uint32_t& steps) {
    Vu1& u = j.u;
    uint32_t pc = u.pc & u.code_mask;
    Block* b = (pc >> 3) < j.map.size() ? j.map[pc >> 3] : nullptr;
    if (!b || (b->gen != u.code_gen && !j.still_valid(*b, pc))) b = j.compile(pc);
    if (b->interp) return -1;
    j.stats.runs++;
    int r = ((int (*)(Vu1*))b->fn)(&u);
    steps += b->n;
    u.instructions += b->n;
    u.jit_pairs += b->n;
    return r;
}

VuJitStats vu_jit_stats(const VuJit* j) { return j ? j->stats : VuJitStats{}; }
