#include "gs.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "devices.h"
#include "emu.h"

namespace {
constexpr int CAUSE_GS = 0;
constexpr int CAUSE_VIF1 = 5;
uint64_t ld64(const uint8_t* p) { uint64_t v; std::memcpy(&v, p, 8); return v; }
}  // namespace

Gs::Gs(Emu& e) : emu(e) {
    gs_start_worker();
    vu0_micro.attach(vu0_code.data(), (uint32_t)vu0_code.size(), emu.vu0.mem, (uint32_t)sizeof emu.vu0.mem, true);
}

// ---------------------------------------------------------------------------
// GS

void Gs::event(uint32_t bit) {
    csr |= 1ull << bit;
    if (!(imr & (1ull << (bit + 8))) && emu.dev) emu.dev->raise(CAUSE_GS);
}

void Gs::vblank() {
    if (cap) capture_record(4, nullptr, 0);
    if (cmd_log && !log_ranged) std::fprintf(cmd_log, "=== vblank %llu: PMODE %llX DISPFB1 %llX DISPLAY1 %llX DISPFB2 %llX DISPLAY2 %llX\n", (unsigned long long)frames_displayed + 1,
                              (unsigned long long)priv[0], (unsigned long long)priv[7], (unsigned long long)priv[8], (unsigned long long)priv[9], (unsigned long long)priv[10]);
    if (gpu_mode == 2) gs_sync();   // (compare the two renderers every frame)
    csr ^= 1ull << 13;   // FIELD
    frames_displayed++;
    {   // a new frame from the game = the displayed buffer changed (it double-buffers)
        uint64_t fb = (priv[7] & 0x7FFFFFFFFull) ^ ((priv[9] & 0x7FFFFFFFFull) << 1);
        if (fb != last_dispfb) { game_frames++; last_dispfb = fb; }
    }
    if (shot_every && !shot_dir.empty() && frames_displayed % shot_every == 0) {
        char name[64];
        std::snprintf(name, sizeof name, "/frame_%06llu.png", (unsigned long long)frames_displayed);
        screenshot(shot_dir + name);
    }
    event(3);            // VSINT
}

void Gs::gs_write(uint32_t addr, uint64_t data) {
    if (addr >= reg.size()) { if (addr == 0x7F) hud_tag = (uint32_t)data; return; }   // (0x7F: hud.cpp)
    reg[addr] = data;
    // RGBAQ, ST, UV, XYZF2/XYZ2, FOG, XYZF3/XYZ3: vertex data, not part of DrawCtx.
    if (addr > 0x0D || !((0x343Eu >> addr) & 1)) dctx_dirty = true;
    gs_writes[addr]++;
    switch (addr) {
        case 0x00: prim_reset(); break;                                       // PRIM: new primitive
        case 0x04: case 0x05: case 0x0C: case 0x0D:                           // XYZF2 / XYZ2 / XYZF3 / XYZ3
            vertex_kicks++;
            last_xyz_reg = addr;
            if (addr == 0x04 || addr == 0x0C) reg[0x0A] = data & 0xFF00000000000000ull;   // XYZF sets the current fog (FOG.F)
            vertex_kick(addr == 0x04 || addr == 0x05);                        // the *3 forms queue without drawing
            break;
        case 0x60: {   // SIGNAL: SIGID = (SIGID & ~mask) | (id & mask)
            if (gif_here()) break;   // (the emulation thread did this when it queued the data)
            uint32_t id = (uint32_t)data, mask = (uint32_t)(data >> 32);
            uint32_t sig = ((uint32_t)siglblid & ~mask) | (id & mask);
            siglblid = (siglblid & ~0xFFFFFFFFull) | sig;
            signal_events++;
            event(0);
            break;
        }
        case 0x61: if (!gif_here()) { finish_events++; event(1); } break;   // FINISH: drawing is instant here
        case 0x53:   // TRXDIR: start a transfer (trace the first few)
            trx_start((uint32_t)(data & 3));
            if (trace && ++trace_trx <= 24)
                std::printf("[gs] transfer dir %llu: BITBLTBUF %016llX TRXPOS %016llX TRXREG %016llX\n", (unsigned long long)(data & 3),
                            (unsigned long long)reg[0x50], (unsigned long long)reg[0x51], (unsigned long long)reg[0x52]);
            break;
        case 0x62: {   // LABEL
            if (gif_here()) break;
            uint32_t id = (uint32_t)data, mask = (uint32_t)(data >> 32);
            uint32_t lbl = ((uint32_t)(siglblid >> 32) & ~mask) | (id & mask);
            siglblid = (siglblid & 0xFFFFFFFFull) | ((uint64_t)lbl << 32);
            break;
        }
        default: break;
    }
}

// ---------------------------------------------------------------------------
// GIF

// The vertex registers from a PACKED GIF loop, as gs_write does them (they aren't part of
// the draw context, so no dctx_dirty), without its general dispatch: this runs for every
// vertex. RGBAQ / ST / UV only store.
inline void Gs_vertex_reg(Gs& g, uint32_t addr, uint64_t data) {
    g.reg[addr] = data;
    g.gs_writes[addr]++;
}
inline void Gs_xyz_reg(Gs& g, uint32_t addr, uint64_t data) {   // XYZF2 / XYZ2 / XYZF3 / XYZ3
    g.reg[addr] = data;
    g.gs_writes[addr]++;
    g.vertex_kicks++;
    g.last_xyz_reg = addr;
    if (addr == 0x04 || addr == 0x0C) g.reg[0x0A] = data & 0xFF00000000000000ull;   // XYZF sets the current fog (FOG.F)
    g.vertex_kick(addr == 0x04 || addr == 0x05);                                    // the *3 forms queue without drawing
}

void Gs::gif_kick(const uint8_t* mem, uint32_t addr, uint32_t qw_mask) {
    if (gif_async && !cap) {   // the same qwords (to the end of the packet with EOP), queued
        scan_path[0] = GifPath{};
        size_t left = 65536;
        bool done = false, first = true;
        while (left && !done) {
            const uint32_t a = addr & qw_mask;
            const size_t run = std::min<size_t>(left, (size_t)qw_mask + 1 - a);   // (to the end of VU memory)
            const uint8_t* q = mem + (size_t)a * 16;
            const size_t m = gif_scan(0, q, run, true, done);
            gif_copy(0, q, m, first);
            first = false;
            addr += (uint32_t)m;
            left -= m;
        }
        return;
    }
    path[0] = GifPath{};
    GifPath& g = path[0];
    for (uint32_t n = 0; n < 65536; n++) {
        const uint8_t* q = mem + (size_t)(addr & qw_mask) * 16;
        bool tag = !g.in_packet;
        bool eop = tag && ((q[1] >> 7) & 1);   // EOP = bit 15 of the tag
        gif_qword(0, q);
        addr++;
        if (!g.in_packet && (eop || (!tag && g.eop))) break;
    }
}

void Gs::gif_qword(int p, const uint8_t* q) {
    if (p == 2 && cap) capture_record(2, q, 16);   // PATH3 comes from the EE (DMA / FIFO); PATH1/2 are replayed
    cur_path = (uint32_t)p + 1;
    GifPath& g = path[p];
    gif_qwords[p]++;
    uint64_t lo = ld64(q), hi = ld64(q + 8);
    if (!g.in_packet) {   // GIF tag
        gif_tags[p]++;
        g.nloop = (uint32_t)(lo & 0x7FFF);
        g.eop = (lo >> 15) & 1;
        bool pre = (lo >> 46) & 1;
        uint32_t prim = (uint32_t)((lo >> 47) & 0x7FF);
        g.flg = (uint32_t)((lo >> 58) & 3);
        g.nreg = (uint32_t)((lo >> 60) & 0xF);
        if (g.nreg == 0) g.nreg = 16;
        g.regs = hi;
        g.reg = 0;
        g.q_half = false;
        if (pre && g.flg == 0) gs_write(0x00, prim);
        g.in_packet = g.nloop != 0;
        return;
    }
    auto loop_step = [&] {
        if (++g.reg >= g.nreg) { g.reg = 0; if (--g.nloop == 0) g.in_packet = false; }
    };
    switch (g.flg) {
        case 0: {   // PACKED
            uint32_t d = (uint32_t)((g.regs >> (g.reg * 4)) & 0xF);
            switch (d) {
                case 0x0: gs_write(0x00, lo & 0x7FF); break;   // PRIM
                case 0x1: {   // RGBAQ (Q comes from the last ST)
                    uint64_t r = lo & 0xFF, gg = (lo >> 32) & 0xFF, b = hi & 0xFF, a = (hi >> 32) & 0xFF;
                    Gs_vertex_reg(*this, 0x01, r | (gg << 8) | (b << 16) | (a << 24) | (rgbaq & 0xFFFFFFFF00000000ull));
                    break;
                }
                case 0x2: Gs_vertex_reg(*this, 0x02, lo); rgbaq = (hi & 0xFFFFFFFFull) << 32; break;   // ST (+Q)
                case 0x3: Gs_vertex_reg(*this, 0x03, (lo & 0x3FFF) | (((lo >> 32) & 0x3FFF) << 16)); break;   // UV
                case 0x4: case 0xC: {   // XYZF2 / XYZF3 (ADC bit -> no drawing kick)
                    uint64_t v = (lo & 0xFFFF) | (((lo >> 32) & 0xFFFF) << 16) | (((hi >> 4) & 0xFFFFFF) << 32) | (((hi >> 36) & 0xFF) << 56);
                    Gs_xyz_reg(*this, d == 0xC || ((hi >> 47) & 1) ? 0x0C : 0x04, v);
                    break;
                }
                case 0x5: case 0xD: {   // XYZ2 / XYZ3
                    uint64_t v = (lo & 0xFFFF) | (((lo >> 32) & 0xFFFF) << 16) | ((hi & 0xFFFFFFFFull) << 32);
                    Gs_xyz_reg(*this, d == 0xD || ((hi >> 47) & 1) ? 0x0D : 0x05, v);
                    break;
                }
                case 0x6: case 0x7: case 0x8: case 0x9: gs_write(d, lo); break;   // TEX0_1/2, CLAMP_1/2
                case 0xA: gs_write(0x0A, ((hi >> 36) & 0xFF) << 56); break;          // FOG
                case 0xE: gs_write((uint32_t)(hi & 0xFF), lo); break;                 // A+D
                default: break;                                                       // NOP
            }
            loop_step();
            break;
        }
        case 1: {   // REGLIST: two 64-bit register values per qword
            for (uint64_t v : {lo, hi}) {
                if (!g.in_packet) break;   // padding after an odd count
                uint32_t d = (uint32_t)((g.regs >> (g.reg * 4)) & 0xF);
                if (d < 0xE) gs_write(d, v);
                loop_step();
            }
            break;
        }
        default:    // IMAGE (and the disabled format, treated as IMAGE): host -> local transfer data
            image_qwords++;
            trx_data(q);
            if (--g.nloop == 0) g.in_packet = false;
            break;
    }
}

// ---------------------------------------------------------------------------
// VIF1

void Gs::vif1_words(const uint8_t* data, size_t bytes) {
    if (cap) capture_record(1, data, (uint32_t)bytes);
    for (size_t i = 0; i + 4 <= bytes;) {
        // Bulk paths: whole DIRECT qwords straight to the GIF, UNPACK data in one copy.
        if (vif_left && (vif_cmd == 0x50 || vif_cmd == 0x51) && vif_buf.empty()) {
            bool any = false;
            if (gif_async && !cap) {
                const size_t k = std::min<size_t>(vif_left / 4, (bytes - i) / 16);
                if (k) {
                    vif_left -= (uint32_t)k * 4;
                    vif_direct_qwords += k;
                    gif_put(1, data + i, k);
                    i += k * 16;
                    any = true;
                }
            } else {
                while (vif_left >= 4 && i + 16 <= bytes) {
                    vif_left -= 4;
                    vif_direct_qwords++;
                    gif_qword(1, data + i);
                    i += 16;
                    any = true;
                }
            }
            if (any) continue;
        } else if (vif_left && vif_cmd >= 0x60) {
            if (vif_buf.empty() && (bytes - i) / 4 >= vif_left) {   // whole payload here: unpack in place
                size_t n = vif_left;
                vif_left = 0;
                vif_unpack(data + i, n * 4);
                i += n * 4;
                continue;
            }
            size_t n = std::min<size_t>(vif_left, (bytes - i) / 4);
            vif_buf.insert(vif_buf.end(), data + i, data + i + n * 4);
            vif_left -= (uint32_t)n;
            i += n * 4;
            if (!vif_left) vif_unpack_flush(true);
            continue;
        }
        uint32_t w;
        std::memcpy(&w, data + i, 4);
        if (vif_left) vif_data_word(w);
        else vif_start(w);
        i += 4;
    }
    // (Queued: MPG words that arrived so far reach VU1 memory now, as they did inline.)
    if (vu_route() && vif_cmd == 0x4A && !vif_buf.empty()) vif_mpg_flush();
}

void Gs::vif_msc(uint32_t addr_bytes) {
    vif_mscal++;
    mscal_addrs[addr_bytes]++;
    vif_top = vif_tops;
    vif_itop = vif_itops;
    vif_dbf = !vif_dbf;
    vif_tops = vif_base + (vif_dbf ? vif_ofst : 0);
    if (vu_route()) {
        const uint32_t f[6] = {addr_bytes, vif_top, vif_itop};
        vu_send(V_MSC, f, nullptr, 0);
        return;
    }
    vu_msc_run(addr_bytes, vif_top, vif_itop);
}

void Gs::vif_start(uint32_t code) {
    uint32_t cmd = (code >> 24) & 0x7F, imm = code & 0xFFFF, num = (code >> 16) & 0xFF;
    vif_code = code;
    vif_cmd = cmd;
    vif_cmds[cmd >= 0x60 ? 0x60 : cmd]++;
    vif_buf.clear();
    if (code & 0x80000000u) {   // interrupt bit: VIF1 interrupt after this command
        if (emu.dev) emu.dev->raise(CAUSE_VIF1);
    }
    switch (cmd) {
        case 0x00: break;                                                   // NOP
        case 0x01: vif_cycle = imm; break;                                  // STCYCL
        case 0x02: vif_ofst = imm & 0x3FF; vif_dbf = false; vif_tops = vif_base; break;   // OFFSET
        case 0x03: vif_base = imm & 0x3FF; break;                           // BASE
        case 0x04: vif_itops = imm & 0x3FF; break;                          // ITOP
        case 0x05: vif_mode = imm & 3; break;                               // STMOD
        case 0x06: mskpath3 = (imm >> 15) & 1; break;                       // MSKPATH3
        case 0x07: vif_mark = imm; break;                                   // MARK
        case 0x10: case 0x11: case 0x13: break;                             // FLUSHE / FLUSH / FLUSHA
        case 0x14: case 0x15: vif_msc(imm * 8); break;                      // MSCAL / MSCALF
        case 0x17: vif_msc(0xFFFFFFFFu); break;                             // MSCNT (continue)
        case 0x20: vif_left = 1; break;                                     // STMASK
        case 0x30: case 0x31: vif_left = 4; break;                          // STROW / STCOL
        case 0x4A:                                                          // MPG
            vif_addr = imm * 8;
            vif_left = (num ? num : 256) * 2;
            break;
        case 0x50: case 0x51:                                               // DIRECT / DIRECTHL
            vif_left = (imm ? imm : 65536) * 4;
            break;
        default:
            if (cmd >= 0x60) {   // UNPACK
                uint32_t vn = (cmd >> 2) & 3, vl = cmd & 3, n = num ? num : 256;
                uint32_t cl = vif_cycle & 0xFF, wl = (vif_cycle >> 8) & 0xFF;
                if (!cl || !wl) cl = wl = 1;
                uint32_t elems = wl <= cl ? n : (n / wl) * cl + std::min(n % wl, cl);
                uint32_t bits = (vl == 3) ? 16 : (32u >> vl) * (vn + 1);
                vif_left = (elems * bits + 31) / 32;
                vif_addr = (imm & 0x3FF) + ((imm & 0x8000) ? vif_tops : 0);
                vif_num = n;
                if (!vif_left) vif_unpack_flush(true);
            } else {
                vif_err++;
                if (vif_err <= 5) std::printf("[vif1] unknown command 0x%08X\n", code);
            }
            break;
    }
}

void Gs::vif_data_word(uint32_t w) {
    vif_left--;
    switch (vif_cmd) {
        case 0x20: vif_mask = w; return;
        case 0x30: case 0x31:   // STROW / STCOL
            if (vu_route()) {
                const uint32_t f[6] = {vif_cmd == 0x31 ? 1u : 0u, 3 - vif_left, w};
                vu_send(V_ROWCOL, f, nullptr, 0);
            } else {
                (vif_cmd == 0x31 ? vif_col : vif_row)[3 - vif_left] = w;
            }
            return;
        case 0x4A:
            if (vu_route()) {   // (collected; queued at the end of the command or of this data)
                if (vif_buf.empty()) mpg_addr = vif_addr;
                vif_buf.insert(vif_buf.end(), (uint8_t*)&w, (uint8_t*)&w + 4);
                vif_addr += 4;
                vif_mpg_bytes += 4;
                if (!vif_left || vif_buf.size() >= 16384) vif_mpg_flush();
                return;
            }
            std::memcpy(&vu1_code[vif_addr & (vu1_code.size() - 4)], &w, 4);
            vu1.code_gen++;
            vif_addr += 4;
            vif_mpg_bytes += 4;
            return;
        case 0x50: case 0x51:
            vif_buf.insert(vif_buf.end(), (uint8_t*)&w, (uint8_t*)&w + 4);
            if (vif_buf.size() == 16) {
                vif_direct_qwords++;
                if (gif_async && !cap) gif_put(1, vif_buf.data(), 1);
                else gif_qword(1, vif_buf.data());
                vif_buf.clear();
            }
            return;
        default:
            if (vif_cmd >= 0x60) {
                vif_buf.insert(vif_buf.end(), (uint8_t*)&w, (uint8_t*)&w + 4);
                if (!vif_left) vif_unpack_flush(true);
            }
            return;
    }
}

namespace {
// UNPACK fast path: no write mask, every element from the data (WL <= CL), mode 0
// (as is) or 1 (plus ROW). COMPS components of BYTES each per element, packed.
// Same results as the general loop in vif_unpack_flush.
template <int COMPS, int BYTES>
void unpack_fast(const uint8_t* src, uint8_t* vu, size_t vu_mask, uint32_t qaddr, uint32_t n, uint32_t wl, uint32_t cl,
                 bool usn, const uint32_t* row) {
    for (uint32_t i = 0, pos = 0; i < n; i++) {
        uint32_t v[4];
        for (int c = 0; c < COMPS; c++) {
            if (BYTES == 4) std::memcpy(&v[c], src, 4);
            else if (BYTES == 2) { uint16_t h; std::memcpy(&h, src, 2); v[c] = usn ? h : (uint32_t)(int32_t)(int16_t)h; }
            else { uint8_t b = *src; v[c] = usn ? b : (uint32_t)(int32_t)(int8_t)b; }
            src += BYTES;
        }
        if (COMPS == 1) v[1] = v[2] = v[3] = v[0];
        else if (COMPS == 2) { v[2] = v[0]; v[3] = v[1]; }
        if (row) for (int c = 0; c < (COMPS == 3 ? 3 : 4); c++) v[c] += row[c];
        std::memcpy(vu + ((qaddr * 16) & vu_mask), v, COMPS == 3 ? 12 : 16);   // (V3: w left as is)
        qaddr++;
        if (++pos == wl) { pos = 0; qaddr += cl - wl; }
    }
}
}  // namespace

// Expand the collected UNPACK data into VU1 data memory.
void Gs::vif_unpack_flush(bool) {
    vif_unpack(vif_buf.data(), vif_buf.size());
    vif_buf.clear();
}

void Gs::vif_unpack(const uint8_t* buf, size_t buf_size) {
    const UnpackArgs u{vif_cmd, vif_code, vif_addr, vif_num, vif_cycle, vif_mode, vif_mask};
    if (vu_route()) {   // (with the settings it was parsed with)
        const uint32_t f[6] = {u.cmd, u.code, u.addr, u.num, (u.cycle & 0xFFFF) | (u.mode << 16), u.mask};
        vu_send(V_UNPACK, f, buf, buf_size);
        return;
    }
    vif_unpack_exec(u, buf, buf_size);
}

void Gs::vif_unpack_exec(const UnpackArgs& ua, const uint8_t* buf, size_t buf_size) {
    const uint32_t vif_cycle = ua.cycle, vif_mode = ua.mode, vif_num = ua.num, vif_mask = ua.mask;   // (as parsed)
    uint32_t cmd = ua.cmd, imm = ua.code & 0xFFFF;
    uint32_t vn = (cmd >> 2) & 3, vl = cmd & 3, comps = vn + 1;
    bool masked = (cmd >> 4) & 1, usn = (imm >> 14) & 1;
    uint32_t cl = vif_cycle & 0xFF, wl = (vif_cycle >> 8) & 0xFF;
    if (!cl || !wl) cl = wl = 1;
    uint32_t qaddr = ua.addr;
    if (!masked && vif_mode <= 1 && wl <= cl && vl != 3 && buf_size >= (size_t)vif_num * comps * (4u >> vl)) {
        const uint8_t* src = buf;
        uint8_t* vu = vu1_data.data();
        size_t m = vu1_data.size() - 16;
        const uint32_t* row = vif_mode == 1 ? vif_row : nullptr;
        switch (vn * 4 + vl) {
#define MGO_UNPACK(VN, VL) case VN * 4 + VL: unpack_fast<VN + 1, (4 >> VL)>(src, vu, m, qaddr, vif_num, wl, cl, usn, row); break;
            MGO_UNPACK(0, 0) MGO_UNPACK(0, 1) MGO_UNPACK(0, 2)
            MGO_UNPACK(1, 0) MGO_UNPACK(1, 1) MGO_UNPACK(1, 2)
            MGO_UNPACK(2, 0) MGO_UNPACK(2, 1) MGO_UNPACK(2, 2)
            MGO_UNPACK(3, 0) MGO_UNPACK(3, 1) MGO_UNPACK(3, 2)
#undef MGO_UNPACK
        }
        vif_unpack_qwords += vif_num;
        return;
    }
    size_t bitpos = 0;
    // Fields are 8, 16 or 32 bits, so they always start on a byte; bytes past the
    // data read as zero.
    auto take_raw = [&](uint32_t width) -> uint32_t {
        uint32_t v = 0;
        size_t byte = bitpos / 8, nb = width / 8;
        if (byte + nb <= buf_size) std::memcpy(&v, buf + byte, nb);
        else if (byte < buf_size) std::memcpy(&v, buf + byte, buf_size - byte);
        bitpos += width;
        return v;
    };
    auto take = [&](uint32_t width) -> uint32_t {
        uint32_t v = take_raw(width);
        if (!usn && width < 32 && (v >> (width - 1)) & 1) v |= ~0u << width;   // sign-extend
        return v;
    };
    for (uint32_t i = 0; i < vif_num; i++) {
        uint32_t pos = i % wl;
        bool from_data = wl <= cl || pos < cl;
        uint32_t v[4] = {0, 0, 0, 0};
        bool have[4] = {false, false, false, false};
        if (from_data) {
            if (vl == 3) {   // V4-5: RGBA 5-5-5-1
                uint32_t p = take_raw(16);
                v[0] = (p & 0x1F) << 3; v[1] = ((p >> 5) & 0x1F) << 3; v[2] = ((p >> 10) & 0x1F) << 3; v[3] = ((p >> 15) & 1) << 7;
                have[0] = have[1] = have[2] = have[3] = true;
            } else {
                uint32_t width = 32u >> vl;
                for (uint32_t c = 0; c < comps; c++) { v[c] = take(width); have[c] = true; }
                if (comps == 1) { v[1] = v[2] = v[3] = v[0]; have[1] = have[2] = have[3] = true; }
                else if (comps == 2) { v[2] = v[0]; v[3] = v[1]; have[2] = have[3] = true; }
            }
        }
        uint8_t* dst = &vu1_data[(qaddr * 16) & (vu1_data.size() - 16)];
        uint32_t row = std::min(pos, 3u);
        for (int c = 0; c < 4; c++) {
            uint32_t m = masked ? (vif_mask >> ((row * 4 + c) * 2)) & 3 : (from_data ? 0 : 1);
            if (m == 0 && !have[c]) continue;        // V3: w left as is
            uint32_t out;
            if (m == 0) {
                out = v[c];
                if (vif_mode == 1) out += vif_row[c];
                else if (vif_mode == 2) { out += vif_row[c]; vif_row[c] = out; }
            } else if (m == 1) out = vif_row[c];
            else if (m == 2) out = vif_col[row];
            else continue;                           // write-protected
            std::memcpy(dst + c * 4, &out, 4);
        }
        vif_unpack_qwords++;
        qaddr++;
        if (wl < cl && pos == wl - 1) qaddr += cl - wl;
    }
}

// ---------------------------------------------------------------------------
// Registers

bool Gs::hw_read(uint32_t phys, uint64_t& v) {
    if ((phys >= 0x10003D00u && phys < 0x10003D80u) || (phys >= 0x11008000u && phys < 0x11010000u)) vu_drain();   // (ROW / COL, VU1 memory: the VU1 thread's)
    if ((phys & 0xFFFFFF00u) == 0x12000000u) { v = priv[(phys >> 4) & 0xF]; return true; }
    switch (phys) {
        case 0x12001000: v = csr | (1ull << 14) | (0x1Bull << 16) | (0x55ull << 24); return true;   // CSR: FIFO empty, REV/ID
        case 0x12001010: v = imr; return true;
        case 0x12001040: v = 0; return true;
        case 0x12001080: v = siglblid; return true;
        case 0x10003020: v = (gif_mode & 1) | (gif_mode & 4) | (mskpath3 ? 2 : 0); return true;   // GIF_STAT: idle
        case 0x10003000: case 0x10003010: v = 0; return true;
        case 0x10003C00: v = 0; return true;   // VIF1_STAT: idle, FIFO empty
        case 0x10003C20: v = 0; return true;
        case 0x10003C30: v = vif_mark; return true;
        case 0x10003C40: v = vif_cycle; return true;
        case 0x10003C50: v = vif_mode; return true;
        case 0x10003C60: v = vif_num; return true;
        case 0x10003C70: v = vif_mask; return true;
        case 0x10003C80: v = vif_code; return true;
        case 0x10003C90: v = vif_itops; return true;
        case 0x10003CA0: v = vif_base; return true;
        case 0x10003CB0: v = vif_ofst; return true;
        case 0x10003CC0: v = vif_tops; return true;
        case 0x10003CD0: v = vif_itop; return true;
        case 0x10003CE0: v = vif_top; return true;
        default: break;
    }
    if (phys >= 0x10003D00u && phys < 0x10003D80u) {
        uint32_t i = (phys - 0x10003D00u) >> 4;
        v = i < 4 ? vif_row[i] : vif_col[i - 4];
        return true;
    }
    if (phys >= 0x1100C000u && phys < 0x11010000u) { std::memcpy(&v, &vu1_data[(phys - 0x1100C000u) & ~7u], 8); return true; }
    if (phys >= 0x11008000u && phys < 0x1100C000u) { std::memcpy(&v, &vu1_code[(phys - 0x11008000u) & ~7u], 8); return true; }
    return false;
}

bool Gs::hw_write(uint32_t phys, uint64_t v) {
    if (phys >= 0x11008000u && phys < 0x11010000u) vu_drain();   // (VU1 memory: after what's queued)
    // GS privileged registers and GIF/VIF registers (FIFO data is recorded where it lands)
    if (cap && ((phys & 0xFFFF0000u) == 0x12000000u || (phys >= 0x10003000u && phys < 0x10004000u))) {
        uint8_t rec[12];
        std::memcpy(rec, &phys, 4);
        std::memcpy(rec + 4, &v, 8);
        capture_record(3, rec, 12);
    }
    if ((phys & 0xFFFFFF00u) == 0x12000000u) { priv[(phys >> 4) & 0xF] = v; return true; }
    switch (phys) {
        case 0x12001000:   // CSR: 1 clears an event; bit 9 resets the GS
            csr &= ~(v & 0x1F);
            if (v & 0x200) {
                if (gif_async && !cap) gif_reset_paths();
                else for (auto& p : path) p = GifPath{};
            }
            return true;
        case 0x12001010: imr = v; return true;
        case 0x12001040: return true;
        case 0x12001080: siglblid = v; return true;
        case 0x10003000:   // GIF_CTRL reset
            if (v & 1) {
                if (gif_async && !cap) gif_reset_paths();
                else for (auto& p : path) p = GifPath{};
            }
            return true;
        case 0x10003010: gif_mode = (uint32_t)v; return true;
        case 0x10003C10:   // VIF1_FBRST: bit 0 reset
            if (v & 1) { vif_left = 0; vif_buf.clear(); }
            return true;
        case 0x10003C20: return true;
        case 0x10003C30: vif_mark = (uint32_t)v; return true;
        // FIFOs: 128-bit stores arrive as two 64-bit writes.
        case 0x10004000: fifo_lo[2] = v; return true;   // VIF0 FIFO
        case 0x10004008: { uint8_t q[16]; std::memcpy(q, &fifo_lo[2], 8); std::memcpy(q + 8, &v, 8); vif0_words(q, 16); return true; }
        case 0x10005000: fifo_lo[0] = v; return true;
        case 0x10005008: { uint8_t q[16]; std::memcpy(q, &fifo_lo[0], 8); std::memcpy(q + 8, &v, 8); vif1_words(q, 16); return true; }
        case 0x10006000: fifo_lo[1] = v; return true;
        case 0x10006008: {
            uint8_t q[16];
            std::memcpy(q, &fifo_lo[1], 8);
            std::memcpy(q + 8, &v, 8);
            if (gif_async && !cap) gif_put(2, q, 1);
            else gif_qword(2, q);
            return true;
        }
        default: break;
    }
    if (phys >= 0x10003C00u && phys < 0x10003D80u) return true;   // other VIF1 registers: read-only here
    if (phys >= 0x1100C000u && phys < 0x11010000u) { std::memcpy(&vu1_data[(phys - 0x1100C000u) & ~7u], &v, 8); return true; }
    if (phys >= 0x11008000u && phys < 0x1100C000u) { std::memcpy(&vu1_code[(phys - 0x11008000u) & ~7u], &v, 8); vu1.code_gen++; return true; }
    return false;
}
