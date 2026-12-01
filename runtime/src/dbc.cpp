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
#include <algorithm>
#include <cstdio>
#include <cstdlib>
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
            // Pad sockets: a DualShock 2 in controller port 1 (SIO2 port 0).
            if (s.type == 1) s.connected = s.a == 0;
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
        case 0x8000131A: {   // query {socket, command, length} -> {.., length @+8, data @+0xC, .., result @+0x8C}
            // libpad2's actuator query (command code 2, 0x00183CB8): the game's pad update copies
            // the data into its pad record (+0x24) and vibrates only when that is non-zero. A
            // DualShock 2: one profile byte (the game only passes it back with each command).
            uint32_t sock = rd(in, size, 0), cmd = rd(in, size, 4);
            auto it = dbc_sockets.find(sock);
            if (it != dbc_sockets.end() && it->second.type == 1 && (cmd & 0x3FFF) == 2) {
                put32(8, 1);
                if (out.size() > 0x0C) out[0x0C] = 0x03;   // (two motors)
            }
            put32(0x8C, 0);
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

// ---------------------------------------------------------------------------
// Pads (libpad2 0x001834A8..0x00183D38). Each pad socket has two 0x80-byte
// records at rbuf1 and rbuf1+0x80; libpad2 reads the one with the larger
// sequence word (+0x7C):
//   +0x00 u8 connection state (1 = connected)   +0x02 u8 data length
//   +0x03 u8 profile length                       +0x04 u32 valid (non-zero)
//   +0x1C data[length], then profile[length]      +0x7C u32 sequence
// Profile: one bit per button id present (40 ids). Ids 0x00-0x0F are digital
// (1 bit each, packed, active-low), 0x10-0x1F analog (1 byte each):
// 0x10-0x13 sticks RX RY LX LY, 0x14-0x1F pressures right left up down
// triangle circle cross square L1 R1 L2 R2 - the DualShock 2 response order.

uint32_t pad_button_bit(const std::string& name) {
    static const char* names[16] = {"select", "l3", "r3", "start", "up", "right", "down", "left",
                                    "l2", "r2", "l1", "r1", "triangle", "circle", "cross", "square"};
    for (int k = 0; k < 16; k++) if (name == names[k]) return 1u << k;
    return 0;
}

bool Iop::parse_pad_script(const std::string& spec) {
    // "VBLANK:button[+button...][/frames],..." e.g. "2400:cross,2600:start/30"
    size_t pos = 0;
    while (pos < spec.size()) {
        size_t end = spec.find(',', pos);
        std::string item = spec.substr(pos, end == std::string::npos ? std::string::npos : end - pos);
        pos = end == std::string::npos ? spec.size() : end + 1;
        size_t colon = item.find(':');
        if (colon == std::string::npos) return false;
        PadEvent ev;
        ev.vblank = std::strtoull(item.substr(0, colon).c_str(), nullptr, 10);
        std::string rest = item.substr(colon + 1);
        size_t slash = rest.find('/');
        if (slash != std::string::npos) { ev.frames = (uint32_t)std::strtoul(rest.substr(slash + 1).c_str(), nullptr, 10); rest = rest.substr(0, slash); }
        size_t p = 0;
        while (p <= rest.size()) {
            size_t plus = rest.find('+', p);
            std::string b = rest.substr(p, plus == std::string::npos ? std::string::npos : plus - p);
            int press = -1;   // "square@64": a pressure (0-255) instead of a full press
            if (size_t at = b.find('@'); at != std::string::npos) { press = std::atoi(b.c_str() + at + 1); b = b.substr(0, at); }
            static const char* const sticks[4] = {"rx", "ry", "lx", "ly"};   // "lx@0": a stick position (0-255)
            int st = -1;
            for (int k = 0; k < 4; k++) if (b == sticks[k]) st = k;
            if (st >= 0) {
                ev.stick[st] = (int16_t)std::clamp(press < 0 ? 0x80 : press, 0, 255);
                if (plus == std::string::npos) break;
                p = plus + 1;
                continue;
            }
            uint32_t bit = pad_button_bit(b);
            if (!bit) { std::fprintf(stderr, "unknown pad button \"%s\"\n", b.c_str()); return false; }
            ev.buttons |= bit;
            if (press >= 0) for (int k = 0; k < 16; k++) if (bit == 1u << k) ev.press[k] = (uint8_t)std::min(press, 255);
            if (plus == std::string::npos) break;
            p = plus + 1;
        }
        pad_script.push_back(ev);
    }
    return true;
}

void Iop::pad_vblank(uint64_t vblank) {
    uint32_t held = 0;
    uint8_t press[16] = {};   // pressure per button (pad_button_bit order)
    for (auto& ev : pad_script)
        if (vblank >= ev.vblank && vblank < ev.vblank + ev.frames) {
            held |= ev.buttons;
            for (int k = 0; k < 16; k++) if ((ev.buttons >> k) & 1) press[k] = std::max(press[k], ev.press[k]);
        }
    for (int k = 0; k < 16; k++) {   // live input: its pressure, or a full press for a plain button
        uint8_t p = live_press[k] ? live_press[k] : ((live_buttons >> k) & 1) ? 0xFF : 0;
        press[k] = std::max(press[k], p);
        if (p) held |= 1u << k;
    }
    if (held != pad_last_held && trace) std::printf("[pad] vblank %llu: buttons 0x%04X\n", (unsigned long long)vblank, held);
    pad_last_held = held;
    for (auto& [id, s] : dbc_sockets) {
        if (s.type != 1 || !s.rbuf1) continue;
        uint32_t r0 = s.rbuf1, r1 = s.rbuf1 + 0x80;
        uint32_t rec = emu.mem.read32(r0 + 0x7C) <= emu.mem.read32(r1 + 0x7C) ? r0 : r1;   // overwrite the older one
        uint8_t data[18];
        uint16_t digital = (uint16_t)~held;                 // active-low
        data[0] = (uint8_t)digital; data[1] = (uint8_t)(digital >> 8);
        for (int k = 0; k < 4; k++) {
            data[2 + k] = live_sticks[k];
            for (auto& ev : pad_script)   // (scripted stick positions)
                if (vblank >= ev.vblank && vblank < ev.vblank + ev.frames && ev.stick[k] >= 0) data[2 + k] = (uint8_t)ev.stick[k];
        }
        static const uint32_t press_bit[12] = {5, 7, 4, 6, 12, 13, 14, 15, 10, 11, 8, 9};   // ids 0x14..0x1F
        for (int k = 0; k < 12; k++) data[6 + k] = press[press_bit[k]];
        const uint8_t profile[5] = {0xFF, 0xFF, 0xFF, 0xFF, 0x00};
        bool on = s.connected;
        emu.mem.write8(rec + 0, on ? 1 : 0);
        emu.mem.write8(rec + 1, 0);
        emu.mem.write8(rec + 2, on ? sizeof data : 0);
        emu.mem.write8(rec + 3, on ? sizeof profile : 0);
        emu.mem.write32(rec + 4, on ? 1 : 0);
        for (uint32_t k = 0; k < sizeof data; k++) emu.mem.write8(rec + 0x1C + k, data[k]);
        for (uint32_t k = 0; k < sizeof profile; k++) emu.mem.write8(rec + 0x1C + sizeof data + k, profile[k]);
        emu.mem.write32(rec + 0x7C, ++pad_seq);
    }
}

// Pad actuators: libpad2's 0x00183D38 sends {socket, command, 0x28, buffer} to the dbcman
// servers 0x8000131E / 0x8000131F (fn 1). Command code 0x0B = set actuators; buffer
// {u32 count, u32 data length, data, profile}. The game's vibration routine (0x001233E0)
// sends two data bytes each frame: bit 0 the small motor (on / off), bits 1-8 the large
// motor's strength (0-255).
void Iop::dbc_actuator(const uint8_t* in, uint32_t size) {
    uint32_t sock = rd(in, size, 0), cmd = rd(in, size, 4);
    auto it = dbc_sockets.find(sock);
    if (it == dbc_sockets.end() || it->second.type != 1 || (cmd & 0x3FFF) != 0x0B || size < 12 + 10) return;
    const uint8_t* b = in + 12;
    uint32_t len = (uint32_t)(b[4] | b[5] << 8 | b[6] << 16 | (uint32_t)b[7] << 24);
    if (len < 1) return;
    uint8_t d0 = b[8], d1 = len > 1 ? b[9] : 0;
    uint8_t small = d0 & 1, large = (uint8_t)((d0 >> 1) | (d1 << 7));
    act_commands++;
    if (it->second.a != 0) return;   // (controller port 1 only)
    if (trace && (small != rumble_small || large != rumble_large))
        std::printf("[pad] vibration: small %s, large %u\n", small ? "on" : "off", large);
    rumble_small = small;
    rumble_large = large;
}
