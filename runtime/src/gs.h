// Graphics front end: VIF1, the GIF and the GS register file.
//
// Data arrives from DMA (VIF1 channel 1, GIF channel 2) or from the FIFOs
// (VIF1 0x10005000, GIF 0x10006000). Nothing is drawn yet; the module keeps the
// state a renderer will need and the parts the game synchronises on:
//
//   VIF1   command stream (STCYCL/OFFSET/BASE/ITOP/STMOD/MSKPATH3/MARK/FLUSH*/
//          MSCAL/MSCALF/MSCNT/STMASK/STROW/STCOL/MPG/DIRECT/DIRECTHL/UNPACK) into
//          VU1 data memory (16 KB) and micro memory (16 KB), with the TOPS/TOP
//          double buffering. DIRECT/DIRECTHL data goes to the GIF (PATH2).
//          MSCAL/MSCNT would start a VU1 microprogram, which is not run yet
//          (those programs send most drawing over PATH1 with XGKICK).
//   GIF    tags (PACKED / REGLIST / IMAGE) decoded into GS register writes.
//   GS     general registers (0x00-0x63) stored; SIGNAL / FINISH / LABEL update
//          SIGLBLID and the CSR events. Privileged registers at 0x12000000
//          (PMODE ... BGCOLOR, CSR 0x12001000, IMR 0x12001010, SIGLBLID
//          0x12001080). An event whose IMR bit is clear raises INTC cause 0.
//          VSync (CSR bit 3) is raised at every VBlank start; FIELD (bit 13)
//          toggles per field.
#pragma once
#include <array>
#include <cstdint>
#include <cstdio>
#include <map>
#include <string>
#include <vector>

#include "vu1.h"

struct Emu;
struct Writer;
struct Reader;

struct GifPath {
    bool in_packet = false;
    uint32_t nloop = 0, nreg = 0, flg = 0, reg = 0;   // loops left, regs per loop, format, current reg index
    bool eop = false;
    uint64_t regs = 0;                                // 16 x 4-bit register descriptors
    uint64_t q_lo = 0;                                // REGLIST: pending low half
    bool q_half = false;
};

struct Gs {
    Emu& emu;
    explicit Gs(Emu& e);

    // --- GS ---
    std::array<uint64_t, 0x64> reg{};   // general registers (A+D addresses)
    uint64_t priv[16]{};                // 0x12000000 + n*0x10: PMODE .. BGCOLOR
    uint64_t csr = 0;                   // event bits 0 SIGNAL, 1 FINISH, 2 HSINT, 3 VSINT, 4 EDWINT; 13 FIELD
    uint64_t imr = 0x7F00;              // 8 SIGMSK, 9 FINISHMSK, 10 HSMSK, 11 VSMSK, 12 EDWMSK (1 = masked)
    uint64_t siglblid = 0;              // SIGID (low 32) / LBLID (high 32)
    uint64_t rgbaq = 0;                 // packed RGBAQ assembly (Q from ST)
    void vblank();                      // VSINT + FIELD toggle (called at VBlank start)
    std::string shot_dir;               // --shots: write the displayed frame every shot_every VBlanks
    uint32_t shot_every = 0;
    void event(uint32_t bit);           // set a CSR event; raise the GS interrupt if unmasked

    // --- local memory, transfers, rasterizer (gs_mem.cpp) ---
    std::vector<uint32_t> vram = std::vector<uint32_t>(1024 * 1024, 0);   // 4 MB
    uint32_t read_pixel(uint32_t bp, uint32_t bw, uint32_t psm, uint32_t x, uint32_t y) const;
    void write_pixel(uint32_t bp, uint32_t bw, uint32_t psm, uint32_t x, uint32_t y, uint32_t v);
    struct Trx {
        bool active = false;
        uint32_t bp = 0, bw = 0, psm = 0, x0 = 0, y0 = 0, w = 0, h = 0, x = 0, y = 0;
        std::vector<uint8_t> pend;   // bytes not yet consumed (24-bit pixels straddle qwords)
    } trx;
    void trx_start(uint32_t dir);
    void trx_qword(const uint8_t* q);
    struct Vertex { int32_t x = 0, y = 0; uint32_t z = 0, r = 0, g = 0, b = 0, a = 0; float s = 0, t = 0, q = 1, u = 0, v = 0; };
    uint32_t pix_z = 0;                 // depth of the pixel being shaded (set by the draw loops)
    Vertex verts[3], fan0;
    uint32_t nverts = 0, last_xyz_reg = 0x05;
    uint32_t ctx() const { return ((uint32_t)reg[0x00] >> 9) & 1; }
    void vertex_kick(bool draw);
    void prim_reset();
    uint32_t sample_texture(float u, float v) const;
    void tex_coords(const Vertex& v, float& u, float& t) const;
    void shade(int x, int y, float r, float g, float b, float a, float u, float v);
    void put_pixel(int x, int y, uint32_t r, uint32_t g, uint32_t b, uint32_t a);
    void draw_point(const Vertex& v);
    void draw_sprite(const Vertex& a, const Vertex& b);
    void draw_triangle(const Vertex& a, const Vertex& b, const Vertex& c);
    bool screenshot(const std::string& path) const;   // the displayed frame as PNG
    void display_frame(std::vector<uint32_t>& out, uint32_t& w, uint32_t& h) const;   // displayed frame, 0x00BBGGRR
    bool vram_png(const std::string& path) const;     // all of VRAM as a 1024x1024 CT32 PNG
    uint64_t local_copies = 0, trx_pixels = 0, pixels_drawn = 0, sprites_drawn = 0, triangles_drawn = 0;

    // --- GIF ---
    GifPath path[3];                    // PATH1 (VU1), PATH2 (VIF1 DIRECT), PATH3 (GIF DMA / FIFO)
    void gif_qword(int p, const uint8_t* q);
    void gs_write(uint32_t addr, uint64_t data);   // a GS general register write
    uint32_t gif_mode = 0;

    // --- VIF1 ---
    std::vector<uint8_t> vu1_data = std::vector<uint8_t>(16 * 1024, 0);
    std::vector<uint8_t> vu1_code = std::vector<uint8_t>(16 * 1024, 0);
    uint32_t vif_cycle = 0, vif_mode = 0, vif_mask = 0, vif_mark = 0, vif_code = 0, vif_num = 0, vif_err = 0;
    uint32_t vif_base = 0, vif_ofst = 0, vif_tops = 0, vif_top = 0, vif_itop = 0, vif_itops = 0;
    bool vif_dbf = false;
    uint32_t vif_row[4]{}, vif_col[4]{};
    bool mskpath3 = false;
    void vif1_words(const uint8_t* data, size_t bytes);   // DMA / FIFO data (multiple of 4 bytes)
    Vu1 vu1{*this};                     // runs what MSCAL/MSCALF/MSCNT start

    // --- VU0 micro mode + VIF0 (gs_vif0.cpp) ---
    // VU0 runs microprograms that VIF0 uploads (MPG) or the EE starts with
    // VCALLMS/VCALLMSR; its registers are the EE's COP2 registers (emu.vu0) and
    // its data memory is emu.vu0.mem. Programs run to their E-bit at once.
    std::vector<uint8_t> vu0_code = std::vector<uint8_t>(4 * 1024, 0);
    Vu1 vu0_micro{*this};               // attached to VU0's memories in the constructor
    void vu0_run(uint32_t start_bytes); // copies emu.vu0 registers in, runs, copies them back
    void vif0_words(const uint8_t* data, size_t bytes);
    uint64_t vu0_programs = 0, vif0_unpack_qwords = 0, vif0_mpg_bytes = 0, vif0_errors = 0;
    struct Vif0 {
        uint32_t cycle = 0, mode = 0, mask = 0, mark = 0, code = 0, num = 0, itop = 0, itops = 0;
        uint32_t row[4]{}, col[4]{};
        uint32_t cmd = 0, left = 0, addr = 0;
        std::vector<uint8_t> buf;
    } vif0;

    // FIFOs (128-bit stores arrive as two 64-bit writes)
    uint64_t fifo_lo[3]{};              // [0] VIF1, [1] GIF, [2] VIF0
    bool hw_read(uint32_t phys, uint64_t& v);
    bool hw_write(uint32_t phys, uint64_t v);

    // --- statistics ---
    uint64_t gif_tags[3]{}, gif_qwords[3]{}, image_qwords = 0, vertex_kicks = 0, finish_events = 0, signal_events = 0;
    uint64_t vif_unpack_qwords = 0, vif_mpg_bytes = 0, vif_direct_qwords = 0, vif_mscal = 0, frames_displayed = 0;
    std::map<uint32_t, uint64_t> vif_cmds;      // VIF command -> count
    std::map<uint32_t, uint64_t> gs_writes;     // GS register -> count
    std::map<uint32_t, uint64_t> mscal_addrs;   // microprogram start (bytes) -> count
    uint64_t trace_trx = 0;
    bool trace = false;                         // log the first transfers

    // --- capture / replay (gs_capture.cpp) ---
    std::FILE* cap = nullptr;                   // open while a capture is being written
    uint32_t cap_vblanks_left = 0;
    std::string cap_path;
    bool capture_start(const std::string& path, uint32_t vblanks);   // snapshot now, record the next N VBlanks
    void capture_record(uint8_t type, const void* data, uint32_t bytes);
    template <class IO> void capture_private_io(IO& io);
    uint32_t prim_log = 0, prim_logged = 0;     // replay: print the first N triangles
    uint32_t cur_path = 0, last_mscal = 0;      // which GIF path / VU1 program the current data came from
    uint32_t skip_source = 0;                   // replay: skip drawing from this source_id() (debugging)
    uint32_t source_id() const { return cur_path == 1 ? 0x10000 | last_mscal : cur_path << 24; }   // path1: program; path2/3: 0x2000000/0x3000000

  private:
    // VIF command in progress: data words still expected for it.
    uint32_t vif_cmd = 0, vif_left = 0;         // words of data left for the current command
    uint32_t vif_addr = 0;                      // UNPACK destination (qwords) / MPG destination (bytes)
    std::vector<uint8_t> vif_buf;               // UNPACK element assembly / DIRECT qword assembly
    void vif_start(uint32_t code);
    void vif_data_word(uint32_t w);
    void vif_unpack_flush(bool final);
    void vif_msc(uint32_t addr_bytes);
};

// Replay a capture (gs_capture.cpp); writes replay_NNN.png per VBlank into out_dir.
int gs_replay(Gs& g, const std::string& path, const std::string& out_dir);
// Savestate parts (gs_capture.cpp).
void gs_state_save(Gs& g, Writer& w);
bool gs_state_load(Gs& g, Reader& r);
