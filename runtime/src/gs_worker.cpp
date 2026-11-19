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
#include <chrono>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <intrin.h>

#include "gs.h"
#include "gs_gpu.h"
#include "gs_psm.h"
#include "profiler.h"

void Gs::gs_start_worker() {
    const char* env = std::getenv("MGO_GS_THREAD");
    threaded = !(env && env[0] == '0');
    rast_stats = std::getenv("MGO_GS_STATS") != nullptr;
    rasters[0] = Raster{};
    if (const char* g = std::getenv("MGO_GS_GPU"); g && g[0] != '0') {
        std::string info;
        gpu = gs_gpu_create(*this, info);
        if (gpu) {
            gpu_mode = g[0] == '2' ? 2 : 1;
            std::printf("[gs] Vulkan renderer on %s%s\n", info.c_str(), gpu_mode == 2 ? " (compared with the software renderer)" : "");
            if (gpu_mode == 1) { threaded = false; return; }
            gs_gpu_quiet(*gpu);
        } else {
            std::printf("[gs] Vulkan renderer unavailable (%s); drawing in software\n", info.c_str());
        }
    }
    if (!threaded) return;
    int n = 4;
    unsigned hw = std::thread::hardware_concurrency();
    if (hw && hw < 6) n = std::max(1, (int)hw - 2);
    if (const char* e = std::getenv("MGO_GS_THREADS")) n = std::atoi(e);
    nworkers = std::min(std::max(n, 1), MAX_WORKERS);
    ring.resize(RING_SIZE);
    stop_worker = false;
    for (int k = 0; k < nworkers; k++) {
        rasters[k] = Raster{};
        rasters[k].band = k;
        rasters[k].nbands = nworkers;
        workers.emplace_back([this, k] { worker_loop(k); });
    }
}

Gs::~Gs() {
    gs_stop_worker();
    gs_gpu_free(gpu);
}

void Gs::state_loaded() {
    trx_banded = false;
    dctx_dirty = true;
    if (gpu) gs_gpu_upload(*gpu, vram.data());
}

void Gs::gs_stop_worker() {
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
        if (c.kind == 5) {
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

void Gs::submit(GsCmd&& c) const {
    Gs& g = const_cast<Gs&>(*this);
    if (gpu) {
        gs_gpu_push(*gpu, c);
        if (gpu_mode == 1) return;
    }
    if (!threaded) { if (c.kind != 5) g.exec(c, rasters[0]); return; }
    uint64_t h = head_local;
    if (h - tail_seen >= RING_SIZE) {   // (the slowest worker was at least here: reload only when that looks full)
        tail_seen = min_tail();
        if (h - tail_seen >= RING_SIZE) {   // queue full
            full_waits++;
            gs_publish();
            while (h - (tail_seen = min_tail()) >= RING_SIZE) std::this_thread::yield();
        }
    }
    ring[h % RING_SIZE] = std::move(c);   // (frees the old slot's data: every worker is past it)
    head_local = h + 1;
    // Commands are handed to the workers in groups (the store + sleeper check is a
    // full fence); gs_publish() also runs before any wait and at every device step.
    if (head_local - head.load(std::memory_order_relaxed) >= 32) gs_publish();
}

void Gs::gs_publish() const {
    if (!threaded || head_local == head.load(std::memory_order_relaxed)) return;
    head.store(head_local, std::memory_order_seq_cst);
    if (sleepers.load(std::memory_order_seq_cst) > 0 && !wake_sent.exchange(true)) wake_cv.notify_all();
}

void Gs::flush_stage() const {
    if (trx_stage.empty()) return;
    GsCmd c;
    c.kind = 4;
    c.excl = !trx_banded;
    trx_left_bytes -= std::min<uint64_t>(trx_left_bytes, trx_stage.size());
    c.data.swap(trx_stage);
    submit(std::move(c));
}

void Gs::gs_sync() const {
    flush_stage();
    Gs& g = const_cast<Gs&>(*this);
    if (gpu_mode == 1) {
        gs_gpu_flush(*gpu, g.vram.data());
        hazard_reset();
        return;
    }
    if (threaded) {
        gs_publish();
        if (min_tail() != head_local) {
            sync_waits++;
            while (min_tail() != head_local) std::this_thread::yield();
        }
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

void Gs::submit_draw(int kind, const Vertex& a, const Vertex& b, const Vertex& c) {
    if (skip_source && skip_source == source_id()) return;   // debugging (replay)
    flush_stage();
    GsCmd cmd;
    cmd.kind = (uint8_t)kind;
    if (dctx_dirty) { dctx_cache = draw_ctx(); dctx_dirty = false; }
    cmd.d = dctx_cache;
    cmd.d.dbg_path = cur_path; cmd.d.dbg_prog = last_mscal; cmd.d.dbg_run = vu1.programs;
    cmd.v[0] = a; cmd.v[1] = b; cmd.v[2] = c;
    if ((threaded && nworkers > 1) || gpu) {
        auto spans_overlap = [](PageSpan x, PageSpan y) {
            if (x.count >= 512 || y.count >= 512) return x.count && y.count;
            for (uint32_t i = 0; i < x.count; i++)
                if ((((x.first + i) - y.first) & 511) < y.count) return true;
            return false;
        };
        const DrawCtx& d = cmd.d;
        bool zuse = d.zte && (d.ztst >= 2 || d.zwrite);
        bool clut = d.tme && (d.tpsm == PSMT8 || d.tpsm == PSMT8H || d.four);
        // Most primitives use the same buffers as the one before: nothing new to check.
        uint32_t key[13] = {d.fbp, d.fbw, d.psm, (uint32_t)d.scax1, (uint32_t)d.scay1, zuse ? d.zbp : ~0u, d.zpsm,
                            d.tme ? d.tbp : ~0u, d.tbw, d.tpsm, d.tw, d.th, clut ? d.cbp : ~0u};
        if (last_key_epoch == pg_epoch && std::memcmp(key, last_key, sizeof key) == 0) {
            cmd.excl = last_key_excl;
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
            cmd.excl = excl;
            std::memcpy(last_key, key, sizeof key); last_key_epoch = pg_epoch; last_key_excl = excl;
        }
    }
    submit(std::move(cmd));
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
                trx_left_bytes = ((uint64_t)w * h * bits_per_pixel(dpsm) / 8 + 15) & ~15ull;
                trx_span = ds; trx_owner = own;
            }
        }
    }
    submit(std::move(c));
}

void Gs::trx_data(const uint8_t* q) {
    trx_stage.insert(trx_stage.end(), q, q + 16);
    if (trx_stage.size() >= 64 * 1024) flush_stage();
}

namespace {
uint64_t stat_key(const Gs::GsCmd& c) {
    const Gs::DrawCtx& d = c.d;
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
    switch (c.kind) {
        case 0: draw_point(c.d, rs, c.v[0]); break;
        case 1: draw_sprite(c.d, rs, c.v[0], c.v[1]); break;
        case 2: draw_triangle(c.d, rs, c.v[0], c.v[1], c.v[2]); break;
        case 3: trx_start_exec(c.dir, c.bb, c.pos, c.rr, rs); break;
        case 4: trx_qword(c.data.data(), c.data.size() & ~(size_t)15, rs); break;
    }
}
