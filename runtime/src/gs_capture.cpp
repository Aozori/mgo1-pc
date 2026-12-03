// Graphics capture and replay (debugging the renderer offline).
//
// A capture starts with a snapshot of everything below the EE: GS registers and
// local memory, the primitive/transfer in progress, the GIF paths, VU1 code/data
// and registers, VIF1 state. Then it records, in order, everything the EE feeds
// in: VIF1 words (DMA channel 1 or FIFO), GIF PATH3 qwords (DMA channel 2 or
// FIFO), GS/GIF/VIF register writes, and a marker at each VBlank.
// Replaying runs only VIF1 -> VU1 -> GIF -> GS, so a frame can be rendered again
// and again while the renderer is changed. Captures hold game graphics data:
// they belong in disc/ (git-ignored), like any other data from the disc.
//
// File: "MGOGSCAP" u32 version, state blob, then records {u8 type, u32 bytes, data}:
//   1 VIF1 words   2 GIF PATH3 qwords   3 register write {u32 addr, u64 value}   4 VBlank
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "gs.h"
#include "emu.h"
#include "serial.h"

namespace {
constexpr uint32_t CAP_VERSION = 1;

// The VU result queue keeps the file format of the std::vector it replaced
// (u32 count, then entries), so existing captures and savestates still load.
template <class IO> void pending_io(IO& io, Vu1::PendingQueue& q) {
    if constexpr (IO::writing) {
        io.count(q.n);
        io.raw(q.e, q.n * sizeof(Vu1::Pending));
    } else {
        size_t n = io.count();
        if (n > 32) { io.ok = false; return; }
        q.n = (uint32_t)n;
        io.raw(q.e, n * sizeof(Vu1::Pending));
    }
}

// A queued vertex: the fields savestates had before the fog coefficient, in their order
// (the same bytes as the old raw copy); the fog comes back from the FOG register.
template <class IO> void vertex_io(IO& io, Gs::Vertex& v) {
    io.pod(v.x); io.pod(v.y); io.pod(v.z); io.pod(v.r); io.pod(v.g); io.pod(v.b); io.pod(v.a);
    io.pod(v.s); io.pod(v.t); io.pod(v.q); io.pod(v.u); io.pod(v.v);
}

// One function lists the state for both directions, so save and load can't drift apart.
template <class IO> void state_io(Gs& g, IO& io) {
    io.pod(g.reg); io.raw(g.priv, sizeof g.priv);
    io.pod(g.csr); io.pod(g.imr); io.pod(g.siglblid); io.pod(g.rgbaq);
    io.vec(g.vram);
    io.pod(g.trx.active); io.pod(g.trx.bp); io.pod(g.trx.bw); io.pod(g.trx.psm); io.pod(g.trx.x0); io.pod(g.trx.y0);
    io.pod(g.trx.w); io.pod(g.trx.h); io.pod(g.trx.x); io.pod(g.trx.y); io.vec(g.trx.pend);
    for (auto& v : g.verts) vertex_io(io, v);
    vertex_io(io, g.fan0); io.pod(g.nverts); io.pod(g.last_xyz_reg);
    if constexpr (!IO::writing) {
        for (auto& v : g.verts) v.f = (uint32_t)(g.reg[0x0A] >> 56);
        g.fan0.f = (uint32_t)(g.reg[0x0A] >> 56);
    }
    io.raw(g.path, sizeof g.path); io.pod(g.gif_mode);
    io.vec(g.vu1_data); io.vec(g.vu1_code);
    io.pod(g.vif_cycle); io.pod(g.vif_mode); io.pod(g.vif_mask); io.pod(g.vif_mark); io.pod(g.vif_code); io.pod(g.vif_num);
    io.pod(g.vif_base); io.pod(g.vif_ofst); io.pod(g.vif_tops); io.pod(g.vif_top); io.pod(g.vif_itop); io.pod(g.vif_itops);
    io.pod(g.vif_dbf); io.raw(g.vif_row, sizeof g.vif_row); io.raw(g.vif_col, sizeof g.vif_col); io.pod(g.mskpath3);
    io.raw(g.fifo_lo, sizeof g.fifo_lo);
    g.capture_private_io(io);
    Vu1& v = g.vu1;
    io.raw(v.vf, sizeof v.vf); io.raw(v.vi, sizeof v.vi); io.raw(v.acc, sizeof v.acc);
    io.pod(v.q); io.pod(v.p); io.pod(v.i); io.pod(v.r); io.pod(v.status); io.pod(v.mac); io.pod(v.clip); io.pod(v.pc);
    pending_io(io, v.pending); io.pod(v.tick); io.pod(v.clip_shadow); io.pod(v.q_next); io.pod(v.q_ready); io.pod(v.q_pending);
}
}  // namespace

template <class IO> void Gs::capture_private_io(IO& io) {
    io.pod(vif_cmd); io.pod(vif_left); io.pod(vif_addr); io.vec(vif_buf);
}

// Savestates: the capture state plus VU0 micro mode / VIF0 (not needed to replay graphics).
template <class IO> static void full_state_io(Gs& g, IO& io) {
    state_io(g, io);
    io.vec(g.vu0_code);
    io.pod(g.vu0_micro.pc); pending_io(io, g.vu0_micro.pending); io.pod(g.vu0_micro.tick);
    io.pod(g.vu0_micro.q_next); io.pod(g.vu0_micro.q_ready); io.pod(g.vu0_micro.q_pending);
    Gs::Vif0& v = g.vif0;
    io.pod(v.cycle); io.pod(v.mode); io.pod(v.mask); io.pod(v.mark); io.pod(v.code); io.pod(v.num); io.pod(v.itop); io.pod(v.itops);
    io.raw(v.row, sizeof v.row); io.raw(v.col, sizeof v.col); io.pod(v.cmd); io.pod(v.left); io.pod(v.addr); io.vec(v.buf);
    io.pod(g.frames_displayed);
}
void gs_state_save(Gs& g, Writer& w) { g.gs_sync(); full_state_io(g, w); }
bool gs_state_load(Gs& g, Reader& r) {
    g.gs_sync();
    full_state_io(g, r);
    g.state_loaded();
    g.vu1.attach(g.vu1_code.data(), (uint32_t)g.vu1_code.size(), g.vu1_data.data(), (uint32_t)g.vu1_data.size(), false);
    g.vu0_micro.attach(g.vu0_code.data(), (uint32_t)g.vu0_code.size(), g.emu.vu0.mem, (uint32_t)sizeof g.emu.vu0.mem, true);
    return r.ok;
}

bool Gs::capture_start(const std::string& path, uint32_t vblanks) {
    if (cap) return false;
    gs_sync();
    cap = std::fopen(path.c_str(), "wb");
    if (!cap) return false;
    Writer w{cap};
    w.raw("MGOGSCAP", 8);
    w.pod(CAP_VERSION);
    state_io(*this, w);
    cap_vblanks_left = vblanks ? vblanks : 1;
    cap_path = path;
    return true;
}

void Gs::capture_record(uint8_t type, const void* data, uint32_t bytes) {
    if (!cap) return;
    std::fwrite(&type, 1, 1, cap);
    std::fwrite(&bytes, 4, 1, cap);
    if (bytes) std::fwrite(data, 1, bytes, cap);
    if (type == 4 && --cap_vblanks_left == 0) {
        std::fclose(cap);
        cap = nullptr;
        std::printf("capture written: %s\n", cap_path.c_str());
        std::fflush(stdout);
    }
}

int gs_replay(Gs& g, const std::string& path, const std::string& out_dir) {
    g.vu_stop_thread();    // (the replay feeds gif_qword / vif1_words itself, in file order)
    g.gif_stop_thread();
    FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) { std::fprintf(stderr, "cannot open %s\n", path.c_str()); return 1; }
    Reader r{f};
    char magic[8];
    uint32_t version = 0;
    r.raw(magic, 8);
    r.pod(version);
    if (!r.ok || std::memcmp(magic, "MGOGSCAP", 8) != 0 || version != CAP_VERSION) {
        std::fprintf(stderr, "%s: not a graphics capture (or another version)\n", path.c_str());
        std::fclose(f);
        return 1;
    }
    state_io(g, r);
    g.state_loaded();
    if (const char* dump = std::getenv("MGO_DUMP_VU1")) {   // debugging: VU1 code + data at the capture start
        if (FILE* o = std::fopen(dump, "wb")) {
            std::fwrite(g.vu1_code.data(), 1, g.vu1_code.size(), o);
            std::fwrite(g.vu1_data.data(), 1, g.vu1_data.size(), o);
            std::fclose(o);
        }
    }
    if (!r.ok) { std::fprintf(stderr, "%s: truncated state\n", path.c_str()); std::fclose(f); return 1; }
    uint32_t frames = 0;
    std::vector<uint8_t> buf;
    for (;;) {
        uint8_t type;
        uint32_t bytes;
        if (std::fread(&type, 1, 1, f) != 1 || std::fread(&bytes, 4, 1, f) != 1) break;
        buf.resize(bytes);
        if (bytes && std::fread(buf.data(), 1, bytes, f) != bytes) break;
        switch (type) {
            case 1: g.vif1_words(buf.data(), bytes); break;
            case 2: for (uint32_t k = 0; k + 16 <= bytes; k += 16) g.gif_qword(2, buf.data() + k); break;
            case 3: {
                uint32_t addr; uint64_t v;
                std::memcpy(&addr, buf.data(), 4);
                std::memcpy(&v, buf.data() + 4, 8);
                g.hw_write(addr, v);
                break;
            }
            case 4: {
                g.vblank();
                char name[64];
                std::snprintf(name, sizeof name, "/replay_%03u.png", ++frames);
                if (!out_dir.empty()) g.screenshot(out_dir + name);
                break;
            }
        }
    }
    std::fclose(f);
    g.gs_sync();
    if (const char* v = std::getenv("MGO_VRAM_PNG")) g.vram_png(v);   // debugging: all of GS memory at the end
    std::printf("replayed %u frames from %s (%llu triangles, %llu sprites, %llu pixels drawn)\n", frames, path.c_str(),
                (unsigned long long)g.triangles_drawn, (unsigned long long)g.sprites_drawn, (unsigned long long)g.pixels_drawn);
    return 0;
}
