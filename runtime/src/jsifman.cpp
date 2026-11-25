// HLE of Konami's "jsifman" IOP module (loaded from MODULES\MODNCD.IPK, which is
// encrypted and unpacked on the IOP by PLD.IRX). It talks to the EE library of
// the same name with *user* SIF commands instead of RPC:
//
//   handshake  The EE registers its command handlers (0 = control, 1 = stream
//              completion) and announces them with SET_SREG(8, mask). The IOP
//              answers SET_SREG(8, its mask); the EE waits for bit 2 (streaming)
//              and bit 1 (buffer channel) before using them (see iop.cpp).
//   cmd 2      Disc streaming. opt = sub-operation; the EE first sets bits 19..23
//              of the status word S[0] (busy | sub << 20) and polls until they
//              clear. S is an uncached block in EE memory given by sub 8.
//                8  init: data[0] = S
//                6  open: data = path ("cdrom0:\MGS\STAGE.DAT;1") -> S[4] = disc LSN or -1
//                1  read: data = slot record {lsn, dest, done, chunk, total, slot, flag}
//                2  continue: the EE's reply after each chunk, {lsn, dest, done, chunk, total, slot}
//                4  cancel: data[5] = slot
//                5  read the console clock -> S[4..5] = sceCdCLOCK (BCD)
//                3, 0xB  misc (parameter / reset), acknowledged
//              Slot n's record lives at S + 0x20 + n*0x20; word 5 (0x80000) is its
//              busy flag. Per-slot callbacks are at S[0x20+n] (arg S[0x23+n]).
//              After each chunk the IOP updates the record and sends cmd 1 with
//              opt = (slot << 16) | 1; the EE calls the slot's callback and replies
//              with sub 2. When done == total the slot's busy flag is cleared.
//   cmd 1      Sound driver setup (EE library at 0x00180A48): sub 0 gives the driver's
//              status block and the EE's command ring (see Iop::vblank below).
//   cmd 0      Control/ping. Logged only.
#include <algorithm>
#include <array>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <string>
#include <ctime>

#include "emu.h"
#include "iop.h"
#include "snd.h"

namespace {
uint32_t pkt_word(const std::vector<uint8_t>& p, size_t off) {
    uint32_t v = 0;
    if (off + 4 <= p.size()) std::memcpy(&v, &p[off], 4);
    return v;
}
constexpr uint32_t STATUS_BITS = 0x00F80000u;   // busy (bit 19) | sub-operation (bits 20..23)
constexpr uint32_t SLOT_BUSY = 0x00080000u;
constexpr uint32_t SECTOR = 2048;
}  // namespace

void Iop::js_stream_chunk(int slot) {
    uint32_t rec = js_status + 0x20 + (uint32_t)slot * 0x20;
    uint32_t lsn = emu.mem.read32(rec), dest = emu.mem.read32(rec + 4), done = emu.mem.read32(rec + 8);
    uint32_t chunk = emu.mem.read32(rec + 12), total = emu.mem.read32(rec + 16);
    if (chunk == 0) chunk = SECTOR;
    uint32_t n = done < total ? std::min(chunk, total - done) : 0;
    uint32_t sectors = (n + SECTOR - 1) / SECTOR;
    std::vector<uint8_t> data;
    if (n && !iso.read_lsn(lsn, sectors, data)) {
        if (trace) std::printf("[jsifman] read slot %d: LSN %u x%u failed (no --iso?)\n", slot, lsn, sectors);
        data.assign((size_t)sectors * SECTOR, 0);
    }
    for (uint32_t i = 0; i < n; i++) emu.mem.write8(dest + i, data[i]);
    emu.mem.write32(rec, lsn + sectors);
    emu.mem.write32(rec + 4, dest + n);
    emu.mem.write32(rec + 8, done + n);
    js_chunks++;
    js_bytes += n;
    send_to_ee(1, {}, ((uint32_t)slot << 16) | 1);
}

void Iop::jsifman(uint32_t cid, uint32_t opt, const std::vector<uint8_t>& pkt) {
    js_ops[(cid << 8) | (opt & 0xFF)]++;
    bool first = js_ops[(cid << 8) | (opt & 0xFF)] == 1;
    auto d = [&](int i) { return pkt_word(pkt, 16 + 4 * (size_t)i); };
    uint32_t S = js_status;
    auto clear_status = [&] { if (S) emu.mem.write32(S, emu.mem.read32(S) & ~STATUS_BITS); };

    if (cid == 1 && opt == 0) {   // sound driver setup: {status block, size, command ring, size}
        snd_status = d(0) & 0x1FFFFFFFu;
        snd_queue = d(2) & 0x1FFFFFFFu;
        snd_next = emu.mem.read32(snd_queue);
        if (trace) std::printf("[jsifman] sound driver: status 0x%08X (%u bytes), command ring 0x%08X (%u bytes)\n", snd_status,
                               d(1), snd_queue, d(3));
        return;
    }
    if (cid != 2) {
        if (trace && first) {
            std::printf("[jsifman] cmd %u sub %u (not emulated) data:", cid, opt);
            for (int i = 0; i < 6; i++) std::printf(" %08X", d(i));
            std::printf("\n");
        }
        return;
    }

    switch (opt) {
        case 8:   // init
            js_status = S = d(0) & 0x1FFFFFFFu;
            if (trace) std::printf("[jsifman] stream init, status block 0x%08X\n", S);
            clear_status();
            break;
        case 6: {   // open(path) -> disc LSN
            std::string path;
            for (size_t i = 16; i < pkt.size() && pkt[i]; i++) path += (char)pkt[i];
            uint32_t lsn = 0xFFFFFFFFu;
            IsoEntry e;
            size_t colon = path.find(':');
            if (path.compare(0, 5, "cdrom") == 0 && colon != std::string::npos && iso.is_open() &&
                iso.find(path.substr(colon + 1), e) && !e.dir)
                lsn = e.lba;
            if (trace) {
                if (lsn != 0xFFFFFFFFu) std::printf("[jsifman] open \"%s\" -> LSN %u (%u bytes)\n", path.c_str(), lsn, e.size);
                else std::printf("[jsifman] open \"%s\" -> not found\n", path.c_str());
            }
            if (S) emu.mem.write32(S + 0x10, lsn);
            clear_status();
            break;
        }
        case 1: {   // read request
            int slot = (int)d(5);
            if (slot < 0 || slot > 2 || !S) { clear_status(); break; }
            uint32_t rec = S + 0x20 + (uint32_t)slot * 0x20;
            for (int i = 0; i < 5; i++) emu.mem.write32(rec + 4 * (uint32_t)i, d(i));
            emu.mem.write32(rec + 20, SLOT_BUSY);
            emu.mem.write32(rec + 24, d(6));
            js_reads++;
            if (trace && js_reads <= 20)
                std::printf("[jsifman] read slot %d: LSN %u, %u bytes (chunk %u) -> EE 0x%08X, flag %u\n", slot, d(0), d(4), d(3),
                            d(1), d(6));
            clear_status();
            js_stream_chunk(slot);
            break;
        }
        case 2: {   // continue after a chunk (the EE's callback may have changed the record)
            int slot = (int)d(5);
            if (slot < 0 || slot > 2 || !S) break;
            uint32_t rec = S + 0x20 + (uint32_t)slot * 0x20;
            for (int i = 0; i < 5; i++) emu.mem.write32(rec + 4 * (uint32_t)i, d(i));
            if (emu.mem.read32(rec + 20) == 0) break;            // cancelled meanwhile
            if (d(2) < d(4)) js_stream_chunk(slot);
            else emu.mem.write32(rec + 20, 0);                    // finished: slot idle
            break;
        }
        case 4: {   // cancel slot
            int slot = (int)d(5);
            if (slot >= 0 && slot <= 2 && S) emu.mem.write32(S + 0x20 + (uint32_t)slot * 0x20 + 20, 0);
            clear_status();
            break;
        }
        case 5: {   // read the console clock: sceCdCLOCK {stat, sec, min, hour, pad, day, month, year}, BCD
            // The PS2 RTC keeps Japan time (UTC+9); the game turns it into seconds
            // (a zero clock gives a negative time and breaks its buffer shuffle).
            std::time_t now = host_time() + 9 * 3600;
            std::tm t = *std::gmtime(&now);
            auto bcd = [](int v) { return (uint8_t)(((v / 10) << 4) | (v % 10)); };
            uint8_t clk[8] = {0, bcd(t.tm_sec), bcd(t.tm_min), bcd(t.tm_hour), 0, bcd(t.tm_mday), bcd(t.tm_mon + 1),
                              bcd(t.tm_year % 100)};
            if (S) for (int i = 0; i < 8; i++) emu.mem.write8(S + 0x10 + (uint32_t)i, clk[i]);
            if (trace && first) std::printf("[jsifman] read clock\n");
            clear_status();
            break;
        }
        default:
            if (trace && first) std::printf("[jsifman] stream sub %u data %08X %08X (acknowledged)\n", opt, d(0), d(1));
            clear_status();
            break;
    }
}

// Sound driver, once per frame: consume the EE's command ring. Ring layout: u32
// write index, then 256 entries of {cmd, a, b, c} (cmd >> 24 = command). Nothing
// is played yet; the driver's state word (status + 0x80) is kept consistent so
// the EE's waits finish. State 0/2 = idle, 3 = loading, 1 = error.
//   0x4C  load a sound bank (a = destination/ID, b, c = disc position | sequence):
//         the EE polls 0x4D until it has seen the driver busy and then idle again.
void Iop::vblank() {
    pad_vblank(++vblanks_seen);
    if (!snd_queue || !snd_status) return;
    if (snd_busy_frames > 0 && --snd_busy_frames == 0) emu.mem.write32(snd_status + 0x80, 2);
    uint32_t head = emu.mem.read32(snd_queue) & 0xFF;
    while (snd_next != head) {
        uint32_t e = snd_queue + 0x10 + snd_next * 0x10;
        uint32_t cmd = emu.mem.read32(e);
        uint32_t op = cmd >> 24;
        if (++snd_cmds[op] == 1 && trace)
            std::printf("[sound] cmd 0x%02X (0x%08X) %08X %08X %08X\n", op, cmd, emu.mem.read32(e + 4), emu.mem.read32(e + 8),
                        emu.mem.read32(e + 12));
        // MGO_SND_LOG=file: every command with the VBlank it was seen at (sound driver research).
        static FILE* snd_log = std::getenv("MGO_SND_LOG") ? std::fopen(std::getenv("MGO_SND_LOG"), "w") : nullptr;
        if (snd_log)
            std::fprintf(snd_log, "%llu %08X %08X %08X %08X\n", (unsigned long long)vblanks_seen, cmd, emu.mem.read32(e + 4),
                         emu.mem.read32(e + 8), emu.mem.read32(e + 12));
        if (op == 0x4C) {
            emu.mem.write32(snd_status + 0x80, 3);
            snd_busy_frames = 4;
            // a = absolute disc sector of the stage's sound section, c = destination slot.
            if (snd && !snd_load_bank(snd, iso, emu.mem.read32(e + 4), emu.mem.read32(e + 12)) && trace)
                std::printf("[sound] no bank at sector 0x%X\n", emu.mem.read32(e + 4));
        } else if (snd && op >= 0x80 && op <= 0xA7) {
            // Music: the start reads the song's header, a feed its blocks, from EE memory.
            uint32_t a = emu.mem.read32(e + 4), b = emu.mem.read32(e + 8);
            std::vector<uint8_t> data;
            uint32_t n = op == 0x92 && a ? 0x800 : op == 0x97 ? std::min<uint32_t>(b, 64) * snd_music_block(snd) : 0;
            data.resize(n);
            for (uint32_t i = 0; i < n; i++) data[i] = emu.mem.read8((a & 0x1FFFFFFFu) + i);
            snd_music_command(snd, cmd, a, b, data);
        } else if (snd && op >= 0xC0 && op <= 0xDC) {
            // VAG streams: the start reads the header, a feed its chunks, from EE memory.
            uint32_t a = emu.mem.read32(e + 4), b = emu.mem.read32(e + 8);
            std::vector<uint8_t> data;
            uint32_t n = op == 0xCD ? 0x40 : op == 0xD2 ? std::min<uint32_t>(b, 16) * (snd_stream_stereo(snd, cmd & 1) ? 0x1000 : 0x800) : 0;
            data.resize(n);
            for (uint32_t i = 0; i < n; i++) data[i] = emu.mem.read8((a & 0x1FFFFFFFu) + i);
            snd_stream_command(snd, cmd, a, b, data);
        } else if (snd) {
            snd_command(snd, cmd, emu.mem.read32(e + 4), emu.mem.read32(e + 8), emu.mem.read32(e + 12));
        }
        snd_next = (snd_next + 1) & 0xFF;
    }
    // MGO_SND_INJECT="VBLANK:CMD:A:C,..." (hex, VBLANK decimal): extra commands for testing
    // effects without playing (e.g. the IDs from an MGO_SND_LOG of a real session).
    if (snd) {
        static std::vector<std::array<uint32_t, 4>> inject = [] {
            std::vector<std::array<uint32_t, 4>> v;
            if (const char* e = std::getenv("MGO_SND_INJECT")) {
                std::string s = e;
                size_t p = 0;
                while (p < s.size()) {
                    size_t q = s.find(',', p);
                    std::string item = s.substr(p, q == std::string::npos ? std::string::npos : q - p);
                    unsigned long long vb = 0, cmd = 0, a = 0, c = 0;
                    if (std::sscanf(item.c_str(), "%llu:%llx:%llx:%llx", &vb, &cmd, &a, &c) >= 2)
                        v.push_back({(uint32_t)vb, (uint32_t)cmd, (uint32_t)a, (uint32_t)c});
                    if (q == std::string::npos) break;
                    p = q + 1;
                }
            }
            return v;
        }();
        for (auto& x : inject)
            if (x[0] == vblanks_seen) snd_command(snd, x[1], x[2], 0, x[3]);
        // The stream channels' status, where the driver writes it (the EE answers its stream
        // queries 0xC8-0xD5 from these words and feeds a channel only as they allow).
        {
            uint32_t t[88];
            snd_effect_status(snd, t);
            for (int k = 0; k < 88; k++) emu.mem.write32(snd_status + 0x8C + (uint32_t)k * 4, t[k]);
        }
        {
            uint32_t w[11];
            snd_music_status(snd, w);
            for (int k = 0; k < 11; k++) emu.mem.write32(snd_status + (uint32_t)k * 4, w[k]);
        }
        for (int ch = 0; ch < 2; ch++) {
            uint32_t w[6];
            snd_stream_status(snd, ch, w);
            for (int k = 0; k < 6; k++) emu.mem.write32(snd_status + 0x50 + (uint32_t)ch * 0x18 + (uint32_t)k * 4, w[k]);
        }
    }
    snd_vblank(snd);
}

void Iop::snd_restore(const std::vector<std::pair<uint32_t, uint32_t>>* saved) {
    if (!snd) return;
    snd_stop_all(snd);
    if (saved) {   // (newer savestates list them, oldest first; earlier versions logged repeats)
        std::vector<std::pair<uint32_t, uint32_t>> order;
        for (auto& e : *saved) {
            order.erase(std::remove_if(order.begin(), order.end(), [&](auto& o) { return o.first == e.first; }), order.end());
            order.push_back(e);
        }
        for (auto& [lba, slot] : order) snd_load_bank(snd, iso, lba, slot);
        return;
    }
    // Older savestates: the latest bank load per slot still in the ring's history...
    std::map<uint32_t, uint32_t> found;   // slot -> sector
    if (snd_queue) {
        uint32_t head = emu.mem.read32(snd_queue) & 0xFF;
        for (uint32_t k = 0; k < 256; k++) {
            uint32_t e = snd_queue + 0x10 + ((head + k) & 0xFF) * 0x10;   // oldest first
            if (emu.mem.read32(e) >> 24 == 0x4C) found[emu.mem.read32(e + 12)] = emu.mem.read32(e + 4);
        }
    }
    // ...and the map's: after a stage load, stream slot 2's last sector is where the map
    // stage's sound section starts (checked: it must hold a bank).
    if (js_status && !found.count(0x800000)) {
        uint32_t lsn = emu.mem.read32(js_status + 0x20 + 2 * 0x20);
        std::vector<uint8_t> sec;
        if (lsn && iso.read_lsn(lsn, 1, sec) && sec.size() >= 4 && std::memcmp(sec.data(), "IPSQ", 4) == 0) found[0x800000] = lsn;
    }
    // ...and with no rule stage bank known: the menu's. Its first two banks (shared sounds,
    // IDs 0-58; characters and weapons, 100-595) are laid out as every rule stage's.
    if (!found.count(0x600000) && !found.count(0x400000)) {
        if (uint32_t lba = snd_find_stage_bank(iso, "ntmenu2")) found[0x600000] = lba;
    }
    for (auto& [slot, lba] : found) snd_load_bank(snd, iso, lba, slot);
}
