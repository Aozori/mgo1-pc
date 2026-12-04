// GS drawing on worker threads.
//
// The emulation thread decodes GIF data and GS register writes as before, but
// drawing and VRAM transfers become commands: each primitive carries a copy of
// the register state it draws with (DrawCtx) and its vertices; image uploads
// and local copies carry their transfer registers and data. Commands go into
// one ring that every worker reads in order.
//
// Primitives are split by rows: worker k draws only the 8-row bands with
// (y / 8) % N == k, so each pixel of a frame or Z buffer is always touched by
// the same worker, in command order, and blending/depth come out exactly as
// with one thread. Transfers, and primitives whose texture or Z buffer overlaps
// their own frame buffer, run on worker 0 alone ("exclusive").
//
// What one worker writes, another may read later (render-to-texture, a texture
// uploaded while other workers are still drawing, a buffer reused with another
// layout). The producer tracks, per 8 KB VRAM page since the last barrier, who
// wrote it and whether it was read as a texture/CLUT/copy source; a command that
// would cross another worker's work gets a barrier first (every worker waits
// until all have finished everything before it). So the result in VRAM is the
// same as drawing immediately on one thread.
//
// Anything that reads VRAM or worker state from the emulation thread (display,
// screenshots, captures, savestates, the report) calls gs_sync() first, which
// waits until every worker has run every queued command.
//
// MGO_GS_THREAD=0 runs every command immediately on the emulation thread (A/B);
// MGO_GS_THREADS=N picks the number of workers.
#include <algorithm>
#include <cmath>
#include <chrono>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <intrin.h>

#include "gs.h"
#include "hud.h"
#include "gs_gpu.h"
#include "gs_psm.h"
#include "profiler.h"

void Gs::gs_start_worker() {
    const char* env = std::getenv("MGO_GS_THREAD");
    threaded = !(env && env[0] == '0');
    rast_stats = std::getenv("MGO_GS_STATS") != nullptr;
    if (const char* lg = std::getenv("MGO_CMD_LOG")) cmd_log = std::fopen(lg, "w");
    if (const char* r = std::getenv("MGO_CMD_LOG_RANGE")) {
        unsigned lo = 0, hi = 0;
        if (std::sscanf(r, "%x-%x", &lo, &hi) == 2 && hi > lo) { log_ranged = true; log_lo = lo; log_hi = hi; }
    }
    if (const char* wp = std::getenv("MGO_WATCH_PIXEL")) {   // bp:bw:psm:x:y
        unsigned bp = 0, bw = 0, psm = 0, x = 0, y = 0;
        if (std::sscanf(wp, "%x:%u:%x:%u:%u", &bp, &bw, &psm, &x, &y) == 5) {
            std::vector<uint32_t> keep = vram;
            uint32_t probe = 0;
            // (the word address of that pixel, found by writing it once)
            watch_word = -2;
            std::fill(vram.begin(), vram.end(), 0u);
            write_pixel(bp, bw, psm, x, y, 0xFFFFFFFFu);
            for (size_t i = 0; i < vram.size(); i++) if (vram[i]) { probe = (uint32_t)i; break; }
            vram = keep;
            watch_word = probe;
            std::printf("[watch] pixel (%u,%u) of %X/%u/%X is word 0x%05X\n", x, y, bp, bw, psm, probe);
        }
    }
    rasters[0] = Raster{};
    const char* g = std::getenv("MGO_GS_GPU");
    if (g ? g[0] != '0' : prefer_gpu) {
        std::string info;
        gpu = gs_gpu_create(*this, info);
        if (gpu) {
            gpu_mode = g && g[0] == '2' ? 2 : 1;
            std::printf("[gs] Vulkan renderer on %s%s\n", info.c_str(), gpu_mode == 2 ? " (compared with the software renderer)" : "");
            if (gpu_mode != 1) gs_gpu_quiet(*gpu);
        } else {
            std::printf("[gs] Vulkan renderer unavailable (%s); drawing in software\n", info.c_str());
        }
    }
    if (!threaded) return;
    int n = 4;
    unsigned hw = std::thread::hardware_concurrency();
    if (hw && hw < 6) n = std::max(1, (int)hw - 2);
    if (const char* e = std::getenv("MGO_GS_THREADS")) n = std::atoi(e);
    // Vulkan: one worker feeds the GPU (binning, segments, driver submits and fence
    // waits leave the emulation thread). Everything else that touches the GPU state
    // (sync, readback, present, state load) first waits until it has caught up.
    if (gpu_mode == 1) n = 1;
    nworkers = std::min(std::max(n, 1), MAX_WORKERS);
    ring.resize(RING_SIZE);
    ring_vfloor.assign(RING_SIZE, 0);
    ring_cfloor.assign(RING_SIZE, 0);
    vring.resize(VRING);
    cring.resize(CRING);
    stop_worker = false;
    for (int k = 0; k < nworkers; k++) {
        rasters[k] = Raster{};
        rasters[k].band = k;
        rasters[k].nbands = nworkers;
        workers.emplace_back([this, k] { worker_loop(k); });
    }
    gif_start();
    vu_start();
}

Gs::~Gs() {
    gs_stop_worker();
    gs_gpu_free(gpu);
}

void Gs::state_loaded() {
    gif_drain();
    vu1_top = vif_top;   // (as the last MSCAL left them)
    vu1_itop = vif_itop;
    for (int p = 0; p < 3; p++) {   // (the emulation thread's view of the paths: the loaded ones)
        scan_path[p] = path[p];
        scan_ad[p] = false;
        if (path[p].flg == 0)
            for (uint32_t k = 0; k < path[p].nreg && k < 16; k++) scan_ad[p] |= ((path[p].regs >> (k * 4)) & 0xF) == 0xE;
    }
    trx_banded = false;
    dctx_dirty = true;
    ctag = 0; vtag[0] = vtag[1] = vtag[2] = 0; fan_tag = 0;   // (the vertices were replaced)
    if (gpu) { gpu_drain(); gs_gpu_upload(*gpu, vram.data()); }
}

void Gs::gs_stop_worker() {
    vu_stop_thread();
    gif_stop_thread();
    if (workers.empty()) return;
    gs_sync();
    {
        std::lock_guard<std::mutex> lk(wake_mtx);
        stop_worker = true;
    }
    wake_cv.notify_all();
    for (auto& w : workers) w.join();
    workers.clear();
}

uint64_t Gs::min_tail() const {
    uint64_t m = tails[0].v.load(std::memory_order_acquire);
    for (int k = 1; k < nworkers; k++) m = std::min(m, tails[k].v.load(std::memory_order_acquire));
    return m;
}

void Gs::worker_loop(int k) {
    if (std::getenv("MGO_PROFILE") && std::getenv("MGO_PROFILE_GS")) profiler_add_thread();
    Raster& rs = rasters[k];
    uint64_t barriers_passed = 0;
    for (;;) {
        uint64_t t = tails[k].v.load(std::memory_order_relaxed);
        if (t == head.load(std::memory_order_acquire)) {
            // Spin briefly (commands usually arrive in bursts), yield for a while, then
            // sleep until woken (the emulation thread wakes sleepers at most once per wake-up).
            bool got = false;
            for (int i = 0; i < 2000 && !got; i++) got = t != head.load(std::memory_order_acquire);
            auto until = std::chrono::steady_clock::now() + std::chrono::microseconds(500);
            while (!got && std::chrono::steady_clock::now() < until) {
                std::this_thread::yield();
                got = t != head.load(std::memory_order_acquire);
            }
            if (!got) {
                std::unique_lock<std::mutex> lk(wake_mtx);
                sleepers.fetch_add(1);
                wake_cv.wait_for(lk, std::chrono::milliseconds(2),
                                 [&] { return stop_worker.load() || t != head.load(std::memory_order_acquire); });
                sleepers.fetch_sub(1);
                wake_sent.store(false);
                if (stop_worker.load() && t == head.load(std::memory_order_acquire)) return;
                continue;
            }
        }
        GsCmd& c = ring[t % RING_SIZE];
        if (gpu_mode == 1) {
            if (c.kind == 6) {   // window snapshot (Gs::snapshot_gpu)
                const uint32_t disp[7] = {(uint32_t)c.bb, (uint32_t)(c.bb >> 32), (uint32_t)c.pos, (uint32_t)(c.pos >> 32),
                                          (uint32_t)c.rr, (uint32_t)(c.rr >> 32), c.dir & 0xFFFF};
                if (!gs_gpu_snapshot(*gpu, snap_hwnd, disp, (int)(c.dir >> 16))) snap_failed.store(true);
                snaps_done.fetch_add(1, std::memory_order_release);
            } else {
                gs_gpu_push(*gpu, c);
            }
        } else if (c.kind == 5) {
            // Barrier: wait until every worker has reached it (so all finished what came before).
            uint64_t target = (++barriers_passed) * (uint64_t)nworkers;
            barrier_arrive.fetch_add(1, std::memory_order_acq_rel);
            for (int i = 0; barrier_arrive.load(std::memory_order_acquire) < target; i++)
                if (i > 4000) std::this_thread::yield();
        } else if (c.excl) {
            if (k == 0) {
                rs.nbands = 1;   // whole primitive on this worker
                exec(c, rs);
                rs.nbands = nworkers;
            }
        } else {
            exec(c, rs);
        }
        tails[k].v.store(t + 1, std::memory_order_release);
    }
}

void Gs::log_cmd(const GsCmd& c) const {
    FILE* f = cmd_log;
    auto in_range = [&](uint32_t base, uint32_t bw, uint32_t psm, uint32_t w, uint32_t h) {
        PageSpan s = page_span(base, bw, psm, w, h);
        uint32_t a = s.first * 32, b = (s.first + s.count) * 32;   // (blocks; ignoring the wrap at 4 MB)
        return a < log_hi && b > log_lo;
    };
    if (log_ranged) {
        if (c.kind == 5) return;
        if (c.kind == 3) {
            uint64_t bb = c.bb, pos = c.pos, rr = c.rr;
            log_trx_on = (c.dir == 0 || c.dir == 2) &&
                         in_range((bb >> 32) & 0x3FFF, (bb >> 48) & 0x3F, (bb >> 56) & 0x3F, ((pos >> 32) & 0x7FF) + (rr & 0xFFF), ((pos >> 48) & 0x7FF) + ((rr >> 32) & 0xFFF));
            if (!log_trx_on) return;
        } else if (c.kind == 4) {
            if (!log_trx_on) return;
        } else {
            const DrawCtx& d = c.ctx();
            bool fb = in_range(d.fbp, d.fbw, d.psm, (uint32_t)d.scax1 + 1, (uint32_t)d.scay1 + 1);
            bool z = d.zte && d.zwrite && d.zpsm != 0x31 && in_range(d.zbp, d.fbw, d.zpsm, (uint32_t)d.scax1 + 1, (uint32_t)d.scay1 + 1);
            if (!fb && !z) return;
        }
        std::fprintf(f, "[vb %llu] ", (unsigned long long)frames_displayed);
    }
    if (c.kind == 5) { std::fprintf(f, "barrier\n"); return; }
    if (c.kind == 3) {
        std::fprintf(f, "trx dir%u bb=%016llX pos=%016llX rr=%016llX\n", c.dir, (unsigned long long)c.bb, (unsigned long long)c.pos, (unsigned long long)c.rr);
        return;
    }
    if (c.kind == 4) { std::fprintf(f, "trx-data %zu bytes\n", c.data.size()); return; }
    const DrawCtx& d = c.ctx();
    static const char* kinds[] = {"pt", "spr", "tri"};
    std::fprintf(f, "%s%s f=%X/%u/%X msk=%08X sc=(%d,%d)-(%d,%d) z=%X/%X te%u zt%u zw%u", kinds[c.kind], c.excl ? "!" : "", d.fbp, d.fbw, d.psm, d.fbmsk,
                 d.scax0, d.scay0, d.scax1, d.scay1, d.zbp, d.zpsm, d.zte, d.ztst, d.zwrite);
    if (d.tme) std::fprintf(f, " t=%X/%u/%X %ux%u w%u%u(%u,%u,%u,%u) tfx%u tcc%u c=%X/%X/%u", d.tbp, d.tbw, d.tpsm, d.tw, d.th, d.wms, d.wmt,
                            d.minu, d.maxu, d.minv, d.maxv, d.tfx, d.tcc, d.cbp, d.cpsm, d.csa);
    if (d.abe) std::fprintf(f, " a=%u%u%u%u/%u", d.sa, d.sb, d.sc, d.sd, d.fix);
    if (d.ate) std::fprintf(f, " at=%u/%u/%u", d.atst, d.aref, d.afail);
    std::fprintf(f, " src%u/%X/%llu", d.dbg_path, d.dbg_prog, (unsigned long long)d.dbg_run);   // GIF path; VU1 program and run
    std::fprintf(f, " of=(%d,%d) fst%u", d.ofx16, d.ofy16, d.fst);
    int nv = c.kind == 2 ? 3 : c.kind == 1 ? 2 : 1;
    for (int i = 0; i < nv; i++) {
        const Vertex& v = c.vtx(i);
        std::fprintf(f, " [%.2f,%.2f z%u rgba%u,%u,%u,%u", (v.x - d.ofx16) / 16.0, (v.y - d.ofy16) / 16.0, v.z, v.r, v.g, v.b, v.a);
        if (d.tme) { if (d.fst) std::fprintf(f, " uv%.2f,%.2f", v.u, v.v); else std::fprintf(f, " stq%g,%g,%g", v.s, v.t, v.q); }
        std::fprintf(f, "]");
    }
    std::fprintf(f, "\n");
}

void Gs::submit(GsCmd&& c) const {
    Gs& g = const_cast<Gs&>(*this);
    if (cmd_log) log_cmd(c);
    if (gpu && !(gpu_mode == 1 && threaded)) {   // (threaded Vulkan: the worker pushes it)
        gs_gpu_push(*gpu, c);
        if (gpu_mode == 1) return;
    }
    if (!threaded) { if (c.kind != 5) g.exec(c, rasters[0]); return; }
    ring_slot() = std::move(c);   // (frees the old slot's data: every worker is past it)
    ring_commit();
}

Gs::GsCmd& Gs::ring_slot() const {
    uint64_t h = head_local;
    if (h - tail_seen >= RING_SIZE) {   // (the slowest worker was at least here: reload only when that looks full)
        tail_seen = min_tail();
        if (h - tail_seen >= RING_SIZE) {   // queue full
            full_waits++;
            gs_publish();
            while (h - (tail_seen = min_tail()) >= RING_SIZE) std::this_thread::yield();
        }
    }
    return const_cast<Gs*>(this)->ring[h % RING_SIZE];
}

void Gs::ring_commit() const {
    ring_vfloor[head_local % RING_SIZE] = std::min(vseq, v_floor);
    ring_cfloor[head_local % RING_SIZE] = std::min(cseq, c_floor);
    head_local++;
    // Commands are handed to the workers in groups (the store + sleeper check is a
    // full fence); gs_publish() also runs before any wait and at every device step.
    if (head_local - head.load(std::memory_order_relaxed) >= 32) gs_publish();
}

void Gs::drain_workers() const {
    gif_drain();
    gs_publish();
    if (min_tail() != head_local) {
        sync_waits++;
        while (min_tail() != head_local) std::this_thread::yield();
    }
}

void Gs::gpu_drain() const {
    gif_drain();
    flush_stage();
    if (threaded) drain_workers();
}

void Gs::gs_publish() const {
    if (gif_async && !cap && !gif_here()) {   // (the GIF thread produces the commands; not while capturing)
        if (vu_async) vq.wake();
        gif_wake();
        return;
    }
    if (!threaded || head_local == head.load(std::memory_order_relaxed)) return;
    head.store(head_local, std::memory_order_seq_cst);
    if (sleepers.load(std::memory_order_seq_cst) > 0 && !wake_sent.exchange(true)) wake_cv.notify_all();
}

void Gs::flush_stage() const {
    gif_drain();
    if (!trx_len) return;
    GsCmd c;
    c.kind = 4;
    c.excl = !trx_banded;
    trx_left_bytes -= std::min<uint64_t>(trx_left_bytes, trx_len);
    c.data.assign(trx_stage.data(), trx_stage.data() + trx_len);
    trx_len = 0;
    submit(std::move(c));
}

void Gs::gs_sync() const {
    gif_drain();
    flush_stage();
    Gs& g = const_cast<Gs&>(*this);
    if (gpu_mode == 1) {
        gpu_drain();
        gs_gpu_take_counts(*gpu, g);
        gs_gpu_flush(*gpu, g.vram.data());
        hazard_reset();
        return;
    }
    if (threaded) {
        drain_workers();
        hazard_reset();
        for (int k = 0; k < nworkers; k++) { g.pixels_drawn += rasters[k].pixels; rasters[k].pixels = 0; }
    } else {
        g.pixels_drawn += rasters[0].pixels;
        rasters[0].pixels = 0;
    }
    if (gpu_mode == 2) {   // compare, then continue from the software result
        std::vector<uint32_t> mine(1024 * 1024);   // (not static: a Gs can sync from its destructor at exit)
        gs_gpu_flush(*gpu, mine.data());
        uint64_t diff = 0;
        for (size_t i = 0; i < mine.size(); i++) diff += mine[i] != vram[i];
        g.gpu_syncs++;
        g.gpu_diff_words += diff;
        if (diff) g.gpu_diff_syncs++;
        if (diff && g.gpu_diff_syncs <= 8) std::printf("[gpu] sync %llu: %llu of 1048576 words differ\n", (unsigned long long)g.gpu_syncs, (unsigned long long)diff);
        if (diff) gs_gpu_upload(*gpu, vram.data());
    }
}

// ---------------------------------------------------------------------------
// Hazard tracking (producer side)

Gs::PageSpan Gs::page_span(uint32_t base_block, uint32_t bw, uint32_t psm, uint32_t xmax, uint32_t ymax) {
    uint32_t pw = 64, ph = 32;   // page size in pixels
    switch (psm) {
        case PSMCT16: case PSMCT16S: case PSMZ16: case PSMZ16S: ph = 64; break;
        case PSMT8: pw = 128; ph = 64; break;
        case PSMT4: pw = 128; ph = 128; break;
        default: break;   // 32-bit layouts (CT32/24, Z32/24, T8H, T4HL, T4HH)
    }
    uint32_t ppr = std::max(1u, (std::max(bw, 1u) * 64 + pw - 1) / pw);   // pages per row of pages
    uint32_t xp = (std::max(xmax, 1u) + pw - 1) / pw, rows = (std::max(ymax, 1u) + ph - 1) / ph;
    PageSpan s;
    s.first = (base_block / 32) & 511;
    uint64_t count = (uint64_t)(rows - 1) * ppr + std::max(ppr, xp) + (base_block % 32 ? 1 : 0);
    s.count = (uint32_t)std::min<uint64_t>(count, 512);
    return s;
}

void Gs::hazard_reset() const {
    if (++pg_epoch == 0) {   // wrapped: clear the stamps
        std::memset(pg_wr, 0, sizeof pg_wr);
        std::memset(pg_rd, 0, sizeof pg_rd);
        pg_epoch = 1;
    }
    // A host->local transfer whose data has not all been queued yet keeps its pages claimed.
    if (trx_left_bytes) span_mark(trx_span, trx_owner, true);
}

void Gs::barrier() const {
    GsCmd c;
    c.kind = 5;
    submit(std::move(c));
    barriers++;
    hazard_reset();
}

bool Gs::span_conflicts(PageSpan s, uint32_t owner, bool write) const {
    for (uint32_t i = 0; i < s.count; i++) {
        uint32_t p = (s.first + i) & 511;
        if (pg_wr[p] == pg_epoch && (!write || pg_owner[p] != owner)) return true;
        if (write && pg_rd[p] == pg_epoch) return true;
    }
    return false;
}

void Gs::span_mark(PageSpan s, uint32_t owner, bool write) const {
    for (uint32_t i = 0; i < s.count; i++) {
        uint32_t p = (s.first + i) & 511;
        if (write) { pg_wr[p] = pg_epoch; pg_owner[p] = owner; }
        else pg_rd[p] = pg_epoch;
    }
}

// ---------------------------------------------------------------------------
// Commands

// Room for entry n of a context / vertex ring (see Gs::vring): wait until the oldest
// command still queued (and the draw being built) was started late enough.
void Gs::ring_room(uint64_t n, uint64_t floor, uint64_t size, uint64_t& limit, const std::vector<uint64_t>& floors) const {
    if (n < limit) return;
    for (bool waited = false;; waited = true) {
        uint64_t t = min_tail();   // (the draw being built, if any, was started at `floor`)
        limit = std::min(floor, t == head_local ? n : floors[t % RING_SIZE]) + size / 2;
        if (n < limit) return;
        if (!waited) ring_waits++;
        gs_publish();
        std::this_thread::yield();
    }
}

const Gs::Vertex* Gs::vring_ref(const Vertex& v, uint64_t* tag) {
    if (tag && *tag && vseq - *tag < VRING / 2) return &vring[(*tag - 1) % VRING];
    ring_room(vseq, v_floor, VRING, vlimit, ring_vfloor);
    Vertex& e = vring[vseq % VRING];
    e = v;
    vseq++;
    if (tag) *tag = vseq;
    return &e;
}

const Gs::DrawCtx* Gs::cring_ref() {
    if (ctag && cseq - ctag < CRING / 2) {
        const DrawCtx& e = cring[(ctag - 1) % CRING];
        if (e.dbg_path == cur_path && e.dbg_prog == src_prog() && e.dbg_run == src_run()) return &e;
    }
    ring_room(cseq, c_floor, CRING, climit, ring_cfloor);
    DrawCtx& e = cring[cseq % CRING];
    e = dctx_cache;
    e.dbg_path = cur_path; e.dbg_prog = src_prog(); e.dbg_run = src_run();
    ctag = ++cseq;
    return &e;
}

void Gs::submit_draw(int kind, const Vertex& a_in, const Vertex& b_in, const Vertex& c_in, uint64_t* ta, uint64_t* tb, uint64_t* tc) {
    if (skip_source && skip_source == source_id()) return;   // debugging (replay)
    flush_stage();
    if (dctx_dirty) { dctx_cache = draw_ctx(); dctx_dirty = false; ctag = 0; }
    // Widescreen HUD: the game draws its 2D overlay (HUD, menus) as UV-addressed sprites
    // and triangles at depth 0xFFF000, Z-tested (GEQUAL) and written, plus some text at
    // depth 0 without Z (ALWAYS, no writes); screen effects use 0xFFF000 without Z. The
    // 16:9 picture would stretch the overlay, so it is narrowed toward the centre (kept in
    // the middle 4:3). Full-width or full-height ones (fades, backgrounds) stay as they are.
    Vertex hq[3];
    bool squeeze = false;
    const DrawCtx& hd = dctx_cache;
    bool text = (hud_tag & 0xFFFF) == HUD_BOXES;   // (tagged text: any depth, some of it has leftovers there)
    uint32_t hz = hud_squeeze == 0 || hud_tag == HUD_DONE || kind == 0 || !hd.fst || !hd.zte ? 1u
                : hd.ztst == 2 && hd.zwrite ? 0xFFF000u : hd.ztst == 1 && !hd.zwrite && (hd.tme || text) ? 0u : 1u;
    if (hz != 1 && ((hz == 0 && text) || (a_in.z == hz && b_in.z == hz && (kind == 1 || c_in.z == hz)))) {
        int x0 = std::min(a_in.x, b_in.x), x1 = std::max(a_in.x, b_in.x), y0 = std::min(a_in.y, b_in.y), y1 = std::max(a_in.y, b_in.y);
        if (kind == 2) { x0 = std::min(x0, c_in.x); x1 = std::max(x1, c_in.x); y0 = std::min(y0, c_in.y); y1 = std::max(y1, c_in.y); }
        int sx0 = hd.ofx16 + hd.scax0 * 16, sx1 = hd.ofx16 + (hd.scax1 + 1) * 16;
        int sy0 = hd.ofy16 + hd.scay0 * 16, sy1 = hd.ofy16 + (hd.scay1 + 1) * 16;
        if (!((x0 <= sx0 + 16 && x1 >= sx1 - 16) || (y0 <= sy0 + 16 && y1 >= sy1 - 16))) {   // (some fades end a fraction of a pixel short)
            squeeze = true;
            int cx = (sx0 + sx1) / 2;
            hq[0] = a_in; hq[1] = b_in; hq[2] = c_in;
            // A corner on (within 2 pixels of) the screen's edge stays there, so menu bars reach the
            // sides. Only untextured ones: icons are drawn in strips, the last one cut off at the edge.
            // An element with a place of its own (hud.cpp) is narrowed around that instead.
            uint32_t way = hud_tag & 0xFFFF;
            if (way == HUD_ABOUT) cx = hd.ofx16 + (int16_t)(hud_tag >> 16);
            if (way == HUD_SIDES || hud_tag == HUD_BOXES_SIDES) cx = x0 + x1 < 2 * cx ? sx0 : sx1;
            bool help = y1 <= sy0 + 304 * 16;   // (the help window: between the open side's column and the other one)
            if (hud_tag == HUD_BOXES_LEFT && !(help && x0 >= sx0 + 120 * 16)) cx = sx0;
            if (hud_tag == HUD_BOXES_RIGHT && !(help && x1 <= sx0 + 400 * 16)) cx = sx1;
            for (Vertex& v : hq)
                if (way != HUD_CENTRE || hd.tme || (v.x > sx0 + 32 && v.x < sx1 - 32)) v.x = cx + (int)std::lround((v.x - cx) * hud_squeeze);
        }
    }
    const Vertex& a = squeeze ? hq[0] : a_in;
    const Vertex& b = squeeze ? hq[1] : b_in;
    const Vertex& c = squeeze ? hq[2] : c_in;
    if (dctx_cache.fge) fog_prims++;   // PRIM.FGE (report)
    bool cmd_excl = false;
    if ((threaded && nworkers > 1) || gpu) {
        auto spans_overlap = [](PageSpan x, PageSpan y) {
            if (x.count >= 512 || y.count >= 512) return x.count && y.count;
            for (uint32_t i = 0; i < x.count; i++)
                if ((((x.first + i) - y.first) & 511) < y.count) return true;
            return false;
        };
        const DrawCtx& d = dctx_cache;
        bool zuse = d.zte && (d.ztst >= 2 || d.zwrite);
        bool clut = d.tme && (d.tpsm == PSMT8 || d.tpsm == PSMT8H || d.four);
        // Most primitives use the same buffers as the one before: nothing new to check.
        uint32_t key[13] = {d.fbp, d.fbw, d.psm, (uint32_t)d.scax1, (uint32_t)d.scay1, zuse ? d.zbp : ~0u, d.zpsm,
                            d.tme ? d.tbp : ~0u, d.tbw, d.tpsm, d.tw, d.th, clut ? d.cbp : ~0u};
        uint32_t key_diff = 0;   // (inline compare: this runs for every primitive)
        for (int i = 0; i < 13; i++) key_diff |= key[i] ^ last_key[i];
        if (last_key_epoch == pg_epoch && key_diff == 0) {
            cmd_excl = last_key_excl;
        } else {
            PageSpan fs = page_span(d.fbp, d.fbw, d.psm, (uint32_t)d.scax1 + 1, (uint32_t)d.scay1 + 1);
            PageSpan zs = zuse ? page_span(d.zbp, d.fbw, d.zpsm, (uint32_t)d.scax1 + 1, (uint32_t)d.scay1 + 1) : PageSpan{};
            PageSpan ts = d.tme ? page_span(d.tbp, d.tbw, d.tpsm, d.tw, d.th) : PageSpan{};
            PageSpan cs = clut ? page_span(d.cbp, 1, PSMCT32, 16, 16) : PageSpan{};
            // Reads its own output, or frame and Z share pages: not separable into bands.
            bool excl = spans_overlap(ts, fs) || spans_overlap(ts, zs) || spans_overlap(cs, fs) || spans_overlap(cs, zs) ||
                        spans_overlap(fs, zs);
            uint32_t fown, zown;
            if (excl) { fown = zown = (++excl_ids) & 0x7FFFFFFF; excl_cmds++; }
            else {
                fown = 0x80000000u | (d.fbp / 32) | (d.fbw << 9) | (d.psm << 15) | ((d.fbp % 32) << 21);   // (as a banded transfer's)
                zown = 0x80000000u | (d.zbp / 32) | (d.fbw << 9) | (d.zpsm << 15) | ((d.zbp % 32) << 21);
            }
            if (span_conflicts(fs, fown, true) || span_conflicts(zs, zown, true) || span_conflicts(ts, 0, false) ||
                span_conflicts(cs, 0, false))
                barrier();
            span_mark(fs, fown, true);
            span_mark(zs, zown, true);
            span_mark(ts, 0, false);
            span_mark(cs, 0, false);
            cmd_excl = excl;
            std::memcpy(last_key, key, sizeof key); last_key_epoch = pg_epoch; last_key_excl = excl;
        }
    }
    // (Any barrier above is queued before this command.)
    if (!threaded) {   // runs now: point at the caller's vertices and a context with the dbg fields
        DrawCtx d = dctx_cache;
        d.dbg_path = cur_path; d.dbg_prog = src_prog(); d.dbg_run = src_run();
        GsCmd cmd;
        cmd.kind = (uint8_t)kind;
        cmd.excl = cmd_excl;
        cmd.dp = &d;
        cmd.vp[0] = &a; cmd.vp[1] = &b; cmd.vp[2] = &c;
        submit(std::move(cmd));
        return;
    }
    // Threaded: the context and vertices go into their rings (shared ones once), the
    // command into its ring slot (this runs for every primitive).
    v_floor = vseq; c_floor = cseq;
    const DrawCtx* dp = cring_ref();
    const Vertex* va = vring_ref(a, ta);
    const Vertex* vb = kind == 0 ? va : vring_ref(b, tb);
    const Vertex* vc = kind == 2 ? vring_ref(c, tc) : vb;
    if (gpu_mode != 2 && !cmd_log) {
        GsCmd& s = ring_slot();
        s.kind = (uint8_t)kind;
        s.excl = cmd_excl;
        s.dp = dp;
        s.vp[0] = va; s.vp[1] = vb; s.vp[2] = vc;
        if (s.data.capacity()) std::vector<uint8_t>().swap(s.data);   // (an old transfer's data)
        ring_commit();
    } else {
        GsCmd cmd;
        cmd.kind = (uint8_t)kind;
        cmd.excl = cmd_excl;
        cmd.dp = dp;
        cmd.vp[0] = va; cmd.vp[1] = vb; cmd.vp[2] = vc;
        submit(std::move(cmd));
    }
    v_floor = c_floor = ~0ull;
}

void Gs::trx_start(uint32_t dir) {
    flush_stage();
    GsCmd c;
    c.kind = 3;
    c.excl = true;
    c.dir = dir; c.bb = reg[0x50]; c.pos = reg[0x51]; c.rr = reg[0x52];
    if ((threaded && nworkers > 1) || gpu) {
        uint64_t bb = c.bb, pos = c.pos, rr = c.rr;
        uint32_t sbp = bb & 0x3FFF, sbw = (bb >> 16) & 0x3F, spsm = (bb >> 24) & 0x3F;
        uint32_t dbp = (bb >> 32) & 0x3FFF, dbw = (bb >> 48) & 0x3F, dpsm = (bb >> 56) & 0x3F;
        uint32_t ssax = pos & 0x7FF, ssay = (pos >> 16) & 0x7FF, dsax = (pos >> 32) & 0x7FF, dsay = (pos >> 48) & 0x7FF;
        uint32_t w = rr & 0xFFF, h = (rr >> 32) & 0xFFF;
        trx_left_bytes = 0;
        if (dir == 0 || dir == 2) {
            // Host->local: split into row bands like a draw to the same layout (every
            // worker follows the data, each writes its own rows). Local->local copies
            // stay whole on one worker (source and destination may overlap).
            uint32_t own;
            if (dir == 0) {
                own = 0x80000000u | (dbp / 32) | (dbw << 9) | (dpsm << 15) | ((dbp % 32) << 21);
                c.excl = false;
                trx_banded = true;
            } else {
                own = (++excl_ids) & 0x7FFFFFFF;
                excl_cmds++;
            }
            PageSpan ds = page_span(dbp, dbw, dpsm, dsax + w, dsay + h);
            PageSpan ss = dir == 2 ? page_span(sbp, sbw, spsm, ssax + w, ssay + h) : PageSpan{};
            if (span_conflicts(ds, own, true) || span_conflicts(ss, 0, false)) barrier();
            span_mark(ds, own, true);
            span_mark(ss, 0, false);
            if (dir == 0) {
                trx_left_bytes = ((uint64_t)w * h * trx_bits_per_pixel(dpsm) / 8 + 15) & ~15ull;
                trx_span = ds; trx_owner = own;
            }
        }
    }
    submit(std::move(c));
}

void Gs::trx_data(const uint8_t* q) {
    // (A fixed buffer and a plain copy: this runs for every IMAGE qword, tens of
    // millions per minute on busy maps; the batch is copied into its command once.)
    std::memcpy(trx_stage.data() + trx_len, q, 16);
    trx_len += 16;
    if (trx_len >= TRX_STAGE) flush_stage();
}

namespace {
uint64_t stat_key(const Gs::GsCmd& c) {
    const Gs::DrawCtx& d = c.ctx();
    if (c.kind >= 3) return (uint64_t)c.kind | (uint64_t)c.excl << 3 | (uint64_t)((c.bb >> 56) & 0x3F) << 8;
    return (uint64_t)c.kind | (uint64_t)c.excl << 3 | (uint64_t)d.tme << 4 | (uint64_t)d.tpsm << 8 | (uint64_t)d.psm << 14 |
           (uint64_t)d.zte << 20 | (uint64_t)d.ztst << 21 | (uint64_t)d.zwrite << 23 | (uint64_t)d.abe << 24 |
           (uint64_t)d.ate << 25 | (uint64_t)d.tfx << 26 | (uint64_t)d.fst << 28 | (uint64_t)d.gouraud << 29 |
           (uint64_t)(d.zpsm & 0xF) << 30 | (uint64_t)(d.fbmsk != 0) << 34 | (uint64_t)d.wms << 35 | (uint64_t)d.cpsm << 37;
}
}  // namespace

void Gs::print_rast_stats() const {
    std::unordered_map<uint64_t, RastStat> all;
    uint64_t total = 0;
    for (int k = 0; k < std::max(nworkers, 1); k++)
        for (auto& [key, st] : rasters[k].stats) { RastStat& a = all[key]; a.cycles += st.cycles; a.pixels += st.pixels; a.cmds += st.cmds; total += st.cycles; }
    std::vector<std::pair<uint64_t, RastStat>> v(all.begin(), all.end());
    std::sort(v.begin(), v.end(), [](auto& a, auto& b) { return a.second.cycles > b.second.cycles; });
    std::printf("drawing time by mode (all workers, %.2f G cycles):\n", total / 1e9);
    static const char* kinds[] = {"point", "sprite", "tri", "trx-start", "trx-data"};
    int shown = 0;
    for (auto& [key, st] : v) {
        if (shown++ >= 30) break;
        uint32_t kind = key & 7;
        std::printf("  %5.1f%% %-9s %s %8llu cmds %10llu px %6.1f cyc/px", 100.0 * st.cycles / (double)std::max<uint64_t>(total, 1),
                    kinds[kind < 5 ? kind : 0], (key >> 3) & 1 ? "excl" : "band", (unsigned long long)st.cmds,
                    (unsigned long long)st.pixels, st.pixels ? (double)st.cycles / st.pixels : 0.0);
        if (kind < 3)
            std::printf("  tme%llu tpsm%02llX psm%02llX zte%llu ztst%llu zw%llu zpsm%llX abe%llu ate%llu tfx%llu fst%llu gour%llu fbmsk%llu wms%llu cpsm%llX",
                        (key >> 4) & 1, (key >> 8) & 63, (key >> 14) & 63, (key >> 20) & 1, (key >> 21) & 3, (key >> 23) & 1,
                        (key >> 30) & 15, (key >> 24) & 1, (key >> 25) & 1, (key >> 26) & 3, (key >> 28) & 1, (key >> 29) & 1,
                        (key >> 34) & 1, (key >> 35) & 3, (key >> 37) & 15);
        else std::printf("  psm%02llX", (key >> 8) & 63);
        std::printf("\n");
    }
}

void Gs::exec(GsCmd& c, Raster& rs) {
    uint64_t t0 = 0, p0 = 0;
    if (rast_stats) { t0 = __rdtsc(); p0 = rs.pixels; }
    exec_cmd(c, rs);
    if (rast_stats) {
        RastStat& st = rs.stats[stat_key(c)];
        st.cycles += __rdtsc() - t0;
        st.pixels += rs.pixels - p0;
        st.cmds++;
    }
}

void Gs::exec_cmd(GsCmd& c, Raster& rs) {
    if (watch_word >= 0) {   // (MGO_WATCH_PIXEL only: every worker writing these per command shares their cache line)
        cmd_count++;
        cur_cmd = &c;
    }
    switch (c.kind) {
        case 0: draw_point(c.ctx(), rs, c.vtx(0)); break;
        case 1: draw_sprite(c.ctx(), rs, c.vtx(0), c.vtx(1)); break;
        case 2: draw_triangle(c.ctx(), rs, c.vtx(0), c.vtx(1), c.vtx(2)); break;
        case 3: trx_start_exec(c.dir, c.bb, c.pos, c.rr, rs); break;
        case 4: trx_qword(c.data.data(), c.data.size() & ~(size_t)15, rs); break;
    }
}
