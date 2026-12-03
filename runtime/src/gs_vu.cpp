// VU1 on its own thread (see gs.h, "VU1 thread").
//
// The emulation thread parses VIF1 as before and queues the parts that touch VU1 or the
// GIF; this thread runs them in the same order. Every queued action carries what the
// emulation thread knew when it parsed it (UNPACK settings, TOP / ITOP at MSCAL), so VU1
// sees exactly what it saw when it ran inline; ROW / COL belong to this thread (UNPACK
// mode 2 accumulates into ROW). VU1's XGKICKs go straight into the GIF ring, and PATH2 /
// PATH3 data (already scanned by the emulation thread) is forwarded behind them, so the
// GIF thread gets the same stream as before.
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <xmmintrin.h>

#include "gs.h"
#include "profiler.h"

namespace {
struct VHdr { uint32_t type, bytes, f[6]; };   // bytes: payload after the header
static_assert(sizeof(VHdr) == SpscRing::ALIGN, "queue entry header");
constexpr size_t VU_RING = 16u << 20;
}  // namespace

void Gs::vu_start() {
    const char* v = std::getenv("MGO_VU1_THREAD");
    if ((v && v[0] == '0') || !gif_async) return;
    vq.init(VU_RING);
    vu1_top = vif_top;
    vu1_itop = vif_itop;
    vu_async = true;
    const unsigned csr = _mm_getcsr();   // (VU1 computes in the emulation thread's floating-point mode: main.cpp)
    vu_thread = std::thread([this, csr] { _mm_setcsr(csr); vu_thread_flag = true; vu_loop(); });
}

void Gs::vu_stop_thread() {
    if (!vu_thread.joinable()) return;
    vu_drain();
    {
        std::lock_guard<std::mutex> lk(vq.mtx);
        vq.stop = true;
    }
    vq.cv.notify_all();
    vu_thread.join();
    vu_async = false;
}

void Gs::vu_drain() const {
    if (!vu_async || vu_thread_flag) return;
    vq.drain();
}

void Gs::vu_send(uint32_t type, const uint32_t (&f)[6], const void* payload, size_t bytes) const {
    uint8_t* e = vq.reserve(sizeof(VHdr) + bytes);
    VHdr h{type, (uint32_t)bytes, {f[0], f[1], f[2], f[3], f[4], f[5]}};
    std::memcpy(e, &h, sizeof h);
    if (bytes) std::memcpy(e + sizeof h, payload, bytes);
    vq.commit(sizeof h + bytes);
}

void Gs::vif_mpg_flush() {
    if (vif_buf.empty()) return;
    const uint32_t f[6] = {mpg_addr};
    vu_send(V_MPG, f, vif_buf.data(), vif_buf.size());
    mpg_addr += (uint32_t)vif_buf.size();
    vif_buf.clear();
}

void Gs::vu_msc_run(uint32_t addr_bytes, uint32_t top, uint32_t itop) {
    if (addr_bytes != 0xFFFFFFFFu) last_mscal = addr_bytes;
    vu1_top = top;
    vu1_itop = itop;
    vu1.run(addr_bytes);   // 0xFFFFFFFF = MSCNT: continue after the last E-bit
}

void Gs::vu_loop() {
    if (std::getenv("MGO_PROFILE") && std::getenv("MGO_PROFILE_VU")) profiler_add_thread();
    uint64_t t = vq.tail.load(std::memory_order_relaxed);
    for (;;) {
        if (t == vq.head.load(std::memory_order_acquire)) {
            if (!vq.wait(t)) return;
            continue;
        }
        const size_t pos = (size_t)(t % vq.size);
        VHdr h;
        std::memcpy(&h, &vq.buf[pos], sizeof h);
        size_t used = sizeof h + h.bytes;
        const uint8_t* d = &vq.buf[pos + sizeof h];
        switch (h.type) {
            case SpscRing::PAD: used = vq.size - pos; break;
            case V_UNPACK: {
                const UnpackArgs u{h.f[0], h.f[1], h.f[2], h.f[3], h.f[4] & 0xFFFF, h.f[4] >> 16, h.f[5]};
                vif_unpack_exec(u, d, h.bytes);
                break;
            }
            case V_MPG:
                for (uint32_t k = 0; k + 4 <= h.bytes; k += 4) std::memcpy(&vu1_code[(h.f[0] + k) & (vu1_code.size() - 4)], d + k, 4);
                vu1.code_gen++;
                break;
            case V_ROWCOL:   // f0: 0 ROW / 1 COL, f1: index, f2: value
                (h.f[0] ? vif_col : vif_row)[h.f[1] & 3] = h.f[2];
                break;
            case V_MSC: vu_msc_run(h.f[0], h.f[1], h.f[2]); break;
            case V_GIF: gif_copy((int)h.f[0], d, h.bytes / 16); break;
            case V_GIFRESET:
                scan_path[0] = GifPath{};
                gif_reset_entry();
                break;
            case V_SNAP: {
                uint32_t disp[7];
                std::memcpy(disp, d, sizeof disp);
                snapshot_cmd(disp, (int)h.f[0]);
                break;
            }
            default: break;
        }
        t += SpscRing::round(used);
        vq.tail.store(t, std::memory_order_release);
    }
}
