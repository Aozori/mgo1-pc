#include "iop.h"

#include <cstdio>
#include <cstring>

#include "emu.h"

namespace {
constexpr uint32_t CMD_CHANGE_SADDR = 0x80000000u;
constexpr uint32_t CMD_SET_SREG = 0x80000001u;
constexpr uint32_t CMD_INIT = 0x80000002u;
constexpr uint32_t CMD_RESET = 0x80000003u;
constexpr uint32_t CMD_RPC_END = 0x80000008u;
constexpr uint32_t CMD_RPC_BIND = 0x80000009u;
constexpr uint32_t CMD_RPC_CALL = 0x8000000Au;
constexpr uint32_t CMD_RPC_RDATA = 0x8000000Cu;

uint32_t word(const std::vector<uint8_t>& p, size_t off) {
    uint32_t v = 0;
    if (off + 4 <= p.size()) std::memcpy(&v, &p[off], 4);
    return v;
}
}  // namespace

Iop::Iop(Emu& e) : emu(e) {
    regs[4] = 0x00070000u;   // SIF status: SIFINIT | CMDINIT | BOOTEND
    regs[2] = IOP_CMD_BUFFER;
}

uint8_t* Iop::iop_ptr(uint32_t a, uint32_t size) {
    a &= IOP_RAM_SIZE - 1;
    if (a + size > IOP_RAM_SIZE) return nullptr;
    return &ram[a];
}

uint32_t Iop::get_reg(uint32_t r) {
    // SIF status (reg 4): after a reset, the IOP has "finished booting" by the time
    // the EE looks again -> SIFINIT | CMDINIT | BOOTEND come back.
    if (r == 4 && rebooting) {
        regs[4] |= 0x00070000u;
        rebooting = false;
        if (trace) std::printf("[iop] reboot complete (SIF status 0x%08X)\n", regs[4]);
    }
    auto it = regs.find(r);
    return it == regs.end() ? 0 : it->second;
}

void Iop::set_reg(uint32_t r, uint32_t v) {
    if (r == 4) {
        // EE writes to the SIF status register clear the bits written (write-1-to-clear).
        regs[4] &= ~v;
        if (trace) std::printf("[iop] SIF status clear 0x%08X -> 0x%08X\n", v, regs[4]);
        return;
    }
    regs[r] = v;
    if (trace) std::printf("[iop] SIF reg 0x%08X <- 0x%08X\n", r, v);
}

uint32_t Iop::ee_receive_buffer() {
    uint32_t st = get_reg(0x80000001u);       // EE receive structure (set by sceSifInitCmd)
    if (!st) return 0;
    return emu.mem.read32(st);                // first field: receive buffer pointer
}

void Iop::dma_from_ee(uint32_t src, uint32_t dest, uint32_t size) {
    if (size > IOP_RAM_SIZE) size = IOP_RAM_SIZE;
    std::vector<uint8_t> buf(size);
    for (uint32_t i = 0; i < size; i++) buf[i] = emu.mem.read8(src + i);
    if (uint8_t* p = iop_ptr(dest, size)) std::memcpy(p, buf.data(), size);
    if ((dest & (IOP_RAM_SIZE - 1)) == IOP_CMD_BUFFER) command(buf);
}

void Iop::send_to_ee(uint32_t cid, const std::vector<uint32_t>& payload, uint32_t opt) {
    uint32_t psize = 16 + (uint32_t)payload.size() * 4;
    std::vector<uint8_t> p(psize, 0);
    uint32_t hdr[4] = {psize & 0xFF, 0, cid, opt};
    std::memcpy(p.data(), hdr, 16);
    if (!payload.empty()) std::memcpy(p.data() + 16, payload.data(), payload.size() * 4);
    EePacket e;
    e.pkt = std::move(p);
    to_ee.push_back(std::move(e));
}

void Iop::command(const std::vector<uint8_t>& pkt) {
    uint32_t cid = word(pkt, 8), opt = word(pkt, 12);
    switch (cid) {
        case CMD_INIT:
            if (trace) std::printf("[iop] cmd INIT opt=%u (EE word 0x%08X)\n", opt, word(pkt, 16));
            if (opt == 1) send_to_ee(CMD_SET_SREG, {0u, 1u});   // SIF register 0 = RPC ready
            break;
        case CMD_RPC_BIND: rpc_bind(pkt); break;
        case CMD_RPC_CALL: rpc_call(pkt); break;
        case CMD_RPC_RDATA: rpc_rdata(pkt); break;
        case CMD_RESET: {
            // Packet: header, u32 arg length, u32 mode, then the boot argument string
            // (e.g. "rom0:UDNL cdrom0:\MODULES\DNAS300.IMG").
            std::string arg;
            for (size_t i = 24; i < pkt.size() && pkt[i]; i++) arg += (char)pkt[i];
            if (trace) std::printf("[iop] cmd RESET: IOP reboot with \"%s\"\n", arg.c_str());
            // A reboot wipes the IOP side of SIF: the EE's init runs again from scratch.
            regs.erase(0x80000000u);
            regs.erase(0x80000001u);
            regs.erase(0x80000002u);
            servers.clear();
            to_ee.clear();
            resets++;
            rebooting = true;
            break;
        }
        case CMD_SET_SREG: {
            uint32_t reg = word(pkt, 16), val = word(pkt, 20);
            if (trace) std::printf("[iop] cmd SET_SREG %u = 0x%X\n", reg, val);
            // jsifman: the EE announces its user-command handlers in software
            // register 8 and the IOP module answers with its own (0 = control,
            // 1 = sound/buffer channel, 2 = disc streaming).
            if (reg == 8) send_to_ee(CMD_SET_SREG, {8u, 0x7u});
            break;
        }
        case CMD_CHANGE_SADDR:
            if (trace) std::printf("[iop] cmd 0x%08X (ignored)\n", cid);
            break;
        default:
            if (cid < 0x80000000u) { jsifman(cid, opt, pkt); break; }
            if (trace) std::printf("[iop] unknown command 0x%08X (size %zu)\n", cid, pkt.size());
            break;
    }
}

void Iop::rpc_bind(const std::vector<uint8_t>& pkt) {
    uint32_t rec_id = word(pkt, 0x10), pkt_addr = word(pkt, 0x14), rpc_id = word(pkt, 0x18);
    uint32_t client = word(pkt, 0x1C), sid = word(pkt, 0x20);
    RpcServer& s = servers[sid];
    if (!s.handle) {
        uint32_t n = (uint32_t)servers.size() - 1;
        s.sid = sid;
        s.handle = 0x00010000u + n * 0x40;
        s.buffer = IOP_SERVER_BUFFERS + n * IOP_SERVER_BUFFER_SIZE;
        if (trace) std::printf("[iop] RPC bind sid 0x%08X -> server 0x%X, buffer 0x%X\n", sid, s.handle, s.buffer);
    }
    send_to_ee(CMD_RPC_END, {rec_id, pkt_addr, rpc_id, client, CMD_RPC_BIND, s.handle, s.buffer, 0});
}

void Iop::rpc_call(const std::vector<uint8_t>& pkt) {
    uint32_t rec_id = word(pkt, 0x10), pkt_addr = word(pkt, 0x14), rpc_id = word(pkt, 0x18);
    uint32_t client = word(pkt, 0x1C), fn = word(pkt, 0x20), send_size = word(pkt, 0x24);
    uint32_t recv = word(pkt, 0x28), recv_size = word(pkt, 0x2C), server = word(pkt, 0x34);

    const RpcServer* s = nullptr;
    for (auto& [sid, srv] : servers) if (srv.handle == server) s = &srv;
    uint32_t sid = s ? s->sid : 0;

    char key[48];
    std::snprintf(key, sizeof key, "%08X:%u", sid, fn);
    if (++rpc_log[key] == 1 && trace) {
        std::printf("[iop] RPC call sid 0x%08X fn %u send %u recv %u -> EE 0x%08X", sid, fn, send_size, recv_size, recv);
        if (s && send_size) {
            const uint8_t* d = iop_ptr(s->buffer, send_size < 32 ? send_size : 32);
            if (d) {
                std::printf("  data:");
                for (uint32_t i = 0; i < (send_size < 32 ? send_size : 32); i++) std::printf(" %02X", d[i]);
            }
        }
        std::printf("\n");
    }
    if (s) const_cast<RpcServer*>(s)->calls++;

    // Result: zeroed by default (status 0 = success for most SDK calls), then
    // filled in by the per-server HLE below.
    std::vector<uint8_t> out(recv_size, 0);
    const uint8_t* in = s ? iop_ptr(s->buffer, send_size) : nullptr;
    hle_server(sid, fn, in, send_size, out);
    if (recv && recv_size)
        for (uint32_t i = 0; i < recv_size; i++) emu.mem.write8(recv + i, out[i]);
    send_to_ee(CMD_RPC_END, {rec_id, pkt_addr, rpc_id, client, CMD_RPC_CALL, server, 0, 0});
    // Asynchronous completions (file I/O) go after the RPC's own end packet.
    for (auto& p : deferred) to_ee.push_back(std::move(p));
    deferred.clear();
}

void Iop::hle_server(uint32_t sid, uint32_t fn, const uint8_t* in, uint32_t in_size, std::vector<uint8_t>& out) {
    auto put32 = [&](size_t off, uint32_t v) { if (off + 4 <= out.size()) std::memcpy(&out[off], &v, 4); };
    auto in_str = [&](size_t off) {
        std::string s;
        for (size_t i = off; in && i < in_size && in[i]; i++) s += (char)in[i];
        return s;
    };
    switch (sid) {
        case 0x80000006:   // LOADFILE (module loader)
            if (fn == 255) {                        // version query: EE expects "3000"
                const char v[4] = {'3', '0', '0', '0'};
                for (size_t i = 0; i < 4 && i < out.size(); i++) out[i] = (uint8_t)v[i];
            } else {
                // Module load requests carry the path at +8 (args follow).
                std::string path = in_str(8);
                modules_loaded.push_back(path);
                if (trace) std::printf("[iop] LOADFILE fn %u: load \"%s\" -> ok\n", fn, path.c_str());
                put32(0, (uint32_t)modules_loaded.size());   // result: module id (>= 0 = success)
                put32(4, 0);                                  // module's own result
            }
            break;
        case 0x80000001:   // FILEIO
            fileio(fn, in, in_size, out);
            break;
        case 0x80001300:   // dbcman control (dbc.cpp)
            dbc_control(fn, in, in_size, out);
            break;
        case 0x50494C42:   // "BLIP": Logitech lgaud.irx (USB headset audio, voice chat)
            // lgAudInit (stage code) asks fn 0x10 for the driver version and halts the
            // game ("wrong version of lgaud.irx! system halted") unless word 2 of the
            // reply is 0x010A0600 (1.10.6). Everything else answers zeros: no headset.
            if (fn == 0x10) put32(8, 0x010A0600u);
            if (trace && ++lgaud_logged <= 16) std::printf("[iop] lgaud fn 0x%X (%u bytes)\n", fn, in_size);
            break;
        case 0x80001101:   // netcnfif: network configuration (netcnf.cpp)
            netcnfif(fn, in, in_size, out);
            break;
        case 0x8000131C:   // dbcman send: device operations (dbc.cpp)
            dbc_send(in, in_size);
            break;
        case 0x8000131E: case 0x8000131F:   // dbcman: pad actuators (dbc.cpp)
            dbc_actuator(in, in_size);
            break;
        case 0x80000211:   // usbkb: USB keyboard driver (libusbkb)
            usbkb(fn, in, in_size, out);
            break;
        default:
            break;   // zeroed result
    }
}

// ---------------------------------------------------------------------------
// File I/O server (SDK "Stdio" library, FileIO_* in ghidra/symbols.txt).
// Request header: +0 sema (negated = no-wait), +4 EE result pointer, +8 result
// size (4), +0xC IOP fd / open mode. open: +0x10 arg, +0x14 path[1024].
// read: +0x10 EE buffer, +0x14 size. lseek: +0x10 offset, +0x14 whence.
// The immediate RPC reply (4 bytes) must be non-zero = accepted; the result
// arrives later as command 0x80000011 with a record in the EE buffer:
// {sema, op (= fn), result ptr, result size, result @+0x10, op-specific...}.

namespace {
uint32_t in_word(const uint8_t* in, uint32_t size, uint32_t off) {
    uint32_t v = 0;
    if (in && off + 4 <= size) std::memcpy(&v, in + off, 4);
    return v;
}
}  // namespace

void Iop::fileio_complete(const uint8_t* in, uint32_t op, int32_t result) {
    std::vector<uint8_t> rec(0x80, 0);
    uint32_t words[5] = {in_word(in, 0x20, 0), op, in_word(in, 0x20, 4), in_word(in, 0x20, 8), (uint32_t)result};
    if (words[3] > 0x40) words[3] = 4;
    std::memcpy(rec.data(), words, sizeof words);
    EePacket p;
    uint32_t hdr[5] = {0x14, 0, 0x80000011u, 0, 0};
    p.pkt.resize(0x14);
    std::memcpy(p.pkt.data(), hdr, 0x14);
    p.write_addr = fio_buffers[0];
    p.write_data = std::move(rec);
    deferred.push_back(std::move(p));
}

void Iop::fileio(uint32_t fn, const uint8_t* in, uint32_t in_size, std::vector<uint8_t>& out) {
    auto put32 = [&](size_t off, uint32_t v) { if (off + 4 <= out.size()) std::memcpy(&out[off], &v, 4); };
    if (fn == 255) {   // init: EE completion buffers; reply version "3000", single-buffer mode
        fio_buffers[0] = in_word(in, in_size, 0);
        fio_buffers[1] = in_word(in, in_size, 4);
        const char v[4] = {'3', '0', '0', '0'};
        for (size_t i = 0; i < 4 && i < out.size(); i++) out[i] = (uint8_t)v[i];
        put32(4, 0);
        if (trace) std::printf("[iop] FILEIO init: EE buffers 0x%08X 0x%08X\n", fio_buffers[0], fio_buffers[1]);
        return;
    }
    put32(0, 1);   // accepted
    int32_t result = -5;   // EIO for anything not handled
    switch (fn) {
        case 0: {  // open
            std::string path;
            for (uint32_t i = 0x14; in && i < in_size && in[i]; i++) path += (char)in[i];
            size_t colon = path.find(':');
            std::string dev = colon == std::string::npos ? "" : path.substr(0, colon);
            std::string rest = colon == std::string::npos ? path : path.substr(colon + 1);
            OpenFile f;
            f.path = path;
            if ((dev == "cdrom0" || dev == "cdrom") && iso.find(rest, f.entry)) {
                result = next_fd++;
                files[result] = f;
            } else {
                result = -2;   // ENOENT
            }
            if (trace) std::printf("[iop] FILEIO open \"%s\" mode 0x%X -> %d%s\n", path.c_str(),
                                   in_word(in, in_size, 0xC), result,
                                   result < 0 ? (iso.is_open() ? " (not found)" : " (no ISO; use --iso)") : "");
            break;
        }
        case 1: {  // close
            int fd = (int)in_word(in, in_size, 0xC);
            result = files.erase(fd) ? 0 : -9;
            break;
        }
        case 2: {  // read
            int fd = (int)in_word(in, in_size, 0xC);
            uint32_t buf = in_word(in, in_size, 0x10), size = in_word(in, in_size, 0x14);
            auto it = files.find(fd);
            if (it == files.end()) { result = -9; break; }
            std::vector<uint8_t> data(size);
            size_t got = iso.read(it->second.entry, it->second.pos, data.data(), size);
            for (size_t i = 0; i < got; i++) emu.mem.write8(buf + (uint32_t)i, data[i]);
            it->second.pos += got;
            bytes_read += got;
            result = (int32_t)got;
            if (trace) std::printf("[iop] FILEIO read fd %d: %u bytes -> EE 0x%08X (got %zu)\n", fd, size, buf, got);
            break;
        }
        case 4: {  // lseek
            int fd = (int)in_word(in, in_size, 0xC);
            int32_t off = (int32_t)in_word(in, in_size, 0x10);
            uint32_t whence = in_word(in, in_size, 0x14);
            auto it = files.find(fd);
            if (it == files.end()) { result = -9; break; }
            int64_t base = whence == 0 ? 0 : whence == 1 ? (int64_t)it->second.pos : (int64_t)it->second.entry.size;
            int64_t np = base + off;
            if (np < 0) np = 0;
            it->second.pos = (uint64_t)np;
            result = (int32_t)np;
            break;
        }
        case 23: {  // devctl {sema, result ptr, size, name @0xC (0x800 bytes), cmd @0x80C, ...}
            std::string name;
            for (uint32_t i = 0xC; in && i < in_size && i < 0x80C && in[i]; i++) name += (char)in[i];
            uint32_t cmd = in_word(in, in_size, 0x80C);
            if (trace) std::printf("[iop] FILEIO devctl \"%s\" cmd 0x%X\n", name.c_str(), cmd);
            // Quitting online mode (End Online Mode -> YES) powers the network adapter off
            // (DDIOC_OFF) before the game hands the console back to the disc's menu
            // (SLUS_212.43, the boot program): the run ends there (main loop).
            if (name.compare(0, 4, "dev9") == 0 && cmd == 0x4402) { left_online = true; result = 0; }
            break;
        }
        default:
            if (trace) std::printf("[iop] FILEIO fn %u not implemented (-> EIO)\n", fn);
            break;
    }
    fileio_complete(in, fn, result);
}

void Iop::rpc_rdata(const std::vector<uint8_t>& pkt) {
    uint32_t rec_id = word(pkt, 0x10), pkt_addr = word(pkt, 0x14), rpc_id = word(pkt, 0x18);
    uint32_t client = word(pkt, 0x1C), src = word(pkt, 0x20), dest = word(pkt, 0x24), size = word(pkt, 0x28);
    if (trace) std::printf("[iop] RPC rdata IOP 0x%08X -> EE 0x%08X (%u bytes)\n", src, dest, size);
    if (const uint8_t* p = iop_ptr(src, size))
        for (uint32_t i = 0; i < size; i++) emu.mem.write8(dest + i, p[i]);
    send_to_ee(CMD_RPC_END, {rec_id, pkt_addr, rpc_id, client, CMD_RPC_RDATA, 0, 0, 0});
}

// ---------------------------------------------------------------------------
// USB keyboard server (Sony libusbkb 3.0.2 in MGS3_N at 0x001E6838-0x001E7D80).
// Requests: 16 bytes, byte 0 = keyboard number, byte 1 = argument. Replies (the
// library's completion handlers at 0x001E7138 / 0x001E7190 read them):
//   1 GetInfo     0x90 bytes: max keyboards, connected count, one status byte each (1 = connected)
//   2 Read        0x50 bytes: LED state, key count (0 = no new data), modifiers, 0,
//                 key usages (a HID boot report's six keys)
//   3 GetLocation 0x10 bytes (USB port; zeros)
//   4 SetLEDStatus, 5 SetLEDMode (request byte 1; the reply echoes it in byte 1),
//   6 ClearRbuf (drops queued reports)
// The game's daemon (0x00104DE8) takes the first connected keyboard, sets character
// mode (the library turns reports into newly pressed keys, with its own key repeat)
// and polls Read.
void Iop::usbkb(uint32_t fn, const uint8_t* in, uint32_t size, std::vector<uint8_t>& out) {
    auto put = [&](size_t i, uint8_t v) { if (i < out.size()) out[i] = v; };
    if (kb_trace && fn != 2)   // (GetInfo / ClearRbuf after the start: the game set the keyboard up again)
        std::printf("[kbd] vblank %llu: fn %u%s\n", (unsigned long long)vblanks_seen, fn,
                    fn == 1 ? " GetInfo" : fn == 4 ? " SetLEDStatus" : fn == 5 ? " SetLEDMode" : fn == 6 ? " ClearRbuf" : "");
    switch (fn) {
        case 1:
            put(0, 1);
            put(1, kb_attached ? 1 : 0);
            put(2, kb_attached ? 1 : 0);
            break;
        case 2:
            if (kb_reads++ == 0) std::printf("[kbd] the game reads the USB keyboard%s\n", kb_attached ? "" : " (none attached)");
            put(0, kb_led);
            if (!kb_reports.empty()) {
                KbReport r = kb_reports.front();
                kb_reports.pop_front();
                kb_mods = r.b[0];
                put(1, 6);
                put(2, r.b[0]);
                for (int k = 0; k < 6; k++) put(4 + (size_t)k, r.b[2 + k]);
                kb_sent++;
                if (kb_trace) std::printf("[kbd] vblank %llu read %llu: mods %02X keys %02X %02X\n", (unsigned long long)vblanks_seen,
                                          (unsigned long long)kb_reads, r.b[0], r.b[2], r.b[3]);
            } else {
                put(1, 0);
                put(2, kb_mods);
            }
            break;
        case 4: case 5:
            // The completion handlers (0x001E7758 / 0x001E7778) fail the call unless reply
            // byte 1 echoes the value sent; on a failed LED call the game's keyboard actor
            // starts over (GetInfo, setup, a ~1 s wait), which it does whenever a text box
            // sets the Caps Lock LED.
            if (in && size > 1) {
                put(1, in[1]);
                if (fn == 4) kb_led = in[1];
            }
            break;
        case 6: kb_reports.clear(); break;
        default: break;
    }
}
