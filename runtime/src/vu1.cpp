#include "vu1.h"

#include <cmath>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <emmintrin.h>

#include "gs.h"
#include "vu_jit.h"

namespace {
constexpr float FMAX = 3.4028235e38f;

inline uint32_t fbits(float f) { uint32_t u; std::memcpy(&u, &f, 4); return u; }
inline float bitsf(uint32_t u) { float f; std::memcpy(&f, &u, 4); return f; }
inline float clampf(float x) {
    uint32_t u = fbits(x);
    if ((u & 0x7F800000u) != 0x7F800000u) return x;   // finite
    return (u >> 31) ? -FMAX : FMAX;                  // inf/NaN: +-max by sign
}
inline float safe_div(float a, float b) {
    if (b != 0.0f) return clampf(a / b);
    return (std::signbit(a) != std::signbit(b)) ? -FMAX : FMAX;
}
inline int32_t sext(uint32_t v, int bits) { return (int32_t)(v << (32 - bits)) >> (32 - bits); }

// Four lanes at once (SSE2): IEEE single add/sub/mul give the same results as the
// scalar code, MAXPS/MINPS are defined as (a > b ? a : b) / (a < b ? a : b), and
// there is no FMA. Non-finite results become +-FLT_MAX by sign (VU has no inf/NaN).
inline __m128 clamp4(__m128 x) {
    __m128i bits = _mm_castps_si128(x);
    __m128i nonfin = _mm_cmpeq_epi32(_mm_and_si128(bits, _mm_set1_epi32(0x7F800000)), _mm_set1_epi32(0x7F800000));
    __m128i repl = _mm_or_si128(_mm_and_si128(bits, _mm_set1_epi32((int)0x80000000u)), _mm_set1_epi32(0x7F7FFFFF));
    return _mm_castsi128_ps(_mm_or_si128(_mm_and_si128(nonfin, repl), _mm_andnot_si128(nonfin, bits)));
}

// Upper arithmetic, specialised per operand kind and operation.
// Kind: 0 ft, 1 broadcast ft.bc, 2 Q, 3 I. Op: 0 add 1 sub 2 madd 3 msub 4 mul 5 max 6 min.
template <int Kind, int Op, bool ToAcc>
void up_arith(Vu1& u, uint32_t upper, uint32_t, Vu1::Write& wr) {
    uint32_t dest = (upper >> 21) & 15, ft = (upper >> 16) & 31, fs = (upper >> 11) & 31, fd = (upper >> 6) & 31;
    __m128 b;
    if (Kind == 0) b = _mm_loadu_ps(u.vf[ft]);
    else if (Kind == 1) b = _mm_set1_ps(u.vf[ft][upper & 3]);
    else if (Kind == 2) b = _mm_set1_ps(u.q);
    else b = _mm_set1_ps(u.i);
    __m128 a = _mm_loadu_ps(u.vf[fs]);
    __m128 x;
    if (Op == 0) x = _mm_add_ps(a, b);
    else if (Op == 1) x = _mm_sub_ps(a, b);
    else if (Op == 2) x = _mm_add_ps(_mm_loadu_ps(u.acc), _mm_mul_ps(a, b));
    else if (Op == 3) x = _mm_sub_ps(_mm_loadu_ps(u.acc), _mm_mul_ps(a, b));
    else if (Op == 4) x = _mm_mul_ps(a, b);
    else if (Op == 5) x = _mm_max_ps(a, b);
    else x = _mm_min_ps(a, b);
    _mm_storeu_ps(wr.v, clamp4(x));
    wr.target = ToAcc ? 32 : (int)fd;
    wr.mask = dest;
    wr.flags = Op <= 4;
}

// dest field (x = bit 3 ... w = bit 0) <-> SSE lane order (x = lane 0).
constexpr uint8_t REV4[16] = {0, 8, 4, 12, 2, 10, 6, 14, 1, 9, 5, 13, 3, 11, 7, 15};
inline __m128i dest_lanes(uint32_t dest) {
    return _mm_set_epi32((dest & 1) ? -1 : 0, (dest & 2) ? -1 : 0, (dest & 4) ? -1 : 0, (dest & 8) ? -1 : 0);
}

// ---- upper ops as handlers (decoded once per instruction word) ----
using Write = Vu1::Write;

void up_opmsub(Vu1& u, uint32_t upper, uint32_t, Write& wr) {
    uint32_t dest = (upper >> 21) & 15, ft = (upper >> 16) & 31, fs = (upper >> 11) & 31, fd = (upper >> 6) & 31;
    const float* s = u.vf[fs]; const float* t = u.vf[ft];
    float v[4] = {u.acc[0] - s[1] * t[2], u.acc[1] - s[2] * t[0], u.acc[2] - s[0] * t[1], 0};
    for (int k = 0; k < 4; k++) wr.v[k] = clampf(v[k]);
    wr.target = (int)fd; wr.mask = dest; wr.flags = true;
}

void up_opmula(Vu1& u, uint32_t upper, uint32_t, Write& wr) {
    uint32_t dest = (upper >> 21) & 15, ft = (upper >> 16) & 31, fs = (upper >> 11) & 31;
    const float* s = u.vf[fs]; const float* t = u.vf[ft];
    float v[4] = {s[1] * t[2], s[2] * t[0], s[0] * t[1], u.acc[3]};
    for (int k = 0; k < 4; k++) wr.v[k] = clampf(v[k]);
    wr.target = 32; wr.mask = dest; wr.flags = true;
}

template <int Sc>
void up_itof(Vu1& u, uint32_t upper, uint32_t, Write& wr) {   // ITOF0/4/12/15
    static const float sc[4] = {1.0f, 1.0f / 16, 1.0f / 4096, 1.0f / 32768};
    uint32_t dest = (upper >> 21) & 15, ft = (upper >> 16) & 31, fs = (upper >> 11) & 31;
    for (int k = 0; k < 4; k++) wr.v[k] = (float)(int32_t)fbits(u.vf[fs][k]) * sc[Sc];
    wr.target = (int)ft; wr.mask = dest;
}

template <int Sc>
void up_ftoi(Vu1& u, uint32_t upper, uint32_t, Write& wr) {   // FTOI0/4/12/15
    static const double sc[4] = {1.0, 16.0, 4096.0, 32768.0};
    uint32_t dest = (upper >> 21) & 15, ft = (upper >> 16) & 31, fs = (upper >> 11) & 31;
    for (int k = 0; k < 4; k++) {
        double x = (double)u.vf[fs][k] * sc[Sc];
        int32_t n = x >= 2147483647.0 ? INT32_MAX : (x <= -2147483648.0 ? INT32_MIN : (int32_t)x);
        wr.v[k] = bitsf((uint32_t)n);
    }
    wr.target = (int)ft; wr.mask = dest;
}

void up_abs(Vu1& u, uint32_t upper, uint32_t, Write& wr) {
    uint32_t dest = (upper >> 21) & 15, ft = (upper >> 16) & 31, fs = (upper >> 11) & 31;
    for (int k = 0; k < 4; k++) wr.v[k] = std::fabs(u.vf[fs][k]);
    wr.target = (int)ft; wr.mask = dest;
}

void up_clip(Vu1& u, uint32_t upper, uint32_t, Write&) {   // CLIPw
    uint32_t ft = (upper >> 16) & 31, fs = (upper >> 11) & 31;
    float w = std::fabs(u.vf[ft][3]);
    const float* s = u.vf[fs];
    uint32_t f = 0;
    if (s[0] > w) f |= 0x01;
    if (s[0] < -w) f |= 0x02;
    if (s[1] > w) f |= 0x04;
    if (s[1] < -w) f |= 0x08;
    if (s[2] > w) f |= 0x10;
    if (s[2] < -w) f |= 0x20;
    u.clip_shadow = ((u.clip_shadow << 6) | f) & 0xFFFFFF;
    u.push_clip(u.clip_shadow);
}

void up_nop(Vu1&, uint32_t, uint32_t, Write&) {}

void up_unknown(Vu1& u, uint32_t upper, uint32_t pc_now, Write&) {
    u.errors++;
    if (u.errors <= 5) std::printf("[vu1] unknown upper op 0x%08X at 0x%04X\n", upper, pc_now);
}

inline void exec_upper(Vu1& u, uint32_t upper, uint32_t pc_now, Write& wr) {
    uint32_t fn = upper & 63;
    if (fn < 0x3C) {
        switch (fn) {
            case 0x00: case 0x01: case 0x02: case 0x03: return up_arith<1, 0, false>(u, upper, pc_now, wr);
            case 0x04: case 0x05: case 0x06: case 0x07: return up_arith<1, 1, false>(u, upper, pc_now, wr);
            case 0x08: case 0x09: case 0x0A: case 0x0B: return up_arith<1, 2, false>(u, upper, pc_now, wr);
            case 0x0C: case 0x0D: case 0x0E: case 0x0F: return up_arith<1, 3, false>(u, upper, pc_now, wr);
            case 0x10: case 0x11: case 0x12: case 0x13: return up_arith<1, 5, false>(u, upper, pc_now, wr);
            case 0x14: case 0x15: case 0x16: case 0x17: return up_arith<1, 6, false>(u, upper, pc_now, wr);
            case 0x18: case 0x19: case 0x1A: case 0x1B: return up_arith<1, 4, false>(u, upper, pc_now, wr);
            case 0x1C: return up_arith<2, 4, false>(u, upper, pc_now, wr);
            case 0x1D: return up_arith<3, 5, false>(u, upper, pc_now, wr);
            case 0x1E: return up_arith<3, 4, false>(u, upper, pc_now, wr);
            case 0x1F: return up_arith<3, 6, false>(u, upper, pc_now, wr);
            case 0x20: return up_arith<2, 0, false>(u, upper, pc_now, wr);
            case 0x21: return up_arith<2, 2, false>(u, upper, pc_now, wr);
            case 0x22: return up_arith<3, 0, false>(u, upper, pc_now, wr);
            case 0x23: return up_arith<3, 2, false>(u, upper, pc_now, wr);
            case 0x24: return up_arith<2, 1, false>(u, upper, pc_now, wr);
            case 0x25: return up_arith<2, 3, false>(u, upper, pc_now, wr);
            case 0x26: return up_arith<3, 1, false>(u, upper, pc_now, wr);
            case 0x27: return up_arith<3, 3, false>(u, upper, pc_now, wr);
            case 0x28: return up_arith<0, 0, false>(u, upper, pc_now, wr);
            case 0x29: return up_arith<0, 2, false>(u, upper, pc_now, wr);
            case 0x2A: return up_arith<0, 4, false>(u, upper, pc_now, wr);
            case 0x2B: return up_arith<0, 5, false>(u, upper, pc_now, wr);
            case 0x2C: return up_arith<0, 1, false>(u, upper, pc_now, wr);
            case 0x2D: return up_arith<0, 3, false>(u, upper, pc_now, wr);
            case 0x2E: return up_opmsub(u, upper, pc_now, wr);
            case 0x2F: return up_arith<0, 6, false>(u, upper, pc_now, wr);
            default: return up_unknown(u, upper, pc_now, wr);
        }
    }
    uint32_t op2 = (((upper >> 6) & 0x1F) << 2) | (upper & 3);
    switch (op2) {
        case 0x00: case 0x01: case 0x02: case 0x03: return up_arith<1, 0, true>(u, upper, pc_now, wr);
        case 0x04: case 0x05: case 0x06: case 0x07: return up_arith<1, 1, true>(u, upper, pc_now, wr);
        case 0x08: case 0x09: case 0x0A: case 0x0B: return up_arith<1, 2, true>(u, upper, pc_now, wr);
        case 0x0C: case 0x0D: case 0x0E: case 0x0F: return up_arith<1, 3, true>(u, upper, pc_now, wr);
        case 0x10: return up_itof<0>(u, upper, pc_now, wr);
        case 0x11: return up_itof<1>(u, upper, pc_now, wr);
        case 0x12: return up_itof<2>(u, upper, pc_now, wr);
        case 0x13: return up_itof<3>(u, upper, pc_now, wr);
        case 0x14: return up_ftoi<0>(u, upper, pc_now, wr);
        case 0x15: return up_ftoi<1>(u, upper, pc_now, wr);
        case 0x16: return up_ftoi<2>(u, upper, pc_now, wr);
        case 0x17: return up_ftoi<3>(u, upper, pc_now, wr);
        case 0x18: case 0x19: case 0x1A: case 0x1B: return up_arith<1, 4, true>(u, upper, pc_now, wr);
        case 0x1C: return up_arith<2, 4, true>(u, upper, pc_now, wr);
        case 0x1D: return up_abs(u, upper, pc_now, wr);
        case 0x1E: return up_arith<3, 4, true>(u, upper, pc_now, wr);
        case 0x1F: return up_clip(u, upper, pc_now, wr);
        case 0x20: return up_arith<2, 0, true>(u, upper, pc_now, wr);
        case 0x21: return up_arith<2, 2, true>(u, upper, pc_now, wr);
        case 0x22: return up_arith<3, 0, true>(u, upper, pc_now, wr);
        case 0x23: return up_arith<3, 2, true>(u, upper, pc_now, wr);
        case 0x24: return up_arith<2, 1, true>(u, upper, pc_now, wr);
        case 0x25: return up_arith<2, 3, true>(u, upper, pc_now, wr);
        case 0x26: return up_arith<3, 1, true>(u, upper, pc_now, wr);
        case 0x27: return up_arith<3, 3, true>(u, upper, pc_now, wr);
        case 0x28: return up_arith<0, 0, true>(u, upper, pc_now, wr);
        case 0x29: return up_arith<0, 2, true>(u, upper, pc_now, wr);
        case 0x2A: return up_arith<0, 4, true>(u, upper, pc_now, wr);
        case 0x2C: return up_arith<0, 1, true>(u, upper, pc_now, wr);
        case 0x2D: return up_arith<0, 3, true>(u, upper, pc_now, wr);
        case 0x2E: return up_opmula(u, upper, pc_now, wr);
        case 0x2F: case 0x2B: return up_nop(u, upper, pc_now, wr);
        default: return up_unknown(u, upper, pc_now, wr);
    }
}

}  // namespace

Vu1::Vu1(Gs& g) : gs(g) {
    vf[0][3] = 1.0f;
    attach(gs.vu1_code.data(), (uint32_t)gs.vu1_code.size(), gs.vu1_data.data(), (uint32_t)gs.vu1_data.size(), false);
    if (const char* e = std::getenv("MGO_VU_JIT")) jit_enabled = std::atoi(e) != 0;
}

Vu1::~Vu1() { vu_jit_free(jit); }

void Vu1::commit(const Write& wr) {
    if (wr.target <= 0 && !wr.flags) return;
    __m128i v = _mm_castps_si128(_mm_loadu_ps(wr.v));
    if (wr.target > 0) {
        float* dst = wr.target == 32 ? acc : vf[wr.target];
        __m128i m = dest_lanes(wr.mask), old = _mm_castps_si128(_mm_loadu_ps(dst));
        _mm_storeu_ps(dst, _mm_castsi128_ps(_mm_or_si128(_mm_and_si128(m, v), _mm_andnot_si128(m, old))));
    }
    if (wr.flags) {   // MAC: zero (either sign) in bits 0-3, negative non-zero in 4-7; x = bit 3
        __m128i zero = _mm_cmpeq_epi32(_mm_and_si128(v, _mm_set1_epi32(0x7FFFFFFF)), _mm_setzero_si128());
        uint32_t zm = REV4[_mm_movemask_ps(_mm_castsi128_ps(zero))];
        uint32_t sm = REV4[_mm_movemask_ps(_mm_castsi128_ps(v))] & ~zm;
        push_mac(((zm & wr.mask) | ((sm & wr.mask) << 4)));
    }
}

void Vu1::jit_lower(Vu1* u, uint32_t lower, uint32_t pc) {
    bool branch = false;
    uint32_t target = 0;
    u->exec_lower(lower, pc, branch, target);   // (never a branch: those are compiled)
}
void Vu1::jit_upper(Vu1* u, uint32_t upper, uint32_t pc, Write* wr) { *wr = Write{}; exec_upper(*u, upper, pc, *wr); }
void Vu1::jit_commit(Vu1* u, Write* wr) { u->commit(*wr); }
void Vu1::jit_land(Vu1* u, Slot* s) { u->apply_slot(*s); }

void Vu1::xgkick(uint32_t addr) {
    kicks++;
    GifPath& path = gs.path[0];
    path = GifPath{};
    for (uint32_t n = 0; n < 65536; n++) {
        uint8_t* q = &data_mem[(addr & data_qw_mask) * 16];
        bool tag = !path.in_packet;
        bool eop = tag && ((q[1] >> 7) & 1);   // EOP = bit 15 of the tag
        gs.gif_qword(0, q);
        addr++;
        if (!path.in_packet && (eop || (!tag && path.eop))) break;
    }
}

void Vu1::settle(bool all) {
    // (Called every instruction.) Results are queued in issue order and all land
    // issue + 4, so the due ones are a prefix of the queue.
    size_t n = pending.n, due = 0;
    if (all) due = n;
    else while (due < n && pending.e[due].at <= tick) due++;
    if (due) {
        // Due results in issue order; an FSSET (kind 2) lands after the FMAC flags due
        // at the same time, so the FMAC paired with it doesn't leak into the cleared
        // sticky bits (the HZD collision microcode relies on that).
        uint32_t fsset = 0;
        bool have_fsset = false;
        uint64_t fsset_at = 0;
        for (size_t k = 0; k < due; k++) {
            const Pending& e = pending.e[k];
            if (have_fsset && e.at > fsset_at) { status = (status & 0x3F) | fsset; have_fsset = false; }
            if (e.kind == 0) {
                mac = e.value;
                uint32_t st = (e.value & 0xF ? 1u : 0) | (e.value & 0xF0 ? 2u : 0);
                status = (status & 0xFC0) | st | (st << 6);
            } else if (e.kind == 1) {
                clip = e.value;
            } else {
                fsset = e.value; have_fsset = true; fsset_at = e.at;
            }
        }
        if (have_fsset) status = (status & 0x3F) | fsset;
        for (size_t k = due; k < n; k++) pending.e[k - due] = pending.e[k];
        pending.n = (uint32_t)(n - due);
    }
    // Ring: the slot due now, or (all) everything still in flight, in landing order.
    if (all) for (uint64_t t = tick; t <= tick + 4; t++) { Slot& sl = ring[t & 7]; if (sl.has) apply_slot(sl); }
    else { Slot& sl = ring[tick & 7]; if (sl.has) apply_slot(sl); }
    if (q_pending && (all || tick >= q_ready)) { q = q_next; q_pending = false; }
}

void Vu1::set_q(float v, int latency) {
    if (q_pending) q = q_next;
    q_next = v;
    q_ready = tick + (uint64_t)latency;
    q_pending = true;
}

void Vu1::run(uint32_t start) {
    programs++;
    if (start != 0xFFFFFFFFu) pc = start & code_mask;
    bool branch_pending = false, end_pending = false;
    uint32_t branch_target = 0;
    const uint8_t* code = code_mem;
    const bool tracing = trace_program && programs >= trace_program && programs <= (trace_until ? trace_until : trace_program);   // debugging
    float snap_vf[32][4];
    uint16_t snap_vi[16];
    float snap_q = 0;
    if (jit_enabled && !tracing && !jit && !(jit = vu_jit_new(*this))) jit_enabled = false;
    VuJit* const jt = (jit_enabled && !tracing) ? jit : nullptr;
    for (uint32_t steps = 0; steps < 1'000'000;) {
        // Compiled blocks start with no branch or E-bit pending (they include their
        // own delay slots); the interpreter takes the steps in between.
        if (jt && !branch_pending && !end_pending && !pending.n) {
            int r = vu_jit_step(*jt, steps);
            if (r > 0) { settle(true); return; }
            if (r == 0) continue;
        }
        steps++;
        uint32_t lower, upper;
        std::memcpy(&lower, code + (pc & code_mask), 4);
        std::memcpy(&upper, code + ((pc + 4) & code_mask), 4);
        uint32_t pc_now = pc;
        recent[steps & 31] = pc_now;
        if (tracing) { std::memcpy(snap_vf, vf, sizeof vf); std::memcpy(snap_vi, vi, sizeof vi); snap_q = q; }
        tick++;
        if (pending.n) settle(false);   // (entries from an older savestate)
        else {
            Slot& sl = ring[tick & 7];
            if (sl.has) apply_slot(sl);
            if (q_pending && tick >= q_ready) { q = q_next; q_pending = false; }
        }
        // WAITQ stalls the whole instruction pair until Q is ready, so an upper
        // MULQ/ADDQ/... beside it already sees the new Q (the clipper's output loop
        // does "mulq + waitq" right after each DIV; the old Q gave wild vertices).
        if ((lower & 0x800007FFu) == 0x800003BFu && q_pending) { q = q_next; q_pending = false; }
        pc = (pc + 8) & code_mask;
        instructions++;

        // ---- upper (FMAC) ----
        Write wr;
        exec_upper(*this, upper, pc_now, wr);

        // ---- lower (or the I-register immediate) ----
        bool branch = false;
        uint32_t target = 0;
        if (upper & 0x80000000u) {
            i = bitsf(lower);   // LOI
        } else if (lower != 0x8000033Cu && !exec_lower(lower, pc_now, branch, target)) {   // (0x8000033C = NOP)
            return;
        }

        // ---- commit the upper result ----
        commit(wr);

        if (tracing) {
            std::printf("%04X %08X %08X", pc_now, upper, lower);
            for (int k = 1; k < 32; k++)
                if (std::memcmp(snap_vf[k], vf[k], sizeof vf[k]))
                    std::printf("  vf%d=(%g,%g,%g,%g)", k, vf[k][0], vf[k][1], vf[k][2], vf[k][3]);
            for (int k = 1; k < 16; k++)
                if (snap_vi[k] != vi[k]) std::printf("  vi%d=0x%X", k, vi[k]);
            if (snap_q != q) std::printf("  q=%g", q);
            std::printf("  clip=%06X\n", clip & 0xFFFFFF);
        }
        if (branch_pending) { pc = branch_target; branch_pending = false; }
        if (branch) { branch_pending = true; branch_target = target & code_mask; }
        if (end_pending) { settle(true); return; }
        if (upper & 0x40000000u) end_pending = true;   // E bit: one more pair (delay slot), then stop
    }
    settle(true);   // (don't leave results in flight for the next program)
    errors++;
    if (errors <= 3) {
        std::printf("[vu1] microprogram did not end (started at 0x%04X); last pcs:", start);
        for (int k = 0; k < 32; k++) std::printf(" %04X", recent[k]);
        std::printf("\n");
    }
    if (!hang_dump.empty()) {
        if (FILE* f = std::fopen(hang_dump.c_str(), "wb")) {
            std::fwrite(gs.vu1_code.data(), 1, gs.vu1_code.size(), f);
            std::fwrite(gs.vu1_data.data(), 1, gs.vu1_data.size(), f);
            std::fwrite(vf, 1, sizeof vf, f);
            std::fwrite(vi, 1, sizeof vi, f);
            std::fclose(f);
            std::printf("[vu1] code/data/registers written to %s\n", hang_dump.c_str());
        }
        hang_dump.clear();
    }
}

bool Vu1::exec_lower(uint32_t w, uint32_t pc_now, bool& branch, uint32_t& target) {
    uint32_t op = w >> 25;
    uint32_t dest = (w >> 21) & 15, it = (w >> 16) & 15, is = (w >> 11) & 15, id = (w >> 6) & 15;
    uint32_t ftr = (w >> 16) & 31, fsr = (w >> 11) & 31;
    int32_t imm11 = sext(w & 0x7FF, 11);
    auto setvi = [&](uint32_t r, uint32_t v) { if (r) vi[r] = (uint16_t)v; };
    auto mem = [&](uint32_t qw) -> uint8_t* { return &data_mem[(qw & data_qw_mask) * 16]; };
    auto first_comp = [&]() { int k = 0; while (k < 3 && !(dest & (8u >> k))) k++; return k; };
    auto bto = [&]() { return (uint32_t)((int32_t)pc_now + 8 + imm11 * 8); };
    switch (op) {
        case 0x00: {   // LQ
            if (!ftr) return true;
            const uint8_t* m = mem((uint32_t)(vi[is] + imm11));
            for (int k = 0; k < 4; k++) if (dest & (8u >> k)) std::memcpy(&vf[ftr][k], m + k * 4, 4);
            return true;
        }
        case 0x01: {   // SQ fs -> (it + imm)
            uint8_t* m = mem((uint32_t)(vi[it] + imm11));
            for (int k = 0; k < 4; k++) if (dest & (8u >> k)) std::memcpy(m + k * 4, &vf[fsr][k], 4);
            return true;
        }
        case 0x04: {   // ILW
            uint32_t v;
            std::memcpy(&v, mem((uint32_t)(vi[is] + imm11)) + first_comp() * 4, 4);
            setvi(it, v & 0xFFFF);
            return true;
        }
        case 0x05: {   // ISW
            uint8_t* m = mem((uint32_t)(vi[is] + imm11));
            uint32_t v = vi[it];
            for (int k = 0; k < 4; k++) if (dest & (8u >> k)) std::memcpy(m + k * 4, &v, 4);
            return true;
        }
        case 0x08: case 0x09: {   // IADDIU / ISUBIU (15-bit unsigned immediate)
            uint32_t imm15 = ((w >> 10) & 0x7800) | (w & 0x7FF);
            setvi(it, op == 0x08 ? vi[is] + imm15 : vi[is] - imm15);
            return true;
        }
        case 0x10: vi[1] = (clip & 0xFFFFFF) == (w & 0xFFFFFF); return true;                          // FCEQ
        case 0x11: clip = clip_shadow = w & 0xFFFFFF; return true;                                                  // FCSET
        case 0x12: vi[1] = (clip & w & 0xFFFFFF) != 0; return true;                                   // FCAND
        case 0x13: vi[1] = ((clip | w) & 0xFFFFFF) == 0xFFFFFF; return true;                          // FCOR
        case 0x14: case 0x15: case 0x16: case 0x17: {
            uint32_t imm12 = ((w >> 10) & 0x800) | (w & 0x7FF);
            if (op == 0x14) setvi(it, (status & 0xFFF) == imm12);                                     // FSEQ
            else if (op == 0x15) push_fsset(imm12 & 0xFC0u);                   // FSSET: lands with the FMAC flags
            else if (op == 0x16) setvi(it, status & imm12);                                           // FSAND
            else setvi(it, ((status | imm12) & 0xFFF) == 0xFFF);                                      // FSOR
            return true;
        }
        case 0x18: setvi(it, (mac & 0xFFFF) == vi[is]); return true;                                 // FMEQ
        case 0x1A: setvi(it, mac & vi[is]); return true;                                             // FMAND
        case 0x1B: setvi(it, ((mac | vi[is]) & 0xFFFF) == 0xFFFF); return true;                      // FMOR
        case 0x1C: setvi(it, clip & 0xFFF); return true;                                             // FCGET
        case 0x20: branch = true; target = bto(); return true;                                       // B
        case 0x21: setvi(it, (pc_now + 16) / 8); branch = true; target = bto(); return true;         // BAL
        case 0x24: branch = true; target = (uint32_t)vi[is] * 8; return true;                        // JR
        case 0x25: { uint32_t t = (uint32_t)vi[is] * 8; setvi(it, (pc_now + 16) / 8); branch = true; target = t; return true; }   // JALR
        case 0x28: if (vi[it] == vi[is]) { branch = true; target = bto(); } return true;             // IBEQ
        case 0x29: if (vi[it] != vi[is]) { branch = true; target = bto(); } return true;             // IBNE
        case 0x2C: if ((int16_t)vi[is] < 0) { branch = true; target = bto(); } return true;          // IBLTZ
        case 0x2D: if ((int16_t)vi[is] > 0) { branch = true; target = bto(); } return true;          // IBGTZ
        case 0x2E: if ((int16_t)vi[is] <= 0) { branch = true; target = bto(); } return true;         // IBLEZ
        case 0x2F: if ((int16_t)vi[is] >= 0) { branch = true; target = bto(); } return true;         // IBGEZ
        case 0x40: break;
        default:
            errors++;
            if (errors <= 5) std::printf("[vu1] unknown lower op 0x%08X at 0x%04X\n", w, pc_now);
            return true;
    }
    // Lower special (op 0x40).
    uint32_t fn = w & 63;
    switch (fn) {
        case 0x30: setvi(id, vi[is] + vi[it]); return true;                         // IADD
        case 0x31: setvi(id, vi[is] - vi[it]); return true;                         // ISUB
        case 0x32: setvi(it, vi[is] + sext((w >> 6) & 31, 5)); return true;         // IADDI
        case 0x34: setvi(id, vi[is] & vi[it]); return true;                         // IAND
        case 0x35: setvi(id, vi[is] | vi[it]); return true;                         // IOR
        case 0x3C: case 0x3D: case 0x3E: case 0x3F: break;
        default:
            errors++;
            if (errors <= 5) std::printf("[vu1] unknown lower special 0x%08X at 0x%04X\n", w, pc_now);
            return true;
    }
    uint32_t op2 = (((w >> 6) & 0x1F) << 2) | (w & 3);
    uint32_t fsf = (w >> 21) & 3, ftf = (w >> 23) & 3;
    auto wvf = [&](uint32_t r, const float v[4]) { if (r) for (int k = 0; k < 4; k++) if (dest & (8u >> k)) vf[r][k] = v[k]; };
    switch (op2) {
        case 0x30: { float v[4]; std::memcpy(v, vf[fsr], 16); wvf(ftr, v); return true; }                         // MOVE
        case 0x31: { float v[4] = {vf[fsr][1], vf[fsr][2], vf[fsr][3], vf[fsr][0]}; wvf(ftr, v); return true; }  // MR32
        case 0x34: case 0x36: {   // LQI / LQD
            if (op2 == 0x36) setvi(is, vi[is] - 1);
            float v[4];
            std::memcpy(v, mem(vi[is]), 16);
            wvf(ftr, v);
            if (op2 == 0x34) setvi(is, vi[is] + 1);
            return true;
        }
        case 0x35: case 0x37: {   // SQI / SQD
            if (op2 == 0x37) setvi(it, vi[it] - 1);
            uint8_t* m = mem(vi[it]);
            for (int k = 0; k < 4; k++) if (dest & (8u >> k)) std::memcpy(m + k * 4, &vf[fsr][k], 4);
            if (op2 == 0x35) setvi(it, vi[it] + 1);
            return true;
        }
        case 0x38: set_q(safe_div(vf[fsr][fsf], vf[ftr][ftf]), 7); return true;                                   // DIV
        case 0x39: set_q(std::sqrt(std::fabs(vf[ftr][ftf])), 7); return true;                                    // SQRT
        case 0x3A: set_q(safe_div(vf[fsr][fsf], std::sqrt(std::fabs(vf[ftr][ftf]))), 13); return true;           // RSQRT
        case 0x3B: if (q_pending) { q = q_next; q_pending = false; } return true;                         // WAITQ
        case 0x3C: setvi(it, fbits(vf[fsr][fsf]) & 0xFFFF); return true;                                  // MTIR
        case 0x3D: { float v = bitsf((uint32_t)(int32_t)(int16_t)vi[is]); float a[4] = {v, v, v, v}; wvf(ftr, a); return true; }   // MFIR
        case 0x3E: { uint32_t v; std::memcpy(&v, mem(vi[is]) + first_comp() * 4, 4); setvi(it, v & 0xFFFF); return true; }         // ILWR
        case 0x3F: { uint8_t* m = mem(vi[is]); uint32_t v = vi[it]; for (int k = 0; k < 4; k++) if (dest & (8u >> k)) std::memcpy(m + k * 4, &v, 4); return true; }   // ISWR
        case 0x40: case 0x41: {   // RNEXT / RGET
            if (op2 == 0x40) {
                uint32_t x = fbits(r) & 0x7FFFFF;
                uint32_t bit = ((x >> 4) ^ (x >> 22)) & 1;
                r = bitsf(0x3F800000u | (((x << 1) | bit) & 0x7FFFFF));
            }
            float a[4] = {r, r, r, r};
            wvf(ftr, a);
            return true;
        }
        case 0x42: r = bitsf(0x3F800000u | (fbits(vf[fsr][fsf]) & 0x7FFFFF)); return true;                       // RINIT
        case 0x43: r = bitsf(0x3F800000u | ((fbits(r) ^ fbits(vf[fsr][fsf])) & 0x7FFFFF)); return true;          // RXOR
        case 0x64: { float a[4] = {p, p, p, p}; wvf(ftr, a); return true; }                                      // MFP
        case 0x68: setvi(it, is_vu0 ? 0 : gs.vif_top); return true;                                             // XTOP (VU1 only)
        case 0x69: setvi(it, is_vu0 ? gs.vif0.itop : gs.vif_itop); return true;                                 // XITOP: this unit's VIF
        case 0x6C: if (!is_vu0) xgkick(vi[is]); return true;                                                                 // XGKICK
        case 0x70: case 0x71: case 0x72: case 0x73: {   // ESADD / ERSADD / ELENG / ERLENG
            const float* s = vf[fsr];
            float d = s[0] * s[0] + s[1] * s[1] + s[2] * s[2];
            p = op2 == 0x70 ? d : op2 == 0x71 ? safe_div(1.0f, d) : op2 == 0x72 ? std::sqrt(d) : safe_div(1.0f, std::sqrt(d));
            return true;
        }
        case 0x74: p = std::atan2(vf[fsr][1], vf[fsr][0]); return true;                                          // EATANxy
        case 0x75: p = std::atan2(vf[fsr][2], vf[fsr][0]); return true;                                          // EATANxz
        case 0x76: p = vf[fsr][0] + vf[fsr][1] + vf[fsr][2] + vf[fsr][3]; return true;                           // ESUM
        case 0x78: p = std::sqrt(std::fabs(vf[fsr][fsf])); return true;                                         // ESQRT
        case 0x79: p = safe_div(1.0f, std::sqrt(std::fabs(vf[fsr][fsf]))); return true;                         // ERSQRT
        case 0x7A: p = safe_div(1.0f, vf[fsr][fsf]); return true;                                               // ERCPR
        case 0x7B: return true;                                                                                 // WAITP
        case 0x7C: p = std::sin(vf[fsr][fsf]); return true;                                                     // ESIN
        case 0x7D: p = std::atan(vf[fsr][fsf]); return true;                                                    // EATAN
        case 0x7E: p = std::exp(-vf[fsr][fsf]); return true;                                                    // EEXP
        default:
            errors++;
            if (errors <= 5) std::printf("[vu1] unknown lower special2 0x%08X at 0x%04X\n", w, pc_now);
            return true;
    }
}
