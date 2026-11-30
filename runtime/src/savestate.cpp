// Savestates: the whole emulated machine in one file, to replay a moment of the
// game (e.g. a match spawn) as often as needed while debugging.
//
// Not stored: the memory card image (loading a state must never rewrite the
// user's card; headless debugging runs use a copy), host sockets (they come back
// as placeholders, see net.cpp), the disc image (reopened from --iso) and
// statistics. States hold game memory: they belong in disc/ (git-ignored).
#include "savestate.h"

#include <cstdio>
#include <cstring>

#include "devices.h"
#include "emu.h"
#include "gs.h"
#include "snd.h"
#include "hle.h"
#include "iop.h"
#include "kernel.h"
#include "serial.h"

namespace {
constexpr char MAGIC[8] = {'M', 'G', 'O', 'S', 'T', 'A', 'T', 'E'};
constexpr uint32_t VERSION = 1;

template <class IO> void cpu_io(IO& io, Cpu& c) { io.pod(c); }

template <class IO> void emu_io(IO& io, Emu& e) {
    cpu_io(io, e.cpu);
    io.vec(e.mem.ram);
    io.raw(e.mem.spr, sizeof e.mem.spr);
    io_map_pod(io, e.mem.hwreg);
    io.pod(e.vu0);
    io.pod(e.steps);
}

template <class IO> void kernel_io(IO& io, Kernel& k) {
    io.vec(k.threads);                       // Thread is plain data (state, counters, saved Cpu)
    if constexpr (!IO::writing) {            // (parked HLE calls aren't kept: they run again)
        for (auto& t : k.threads) if (t.state == ThreadState::HleWait) t.state = ThreadState::Ready;
        k.hle_wake.clear();
    }
    io_map_pod(io, k.semas);
    io.pod(k.current); io.pod(k.next_sema); io.pod(k.osd_config2);
    io.pod(k.heap_start); io.pod(k.heap_end);
    io_map_pod(io, k.user_syscalls);
    io.vec(k.syscall_frames);
    io_map(io, k.dmac_handlers, [&](std::vector<Kernel::Handler>& v) { io.vec(v); });
    io_map(io, k.intc_handlers, [&](std::vector<Kernel::Handler>& v) { io.vec(v); });
    io.vec(k.irq_frames);
    io_map_pod(io, k.alarms);
    k.alarm_min_ok = false;
    k.irq_seen = ~0ull;   // (recompute irq_pending after a load)
}

template <class IO> void devices_io(IO& io, Devices& d) {
    io.raw(d.timer, sizeof d.timer);
    io.raw(d.dma, sizeof d.dma);
    io.pod(d.d_ctrl); io.pod(d.d_stat); io.pod(d.d_pcr); io.pod(d.d_sqwc); io.pod(d.d_rbsr); io.pod(d.d_rbor);
    io.pod(d.d_stadr); io.pod(d.d_enable);
    io.pod(d.intc_stat); io.pod(d.intc_mask);
    io.pod(d.cycles); io.pod(d.next_vblank_start); io.pod(d.next_vblank_end); io.pod(d.vblanks); io.pod(d.timer_irqs);
}

template <class IO> void packet_io(IO& io, EePacket& p) {
    io.vec(p.pkt); io.pod(p.write_addr); io.vec(p.write_data);
}
}  // namespace

template <class IO> void Iop::state_io(IO& io) {
    io.vec(ram);
    io_map_pod(io, regs);
    io_seq(io, to_ee, [&](EePacket& p) { packet_io(io, p); });
    io_map(io, files, [&](OpenFile& f) { io.str(f.path); io.pod(f.entry); io.pod(f.pos); });
    io.pod(next_fd); io.raw(fio_buffers, sizeof fio_buffers); io.pod(bytes_read);
    io_map_pod(io, servers);
    io.pod(resets); io.pod(rebooting);
    io_seq(io, modules_loaded, [&](std::string& s) { io.str(s); });
    io.pod(js_status);
    io.pod(snd_status); io.pod(snd_queue); io.pod(snd_next); io.pod(snd_busy_frames);
    io_map(io, dbc_sockets, [&](DbcSocket& s) {
        io.pod(s.id); io.pod(s.flags); io.pod(s.type); io.pod(s.a); io.pod(s.b); io.pod(s.c); io.pod(s.rbuf1); io.pod(s.rbuf2);
        io.pod(s.card); io.str(s.name); io.pod(s.connected); io.pod(s.detect_calls);
    });
    io.pod(dbc_next); io.pod(dbc_status_table); io.pod(dbc_seq); io.pod(dbc_cards_seen);
    io.pod(vblanks_seen); io.pod(pad_seq);
    io_seq(io, deferred, [&](EePacket& p) { packet_io(io, p); });
}

bool save_state(Emu& e, const std::string& path) {
    std::FILE* f = std::fopen(path.c_str(), "wb");
    if (!f) return false;
    Writer w{f};
    w.raw(MAGIC, sizeof MAGIC);
    w.pod(VERSION);
    emu_io(w, e);
    kernel_io(w, *e.kernel);
    devices_io(w, *e.dev);
    gs_state_save(*e.gs, w);
    e.iop->state_io(w);
    net_state_save(w);
    {   // optional trailer (older states end before it): the sound banks loaded
        auto banks = snd_banks(e.iop->snd);
        w.raw("SND1", 4);
        w.count(banks.size());
        for (auto& [lba, slot] : banks) { w.pod(lba); w.pod(slot); }
        // ...and the music player / stream channels (optional too)
        std::vector<uint8_t> streams = snd_save_streams(e.iop->snd);
        w.raw("SNS1", 4);
        w.count(streams.size());
        if (!streams.empty()) w.raw(streams.data(), streams.size());
    }
    bool ok = w.ok;
    if (std::fclose(f) != 0) ok = false;
    return ok;
}

bool load_state(Emu& e, const std::string& path, std::string& error) {
    std::FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) { error = "cannot open " + path; return false; }
    Reader r{f};
    char magic[8];
    uint32_t version = 0;
    r.raw(magic, sizeof magic);
    r.pod(version);
    if (!r.ok || std::memcmp(magic, MAGIC, sizeof MAGIC) != 0) { error = path + " is not a savestate"; std::fclose(f); return false; }
    if (version != VERSION) { error = path + " was saved by another version of the runtime"; std::fclose(f); return false; }
    ee_code_release();
    emu_io(r, e);
    kernel_io(r, *e.kernel);
    e.kernel->refresh_handler_masks();
    devices_io(r, *e.dev);
    e.dev->tick_steps = e.steps & ~15ull;   // (device time is caught up to here)
    bool ok = r.ok && gs_state_load(*e.gs, r);
    if (ok) e.iop->state_io(r);
    if (ok) ok = r.ok && net_state_load(r);
    if (ok) {
        char tag[4] = {};
        Reader t{f};
        t.raw(tag, 4);
        if (t.ok && std::memcmp(tag, "SND1", 4) == 0) {
            std::vector<std::pair<uint32_t, uint32_t>> banks(t.count());
            for (auto& [lba, slot] : banks) { t.pod(lba); t.pod(slot); }
            e.iop->snd_restore(t.ok ? &banks : nullptr);
            char tag2[4] = {};
            t.raw(tag2, 4);
            if (t.ok && std::memcmp(tag2, "SNS1", 4) == 0) {
                size_t n = t.count();
                std::vector<uint8_t> streams(t.ok && n < (64u << 20) ? n : 0);
                if (!streams.empty()) t.raw(streams.data(), streams.size());
                if (t.ok) snd_load_streams(e.iop->snd, streams);
            }
        } else {
            e.iop->snd_restore(nullptr);
        }
    }
    std::fclose(f);
    if (!ok) error = path + " is truncated or damaged";
    return ok;
}
