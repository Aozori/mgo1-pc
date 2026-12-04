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
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <thread>
#include <map>
#include <string>
#include <unordered_map>
#include <vector>

#include "spsc_ring.h"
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

struct GsGpu;

struct Gs {
    Emu& emu;
    explicit Gs(Emu& e);
    ~Gs();
    // Vulkan renderer (gs_gpu.cpp): MGO_GS_GPU=1 draws on the GPU, 2 draws with both and compares.
    GsGpu* gpu = nullptr;
    int gpu_mode = 0;
    static inline bool prefer_gpu = false;   // without MGO_GS_GPU: use Vulkan when available (set for the live window)
    static inline float hud_squeeze = 0;     // widescreen: the 2D HUD narrowed toward the centre by this (0: off)
    uint32_t hud_tag = 0;                    // widescreen: where the 2D element being drawn belongs (hud.h)
    uint64_t gpu_syncs = 0, gpu_diff_words = 0, gpu_diff_syncs = 0;   // (mode 2)
    friend struct ::GsGpu;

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
    static uint32_t block_of(uint32_t bp, uint32_t bw, uint32_t psm, uint32_t x, uint32_t y);   // 256-byte block (0..16383) of a pixel
    static uint32_t column_of(uint32_t bp, uint32_t bw, uint32_t psm, uint32_t x, uint32_t y);  // 64-byte column (0..65535)
    void write_pixel(uint32_t bp, uint32_t bw, uint32_t psm, uint32_t x, uint32_t y, uint32_t v);
    struct Trx {
        bool active = false;
        uint32_t bp = 0, bw = 0, psm = 0, x0 = 0, y0 = 0, w = 0, h = 0, x = 0, y = 0;
        std::vector<uint8_t> pend;   // bytes not yet consumed (24-bit pixels straddle qwords)
    } trx;
    void trx_start(uint32_t dir);         // TRXDIR written: queue the transfer
    struct Raster;
    void trx_start_exec(uint32_t dir, uint64_t bb, uint64_t pos, uint64_t rr, Raster& rs);
    void trx_qword(const uint8_t* q, size_t n, Raster& rs);   // (drawing thread) IMAGE data (whole qwords) into VRAM (this worker's rows)
    // f: the fog coefficient (XYZF2/XYZF3 bits 56-63, else the FOG register's; 255 = no fog).
    // (Savestates keep the fields before it, in this order: gs_capture.cpp vertex_io.)
    struct Vertex { int32_t x = 0, y = 0; uint32_t z = 0, r = 0, g = 0, b = 0, a = 0; float s = 0, t = 0, q = 1, u = 0, v = 0; uint32_t f = 255; };
    // Per drawing worker: which rows it owns (8-row bands, band % nbands), the depth
    // of the pixel being shaded, and its pixel count (merged in gs_sync).
    // Per drawing worker. Band 0 (and the single-thread path) keeps its host->local
    // transfer cursor in `trx` above; the others follow the same data in `tx`.
    struct RastStat { uint64_t cycles = 0, pixels = 0, cmds = 0; };
    struct alignas(64) Raster {
        int band = 0, nbands = 1; uint32_t z = 0; uint64_t pixels = 0; Trx tx;
        uint32_t pal[16] = {};                          // 4-bit CLUT of the current primitive (fast path)
        std::unordered_map<uint64_t, RastStat> stats;   // MGO_GS_STATS: time per draw mode
    };
    Trx& trx_of(Raster& rs) { return rs.band == 0 ? trx : rs.tx; }
    static bool owns_row(const Raster& r, int y) { return r.nbands == 1 || ((y >> 3) % r.nbands) == r.band; }
    Vertex verts[3], fan0;
    // vring tags of verts / fan0: 1 + the vring sequence number holding a copy, 0 none
    // (a strip's shared vertices are copied into the ring once).
    uint64_t vtag[3] = {}, fan_tag = 0;
    uint32_t nverts = 0, last_xyz_reg = 0x05;
    uint32_t ctx() const { return ((uint32_t)reg[0x00] >> 9) & 1; }
    void vertex_kick(bool draw);
    void prim_reset();
    // Register state a primitive draws with, decoded once per primitive (the
    // registers can't change in the middle of one) instead of once per pixel.
    struct DrawCtx {
        int scax0, scax1, scay0, scay1;
        bool ate; uint32_t atst, aref, afail;
        bool zte; uint32_t ztst;
        uint32_t fbp, fbw, psm, fbmsk; bool fb16;
        uint32_t zbp, zpsm, zmax; bool zwrite;
        bool abe; uint32_t sa, sb, sc, sd, fix;
        bool tme, fst; uint32_t tbp, tbw, tpsm, tw, th, wms, wmt, cbp, cpsm, csa, tfx, tcc; bool four; uint64_t texa;
        uint32_t minu, maxu, minv, maxv;   // CLAMP region (REGION_CLAMP bounds; REGION_REPEAT mask / fixed bits)
        bool linear;                       // TEX1: bilinear filtering for this primitive (else nearest)
        uint32_t prim; int ofx16, ofy16; bool gouraud; float twf, thf;   // PRIM, XYOFFSET (12.4), texture size for STQ
        bool fge; uint32_t fogcol;         // PRIM.FGE: fog, towards FOGCOL (0x00BBGGRR)
        uint32_t dbg_path, dbg_prog; uint64_t dbg_run;                   // where the primitive came from (traces)
    };
    DrawCtx draw_ctx() const;
    // Texel coordinate by CLAMP wrap mode: 0 repeat, 1 clamp, 2 region clamp to
    // [mn, mx], 3 region repeat (c & mn) | mx (games use it to pick bytes/columns,
    // e.g. reading one channel of the frame buffer through an 8-bit view).
    static uint32_t wrap_tex(int c, uint32_t size, uint32_t mode, uint32_t mn, uint32_t mx) {
        switch (mode) {
            case 0: return (uint32_t)c & (size - 1);
            case 1: return (uint32_t)(c < 0 ? 0 : c > (int)size - 1 ? (int)size - 1 : c);
            case 2: return (uint32_t)(c < (int)mn ? (int)mn : c > (int)mx ? (int)mx : c);
            default: return (((uint32_t)c & mn) | mx) & 1023;
        }
    }
    // draw_ctx() of the last primitive, kept until a register other than vertex data is written.
    DrawCtx dctx_cache{};
    bool dctx_dirty = true;
    uint32_t sample_texture(const DrawCtx& d, float u, float v) const;
    uint32_t texel(const DrawCtx& d, uint32_t x, uint32_t y) const;   // RGBA of the texel at (wrapped) x, y
    void tex_coords(const DrawCtx& d, const Vertex& v, float& u, float& t) const;
    // Triangle texturing as the GS does it: S, T and Q are interpolated across the
    // triangle and divided per pixel (perspective correct). Fills S*width, T*height
    // and Q per vertex and returns true; returns false (U/V in S/T, Q = 1, linear) for
    // FST, equal Q at all vertices (the same result) or Q of mixed sign.
    bool tex_stq(const DrawCtx& d, const Vertex* const v[3], float S[3], float T[3], float Q[3]) const;
    void shade(const DrawCtx& d, Raster& rs, int x, int y, float r, float g, float b, float a, float u, float v, float f);
    // Specialised shade + put_pixel for the common layouts (CT32/CT24 frame, Z32/Z24
    // depth) per texture kind, picked once per primitive; same results as shade().
    // pick_shade: the specialised kind for this primitive, or -1 for shade(); the
    // pixel loops are instantiated per kind (dispatch_shade) so it inlines.
    int pick_shade(const DrawCtx& d, Raster& rs) const;
    template <int TK> void shade_fast(const DrawCtx& d, Raster& rs, int x, int y, float r, float g, float b, float a, float u, float v, float f);
    template <class Body> void dispatch_shade(const DrawCtx& d, Raster& rs, int kind, Body&& body);
    void put_pixel(const DrawCtx& d, Raster& rs, int x, int y, uint32_t r, uint32_t g, uint32_t b, uint32_t a);
    void draw_point(const DrawCtx& d, Raster& rs, const Vertex& v);
    void draw_sprite(const DrawCtx& d, Raster& rs, const Vertex& a, const Vertex& b);
    void draw_triangle(const DrawCtx& d, Raster& rs, const Vertex& a, const Vertex& b, const Vertex& c);

    // --- drawing thread (gs_worker.cpp) ---
    struct GsCmd {
        uint8_t kind = 0;                 // 0 point, 1 sprite, 2 triangle, 3 transfer start, 4 transfer data, 5 barrier,
                                          // 6 window snapshot (Vulkan: the displayed frame into a slot, in drawing order)
        bool excl = false;                // run by worker 0 alone (whole primitive), not split into bands
        // Draws point at their context and vertices instead of carrying copies: threaded,
        // into the producer's context / vertex rings (cring / vring, kept until every
        // worker is past the command); otherwise at the caller's, as it runs at once.
        const DrawCtx* dp = nullptr;
        const Vertex* vp[3] = {};
        const DrawCtx& ctx() const { return *dp; }
        const Vertex& vtx(int i) const { return *vp[i]; }
        uint64_t bb = 0, pos = 0, rr = 0; // BITBLTBUF / TRXPOS / TRXREG at the TRXDIR write
        uint32_t dir = 0;
        std::vector<uint8_t> data;        // IMAGE qwords
    };
    // Texels a draw can sample: its vertices' coordinate range, wrapped as wrap_tex
    // maps it (the whole texture when it wraps), inclusive. False without TME.
    // The texels a textured primitive can sample, as runs [lo, hi] of columns and of rows
    // (after wrapping: region repeat picks scattered ones, which one bounding box would
    // merge with the ones in between). False if it isn't textured.
    using Runs = std::vector<std::pair<uint32_t, uint32_t>>;
    bool tex_read_runs(const GsCmd& c, Runs& us, Runs& vs) const;
    void gs_sync() const;                 // wait until every queued command has run (before reading VRAM)
    GsCmd& ring_slot() const;             // (threaded) the next queue slot to fill, once the workers are past it
    void ring_commit() const;             // (threaded) hand the filled slot to the workers
    void gpu_drain() const;               // Vulkan: wait until the GPU worker has pushed every queued command
    void drain_workers() const;           // (wait until every worker has run every queued command)
    void gs_publish() const;              // hand queued commands to the workers now
    // After loading a state: any open transfer continues on one worker (its cursor
    // is `trx`), and the cached DrawCtx is decoded again.
    void state_loaded();
    bool rast_stats = false;              // MGO_GS_STATS=1: time the drawing workers spend per draw mode (report)
    FILE* cmd_log = nullptr;              // MGO_CMD_LOG=file: every drawing command, one line each (debugging)
    // MGO_WATCH_PIXEL=bp:bw:psm:x:y (hex bp/psm): report every write to that pixel's 32-bit word
    // (single-threaded software drawing: MGO_GS_THREAD=0).
    int64_t watch_word = -1;
    uint64_t cmd_count = 0;
    const GsCmd* cur_cmd = nullptr;
    void watch_hit(uint32_t word, uint32_t v) const;
    void log_cmd(const GsCmd& c) const;
    // MGO_CMD_LOG_RANGE=lo-hi (blocks, hex): only commands that write there (uploads,
    // copies, frame writes, depth writes other than Z24), each line with its VBlank.
    bool log_ranged = false;
    uint32_t log_lo = 0, log_hi = 0x4000;
    mutable bool log_trx_on = true;
    void print_rast_stats() const;
    // ta/tb/tc: where the caller keeps a vertex's vring tag (see vtag), or null (always copied).
    void submit_draw(int kind, const Vertex& a, const Vertex& b, const Vertex& c,
                     uint64_t* ta = nullptr, uint64_t* tb = nullptr, uint64_t* tc = nullptr);
    void trx_data(const uint8_t* q);      // IMAGE qword from the GIF (staged, then queued)
    bool threaded = false;
    bool screenshot(const std::string& path) const;   // the displayed frame as PNG
    bool present_gpu(void* hwnd, int cw, int ch, const uint32_t* overlay = nullptr, int ow = 0, int oh = 0, int ox = 0, int oy = 0) const;
    bool snapshot_gpu(void* hwnd, int slot) const;   // the window's frame queue: the displayed frame into slot 0-2
    // (With the GPU worker the snapshot is a command it runs in order: no wait here; a show
    // waits only until that command ran.)
    mutable std::atomic<uint64_t> snaps_done{0};
    mutable std::atomic<bool> snap_failed{false};
    mutable uint64_t snaps_queued = 0, slot_seq[3] = {};
    mutable void* snap_hwnd = nullptr;
    bool show_gpu(void* hwnd, int cw, int ch, int slot, const uint32_t* overlay, int ow, int oh, int ox, int oy) const;   // Vulkan mode: show the displayed frame from the GPU (false: use display_frame)
    void display_frame(std::vector<uint32_t>& out, uint32_t& w, uint32_t& h) const;   // displayed frame, 0x00BBGGRR
    bool vram_png(const std::string& path) const;     // all of VRAM as a 1024x1024 CT32 PNG
    uint64_t local_copies = 0, trx_pixels = 0, pixels_drawn = 0, sprites_drawn = 0, triangles_drawn = 0;
    uint64_t fog_prims = 0;   // primitives with PRIM.FGE
    mutable uint64_t barriers = 0, excl_cmds = 0;   // drawing workers: hazard barriers, whole-primitive commands
    mutable uint64_t full_waits = 0, sync_waits = 0, ring_waits = 0;   // emulation thread waited: queue full, gs_sync, vertex / context entry
    int gs_workers() const { return nworkers; }

    // --- GIF ---
    GifPath path[3];                    // PATH1 (VU1), PATH2 (VIF1 DIRECT), PATH3 (GIF DMA / FIFO)
    void gif_qword(int p, const uint8_t* q);
    // XGKICK: PATH1 packets from VU memory (mem, quadword address and mask) until the end
    // of the packet with EOP (Vu1::xgkick; here so gif_qword inlines into the loop).
    void gif_kick(const uint8_t* mem, uint32_t addr, uint32_t qw_mask);
    void gs_write(uint32_t addr, uint64_t data);   // a GS general register write
    uint32_t gif_mode = 0;

    // --- GIF thread (gs_gif.cpp) ---
    // GIF data is decoded on a thread of its own: the emulation thread copies the qwords
    // of every path (PATH1 kicks, PATH2 DIRECT, PATH3 DMA / FIFO) into a ring, in order,
    // and only scans their tags for what the EE can see (SIGNAL / FINISH / LABEL, applied
    // right there as before); the GIF thread runs gif_qword on them (register writes,
    // vertices, drawing commands, transfers), so it is the command ring's only producer.
    // Whatever reads GS state from the emulation thread (sync, display, savestates, the
    // report) first waits until the GIF thread has decoded everything queued (gif_drain).
    // On with the drawing workers; MGO_GIF_THREAD=0 decodes inline as before.
    bool gif_async = false;
    void gif_put(int p, const uint8_t* q, size_t nqw);   // (emulation thread) qwords for path p
    void gif_drain() const;                              // (emulation thread) wait until decoded
    static inline thread_local bool gif_thread_flag = false;   // (set on the GIF thread)
    bool gif_here() const { return gif_thread_flag; }    // running on the GIF thread
    void gif_stop_thread();                              // (decode inline from now on: replay)
    uint64_t gif_full_waits = 0, gif_drains = 0, gif_entries = 0;
    mutable uint64_t gif_wakes = 0;

    // --- VU1 thread (gs_vu.cpp) ---
    // VU1 runs on a thread of its own too. The emulation thread keeps the VIF1 parser
    // (registers, interrupt bits, TOP / ITOP double buffering, MSCAL bookkeeping) and the
    // tag scan of PATH2 / PATH3 data, and queues what changes VU1 or reaches the GIF:
    // UNPACK (with the settings it uses and its data), MPG, ROW / COL words, MSCAL (with
    // TOP / ITOP), PATH2 / PATH3 qwords, path resets, window snapshots. The VU1 thread runs
    // them in order (unpacking, VU1 programs, their XGKICKs) and is the GIF ring's only
    // producer. Exact as long as VU1's own output (PATH1) writes no SIGNAL / FINISH /
    // LABEL, which the EE would see (checked: never in this game; reported if it happens)
    // and the EE reads VU1 memory or ROW / COL only after waiting for the thread
    // (hw_read does). With the GIF thread; MGO_VU1_THREAD=0 runs VU1 on the emulation thread.
    bool vu_async = false;
    static inline thread_local bool vu_thread_flag = false;
    bool vu_here() const { return vu_thread_flag; }
    bool vu_route() const { return vu_async && !cap && !vu_thread_flag; }   // (emulation thread: queue it)
    void vu_drain() const;                               // wait until the VU1 thread has done everything queued
    void vu_stop_thread();                               // (run VU1 inline from now on: replay)
    uint32_t vu1_top = 0, vu1_itop = 0;                  // what XTOP / XITOP read: VIF1 TOP / ITOP at the program's MSCAL
    uint64_t vu_path1_events = 0;                        // SIGNAL / FINISH / LABEL in VU1 output (not supported threaded)
    mutable SpscRing vq;                                 // the VU1 thread's queue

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
    uint64_t game_frames = 0, last_dispfb = ~0ull;   // frames the game showed (display buffer flips; the overlay's FPS)
    std::array<uint64_t, 0x61> vif_cmds{};      // VIF command -> count (0x60: UNPACK)
    std::array<uint64_t, 0x64> gs_writes{};     // GS register -> count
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
    static constexpr uint64_t RING_SIZE = 32768;   // (bursts of whole-primitive commands, e.g. thermal goggles: a small queue stalls the emulation thread)
    static constexpr int MAX_WORKERS = 16;
    struct alignas(64) Tail { std::atomic<uint64_t> v{0}; };
    mutable std::vector<GsCmd> ring;
    mutable std::atomic<uint64_t> head{0};
    mutable Tail tails[MAX_WORKERS];
    mutable std::atomic<uint64_t> barrier_arrive{0};
    mutable Raster rasters[MAX_WORKERS];
    int nworkers = 0;
    static constexpr size_t TRX_STAGE = 64 * 1024;
    mutable std::vector<uint8_t> trx_stage = std::vector<uint8_t>(TRX_STAGE);   // IMAGE qwords not yet queued (trx_len bytes)
    mutable size_t trx_len = 0;
    mutable std::mutex wake_mtx;
    mutable std::condition_variable wake_cv;
    mutable std::atomic<int> sleepers{0};
    mutable std::atomic<bool> wake_sent{false};
    std::atomic<bool> stop_worker{false};
    std::vector<std::thread> workers;
    void gs_start_worker();
    void gs_stop_worker();
    void worker_loop(int k);
    void submit(GsCmd&& c) const;
    void flush_stage() const;
    void exec(GsCmd& c, Raster& rs);
    void exec_cmd(GsCmd& c, Raster& rs);
    uint64_t min_tail() const;

    // Hazards between workers, tracked per 8 KB VRAM page since the last barrier:
    // which layout last wrote a page (frame/Z buffer base, width and format, or a
    // whole-primitive command) and whether a texture/CLUT/copy source read it.
    // A command that reads a page written since the barrier, writes a page read
    // since then, or writes it with another layout gets a barrier first.
    struct PageSpan { uint32_t first = 0, count = 0; };
    mutable uint32_t pg_epoch = 1, pg_wr[512]{}, pg_rd[512]{}, pg_owner[512]{};
    mutable uint32_t excl_ids = 0;
    uint32_t last_key[13]{}, last_key_epoch = 0; bool last_key_excl = false;   // buffers of the previous primitive
    mutable uint64_t trx_left_bytes = 0;            // IMAGE bytes the open host->local transfer still expects
    mutable PageSpan trx_span{};
    mutable uint32_t trx_owner = 0;
    mutable bool trx_banded = false;                // IMAGE data goes to every worker (each writes its rows)
    mutable uint64_t tail_seen = 0;                 // a recent min_tail() (producer side)
    mutable uint64_t head_local = 0;                // next ring slot (producer side); `head` is what workers see
    // Contexts and vertices queued draws point at (threaded). A draw only reuses an entry
    // less than half a ring old when it was built (else copies it again), so an entry
    // n - SIZE can be overwritten once the oldest command still queued was built at
    // sequence > n - SIZE/2 (ring_vfloor / ring_cfloor: per ring slot, the sequence numbers
    // when it was built; producer side only).
    static constexpr uint64_t VRING = 1 << 18, CRING = 1 << 14;   // (VRING / 2 >= 3 vertices per queued command; contexts change often too)
    std::vector<Vertex> vring;
    std::vector<DrawCtx> cring;
    mutable std::vector<uint64_t> ring_vfloor, ring_cfloor;
    mutable uint64_t vseq = 0, cseq = 0, vlimit = 0, climit = 0;
    mutable uint64_t v_floor = ~0ull, c_floor = ~0ull;   // the draw being built: its sequence numbers at the start
    uint64_t ctag = 0;                              // 1 + the cring entry holding dctx_cache (with the dbg fields), 0 none
    const Vertex* vring_ref(const Vertex& v, uint64_t* tag);
    const DrawCtx* cring_ref();
    void ring_room(uint64_t n, uint64_t floor, uint64_t size, uint64_t& limit, const std::vector<uint64_t>& floors) const;
    static PageSpan page_span(uint32_t base_block, uint32_t bw, uint32_t psm, uint32_t xmax, uint32_t ymax);
    void hazard_reset() const;
    void barrier() const;
    bool span_conflicts(PageSpan s, uint32_t owner, bool write) const;
    void span_mark(PageSpan s, uint32_t owner, bool write) const;

    // VIF command in progress: data words still expected for it.
    uint32_t vif_cmd = 0, vif_left = 0;         // words of data left for the current command
    uint32_t vif_addr = 0;                      // UNPACK destination (qwords) / MPG destination (bytes)
    std::vector<uint8_t> vif_buf;               // UNPACK element assembly / DIRECT qword assembly
    void vif_start(uint32_t code);
    void vif_data_word(uint32_t w);
    void vif_unpack_flush(bool final);
    void vif_unpack(const uint8_t* data, size_t bytes);   // UNPACK of the current command from data (bytes past it read as 0)
    void vif_msc(uint32_t addr_bytes);

    // GIF thread (gs_gif.cpp). The ring holds entries of a 32-byte header and a payload:
    // qwords for a path, a window snapshot, a path reset.
    static constexpr size_t GIF_RING = 16u << 20;
    std::vector<uint8_t> gring;
    std::atomic<uint64_t> g_head{0};              // bytes queued (producer)
    mutable std::atomic<uint64_t> g_tail{0};      // bytes decoded (GIF thread)
    uint64_t g_head_local = 0;
    std::thread gif_thread;
    mutable std::mutex gif_mtx;
    mutable std::condition_variable gif_cv;
    mutable std::atomic<bool> gif_sleeping{false}, gif_wake_sent{false};
    std::atomic<bool> gif_stop{false};
    GifPath scan_path[3];                         // the paths as the emulation thread has scanned them
    bool scan_ad[3]{};                            // the current PACKED packet has an A+D register
    uint32_t gif_prog = 0; uint64_t gif_run = 0;  // (GIF thread) the VU1 program / run the data came from (traces)
    void gif_start();
    void gif_loop();
    void gif_wake() const;
    uint8_t* gif_reserve(size_t bytes);           // room for one entry (waits for the GIF thread)
    void gif_commit(size_t bytes);
    size_t gif_scan(int p, const uint8_t* q, size_t n, bool kick, bool& done);
    void gif_copy(int p, const uint8_t* q, size_t nqw, bool reset = false);   // queue qwords already scanned (reset: path p starts afresh)
    void gif_visible(uint32_t addr, uint64_t data);
    void gif_reset_paths();                       // CSR.RESET / GIF_CTRL.RST
    void snapshot_cmd(const uint32_t disp[7], int slot) const;
    void gif_reset_entry();                       // the GIF ring's part of a path reset
    // VU1 thread (gs_vu.cpp).
    enum : uint32_t { V_UNPACK = 1, V_MPG, V_ROWCOL, V_MSC, V_GIF, V_GIFRESET, V_SNAP };   // queued actions
    std::thread vu_thread;
    void vu_start();
    void vu_loop();
    void vu_send(uint32_t type, const uint32_t (&f)[6], const void* payload, size_t bytes) const;
    struct UnpackArgs { uint32_t cmd, code, addr, num, cycle, mode, mask; };
    void vif_unpack_exec(const UnpackArgs& u, const uint8_t* data, size_t bytes);
    void vu_msc_run(uint32_t addr_bytes, uint32_t top, uint32_t itop);
    void vif_mpg_flush();                         // (queued) the MPG words collected in vif_buf so far
    uint32_t mpg_addr = 0;                        // (queued) where they go
    uint32_t src_prog() const { return gif_async ? gif_prog : last_mscal; }
    uint64_t src_run() const { return gif_async ? gif_run : vu1.programs; }
};

// Replay a capture (gs_capture.cpp); writes replay_NNN.png per VBlank into out_dir.
int gs_replay(Gs& g, const std::string& path, const std::string& out_dir);
// Savestate parts (gs_capture.cpp).
void gs_state_save(Gs& g, Writer& w);
bool gs_state_load(Gs& g, Reader& r);
