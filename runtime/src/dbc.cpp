// HLE of dbcman (Sony's SIO2 device-bus manager on the IOP) as libdbc on the EE
// uses it. Pads (libpad2) and memory cards (libmc2) both talk to their devices
// through dbcman "sockets":
//
//   control server 0x80001300 (client 0x00292140), function = command:
//     0x80001301 create socket: in {flags|1, type, a, b, c, name[16] @+0x14,
//                rbuf1 @+0x28, rbuf2 @+0x2C} -> socket id @+0x24 (type 2 = memory card)
//     0x80001302 delete socket (id @+0)
//     0x8000131D find socket: in {+8 type, +0x10 port, +0x14 slot} -> id @+4 or -1
//     0x80001304 status table: EE address @+4 of u32[16], one per socket id;
//                the IOP writes 1 there while the device is connected
//     0x80001363 module version (libdbc wants 3.2x)
//   send server 0x8000131C (client 0x00292190), function 0x8000131C, no-wait:
//     in {socket, op, length, params[length]}; the IOP runs the operation, writes
//     the result into the socket's receive buffers (rbuf1 = status record
//     {sequence, 0, status, data...}, rbuf2 / an EE address = page data) and
//     ends the RPC, whose callback wakes the caller.
//
// Memory card operations (libmc2 0x005A0E40..0x005A1EE0; params P[0..]):
//   P[0] page, P[1] count, P[2] page size, P[3] ECC size, P[4] card pages,
//   P[9] ECC flag, P[10] EE address (write source / bulk read destination)
//   3 spec   -> status 1, +0xC u16 page size, +0xE u16 pages/block, +0x10 u32 pages
//   4 detect -> status 0 none / 1 present / 2 new card
//   13 reset/auth after a new card -> 1      1 read pages -> rbuf2
//   17 bulk read -> P[10]                    2 write pages from P[10]
//   11 erase                                 6, 9, 10, 12, 16: see below
#include <cstdio>
#include <cstring>

#include "emu.h"
#include "iop.h"

namespace {
uint32_t rd(const uint8_t* in, uint32_t size, uint32_t off) {
    uint32_t v = 0;
    if (in && off + 4 <= size) std::memcpy(&v, in + off, 4);
    return v;
}
}  // namespace

void Iop::dbc_write_status_table() {
    if (!dbc_status_table) return;
    for (uint32_t id = 0; id < 16; id++) {
        auto it = dbc_sockets.find(id);
        uint32_t v = (it != dbc_sockets.end() && it->second.connected) ? 1 : 0;
        emu.mem.write32(dbc_status_table + id * 4, v);
    }
}

void Iop::dbc_control(uint32_t fn, const uint8_t* in, uint32_t size, std::vector<uint8_t>& out) {
    auto put32 = [&](size_t off, uint32_t v) { if (off + 4 <= out.size()) std::memcpy(&out[off], &v, 4); };
    switch (fn) {
        case 0x80001301: {   // create socket
            DbcSocket s;
            s.id = dbc_next++;
            s.flags = rd(in, size, 0);
            s.type = rd(in, size, 4);
            s.a = rd(in, size, 8); s.b = rd(in, size, 12); s.c = rd(in, size, 16);
            char name[17] = {};
            if (in && size >= 0x24) std::memcpy(name, in + 0x14, 16);
            s.name = name;
            s.rbuf1 = rd(in, size, 0x28);
            s.rbuf2 = rd(in, size, 0x2C);
            // Memory card sockets: SIO2 port 2 = card slot 1, port 3 = slot 2.
            if (s.type == 2) {
                s.card = s.a == 3 ? 1 : 0;
                s.connected = mc[s.card].present;
                dbc_cards_seen++;
            }
            dbc_sockets[s.id] = s;
            if (trace)
                std::printf("[dbc] create socket %u: type %u flags 0x%X args %X %X %X \"%s\" rbuf 0x%08X/0x%08X%s\n", s.id, s.type, s.flags,
                            s.a, s.b, s.c, name, s.rbuf1, s.rbuf2, s.type == 2 ? (s.connected ? " (memory card inserted)" : " (no card)") : "");
            put32(0x24, s.id);
            dbc_write_status_table();
            break;
        }
        case 0x80001302:   // delete socket
            dbc_sockets.erase(rd(in, size, 0));
            dbc_write_status_table();
            put32(4, 1);
            break;
        case 0x80001304:   // status table address
            dbc_status_table = rd(in, size, 4);
            if (trace) std::printf("[dbc] device status table at EE 0x%08X\n", dbc_status_table);
            dbc_write_status_table();
            break;
        case 0x8000131D: {   // find socket: in {+8 type, +0x10 port, +0x14 slot} -> id @+4, or -1 if none is open
            uint32_t type = rd(in, size, 8), port = rd(in, size, 0x10), slot = rd(in, size, 0x14);
            int32_t found = -1;
            for (auto& [id, s] : dbc_sockets)
                if (s.type == type && s.a == port && s.b == slot) found = (int32_t)id;
            put32(4, (uint32_t)found);
            if (trace && ++dbc_find_logged <= 6) std::printf("[dbc] find socket type %u port %u slot %u -> %d\n", type, port, slot, found);
            break;
        }
        case 0x80001363: put32(0, 0x320); break;   // dbcman version 3.20
        default: break;                            // pad configuration etc.: zero = success
    }
}

void Iop::dbc_send(const uint8_t* in, uint32_t size) {
    uint32_t sock = rd(in, size, 0), op = rd(in, size, 4);
    auto P = [&](int k) { return rd(in, size, 12 + 4 * (uint32_t)k); };
    auto it = dbc_sockets.find(sock);
    dbc_ops[(it != dbc_sockets.end() ? it->second.type : 0xFF) * 256 + op]++;
    if (it == dbc_sockets.end() || it->second.type != 2) return;   // pads: not emulated yet
    DbcSocket& s = it->second;
    MemCard& card = mc[s.card < 2 ? s.card : 0];
    uint32_t seq = ++dbc_seq;

    // Status record in rbuf1. For the ops the EE reads with its "newest of two
    // buffers" check, rbuf2's sequence word must be older.
    auto status = [&](uint32_t st, bool clear_rbuf2) {
        emu.mem.write32(s.rbuf1 + 0, seq);
        emu.mem.write32(s.rbuf1 + 4, 0);
        emu.mem.write32(s.rbuf1 + 8, st);
        if (clear_rbuf2) emu.mem.write32(s.rbuf2 + 0, 0);
    };
    bool first = dbc_ops[s.type * 256 + op] == 1;
    if (!s.connected) { status(0, true); return; }

    uint8_t page[MemCard::PAGE];
    switch (op) {
        case 4:   // detect
            status(s.detect_calls++ == 0 ? 2 : 1, true);
            break;
        case 3:   // card spec
            status(1, true);
            emu.mem.write16(s.rbuf1 + 0x0C, MemCard::PAGE);
            emu.mem.write16(s.rbuf1 + 0x0E, MemCard::PAGES_PER_BLOCK);
            emu.mem.write32(s.rbuf1 + 0x10, MemCard::PAGES);
            break;
        case 1: case 17: {   // read pages -> rbuf2 (1) or P[10] (17)
            uint32_t dst = op == 1 ? s.rbuf2 : P(10), count = P(1);
            for (uint32_t k = 0; k < count; k++) {
                card.read_page(P(0) + k, page);
                for (uint32_t b = 0; b < MemCard::PAGE; b++) emu.mem.write8(dst + k * MemCard::PAGE + b, page[b]);
            }
            card.pages_read += count;
            status(1, false);
            break;
        }
        case 2: case 16: {   // write pages from P[10]
            uint32_t src = P(10), count = P(1);
            for (uint32_t k = 0; k < count; k++) {
                for (uint32_t b = 0; b < MemCard::PAGE; b++) page[b] = emu.mem.read8(src + k * MemCard::PAGE + b);
                card.write_page(P(0) + k, page);
            }
            status(1, true);
            break;
        }
        case 11: {   // erase the erase block(s) starting at page P[0]
            uint32_t blocks = P(1) ? P(1) : 1;
            for (uint32_t k = 0; k < blocks; k++) card.erase_block(P(0) / MemCard::PAGES_PER_BLOCK + k);
            status(1, true);
            break;
        }
        case 10:   // card identity (8 bytes)
            status(1, true);
            emu.mem.write32(s.rbuf1 + 0x0C, 0x4D474F31);   // "MGO1"
            emu.mem.write32(s.rbuf1 + 0x10, 0x00000001);
            break;
        default:   // 13 reset/auth, 6, 9, 12: acknowledged
            status(1, true);
            break;
    }
    if (trace && first)
        std::printf("[dbc] card op %u: page %u count %u ee 0x%08X (P5..9 %X %X %X %X %X)\n", op, P(0), P(1), P(10), P(5), P(6), P(7), P(8), P(9));
}
