// GIF decoding on its own thread (see gs.h, "GIF thread").
//
// The emulation thread keeps everything the EE can observe of the GIF: it walks the
// tags of every path as gif_qword would (scan_path mirrors path), applies SIGNAL /
// FINISH / LABEL A+D writes at once (CSR, SIGLBLID, the GS interrupt: the same moment
// as when it decoded the data itself), and copies the qwords into the ring. Packets
// without an A+D register are skipped by length. The GIF thread decodes the same qwords
// in the same order with gif_qword (whose A+D writes to those three registers then only
// count), so the drawing commands are exactly the ones the emulation thread made before.
#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <xmmintrin.h>

#include "devices.h"
#include "emu.h"
#include "gs.h"
#include "profiler.h"

namespace {
constexpr uint32_t E_PAD = 0, E_QWORDS = 1, E_SNAPSHOT = 2, E_RESET = 3;
constexpr size_t HDR = 32;
constexpr size_t MAX_QW = 4096;   // qwords per entry (64 KB: the GIF thread starts on long runs early)
struct Hdr { uint32_t type, path, nqw, prog; uint64_t run; uint32_t pad[2]; };   // (pad[0]: QWORDS: reset the path first)
static_assert(sizeof(Hdr) == HDR, "entry header");
inline uint64_t ld64(const uint8_t* p) { uint64_t v; std::memcpy(&v, p, 8); return v; }

// Qwords left in the current packet of g (PACKED / REGLIST: register slots; IMAGE: qwords).
inline uint64_t slots_left(const GifPath& g) { return (uint64_t)g.nloop * g.nreg - g.reg; }
// The path after `r` slots remain (the state loop_step leaves).
inline void set_left(GifPath& g, uint64_t r) {
    if (!r) { g.nloop = 0; g.reg = 0; g.in_packet = false; return; }
    g.nloop = (uint32_t)((r + g.nreg - 1) / g.nreg);
    g.reg = (uint32_t)((uint64_t)g.nloop * g.nreg - r);
}
}  // namespace

void Gs::gif_start() {
    const char* v = std::getenv("MGO_GIF_THREAD");
    if ((v && v[0] == '0') || !threaded || gpu_mode == 2 || cmd_log) return;
    gring.assign(GIF_RING, 0);
    g_head = g_tail = g_head_local = 0;
    for (int p = 0; p < 3; p++) { scan_path[p] = path[p]; scan_ad[p] = false; }
    gif_stop = false;
    gif_async = true;
    // (The emulation thread's floating-point mode, round toward zero and no denormals
    // (main.cpp): the decoding it did before computed under it.)
    const unsigned csr = _mm_getcsr();
    gif_thread = std::thread([this, csr] { _mm_setcsr(csr); gif_thread_flag = true; gif_loop(); });
}

void Gs::gif_stop_thread() {
    if (!gif_thread.joinable()) return;
    gif_drain();
    {
        std::lock_guard<std::mutex> lk(gif_mtx);
        gif_stop = true;
    }
    gif_cv.notify_all();
    gif_thread.join();
    gif_async = false;
}

void Gs::gif_wake() const {
    // (One notify per sleep: the flag stays set until the thread is running again.)
    if (gif_sleeping.load(std::memory_order_seq_cst) && !gif_wake_sent.exchange(true)) {
        gif_wakes++;
        std::lock_guard<std::mutex> lk(gif_mtx);
        gif_cv.notify_one();
    }
}

void Gs::gif_drain() const {
    if (!gif_async || gif_here()) return;
    vu_drain();   // (whatever the VU1 thread still has to queue comes first; a no-op on it)
    const uint64_t h = g_head_local;
    if (g_tail.load(std::memory_order_acquire) == h) return;
    const_cast<Gs*>(this)->gif_drains++;
    gif_wake();
    for (int i = 0; g_tail.load(std::memory_order_acquire) != h; i++)
        if (i > 64) std::this_thread::yield();
}

// (Entries are whole multiples of HDR bytes, so a header always fits before the end.)
uint8_t* Gs::gif_reserve(size_t bytes) {
    bytes = (bytes + HDR - 1) & ~(HDR - 1);
    size_t pos = (size_t)(g_head_local % GIF_RING);
    size_t pad = pos + bytes > GIF_RING ? GIF_RING - pos : 0;   // (entries never wrap)
    if (g_head_local + pad + bytes - g_tail.load(std::memory_order_acquire) > GIF_RING) {
        gif_full_waits++;
        gif_wake();
        while (g_head_local + pad + bytes - g_tail.load(std::memory_order_acquire) > GIF_RING) std::this_thread::yield();
    }
    if (pad) {
        Hdr h{};
        h.type = E_PAD;
        std::memcpy(&gring[pos], &h, sizeof h);
        g_head_local += pad;
        pos = 0;
    }
    return &gring[pos];
}

void Gs::gif_commit(size_t bytes) {
    g_head_local += (bytes + HDR - 1) & ~(HDR - 1);
    g_head.store(g_head_local, std::memory_order_release);
    gif_entries++;
    gif_wake();
}

// Walks up to n qwords of path p as gif_qword would (tags, packet lengths), applying the
// EE-visible A+D writes. kick (PATH1): stop after the packet whose tag has EOP, as
// gif_kick does (done = true). Returns the qwords walked.
size_t Gs::gif_scan(int p, const uint8_t* q, size_t n, bool kick, bool& done) {
    GifPath& g = scan_path[p];
    size_t i = 0;
    done = false;
    while (i < n) {
        if (!g.in_packet) {   // tag
            const uint64_t lo = ld64(q + i * 16), hi = ld64(q + i * 16 + 8);
            g.nloop = (uint32_t)(lo & 0x7FFF);
            g.eop = (lo >> 15) & 1;
            g.flg = (uint32_t)((lo >> 58) & 3);
            g.nreg = (uint32_t)((lo >> 60) & 0xF);
            if (g.nreg == 0) g.nreg = 16;
            g.regs = hi;
            g.reg = 0;
            g.q_half = false;
            g.in_packet = g.nloop != 0;
            bool ad = false;
            if (g.flg == 0)
                for (uint32_t k = 0; k < g.nreg; k++) ad |= ((hi >> (k * 4)) & 0xF) == 0xE;
            scan_ad[p] = ad;
            i++;
            if (kick && !g.in_packet && g.eop) { done = true; return i; }
            continue;
        }
        const size_t avail = n - i;
        if (g.flg == 0) {   // PACKED
            if (!scan_ad[p]) {
                const uint64_t r = slots_left(g);
                const size_t m = (size_t)std::min<uint64_t>(r, avail);
                set_left(g, r - m);
                i += m;
            } else {
                const uint32_t d = (uint32_t)((g.regs >> (g.reg * 4)) & 0xF);
                if (d == 0xE) gif_visible((uint32_t)(ld64(q + i * 16 + 8) & 0xFF), ld64(q + i * 16));
                set_left(g, slots_left(g) - 1);
                i++;
            }
        } else if (g.flg == 1) {   // REGLIST: two register slots per qword
            const uint64_t r = slots_left(g);
            const size_t m = (size_t)std::min<uint64_t>((r + 1) / 2, avail);
            set_left(g, r - std::min<uint64_t>(r, 2 * (uint64_t)m));
            i += m;
        } else {   // IMAGE
            const size_t m = std::min<size_t>(g.nloop, avail);
            g.nloop -= (uint32_t)m;
            if (!g.nloop) g.in_packet = false;
            i += m;
        }
        if (kick && !g.in_packet && g.eop) { done = true; return i; }
    }
    return i;
}

// What gs_write does for the EE (the GIF thread's gs_write leaves these alone).
void Gs::gif_visible(uint32_t addr, uint64_t data) {
    if (vu_here()) {   // (VU1 output on the VU1 thread: the EE would see it too late)
        if (addr >= 0x60 && addr <= 0x62 && !vu_path1_events++)
            std::printf("[vu1] VU1 output wrote GS register 0x%02X (SIGNAL / FINISH / LABEL): not timed exactly with the VU1 thread (MGO_VU1_THREAD=0)\n", addr);
        return;
    }
    switch (addr) {
        case 0x60: {   // SIGNAL
            uint32_t id = (uint32_t)data, mask = (uint32_t)(data >> 32);
            uint32_t sig = ((uint32_t)siglblid & ~mask) | (id & mask);
            siglblid = (siglblid & ~0xFFFFFFFFull) | sig;
            signal_events++;
            event(0);
            break;
        }
        case 0x61: finish_events++; event(1); break;   // FINISH
        case 0x62: {   // LABEL
            uint32_t id = (uint32_t)data, mask = (uint32_t)(data >> 32);
            uint32_t lbl = ((uint32_t)(siglblid >> 32) & ~mask) | (id & mask);
            siglblid = (siglblid & 0xFFFFFFFFull) | ((uint64_t)lbl << 32);
            break;
        }
        default: break;
    }
}

void Gs::gif_put(int p, const uint8_t* q, size_t nqw) {
    bool done;
    gif_scan(p, q, nqw, false, done);
    if (vu_route()) {   // behind the VU1 work queued so far
        while (nqw) {
            const size_t m = std::min(nqw, MAX_QW);
            const uint32_t f[6] = {(uint32_t)p};
            vu_send(V_GIF, f, q, m * 16);
            q += m * 16;
            nqw -= m;
        }
        return;
    }
    gif_copy(p, q, nqw);
}

void Gs::gif_copy(int p, const uint8_t* q, size_t nqw, bool reset) {
    while (nqw) {
        const size_t m = std::min(nqw, MAX_QW);
        uint8_t* e = gif_reserve(HDR + m * 16);
        Hdr h{};
        h.type = E_QWORDS; h.path = (uint32_t)p; h.nqw = (uint32_t)m; h.prog = last_mscal; h.run = vu1.programs;
        h.pad[0] = reset ? 1 : 0;
        reset = false;
        std::memcpy(e, &h, sizeof h);
        std::memcpy(e + HDR, q, m * 16);
        gif_commit(HDR + m * 16);
        q += m * 16;
        nqw -= m;
    }
}

void Gs::gif_reset_paths() {
    if (vu_route()) {   // (PATH1's scan state belongs to the VU1 thread)
        scan_path[1] = scan_path[2] = GifPath{};
        const uint32_t f[6] = {};
        vu_send(V_GIFRESET, f, nullptr, 0);
        return;
    }
    for (auto& g : scan_path) g = GifPath{};
    gif_reset_entry();
}

void Gs::gif_reset_entry() {
    uint8_t* e = gif_reserve(HDR);
    Hdr h{};
    h.type = E_RESET;
    std::memcpy(e, &h, sizeof h);
    gif_commit(HDR);
}

void Gs::snapshot_cmd(const uint32_t disp[7], int slot) const {
    if (vu_route()) {
        const uint32_t f[6] = {(uint32_t)slot};
        vu_send(V_SNAP, f, disp, 7 * 4);
        return;
    }
    Gs& g = const_cast<Gs&>(*this);
    uint8_t* e = g.gif_reserve(HDR + 32);
    Hdr h{};
    h.type = E_SNAPSHOT; h.nqw = 2; h.prog = (uint32_t)slot;
    std::memcpy(e, &h, sizeof h);
    std::memcpy(e + HDR, disp, 7 * 4);
    g.gif_commit(HDR + 32);
}

void Gs::gif_loop() {
    if (std::getenv("MGO_PROFILE") && std::getenv("MGO_PROFILE_GIF")) profiler_add_thread();
    uint64_t t = g_tail.load(std::memory_order_relaxed);
    for (;;) {
        if (t == g_head.load(std::memory_order_acquire)) {
            // Spin briefly (data comes in bursts), yield a while, then sleep until woken.
            bool got = false;
            for (int i = 0; i < 4000 && !got; i++) got = t != g_head.load(std::memory_order_acquire);
            auto until = std::chrono::steady_clock::now() + std::chrono::microseconds(300);
            while (!got && std::chrono::steady_clock::now() < until) {
                std::this_thread::yield();
                got = t != g_head.load(std::memory_order_acquire);
            }
            if (!got) {
                std::unique_lock<std::mutex> lk(gif_mtx);
                gif_wake_sent.store(false, std::memory_order_seq_cst);
                gif_sleeping.store(true, std::memory_order_seq_cst);
                gif_cv.wait_for(lk, std::chrono::milliseconds(2),
                                [&] { return gif_stop.load() || t != g_head.load(std::memory_order_acquire); });
                gif_sleeping.store(false, std::memory_order_seq_cst);
                if (gif_stop.load() && t == g_head.load(std::memory_order_acquire)) return;
            }
            continue;
        }
        const size_t pos = (size_t)(t % GIF_RING);
        Hdr h;
        std::memcpy(&h, &gring[pos], sizeof h);
        size_t bytes = HDR;
        switch (h.type) {
            case E_PAD: bytes = GIF_RING - pos; break;
            case E_QWORDS: {
                gif_prog = h.prog;
                gif_run = h.run;
                const uint8_t* q = &gring[pos + HDR];
                if (h.pad[0]) path[h.path] = GifPath{};   // (XGKICK)
                for (uint32_t k = 0; k < h.nqw; k++) gif_qword((int)h.path, q + (size_t)k * 16);
                bytes += ((size_t)h.nqw * 16 + HDR - 1) & ~(HDR - 1);
                break;
            }
            case E_SNAPSHOT: {
                uint32_t disp[7];
                std::memcpy(disp, &gring[pos + HDR], sizeof disp);
                flush_stage();
                GsCmd& c = ring_slot();
                c.kind = 6; c.excl = false;
                c.bb = (uint64_t)disp[0] | (uint64_t)disp[1] << 32;
                c.pos = (uint64_t)disp[2] | (uint64_t)disp[3] << 32;
                c.rr = (uint64_t)disp[4] | (uint64_t)disp[5] << 32;
                c.dir = disp[6] | h.prog << 16;
                ring_commit();
                gs_publish();
                bytes += 32;
                break;
            }
            case E_RESET:
                for (auto& g : path) g = GifPath{};
                break;
            default: break;
        }
        t += bytes;
        // Caught up: hand the commands to the drawing worker before saying so (after
        // that the emulation thread may touch the command ring itself, e.g. gs_sync).
        if (t == g_head.load(std::memory_order_acquire)) gs_publish();
        g_tail.store(t, std::memory_order_release);
    }
}
