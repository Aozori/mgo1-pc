// EE (R5900) interpreter: one instruction per call. Reference implementation for
// the future static recompiler; unimplemented instructions halt with a report.
#include <algorithm>
#include <climits>
#include <cmath>
#include <cstdio>
#include <cstring>

#include "devices.h"
#include "emu.h"
#include "hle.h"
#include "iop.h"
#include "kernel.h"

namespace {

inline int64_t sx32(uint32_t v) { return (int64_t)(int32_t)v; }
inline int64_t sx16(uint32_t v) { return (int64_t)(int16_t)(uint16_t)v; }

struct Ins {
    uint32_t w;
    uint32_t op() const { return w >> 26; }
    uint32_t rs() const { return (w >> 21) & 31; }
    uint32_t rt() const { return (w >> 16) & 31; }
    uint32_t rd() const { return (w >> 11) & 31; }
    uint32_t sa() const { return (w >> 6) & 31; }
    uint32_t fn() const { return w & 63; }
    uint32_t imm() const { return w & 0xFFFF; }
    int64_t simm() const { return sx16(w & 0xFFFF); }
};

void unimpl(Emu& e, uint32_t pc, uint32_t w, const char* what) {
    char b[128];
    std::snprintf(b, sizeof b, "unimplemented instruction %s: word 0x%08X at pc 0x%08X", what, w, pc);
    e.halt(b);
}

void branch(Cpu& c, bool cond, uint32_t pc, int64_t off, bool likely) {
    if (cond) {
        c.branch_pending = true;
        c.branch_target = pc + 4 + (uint32_t)(off << 2);
    } else if (likely) {
        c.pc = pc + 8;  // annul the delay slot
    }
}

// 128-bit lane helpers
inline uint32_t w32(const u128& v, int i) { return (uint32_t)((i < 2 ? v.lo : v.hi) >> ((i & 1) * 32)); }
inline void setw32(u128& v, int i, uint32_t x) {
    uint64_t& q = i < 2 ? v.lo : v.hi;
    int sh = (i & 1) * 32;
    q = (q & ~(0xFFFFFFFFull << sh)) | ((uint64_t)x << sh);
}
inline uint16_t h16(const u128& v, int i) { return (uint16_t)((i < 4 ? v.lo : v.hi) >> ((i & 3) * 16)); }
inline void seth16(u128& v, int i, uint16_t x) {
    uint64_t& q = i < 4 ? v.lo : v.hi;
    int sh = (i & 3) * 16;
    q = (q & ~(0xFFFFull << sh)) | ((uint64_t)x << sh);
}
inline uint8_t b8(const u128& v, int i) { return (uint8_t)((i < 8 ? v.lo : v.hi) >> ((i & 7) * 8)); }
inline void setb8(u128& v, int i, uint8_t x) {
    uint64_t& q = i < 8 ? v.lo : v.hi;
    int sh = (i & 7) * 8;
    q = (q & ~(0xFFull << sh)) | ((uint64_t)x << sh);
}

const uint32_t LWL_MASK[4] = {0x00ffffff, 0x0000ffff, 0x000000ff, 0x00000000};
const uint32_t LWR_MASK[4] = {0x00000000, 0xff000000, 0xffff0000, 0xffffff00};
const uint32_t SWL_MASK[4] = {0xffffff00, 0xffff0000, 0xff000000, 0x00000000};
const uint32_t SWR_MASK[4] = {0x00000000, 0x000000ff, 0x0000ffff, 0x00ffffff};
const int LWL_SH[4] = {24, 16, 8, 0}, LWR_SH[4] = {0, 8, 16, 24};

void exec_mmi(Emu& e, Ins i, uint32_t pc) {
    Cpu& c = e.cpu;
    u128 rs = c.gpr[i.rs()], rt = c.gpr[i.rt()];
    u128& rd = c.gpr[i.rd()];
    u128 r{};
    switch (i.fn()) {
        case 0x00: case 0x20: {  // MADD / MADD1
            bool p1 = i.fn() == 0x20;
            uint64_t& hi = p1 ? c.hi1 : c.hi; uint64_t& lo = p1 ? c.lo1 : c.lo;
            int64_t acc = (int64_t)(((uint64_t)(uint32_t)hi << 32) | (uint32_t)lo);
            acc += (int64_t)(int32_t)rs.lo * (int32_t)rt.lo;
            lo = sx32((uint32_t)acc); hi = sx32((uint32_t)(acc >> 32));
            rd.lo = lo;
            return;
        }
        case 0x01: case 0x21: {  // MADDU / MADDU1
            bool p1 = i.fn() == 0x21;
            uint64_t& hi = p1 ? c.hi1 : c.hi; uint64_t& lo = p1 ? c.lo1 : c.lo;
            uint64_t acc = ((uint64_t)(uint32_t)hi << 32) | (uint32_t)lo;
            acc += (uint64_t)(uint32_t)rs.lo * (uint32_t)rt.lo;
            lo = sx32((uint32_t)acc); hi = sx32((uint32_t)(acc >> 32));
            rd.lo = lo;
            return;
        }
        case 0x10: rd.lo = c.hi1; return;   // MFHI1
        case 0x11: c.hi1 = rs.lo; return;   // MTHI1
        case 0x12: rd.lo = c.lo1; return;   // MFLO1
        case 0x13: c.lo1 = rs.lo; return;   // MTLO1
        case 0x18: {  // MULT1
            int64_t p = (int64_t)(int32_t)rs.lo * (int32_t)rt.lo;
            c.lo1 = sx32((uint32_t)p); c.hi1 = sx32((uint32_t)(p >> 32)); rd.lo = c.lo1;
            return;
        }
        case 0x19: {  // MULTU1
            uint64_t p = (uint64_t)(uint32_t)rs.lo * (uint32_t)rt.lo;
            c.lo1 = sx32((uint32_t)p); c.hi1 = sx32((uint32_t)(p >> 32)); rd.lo = c.lo1;
            return;
        }
        case 0x1A: {  // DIV1
            int32_t a = (int32_t)rs.lo, b = (int32_t)rt.lo;
            if (b == 0) { c.lo1 = a < 0 ? 1 : (uint64_t)-1; c.hi1 = sx32((uint32_t)a); }
            else if (a == INT32_MIN && b == -1) { c.lo1 = sx32((uint32_t)a); c.hi1 = 0; }
            else { c.lo1 = sx32((uint32_t)(a / b)); c.hi1 = sx32((uint32_t)(a % b)); }
            return;
        }
        case 0x1B: {  // DIVU1
            uint32_t a = (uint32_t)rs.lo, b = (uint32_t)rt.lo;
            if (b == 0) { c.lo1 = (uint64_t)-1; c.hi1 = sx32(a); }
            else { c.lo1 = sx32(a / b); c.hi1 = sx32(a % b); }
            return;
        }
        case 0x04: {  // PLZCW: count leading bits equal to the sign bit, minus 1
            for (int k = 0; k < 2; k++) {
                uint32_t v = w32(rs, k);
                if (v & 0x80000000u) v = ~v;
                uint32_t n = v ? (uint32_t)__builtin_clz(v) - 1 : 31;
                setw32(r, k, n);
            }
            rd.lo = r.lo;
            return;
        }
        case 0x30: {  // PMFHL
            u128 hi{c.hi, c.hi1}, lo{c.lo, c.lo1};
            switch (i.sa()) {
                case 0: setw32(r, 0, w32(lo, 0)); setw32(r, 1, w32(hi, 0)); setw32(r, 2, w32(lo, 2)); setw32(r, 3, w32(hi, 2)); break;
                case 1: setw32(r, 0, w32(lo, 1)); setw32(r, 1, w32(hi, 1)); setw32(r, 2, w32(lo, 3)); setw32(r, 3, w32(hi, 3)); break;
                case 2: {  // SLW: (HI.w:LO.w) saturated to 32 bits, sign-extended to 64
                    for (int k = 0; k < 2; k++) {
                        int64_t v = (int64_t)(((uint64_t)w32(hi, 2 * k) << 32) | w32(lo, 2 * k));
                        v = std::min<int64_t>(std::max<int64_t>(v, INT32_MIN), INT32_MAX);
                        if (k == 0) r.lo = (uint64_t)v; else r.hi = (uint64_t)v;
                    }
                    break;
                }
                case 3: {  // LH: low halfword of each LO/HI word
                    const u128* src[8] = {&lo, &lo, &hi, &hi, &lo, &lo, &hi, &hi};
                    const int lane[8] = {0, 1, 0, 1, 2, 3, 2, 3};
                    for (int k = 0; k < 8; k++) seth16(r, k, (uint16_t)w32(*src[k], lane[k]));
                    break;
                }
                case 4: {  // SH: each LO/HI word saturated to 16 bits
                    const u128* src[8] = {&lo, &lo, &hi, &hi, &lo, &lo, &hi, &hi};
                    const int lane[8] = {0, 1, 0, 1, 2, 3, 2, 3};
                    for (int k = 0; k < 8; k++) {
                        int32_t v = (int32_t)w32(*src[k], lane[k]);
                        seth16(r, k, (uint16_t)(int16_t)std::min(std::max(v, -32768), 32767));
                    }
                    break;
                }
                default: unimpl(e, pc, i.w, "PMFHL.fmt"); return;
            }
            rd = r;
            return;
        }
        case 0x31: {  // PMTHL.LW
            if (i.sa() != 0) { unimpl(e, pc, i.w, "PMTHL.fmt"); return; }
            u128 hi{c.hi, c.hi1}, lo{c.lo, c.lo1};
            setw32(lo, 0, w32(rs, 0)); setw32(hi, 0, w32(rs, 1)); setw32(lo, 2, w32(rs, 2)); setw32(hi, 2, w32(rs, 3));
            c.hi = hi.lo; c.hi1 = hi.hi; c.lo = lo.lo; c.lo1 = lo.hi;
            return;
        }
        case 0x34: for (int k = 0; k < 8; k++) seth16(r, k, (uint16_t)(h16(rt, k) << (i.sa() & 15))); rd = r; return;   // PSLLH
        case 0x36: for (int k = 0; k < 8; k++) seth16(r, k, (uint16_t)(h16(rt, k) >> (i.sa() & 15))); rd = r; return;   // PSRLH
        case 0x37: for (int k = 0; k < 8; k++) seth16(r, k, (uint16_t)((int16_t)h16(rt, k) >> (i.sa() & 15))); rd = r; return;  // PSRAH
        case 0x3C: for (int k = 0; k < 4; k++) setw32(r, k, w32(rt, k) << i.sa()); rd = r; return;   // PSLLW
        case 0x3E: for (int k = 0; k < 4; k++) setw32(r, k, w32(rt, k) >> i.sa()); rd = r; return;   // PSRLW
        case 0x3F: for (int k = 0; k < 4; k++) setw32(r, k, (uint32_t)((int32_t)w32(rt, k) >> i.sa())); rd = r; return;  // PSRAW

        case 0x08:  // MMI0
            switch (i.sa()) {
                case 0x00: for (int k = 0; k < 4; k++) setw32(r, k, w32(rs, k) + w32(rt, k)); break;   // PADDW
                case 0x01: for (int k = 0; k < 4; k++) setw32(r, k, w32(rs, k) - w32(rt, k)); break;   // PSUBW
                case 0x02: for (int k = 0; k < 4; k++) setw32(r, k, (int32_t)w32(rs, k) > (int32_t)w32(rt, k) ? ~0u : 0); break;  // PCGTW
                case 0x03: for (int k = 0; k < 4; k++) setw32(r, k, (int32_t)w32(rs, k) > (int32_t)w32(rt, k) ? w32(rs, k) : w32(rt, k)); break;  // PMAXW
                case 0x04: for (int k = 0; k < 8; k++) seth16(r, k, (uint16_t)(h16(rs, k) + h16(rt, k))); break;  // PADDH
                case 0x05: for (int k = 0; k < 8; k++) seth16(r, k, (uint16_t)(h16(rs, k) - h16(rt, k))); break;  // PSUBH
                case 0x08: for (int k = 0; k < 16; k++) setb8(r, k, (uint8_t)(b8(rs, k) + b8(rt, k))); break;     // PADDB
                case 0x09: for (int k = 0; k < 16; k++) setb8(r, k, (uint8_t)(b8(rs, k) - b8(rt, k))); break;     // PSUBB
                case 0x12: setw32(r, 0, w32(rt, 0)); setw32(r, 1, w32(rs, 0)); setw32(r, 2, w32(rt, 1)); setw32(r, 3, w32(rs, 1)); break;  // PEXTLW
                case 0x13: setw32(r, 0, w32(rt, 0)); setw32(r, 1, w32(rt, 2)); setw32(r, 2, w32(rs, 0)); setw32(r, 3, w32(rs, 2)); break;  // PPACW
                case 0x16: for (int k = 0; k < 4; k++) { seth16(r, 2 * k, h16(rt, k)); seth16(r, 2 * k + 1, h16(rs, k)); } break;  // PEXTLH
                case 0x1A: for (int k = 0; k < 8; k++) { setb8(r, 2 * k, b8(rt, k)); setb8(r, 2 * k + 1, b8(rs, k)); } break;     // PEXTLB
                case 0x06: for (int k = 0; k < 8; k++) seth16(r, k, (int16_t)h16(rs, k) > (int16_t)h16(rt, k) ? 0xFFFF : 0); break;  // PCGTH
                case 0x07: for (int k = 0; k < 8; k++) seth16(r, k, (int16_t)h16(rs, k) > (int16_t)h16(rt, k) ? h16(rs, k) : h16(rt, k)); break;  // PMAXH
                case 0x0A: for (int k = 0; k < 16; k++) setb8(r, k, (int8_t)b8(rs, k) > (int8_t)b8(rt, k) ? 0xFF : 0); break;  // PCGTB
                case 0x10: case 0x11: for (int k = 0; k < 4; k++) {   // PADDSW / PSUBSW
                    int64_t v = i.sa() == 0x10 ? (int64_t)(int32_t)w32(rs, k) + (int32_t)w32(rt, k) : (int64_t)(int32_t)w32(rs, k) - (int32_t)w32(rt, k);
                    setw32(r, k, (uint32_t)(int32_t)std::min<int64_t>(std::max<int64_t>(v, INT32_MIN), INT32_MAX)); } break;
                case 0x14: case 0x15: for (int k = 0; k < 8; k++) {   // PADDSH / PSUBSH
                    int v = i.sa() == 0x14 ? (int16_t)h16(rs, k) + (int16_t)h16(rt, k) : (int16_t)h16(rs, k) - (int16_t)h16(rt, k);
                    seth16(r, k, (uint16_t)(int16_t)std::min(std::max(v, -32768), 32767)); } break;
                case 0x17: for (int k = 0; k < 4; k++) { seth16(r, k, h16(rt, 2 * k)); seth16(r, 4 + k, h16(rs, 2 * k)); } break;  // PPACH
                case 0x18: case 0x19: for (int k = 0; k < 16; k++) {  // PADDSB / PSUBSB
                    int v = i.sa() == 0x18 ? (int8_t)b8(rs, k) + (int8_t)b8(rt, k) : (int8_t)b8(rs, k) - (int8_t)b8(rt, k);
                    setb8(r, k, (uint8_t)(int8_t)std::min(std::max(v, -128), 127)); } break;
                case 0x1B: for (int k = 0; k < 8; k++) { setb8(r, k, b8(rt, 2 * k)); setb8(r, 8 + k, b8(rs, 2 * k)); } break;  // PPACB
                case 0x1E: for (int k = 0; k < 4; k++) {   // PEXT5: 1-5-5-5 -> 8-8-8-8
                    uint32_t v = w32(rt, k);
                    setw32(r, k, ((v & 0x1F) << 3) | (((v >> 5) & 0x1F) << 11) | (((v >> 10) & 0x1F) << 19) | (((v >> 15) & 1) << 31)); } break;
                case 0x1F: for (int k = 0; k < 4; k++) {   // PPAC5: 8-8-8-8 -> 1-5-5-5
                    uint32_t v = w32(rt, k);
                    setw32(r, k, ((v >> 3) & 0x1F) | (((v >> 11) & 0x1F) << 5) | (((v >> 19) & 0x1F) << 10) | (((v >> 31) & 1) << 15)); } break;
                default: unimpl(e, pc, i.w, "MMI0"); return;
            }
            rd = r;
            return;
        case 0x28:  // MMI1
            switch (i.sa()) {
                case 0x01: for (int k = 0; k < 4; k++) { int32_t v = (int32_t)w32(rt, k); setw32(r, k, (uint32_t)(v == INT32_MIN ? INT32_MAX : (v < 0 ? -v : v))); } break;  // PABSW
                case 0x02: for (int k = 0; k < 4; k++) setw32(r, k, w32(rs, k) == w32(rt, k) ? ~0u : 0); break;   // PCEQW
                case 0x03: for (int k = 0; k < 4; k++) setw32(r, k, (int32_t)w32(rs, k) < (int32_t)w32(rt, k) ? w32(rs, k) : w32(rt, k)); break;  // PMINW
                case 0x0A: for (int k = 0; k < 16; k++) setb8(r, k, b8(rs, k) == b8(rt, k) ? 0xFF : 0); break;    // PCEQB
                case 0x10: for (int k = 0; k < 4; k++) { uint64_t s = (uint64_t)w32(rs, k) + w32(rt, k); setw32(r, k, s > 0xFFFFFFFFull ? 0xFFFFFFFFu : (uint32_t)s); } break;  // PADDUW
                case 0x11: for (int k = 0; k < 4; k++) setw32(r, k, w32(rs, k) > w32(rt, k) ? w32(rs, k) - w32(rt, k) : 0); break;  // PSUBUW
                case 0x12: setw32(r, 0, w32(rt, 2)); setw32(r, 1, w32(rs, 2)); setw32(r, 2, w32(rt, 3)); setw32(r, 3, w32(rs, 3)); break;  // PEXTUW
                case 0x16: for (int k = 0; k < 4; k++) { seth16(r, 2 * k, h16(rt, 4 + k)); seth16(r, 2 * k + 1, h16(rs, 4 + k)); } break;  // PEXTUH
                case 0x1A: for (int k = 0; k < 8; k++) { setb8(r, 2 * k, b8(rt, 8 + k)); setb8(r, 2 * k + 1, b8(rs, 8 + k)); } break;     // PEXTUB
                case 0x1B: {  // QFSRV: (rs:rt) >> SA bits
                    uint8_t buf[32];
                    std::memcpy(buf, &rt.lo, 8); std::memcpy(buf + 8, &rt.hi, 8);
                    std::memcpy(buf + 16, &rs.lo, 8); std::memcpy(buf + 24, &rs.hi, 8);
                    uint32_t sh = (c.sa / 8) & 15;
                    std::memcpy(&r.lo, buf + sh, 8); std::memcpy(&r.hi, buf + sh + 8, 8);
                    break;
                }
                case 0x04: for (int k = 0; k < 8; k++) seth16(r, k, (uint16_t)(k < 4 ? h16(rs, k) - h16(rt, k) : h16(rs, k) + h16(rt, k))); break;  // PADSBH
                case 0x05: for (int k = 0; k < 8; k++) { int v = (int16_t)h16(rt, k); seth16(r, k, (uint16_t)(v == -32768 ? 32767 : (v < 0 ? -v : v))); } break;  // PABSH
                case 0x06: for (int k = 0; k < 8; k++) seth16(r, k, h16(rs, k) == h16(rt, k) ? 0xFFFF : 0); break;  // PCEQH
                case 0x07: for (int k = 0; k < 8; k++) seth16(r, k, (int16_t)h16(rs, k) < (int16_t)h16(rt, k) ? h16(rs, k) : h16(rt, k)); break;  // PMINH
                case 0x14: for (int k = 0; k < 8; k++) seth16(r, k, (uint16_t)std::min(h16(rs, k) + h16(rt, k), 0xFFFF)); break;  // PADDUH
                case 0x15: for (int k = 0; k < 8; k++) seth16(r, k, (uint16_t)std::max(h16(rs, k) - h16(rt, k), 0)); break;      // PSUBUH
                case 0x18: for (int k = 0; k < 16; k++) setb8(r, k, (uint8_t)std::min(b8(rs, k) + b8(rt, k), 0xFF)); break;     // PADDUB
                case 0x19: for (int k = 0; k < 16; k++) setb8(r, k, (uint8_t)std::max(b8(rs, k) - b8(rt, k), 0)); break;        // PSUBUB
                default: unimpl(e, pc, i.w, "MMI1"); return;
            }
            rd = r;
            return;
        case 0x09:  // MMI2
            switch (i.sa()) {
                case 0x02: setw32(r, 0, w32(rt, 0) << (w32(rs, 0) & 31)); setw32(r, 1, (uint32_t)((int32_t)w32(r, 0) >> 31));
                           setw32(r, 2, w32(rt, 2) << (w32(rs, 2) & 31)); setw32(r, 3, (uint32_t)((int32_t)w32(r, 2) >> 31)); break;  // PSLLVW
                case 0x03: setw32(r, 0, w32(rt, 0) >> (w32(rs, 0) & 31)); setw32(r, 1, (uint32_t)((int32_t)w32(r, 0) >> 31));
                           setw32(r, 2, w32(rt, 2) >> (w32(rs, 2) & 31)); setw32(r, 3, (uint32_t)((int32_t)w32(r, 2) >> 31)); break;  // PSRLVW
                case 0x08: r = u128{c.hi, c.hi1}; break;   // PMFHI
                case 0x09: r = u128{c.lo, c.lo1}; break;   // PMFLO
                case 0x0A: for (int k = 0; k < 4; k++) { seth16(r, 2 * k, h16(rt, k)); seth16(r, 2 * k + 1, h16(rs, 4 + k)); } break;  // PINTH
                case 0x0E: r.lo = rt.lo; r.hi = rs.lo; break;     // PCPYLD
                case 0x12: r.lo = rs.lo & rt.lo; r.hi = rs.hi & rt.hi; break;   // PAND
                case 0x13: r.lo = rs.lo ^ rt.lo; r.hi = rs.hi ^ rt.hi; break;   // PXOR
                case 0x1E: setw32(r, 0, w32(rt, 2)); setw32(r, 1, w32(rt, 1)); setw32(r, 2, w32(rt, 0)); setw32(r, 3, w32(rt, 3)); break;  // PEXEW
                case 0x1F: setw32(r, 0, w32(rt, 1)); setw32(r, 1, w32(rt, 2)); setw32(r, 2, w32(rt, 0)); setw32(r, 3, w32(rt, 3)); break;  // PROT3W
                case 0x1A: { const int m[8] = {2, 1, 0, 3, 6, 5, 4, 7}; for (int k = 0; k < 8; k++) seth16(r, k, h16(rt, m[k])); break; }  // PEXEH
                case 0x1B: { const int m[8] = {3, 2, 1, 0, 7, 6, 5, 4}; for (int k = 0; k < 8; k++) seth16(r, k, h16(rt, m[k])); break; }  // PREVH
                case 0x1C: case 0x10: case 0x14:   // PMULTH / PMADDH / PMSUBH: 8 signed 16x16 products into LO/HI words
                case 0x11: case 0x15: {            // PHMADH / PHMSBH: pairwise sums / differences
                    u128 hi{c.hi, c.hi1}, lo{c.lo, c.lo1};
                    int32_t p[8];
                    for (int k = 0; k < 8; k++) p[k] = (int32_t)(int16_t)h16(rs, k) * (int16_t)h16(rt, k);
                    // Product k goes to LO.w0, LO.w1, HI.w0, HI.w1, LO.w2, LO.w3, HI.w2, HI.w3.
                    u128* dst[8] = {&lo, &lo, &hi, &hi, &lo, &lo, &hi, &hi};
                    const int lane[8] = {0, 1, 0, 1, 2, 3, 2, 3};
                    uint32_t sa = i.sa();
                    if (sa == 0x11 || sa == 0x15) {
                        for (int k = 0; k < 8; k += 2) {
                            int32_t v = sa == 0x11 ? p[k + 1] + p[k] : p[k + 1] - p[k];
                            setw32(*dst[k], lane[k], (uint32_t)v);
                        }
                    } else {
                        for (int k = 0; k < 8; k++) {
                            int32_t old = (int32_t)w32(*dst[k], lane[k]);
                            int32_t v = sa == 0x1C ? p[k] : sa == 0x10 ? old + p[k] : old - p[k];
                            setw32(*dst[k], lane[k], (uint32_t)v);
                        }
                    }
                    c.hi = hi.lo; c.hi1 = hi.hi; c.lo = lo.lo; c.lo1 = lo.hi;
                    setw32(r, 0, w32(lo, 0)); setw32(r, 1, w32(hi, 0)); setw32(r, 2, w32(lo, 2)); setw32(r, 3, w32(hi, 2));
                    break;
                }
                case 0x0C: case 0x00: case 0x04: {   // PMULTW / PMADDW / PMSUBW: signed 32x32 -> 64 on words 0 and 2
                    uint64_t* plo[2] = {&c.lo, &c.lo1};
                    uint64_t* phi[2] = {&c.hi, &c.hi1};
                    for (int k = 0; k < 2; k++) {
                        int64_t prod = (int64_t)(int32_t)w32(rs, 2 * k) * (int32_t)w32(rt, 2 * k);
                        int64_t acc = (int64_t)(((uint64_t)(uint32_t)*phi[k] << 32) | (uint32_t)*plo[k]);
                        int64_t v = i.sa() == 0x0C ? prod : i.sa() == 0x00 ? acc + prod : acc - prod;
                        *plo[k] = sx32((uint32_t)v);
                        *phi[k] = sx32((uint32_t)((uint64_t)v >> 32));
                        if (k == 0) r.lo = (uint64_t)v; else r.hi = (uint64_t)v;
                    }
                    break;
                }
                case 0x0D: {   // PDIVW: words 0 and 2, signed
                    uint64_t* plo[2] = {&c.lo, &c.lo1};
                    uint64_t* phi[2] = {&c.hi, &c.hi1};
                    for (int k = 0; k < 2; k++) {
                        int32_t a = (int32_t)w32(rs, 2 * k), b = (int32_t)w32(rt, 2 * k);
                        if (b == 0) { *plo[k] = a < 0 ? 1 : (uint64_t)-1; *phi[k] = sx32((uint32_t)a); }
                        else if (a == INT32_MIN && b == -1) { *plo[k] = sx32((uint32_t)a); *phi[k] = 0; }
                        else { *plo[k] = sx32((uint32_t)(a / b)); *phi[k] = sx32((uint32_t)(a % b)); }
                    }
                    return;
                }
                case 0x1D: {   // PDIVBW: 4 words of rs / halfword 0 of rt
                    u128 hi{c.hi, c.hi1}, lo{c.lo, c.lo1};
                    int32_t b = (int16_t)h16(rt, 0);
                    for (int k = 0; k < 4; k++) {
                        int32_t a = (int32_t)w32(rs, k);
                        if (b == 0) { setw32(lo, k, a < 0 ? 1u : ~0u); setw32(hi, k, (uint32_t)a); }
                        else if (a == INT32_MIN && b == -1) { setw32(lo, k, (uint32_t)a); setw32(hi, k, 0); }
                        else { setw32(lo, k, (uint32_t)(a / b)); setw32(hi, k, (uint32_t)(int32_t)(int16_t)(a % b)); }
                    }
                    c.hi = hi.lo; c.hi1 = hi.hi; c.lo = lo.lo; c.lo1 = lo.hi;
                    return;
                }
                default: unimpl(e, pc, i.w, "MMI2"); return;
            }
            rd = r;
            return;
        case 0x29:  // MMI3
            switch (i.sa()) {
                case 0x03: setw32(r, 0, (uint32_t)((int32_t)w32(rt, 0) >> (w32(rs, 0) & 31))); setw32(r, 1, (uint32_t)((int32_t)w32(r, 0) >> 31));
                           setw32(r, 2, (uint32_t)((int32_t)w32(rt, 2) >> (w32(rs, 2) & 31))); setw32(r, 3, (uint32_t)((int32_t)w32(r, 2) >> 31)); break;  // PSRAVW
                case 0x08: c.hi = rs.lo; c.hi1 = rs.hi; return;   // PMTHI
                case 0x09: c.lo = rs.lo; c.lo1 = rs.hi; return;   // PMTLO
                case 0x0A: for (int k = 0; k < 4; k++) { seth16(r, 2 * k, h16(rt, 2 * k)); seth16(r, 2 * k + 1, h16(rs, 2 * k)); } break;  // PINTEH
                case 0x0E: r.lo = rs.hi; r.hi = rt.hi; break;     // PCPYUD
                case 0x12: r.lo = rs.lo | rt.lo; r.hi = rs.hi | rt.hi; break;     // POR
                case 0x13: r.lo = ~(rs.lo | rt.lo); r.hi = ~(rs.hi | rt.hi); break;  // PNOR
                case 0x1B: for (int k = 0; k < 4; k++) { seth16(r, k, h16(rt, 0)); seth16(r, 4 + k, h16(rt, 4)); } break;  // PCPYH
                case 0x1E: setw32(r, 0, w32(rt, 0)); setw32(r, 1, w32(rt, 2)); setw32(r, 2, w32(rt, 1)); setw32(r, 3, w32(rt, 3)); break;  // PEXCW
                case 0x00: case 0x0C: {   // PMADDUW / PMULTUW: unsigned 32x32 -> 64 on words 0 and 2
                    uint64_t* plo[2] = {&c.lo, &c.lo1};
                    uint64_t* phi[2] = {&c.hi, &c.hi1};
                    for (int k = 0; k < 2; k++) {
                        uint64_t v = (uint64_t)w32(rs, 2 * k) * w32(rt, 2 * k);
                        if (i.sa() == 0x00) v += ((uint64_t)(uint32_t)*phi[k] << 32) | (uint32_t)*plo[k];
                        *plo[k] = sx32((uint32_t)v);
                        *phi[k] = sx32((uint32_t)(v >> 32));
                        if (k == 0) r.lo = v; else r.hi = v;
                    }
                    break;
                }
                case 0x0D: {   // PDIVUW: words 0 and 2, unsigned
                    uint64_t* plo[2] = {&c.lo, &c.lo1};
                    uint64_t* phi[2] = {&c.hi, &c.hi1};
                    for (int k = 0; k < 2; k++) {
                        uint32_t a = w32(rs, 2 * k), b = w32(rt, 2 * k);
                        if (b == 0) { *plo[k] = (uint64_t)-1; *phi[k] = sx32(a); }
                        else { *plo[k] = sx32(a / b); *phi[k] = sx32(a % b); }
                    }
                    return;
                }
                case 0x1A: { const int m[8] = {0, 2, 1, 3, 4, 6, 5, 7}; for (int k = 0; k < 8; k++) seth16(r, k, h16(rt, m[k])); break; }  // PEXCH
                default: unimpl(e, pc, i.w, "MMI3"); return;
            }
            rd = r;
            return;
        default: unimpl(e, pc, i.w, "MMI"); return;
    }
}

void exec_cop1(Emu& e, Ins i, uint32_t pc) {
    Cpu& c = e.cpu;
    uint32_t fmt = i.rs(), ft = i.rt(), fs = i.rd(), fd = i.sa();
    auto bits = [](float f) { uint32_t u; std::memcpy(&u, &f, 4); return u; };
    auto flt = [](uint32_t u) { float f; std::memcpy(&f, &u, 4); return f; };
    auto setc = [&](bool v) { c.fcr31 = v ? (c.fcr31 | 0x00800000u) : (c.fcr31 & ~0x00800000u); };
    switch (fmt) {
        case 0x00: c.gpr[ft].lo = sx32(bits(c.fpr[fs])); return;            // MFC1
        case 0x02: c.gpr[ft].lo = sx32(fs == 31 ? c.fcr31 : (fs == 0 ? 0x2E30u : 0)); return;  // CFC1
        case 0x04: c.fpr[fs] = flt((uint32_t)c.gpr[ft].lo); return;         // MTC1
        case 0x06: if (fs == 31) c.fcr31 = (uint32_t)c.gpr[ft].lo; return;  // CTC1
        case 0x08: {  // BC1F / BC1T / BC1FL / BC1TL
            bool cond = (c.fcr31 >> 23) & 1;
            bool want = ft & 1, likely = ft & 2;
            branch(c, cond == want, pc, i.simm(), likely);
            return;
        }
        case 0x10: {  // S format
            float a = c.fpr[fs], b = c.fpr[ft];
            switch (i.fn()) {
                case 0x00: c.fpr[fd] = a + b; return;
                case 0x01: c.fpr[fd] = a - b; return;
                case 0x02: c.fpr[fd] = a * b; return;
                case 0x03: c.fpr[fd] = b != 0.0f ? a / b : (std::signbit(a) != std::signbit(b) ? -3.4028235e38f : 3.4028235e38f); return;
                case 0x04: c.fpr[fd] = std::sqrt(std::fabs(b)); return;   // SQRT.S fd = sqrt(ft)
                case 0x05: c.fpr[fd] = std::fabs(a); return;
                case 0x06: c.fpr[fd] = a; return;
                case 0x07: c.fpr[fd] = -a; return;
                case 0x16: c.fpr[fd] = a / std::sqrt(std::fabs(b)); return;   // RSQRT.S
                case 0x18: c.acc = a + b; return;                          // ADDA.S
                case 0x19: c.acc = a - b; return;                          // SUBA.S
                case 0x1A: c.acc = a * b; return;                          // MULA.S
                case 0x1C: c.fpr[fd] = c.acc + a * b; return;              // MADD.S
                case 0x1D: c.fpr[fd] = c.acc - a * b; return;              // MSUB.S
                case 0x1E: c.acc += a * b; return;                         // MADDA.S
                case 0x1F: c.acc -= a * b; return;                         // MSUBA.S
                case 0x24: {  // CVT.W.S (truncate, saturate)
                    int32_t v = a >= 2147483520.0f ? INT32_MAX : (a <= -2147483648.0f ? INT32_MIN : (int32_t)a);
                    c.fpr[fd] = flt((uint32_t)v);
                    return;
                }
                case 0x28: c.fpr[fd] = a > b ? a : b; return;   // MAX.S
                case 0x29: c.fpr[fd] = a < b ? a : b; return;   // MIN.S
                case 0x30: setc(false); return;                 // C.F.S
                case 0x32: setc(a == b); return;                // C.EQ.S
                case 0x34: setc(a < b); return;                 // C.LT.S
                case 0x36: setc(a <= b); return;                // C.LE.S
                default: unimpl(e, pc, i.w, "COP1.S"); return;
            }
        }
        case 0x14:  // W format
            if (i.fn() == 0x20) { c.fpr[fd] = (float)(int32_t)bits(c.fpr[fs]); return; }   // CVT.S.W
            unimpl(e, pc, i.w, "COP1.W");
            return;
        default: unimpl(e, pc, i.w, "COP1"); return;
    }
}

}  // namespace

namespace {
// One instruction at pc (fetched word iw): decode, execute, count, finish a delay slot.
inline void execute(Emu& e, Cpu& c, Memory& m, uint32_t pc, uint32_t iw) {
    Ins i{iw};
    bool in_delay = c.branch_pending;
    uint32_t delay_target = c.branch_target;
    c.branch_pending = false;
    c.pc = pc + 4;
    if (e.trace) std::printf("%08X: %08X\n", pc, i.w);

    u128* g = c.gpr;
    const uint32_t rs = i.rs(), rt = i.rt(), rd = i.rd(), sa = i.sa();
    auto addr = [&]() { return (uint32_t)(g[rs].lo + (uint64_t)i.simm()); };

    switch (i.op()) {
        case 0x00:  // SPECIAL
            switch (i.fn()) {
                case 0x00: g[rd].lo = sx32((uint32_t)g[rt].lo << sa); break;            // SLL
                case 0x02: g[rd].lo = sx32((uint32_t)g[rt].lo >> sa); break;            // SRL
                case 0x03: g[rd].lo = sx32((uint32_t)((int32_t)g[rt].lo >> sa)); break; // SRA
                case 0x04: g[rd].lo = sx32((uint32_t)g[rt].lo << (g[rs].lo & 31)); break;            // SLLV
                case 0x06: g[rd].lo = sx32((uint32_t)g[rt].lo >> (g[rs].lo & 31)); break;            // SRLV
                case 0x07: g[rd].lo = sx32((uint32_t)((int32_t)g[rt].lo >> (g[rs].lo & 31))); break; // SRAV
                case 0x08: c.branch_pending = true; c.branch_target = (uint32_t)g[rs].lo; break;      // JR
                case 0x09: { uint32_t t = (uint32_t)g[rs].lo; g[rd].lo = pc + 8; c.branch_pending = true; c.branch_target = t; break; }  // JALR
                case 0x0A: if (g[rt].lo == 0) g[rd].lo = g[rs].lo; break;   // MOVZ
                case 0x0B: if (g[rt].lo != 0) g[rd].lo = g[rs].lo; break;   // MOVN
                case 0x0C: e.kernel->syscall(); break;                      // SYSCALL (pc already past it)
                case 0x0D: { char b[64]; std::snprintf(b, sizeof b, "BREAK at pc 0x%08X", pc); e.halt(b); break; }
                case 0x0F: break;                                           // SYNC
                case 0x10: g[rd].lo = c.hi; break;
                case 0x11: c.hi = g[rs].lo; break;
                case 0x12: g[rd].lo = c.lo; break;
                case 0x13: c.lo = g[rs].lo; break;
                case 0x14: g[rd].lo = g[rt].lo << (g[rs].lo & 63); break;                     // DSLLV
                case 0x16: g[rd].lo = g[rt].lo >> (g[rs].lo & 63); break;                     // DSRLV
                case 0x17: g[rd].lo = (uint64_t)((int64_t)g[rt].lo >> (g[rs].lo & 63)); break; // DSRAV
                case 0x18: {  // MULT (R5900: also writes rd)
                    int64_t p = (int64_t)(int32_t)g[rs].lo * (int32_t)g[rt].lo;
                    c.lo = sx32((uint32_t)p); c.hi = sx32((uint32_t)(p >> 32)); g[rd].lo = c.lo;
                    break;
                }
                case 0x19: {  // MULTU
                    uint64_t p = (uint64_t)(uint32_t)g[rs].lo * (uint32_t)g[rt].lo;
                    c.lo = sx32((uint32_t)p); c.hi = sx32((uint32_t)(p >> 32)); g[rd].lo = c.lo;
                    break;
                }
                case 0x1A: {  // DIV
                    int32_t a = (int32_t)g[rs].lo, b = (int32_t)g[rt].lo;
                    if (b == 0) { c.lo = a < 0 ? 1 : (uint64_t)-1; c.hi = sx32((uint32_t)a); }
                    else if (a == INT32_MIN && b == -1) { c.lo = sx32((uint32_t)a); c.hi = 0; }
                    else { c.lo = sx32((uint32_t)(a / b)); c.hi = sx32((uint32_t)(a % b)); }
                    break;
                }
                case 0x1B: {  // DIVU
                    uint32_t a = (uint32_t)g[rs].lo, b = (uint32_t)g[rt].lo;
                    if (b == 0) { c.lo = (uint64_t)-1; c.hi = sx32(a); }
                    else { c.lo = sx32(a / b); c.hi = sx32(a % b); }
                    break;
                }
                case 0x20: case 0x21: g[rd].lo = sx32((uint32_t)g[rs].lo + (uint32_t)g[rt].lo); break;  // ADD/ADDU
                case 0x22: case 0x23: g[rd].lo = sx32((uint32_t)g[rs].lo - (uint32_t)g[rt].lo); break;  // SUB/SUBU
                case 0x24: g[rd].lo = g[rs].lo & g[rt].lo; break;
                case 0x25: g[rd].lo = g[rs].lo | g[rt].lo; break;
                case 0x26: g[rd].lo = g[rs].lo ^ g[rt].lo; break;
                case 0x27: g[rd].lo = ~(g[rs].lo | g[rt].lo); break;
                case 0x28: g[rd].lo = c.sa; break;                 // MFSA
                case 0x29: c.sa = (uint32_t)g[rs].lo; break;       // MTSA
                case 0x2A: g[rd].lo = (int64_t)g[rs].lo < (int64_t)g[rt].lo; break;   // SLT
                case 0x2B: g[rd].lo = g[rs].lo < g[rt].lo; break;                     // SLTU
                case 0x2C: case 0x2D: g[rd].lo = g[rs].lo + g[rt].lo; break;          // DADD/DADDU
                case 0x2E: case 0x2F: g[rd].lo = g[rs].lo - g[rt].lo; break;          // DSUB/DSUBU
                case 0x30: case 0x31: case 0x32: case 0x33: case 0x34: case 0x36: {   // traps
                    int64_t a = (int64_t)g[rs].lo, b = (int64_t)g[rt].lo;
                    bool t = false;
                    switch (i.fn()) {
                        case 0x30: t = a >= b; break;
                        case 0x31: t = (uint64_t)a >= (uint64_t)b; break;
                        case 0x32: t = a < b; break;
                        case 0x33: t = (uint64_t)a < (uint64_t)b; break;
                        case 0x34: t = a == b; break;
                        case 0x36: t = a != b; break;
                    }
                    if (t) { char b2[64]; std::snprintf(b2, sizeof b2, "trap instruction fired at pc 0x%08X", pc); e.halt(b2); }
                    break;
                }
                case 0x38: g[rd].lo = g[rt].lo << sa; break;                          // DSLL
                case 0x3A: g[rd].lo = g[rt].lo >> sa; break;                          // DSRL
                case 0x3B: g[rd].lo = (uint64_t)((int64_t)g[rt].lo >> sa); break;     // DSRA
                case 0x3C: g[rd].lo = g[rt].lo << (sa + 32); break;                   // DSLL32
                case 0x3E: g[rd].lo = g[rt].lo >> (sa + 32); break;                   // DSRL32
                case 0x3F: g[rd].lo = (uint64_t)((int64_t)g[rt].lo >> (sa + 32)); break;  // DSRA32
                default: unimpl(e, pc, i.w, "SPECIAL"); break;
            }
            break;
        case 0x01: {  // REGIMM
            int64_t v = (int64_t)g[rs].lo;
            switch (rt) {
                case 0x00: branch(c, v < 0, pc, i.simm(), false); break;
                case 0x01: branch(c, v >= 0, pc, i.simm(), false); break;
                case 0x02: branch(c, v < 0, pc, i.simm(), true); break;
                case 0x03: branch(c, v >= 0, pc, i.simm(), true); break;
                case 0x10: g[31].lo = pc + 8; branch(c, v < 0, pc, i.simm(), false); break;
                case 0x11: g[31].lo = pc + 8; branch(c, v >= 0, pc, i.simm(), false); break;
                case 0x12: g[31].lo = pc + 8; branch(c, v < 0, pc, i.simm(), true); break;
                case 0x13: g[31].lo = pc + 8; branch(c, v >= 0, pc, i.simm(), true); break;
                case 0x18: c.sa = (uint32_t)(((g[rs].lo ^ i.imm()) & 0xF) * 8); break;    // MTSAB
                case 0x19: c.sa = (uint32_t)(((g[rs].lo ^ i.imm()) & 0x7) * 16); break;   // MTSAH
                default: unimpl(e, pc, i.w, "REGIMM"); break;
            }
            break;
        }
        case 0x02: c.branch_pending = true; c.branch_target = ((pc + 4) & 0xF0000000u) | ((i.w & 0x03FFFFFFu) << 2); break;  // J
        case 0x03: g[31].lo = pc + 8; c.branch_pending = true; c.branch_target = ((pc + 4) & 0xF0000000u) | ((i.w & 0x03FFFFFFu) << 2); break;  // JAL
        case 0x04: branch(c, g[rs].lo == g[rt].lo, pc, i.simm(), false); break;            // BEQ
        case 0x05: branch(c, g[rs].lo != g[rt].lo, pc, i.simm(), false); break;            // BNE
        case 0x06: branch(c, (int64_t)g[rs].lo <= 0, pc, i.simm(), false); break;          // BLEZ
        case 0x07: branch(c, (int64_t)g[rs].lo > 0, pc, i.simm(), false); break;           // BGTZ
        case 0x14: branch(c, g[rs].lo == g[rt].lo, pc, i.simm(), true); break;             // BEQL
        case 0x15: branch(c, g[rs].lo != g[rt].lo, pc, i.simm(), true); break;             // BNEL
        case 0x16: branch(c, (int64_t)g[rs].lo <= 0, pc, i.simm(), true); break;           // BLEZL
        case 0x17: branch(c, (int64_t)g[rs].lo > 0, pc, i.simm(), true); break;            // BGTZL
        case 0x08: case 0x09: g[rt].lo = sx32((uint32_t)g[rs].lo + (uint32_t)i.simm()); break;  // ADDI/ADDIU
        case 0x0A: g[rt].lo = (int64_t)g[rs].lo < i.simm(); break;                         // SLTI
        case 0x0B: g[rt].lo = g[rs].lo < (uint64_t)i.simm(); break;                        // SLTIU
        case 0x0C: g[rt].lo = g[rs].lo & i.imm(); break;
        case 0x0D: g[rt].lo = g[rs].lo | i.imm(); break;
        case 0x0E: g[rt].lo = g[rs].lo ^ i.imm(); break;
        case 0x0F: g[rt].lo = sx32(i.imm() << 16); break;                                  // LUI
        case 0x10: {  // COP0
            if (rs == 0x00) {  // MFC0
                uint32_t v = rd == 9 ? (uint32_t)e.steps : c.cop0[rd];
                g[rt].lo = sx32(v);
            } else if (rs == 0x04) {
                c.cop0[rd] = (uint32_t)g[rt].lo;                                             // MTC0
            } else if (rs == 0x10) {
                switch (i.fn()) {
                    case 0x18:  // ERET: ERL set -> ErrorEPC, else EPC (no delay slot)
                        if (c.cop0[12] & 0x4) { c.pc = c.cop0[30]; c.cop0[12] &= ~0x4u; }
                        else { c.pc = c.cop0[14]; c.cop0[12] &= ~0x2u; }
                        c.branch_pending = false;
                        in_delay = false;
                        break;
                    case 0x38: c.cop0[12] |= 0x10000; break;   // EI
                    case 0x39: c.cop0[12] &= ~0x10000u; break; // DI
                    case 0x01: case 0x02: case 0x06: case 0x08: break;  // TLB ops: ignore
                    default: unimpl(e, pc, i.w, "COP0.CO"); break;
                }
            } else if (rs == 0x08) {  // BC0F/BC0T/BC0FL/BC0TL: CPCOND0 = every DMA channel enabled in D_PCR has finished
                bool cond = e.dev ? (((~e.dev->d_pcr | e.dev->d_stat) & 0x3FF) == 0x3FF) : true;
                bool want = (rt & 1) != 0;
                branch(c, cond == want, pc, i.simm(), (rt & 2) != 0);
            } else {
                unimpl(e, pc, i.w, "COP0");
            }
            break;
        }
        case 0x11: exec_cop1(e, i, pc); break;
        case 0x18: case 0x19: g[rt].lo = g[rs].lo + (uint64_t)i.simm(); break;            // DADDI/DADDIU
        case 0x1A: case 0x1B: {  // LDL / LDR
            uint32_t a = addr(); uint32_t s = a & 7;
            uint64_t mem = m.read64(a & ~7u);
            if (i.op() == 0x1A) {
                uint64_t keep = s == 7 ? 0 : (0x00FFFFFFFFFFFFFFull >> (s * 8));
                g[rt].lo = (g[rt].lo & keep) | (mem << (56 - s * 8));
            } else {
                uint64_t keep = s == 0 ? 0 : (~0ull << (64 - s * 8));
                g[rt].lo = (g[rt].lo & keep) | (mem >> (s * 8));
            }
            break;
        }
        case 0x1C: exec_mmi(e, i, pc); break;
        case 0x1E: { uint32_t a = addr() & ~15u; g[rt].lo = m.read64(a); g[rt].hi = m.read64(a + 8); break; }   // LQ
        case 0x1F: { uint32_t a = addr() & ~15u; m.write64(a, g[rt].lo); m.write64(a + 8, g[rt].hi); break; }   // SQ
        case 0x20: g[rt].lo = (uint64_t)(int64_t)(int8_t)m.read8(addr()); break;            // LB
        case 0x21: g[rt].lo = (uint64_t)(int64_t)(int16_t)m.read16(addr()); break;          // LH
        case 0x22: case 0x26: {  // LWL / LWR
            uint32_t a = addr(); uint32_t s = a & 3;
            uint32_t mem = m.read32(a & ~3u);
            uint32_t cur = (uint32_t)g[rt].lo;
            if (i.op() == 0x22) g[rt].lo = sx32((cur & LWL_MASK[s]) | (mem << LWL_SH[s]));
            else if (s == 0) g[rt].lo = sx32(mem);
            else g[rt].lo = (g[rt].lo & 0xFFFFFFFF00000000ull) | ((cur & LWR_MASK[s]) | (mem >> LWR_SH[s]));
            break;
        }
        case 0x23: g[rt].lo = sx32(m.read32(addr())); break;                                // LW
        case 0x24: g[rt].lo = m.read8(addr()); break;                                       // LBU
        case 0x25: g[rt].lo = m.read16(addr()); break;                                      // LHU
        case 0x27: g[rt].lo = m.read32(addr()); break;                                      // LWU
        case 0x28: m.write8(addr(), (uint8_t)g[rt].lo); break;                              // SB
        case 0x29: m.write16(addr(), (uint16_t)g[rt].lo); break;                            // SH
        case 0x2A: case 0x2E: {  // SWL / SWR
            uint32_t a = addr(); uint32_t s = a & 3;
            uint32_t mem = m.read32(a & ~3u);
            uint32_t v = (uint32_t)g[rt].lo;
            if (i.op() == 0x2A) mem = (mem & SWL_MASK[s]) | (v >> LWL_SH[s]);
            else mem = (mem & SWR_MASK[s]) | (v << LWR_SH[s]);
            m.write32(a & ~3u, mem);
            break;
        }
        case 0x2B: m.write32(addr(), (uint32_t)g[rt].lo); break;                            // SW
        case 0x2C: case 0x2D: {  // SDL / SDR
            uint32_t a = addr(); uint32_t s = a & 7;
            uint64_t mem = m.read64(a & ~7u), v = g[rt].lo;
            if (i.op() == 0x2C) {
                uint64_t keep = s == 7 ? 0 : (~0ull << ((s + 1) * 8));
                mem = (mem & keep) | (v >> (56 - s * 8));
            } else {
                uint64_t keep = s == 0 ? 0 : (0xFFFFFFFFFFFFFFFFull >> (64 - s * 8));
                mem = (mem & keep) | (v << (s * 8));
            }
            m.write64(a & ~7u, mem);
            break;
        }
        case 0x2F: case 0x33: break;                                                         // CACHE / PREF
        case 0x31: { uint32_t v = m.read32(addr()); std::memcpy(&c.fpr[rt], &v, 4); break; }  // LWC1
        case 0x39: { uint32_t v; std::memcpy(&v, &c.fpr[rt], 4); m.write32(addr(), v); break; }  // SWC1
        case 0x37: g[rt].lo = m.read64(addr()); break;                                      // LD
        case 0x3F: m.write64(addr(), g[rt].lo); break;                                      // SD
        case 0x12: exec_cop2(e, i.w, pc); break;    // VU0 macro mode
        case 0x36: exec_lqc2(e, i.w, pc); break;    // LQC2
        case 0x3E: exec_sqc2(e, i.w, pc); break;    // SQC2
        default: unimpl(e, pc, i.w, "opcode"); break;
    }

    g[0].lo = 0;
    g[0].hi = 0;
    e.steps++;

    // Complete a branch whose delay slot just executed. (If a syscall switched
    // threads, emu.cpu now belongs to another thread and its own state applies.)
    if (in_delay && !e.halted && c.pc == pc + 4) c.pc = delay_target;
}
}  // namespace

void ee_step(Emu& e) {
    Cpu& c = e.cpu;
    Memory& m = e.mem;
    // (Only while the thread still runs: after the trap, with no other thread ready,
    // its context stays loaded and must idle below instead of trapping again forever.)
    // (Kernel entry/exit paths may change what is deliverable: they bump the epoch.)
    auto bump = [&] { if (e.dev) e.dev->irq_epoch++; };
    if (c.pc == THREAD_EXIT_MAGIC && e.kernel->current_runnable()) { e.kernel->thread_exit_trap(); bump(); return; }
    if (c.pc == SYSCALL_RETURN_MAGIC) { e.kernel->user_syscall_return(); bump(); return; }
    if (c.pc == IRQ_RETURN_MAGIC) { e.kernel->irq_return(); bump(); return; }
    // Deliver a pending IOP packet (SIF0 DMA interrupt) between instructions,
    // unless a handler or a user syscall is already running.
    Kernel& k = *e.kernel;
    const bool kernel_idle = !k.in_irq() && k.syscall_frames.empty();
    if (kernel_idle && (e.dev && e.iop && e.dev->irq_epoch == k.irq_seen && e.iop->to_ee.empty() ? k.irq_cache : k.irq_pending_cached())) {
        e.kernel->deliver_irq();
        bump();
        return;
    }
    if (!e.kernel->in_irq() && !e.kernel->current_runnable()) {
        // Every thread waits: skip ahead to the next timer/VBlank interrupt.
        bool skipped = e.kernel->idle_skip();
        bump();
        if (skipped) return;
        e.halt("all threads are blocked and no interrupt can wake them\n" + e.kernel->describe_threads());
        return;
    }

    uint32_t pc = c.pc;
    if (e.hle && !c.branch_pending && e.hle->hooked(pc)) {
        bool done = e.hle->call(e, pc);
        bump();
        if (done) { e.steps++; return; }
    }
    const uint8_t* fetch = m.ptr(pc);
    if (!fetch || (pc & 3)) {
        char b[96];
        std::snprintf(b, sizeof b, "instruction fetch from unmapped/unaligned address 0x%08X", pc);
        e.halt(b);
        return;
    }
    uint32_t iw;
    std::memcpy(&iw, fetch, 4);
    execute(e, c, m, pc, iw);
}

// Runs up to `budget` instructions (at least the first through ee_step's full
// checks). After a plain instruction, ee_step's checks give the same answer again
// as long as nothing bumped Devices::irq_epoch (no register access, syscall, HLE
// call or kernel entry/exit) and no IOP packet waits (its receive buffer is in
// RAM): magic return addresses aren't fetchable and HLE hooks are tested here,
// so those instructions run without the checks. Anything else goes back to
// ee_step for the next instruction.
void ee_run(Emu& e, uint64_t budget) {
    Cpu& c = e.cpu;
    Memory& m = e.mem;
    const uint64_t target = e.steps + budget;
    while (!e.halted && e.steps < target) {
        const uint64_t s0 = e.steps;
        const uint64_t ep = e.dev ? e.dev->irq_epoch : 0;
        ee_step(e);
        if (e.steps == s0 || e.halted) return;   // interrupt delivered, idle skip, ...: one call each, as before
        if (!e.dev || !e.iop || e.dev->irq_epoch != ep || !e.iop->to_ee.empty()) continue;
        uint32_t page = 0xFFFFFFFFu;
        const uint8_t* base = nullptr;
        while (e.steps < target) {
            const uint32_t pc = c.pc;
            if (pc & 3) break;
            if (e.hle && !c.branch_pending && e.hle->hooked(pc)) break;
            if ((pc & ~0xFFFu) != page) {
                base = m.ptr(pc & ~0xFFFu);
                if (!base) break;   // (magic return addresses, bad fetches: ee_step)
                page = pc & ~0xFFFu;
            }
            uint32_t iw;
            std::memcpy(&iw, base + (pc & 0xFFF), 4);
            execute(e, c, m, pc, iw);
            if (e.halted || e.dev->irq_epoch != ep) break;
        }
    }
}
