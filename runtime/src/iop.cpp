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

void Iop::send_to_ee(uint32_t cid, const std::vector<uint32_t>& payload) {
    uint32_t psize = 16 + (uint32_t)payload.size() * 4;
    std::vector<uint8_t> p(psize, 0);
    uint32_t hdr[4] = {psize & 0xFF, 0, cid, 0};
    std::memcpy(p.data(), hdr, 16);
    if (!payload.empty()) std::memcpy(p.data() + 16, payload.data(), payload.size() * 4);
    to_ee.push_back(std::move(p));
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
        case CMD_CHANGE_SADDR: case CMD_SET_SREG:
            if (trace) std::printf("[iop] cmd 0x%08X (ignored)\n", cid);
            break;
        default:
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
        default:
            break;   // zeroed result
    }
}

void Iop::rpc_rdata(const std::vector<uint8_t>& pkt) {
    uint32_t rec_id = word(pkt, 0x10), pkt_addr = word(pkt, 0x14), rpc_id = word(pkt, 0x18);
    uint32_t client = word(pkt, 0x1C), src = word(pkt, 0x20), dest = word(pkt, 0x24), size = word(pkt, 0x28);
    if (trace) std::printf("[iop] RPC rdata IOP 0x%08X -> EE 0x%08X (%u bytes)\n", src, dest, size);
    if (const uint8_t* p = iop_ptr(src, size))
        for (uint32_t i = 0; i < size; i++) emu.mem.write8(dest + i, p[i]);
    send_to_ee(CMD_RPC_END, {rec_id, pkt_addr, rpc_id, client, CMD_RPC_RDATA, 0, 0, 0});
}
