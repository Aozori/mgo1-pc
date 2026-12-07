// EE (R5900) interpreter: one instruction per call. Reference implementation for
// the future static recompiler; unimplemented instructions halt with a report.
// Also a block cache + x86 recompiler for common integer, load/store and branch code (on by
// default; MGO_EE_BLOCKS=0 turns it off).
#include <algorithm>
#include <climits>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <unordered_map>
#include <vector>


#include "devices.h"
#include "emu.h"
#include "gs.h"
#include "hle.h"
#include "iop.h"
#include "decomp/decomp.h"
#include "kernel.h"
#include "x64_asm.h"
#ifdef MGO_RECOMP
#include "recomp.h"
#endif

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>   // (after the project headers: its macros clash with names in them)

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

// The PS2's FPU has no infinities or NaNs: an all-ones exponent is just a very large
// number. x86 would turn such an operand (an integer read as a float, say) into a NaN
// that fails every comparison and spreads, so arithmetic, compares and conversions take
// it as the largest float of the same sign. Moves, loads and stores keep the bits.
// (Results need no clamp: rounding toward zero, finite operands never overflow to Inf.)
// MGO_FPU_IEEE=1: x86's rules, as before.
bool fpu_ieee() {
    static const bool on = std::getenv("MGO_FPU_IEEE") != nullptr;
    return on;
}
inline float fpu_in(float f) {
    uint32_t u;
    std::memcpy(&u, &f, 4);
    if ((u & 0x7F800000u) == 0x7F800000u && !fpu_ieee()) {
        u = (u & 0x80000000u) | 0x7F7FFFFFu;
        std::memcpy(&f, &u, 4);
    }
    return f;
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
            const uint32_t raw = bits(c.fpr[fs]);   // (ABS / MOV / NEG: the bits)
            const float a = fpu_in(c.fpr[fs]), b = fpu_in(c.fpr[ft]);
            switch (i.fn()) {
                case 0x00: c.fpr[fd] = a + b; return;
                case 0x01: c.fpr[fd] = a - b; return;
                case 0x02: c.fpr[fd] = a * b; return;
                case 0x03: c.fpr[fd] = b != 0.0f ? a / b : (std::signbit(a) != std::signbit(b) ? -3.4028235e38f : 3.4028235e38f); return;
                case 0x04: c.fpr[fd] = std::sqrt(std::fabs(b)); return;   // SQRT.S fd = sqrt(ft)
                case 0x05: c.fpr[fd] = flt(raw & 0x7FFFFFFFu); return;
                case 0x06: c.fpr[fd] = flt(raw); return;
                case 0x07: c.fpr[fd] = flt(raw ^ 0x80000000u); return;
                case 0x16:   // RSQRT.S (by zero: the largest float, as DIV.S)
                    c.fpr[fd] = b != 0.0f || fpu_ieee() ? a / std::sqrt(std::fabs(b))
                                                        : (std::signbit(a) != std::signbit(b) ? -3.4028235e38f : 3.4028235e38f);
                    return;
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

// ---------------------------------------------------------------------------
// Block cache: straight-line runs of code decoded once into compact operations.
//
// A block starts at a pc and runs to a branch plus its delay slot, to the end of
// its 4 KB page, to the next HLE-hooked pc, or to MAX_OPS. Common integer, load,
// store and branch instructions run inline; anything else runs through execute()
// one instruction at a time (OP_INTERP). The results are those of execute(), with
// the same instruction count: a block stops at the budget (also between a branch
// and its delay slot, leaving the branch pending as execute() would), and after
// anything that can change what ee_run checks between instructions (a hardware
// access, an interpreted instruction that bumped the interrupt epoch, changed pc
// or left a branch pending, a store into the block itself).
// A block is checked against the code in memory each time it is entered (its
// words are kept), so code loaded or patched at runtime is never run stale.

enum OpKind : uint8_t {
    OP_INTERP,
    OP_SLL, OP_SRL, OP_SRA, OP_SLLV, OP_SRLV, OP_SRAV, OP_DSLLV, OP_DSRLV, OP_DSRAV,
    OP_MOVZ, OP_MOVN, OP_MFHI, OP_MTHI, OP_MFLO, OP_MTLO,
    OP_ADDU, OP_SUBU, OP_AND, OP_OR, OP_XOR, OP_NOR, OP_SLT, OP_SLTU, OP_DADDU, OP_DSUBU,
    OP_DSLL, OP_DSRL, OP_DSRA, OP_DSLL32, OP_DSRL32, OP_DSRA32,
    OP_ADDIU, OP_SLTI, OP_SLTIU, OP_ANDI, OP_ORI, OP_XORI, OP_LUI, OP_DADDIU,
    OP_LB, OP_LBU, OP_LH, OP_LHU, OP_LW, OP_LWU, OP_LD, OP_LQ, OP_LWC1, OP_LQC2,
    OP_SB, OP_SH, OP_SW, OP_SD, OP_SQ, OP_SWC1, OP_SQC2,
    OP_NOP,   // (SYNC, PREF, CACHE)
    // COP1 (as exec_cop1): OP_FPU is an S-format operation, imm = its function code.
    OP_FPU, OP_CVTSW, OP_MFC1, OP_MTC1,
    OP_COP2,   // VU0 macro arithmetic, QMFC2 / CFC2 / QMTC2: exec_cop2 directly (never a branch or epoch change)
    // Branches (the delay slot follows as the block's last operation).
    OP_BEQ, OP_BNE, OP_BLEZ, OP_BGTZ, OP_BLTZ, OP_BGEZ, OP_J, OP_JR, OP_JALR,
    OP_BC1,   // t & 1: branch when the FPU condition is set
};
constexpr uint8_t F_LIKELY = 1, F_LINK = 2;

struct Op {
    uint8_t k, d, s, t;   // kind, destination (rd/rt), sources
    uint8_t f = 0;        // branch flags
    uint32_t imm = 0;     // sign-extended immediate, shift amount, or jump target
};

// (What a block entry reads comes first, in one cache line.)
struct alignas(64) Block {
    uint32_t pc = 0, phys = 0;
    uint32_t seen = 0;      // code page version (CodeWatch) when last found equal to memory; 0 none
    uint32_t hits = 0;      // runs since built (compiled once hot)
    void* fn = nullptr;     // compiled code (x86), or none yet
    uint64_t gen = 0;       // code buffer generation fn belongs to
    void* chain = nullptr;  // compiled code's checked entry for a block that jumps here directly (fn's generation)
    uint32_t chain_id = 0;  // which compilation `chain` checks for (0: none; a rebuilt block's old code stops matching)
    std::vector<Op> ops;
    bool ends_in_branch = false;
    std::vector<uint32_t> words;
    std::vector<uint64_t> entries;   // compiled code address of each operation (entry at any of them)
};

constexpr uint32_t MAX_OPS = 64;

inline bool is_branch(uint8_t k) { return k >= OP_BEQ; }

// The operation for one instruction (OP_INTERP when it isn't run inline).
Op decode(uint32_t w, uint32_t pc) {
    Ins i{w};
    const uint8_t rs = (uint8_t)i.rs(), rt = (uint8_t)i.rt(), rd = (uint8_t)i.rd();
    Op o{OP_INTERP, 0, rs, rt};
    // (an ALU result for r0 is discarded: those are no-ops, NOP itself is SLL r0, r0, 0)
    auto rr = [&](uint8_t k) { if (rd) { o.k = k; o.d = rd; } else o.k = OP_NOP; };      // rd = f(rs, rt)
    auto sh = [&](uint8_t k, uint32_t amount) { if (rd) { o.k = k; o.d = rd; o.imm = amount; } else o.k = OP_NOP; };
    auto ri = [&](uint8_t k, uint32_t v) { if (rt) { o.k = k; o.d = rt; o.imm = v; } else o.k = OP_NOP; };   // rt = f(rs, imm)
    auto ld = [&](uint8_t k) { if (rt) { o.k = k; o.d = rt; o.imm = (uint32_t)i.simm(); } };
    auto st = [&](uint8_t k) { o.k = k; o.imm = (uint32_t)i.simm(); };
    auto br = [&](uint8_t k, uint8_t f) { o.k = k; o.f = f; o.imm = pc + 4 + ((uint32_t)i.simm() << 2); };
    switch (i.op()) {
        case 0x00:
            switch (i.fn()) {
                case 0x00: sh(OP_SLL, i.sa()); break;
                case 0x02: sh(OP_SRL, i.sa()); break;
                case 0x03: sh(OP_SRA, i.sa()); break;
                case 0x04: rr(OP_SLLV); break;
                case 0x06: rr(OP_SRLV); break;
                case 0x07: rr(OP_SRAV); break;
                case 0x08: o.k = OP_JR; break;
                case 0x09: if (rd) { o.k = OP_JALR; o.d = rd; } break;
                case 0x0A: rr(OP_MOVZ); break;
                case 0x0B: rr(OP_MOVN); break;
                case 0x0F: o.k = OP_NOP; break;
                case 0x10: rr(OP_MFHI); break;
                case 0x11: o.k = OP_MTHI; break;
                case 0x12: rr(OP_MFLO); break;
                case 0x13: o.k = OP_MTLO; break;
                case 0x14: rr(OP_DSLLV); break;
                case 0x16: rr(OP_DSRLV); break;
                case 0x17: rr(OP_DSRAV); break;
                case 0x20: case 0x21: rr(OP_ADDU); break;
                case 0x22: case 0x23: rr(OP_SUBU); break;
                case 0x24: rr(OP_AND); break;
                case 0x25: rr(OP_OR); break;
                case 0x26: rr(OP_XOR); break;
                case 0x27: rr(OP_NOR); break;
                case 0x2A: rr(OP_SLT); break;
                case 0x2B: rr(OP_SLTU); break;
                case 0x2C: case 0x2D: rr(OP_DADDU); break;
                case 0x2E: case 0x2F: rr(OP_DSUBU); break;
                case 0x38: sh(OP_DSLL, i.sa()); break;
                case 0x3A: sh(OP_DSRL, i.sa()); break;
                case 0x3B: sh(OP_DSRA, i.sa()); break;
                case 0x3C: sh(OP_DSLL32, i.sa() + 32); break;
                case 0x3E: sh(OP_DSRL32, i.sa() + 32); break;
                case 0x3F: sh(OP_DSRA32, i.sa() + 32); break;
            }
            break;
        case 0x01:
            switch (rt) {
                case 0x00: br(OP_BLTZ, 0); break;
                case 0x01: br(OP_BGEZ, 0); break;
                case 0x02: br(OP_BLTZ, F_LIKELY); break;
                case 0x03: br(OP_BGEZ, F_LIKELY); break;
                case 0x10: br(OP_BLTZ, F_LINK); break;
                case 0x11: br(OP_BGEZ, F_LINK); break;
                case 0x12: br(OP_BLTZ, F_LINK | F_LIKELY); break;
                case 0x13: br(OP_BGEZ, F_LINK | F_LIKELY); break;
            }
            break;
        case 0x02: o.k = OP_J; o.imm = ((pc + 4) & 0xF0000000u) | ((w & 0x03FFFFFFu) << 2); break;
        case 0x03: o.k = OP_J; o.f = F_LINK; o.imm = ((pc + 4) & 0xF0000000u) | ((w & 0x03FFFFFFu) << 2); break;
        case 0x04: br(OP_BEQ, 0); break;
        case 0x05: br(OP_BNE, 0); break;
        case 0x06: br(OP_BLEZ, 0); break;
        case 0x07: br(OP_BGTZ, 0); break;
        case 0x14: br(OP_BEQ, F_LIKELY); break;
        case 0x15: br(OP_BNE, F_LIKELY); break;
        case 0x16: br(OP_BLEZ, F_LIKELY); break;
        case 0x17: br(OP_BGTZ, F_LIKELY); break;
        case 0x08: case 0x09: ri(OP_ADDIU, (uint32_t)i.simm()); break;
        case 0x0A: ri(OP_SLTI, (uint32_t)i.simm()); break;
        case 0x0B: ri(OP_SLTIU, (uint32_t)i.simm()); break;
        case 0x0C: ri(OP_ANDI, i.imm()); break;
        case 0x0D: ri(OP_ORI, i.imm()); break;
        case 0x0E: ri(OP_XORI, i.imm()); break;
        case 0x0F: ri(OP_LUI, i.imm() << 16); break;
        case 0x18: case 0x19: ri(OP_DADDIU, (uint32_t)i.simm()); break;
        case 0x1E: ld(OP_LQ); break;
        case 0x1F: st(OP_SQ); break;
        case 0x20: ld(OP_LB); break;
        case 0x21: ld(OP_LH); break;
        case 0x23: ld(OP_LW); break;
        case 0x24: ld(OP_LBU); break;
        case 0x25: ld(OP_LHU); break;
        case 0x27: ld(OP_LWU); break;
        case 0x28: st(OP_SB); break;
        case 0x29: st(OP_SH); break;
        case 0x2B: st(OP_SW); break;
        case 0x2F: case 0x33: o.k = OP_NOP; break;
        case 0x31: o.k = OP_LWC1; o.d = rt; o.imm = (uint32_t)i.simm(); break;   // (fpr: no r0 rule)
        case 0x39: st(OP_SWC1); break;
        case 0x11:   // COP1
            switch (rs) {
                case 0x00: if (rt) { o.k = OP_MFC1; o.d = rt; o.s = rd; } else o.k = OP_NOP; break;
                case 0x04: o.k = OP_MTC1; o.d = rd; break;
                case 0x08: br(OP_BC1, (rt & 2) ? F_LIKELY : 0); break;
                case 0x10:
                    switch (i.fn()) {
                        case 0x00: case 0x01: case 0x02: case 0x05: case 0x06: case 0x07:
                        case 0x18: case 0x19: case 0x1A: case 0x1C: case 0x1D: case 0x1E: case 0x1F:
                        case 0x28: case 0x29: case 0x30: case 0x32: case 0x34: case 0x36:
                            o.k = OP_FPU; o.d = (uint8_t)i.sa(); o.s = rd; o.imm = i.fn();
                            break;
                    }
                    break;
                case 0x14: if (i.fn() == 0x20) { o.k = OP_CVTSW; o.d = (uint8_t)i.sa(); o.s = rd; } break;
            }
            break;
        case 0x12:   // COP2: CO = 1 (macro ops) and the plain register transfers
            if ((w >> 25) & 1) o.k = OP_COP2;
            else if (rs == 0x01 || rs == 0x02 || rs == 0x05) o.k = OP_COP2;
            break;
        case 0x36:   // LQC2 (vf0 is never written, and then nothing is read either)
            if (rt) { o.k = OP_LQC2; o.d = rt; o.imm = (uint32_t)i.simm(); } else o.k = OP_NOP;
            break;
        case 0x3E: st(OP_SQC2); break;
        case 0x37: ld(OP_LD); break;
        case 0x3F: st(OP_SD); break;
    }
    return o;
}

// RAM / scratchpad pointer for an address (as Memory::ptr), inline.
inline uint8_t* fast_ptr(Memory& m, uint32_t a) {
    if (a - SPR_BASE < SPR_SIZE) return &m.spr[a - SPR_BASE];
    uint32_t p = ee_phys(a);
    if (p < 0x10000000u) return &m.ram[p & (RAM_SIZE - 1)];
    return nullptr;
}

struct BlockCache {
    std::unordered_map<uint32_t, std::unique_ptr<Block>> blocks;
    std::vector<Block*> table = std::vector<Block*>(1u << 16, nullptr);   // direct-mapped by pc
    // Any pc inside a block (direct-mapped): entering there runs the rest of that block,
    // so stopping at the budget doesn't start a new block at every resume point.
    struct Cover { uint32_t pc = 1; uint32_t k = 0; Block* b = nullptr; };
    std::vector<Cover> cover = std::vector<Cover>(1u << 16);
    uint64_t built = 0, rebuilt = 0, compiled = 0, resets = 0, runs = 0, run_ops = 0, cover_hits = 0, misses = 0, links = 0;
};
BlockCache g_blocks;

void build(Emu& e, Block& b, uint32_t pc, const uint8_t* page) {
    b.pc = pc;
    b.phys = ee_phys(pc);
    b.words.clear();
    b.ops.clear();
    b.ends_in_branch = false;
    b.fn = nullptr;
    b.chain = nullptr;
    b.chain_id = 0;
    b.hits = 0;
    b.seen = 0;
    const uint32_t page_end = (pc & ~0xFFFu) + 0x1000;
    for (uint32_t a = pc; a < page_end && b.ops.size() < MAX_OPS; a += 4) {
        if (a != pc && e.hle && e.hle->hooked(a)) break;   // (ee_run calls the hook there)
        uint32_t w;
        std::memcpy(&w, page + (a & 0xFFF), 4);
        Op o = decode(w, a);
        if (is_branch(o.k)) {
            // Inline only with an inline, non-branch delay slot in this page; else the
            // interpreter runs the branch (and then the slot, with the branch pending).
            if (a + 4 < page_end) {
                uint32_t w2;
                std::memcpy(&w2, page + ((a + 4) & 0xFFF), 4);
                Op slot = decode(w2, a + 4);
                if (slot.k != OP_INTERP && !is_branch(slot.k)) {
                    b.words.push_back(w); b.ops.push_back(o);
                    b.words.push_back(w2); b.ops.push_back(slot);
                    b.ends_in_branch = true;
                    break;
                }
            }
            if (b.ops.empty()) { o = Op{OP_INTERP, 0, 0, 0}; b.words.push_back(w); b.ops.push_back(o); }
            break;
        }
        b.words.push_back(w);
        b.ops.push_back(o);
    }
    for (uint32_t k = 1; k < (uint32_t)b.ops.size(); k++) {
        uint32_t a = pc + k * 4;
        g_blocks.cover[(a >> 2) & 0xFFFF] = BlockCache::Cover{a, k, &b};
    }
}

// n code words still equal to a block's copy. Inline: blocks are short (a few words) and
// this runs at every block entry, where a CRT memcmp call cost more than the compare.
inline bool same_words(const uint32_t* a, const uint8_t* b, size_t n) {
    uint64_t diff = 0;
    size_t k = 0;
    for (; k + 2 <= n; k += 2) {
        uint64_t x, y;
        std::memcpy(&x, a + k, 8);
        std::memcpy(&y, b + k * 4, 8);
        diff |= x ^ y;
    }
    if (k < n) {
        uint32_t x = a[k], y;
        std::memcpy(&y, b + k * 4, 4);
        diff |= x ^ y;
    }
    return diff == 0;
}

// Write tracking for EE code pages: a RAM page holding a checked block is made
// read-only, and the first write to it (from anywhere in this process: EE stores,
// compiled code, DMA, HLE copies) faults; the handler lifts the protection and bumps
// the page's version. A block whose page is still protected at the version it was
// checked at is unchanged, so its words aren't compared again on entry. A page written
// again and again (code next to data) stops being protected after HOT_FAULTS, and its
// blocks are compared on every entry as before. MGO_EE_WATCH=0: always compare.
struct CodeWatch {
    static constexpr uint32_t PAGES = RAM_SIZE >> 12, HOT_FAULTS = 64;
    uint8_t* base = nullptr;
    bool on = false;
    uint32_t ver[PAGES] = {};       // starts at 1 (0: never matches a block's `seen`)
    uint8_t state[PAGES] = {};      // 0 writable, 1 protected, 2 hot (left writable)
    uint16_t faults[PAGES] = {};
    uint64_t protects = 0, total_faults = 0, hot = 0;
};
CodeWatch g_watch;

LONG CALLBACK code_watch_fault(EXCEPTION_POINTERS* x) {
    const EXCEPTION_RECORD* r = x->ExceptionRecord;
    if (r->ExceptionCode != EXCEPTION_ACCESS_VIOLATION || r->NumberParameters < 2 || r->ExceptionInformation[0] != 1)
        return EXCEPTION_CONTINUE_SEARCH;
    const uintptr_t off = (uintptr_t)r->ExceptionInformation[1] - (uintptr_t)g_watch.base;
    if (!g_watch.base || off >= RAM_SIZE) return EXCEPTION_CONTINUE_SEARCH;
    const uint32_t p = (uint32_t)(off >> 12);
    if (g_watch.state[p] != 1) return EXCEPTION_CONTINUE_SEARCH;
    DWORD old;
    if (!VirtualProtect(g_watch.base + ((size_t)p << 12), 4096, PAGE_READWRITE, &old)) return EXCEPTION_CONTINUE_SEARCH;
    g_watch.ver[p]++;
    g_watch.total_faults++;
    if (++g_watch.faults[p] >= CodeWatch::HOT_FAULTS) { g_watch.state[p] = 2; g_watch.hot++; }
    else g_watch.state[p] = 0;
    return EXCEPTION_CONTINUE_EXECUTION;
}

void code_watch_init(Memory& m) {
    static bool tried = false;
    if (tried) return;
    tried = true;
    const char* v = std::getenv("MGO_EE_WATCH");
    if (v && v[0] == '0') return;
    if (((uintptr_t)m.ram.data() & 4095) || !AddVectoredExceptionHandler(1, code_watch_fault)) return;
    g_watch.base = m.ram.data();
    for (uint32_t& w : g_watch.ver) w = 1;
    g_watch.on = true;
}

// Block b (words from k on) still matches the code at `code`: by its page's version
// while the page is protected, else by comparing (and then protecting the page).
inline bool block_current(const Block& b, uint32_t k, const uint8_t* code) {
    const uint32_t p = b.phys >> 12;
    if (b.phys < RAM_SIZE && g_watch.state[p] == 1 && b.seen == g_watch.ver[p]) return true;
    if (!same_words(b.words.data() + k, code, b.words.size() - k)) return false;
    // Entered in the middle: `seen` speaks for the whole block, and the words before k may be
    // another stage's (the rest can match by chance: one shared instruction is enough).
    if (k && !same_words(b.words.data(), code - k * 4, k)) return true;
    if (g_watch.on && b.phys < RAM_SIZE && g_watch.state[p] != 2) {
        if (g_watch.state[p] == 0) {
            DWORD old;
            if (!VirtualProtect(g_watch.base + ((size_t)p << 12), 4096, PAGE_READONLY, &old)) return true;
            g_watch.state[p] = 1;
            g_watch.protects++;
        }
        const_cast<Block&>(b).seen = g_watch.ver[p];
    }
    return true;
}

// The block at pc, built or rebuilt as needed (nullptr: none for this pc).
Block* block_at(Emu& e, Memory& m, uint32_t pc, uint32_t& k0) {
    const uint8_t* code = fast_ptr(m, pc);
    if (!code) return nullptr;
    k0 = 0;
    Block*& slot = g_blocks.table[(pc >> 2) & 0xFFFF];
    Block* b = slot;
    if (!b || b->pc != pc) {
        const BlockCache::Cover& cv = g_blocks.cover[(pc >> 2) & 0xFFFF];
        if (cv.pc == pc && cv.b && cv.b->pc + cv.k * 4 == pc && cv.k < cv.b->words.size() &&
            block_current(*cv.b, cv.k, code)) {
            k0 = cv.k;
            g_blocks.cover_hits++;
            return cv.b;
        }
        g_blocks.misses++;
        std::unique_ptr<Block>& owned = g_blocks.blocks[pc];
        if (!owned) {
            owned = std::make_unique<Block>();
            build(e, *owned, pc, code - (pc & 0xFFF));
            g_blocks.built++;
            slot = owned.get();
            return owned.get();
        }
        b = slot = owned.get();
    }
    if (!block_current(*b, 0, code)) {
        build(e, *b, pc, code - (pc & 0xFFF));
        g_blocks.rebuilt++;
    }
    return b;
}

// An OP_FPU operation (exec_cop1's S format).
inline void fpu_op(Cpu& c, const Op& o) {
    const float ra = c.fpr[o.s], a = fpu_in(ra), b = fpu_in(c.fpr[o.t]);   // (ra: moves keep the bits)
    float& fd = c.fpr[o.d];
    auto raw = [&](uint32_t keep, uint32_t flip) { uint32_t u; std::memcpy(&u, &ra, 4); u = (u & keep) ^ flip; std::memcpy(&fd, &u, 4); };
    auto setc = [&](bool v) { c.fcr31 = v ? (c.fcr31 | 0x00800000u) : (c.fcr31 & ~0x00800000u); };
    switch (o.imm) {
        case 0x00: fd = a + b; break;
        case 0x01: fd = a - b; break;
        case 0x02: fd = a * b; break;
        case 0x05: raw(0x7FFFFFFFu, 0); break;
        case 0x06: raw(~0u, 0); break;
        case 0x07: raw(~0u, 0x80000000u); break;
        case 0x18: c.acc = a + b; break;
        case 0x19: c.acc = a - b; break;
        case 0x1A: c.acc = a * b; break;
        case 0x1C: fd = c.acc + a * b; break;
        case 0x1D: fd = c.acc - a * b; break;
        case 0x1E: c.acc += a * b; break;
        case 0x1F: c.acc -= a * b; break;
        case 0x28: fd = a > b ? a : b; break;
        case 0x29: fd = a < b ? a : b; break;
        case 0x30: setc(false); break;
        case 0x32: setc(a == b); break;
        case 0x34: setc(a < b); break;
        case 0x36: setc(a <= b); break;
    }
}

// Runs block b from its start while e.steps < target (see the comment above).
void run_block(Emu& e, Cpu& c, Memory& m, const Block& b, uint32_t k0, uint64_t target, uint64_t ep) {
    u128* g = c.gpr;
    const uint32_t n = (uint32_t)b.ops.size();
    uint64_t steps = e.steps;
    bool in_slot = false, taken = false;   // (the last operation ran a branch; this one is its delay slot)
    uint32_t btarget = 0;
    const uint32_t end_pc = b.pc + n * 4;
    // pc after the operation at `pc`: the branch target after a taken branch's slot.
    auto next_pc = [&](uint32_t pc) { return in_slot && taken ? btarget : pc + 4; };
    auto stop = [&](uint32_t pc_next) { c.pc = pc_next; e.steps = steps; };
    auto hw_changed = [&] { return e.halted || e.dev->irq_epoch != ep; };
    for (uint32_t k = k0; k < n; k++) {
        const uint32_t pc = b.pc + k * 4;
        if (steps >= target) {   // budget used up: continue from here next time
            c.pc = pc;
            if (in_slot && taken) { c.branch_pending = true; c.branch_target = btarget; }
            e.steps = steps;
            return;
        }
        const Op& o = b.ops[k];
        const uint8_t d = o.d;
        const uint64_t a64 = g[o.s].lo, b64 = g[o.t].lo;
        auto addr = [&] { return (uint32_t)(a64 + (uint64_t)(int64_t)(int32_t)o.imm); };
        bool hw = false;   // a hardware access: check what ee_run checks
        bool self_store = false;
        auto store_check = [&](uint32_t a, uint32_t size) {
            uint32_t p = ee_phys(a);
            if (p < b.phys + n * 4 && p + size > b.phys) self_store = true;
        };
        switch (o.k) {
            case OP_INTERP: {
                e.steps = steps;
                execute(e, c, m, pc, b.words[k]);
                steps = e.steps;
                if (hw_changed() || c.pc != pc + 4 || c.branch_pending) return;   // (pc, steps already set)
                continue;
            }
            case OP_SLL: g[d].lo = sx32((uint32_t)b64 << o.imm); break;
            case OP_SRL: g[d].lo = sx32((uint32_t)b64 >> o.imm); break;
            case OP_SRA: g[d].lo = sx32((uint32_t)((int32_t)b64 >> o.imm)); break;
            case OP_SLLV: g[d].lo = sx32((uint32_t)b64 << (a64 & 31)); break;
            case OP_SRLV: g[d].lo = sx32((uint32_t)b64 >> (a64 & 31)); break;
            case OP_SRAV: g[d].lo = sx32((uint32_t)((int32_t)b64 >> (a64 & 31))); break;
            case OP_DSLLV: g[d].lo = b64 << (a64 & 63); break;
            case OP_DSRLV: g[d].lo = b64 >> (a64 & 63); break;
            case OP_DSRAV: g[d].lo = (uint64_t)((int64_t)b64 >> (a64 & 63)); break;
            case OP_MOVZ: if (b64 == 0) g[d].lo = a64; break;
            case OP_MOVN: if (b64 != 0) g[d].lo = a64; break;
            case OP_MFHI: g[d].lo = c.hi; break;
            case OP_MTHI: c.hi = a64; break;
            case OP_MFLO: g[d].lo = c.lo; break;
            case OP_MTLO: c.lo = a64; break;
            case OP_ADDU: g[d].lo = sx32((uint32_t)a64 + (uint32_t)b64); break;
            case OP_SUBU: g[d].lo = sx32((uint32_t)a64 - (uint32_t)b64); break;
            case OP_AND: g[d].lo = a64 & b64; break;
            case OP_OR: g[d].lo = a64 | b64; break;
            case OP_XOR: g[d].lo = a64 ^ b64; break;
            case OP_NOR: g[d].lo = ~(a64 | b64); break;
            case OP_SLT: g[d].lo = (int64_t)a64 < (int64_t)b64; break;
            case OP_SLTU: g[d].lo = a64 < b64; break;
            case OP_DADDU: g[d].lo = a64 + b64; break;
            case OP_DSUBU: g[d].lo = a64 - b64; break;
            case OP_DSLL: case OP_DSLL32: g[d].lo = b64 << o.imm; break;
            case OP_DSRL: case OP_DSRL32: g[d].lo = b64 >> o.imm; break;
            case OP_DSRA: case OP_DSRA32: g[d].lo = (uint64_t)((int64_t)b64 >> o.imm); break;
            case OP_ADDIU: g[d].lo = sx32((uint32_t)a64 + o.imm); break;
            case OP_SLTI: g[d].lo = (int64_t)a64 < (int64_t)(int32_t)o.imm; break;
            case OP_SLTIU: g[d].lo = a64 < (uint64_t)(int64_t)(int32_t)o.imm; break;
            case OP_ANDI: g[d].lo = a64 & o.imm; break;
            case OP_ORI: g[d].lo = a64 | o.imm; break;
            case OP_XORI: g[d].lo = a64 ^ o.imm; break;
            case OP_LUI: g[d].lo = sx32(o.imm); break;
            case OP_DADDIU: g[d].lo = a64 + (uint64_t)(int64_t)(int32_t)o.imm; break;
            case OP_FPU: fpu_op(c, o); break;
            case OP_COP2:   // (as execute: r0 stays zero; check for a halt like a hardware access)
                exec_cop2(e, b.words[k], pc);
                g[0].lo = 0; g[0].hi = 0;
                hw = true;
                break;
            case OP_CVTSW: { int32_t v; std::memcpy(&v, &c.fpr[o.s], 4); c.fpr[d] = (float)v; break; }
            case OP_MFC1: { uint32_t v; std::memcpy(&v, &c.fpr[o.s], 4); g[d].lo = sx32(v); break; }
            case OP_MTC1: { uint32_t v = (uint32_t)b64; std::memcpy(&c.fpr[d], &v, 4); break; }
#define MGO_LOAD(KIND, T, READ, EXPR)                                                        \
            case KIND: {                                                                     \
                uint32_t a = addr();                                                         \
                T v;                                                                         \
                if (uint8_t* p = fast_ptr(m, a)) std::memcpy(&v, p, sizeof v);               \
                else { e.steps = steps; c.pc = pc + 4; v = (T)m.READ(a); hw = true; }                        \
                g[d].lo = EXPR;                                                              \
                break;                                                                       \
            }
            MGO_LOAD(OP_LB, uint8_t, read8, (uint64_t)(int64_t)(int8_t)v)
            MGO_LOAD(OP_LBU, uint8_t, read8, (uint64_t)v)
            MGO_LOAD(OP_LH, uint16_t, read16, (uint64_t)(int64_t)(int16_t)v)
            MGO_LOAD(OP_LHU, uint16_t, read16, (uint64_t)v)
            MGO_LOAD(OP_LW, uint32_t, read32, (uint64_t)sx32(v))
            MGO_LOAD(OP_LWU, uint32_t, read32, (uint64_t)v)
            MGO_LOAD(OP_LD, uint64_t, read64, v)
#undef MGO_LOAD
            case OP_LQ: {
                uint32_t a = addr() & ~15u;
                if (uint8_t* p = fast_ptr(m, a)) { std::memcpy(&g[d].lo, p, 8); std::memcpy(&g[d].hi, p + 8, 8); }
                else { e.steps = steps; c.pc = pc + 4; g[d].lo = m.read64(a); g[d].hi = m.read64(a + 8); hw = true; }
                break;
            }
            case OP_LWC1: {
                uint32_t a = addr(), v;
                if (uint8_t* p = fast_ptr(m, a)) std::memcpy(&v, p, 4);
                else { e.steps = steps; c.pc = pc + 4; v = m.read32(a); hw = true; }
                std::memcpy(&c.fpr[d], &v, 4);
                break;
            }
#define MGO_STORE(KIND, T, WRITE, VAL)                                                       \
            case KIND: {                                                                     \
                uint32_t a = addr();                                                         \
                T v = (T)(VAL);                                                              \
                if (uint8_t* p = fast_ptr(m, a)) { std::memcpy(p, &v, sizeof v); store_check(a, sizeof v); } \
                else { e.steps = steps; c.pc = pc + 4; m.WRITE(a, v); hw = true; }                           \
                break;                                                                       \
            }
            MGO_STORE(OP_SB, uint8_t, write8, b64)
            MGO_STORE(OP_SH, uint16_t, write16, b64)
            MGO_STORE(OP_SW, uint32_t, write32, b64)
            MGO_STORE(OP_SD, uint64_t, write64, b64)
#undef MGO_STORE
            case OP_SWC1: {
                uint32_t a = addr(), v;
                std::memcpy(&v, &c.fpr[o.t], 4);
                if (uint8_t* p = fast_ptr(m, a)) { std::memcpy(p, &v, 4); store_check(a, 4); }
                else { e.steps = steps; c.pc = pc + 4; m.write32(a, v); hw = true; }
                break;
            }
            case OP_SQ: {
                uint32_t a = addr() & ~15u;
                if (uint8_t* p = fast_ptr(m, a)) { std::memcpy(p, &g[o.t].lo, 8); std::memcpy(p + 8, &g[o.t].hi, 8); store_check(a, 16); }
                else { e.steps = steps; c.pc = pc + 4; m.write64(a, g[o.t].lo); m.write64(a + 8, g[o.t].hi); hw = true; }
                break;
            }
            case OP_LQC2: {   // (as exec_lqc2)
                uint32_t a = addr() & ~15u;
                float* vf = e.vu0.vf[d];
                if (uint8_t* p = fast_ptr(m, a)) std::memcpy(vf, p, 16);
                else { e.steps = steps; c.pc = pc + 4; for (int q = 0; q < 4; q++) { uint32_t v = m.read32(a + q * 4); std::memcpy(&vf[q], &v, 4); } hw = true; }
                break;
            }
            case OP_SQC2: {   // (as exec_sqc2)
                uint32_t a = addr() & ~15u;
                const float* vf = e.vu0.vf[o.t];
                if (uint8_t* p = fast_ptr(m, a)) { std::memcpy(p, vf, 16); store_check(a, 16); }
                else { e.steps = steps; c.pc = pc + 4; for (int q = 0; q < 4; q++) { uint32_t v; std::memcpy(&v, &vf[q], 4); m.write32(a + q * 4, v); } hw = true; }
                break;
            }
            case OP_NOP: break;
            default: {   // branches (never in a delay slot: the builder puts an inline non-branch there)
                bool cond = true;
                uint32_t t = o.imm;
                switch (o.k) {
                    case OP_BEQ: cond = a64 == b64; break;
                    case OP_BNE: cond = a64 != b64; break;
                    case OP_BLEZ: cond = (int64_t)a64 <= 0; break;
                    case OP_BGTZ: cond = (int64_t)a64 > 0; break;
                    case OP_BLTZ: cond = (int64_t)a64 < 0; break;
                    case OP_BGEZ: cond = (int64_t)a64 >= 0; break;
                    case OP_JR: t = (uint32_t)a64; break;
                    case OP_JALR: t = (uint32_t)a64; g[d].lo = pc + 8; break;
                    case OP_BC1: cond = ((c.fcr31 >> 23) & 1) == (o.t & 1u); break;
                    default: break;   // OP_J (JAL with F_LINK)
                }
                if (o.f & F_LINK) g[31].lo = pc + 8;
                steps++;
                if (!cond && (o.f & F_LIKELY)) { stop(pc + 8); return; }   // delay slot annulled
                in_slot = true; taken = cond; btarget = t;
                continue;
            }
        }
        steps++;
        if (hw && hw_changed()) { stop(next_pc(pc)); return; }
        if (self_store) { stop(next_pc(pc)); return; }   // (the block's own code may have changed)
        if (in_slot) { stop(next_pc(pc)); return; }      // (the slot is a block's last operation)
    }
    stop(end_pc);
}

bool use_blocks() {
    // On by default: same instruction counts and results as execute() (savestates equal
    // except struct padding and Cpu::branch_target, which is only read while a branch is
    // pending). MGO_EE_BLOCKS=0: the plain interpreter; MGO_EE_JIT=0: blocks without x86.
    static const bool on = [] { const char* v = std::getenv("MGO_EE_BLOCKS"); return !(v && v[0] == '0'); }();
    return on;
}

// ---------------------------------------------------------------------------
// x86-64 code for blocks (Windows ABI). A compiled block is
//   void fn(Cpu* c, Emu* e, uint64_t* steps, uint64_t target)
// and leaves exactly the state run_block() would. Integer ALU operations and
// branches are inline; loads, stores and OP_INTERP call one C++ helper per kind
// (mem_helper<K>), which does what run_block() does for that operation.
// Registers: rbx = Cpu*, rsi = Emu*, rdi = &e.steps, r12 = steps, r13 = target,
// r14 = branch taken (0/1), r15 = branch target.

uint64_t g_ep = 0;   // interrupt epoch at ee_run's entry (what the helpers compare against)
uint32_t g_entry_k = 0;   // operation a compiled block is entered at
uint8_t* g_ram = nullptr;   // EE RAM (inline loads / stores of plain RAM addresses)
uint8_t* g_spr = nullptr;   // scratchpad (inline loads / stores at 0x70000000-0x70003FEF)
float* g_vf = nullptr;      // VU0 vf registers (LQC2 / SQC2)
Vu0* g_vu0 = nullptr;       // VU0 (macro arithmetic called from compiled code)
// Block linking: a compiled block whose next pc is known (fall-through, direct branch)
// ends with `jmp [slot]`. A slot starts out pointing at a stub that leaves the slot's
// address in g_link_slot and returns to ee_run, which then points it at the next block's
// chain entry if that's the compiled block it runs next. The chain entry repeats ee_run's
// checks between blocks (interrupt epoch, halt, code page version, budget) and returns to
// ee_run through the same stub path when one fails. MGO_EE_LINK=0 turns it off.
void** g_link_slot = nullptr;
const uint64_t* g_epoch_addr = nullptr;   // &e.dev->irq_epoch
const bool* g_halted_addr = nullptr;      // &e.halted
uint32_t g_chain_ids = 0;
bool use_link() {
    static const bool on = [] { const char* v = std::getenv("MGO_EE_LINK"); return !(v && v[0] == '0'); }();
    return on;
}

template <int K>
int mem_helper(Emu* ep, Cpu* cp, const Block* bp, uint32_t k) {
    Emu& e = *ep;
    Cpu& c = *cp;
    Memory& m = e.mem;
    const Block& b = *bp;
    const Op& o = b.ops[k];
    const uint32_t pc = b.pc + k * 4;
    u128* g = c.gpr;
    if (K == OP_COP2) {
        exec_cop2(e, b.words[k], pc);
        g[0].lo = 0; g[0].hi = 0;
        e.steps++;
        return e.halted;
    }
    if (K == OP_INTERP) {
        execute(e, c, m, pc, b.words[k]);
        return e.halted || e.dev->irq_epoch != g_ep || c.pc != pc + 4 || c.branch_pending;
    }
    const uint32_t a = (uint32_t)(g[o.s].lo + (uint64_t)(int64_t)(int32_t)o.imm);
    const uint8_t d = o.d;
    bool hw = false, self_store = false;
    auto store_check = [&](uint32_t addr, uint32_t size) {
        uint32_t p = ee_phys(addr);
        if (p < b.phys + (uint32_t)b.ops.size() * 4 && p + size > b.phys) self_store = true;
    };
    auto slow = [&] { c.pc = pc + 4; hw = true; };
    switch (K) {
#define MGO_LOAD(KIND, T, READ, EXPR)                                             \
        case KIND: {                                                              \
            T v;                                                                  \
            if (uint8_t* p = fast_ptr(m, a)) std::memcpy(&v, p, sizeof v);        \
            else { slow(); v = (T)m.READ(a); }                                    \
            g[d].lo = EXPR;                                                       \
            break;                                                                \
        }
        MGO_LOAD(OP_LB, uint8_t, read8, (uint64_t)(int64_t)(int8_t)v)
        MGO_LOAD(OP_LBU, uint8_t, read8, (uint64_t)v)
        MGO_LOAD(OP_LH, uint16_t, read16, (uint64_t)(int64_t)(int16_t)v)
        MGO_LOAD(OP_LHU, uint16_t, read16, (uint64_t)v)
        MGO_LOAD(OP_LW, uint32_t, read32, (uint64_t)sx32(v))
        MGO_LOAD(OP_LWU, uint32_t, read32, (uint64_t)v)
        MGO_LOAD(OP_LD, uint64_t, read64, v)
#undef MGO_LOAD
        case OP_LQ: {
            uint32_t q = a & ~15u;
            if (uint8_t* p = fast_ptr(m, q)) { std::memcpy(&g[d].lo, p, 8); std::memcpy(&g[d].hi, p + 8, 8); }
            else { slow(); g[d].lo = m.read64(q); g[d].hi = m.read64(q + 8); }
            break;
        }
        case OP_LWC1: {
            uint32_t v;
            if (uint8_t* p = fast_ptr(m, a)) std::memcpy(&v, p, 4);
            else { slow(); v = m.read32(a); }
            std::memcpy(&c.fpr[d], &v, 4);
            break;
        }
#define MGO_STORE(KIND, T, WRITE)                                                 \
        case KIND: {                                                              \
            T v = (T)g[o.t].lo;                                                   \
            if (uint8_t* p = fast_ptr(m, a)) { std::memcpy(p, &v, sizeof v); store_check(a, sizeof v); } \
            else { slow(); m.WRITE(a, v); }                                       \
            break;                                                                \
        }
        MGO_STORE(OP_SB, uint8_t, write8)
        MGO_STORE(OP_SH, uint16_t, write16)
        MGO_STORE(OP_SW, uint32_t, write32)
        MGO_STORE(OP_SD, uint64_t, write64)
#undef MGO_STORE
        case OP_SWC1: {
            uint32_t v;
            std::memcpy(&v, &c.fpr[o.t], 4);
            if (uint8_t* p = fast_ptr(m, a)) { std::memcpy(p, &v, 4); store_check(a, 4); }
            else { slow(); m.write32(a, v); }
            break;
        }
        case OP_SQ: {
            uint32_t q = a & ~15u;
            if (uint8_t* p = fast_ptr(m, q)) { std::memcpy(p, &g[o.t].lo, 8); std::memcpy(p + 8, &g[o.t].hi, 8); store_check(q, 16); }
            else { slow(); m.write64(q, g[o.t].lo); m.write64(q + 8, g[o.t].hi); }
            break;
        }
        case OP_LQC2: {
            uint32_t q = a & ~15u;
            float* vf = e.vu0.vf[d];
            if (uint8_t* p = fast_ptr(m, q)) std::memcpy(vf, p, 16);
            else { slow(); for (int w = 0; w < 4; w++) { uint32_t v = m.read32(q + w * 4); std::memcpy(&vf[w], &v, 4); } }
            break;
        }
        case OP_SQC2: {
            uint32_t q = a & ~15u;
            const float* vf = e.vu0.vf[o.t];
            if (uint8_t* p = fast_ptr(m, q)) { std::memcpy(p, vf, 16); store_check(q, 16); }
            else { slow(); for (int w = 0; w < 4; w++) { uint32_t v; std::memcpy(&v, &vf[w], 4); m.write32(q + w * 4, v); } }
            break;
        }
        default: break;
    }
    e.steps++;
    return (hw && (e.halted || e.dev->irq_epoch != g_ep)) || self_store;
}

using HelperFn = int (*)(Emu*, Cpu*, const Block*, uint32_t);
HelperFn helper_for(uint8_t k) {
    switch (k) {
#define H(K) case K: return &mem_helper<K>;
        H(OP_INTERP) H(OP_COP2) H(OP_LB) H(OP_LBU) H(OP_LH) H(OP_LHU) H(OP_LW) H(OP_LWU) H(OP_LD) H(OP_LQ) H(OP_LWC1) H(OP_LQC2)
        H(OP_SB) H(OP_SH) H(OP_SW) H(OP_SD) H(OP_SQ) H(OP_SWC1) H(OP_SQC2)
#undef H
        default: return nullptr;
    }
}

using BlockFn = void (*)(Cpu*, Emu*, uint64_t*, uint64_t);

struct CodeBuf {
    uint8_t* base = nullptr;
    size_t size = 0, used = 0, committed = 0;
    uint64_t generation = 1;   // bumped when the buffer is reset (compiled code dropped)
    bool tried = false;
};
CodeBuf g_code;

bool use_jit() {
    static const bool on = [] { const char* v = std::getenv("MGO_EE_JIT"); return !(v && v[0] == '0'); }();
    return on;
}

// Operand limits for COP1 (fpu_in in generated code).
struct alignas(16) FpuConsts { uint32_t pos[4], neg[4]; };
const FpuConsts g_fpuk = {{0x7F7FFFFFu, 0x7F7FFFFFu, 0x7F7FFFFFu, 0x7F7FFFFFu}, {0xFF7FFFFFu, 0xFF7FFFFFu, 0xFF7FFFFFu, 0xFF7FFFFFu}};

// VU0 macro arithmetic generated inline (exactly arith<> + fmac_flags in vu0.cpp: the
// same SSE operations in the same order under the same MXCSR). MGO_EE_VU0_INLINE=0 calls
// the C++ functions instead.
struct alignas(16) Vu0Consts {
    uint32_t exp[4], sign[4], fmaxb[4], abs[4];
    float fmin[4];
    uint32_t mask[16][4];     // dest field -> lane mask (x = lane 0 = dest bit 3)
    uint8_t rev8[256];        // lane bits (low nibble) | lane bits << 4 -> the same in MAC order (x = bit 3)
    uint8_t st8[256];         // (any lane in the low nibble) | (any in the high nibble) << 1
};
const Vu0Consts g_vu0k = [] {
    static const uint8_t REV4[16] = {0, 8, 4, 12, 2, 10, 6, 14, 1, 9, 5, 13, 3, 11, 7, 15};
    Vu0Consts c{};
    for (int k = 0; k < 4; k++) {
        c.exp[k] = 0x7F800000u; c.sign[k] = 0x80000000u; c.fmaxb[k] = 0x7F7FFFFFu; c.abs[k] = 0x7FFFFFFFu;
        c.fmin[k] = 1.17549435e-38f;
    }
    for (int d = 0; d < 16; d++)
        for (int k = 0; k < 4; k++) c.mask[d][k] = (d & (8 >> k)) ? 0xFFFFFFFFu : 0;
    for (int i = 0; i < 256; i++) {
        c.rev8[i] = (uint8_t)(REV4[i & 15] | REV4[i >> 4] << 4);
        c.st8[i] = (uint8_t)(((i & 15) ? 1 : 0) | ((i >> 4) ? 2 : 0));
    }
    return c;
}();

bool vu0_inline() {
    static const bool on = [] { const char* v = std::getenv("MGO_EE_VU0_INLINE"); return !(v && v[0] == '0'); }();
    return on;
}

// Uses RAX, RCX, RDX, R8-R11 and XMM0-XMM5 (all volatile in the Windows x64 ABI, as
// for the call it replaces). False: not a plain arithmetic word.
bool emit_vu0_arith(x64::Asm& as, uint32_t w) {
    using namespace x64;
    Cop2Shape sh;
    if (!vu0_inline() || !cop2_arith_shape(w, sh)) return false;
    const uint32_t dest = (w >> 21) & 15, ft = (w >> 16) & 31, fs = (w >> 11) & 31, fd = (w >> 6) & 31;
    const int32_t VF = (int32_t)offsetof(Vu0, vf), ACC = (int32_t)offsetof(Vu0, acc), Q = (int32_t)offsetof(Vu0, q),
                  I = (int32_t)offsetof(Vu0, i), STATUS = (int32_t)offsetof(Vu0, status), MAC = (int32_t)offsetof(Vu0, mac);
    const int32_t K_EXP = (int32_t)offsetof(Vu0Consts, exp), K_SIGN = (int32_t)offsetof(Vu0Consts, sign),
                  K_FMAXB = (int32_t)offsetof(Vu0Consts, fmaxb), K_ABS = (int32_t)offsetof(Vu0Consts, abs),
                  K_FMIN = (int32_t)offsetof(Vu0Consts, fmin), K_MASK = (int32_t)offsetof(Vu0Consts, mask) + (int32_t)dest * 16,
                  K_REV8 = (int32_t)offsetof(Vu0Consts, rev8), K_ST8 = (int32_t)offsetof(Vu0Consts, st8);
    as.movri64(R8, (uint64_t)g_vu0);
    as.movri64(R9, (uint64_t)&g_vu0k);
    as.movups(0, at(R8, VF + (int32_t)fs * 16));                        // a = fs
    switch (sh.src) {                                                   // b
        case 0: as.movups(1, at(R8, VF + (int32_t)ft * 16)); break;
        case 1: as.movss(1, at(R8, VF + (int32_t)ft * 16 + (int32_t)(w & 3) * 4)); as.shufps(1, 1, 0); break;
        case 2: as.movss(1, at(R8, Q)); as.shufps(1, 1, 0); break;
        default: as.movss(1, at(R8, I)); as.shufps(1, 1, 0); break;
    }
    switch (sh.fn) {
        case 0: as.ps(0x58, 0, 1); break;                               // a + b
        case 1: as.ps(0x5C, 0, 1); break;                               // a - b
        case 2: as.ps(0x59, 0, 1); as.movups(2, at(R8, ACC)); as.ps(0x58, 2, 0); as.movaps(0, 2); break;   // acc + a * b
        case 3: as.ps(0x59, 0, 1); as.movups(2, at(R8, ACC)); as.ps(0x5C, 2, 0); as.movaps(0, 2); break;   // acc - a * b
        case 4: as.ps(0x59, 0, 1); break;                               // a * b
        case 5: as.ps(0x5F, 0, 1); break;                               // maxps a, b
        default: as.ps(0x5D, 0, 1); break;                              // minps a, b
    }
    if (sh.fn <= 4) {   // fmac_flags: xmm0 = x
        as.ps(0x28, 5, at(R9, K_MASK));                                 // m
        as.movaps(1, 0); as.ps(0x54, 1, at(R9, K_SIGN));                // sign
        as.movaps(2, 0); as.ps(0x54, 2, at(R9, K_EXP));
        as.pi(0x76, 2, at(R9, K_EXP)); as.ps(0x54, 2, 5);               // over = exponent all ones, dest lanes
        as.movaps(3, 0); as.ps(0x54, 3, at(R9, K_ABS));
        as.ps(0x28, 4, at(R9, K_FMIN)); as.cmpps(3, 4, 1);              // |x| < FLT_MIN
        as.pi(0xEF, 4, 4); as.cmpps(4, 0, 4);                           // x != 0
        as.ps(0x54, 4, 3); as.ps(0x54, 4, 5);                           // under, dest lanes
        as.movmskps(RDX, 4);                                            // um
        as.movmskps(RCX, 2);                                            // om
        as.movaps(3, 1); as.ps(0x56, 3, at(R9, K_FMAXB)); as.ps(0x54, 3, 2);   // over ? sign | FLT_MAX bits
        as.ps(0x55, 2, 0); as.ps(0x56, 2, 3);                           // y = over ? .. : x
        as.ps(0x54, 1, 4); as.ps(0x55, 4, 2); as.ps(0x56, 4, 1);        // y = under ? sign : y
        as.movaps(0, 4);
        as.pi(0xEF, 3, 3); as.cmpps(3, 0, 0); as.ps(0x54, 3, 5);        // zero lanes (dest)
        as.movmskps(RAX, 3);                                            // zm
        as.movaps(1, 0); as.ps(0x54, 1, 5); as.ps(0x55, 3, 1);          // sign of non-zero dest lanes
        as.movmskps(R10, 3);                                            // sm
        as.shl(R10, 4); as.alu(0x09, RAX, R10);                         // zm | sm << 4
        as.shl(RCX, 4); as.alu(0x09, RDX, RCX);                         // um | om << 4
        as.movzx8(R10, at(R9, RAX, K_REV8));
        as.movzx8(R11, at(R9, RDX, K_REV8));
        as.shl(R11, 8); as.alu(0x09, R10, R11);
        as.mov(at(R8, MAC), R10);                                       // MAC
        as.movzx8(RAX, at(R9, RAX, K_ST8));
        as.movzx8(RDX, at(R9, RDX, K_ST8));
        as.shl(RDX, 2); as.alu(0x09, RAX, RDX);                         // Z S U O
        as.movrr(RCX, RAX); as.shl(RCX, 6); as.alu(0x09, RAX, RCX);     // and their sticky copies
        as.mov(RCX, at(R8, STATUS)); as.alui(4, RCX, ~0xFu); as.alu(0x09, RCX, RAX);
        as.mov(at(R8, STATUS), RCX);
    }
    if (sh.acc || fd != 0) {   // dest lanes of fd / ACC (vf0 is never written)
        const int32_t dst = sh.acc ? ACC : VF + (int32_t)fd * 16;
        if (dest == 15) {
            as.movups(at(R8, dst), 0);
        } else if (dest) {
            as.ps(0x28, 5, at(R9, K_MASK));
            as.movups(3, at(R8, dst));
            as.ps(0x54, 0, 5); as.ps(0x55, 5, 3); as.ps(0x56, 0, 5);
            as.movups(at(R8, dst), 0);
        }
    }
    return true;
}

// x86 for block b; nullptr when out of code space (the caller resets and retries)
// or without executable memory.
void* compile(Block& b) {
    using namespace x64;
    if (!g_code.tried) {
        g_code.tried = true;
        g_code.size = 256u << 20;   // reserved; committed 4 MB at a time as it fills
        g_code.base = (uint8_t*)VirtualAlloc(nullptr, g_code.size, MEM_RESERVE, PAGE_NOACCESS);
    }
    if (g_code.base && g_code.used + (64u << 10) > g_code.committed && g_code.committed < g_code.size) {
        size_t grow = std::min<size_t>(4u << 20, g_code.size - g_code.committed);
        if (VirtualAlloc(g_code.base + g_code.committed, grow, MEM_COMMIT, PAGE_EXECUTE_READWRITE)) g_code.committed += grow;
    }
    if (!g_code.base) return nullptr;
    Asm as{g_code.base + g_code.used, g_code.base + g_code.committed};
    uint8_t* start = as.p;
    const int32_t GPR = (int32_t)offsetof(Cpu, gpr), HI = (int32_t)offsetof(Cpu, hi), LO = (int32_t)offsetof(Cpu, lo);
    const int32_t PC = (int32_t)offsetof(Cpu, pc), BP = (int32_t)offsetof(Cpu, branch_pending), BT = (int32_t)offsetof(Cpu, branch_target);
    auto G = [&](int r) { return at(RBX, GPR + r * 16); };
    const int32_t FPRS = (int32_t)offsetof(Cpu, fpr), ACC = (int32_t)offsetof(Cpu, acc), FCR = (int32_t)offsetof(Cpu, fcr31);
    auto F = [&](int r) { return at(RBX, FPRS + r * 4); };
    auto ss = [&](uint8_t op, int x, Mem a) { as.m(0xF3, false, {0x0F, op}, x, a); };   // movss / addss / ... xmm, m32
    // xmm = an FPU operand as fpu_in gives it: movss, then signed min with +FLT_MAX's bits and
    // unsigned min with -FLT_MAX's (SSE4.1: both leave every ordinary float alone). fk loads
    // their address (r8) once per operation.
    const bool ieee = fpu_ieee();
    auto fk = [&] { if (!ieee) as.movri64(R8, (uint64_t)&g_fpuk); };
    auto lf = [&](int x, Mem a) {
        ss(0x10, x, a);
        if (ieee) return;
        as.m(0x66, false, {0x0F, 0x38, 0x39}, x, at(R8, 0));    // pminsd
        as.m(0x66, false, {0x0F, 0x38, 0x3B}, x, at(R8, 16));   // pminud
    };
    auto sr = [&](uint8_t op, int dx, int sx) { as.r(0xF3, false, {0x0F, op}, dx, sx); };   // addss / ... xmm, xmm
    auto ss_ucomi = [&](Mem a, Mem b2) { fk(); lf(0, a); lf(1, b2); as.r(0, false, {0x0F, 0x2E}, 0, 1); };   // ucomiss a, b
    auto set_pc_imm = [&](uint32_t v) { as.movi(at(RBX, PC), v); };

    // Prologue: 8 pushes + return address = 72 bytes; 40 (32 of shadow space) keep rsp aligned.
    // rbp = EE RAM for inline loads / stores.
    for (int r : {RBX, RSI, RDI, R12, R13, R14, R15, RBP}) as.push(r);
    as.alui64(5, RSP, 40);
    as.movri64(RBP, (uint64_t)g_ram);
    as.movrr64(RBX, RCX);
    as.movrr64(RSI, RDX);
    as.movrr64(RDI, R8);
    as.movrr64(R13, R9);
    as.mov64(R12, at(RDI, 0));
    as.alu64(0x31, R14, R14);
    as.alu64(0x31, R15, R15);
    // Entered past the first operation: jump through the entry table.
    b.entries.assign(b.ops.size(), 0);
    as.movri64(RAX, (uint64_t)&g_entry_k);
    as.mov(RAX, at(RAX, 0));
    as.alu(0x85, RAX, RAX);
    uint8_t* first = as.jcc(C_E);
    as.shift(4, RAX, 3, true);
    as.movri64(RCX, (uint64_t)b.entries.data());
    as.m(0, false, {0xFF}, 4, at(RCX, RAX, 0));   // jmp [rcx + rax]
    as.bind(first);

    struct Fix { uint8_t* at; int stub; uint32_t pc; };
    std::vector<Fix> budget_fix, exit_fix;   // stubs: budget (c.pc = pc), exit after op (c.pc = next pc)
    std::vector<uint8_t*> to_epilogue, likely_fix;
    std::vector<uint32_t> likely_pc;
    const uint32_t n = (uint32_t)b.ops.size();
    for (uint32_t k = 0; k < n; k++) {
        const Op& o = b.ops[k];
        const uint32_t pc = b.pc + k * 4;
        const bool slot = b.ends_in_branch && k == n - 1;
        b.entries[k] = (uint64_t)as.p;
        const int d = o.d, s = o.s, t = o.t;
        auto st_lo = [&](int reg) { as.mov64(G(d), reg); };
        bool helper = false;
        auto call_helper = [&] {
            HelperFn fn = helper_for(o.k);
            as.mov64(at(RDI, 0), R12);
            as.movrr64(RCX, RSI);
            as.movrr64(RDX, RBX);
            as.movri64(R8, (uint64_t)&b);
            as.movri(R9, k);
            as.call((const void*)fn);
            as.mov64(R12, at(RDI, 0));
            as.alu(0x85, RAX, RAX);
            if (o.k == OP_INTERP) to_epilogue.push_back(as.jcc(C_NE));   // (execute set pc)
            else exit_fix.push_back({as.jcc(C_NE), slot ? 1 : 0, pc});
        };
        // Loads / stores: plain RAM (address < 32 MB - 16, as the game addresses it) inline
        // through rbp; anything else (mirrors, scratchpad, hardware) through the helper.
        if (o.k >= OP_LB && o.k <= OP_SQC2) {
            const bool quad = o.k == OP_LQ || o.k == OP_SQ || o.k == OP_LQC2 || o.k == OP_SQC2;
            as.mov(RAX, G(s));
            if (o.imm) as.alui(0, RAX, o.imm);
            if (quad) as.alui(4, RAX, 0xFFFFFFF0u);
            as.alui(7, RAX, 0x01FFFFF0u);   // cmp eax, RAM - 16
            uint8_t* not_ram = as.jcc(7);    // ja
            const int32_t FPR = (int32_t)offsetof(Cpu, fpr);
            uint32_t size = 0;
            // The access itself (data through rcx / rdx / r8), at M / M8.
            auto access = [&](Mem M, Mem M8) {
            size = 0;
            switch (o.k) {
                case OP_LB: as.m(0, true, {0x0F, 0xBE}, RCX, M); st_lo(RCX); break;    // movsx rcx, byte
                case OP_LBU: as.m(0, false, {0x0F, 0xB6}, RCX, M); st_lo(RCX); break;  // movzx ecx, byte
                case OP_LH: as.m(0, true, {0x0F, 0xBF}, RCX, M); st_lo(RCX); break;
                case OP_LHU: as.m(0, false, {0x0F, 0xB7}, RCX, M); st_lo(RCX); break;
                case OP_LW: as.m(0, true, {0x63}, RCX, M); st_lo(RCX); break;          // movsxd rcx, dword
                case OP_LWU: as.mov(RCX, M); st_lo(RCX); break;
                case OP_LD: as.mov64(RCX, M); st_lo(RCX); break;
                case OP_LQ: as.mov64(RCX, M); as.mov64(RDX, M8); st_lo(RCX); as.mov64(at(RBX, GPR + d * 16 + 8), RDX); break;
                case OP_LWC1: as.mov(RCX, M); as.mov(at(RBX, FPR + d * 4), RCX); break;
                case OP_SB: as.mov(RCX, G(t)); as.m(0, false, {0x88}, RCX, M); size = 1; break;
                case OP_SH: as.mov(RCX, G(t)); as.m(0x66, false, {0x89}, RCX, M); size = 2; break;
                case OP_SW: as.mov(RCX, G(t)); as.mov(M, RCX); size = 4; break;
                case OP_SD: as.mov64(RCX, G(t)); as.mov64(M, RCX); size = 8; break;
                case OP_SQ: as.mov64(RCX, G(t)); as.mov64(M, RCX); as.mov64(RCX, at(RBX, GPR + t * 16 + 8)); as.mov64(M8, RCX); size = 16; break;
                case OP_SWC1: as.mov(RCX, at(RBX, FPR + t * 4)); as.mov(M, RCX); size = 4; break;
                case OP_LQC2:
                    as.movri64(R8, (uint64_t)(g_vf + d * 4));
                    as.mov64(RCX, M); as.mov64(RDX, M8);
                    as.mov64(at(R8, 0), RCX); as.mov64(at(R8, 8), RDX);
                    break;
                case OP_SQC2:
                    as.movri64(R8, (uint64_t)(g_vf + t * 4));
                    as.mov64(RCX, at(R8, 0)); as.mov64(M, RCX);
                    as.mov64(RCX, at(R8, 8)); as.mov64(M8, RCX);
                    size = 16;
                    break;
                default: break;
            }
            };
            access(at(RBP, RAX, 0), at(RBP, RAX, 8));
            as.alui64(0, R12, 1);   // steps++
            if (size && b.phys < 0x02000000u) {   // a store into this block's own code: stop after it
                as.movrr(RCX, RAX);
                as.alui(5, RCX, b.phys - (size - 1));
                as.alui(7, RCX, n * 4 + size - 1);
                exit_fix.push_back({as.jcc(C_B), slot ? 1 : 0, pc});
            }
            uint8_t* done = as.jmp();
            // Scratchpad (0x70000000 + offset < 0x3FF0) through r9 / r10; a block running from
            // the scratchpad leaves its stores to the helper (its own-code check).
            as.bind(not_ram);
            uint8_t* done2 = nullptr;
            uint8_t* slow = nullptr;
            const bool is_store = o.k >= OP_SB;
            if (!(is_store && b.phys >= 0x70000000u)) {
                as.movrr(R10, RAX);
                as.alui(5, R10, 0x70000000u);
                as.alui(7, R10, 0x3FF0u);
                slow = as.jcc(7);   // ja
                as.movri64(R9, (uint64_t)g_spr);
                access(at(R9, R10, 0), at(R9, R10, 8));
                as.alui64(0, R12, 1);   // steps++
                done2 = as.jmp();
            }
            if (slow) as.bind(slow);
            call_helper();
            as.bind(done);
            if (done2) as.bind(done2);
            continue;
        }
        switch (o.k) {
            case OP_SLL: as.mov(RAX, G(t)); as.shift(4, RAX, (int)o.imm, false); as.movsxd(RAX, RAX); st_lo(RAX); break;
            case OP_SRL: as.mov(RAX, G(t)); as.shift(5, RAX, (int)o.imm, false); as.movsxd(RAX, RAX); st_lo(RAX); break;
            case OP_SRA: as.mov(RAX, G(t)); as.shift(7, RAX, (int)o.imm, false); as.movsxd(RAX, RAX); st_lo(RAX); break;
            case OP_SLLV: as.mov(RCX, G(s)); as.mov(RAX, G(t)); as.shiftcl(4, RAX, false); as.movsxd(RAX, RAX); st_lo(RAX); break;
            case OP_SRLV: as.mov(RCX, G(s)); as.mov(RAX, G(t)); as.shiftcl(5, RAX, false); as.movsxd(RAX, RAX); st_lo(RAX); break;
            case OP_SRAV: as.mov(RCX, G(s)); as.mov(RAX, G(t)); as.shiftcl(7, RAX, false); as.movsxd(RAX, RAX); st_lo(RAX); break;
            case OP_DSLLV: as.mov(RCX, G(s)); as.mov64(RAX, G(t)); as.shiftcl(4, RAX, true); st_lo(RAX); break;
            case OP_DSRLV: as.mov(RCX, G(s)); as.mov64(RAX, G(t)); as.shiftcl(5, RAX, true); st_lo(RAX); break;
            case OP_DSRAV: as.mov(RCX, G(s)); as.mov64(RAX, G(t)); as.shiftcl(7, RAX, true); st_lo(RAX); break;
            case OP_MOVZ: case OP_MOVN: {
                as.mov64(RAX, G(t));
                as.alu64(0x85, RAX, RAX);
                uint8_t* skip = as.jcc(o.k == OP_MOVZ ? C_NE : C_E);
                as.mov64(RAX, G(s));
                st_lo(RAX);
                as.bind(skip);
                break;
            }
            case OP_MFHI: as.mov64(RAX, at(RBX, HI)); st_lo(RAX); break;
            case OP_MFLO: as.mov64(RAX, at(RBX, LO)); st_lo(RAX); break;
            case OP_MTHI: as.mov64(RAX, G(s)); as.mov64(at(RBX, HI), RAX); break;
            case OP_MTLO: as.mov64(RAX, G(s)); as.mov64(at(RBX, LO), RAX); break;
            case OP_ADDU: as.mov(RAX, G(s)); as.mov(RCX, G(t)); as.alu(0x01, RAX, RCX); as.movsxd(RAX, RAX); st_lo(RAX); break;
            case OP_SUBU: as.mov(RAX, G(s)); as.mov(RCX, G(t)); as.alu(0x29, RAX, RCX); as.movsxd(RAX, RAX); st_lo(RAX); break;
            case OP_AND: as.mov64(RAX, G(s)); as.mov64(RCX, G(t)); as.alu64(0x21, RAX, RCX); st_lo(RAX); break;
            case OP_OR: as.mov64(RAX, G(s)); as.mov64(RCX, G(t)); as.alu64(0x09, RAX, RCX); st_lo(RAX); break;
            case OP_XOR: as.mov64(RAX, G(s)); as.mov64(RCX, G(t)); as.alu64(0x31, RAX, RCX); st_lo(RAX); break;
            case OP_NOR: as.mov64(RAX, G(s)); as.mov64(RCX, G(t)); as.alu64(0x09, RAX, RCX); as.not64(RAX); st_lo(RAX); break;
            case OP_SLT: case OP_SLTU:
                as.mov64(RCX, G(s)); as.mov64(RDX, G(t)); as.alu64(0x39, RCX, RDX);
                as.setcc(o.k == OP_SLT ? C_L : C_B, RAX); as.movzx8r(RAX, RAX); st_lo(RAX);
                break;
            case OP_DADDU: as.mov64(RAX, G(s)); as.mov64(RCX, G(t)); as.alu64(0x01, RAX, RCX); st_lo(RAX); break;
            case OP_DSUBU: as.mov64(RAX, G(s)); as.mov64(RCX, G(t)); as.alu64(0x29, RAX, RCX); st_lo(RAX); break;
            case OP_DSLL: case OP_DSLL32: as.mov64(RAX, G(t)); if (o.imm) as.shift(4, RAX, (int)o.imm, true); st_lo(RAX); break;
            case OP_DSRL: case OP_DSRL32: as.mov64(RAX, G(t)); if (o.imm) as.shift(5, RAX, (int)o.imm, true); st_lo(RAX); break;
            case OP_DSRA: case OP_DSRA32: as.mov64(RAX, G(t)); if (o.imm) as.shift(7, RAX, (int)o.imm, true); st_lo(RAX); break;
            case OP_ADDIU: as.mov(RAX, G(s)); as.alui(0, RAX, o.imm); as.movsxd(RAX, RAX); st_lo(RAX); break;
            case OP_SLTI: case OP_SLTIU:
                as.mov64(RCX, G(s)); as.alui64(7, RCX, o.imm);
                as.setcc(o.k == OP_SLTI ? C_L : C_B, RAX); as.movzx8r(RAX, RAX); st_lo(RAX);
                break;
            case OP_ANDI: as.mov64(RAX, G(s)); as.alui64(4, RAX, o.imm); st_lo(RAX); break;
            case OP_ORI: as.mov64(RAX, G(s)); as.alui64(1, RAX, o.imm); st_lo(RAX); break;
            case OP_XORI: as.mov64(RAX, G(s)); as.alui64(6, RAX, o.imm); st_lo(RAX); break;
            case OP_LUI: as.movri64s(RAX, o.imm); st_lo(RAX); break;
            case OP_DADDIU: as.mov64(RAX, G(s)); as.alui64(0, RAX, o.imm); st_lo(RAX); break;
            case OP_NOP: break;
            case OP_MFC1: as.m(0, true, {0x63}, RAX, F(s)); st_lo(RAX); break;   // movsxd rax, dword fpr
            case OP_MTC1: as.mov(RAX, G(t)); as.mov(F(d), RAX); break;
            case OP_CVTSW: ss(0x2A, 0, F(s)); ss(0x11, 0, F(d)); break;          // cvtsi2ss xmm0, dword
            case OP_FPU: {
                // Scalar SSE in the order exec_cop1 computes (same MXCSR: identical results).
                switch (o.imm) {
                    case 0x00: case 0x01: case 0x02: case 0x28: case 0x29: {
                        const uint8_t op = o.imm == 0 ? 0x58 : o.imm == 1 ? 0x5C : o.imm == 2 ? 0x59 : o.imm == 0x28 ? 0x5F : 0x5D;
                        fk(); lf(0, F(s)); lf(1, F(t)); sr(op, 0, 1); ss(0x11, 0, F(d));
                        break;
                    }
                    case 0x05: as.mov(RAX, F(s)); as.alui(4, RAX, 0x7FFFFFFFu); as.mov(F(d), RAX); break;
                    case 0x06: as.mov(RAX, F(s)); as.mov(F(d), RAX); break;
                    case 0x07: as.mov(RAX, F(s)); as.alui(6, RAX, 0x80000000u); as.mov(F(d), RAX); break;
                    case 0x18: case 0x19: case 0x1A: {
                        const uint8_t op = o.imm == 0x18 ? 0x58 : o.imm == 0x19 ? 0x5C : 0x59;
                        fk(); lf(0, F(s)); lf(1, F(t)); sr(op, 0, 1); ss(0x11, 0, at(RBX, ACC));
                        break;
                    }
                    case 0x1C: case 0x1D: case 0x1E: case 0x1F: {   // acc +/- a * b
                        fk(); lf(1, F(s)); lf(0, F(t)); sr(0x59, 1, 0);
                        ss(0x10, 0, at(RBX, ACC));
                        as.r(0xF3, false, {0x0F, (uint8_t)((o.imm & 1) ? 0x5C : 0x58)}, 0, 1);
                        ss(0x11, 0, o.imm >= 0x1E ? at(RBX, ACC) : F(d));
                        break;
                    }
                    case 0x30: as.mov(RAX, at(RBX, FCR)); as.alui(4, RAX, ~0x00800000u); as.mov(at(RBX, FCR), RAX); break;
                    case 0x32: case 0x34: case 0x36: {
                        // C.EQ: a == b (ZF and not PF); C.LT: b above a; C.LE: b above or equal a (unordered: false).
                        if (o.imm == 0x32) {
                            ss_ucomi(F(s), F(t));
                            as.setcc(C_E, RAX); as.setcc(0xB, RCX); as.alu(0x21, RAX, RCX);   // and al, cl (np)
                        } else {
                            ss_ucomi(F(t), F(s));
                            as.setcc(o.imm == 0x34 ? 0x7 : 0x3, RAX);   // seta / setae
                        }
                        as.movzx8r(RAX, RAX);
                        as.shift(4, RAX, 23, false);
                        as.mov(RDX, at(RBX, FCR)); as.alui(4, RDX, ~0x00800000u); as.alu(0x09, RDX, RAX);
                        as.mov(at(RBX, FCR), RDX);
                        break;
                    }
                }
                break;
            }
            case OP_BEQ: case OP_BNE: case OP_BLEZ: case OP_BGTZ: case OP_BLTZ: case OP_BGEZ: case OP_J: case OP_JR: case OP_JALR: case OP_BC1: {
                // r14 = taken, r15 = target; links written after the sources are read.
                switch (o.k) {
                    case OP_BEQ: case OP_BNE:
                        as.mov64(RCX, G(s)); as.mov64(RDX, G(t)); as.alu64(0x39, RCX, RDX);
                        as.setcc(o.k == OP_BEQ ? C_E : C_NE, RAX); as.movzx8r(R14, RAX);
                        as.movri(R15, o.imm);
                        break;
                    case OP_BLEZ: case OP_BGTZ: case OP_BLTZ: case OP_BGEZ: {
                        as.mov64(RCX, G(s)); as.alui64(7, RCX, 0);
                        int cc = o.k == OP_BLEZ ? C_LE : o.k == OP_BGTZ ? C_G : o.k == OP_BLTZ ? C_L : C_GE;
                        as.setcc(cc, RAX); as.movzx8r(R14, RAX);
                        as.movri(R15, o.imm);
                        break;
                    }
                    case OP_J: as.movri(R14, 1); as.movri(R15, o.imm); break;
                    case OP_JR: as.movri(R14, 1); as.mov(R15, G(s)); break;
                    case OP_JALR: as.movri(R14, 1); as.mov(R15, G(s)); as.movri(RAX, pc + 8); st_lo(RAX); break;
                    case OP_BC1:
                        as.mov(RAX, at(RBX, FCR)); as.shift(5, RAX, 23, false); as.alui(4, RAX, 1);
                        if (!(o.t & 1)) as.alui(6, RAX, 1);
                        as.movrr(R14, RAX);
                        as.movri(R15, o.imm);
                        break;
                    default: break;
                }
                if (o.f & F_LINK) { as.movri(RAX, pc + 8); as.mov64(G(31), RAX); }
                as.alui64(0, R12, 1);   // steps++
                if (o.f & F_LIKELY) {   // not taken: the delay slot is annulled
                    as.alu64(0x85, R14, R14);
                    likely_fix.push_back(as.jcc(C_E));
                    likely_pc.push_back(pc + 8);
                }
                continue;
            }
            case OP_COP2: {   // QMFC2 / QMTC2 as plain moves; macro arithmetic called directly
                const uint32_t w = b.words[k];
                const uint32_t rs2 = (w >> 21) & 31, rt2 = (w >> 16) & 31, rd2 = (w >> 11) & 31;
                if (!(w & (1u << 25)) && rs2 == 0x01) {          // QMFC2 rt, vf[rd]
                    if (rt2) {
                        as.movri64(R8, (uint64_t)(g_vf + rd2 * 4));
                        as.mov64(RCX, at(R8, 0)); as.mov64(G(rt2), RCX);
                        as.mov64(RCX, at(R8, 8)); as.mov64(at(RBX, GPR + rt2 * 16 + 8), RCX);
                    }
                } else if (!(w & (1u << 25)) && rs2 == 0x05) {   // QMTC2 rt, vf[rd]
                    if (rd2) {
                        as.movri64(R8, (uint64_t)(g_vf + rd2 * 4));
                        as.mov64(RCX, G(rt2)); as.mov64(at(R8, 0), RCX);
                        as.mov64(RCX, at(RBX, GPR + rt2 * 16 + 8)); as.mov64(at(R8, 8), RCX);
                    }
                } else if (emit_vu0_arith(as, w)) {
                } else if (Cop2Arith fn = cop2_arith_fn(w)) {   // (callee-saved registers hold the block's state)
                    as.movri64(RCX, (uint64_t)g_vu0);
                    as.movri(RDX, w);
                    as.call((const void*)fn);
                } else {
                    helper = true;
                }
                break;
            }
            default: helper = true; break;
        }
        if (helper) {
            call_helper();
        } else {
            as.alui64(0, R12, 1);   // steps++
        }
    }
    // End of the block: pc after the last operation (the branch target after a taken branch's slot).
    const bool link = use_link() && g_watch.on && g_epoch_addr && b.phys < RAM_SIZE;
    struct Slot { uint8_t* lea; uint8_t* jmp; };
    std::vector<Slot> slots;
    auto exit_to = [&](uint32_t next) {   // pc = next; lea r11, [rip + slot]; jmp [rip + slot]
        set_pc_imm(next);
        as.b(0x4C); as.b(0x8D); as.b(0x1D); uint8_t* l = as.p; as.d(0);
        as.b(0xFF); as.b(0x25); uint8_t* j = as.p; as.d(0);
        slots.push_back({l, j});
    };
    const Op* br = b.ends_in_branch && n >= 2 ? &b.ops[n - 2] : nullptr;
    const bool direct = br && (br->k == OP_BEQ || br->k == OP_BNE || br->k == OP_BLEZ || br->k == OP_BGTZ || br->k == OP_BLTZ ||
                               br->k == OP_BGEZ || br->k == OP_J || br->k == OP_BC1);
    if (link && (!b.ends_in_branch || direct)) {
        if (b.ends_in_branch) {
            as.alu64(0x85, R14, R14);
            uint8_t* taken = as.jcc(C_NE);
            exit_to(b.pc + n * 4);
            as.bind(taken);
            exit_to(br->imm);
        } else {
            exit_to(b.pc + n * 4);
        }
    } else if (b.ends_in_branch) {
        as.movri(RAX, b.pc + n * 4);
        as.alu64(0x85, R14, R14);
        as.cmov(C_NE, RAX, R15);
        as.mov(at(RBX, PC), RAX);
        to_epilogue.push_back(as.jmp());
    } else {
        set_pc_imm(b.pc + n * 4);
        to_epilogue.push_back(as.jmp());
    }
    // Stubs.
    for (const Fix& f : budget_fix) {
        as.bind(f.at);
        set_pc_imm(f.pc);
        if (f.stub) {   // budget ended between a branch and its slot: leave it pending if taken
            as.alu64(0x85, R14, R14);
            uint8_t* nt = as.jcc(C_E);
            as.mov8i(at(RBX, BP), 1);
            as.mov(at(RBX, BT), R15);
            as.bind(nt);
        }
        to_epilogue.push_back(as.jmp());
    }
    for (const Fix& f : exit_fix) {
        as.bind(f.at);
        if (f.stub) {
            as.movri(RAX, f.pc + 4);
            as.alu64(0x85, R14, R14);
            as.cmov(C_NE, RAX, R15);
            as.mov(at(RBX, PC), RAX);
        } else {
            set_pc_imm(f.pc + 4);
        }
        to_epilogue.push_back(as.jmp());
    }
    for (size_t i = 0; i < likely_fix.size(); i++) {
        as.bind(likely_fix[i]);
        set_pc_imm(likely_pc[i]);
        to_epilogue.push_back(as.jmp());
    }
    // Epilogue.
    for (uint8_t* j : to_epilogue) as.bind(j);
    uint8_t* const epilogue = as.p;
    as.mov64(at(RDI, 0), R12);
    as.alui64(0, RSP, 40);
    for (int r : {RBP, R15, R14, R13, R12, RDI, RSI, RBX}) as.pop(r);
    as.ret();
    auto jmp_back = [&](uint8_t* to) { as.b(0xE9); as.d((uint32_t)(to - (as.p + 4))); };
    void* chain = nullptr;
    const uint32_t id = ++g_chain_ids ? g_chain_ids : ++g_chain_ids;   // (never 0)
    if (link) {
        // Unlinked exit (r11 = the slot it went through): ee_run may link it.
        uint8_t* const unlinked = as.p;
        as.movri64(RCX, (uint64_t)&g_link_slot);
        as.mov64(at(RCX, 0), R11);
        jmp_back(epilogue);
        // Chain entry: entered from another block's slot, with its frame (rbx, rsi, rdi,
        // r12 = steps, r13 = target, rbp) and pc = this block's; r11 = that slot.
        chain = as.p;
        std::vector<uint8_t*> fail;
        const uint32_t page = b.phys >> 12;
        as.movri64(RAX, (uint64_t)&g_ep); as.mov64(RAX, at(RAX, 0));
        as.movri64(RCX, (uint64_t)g_epoch_addr); as.cmp64(RAX, at(RCX, 0));
        fail.push_back(as.jcc(C_NE));                                    // interrupt epoch moved
        as.movri64(RCX, (uint64_t)g_halted_addr); as.cmp8i(at(RCX, 0), 0);
        fail.push_back(as.jcc(C_NE));                                    // halted
        as.movri64(RCX, (uint64_t)&g_watch.state[page]); as.cmp8i(at(RCX, 0), 1);
        fail.push_back(as.jcc(C_NE));                                    // page not protected
        as.movri64(RCX, (uint64_t)&g_watch.ver[page]); as.mov(RAX, at(RCX, 0));
        as.movri64(RCX, (uint64_t)&b.seen); as.m(0, false, {0x3B}, RAX, at(RCX, 0));
        fail.push_back(as.jcc(C_NE));                                    // page written since the block was checked
        as.movri64(RCX, (uint64_t)&b.chain_id); as.m(0, false, {0x81}, 7, at(RCX, 0)); as.d(id);
        fail.push_back(as.jcc(C_NE));                                    // block rebuilt / recompiled since
        as.lea64(RAX, at(R12, (int32_t)n)); as.alu64(0x39, RAX, R13);
        fail.push_back(as.jcc(7));                                       // ja: steps + n > target (budget)
        as.alu64(0x31, R14, R14);
        as.alu64(0x31, R15, R15);
        jmp_back((uint8_t*)b.entries[0]);
        for (uint8_t* f : fail) as.bind(f);
        jmp_back(unlinked);
        while ((uintptr_t)as.p & 7) as.b(0xCC);
        for (const Slot& sl : slots) {
            uint8_t* at8 = as.p;
            as.q((uint64_t)unlinked);
            if (as.full) break;
            const int32_t dl = (int32_t)(at8 - (sl.lea + 4)), dj = (int32_t)(at8 - (sl.jmp + 4));
            std::memcpy(sl.lea, &dl, 4);
            std::memcpy(sl.jmp, &dj, 4);
        }
    }
    if (as.full) return nullptr;
    g_code.used = (size_t)(as.p - g_code.base + 15) & ~(size_t)15;
    b.chain = chain;
    b.chain_id = id;
    return start;
}
}  // namespace

#ifdef MGO_RECOMP
// ---------------------------------------------------------------------------
// Static recompiler (recomp.h, tools/ee_recomp.py): the runtime side.
uint64_t rc_target = 0, rc_ep = 0;
static uint64_t rc_slow = 0;   // hardware accesses from recompiled code (check mode: the original touched hardware)
namespace {
struct RcState {
    bool init = false, on = false;
    std::vector<std::vector<uint32_t>> index;   // per module: word -> block start's function + 1 (0: none)
    uint32_t active = ~0u;                       // the overlay module last found in RAM
    uint32_t nfns = 0;
    uint64_t entered = 0, steps = 0, calls = 0, refused = 0, changed = 0, disabled = 0;
    // MGO_RECOMP_LOG=file: where the recompiled code falls short, written at the end of the run.
    std::string log;
    std::unordered_map<uint32_t, uint64_t> refused_at;   // call target -> refusals
    std::unordered_map<uint32_t, uint64_t> stopped_at;   // pc a function stopped at -> times
    std::unordered_map<uint32_t, uint64_t> outside;      // dispatcher pc -> instructions run by the JIT / interpreter
};
RcState g_rc;

void rc_init() {
    g_rc.init = true;
    const char* v = std::getenv("MGO_RECOMP");
    g_rc.on = !(v && v[0] == '0');
    if (!g_rc.on) return;
    if (const char* l = std::getenv("MGO_RECOMP_LOG")) g_rc.log = l;
    g_rc.index.resize(rc_nmodules);
    for (uint32_t mi = 0; mi < rc_nmodules; mi++) {
        const RcModule& m = rc_modules[mi];
        g_rc.index[mi].assign(m.words, 0);
        for (uint32_t i = 0; i < m.nentries; i++) {
            uint32_t w = (m.entries[i].pc - m.base) >> 2;
            if (w < m.words) g_rc.index[mi][w] = m.entries[i].fn + 1;
        }
        g_rc.nfns += m.nfns;
        if (decomp::check_calls() && !m.overlay)   // (decompiled functions: the executable's, for now)
            for (uint32_t i = 0; i < m.nfns; i++) m.fns[i].decomp = decomp::find_mut(m.fns[i].entry);
    }
}

// A function with a decompiled version, entered at its entry (MGO_DECOMP_CHECK): some calls
// run both and compare (decomp.cpp); the game always goes on with the original's results.
// Not when the original touched hardware or raised an interrupt: that call is inconclusive
// (and ours isn't run, so nothing happens twice). When it only stopped short (the budget: the
// next device event), it runs again from the start without one for the comparison, and the
// game goes on from where it stopped.
int rc_checked(Emu& e, RcFn& f) {
    decomp::Decomp& d = *f.decomp;
    if (!decomp::check_begin(e, d)) return f.fn(e, f.entry);
    // (Hardware accesses: the recompiled code's, and those of instructions it leaves to the
    // interpreter.)
    const uint64_t slow0 = rc_slow, hw0 = e.mem.hw_reads + e.mem.hw_writes;
    const int st = f.fn(e, f.entry);
    const bool clean = rc_slow == slow0 && e.mem.hw_reads + e.mem.hw_writes == hw0 && !e.halted && e.dev->irq_epoch == rc_ep;
    if (st == RC_RET || !clean) {
        decomp::check_end(e, d, st == RC_RET && clean);
        return st;
    }
    if (decomp::at_syscall(e)) {   // (followed to its return as the game goes on)
        decomp::check_defer(e, d);
        return st;
    }
    struct Run {
        RcFn* f;
    } run{&f};
    decomp::check_retry(e, d, [](Emu& e, void* p) {
        const Run& r = *(const Run*)p;
        const uint64_t target0 = rc_target, slow0 = rc_slow, hw0 = e.mem.hw_reads + e.mem.hw_writes;
        rc_target = e.steps + 50000000;   // (a loop that waits for something else: inconclusive)
        const int st = r.f->fn(e, r.f->entry);
        rc_target = target0;
        return st == RC_RET && rc_slow == slow0 && e.mem.hw_reads + e.mem.hw_writes == hw0 && !e.halted &&
               e.dev->irq_epoch == rc_ep;
    }, &run);
    return st;
}

inline RcFn* rc_look(uint32_t mi, uint32_t pc) {
    const RcModule& m = rc_modules[mi];
    uint32_t w = (pc - m.base) >> 2;
    if (w >= m.words) return nullptr;
    uint32_t k = g_rc.index[mi][w];
    return k ? &m.fns[k - 1] : nullptr;
}

// An overlay module whose header words are in RAM (its stage is the one loaded).
inline bool rc_loaded(Emu& e, const RcModule& m) {
    return same_words(m.header, e.mem.ram.data() + ee_phys(m.base), 6);
}

// The function with a block starting at pc (nullptr: none): in the executable, or in the
// overlay module of the stage that is loaded.
RcFn* rc_find(Emu& e, uint32_t pc) {
    if (pc & 3) return nullptr;
    for (uint32_t mi = 0; mi < rc_nmodules; mi++)
        if (!rc_modules[mi].overlay)
            if (RcFn* f = rc_look(mi, pc)) return f;
    const uint32_t a = g_rc.active;
    if (a != ~0u && pc - rc_modules[a].base < rc_modules[a].words * 4u && rc_loaded(e, rc_modules[a])) return rc_look(a, pc);
    for (uint32_t mi = 0; mi < rc_nmodules; mi++) {
        const RcModule& m = rc_modules[mi];
        if (m.overlay && mi != a && pc - m.base < m.words * 4u && rc_loaded(e, m)) {
            g_rc.active = mi;
            return rc_look(mi, pc);
        }
    }
    return nullptr;
}
}  // namespace

bool rc_hooked(Emu& e, uint32_t pc) { return e.hle && e.hle->hooked(pc); }

// f's code in RAM is still the code it was made from. Checked by hashing its words in RAM,
// then kept by the code-watch versions of its pages (as blocks are: a write to
// a page bumps its version). A function with an HLE hook inside is never used.
bool rc_usable(Emu& e, RcFn& f) {
    if (f.state == 2) return false;
    if (f.state == 0) {
        f.state = 1;
        for (uint32_t i = 0; i < f.nspans && f.state == 1; i++)
            for (uint32_t k = 0; k < f.spans[2 * i + 1]; k++)
                if (rc_hooked(e, f.spans[2 * i] + k * 4)) { f.state = 2; g_rc.disabled++; break; }
        if (f.state == 2) return false;
    }
    bool known = g_watch.on;
    for (uint32_t i = 0; i < f.npages && known; i++) {
        const uint32_t p = f.pages[i];
        known = g_watch.state[p] == 1 && f.seen[i] == g_watch.ver[p];
    }
    if (known) return true;
    const uint8_t* ram = e.mem.ram.data();
    uint64_t h = 0xCBF29CE484222325ull;   // (FNV-1a a word at a time, as code_hash in tools/ee_recomp.py)
    for (uint32_t i = 0; i < f.nspans; i++) {
        const uint8_t* q = ram + ee_phys(f.spans[2 * i]);
        for (uint32_t k = 0; k < f.spans[2 * i + 1]; k++) {
            uint32_t w;
            std::memcpy(&w, q + k * 4, 4);
            h = (h ^ w) * 0x100000001B3ull;
        }
    }
    if (h != f.hash) { g_rc.changed++; return false; }
    if (g_watch.on)
        for (uint32_t i = 0; i < f.npages; i++) {
            const uint32_t p = f.pages[i];
            if (g_watch.state[p] == 2) continue;
            if (g_watch.state[p] == 0) {
                DWORD old;
                if (!VirtualProtect(g_watch.base + ((size_t)p << 12), 4096, PAGE_READONLY, &old)) continue;
                g_watch.state[p] = 1;
                g_watch.protects++;
            }
            f.seen[i] = g_watch.ver[p];
        }
    return true;
}

// A call from recompiled code to target, expecting the callee to return to ret (0: a tail
// call or jump, whose return is the caller's business). Nonzero: stop (cpu.pc is set).
int rc_call(Emu& e, uint32_t target, uint32_t ret) {
    Cpu& c = e.cpu;
    RcFn* f = rc_find(e, target);
    if (!f || rc_hooked(e, target) || !rc_usable(e, *f)) {
        c.pc = target;
        g_rc.refused++;
        if (!g_rc.log.empty()) g_rc.refused_at[target]++;
        return RC_BAIL;
    }
    g_rc.calls++;
    int st = f->decomp && target == f->entry ? rc_checked(e, *f) : f->fn(e, target);
    if (!ret) return st;
    return st == RC_RET && c.pc == ret ? 0 : RC_BAIL;
}

int rc_tail(Emu& e, uint32_t target) {
    Cpu& c = e.cpu;
    RcFn* f = rc_find(e, target);
    if (!f || rc_hooked(e, target) || !rc_usable(e, *f)) {
        c.pc = target;
        g_rc.refused++;
        if (!g_rc.log.empty()) g_rc.refused_at[target]++;
        return RC_BAIL;
    }
    g_rc.calls++;
    if (f->decomp && target == f->entry) return rc_checked(e, *f);
#if defined(__clang__)
    [[clang::musttail]]
#endif
    return f->fn(e, target);
}

// Loads and stores that aren't plain RAM or the scratchpad (recomp.h).
static inline uint8_t* rc_ptr(Memory& m, uint32_t a) {
    if (a - SPR_BASE < SPR_SIZE) return &m.spr[a - SPR_BASE];
    uint32_t p = ee_phys(a);
    if (p < 0x10000000u) return &m.ram[p & (RAM_SIZE - 1)];
    return nullptr;
}
#define RC_RW(bits, T)                                                        \
    T rc_r##bits##_x(Emu& e, uint32_t a, uint32_t d, bool& stop) {            \
        T v;                                                                  \
        if (uint8_t* p = rc_ptr(e.mem, a)) { std::memcpy(&v, p, sizeof v); return v; } \
        e.steps -= d;                                                         \
        rc_slow++;                                                            \
        v = e.mem.read##bits(a);                                              \
        e.steps += d;                                                         \
        if (e.dev->irq_epoch != rc_ep) stop = true;                           \
        return v;                                                             \
    }                                                                         \
    void rc_w##bits##_x(Emu& e, uint32_t a, T v, uint32_t d, bool& stop) {    \
        if (uint8_t* p = rc_ptr(e.mem, a)) { std::memcpy(p, &v, sizeof v); return; } \
        e.steps -= d;                                                         \
        rc_slow++;                                                            \
        e.mem.write##bits(a, v);                                              \
        e.steps += d;                                                         \
        if (e.dev->irq_epoch != rc_ep) stop = true;                           \
    }
RC_RW(8, uint8_t)
RC_RW(16, uint16_t)
RC_RW(32, uint32_t)
RC_RW(64, uint64_t)
#undef RC_RW

// One instruction through the interpreter (the recompiled code keeps no branch pending).
// Nonzero: stop there (the interpreter goes on from cpu.pc).
int rc_interp(Emu& e, uint32_t pc, uint32_t w) {
    Cpu& c = e.cpu;
    execute(e, c, e.mem, pc, w);
    return e.halted || e.dev->irq_epoch != rc_ep || c.pc != pc + 4 || c.branch_pending;
}

void rc_report() {
    decomp_report();
    if (!g_rc.on || !g_rc.entered) return;
    std::printf("  recompiled code: %u functions, %llu entries from the interpreter, %llu calls, %llu instructions (%llu refused calls, %llu changed code, %llu with hooks)\n",
                g_rc.nfns, (unsigned long long)g_rc.entered, (unsigned long long)g_rc.calls, (unsigned long long)g_rc.steps,
                (unsigned long long)g_rc.refused, (unsigned long long)g_rc.changed, (unsigned long long)g_rc.disabled);
    if (g_rc.log.empty()) return;
    FILE* f = std::fopen(g_rc.log.c_str(), "w");
    if (!f) return;
    // Each line: kind, pc, count, then the module and function with a block starting at pc
    // ("-": none). Kinds: refused (a call target), stopped (where a function stopped and
    // handed back), outside (instructions run from that dispatcher pc without recompiled code).
    auto dump = [&](const char* kind, const std::unordered_map<uint32_t, uint64_t>& m) {
        std::vector<std::pair<uint32_t, uint64_t>> v(m.begin(), m.end());
        std::sort(v.begin(), v.end(), [](const auto& x, const auto& y) { return x.second > y.second; });
        for (const auto& [pc, n] : v) {
            const RcFn* fn = nullptr;
            for (uint32_t mi = 0; mi < rc_nmodules && !fn; mi++)
                if (!rc_modules[mi].overlay || mi == g_rc.active) fn = rc_look(mi, pc);
            if (fn) std::fprintf(f, "%s %08X %llu %s %08X\n", kind, pc, (unsigned long long)n, rc_modules[fn->module].name, fn->entry);
            else std::fprintf(f, "%s %08X %llu - -\n", kind, pc, (unsigned long long)n);
        }
    };
    dump("refused", g_rc.refused_at);
    dump("stopped", g_rc.stopped_at);
    dump("outside", g_rc.outside);
    std::fclose(f);
    std::printf("  recompiled code: fallbacks written to %s\n", g_rc.log.c_str());
}

#endif

// A call from C++ in a decompiled function's check (ee_call without devices): it runs as the
// recompiled original did, which takes no interrupt before it returns (one pending behind a
// `di` waits until then), so none is delivered inside it either.
static bool g_call_quiet = false;

void ee_step(Emu& e) {
    Cpu& c = e.cpu;
    Memory& m = e.mem;
    if (e.dev && !g_call_quiet) e.dev->sync();   // (a check's call: the devices stay where the game is)
    // (Only while the thread still runs: after the trap, with no other thread ready,
    // its context stays loaded and must idle below instead of trapping again forever.)
    // (Kernel entry/exit paths may change what is deliverable: they bump the epoch.)
    auto bump = [&] { if (e.dev) e.dev->irq_epoch++; };
    if (c.pc == THREAD_EXIT_MAGIC && e.kernel->current_runnable()) { e.kernel->thread_exit_trap(); bump(); return; }
    if (c.pc == SYSCALL_RETURN_MAGIC) { e.kernel->user_syscall_return(); bump(); return; }
    if (c.pc == IRQ_RETURN_MAGIC) { e.kernel->irq_return(); bump(); return; }
    if ((c.pc & ~0x3Fu) == CALL_RETURN_MAGIC) return;   // (a call from C++ returned: ee_call takes over)
    // Deliver a pending IOP packet (SIF0 DMA interrupt) between instructions,
    // unless a handler or a user syscall is already running.
    Kernel& k = *e.kernel;
    const bool kernel_idle = !k.in_irq() && k.syscall_frames.empty();
    if (kernel_idle && !g_call_quiet && (e.dev && e.iop && e.dev->irq_epoch == k.irq_seen && e.iop->to_ee.empty() ? k.irq_cache : k.irq_pending_cached())) {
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
void ee_run(Emu& e, uint64_t budget, bool to_tick) {
    Cpu& c = e.cpu;
    Memory& m = e.mem;
    uint64_t target = e.steps + budget;
    const uint64_t ep_entry = e.dev ? e.dev->irq_epoch : 0;
    // to_tick: the budget spans several device ticks, valid only while nothing changes
    // what the next device event is. After anything that bumped the epoch (a register
    // access, syscall, HLE call, kernel entry), stop at the end of the current tick.
    auto shrink = [&] {
        if (to_tick && e.dev && e.dev->irq_epoch != ep_entry) target = std::min(target, (e.steps + 15) & ~15ull);
    };
    const bool blocks = use_blocks();
    const bool jit = blocks && use_jit();
    g_ram = m.ram.data();
    code_watch_init(m);
    g_spr = m.spr;
    g_vf = &e.vu0.vf[0][0];
    g_vu0 = &e.vu0;
    g_epoch_addr = e.dev ? &e.dev->irq_epoch : nullptr;
    g_halted_addr = &e.halted;
    while (!e.halted && e.steps < target) {
        const uint64_t s0 = e.steps;
        const uint64_t ep = e.dev ? e.dev->irq_epoch : 0;
        ee_step(e);
        if (decomp::g_deferred) decomp::deferred_step(e);   // (a check follows a function through its syscalls)
        if (e.steps == s0 || e.halted) return;   // interrupt delivered, idle skip, ...: one call each, as before
        shrink();
        if (e.steps >= target) return;
        if (decomp::g_deferred || !e.dev || !e.iop || e.dev->irq_epoch != ep || !e.iop->to_ee.empty()) continue;
        uint32_t page = 0xFFFFFFFFu;
        const uint8_t* base = nullptr;
        void** link = nullptr;         // the slot the last compiled block left through (unlinked)
        uint64_t link_gen = 0;
        while (e.steps < target) {
            const uint32_t pc = c.pc;
            if (pc & 3) break;
            if (e.hle && !c.branch_pending && e.hle->hooked(pc)) break;
            if ((pc & ~0xFFFu) != page) {
                base = m.ptr(pc & ~0xFFFu);
                if (!base) break;   // (magic return addresses, bad fetches: ee_step)
                page = pc & ~0xFFFu;
            }
            bool rc_here = false;   // (a recompiled function starts a block here: never link a block to it)
#ifdef MGO_RECOMP
            if (!g_rc.init) rc_init();
            if (g_rc.on && !c.branch_pending && !e.trace) {
                rc_here = !g_rc.log.empty();   // (logging: no block links, so every block start is counted)
                if (RcFn* f = rc_find(e, pc)) {
                    rc_here = true;
                    if (rc_usable(e, *f)) {
                        rc_target = target;
                        rc_ep = ep;
                        const uint64_t s0 = e.steps;
                        const int st = f->decomp && pc == f->entry ? rc_checked(e, *f) : f->fn(e, pc);
                        if (e.steps != s0) {   // (no progress: the budget ends inside its first block)
                            g_rc.entered++;
                            g_rc.steps += e.steps - s0;
                            if (st == RC_BAIL && !g_rc.log.empty()) g_rc.stopped_at[c.pc]++;
                            link = nullptr;
                            if (e.halted || e.dev->irq_epoch != ep) break;
                            continue;
                        }
                        c.pc = pc;
                    }
                }
            }
            const uint64_t s_out = e.steps;
#endif
            if (blocks && !c.branch_pending && !e.trace) {
                uint32_t k0 = 0;
                if (Block* b = block_at(e, m, pc, k0)) {
                    if (jit && (b->fn || ++b->hits >= 8)) {   // (one-off entry points stay interpreted)
                        if (!b->fn || b->gen != g_code.generation) {
                            b->fn = compile(*b);
                            g_blocks.compiled++;
                            if (!b->fn && g_code.base) {   // code buffer full: drop all compiled code
                                g_code.used = 0;
                                g_code.generation++;
                                g_blocks.resets++;
                                b->fn = compile(*b);
                            }
                            b->gen = g_code.generation;
                        }
                    }
                    g_blocks.runs++;
                    g_blocks.run_ops += b->ops.size() - k0;
                    if (jit && b->fn && target - e.steps >= b->ops.size() - k0) {   // (else the block runner stops at the budget)
                        if (link && k0 == 0 && b->chain && link_gen == g_code.generation && !rc_here) {   // the previous block goes straight here next time
                            *link = b->chain;
                            g_blocks.links++;
                        }
                        g_ep = ep;
                        g_entry_k = k0;
                        g_link_slot = nullptr;
                        ((BlockFn)b->fn)(&c, &e, &e.steps, target);
                        link = g_link_slot;
                        link_gen = g_code.generation;
                    } else {
                        link = nullptr;
                        run_block(e, c, m, *b, k0, target, ep);
                    }
#ifdef MGO_RECOMP
                    if (!g_rc.log.empty()) g_rc.outside[pc] += e.steps - s_out;
#endif
                    if (e.halted || e.dev->irq_epoch != ep) break;
                    continue;
                }
            }
            link = nullptr;
            uint32_t iw;
            std::memcpy(&iw, base + (pc & 0xFFF), 4);
            execute(e, c, m, pc, iw);
#ifdef MGO_RECOMP
            if (!g_rc.log.empty()) g_rc.outside[pc] += e.steps - s_out;
#endif
            if (e.halted || e.dev->irq_epoch != ep) break;
        }
    }
}

void ee_jit_dump(const std::string& prefix) {
    if (!g_code.base) return;
    if (FILE* f = std::fopen((prefix + ".eemap").c_str(), "w")) {
        // (current generation only; a block's code runs up to the next block's)
        std::fprintf(f, "# arena 0x%llx used %zu\n", (unsigned long long)(uintptr_t)g_code.base, g_code.used);
        for (const auto& [pc, b] : g_blocks.blocks)
            if (b->fn && b->gen == g_code.generation)
                std::fprintf(f, "0x%llx 0x%08X %u\n", (unsigned long long)(uintptr_t)b->fn, pc, (unsigned)b->ops.size());
        std::fclose(f);
    }
}

// ee_call (emu.h). The run is the main loop's (main.cpp): ee_run up to the next device event
// or 1024 instructions, then the devices. It can be entered from an HLE hook (ee_step, under
// ee_run) or from recompiled code (check mode): ee_run is re-entered, so what the outer run
// keeps in globals is put back after. A callee that blocks lets other threads run meanwhile;
// if one of them calls C++ that calls game code too, the calls can't return in order: the
// emulator stops there with a message.
bool ee_call(Emu& e, uint32_t target, uint64_t limit, bool devices) {
    static uint32_t depth = 0;
    Cpu& c = e.cpu;
    if (depth >= 16) { e.halt("ee_call: calls from C++ nested too deep"); return false; }
    const uint32_t magic = CALL_RETURN_MAGIC + 4 * depth;
    depth++;
#ifdef MGO_RECOMP
    const uint64_t rc_target0 = rc_target, rc_ep0 = rc_ep;
#endif
    const uint64_t g_ep0 = g_ep;
    const bool quiet0 = g_call_quiet;
    if (!devices) g_call_quiet = true;
    c.set32s(31, magic);
    c.pc = target;
    c.branch_pending = false;
    bool ok = false;
    while (!e.halted) {
        if (c.pc == magic) { ok = true; break; }
        if ((c.pc & ~0x3Fu) == CALL_RETURN_MAGIC) {
            e.halt("ee_call: a call from C++ into game code returned out of order (it blocked, and another thread's C++ called game code meanwhile)");
            break;
        }
        if (e.steps >= limit) break;
        uint64_t t = (e.steps & ~15ull) + 1024;
        if (e.dev && devices) {
            const uint64_t ev = std::min(e.dev->cycles_to_next_event(), e.kernel->cycles_to_next_alarm());
            if (ev != UINT64_MAX) t = std::min(t, e.dev->tick_steps + 16 * std::max<uint64_t>(1, (ev + 15) / 16));
        }
        t = std::max(t, (e.steps & ~15ull) + 16);
        t = std::min(t, limit);
        const uint64_t before = e.steps;
        ee_run(e, t - e.steps, devices);
        if (!devices) continue;
        if (e.dev) e.dev->sync();
        if (e.gs && (e.steps & ~15ull) != (before & ~15ull)) e.gs->gs_publish();
    }
    depth--;
#ifdef MGO_RECOMP
    rc_target = rc_target0;
    rc_ep = rc_ep0;
#endif
    g_ep = g_ep0;
    g_call_quiet = quiet0;
    return ok;
}

void ee_code_release() {
    if (!g_watch.on) return;
    for (uint32_t p = 0; p < CodeWatch::PAGES; p++) {
        if (g_watch.state[p] == 1) {
            DWORD old;
            VirtualProtect(g_watch.base + ((size_t)p << 12), 4096, PAGE_READWRITE, &old);
            g_watch.state[p] = 0;
        }
        g_watch.ver[p]++;
    }
}

void ee_block_report() {
#ifdef MGO_RECOMP
    rc_report();
#endif
    if (!g_blocks.built) return;
    std::printf("  EE blocks: %llu built, %llu rebuilt, %llu compiled (%llu code resets, %.1f MB used), %llu runs from the dispatcher, %.1f ops per block\n",
                (unsigned long long)g_blocks.built, (unsigned long long)g_blocks.rebuilt, (unsigned long long)g_blocks.compiled,
                (unsigned long long)g_blocks.resets, g_code.used / 1048576.0, (unsigned long long)g_blocks.runs,
                g_blocks.runs ? (double)g_blocks.run_ops / (double)g_blocks.runs : 0.0);
    std::printf("  EE block lookups: %llu mid-block entries, %llu table misses; %llu exits linked to the next block\n",
                (unsigned long long)g_blocks.cover_hits, (unsigned long long)g_blocks.misses, (unsigned long long)g_blocks.links);
    if (g_watch.on)
        std::printf("  EE code pages: %llu protected, %llu writes caught, %llu left writable (code next to data)\n",
                    (unsigned long long)g_watch.protects, (unsigned long long)g_watch.total_faults, (unsigned long long)g_watch.hot);
}
