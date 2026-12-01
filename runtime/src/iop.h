// High-level emulation of the IOP side of SIF (EE <-> IOP link).
//
// What the EE SDK expects (from sceSifInitCmd 0x001F82C8, sceSifInitRpc 0x001F8A28,
// sceSifSendCmd 0x001F8678, the SIF0 handler 0x001F8830 and the RPC end handler
// 0x001F8D28):
//   * SIF register 4 bit 0x20000 = IOP command system ready; register 2 = the IOP
//     command buffer address; system registers 0x80000000/1/2 = IOP buffer, EE
//     receive structure, "RPC initialized".
//   * The EE sends commands with SifSetDma: an optional extra-data block, then a
//     packet to the IOP command buffer. Packet header (16 bytes): byte 0 = packet
//     size, bytes 1-3 = extra size, word 1 = extra destination, word 2 = command
//     ID, word 3 = option.
//   * The IOP answers by writing a packet into the EE receive buffer and raising
//     the SIF0 DMA interrupt (channel 5); the EE handler dispatches on word 2.
// RPC servers are stubs for now: binds succeed for any server ID and calls return
// a zeroed result, all logged, so we can see what the game needs.
#pragma once
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <map>
#include <string>
#include <vector>

#include "iso.h"
#include "mc.h"
#include "usbkb.h"

struct Emu;

// A packet for the EE, optionally preceded (at delivery time) by a write into EE
// memory - e.g. the file I/O completion record the EE handler reads.
struct EePacket {
    std::vector<uint8_t> pkt;
    uint32_t write_addr = 0;
    std::vector<uint8_t> write_data;
};

struct OpenFile {
    std::string path;
    IsoEntry entry;
    uint64_t pos = 0;
};

constexpr uint32_t IOP_RAM_SIZE = 2u * 1024 * 1024;
constexpr uint32_t IOP_CMD_BUFFER = 0x00001000u;        // where the EE sends command packets
constexpr uint32_t IOP_SERVER_BUFFERS = 0x00080000u;    // per-server receive buffers
constexpr uint32_t IOP_SERVER_BUFFER_SIZE = 0x10000u;

struct RpcServer {
    uint32_t sid = 0;
    uint32_t handle = 0;     // fake IOP server pointer returned to the EE
    uint32_t buffer = 0;     // IOP address the EE sends call data to
    uint64_t calls = 0;
};

struct Iop {
    Emu& emu;
    std::vector<uint8_t> ram = std::vector<uint8_t>(IOP_RAM_SIZE, 0);
    std::map<uint32_t, uint32_t> regs;      // SIF registers (incl. 0x8000000x system registers)
    std::deque<EePacket> to_ee;             // packets waiting to be delivered to the EE
    Iso iso;                                // the user's disc image (--iso), serves cdrom0:
    std::map<int, OpenFile> files;          // file I/O server: open files by IOP fd
    int next_fd = 3;
    uint32_t fio_buffers[2] = {0, 0};       // EE completion-record buffers (file I/O init fn 255)
    uint64_t bytes_read = 0;
    std::map<uint32_t, RpcServer> servers;  // by server ID
    std::map<std::string, uint64_t> rpc_log; // "sid fn" -> count (first seen printed)
    bool trace = true;
    int resets = 0;                          // IOP reboots requested by the EE
    bool rebooting = false;                  // reset received; ready bits return on the next status read
    std::vector<std::string> modules_loaded; // paths passed to LOADFILE

    // Konami "jsifman" (game IOP module from MODNCD.IPK): user SIF commands.
    // Command 2 = disc streaming (status block in EE memory, 3 read slots).
    uint32_t js_status = 0;                  // EE address of the stream status block (0 = not initialized)
    uint64_t js_reads = 0, js_chunks = 0, js_bytes = 0;
    std::map<uint32_t, uint64_t> js_ops;     // "cmd<<8 | sub" -> count

    // Konami sound driver (EE side 0x00180A48 / 0x00180C98): jsifman cmd 1 sub 0
    // gives a status block the IOP mirrors its state into and a 256-entry command
    // ring the EE fills; the driver polls the ring once per frame.
    uint32_t snd_status = 0, snd_queue = 0;  // EE addresses (0 = not set up)
    uint32_t snd_next = 0;                   // next ring entry to process
    int snd_busy_frames = 0;                 // a bank load in progress (state 3)
    std::map<uint32_t, uint64_t> snd_cmds;   // command byte -> count
    struct SoundDriver* snd = nullptr;       // native driver (snd.h): plays what the ring asks for (null: silent)
    // After a state load: reload the banks the state had loaded (`saved`, from newer
    // savestates), else what the ring's history and the stream slots point at.
    void snd_restore(const std::vector<std::pair<uint32_t, uint32_t>>* saved);
    void vblank();                           // called by Devices at every VBlank start

    // dbcman (dbc.cpp): SIO2 device sockets for pads and memory cards.
    struct DbcSocket {
        uint32_t id = 0, flags = 0, type = 0, a = 0, b = 0, c = 0, rbuf1 = 0, rbuf2 = 0, card = 0;
        std::string name;
        bool connected = false;
        int detect_calls = 0;
    };
    std::map<uint32_t, DbcSocket> dbc_sockets;
    uint32_t dbc_next = 0, dbc_status_table = 0, dbc_seq = 0, dbc_cards_seen = 0, dbc_find_logged = 0;
    std::map<uint32_t, uint64_t> dbc_ops;    // type*256 + op -> count
    MemCard mc[2];                           // memory card slots (mc0 from --memcard)
    void dbc_control(uint32_t fn, const uint8_t* in, uint32_t size, std::vector<uint8_t>& out);
    void dbc_send(const uint8_t* in, uint32_t size);
    void dbc_actuator(const uint8_t* in, uint32_t size);   // pad vibration (servers 0x8000131E / 0x8000131F)
    uint8_t rumble_small = 0, rumble_large = 0;            // controller port 1: small motor on / off, large 0-255
    uint64_t act_commands = 0;
    void dbc_write_status_table();
    // USB keyboard (libusbkb's IOP server 0x80000211, usbkb in iop.cpp): one keyboard,
    // attached with --window (typing mode, F2) or a --type script. Reports queue as a
    // real driver's buffer does: each Read takes the next one, or none (no new data).
    bool left_online = false;   // the game powered the network adapter off: it is quitting online mode (main.cpp ends the run)
    bool kb_attached = false;
    bool kb_trace = std::getenv("MGO_KB_TRACE") != nullptr;   // print each report the game takes
    std::deque<KbReport> kb_reports;
    uint8_t kb_led = 0, kb_mods = 0;
    uint64_t kb_reads = 0, kb_sent = 0;
    std::vector<std::pair<uint64_t, std::string>> kb_script;   // --type "VBLANK:text,..."
    void usbkb(uint32_t fn, const uint8_t* in, uint32_t size, std::vector<uint8_t>& out);
    void kb_push(const std::vector<KbReport>& r) { kb_reports.insert(kb_reports.end(), r.begin(), r.end()); }
    void netcnfif(uint32_t fn, const uint8_t* in, uint32_t size, std::vector<uint8_t>& out);   // netcnf.cpp
    uint32_t netcnf_logged = 0, lgaud_logged = 0;

    // Pads: scripted input (--pad "VBLANK:button[+button][/frames],...").
    // press: pressure per button (pad_button_bit order) while held; 0xFF unless the script
    // gives one ("square@64").
    // stick: RX RY LX LY positions while held ("lx@0"; -1 = not set).
    struct PadEvent { uint64_t vblank = 0; uint32_t frames = 10, buttons = 0; uint8_t press[16]; int16_t stick[4] = {-1, -1, -1, -1}; PadEvent() { for (auto& p : press) p = 0xFF; } };
    std::vector<PadEvent> pad_script;
    uint64_t vblanks_seen = 0;
    uint32_t pad_seq = 0, pad_last_held = 0;
    uint32_t live_buttons = 0;                             // --window: keyboard / controller, merged with the script
    uint8_t live_sticks[4] = {0x80, 0x80, 0x80, 0x80};     // RX RY LX LY
    uint8_t live_press[16] = {};                           // live pressures (pad_button_bit order; 0 = from live_buttons: 0xFF)
    bool parse_pad_script(const std::string& spec);
    void pad_vblank(uint64_t vblank);   // refresh every pad socket's records

    explicit Iop(Emu& e);
    template <class IO> void state_io(IO& io);   // savestates (savestate.cpp)

    uint32_t get_reg(uint32_t r);
    void set_reg(uint32_t r, uint32_t v);

    // One SifSetDma descriptor: copy EE memory to IOP memory, and process it as
    // a command if it targets the IOP command buffer.
    void dma_from_ee(uint32_t src, uint32_t dest, uint32_t size);

    // EE address of the receive buffer for IOP -> EE packets (0 if not set up yet).
    uint32_t ee_receive_buffer();

  private:
    void command(const std::vector<uint8_t>& pkt);
    void send_to_ee(uint32_t cid, const std::vector<uint32_t>& payload_words, uint32_t opt = 0);
    void rpc_bind(const std::vector<uint8_t>& pkt);
    void rpc_call(const std::vector<uint8_t>& pkt);
    void rpc_rdata(const std::vector<uint8_t>& pkt);
    // Per-server HLE: fill `out` (pre-zeroed, recv_size bytes) for server `sid`, function `fn`.
    void hle_server(uint32_t sid, uint32_t fn, const uint8_t* in, uint32_t in_size, std::vector<uint8_t>& out);
    // File I/O server (0x80000001); queues its completion into `deferred`.
    void fileio(uint32_t fn, const uint8_t* in, uint32_t in_size, std::vector<uint8_t>& out);
    void fileio_complete(const uint8_t* in, uint32_t op, int32_t result);
    void jsifman(uint32_t cid, uint32_t opt, const std::vector<uint8_t>& pkt);
    void js_stream_chunk(int slot);
    std::vector<EePacket> deferred;          // sent after the current RPC's end packet
    uint8_t* iop_ptr(uint32_t a, uint32_t size);
};
