// Minimal x86-64 encoder shared by the recompilers (VU1, EE).
#pragma once
#include <cstdint>
#include <cstring>
#include <initializer_list>

namespace x64 {

enum Reg { RAX, RCX, RDX, RBX, RSP, RBP, RSI, RDI, R8, R9, R10, R11, R12, R13, R14, R15 };
enum Cond { C_B = 2, C_E = 4, C_NE = 5, C_L = 12, C_GE = 13, C_LE = 14, C_G = 15 };

struct Mem { int base, index; int32_t disp; };
inline Mem at(int base, int32_t disp) { return {base, -1, disp}; }
inline Mem at(int base, int index, int32_t disp) { return {base, index, disp}; }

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
    // 64-bit integer forms (EE recompiler).
    void alu64(uint8_t op, int dst, int src) { r(0, true, {op}, src, dst); }               // 01 add, 09 or, 21 and, 29 sub, 31 xor, 39 cmp, 85 test
    void alui64(int digit, int dst, uint32_t v) { r(0, true, {0x81}, digit, dst); d(v); }  // imm32 sign-extended; 0 add, 4 and, 1 or, 6 xor, 7 cmp
    void movsxd(int dst, int src) { r(0, true, {0x63}, dst, src); }                        // dst = (int64)(int32)src
    void shift(int digit, int dst, int n, bool w64) { r(0, w64, {0xC1}, digit, dst); b(n); }   // 4 shl, 5 shr, 7 sar
    void shiftcl(int digit, int dst, bool w64) { r(0, w64, {0xD3}, digit, dst); }
    void not64(int dst) { r(0, true, {0xF7}, 2, dst); }
    void movzx8r(int dst, int src) { r(0, false, {0x0F, 0xB6}, dst, src); }               // (src: al/cl/dl/bl)
    void movri64s(int dst, uint32_t v) { r(0, true, {0xC7}, 0, dst); d(v); }              // dst = sign-extended imm32
    uint8_t* jmp() { b(0xE9); uint8_t* a = p; d(0); return a; }
    void ret() { b(0xC3); }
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

}  // namespace x64
