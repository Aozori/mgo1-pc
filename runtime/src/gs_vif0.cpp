// VU0 micro mode and VIF0.
//
// VU0 shares its registers with the EE's COP2 macro mode (emu.vu0), so a
// microprogram run copies them into the micro core, runs to the E-bit and
// copies them back. Programs start from VCALLMS/VCALLMSR (vu0.cpp) or from a
// VIF0 MSCAL. VIF0 is the small VIF: no DIRECT, BASE/OFFSET or double buffering,
// 4 KB of code and 4 KB of data memory.
#include <algorithm>
#include <cstdio>
#include <cstring>

#include "devices.h"
#include "emu.h"
#include "gs.h"

namespace {
constexpr int CAUSE_VIF0 = 4;
}

void Gs::vu0_run(uint32_t start_bytes) {
    Vu0& m = emu.vu0;
    Vu1& c = vu0_micro;
    std::memcpy(c.vf, m.vf, sizeof c.vf);
    std::memcpy(c.vi, m.vi, sizeof c.vi);
    std::memcpy(c.acc, m.acc, sizeof c.acc);
    c.q = m.q; c.i = m.i; c.r = m.r;
    c.status = m.status; c.mac = m.mac; c.clip = m.clip;
    c.clip_shadow = m.clip;
    c.vf[0][0] = c.vf[0][1] = c.vf[0][2] = 0.0f; c.vf[0][3] = 1.0f;
    c.vi[0] = 0;
    vu0_programs++;
    c.run(start_bytes);
    c.settle(true);
    std::memcpy(m.vf, c.vf, sizeof m.vf);
    std::memcpy(m.vi, c.vi, sizeof m.vi);
    std::memcpy(m.acc, c.acc, sizeof m.acc);
    m.q = c.q; m.i = c.i; m.r = c.r;
    m.status = c.status; m.mac = c.mac; m.clip = c.clip;
    m.vf[0][0] = m.vf[0][1] = m.vf[0][2] = 0.0f; m.vf[0][3] = 1.0f;
    m.vi[0] = 0;
}

void Gs::vif0_words(const uint8_t* data, size_t bytes) {
    Vif0& v = vif0;
    uint8_t* vu_data = emu.vu0.mem;
    const uint32_t data_qw = (uint32_t)sizeof emu.vu0.mem / 16;
    for (size_t at = 0; at + 4 <= bytes; at += 4) {
        uint32_t w;
        std::memcpy(&w, data + at, 4);
        if (!v.left) {
            // ---- a new VIF code ----
            uint32_t cmd = (w >> 24) & 0x7F, imm = w & 0xFFFF, num = (w >> 16) & 0xFF;
            v.code = w;
            v.cmd = cmd;
            v.buf.clear();
            if ((w & 0x80000000u) && emu.dev) emu.dev->raise(CAUSE_VIF0);
            switch (cmd) {
                case 0x00: break;                                     // NOP
                case 0x01: v.cycle = imm; break;                      // STCYCL
                case 0x04: v.itops = imm & 0x3FF; break;              // ITOP
                case 0x05: v.mode = imm & 3; break;                   // STMOD
                case 0x07: v.mark = imm; break;                       // MARK
                case 0x10: case 0x11: case 0x13: break;               // FLUSHE / FLUSH / FLUSHA
                case 0x14: case 0x15: v.itop = v.itops; vu0_run(imm * 8); break;   // MSCAL / MSCALF
                case 0x17: v.itop = v.itops; vu0_run(0xFFFFFFFFu); break;          // MSCNT
                case 0x20: v.left = 1; break;                         // STMASK
                case 0x30: case 0x31: v.left = 4; break;              // STROW / STCOL
                case 0x4A: v.addr = imm * 8; v.left = (num ? num : 256) * 2; break;   // MPG
                default:
                    if (cmd >= 0x60) {                                // UNPACK
                        uint32_t vn = (cmd >> 2) & 3, vl = cmd & 3, n = num ? num : 256;
                        uint32_t cl = v.cycle & 0xFF, wl = (v.cycle >> 8) & 0xFF;
                        if (!cl || !wl) cl = wl = 1;
                        uint32_t elems = wl <= cl ? n : (n / wl) * cl + std::min(n % wl, cl);
                        uint32_t bits = (vl == 3) ? 16 : (32u >> vl) * (vn + 1);
                        v.left = (elems * bits + 31) / 32;
                        v.addr = imm & 0x3FF;
                        v.num = n;
                        if (!v.left) goto unpack;                     // (no data words: expand now)
                    } else if (++vif0_errors <= 5) {
                        std::printf("[vif0] unknown command 0x%08X\n", w);
                    }
                    break;
            }
            continue;
        }
        // ---- data for the current code ----
        v.left--;
        switch (v.cmd) {
            case 0x20: v.mask = w; continue;
            case 0x30: v.row[3 - v.left] = w; continue;
            case 0x31: v.col[3 - v.left] = w; continue;
            case 0x4A:
                std::memcpy(&vu0_code[v.addr & (vu0_code.size() - 4)], &w, 4);
                vu0_micro.code_gen++;
                v.addr += 4;
                vif0_mpg_bytes += 4;
                continue;
            default:
                if (v.cmd < 0x60) continue;
                v.buf.insert(v.buf.end(), (uint8_t*)&w, (uint8_t*)&w + 4);
                if (v.left) continue;
                break;
        }
    unpack: {
        // Expand the collected UNPACK data into VU0 data memory (same rules as VIF1).
        uint32_t cmd = v.cmd, imm = v.code & 0xFFFF;
        uint32_t vn = (cmd >> 2) & 3, vl = cmd & 3, comps = vn + 1;
        bool masked = (cmd >> 4) & 1, usn = (imm >> 14) & 1;
        uint32_t cl = v.cycle & 0xFF, wl = (v.cycle >> 8) & 0xFF;
        if (!cl || !wl) cl = wl = 1;
        uint32_t qaddr = v.addr;
        size_t bitpos = 0;
        // Fields are 8, 16 or 32 bits (byte-aligned); bytes past the data read as zero.
        auto take_raw = [&](uint32_t width) -> uint32_t {
            uint32_t x = 0;
            size_t byte = bitpos / 8, nb = width / 8, size = v.buf.size();
            if (byte + nb <= size) std::memcpy(&x, v.buf.data() + byte, nb);
            else if (byte < size) std::memcpy(&x, v.buf.data() + byte, size - byte);
            bitpos += width;
            return x;
        };
        auto take = [&](uint32_t width) -> uint32_t {
            uint32_t x = take_raw(width);
            if (!usn && width < 32 && (x >> (width - 1)) & 1) x |= ~0u << width;
            return x;
        };
        for (uint32_t i = 0; i < v.num; i++) {
            uint32_t pos = i % wl;
            bool from_data = wl <= cl || pos < cl;
            uint32_t val[4] = {0, 0, 0, 0};
            bool have[4] = {false, false, false, false};
            if (from_data) {
                if (vl == 3) {   // V4-5
                    uint32_t p = take_raw(16);
                    val[0] = (p & 0x1F) << 3; val[1] = ((p >> 5) & 0x1F) << 3; val[2] = ((p >> 10) & 0x1F) << 3; val[3] = ((p >> 15) & 1) << 7;
                    have[0] = have[1] = have[2] = have[3] = true;
                } else {
                    uint32_t width = 32u >> vl;
                    for (uint32_t k = 0; k < comps; k++) { val[k] = take(width); have[k] = true; }
                    if (comps == 1) { val[1] = val[2] = val[3] = val[0]; have[1] = have[2] = have[3] = true; }
                    else if (comps == 2) { val[2] = val[0]; val[3] = val[1]; have[2] = have[3] = true; }
                }
            }
            uint8_t* dst = &vu_data[(qaddr % data_qw) * 16];
            uint32_t row = std::min(pos, 3u);
            for (int k = 0; k < 4; k++) {
                uint32_t mm = masked ? (v.mask >> ((row * 4 + k) * 2)) & 3 : (from_data ? 0 : 1);
                if (mm == 0 && !have[k]) continue;
                uint32_t out;
                if (mm == 0) {
                    out = val[k];
                    if (v.mode == 1) out += v.row[k];
                    else if (v.mode == 2) { out += v.row[k]; v.row[k] = out; }
                } else if (mm == 1) out = v.row[k];
                else if (mm == 2) out = v.col[row];
                else continue;
                std::memcpy(dst + k * 4, &out, 4);
            }
            vif0_unpack_qwords++;
            qaddr++;
            if (wl < cl && pos == wl - 1) qaddr += cl - wl;
        }
        v.buf.clear();
    }
    }
}
