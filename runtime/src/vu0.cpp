// VU0 macro mode (COP2) for the EE interpreter.
// Encoding (CO = 1): dest = bits 24..21 (x y z w), ft = 20..16, fs = 15..11,
// fd = 10..6, funct = 5..0. funct 0x3C..0x3F selects the second table, indexed
// by ((w >> 6) & 0x1F) << 2 | (w & 3).
// FMAC results set MAC/status flags (overflow clamps to +-max, denormals flush);
// rounding toward zero comes from the emulation thread's MXCSR (main.cpp); not modeled:
// NaN/Inf inputs,
// VCALLMS/VCALLMSR run VU0 microprograms through Gs::vu0_run (gs_vif0.cpp).
#include "vu0.h"

#include <cmath>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <emmintrin.h>

#include "emu.h"
#include "gs.h"

namespace {

constexpr float FLT_MAXV = 3.4028235e38f;

inline uint32_t fbits(float f) { uint32_t u; std::memcpy(&u, &f, 4); return u; }
inline float bitsf(uint32_t u) { float f; std::memcpy(&f, &u, 4); return f; }

struct Op {
    uint32_t w;
    uint32_t dest() const { return (w >> 21) & 15; }
    bool comp(int k) const { return dest() & (8u >> k); }   // k: 0=x 1=y 2=z 3=w
    uint32_t ft() const { return (w >> 16) & 31; }
    uint32_t fs() const { return (w >> 11) & 31; }
    uint32_t fd() const { return (w >> 6) & 31; }
    uint32_t bc() const { return w & 3; }
    uint32_t fsf() const { return (w >> 21) & 3; }
    uint32_t ftf() const { return (w >> 23) & 3; }
    uint32_t it() const { return (w >> 16) & 15; }
    uint32_t is() const { return (w >> 11) & 15; }
    uint32_t id() const { return (w >> 6) & 15; }
};

void halt_unimpl(Emu& e, uint32_t pc, uint32_t w, const char* what) {
    char b[128];
    std::snprintf(b, sizeof b, "unimplemented VU0 %s: word 0x%08X at pc 0x%08X", what, w, pc);
    e.halt(b);
}

void write_vf(Vu0& v, uint32_t reg, const Op& o, const float r[4]) {
    if (reg == 0) return;
    for (int k = 0; k < 4; k++) if (o.comp(k)) v.vf[reg][k] = r[k];
}

void write_acc(Vu0& v, const Op& o, const float r[4]) {
    for (int k = 0; k < 4; k++) if (o.comp(k)) v.acc[k] = r[k];
}

// FMAC flags (macro mode): for every written component, MAC gets zero (bits
// 3..0), sign (7..4), underflow (11..8) and overflow (15..12), x in the high bit
// of each nibble; status bits 0..3 = any Z/S/U/O, ORed into the sticky bits
// 6..9 (I/D, bits 4/5, belong to the divider). PS2 floats have no Inf/NaN: an
// overflow clamps to +-max. Game code reads these through CFC2 vi16/vi17
// (collision tests, for instance), so they have to be right.
void fmac_flags(Vu0& v, const Op& o, float r[4]) {
    // Four lanes at once, the same tests as one lane at a time: overflow (non-finite)
    // clamps to +-max; a denormal (x != 0 and |x| < FLT_MIN, compared under the same
    // MXCSR, so DAZ treats it as zero as the scalar compares did) flushes to signed
    // zero; then zero / sign. Only the written (dest) lanes are touched or flagged.
    static const uint8_t REV4[16] = {0, 8, 4, 12, 2, 10, 6, 14, 1, 9, 5, 13, 3, 11, 7, 15};
    const uint32_t dest = o.dest();
    const __m128i m = _mm_set_epi32((dest & 1) ? -1 : 0, (dest & 2) ? -1 : 0, (dest & 4) ? -1 : 0, (dest & 8) ? -1 : 0);
    const __m128 x = _mm_loadu_ps(r);
    const __m128i xi = _mm_castps_si128(x);
    const __m128i sign = _mm_and_si128(xi, _mm_set1_epi32((int)0x80000000u));
    const __m128i exp = _mm_set1_epi32(0x7F800000);
    const __m128i over = _mm_and_si128(_mm_cmpeq_epi32(_mm_and_si128(xi, exp), exp), m);
    const __m128 ax = _mm_and_ps(x, _mm_castsi128_ps(_mm_set1_epi32(0x7FFFFFFF)));
    const __m128i under = _mm_and_si128(_mm_castps_si128(_mm_and_ps(_mm_cmpneq_ps(x, _mm_setzero_ps()),
                                                                     _mm_cmplt_ps(ax, _mm_set1_ps(1.17549435e-38f)))), m);
    __m128i y = _mm_or_si128(_mm_and_si128(over, _mm_or_si128(sign, _mm_set1_epi32(0x7F7FFFFF))), _mm_andnot_si128(over, xi));
    y = _mm_or_si128(_mm_and_si128(under, sign), _mm_andnot_si128(under, y));
    const __m128 yf = _mm_castsi128_ps(y);
    const __m128 zero = _mm_cmpeq_ps(yf, _mm_setzero_ps());
    const int zm = _mm_movemask_ps(_mm_and_ps(zero, _mm_castsi128_ps(m)));
    const int sm = _mm_movemask_ps(_mm_andnot_ps(zero, _mm_and_ps(yf, _mm_castsi128_ps(m))));   // sign bit, non-zero
    const int um = _mm_movemask_ps(_mm_castsi128_ps(under)), om = _mm_movemask_ps(_mm_castsi128_ps(over));
    _mm_storeu_ps(r, yf);
    uint32_t mac = REV4[zm] | (uint32_t)REV4[sm] << 4 | (uint32_t)REV4[um] << 8 | (uint32_t)REV4[om] << 12;
    v.mac = mac;
    uint32_t zsuo = (mac & 0x000F ? 1u : 0) | (mac & 0x00F0 ? 2u : 0) | (mac & 0x0F00 ? 4u : 0) | (mac & 0xF000 ? 8u : 0);
    v.status = (v.status & ~0xFu) | zsuo | (zsuo << 6);
}

// Divider flags: I (0/0, sqrt of a negative) bit 4, D (x/0) bit 5, sticky 10/11.
void div_flags(Vu0& v, bool invalid, bool div0) {
    uint32_t f = (invalid ? 0x10u : 0) | (div0 ? 0x20u : 0);
    v.status = (v.status & ~0x30u) | f | (f << 6);
}

enum class Src { Ft, Bc, Q, I };
enum class Fn { Add, Sub, Madd, Msub, Mul, Max, Min };

// The common arithmetic shape: result = f(fs, b[, acc]) -> fd or ACC. One instance per
// operand source / operation / destination, four lanes at once (the same IEEE results as
// lane by lane: separate multiply and add, MAXPS / MINPS are exactly a > b ? a : b and
// a < b ? a : b).
template <Src S, Fn F, bool ACC> void arith(Vu0& v, const Op& o) {
    __m128 b;
    if constexpr (S == Src::Ft) b = _mm_loadu_ps(v.vf[o.ft()]);
    else if constexpr (S == Src::Bc) b = _mm_set1_ps(v.vf[o.ft()][o.bc()]);
    else if constexpr (S == Src::Q) b = _mm_set1_ps(v.q);
    else b = _mm_set1_ps(v.i);
    const __m128 a = _mm_loadu_ps(v.vf[o.fs()]);
    __m128 x;
    if constexpr (F == Fn::Add) x = _mm_add_ps(a, b);
    else if constexpr (F == Fn::Sub) x = _mm_sub_ps(a, b);
    else if constexpr (F == Fn::Madd) x = _mm_add_ps(_mm_loadu_ps(v.acc), _mm_mul_ps(a, b));
    else if constexpr (F == Fn::Msub) x = _mm_sub_ps(_mm_loadu_ps(v.acc), _mm_mul_ps(a, b));
    else if constexpr (F == Fn::Mul) x = _mm_mul_ps(a, b);
    else if constexpr (F == Fn::Max) x = _mm_max_ps(a, b);
    else x = _mm_min_ps(a, b);
    alignas(16) float r[4];
    _mm_store_ps(r, x);
    if constexpr (F != Fn::Max && F != Fn::Min) fmac_flags(v, o, r);   // MAX/MINI leave the flags alone
    if constexpr (ACC) write_acc(v, o, r);
    else write_vf(v, o.fd(), o, r);
}

uint32_t vumem_addr(uint16_t vi) { return (uint32_t)(vi & 0xFF) * 16; }   // 4 KB = 256 quadwords

void ftoi(Vu0& v, const Op& o, int shift) {
    float r[4];
    float scale = (float)(1u << shift);
    for (int k = 0; k < 4; k++) {
        double x = (double)v.vf[o.fs()][k] * scale;
        int32_t n = x >= 2147483647.0 ? INT32_MAX : (x <= -2147483648.0 ? INT32_MIN : (int32_t)x);
        r[k] = bitsf((uint32_t)n);
    }
    write_vf(v, o.ft(), o, r);
}

void itof(Vu0& v, const Op& o, int shift) {
    float r[4];
    float scale = 1.0f / (float)(1u << shift);
    for (int k = 0; k < 4; k++) r[k] = (float)(int32_t)fbits(v.vf[o.fs()][k]) * scale;
    write_vf(v, o.ft(), o, r);
}

float safe_div(float a, float b) {
    if (b != 0.0f) return a / b;
    return (std::signbit(a) != std::signbit(b)) ? -FLT_MAXV : FLT_MAXV;
}

// The specials (fn 0x3C-0x3F): false for a word this doesn't implement.
bool special2(Vu0& v, const Op& o) {
    uint32_t op2 = (((o.w >> 6) & 0x1F) << 2) | (o.w & 3);
    switch (op2) {
        case 0x00: case 0x01: case 0x02: case 0x03: arith<Src::Bc, Fn::Add, true>(v, o); return true;   // VADDAbc
        case 0x04: case 0x05: case 0x06: case 0x07: arith<Src::Bc, Fn::Sub, true>(v, o); return true;   // VSUBAbc
        case 0x08: case 0x09: case 0x0A: case 0x0B: arith<Src::Bc, Fn::Madd, true>(v, o); return true;  // VMADDAbc
        case 0x0C: case 0x0D: case 0x0E: case 0x0F: arith<Src::Bc, Fn::Msub, true>(v, o); return true;  // VMSUBAbc
        case 0x10: itof(v, o, 0); return true;
        case 0x11: itof(v, o, 4); return true;
        case 0x12: itof(v, o, 12); return true;
        case 0x13: itof(v, o, 15); return true;
        case 0x14: ftoi(v, o, 0); return true;
        case 0x15: ftoi(v, o, 4); return true;
        case 0x16: ftoi(v, o, 12); return true;
        case 0x17: ftoi(v, o, 15); return true;
        case 0x18: case 0x19: case 0x1A: case 0x1B: arith<Src::Bc, Fn::Mul, true>(v, o); return true;   // VMULAbc
        case 0x1C: arith<Src::Q, Fn::Mul, true>(v, o); return true;    // VMULAq
        case 0x1D: {  // VABS
            float r[4];
            for (int k = 0; k < 4; k++) r[k] = std::fabs(v.vf[o.fs()][k]);
            write_vf(v, o.ft(), o, r);
            return true;
        }
        case 0x1E: arith<Src::I, Fn::Mul, true>(v, o); return true;    // VMULAi
        case 0x1F: {  // VCLIPw
            float w = std::fabs(v.vf[o.ft()][3]);
            const float* s = v.vf[o.fs()];
            uint32_t f = 0;
            if (s[0] > w) f |= 0x01;
            if (s[0] < -w) f |= 0x02;
            if (s[1] > w) f |= 0x04;
            if (s[1] < -w) f |= 0x08;
            if (s[2] > w) f |= 0x10;
            if (s[2] < -w) f |= 0x20;
            v.clip = ((v.clip << 6) | f) & 0xFFFFFF;
            return true;
        }
        case 0x20: arith<Src::Q, Fn::Add, true>(v, o); return true;    // VADDAq
        case 0x21: arith<Src::Q, Fn::Madd, true>(v, o); return true;   // VMADDAq
        case 0x22: arith<Src::I, Fn::Add, true>(v, o); return true;    // VADDAi
        case 0x23: arith<Src::I, Fn::Madd, true>(v, o); return true;   // VMADDAi
        case 0x24: arith<Src::Q, Fn::Sub, true>(v, o); return true;    // VSUBAq
        case 0x25: arith<Src::Q, Fn::Msub, true>(v, o); return true;   // VMSUBAq
        case 0x26: arith<Src::I, Fn::Sub, true>(v, o); return true;    // VSUBAi
        case 0x27: arith<Src::I, Fn::Msub, true>(v, o); return true;   // VMSUBAi
        case 0x28: arith<Src::Ft, Fn::Add, true>(v, o); return true;   // VADDA
        case 0x29: arith<Src::Ft, Fn::Madd, true>(v, o); return true;  // VMADDA
        case 0x2A: arith<Src::Ft, Fn::Mul, true>(v, o); return true;   // VMULA
        case 0x2C: arith<Src::Ft, Fn::Sub, true>(v, o); return true;   // VSUBA
        case 0x2D: arith<Src::Ft, Fn::Msub, true>(v, o); return true;  // VMSUBA
        case 0x2E: {  // VOPMULA: ACC.xyz = fs.yzx * ft.zxy
            const float* s = v.vf[o.fs()];
            const float* t = v.vf[o.ft()];
            float r[4] = {s[1] * t[2], s[2] * t[0], s[0] * t[1], v.acc[3]};
            fmac_flags(v, o, r);
            write_acc(v, o, r);
            return true;
        }
        case 0x2F: return true;   // VNOP
        case 0x30: { float r[4]; std::memcpy(r, v.vf[o.fs()], sizeof r); write_vf(v, o.ft(), o, r); return true; }   // VMOVE
        case 0x31: {  // VMR32: rotate fs right by one component into ft
            const float* s = v.vf[o.fs()];
            float r[4] = {s[1], s[2], s[3], s[0]};
            write_vf(v, o.ft(), o, r);
            return true;
        }
        case 0x34: case 0x36: {  // VLQI / VLQD
            uint32_t is = o.is();
            if (op2 == 0x36 && is) v.vi[is]--;
            float r[4];
            std::memcpy(r, &v.mem[vumem_addr(v.vi[is])], 16);
            write_vf(v, o.ft(), o, r);
            if (op2 == 0x34 && is) v.vi[is]++;
            return true;
        }
        case 0x35: case 0x37: {  // VSQI / VSQD: store fs at vi[it]
            uint32_t it = o.it();
            if (op2 == 0x37 && it) v.vi[it]--;
            float* m = reinterpret_cast<float*>(&v.mem[vumem_addr(v.vi[it])]);
            for (int k = 0; k < 4; k++) if (o.comp(k)) std::memcpy(&m[k], &v.vf[o.fs()][k], 4);
            if (op2 == 0x35 && it) v.vi[it]++;
            return true;
        }
        case 0x38: {  // VDIV
            float a = v.vf[o.fs()][o.fsf()], b = v.vf[o.ft()][o.ftf()];
            div_flags(v, a == 0.0f && b == 0.0f, a != 0.0f && b == 0.0f);
            v.q = safe_div(a, b);
            return true;
        }
        case 0x39: {  // VSQRT
            float b = v.vf[o.ft()][o.ftf()];
            div_flags(v, b < 0.0f, false);
            v.q = std::sqrt(std::fabs(b));
            return true;
        }
        case 0x3A: {  // VRSQRT
            float a = v.vf[o.fs()][o.fsf()], b = v.vf[o.ft()][o.ftf()];
            div_flags(v, b < 0.0f || (a == 0.0f && b == 0.0f), a != 0.0f && b == 0.0f);
            v.q = safe_div(a, std::sqrt(std::fabs(b)));
            return true;
        }
        case 0x3B: return true;   // VWAITQ
        case 0x3C: if (o.it()) v.vi[o.it()] = (uint16_t)fbits(v.vf[o.fs()][o.fsf()]); return true;   // VMTIR
        case 0x3D: {  // VMFIR
            float r[4];
            float val = bitsf((uint32_t)(int32_t)(int16_t)v.vi[o.is()]);
            for (int k = 0; k < 4; k++) r[k] = val;
            write_vf(v, o.ft(), o, r);
            return true;
        }
        case 0x3E: case 0x3F: {  // VILWR / VISWR (first enabled component)
            int k = 0;
            while (k < 3 && !o.comp(k)) k++;
            uint8_t* p = &v.mem[vumem_addr(v.vi[o.is()]) + (uint32_t)k * 4];
            if (op2 == 0x3E) { if (o.it()) { uint32_t x; std::memcpy(&x, p, 4); v.vi[o.it()] = (uint16_t)x; } }
            else { uint32_t x = v.vi[o.it()]; std::memcpy(p, &x, 4); }
            return true;
        }
        case 0x40: case 0x41: {  // VRNEXT / VRGET
            if (op2 == 0x40) {
                uint32_t x = fbits(v.r) & 0x7FFFFF;
                uint32_t bit = ((x >> 4) ^ (x >> 22)) & 1;
                x = ((x << 1) | bit) & 0x7FFFFF;
                v.r = bitsf(0x3F800000u | x);
            }
            float r[4] = {v.r, v.r, v.r, v.r};
            write_vf(v, o.ft(), o, r);
            return true;
        }
        case 0x42: v.r = bitsf(0x3F800000u | (fbits(v.vf[o.fs()][o.fsf()]) & 0x7FFFFF)); return true;              // VRINIT
        case 0x43: v.r = bitsf(0x3F800000u | ((fbits(v.r) ^ fbits(v.vf[o.fs()][o.fsf()])) & 0x7FFFFF)); return true;  // VRXOR
        default: return false;
    }
}

void exec_special2(Emu& e, Vu0& v, const Op& o, uint32_t pc) {
    if (!special2(v, o)) halt_unimpl(e, pc, o.w, "special2");
}

}  // namespace

uint32_t Vu0::ctrl_read(int reg) const {
    if (reg < 16) return reg == 0 ? 0 : vi[reg];
    switch (reg) {
        case 16: return status;
        case 17: return mac;
        case 18: return clip;
        case 20: return fbits(r) & 0x7FFFFF;
        case 21: return fbits(i);
        case 22: return fbits(q);
        case 27: return cmsar0;
        case 28: return fbrst;
        case 29: return 0;      // VPU-STAT: VU0/VU1 idle
        default: return 0;
    }
}

void Vu0::ctrl_write(int reg, uint32_t value) {
    if (reg < 16) { if (reg) vi[reg] = (uint16_t)value; return; }
    switch (reg) {
        case 16: status = (status & 0x3Fu) | (value & 0xFC0u); break;   // only the sticky bits are writable
        case 18: clip = value & 0xFFFFFF; break;
        case 20: r = bitsf(0x3F800000u | (value & 0x7FFFFF)); break;
        case 21: i = bitsf(value); break;
        case 22: q = bitsf(value); break;
        case 27: cmsar0 = value; break;
        case 28: fbrst = value & 0x0C0C; break;   // reset bits act immediately; nothing to reset yet
        default: break;
    }
}

namespace {
template <Src S, Fn F> void arith_word(Vu0& v, uint32_t w) { Op o{w}; arith<S, F, false>(v, o); }
template <Src S, Fn F> void arith_acc_word(Vu0& v, uint32_t w) { Op o{w}; arith<S, F, true>(v, o); }
void special2_word(Vu0& v, uint32_t w) { special2(v, Op{w}); }
}  // namespace

bool cop2_arith_shape(uint32_t w, Cop2Shape& o) {
    constexpr int FT = 0, BC = 1, Q = 2, I = 3;
    constexpr int ADD = 0, SUB = 1, MADD = 2, MSUB = 3, MUL = 4, MAX = 5, MIN = 6;
    if (!(w & (1u << 25))) return false;
    auto set = [&](int src, int fn, bool acc) { o = Cop2Shape{src, fn, acc}; return true; };
    if ((w & 63) >= 0x3C) {   // specials: the ACC forms
        switch ((((w >> 6) & 0x1F) << 2) | (w & 3)) {
            case 0x00: case 0x01: case 0x02: case 0x03: return set(BC, ADD, true);
            case 0x04: case 0x05: case 0x06: case 0x07: return set(BC, SUB, true);
            case 0x08: case 0x09: case 0x0A: case 0x0B: return set(BC, MADD, true);
            case 0x0C: case 0x0D: case 0x0E: case 0x0F: return set(BC, MSUB, true);
            case 0x18: case 0x19: case 0x1A: case 0x1B: return set(BC, MUL, true);
            case 0x1C: return set(Q, MUL, true);
            case 0x1E: return set(I, MUL, true);
            case 0x20: return set(Q, ADD, true);
            case 0x21: return set(Q, MADD, true);
            case 0x22: return set(I, ADD, true);
            case 0x23: return set(I, MADD, true);
            case 0x24: return set(Q, SUB, true);
            case 0x25: return set(Q, MSUB, true);
            case 0x26: return set(I, SUB, true);
            case 0x27: return set(I, MSUB, true);
            case 0x28: return set(FT, ADD, true);
            case 0x29: return set(FT, MADD, true);
            case 0x2A: return set(FT, MUL, true);
            case 0x2C: return set(FT, SUB, true);
            case 0x2D: return set(FT, MSUB, true);
            default: return false;
        }
    }
    switch (w & 63) {   // (the same table as exec_cop2's)
        case 0x00: case 0x01: case 0x02: case 0x03: return set(BC, ADD, false);
        case 0x04: case 0x05: case 0x06: case 0x07: return set(BC, SUB, false);
        case 0x08: case 0x09: case 0x0A: case 0x0B: return set(BC, MADD, false);
        case 0x0C: case 0x0D: case 0x0E: case 0x0F: return set(BC, MSUB, false);
        case 0x10: case 0x11: case 0x12: case 0x13: return set(BC, MAX, false);
        case 0x14: case 0x15: case 0x16: case 0x17: return set(BC, MIN, false);
        case 0x18: case 0x19: case 0x1A: case 0x1B: return set(BC, MUL, false);
        case 0x1C: return set(Q, MUL, false);
        case 0x1D: return set(I, MAX, false);
        case 0x1E: return set(I, MUL, false);
        case 0x1F: return set(I, MIN, false);
        case 0x20: return set(Q, ADD, false);
        case 0x21: return set(Q, MADD, false);
        case 0x22: return set(I, ADD, false);
        case 0x23: return set(I, MADD, false);
        case 0x24: return set(Q, SUB, false);
        case 0x25: return set(Q, MSUB, false);
        case 0x26: return set(I, SUB, false);
        case 0x27: return set(I, MSUB, false);
        case 0x28: return set(FT, ADD, false);
        case 0x29: return set(FT, MADD, false);
        case 0x2A: return set(FT, MUL, false);
        case 0x2B: return set(FT, MAX, false);
        case 0x2C: return set(FT, SUB, false);
        case 0x2D: return set(FT, MSUB, false);
        case 0x2F: return set(FT, MIN, false);
        default: return false;
    }
}

namespace {
template <bool ACC, Src S> Cop2Arith arith_pick(int fn) {
    switch (fn) {
        case 0: return ACC ? arith_acc_word<S, Fn::Add> : arith_word<S, Fn::Add>;
        case 1: return ACC ? arith_acc_word<S, Fn::Sub> : arith_word<S, Fn::Sub>;
        case 2: return ACC ? arith_acc_word<S, Fn::Madd> : arith_word<S, Fn::Madd>;
        case 3: return ACC ? arith_acc_word<S, Fn::Msub> : arith_word<S, Fn::Msub>;
        case 4: return ACC ? arith_acc_word<S, Fn::Mul> : arith_word<S, Fn::Mul>;
        case 5: return arith_word<S, Fn::Max>;   // (no ACC forms)
        default: return arith_word<S, Fn::Min>;
    }
}
template <bool ACC> Cop2Arith arith_pick(int src, int fn) {
    switch (src) {
        case 0: return arith_pick<ACC, Src::Ft>(fn);
        case 1: return arith_pick<ACC, Src::Bc>(fn);
        case 2: return arith_pick<ACC, Src::Q>(fn);
        default: return arith_pick<ACC, Src::I>(fn);
    }
}
}  // namespace

Cop2Arith cop2_arith_fn(uint32_t w) {
    Cop2Shape sh;
    if (cop2_arith_shape(w, sh)) return sh.acc ? arith_pick<true>(sh.src, sh.fn) : arith_pick<false>(sh.src, sh.fn);
    if (!(w & (1u << 25)) || (w & 63) < 0x3C) return nullptr;
    switch ((((w >> 6) & 0x1F) << 2) | (w & 3)) {   // the other specials, through special2
        case 0x10: case 0x11: case 0x12: case 0x13: case 0x14: case 0x15: case 0x16: case 0x17:   // ITOF / FTOI
        case 0x1D: case 0x1F: case 0x2E: case 0x2F: case 0x30: case 0x31:                         // VABS VCLIP VOPMULA VNOP VMOVE VMR32
        case 0x34: case 0x35: case 0x36: case 0x37: case 0x38: case 0x39: case 0x3A: case 0x3B:   // VLQI.. VSQD, VDIV VSQRT VRSQRT VWAITQ
        case 0x3C: case 0x3D: case 0x3E: case 0x3F: case 0x40: case 0x41: case 0x42: case 0x43:   // VMTIR VMFIR VILWR VISWR VR*
            return special2_word;
        default: return nullptr;
    }
}

void exec_cop2(Emu& e, uint32_t w, uint32_t pc) {
    Cpu& c = e.cpu;
    Vu0& v = e.vu0;
    Op o{w};
    uint32_t rs = (w >> 21) & 31, rt = (w >> 16) & 31, rd = (w >> 11) & 31;

    if (!(w & (1u << 25))) {   // register transfers and branches
        switch (rs) {
            case 0x01: {  // QMFC2 rt, vf[rd]
                uint32_t x[4];
                std::memcpy(x, v.vf[rd], 16);
                c.gpr[rt].lo = (uint64_t)x[0] | ((uint64_t)x[1] << 32);
                c.gpr[rt].hi = (uint64_t)x[2] | ((uint64_t)x[3] << 32);
                return;
            }
            case 0x02: c.gpr[rt].lo = (uint64_t)(int64_t)(int32_t)v.ctrl_read((int)rd); return;   // CFC2
            case 0x05: {  // QMTC2 rt, vf[rd]
                if (rd == 0) return;
                uint32_t x[4] = {(uint32_t)c.gpr[rt].lo, (uint32_t)(c.gpr[rt].lo >> 32),
                                 (uint32_t)c.gpr[rt].hi, (uint32_t)(c.gpr[rt].hi >> 32)};
                std::memcpy(v.vf[rd], x, 16);
                return;
            }
            case 0x06: v.ctrl_write((int)rd, (uint32_t)c.gpr[rt].lo); return;   // CTC2
            case 0x08: {  // BC2F/BC2T/BC2FL/BC2TL: condition = VU0 busy (never)
                bool cond = false;
                bool want = rt & 1, likely = rt & 2;
                if (cond == want) {
                    c.branch_pending = true;
                    c.branch_target = pc + 4 + (uint32_t)((int64_t)(int16_t)(w & 0xFFFF) << 2);
                } else if (likely) {
                    c.pc = pc + 8;
                }
                return;
            }
            default: halt_unimpl(e, pc, w, "COP2 transfer"); return;
        }
    }

    uint32_t fn = w & 63;
    switch (fn) {
        case 0x00: case 0x01: case 0x02: case 0x03: arith<Src::Bc, Fn::Add, false>(v, o); return;   // VADDbc
        case 0x04: case 0x05: case 0x06: case 0x07: arith<Src::Bc, Fn::Sub, false>(v, o); return;   // VSUBbc
        case 0x08: case 0x09: case 0x0A: case 0x0B: arith<Src::Bc, Fn::Madd, false>(v, o); return;  // VMADDbc
        case 0x0C: case 0x0D: case 0x0E: case 0x0F: arith<Src::Bc, Fn::Msub, false>(v, o); return;  // VMSUBbc
        case 0x10: case 0x11: case 0x12: case 0x13: arith<Src::Bc, Fn::Max, false>(v, o); return;   // VMAXbc
        case 0x14: case 0x15: case 0x16: case 0x17: arith<Src::Bc, Fn::Min, false>(v, o); return;   // VMINIbc
        case 0x18: case 0x19: case 0x1A: case 0x1B: arith<Src::Bc, Fn::Mul, false>(v, o); return;   // VMULbc
        case 0x1C: arith<Src::Q, Fn::Mul, false>(v, o); return;    // VMULq
        case 0x1D: arith<Src::I, Fn::Max, false>(v, o); return;    // VMAXi
        case 0x1E: arith<Src::I, Fn::Mul, false>(v, o); return;    // VMULi
        case 0x1F: arith<Src::I, Fn::Min, false>(v, o); return;    // VMINIi
        case 0x20: arith<Src::Q, Fn::Add, false>(v, o); return;    // VADDq
        case 0x21: arith<Src::Q, Fn::Madd, false>(v, o); return;   // VMADDq
        case 0x22: arith<Src::I, Fn::Add, false>(v, o); return;    // VADDi
        case 0x23: arith<Src::I, Fn::Madd, false>(v, o); return;   // VMADDi
        case 0x24: arith<Src::Q, Fn::Sub, false>(v, o); return;    // VSUBq
        case 0x25: arith<Src::Q, Fn::Msub, false>(v, o); return;   // VMSUBq
        case 0x26: arith<Src::I, Fn::Sub, false>(v, o); return;    // VSUBi
        case 0x27: arith<Src::I, Fn::Msub, false>(v, o); return;   // VMSUBi
        case 0x28: arith<Src::Ft, Fn::Add, false>(v, o); return;   // VADD
        case 0x29: arith<Src::Ft, Fn::Madd, false>(v, o); return;  // VMADD
        case 0x2A: arith<Src::Ft, Fn::Mul, false>(v, o); return;   // VMUL
        case 0x2B: arith<Src::Ft, Fn::Max, false>(v, o); return;   // VMAX
        case 0x2C: arith<Src::Ft, Fn::Sub, false>(v, o); return;   // VSUB
        case 0x2D: arith<Src::Ft, Fn::Msub, false>(v, o); return;  // VMSUB
        case 0x2E: {  // VOPMSUB: fd.xyz = ACC.xyz - fs.yzx * ft.zxy
            const float* s = v.vf[o.fs()];
            const float* t = v.vf[o.ft()];
            float r[4] = {v.acc[0] - s[1] * t[2], v.acc[1] - s[2] * t[0], v.acc[2] - s[0] * t[1], 0.0f};
            fmac_flags(v, o, r);
            write_vf(v, o.fd(), o, r);
            return;
        }
        case 0x2F: arith<Src::Ft, Fn::Min, false>(v, o); return;   // VMINI
        case 0x30: if (o.id()) v.vi[o.id()] = (uint16_t)(v.vi[o.is()] + v.vi[o.it()]); return;   // VIADD
        case 0x31: if (o.id()) v.vi[o.id()] = (uint16_t)(v.vi[o.is()] - v.vi[o.it()]); return;   // VISUB
        case 0x32: {  // VIADDI it = is + imm5
            int32_t imm = (int32_t)((w >> 6) & 31);
            if (imm & 16) imm -= 32;
            if (o.it()) v.vi[o.it()] = (uint16_t)(v.vi[o.is()] + imm);
            return;
        }
        case 0x34: if (o.id()) v.vi[o.id()] = v.vi[o.is()] & v.vi[o.it()]; return;   // VIAND
        case 0x35: if (o.id()) v.vi[o.id()] = v.vi[o.is()] | v.vi[o.it()]; return;   // VIOR
        case 0x38: {  // VCALLMS imm15 (doublewords)
            static long calls_to_log = std::getenv("MGO_VU0_CALLS") ? std::atol(std::getenv("MGO_VU0_CALLS")) : 0;
            uint32_t start = ((w >> 6) & 0x7FFF) * 8;
            if (calls_to_log > 0) {   // debugging: who calls which VU0 program, inputs and vi15 result
                std::printf("run %llu: ", (unsigned long long)(e.gs ? e.gs->vu0_programs + 1 : 0));
                std::printf("vcallms 0x%03X from 0x%08X  vf1(%g,%g,%g,%g) vf2(%g,%g,%g,%g) vi1=%X vi15=%X", start, pc, v.vf[1][0], v.vf[1][1],
                            v.vf[1][2], v.vf[1][3], v.vf[2][0], v.vf[2][1], v.vf[2][2], v.vf[2][3], v.vi[1], v.vi[15]);
            }
            static bool dumped = false;
            if (calls_to_log > 0 && !dumped && pc == 0x0015A6E4u && e.gs) {   // debugging: VU0 code + data at the HZD call
                dumped = true;
                if (FILE* f = std::fopen("disc/states/vu0_at_hzd.bin", "wb")) {
                    std::fwrite(e.gs->vu0_code.data(), 1, e.gs->vu0_code.size(), f);
                    std::fwrite(v.mem, 1, sizeof v.mem, f);
                    std::fclose(f);
                }
            }
            if (e.gs) e.gs->vu0_run(start);
            if (calls_to_log > 0) {
                std::printf(" -> vi15=%X vi1=%X out vf1(%g,%g,%g,%g) vf2(%g,%g,%g,%g)\n", v.vi[15], v.vi[1], v.vf[1][0], v.vf[1][1], v.vf[1][2],
                            v.vf[1][3], v.vf[2][0], v.vf[2][1], v.vf[2][2], v.vf[2][3]);
                calls_to_log--;
            }
            return;
        }
        case 0x39: if (e.gs) e.gs->vu0_run(v.cmsar0 * 8); return;              // VCALLMSR: start at CMSAR0
        case 0x3C: case 0x3D: case 0x3E: case 0x3F: exec_special2(e, v, o, pc); return;
        default: halt_unimpl(e, pc, w, "special1"); return;
    }
}

void exec_lqc2(Emu& e, uint32_t w, uint32_t pc) {
    uint32_t base = (w >> 21) & 31, ft = (w >> 16) & 31;
    uint32_t a = (uint32_t)(e.cpu.gpr[base].lo + (uint64_t)(int64_t)(int16_t)(w & 0xFFFF)) & ~15u;
    if (ft == 0) return;
    for (int k = 0; k < 4; k++) e.vu0.vf[ft][k] = bitsf(e.mem.read32(a + (uint32_t)k * 4));
}

void exec_sqc2(Emu& e, uint32_t w, uint32_t pc) {
    uint32_t base = (w >> 21) & 31, ft = (w >> 16) & 31;
    uint32_t a = (uint32_t)(e.cpu.gpr[base].lo + (uint64_t)(int64_t)(int16_t)(w & 0xFFFF)) & ~15u;
    for (int k = 0; k < 4; k++) e.mem.write32(a + (uint32_t)k * 4, fbits(e.vu0.vf[ft][k]));
}
