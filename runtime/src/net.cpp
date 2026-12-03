// Network HLE: the game talks to Sony's libeenet (an EE-side TCP/IP stack whose
// Ethernet driver sits on the IOP). A PC port doesn't need that stack, so the
// game-facing entry points are replaced here: the link/interface checks report a
// connected adapter, and the socket calls map onto the host's sockets (Winsock).
//
// Interface events (game callback 0x0016CB78, registered with eenetctl) set bits
// in g_NetEventFlags (0x0023C008), which Net_WaitLinkEvent polls:
//   event 1 (attach)  -> bit 0x1, plus per-interface bits in 0x0023C02C for
//                        each name-table entry ("smap0", "ppp0", "smap0") that matches
//   event 5           -> bit 0x1000 (and fetches addresses into 0x0028B538/3C)
//   event 10 / 11     -> bits 0x2 / 0x4
//   event 12          -> bit 0x8
//
// libeenet socket conventions (BSD-derived):
//   sockaddr_in = {u8 len, u8 family (2), u16 port BE, u32 addr, 8 zero}
//   errors: return -1, errno via the accessor 0x001BCC50 (h_errno 0x001BCC88);
//           EAGAIN = 11 ("would block"), EINTR = 4, EINPROGRESS = 115
//   recv flag MSG_DONTWAIT = 0x80; SOL_SOCKET = 0xFFFF, option 0x1009 = non-blocking
//   select: fd_set = u32 bit words; timeout {sec, usec}
//   hostent = {h_name, h_aliases, h_addrtype, h_length, h_addr_list @+0x10}
//
// The emulation runs on one host thread, so a hook may never block for long:
// sockets are non-blocking on the host and "blocking" calls wait a bounded time.
// (Windows 10 1703 headers for SIO_TCP_INFO, the overlay's ping; on older Windows the
// call just fails and the overlay shows no ping.)
#ifndef NTDDI_VERSION
#define NTDDI_VERSION 0x0A000003
#endif
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <mstcpip.h>
#include <iphlpapi.h>
#include <icmpapi.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <future>
#include <thread>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>

#include "devices.h"
#include "emu.h"
#include "hle.h"
#include "kernel.h"
#include "serial.h"

namespace {
constexpr uint32_t NET_EVENT_FLAGS = 0x0023C008u;
constexpr uint32_t NET_IF_BITS = 0x0023C02Cu;
// Scratch words in unused kernel RAM, owned by the HLE.
constexpr uint32_t ERRNO_ADDR = 0x000F0000u, H_ERRNO_ADDR = 0x000F0004u;
constexpr uint32_t HOSTENT_ADDR = 0x000F0100u;   // hostent + name + list + address
constexpr int E_AGAIN = 11, E_BADF = 9, E_INPROGRESS = 115, E_CONNREFUSED = 111, E_INVAL = 22, E_CONNRESET = 104,
              E_TIMEDOUT = 110, E_HOSTUNREACH = 113, E_NOTCONN = 107, E_ISCONN = 106, E_ALREADY = 114;
constexpr uint32_t MSG_DONTWAIT_EE = 0x80;

struct Sock {
    SOCKET s = INVALID_SOCKET;
    int type = 0;           // 1 stream, 2 datagram
    bool nonblocking = false;
    uint64_t last_rx = 0;   // GetTickCount64 of its last received data (the overlay's ping picks the busiest TCP link)
    uint32_t stun_sent = 0, stun_got = 0;   // the UDP port check's packets (reported when it closes)
};

struct NetState {
    bool started = false;
    std::map<int, Sock> socks;
    int next_fd = 3;
    std::map<std::string, std::string> resolve;   // --resolve HOST=IP ("*" = everything)
    uint64_t sent = 0, received = 0;
    // UDP peers of the game socket (address << 16 | port -> datagrams since the overlay last
    // looked): in a match the busiest one is the host, whose round trip the overlay shows.
    std::map<uint64_t, uint32_t> peers;
} g;

// The overlay's host ping: a thread sends one ICMP echo a second to the current host (the
// busiest UDP peer; 0 = none) and keeps the median of the last three replies (-1: none).
std::atomic<uint32_t> g_ping_target{0};
std::atomic<int> g_ping_ms{-1};

void note_peer(const sockaddr_in& a) {
    uint16_t port = ntohs(a.sin_port);
    if (port == 3478 || port == 3479 || port == 1900 || a.sin_addr.s_addr == 0) return;   // (STUN, UPnP)
    g.peers[(uint64_t)a.sin_addr.s_addr << 16 | port]++;
}

void ping_thread() {
    HANDLE h = IcmpCreateFile();
    if (h == INVALID_HANDLE_VALUE) return;
    uint32_t last_target = 0;
    int samples[3] = {-1, -1, -1}, misses = 0, k = 0;
    for (;;) {
        uint32_t ip = g_ping_target.load();
        if (ip != last_target) { last_target = ip; samples[0] = samples[1] = samples[2] = -1; misses = 0; g_ping_ms = -1; }
        if (ip) {
            char payload[32] = "mgo1-run";
            alignas(8) unsigned char reply[sizeof(ICMP_ECHO_REPLY) + sizeof payload + 64];
            DWORD n = IcmpSendEcho(h, ip, payload, sizeof payload, nullptr, reply, sizeof reply, 1000);
            auto* r = (ICMP_ECHO_REPLY*)reply;
            if (n > 0 && r->Status == IP_SUCCESS) {
                samples[k++ % 3] = (int)r->RoundTripTime;
                misses = 0;
                int v[3], m = 0;
                for (int s : samples) if (s >= 0) v[m++] = s;
                std::sort(v, v + m);
                g_ping_ms = m ? v[m / 2] : -1;
            } else if (++misses >= 3) {   // (the host doesn't answer pings: nothing to show)
                g_ping_ms = -1;
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1000));
    }
}

void set_errno(Emu& e, int v) { e.mem.write32(ERRNO_ADDR, (uint32_t)v); }

int map_wsa(int w) {
    switch (w) {
        case WSAEWOULDBLOCK: return E_AGAIN;
        case WSAEINPROGRESS: return E_INPROGRESS;
        case WSAECONNREFUSED: return E_CONNREFUSED;
        case WSAECONNRESET: case WSAECONNABORTED: return E_CONNRESET;
        case WSAETIMEDOUT: return E_TIMEDOUT;
        case WSAEHOSTUNREACH: case WSAENETUNREACH: return E_HOSTUNREACH;
        case WSAENOTCONN: return E_NOTCONN;
        case WSAEISCONN: return E_ISCONN;
        case WSAEALREADY: return E_ALREADY;
        case WSAEINVAL: return E_INVAL;
        default: return E_INVAL;
    }
}

bool start() {
    if (g.started) return true;
    WSADATA w;
    if (WSAStartup(MAKEWORD(2, 2), &w) != 0) return false;
    g.started = true;
    return true;
}

Sock* lookup(Emu& e, uint32_t fd) {
    auto it = g.socks.find((int)fd);
    if (it == g.socks.end()) { set_errno(e, E_BADF); return nullptr; }
    return &it->second;
}

sockaddr_in read_sa(Emu& e, uint32_t p) {
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = (u_short)(e.mem.read8(p + 2) | (e.mem.read8(p + 3) << 8));   // keep network order
    a.sin_addr.s_addr = e.mem.read32(p + 4);
    return a;
}

void write_sa(Emu& e, uint32_t p, const sockaddr_in& a) {
    e.mem.write8(p + 0, 16);
    e.mem.write8(p + 1, 2);
    e.mem.write8(p + 2, (uint8_t)(a.sin_port & 0xFF));
    e.mem.write8(p + 3, (uint8_t)(a.sin_port >> 8));
    e.mem.write32(p + 4, a.sin_addr.s_addr);
    for (int k = 8; k < 16; k++) e.mem.write8(p + (uint32_t)k, 0);
}

std::string addr_str(const sockaddr_in& a) {
    char b[64];
    unsigned char* q = (unsigned char*)&a.sin_addr.s_addr;
    std::snprintf(b, sizeof b, "%u.%u.%u.%u:%u", q[0], q[1], q[2], q[3], ntohs(a.sin_port));
    return b;
}

// Wait until the socket is readable/writable or the time limit passes (real time).
uint64_t g_wait_timeouts = 0;   // blocking calls that waited the full time for nothing
bool g_log_waits = true;

void note_timeout(const char* what, int ms) {
    ++g_wait_timeouts;
    if (g_log_waits && (g_wait_timeouts <= 20 || g_wait_timeouts % 100 == 0)) {
        std::printf("[net] %s waited %d ms for nothing (%llu such waits so far)\n", what, ms, (unsigned long long)g_wait_timeouts);
        std::fflush(stdout);
    }
}

bool wait_ready(SOCKET s, bool write, int ms) {
    fd_set f;
    FD_ZERO(&f);
    FD_SET(s, &f);
    timeval tv{ms / 1000, (ms % 1000) * 1000};
    bool ok = select(0, write ? nullptr : &f, write ? &f : nullptr, nullptr, &tv) > 0;
    if (!ok) note_timeout(write ? "blocking send/connect" : "blocking recv/accept", ms);
    return ok;
}

// A socket ready right now (no wait); `write` also reports a failed connect (except set).
bool ready_now(SOCKET s, bool write) {
    fd_set f, x;
    FD_ZERO(&f); FD_ZERO(&x);
    FD_SET(s, &f); FD_SET(s, &x);
    timeval tv{0, 0};
    return select(0, write ? nullptr : &f, write ? &f : nullptr, write ? &x : nullptr, &tv) > 0;
}

// Blocking calls without blocking the emulator. When a call on a blocking socket can't
// finish yet, only the calling EE thread waits: it is parked for ~1 ms of emulated time and
// then runs the call again (its state is kept here), while the other threads, drawing,
// sound and the window go on. (Before, the host thread waited: every connection step to a
// distant server froze the whole game for a round trip or more.) Real-time limits as
// before. Inside an interrupt handler, or without kernel threads, the old blocking wait.
constexpr uint64_t PARK_CYCLES = 294912;   // 1 ms of EE time
enum { W_CONNECT = 1, W_RECV, W_ACCEPT, W_SELECT, W_RESOLVE };
struct Pending { int kind = 0; uint32_t key = 0; uint64_t deadline = 0; };
std::map<int, Pending> g_pending;   // by EE thread

bool can_park(Emu& e) { return e.kernel && e.hle && !e.kernel->in_irq() && e.kernel->syscall_frames.empty(); }
bool waiting(Emu& e, int kind, uint32_t key) {
    auto it = e.kernel ? g_pending.find(e.kernel->current) : g_pending.end();
    return it != g_pending.end() && it->second.kind == kind && it->second.key == key;
}
// True: parked (the hook returns at once and runs again later); false: the time is up.
bool park(Emu& e, int kind, uint32_t key, int ms) {
    uint64_t now = GetTickCount64();
    int tid = e.kernel->current;
    auto it = g_pending.find(tid);
    if (it == g_pending.end() || it->second.kind != kind || it->second.key != key)
        it = g_pending.insert_or_assign(tid, Pending{kind, key, now + (uint64_t)ms}).first;
    if (now >= it->second.deadline) { g_pending.erase(it); return false; }
    e.hle->retry = true;
    e.kernel->hle_park(PARK_CYCLES);
    return true;
}
void done_waiting(Emu& e) { if (e.kernel) g_pending.erase(e.kernel->current); }

bool stun_port(const sockaddr_in& a) { return ntohs(a.sin_port) == 3478 || ntohs(a.sin_port) == 3479; }

// Printed also with --no-net-log (the launcher's log): what support needs to tell why the
// game can't connect. Never any address.
void report(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
void report(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    std::printf("[net] ");
    std::vprintf(fmt, ap);
    std::putchar(10);
    std::fflush(stdout);
    va_end(ap);
}

void log(Emu& e, const char* fmt, ...) __attribute__((format(printf, 2, 3)));
void log(Emu& e, const char* fmt, ...) {
    if (!e.trace_net) return;
    va_list ap;
    va_start(ap, fmt);
    std::printf("[net] ");
    std::vprintf(fmt, ap);
    std::printf("\n");
    std::fflush(stdout);   // (the Windows CRT has no line buffering) keep the log if the run is killed
    va_end(ap);
}
}  // namespace

NetOptions net_options;

namespace {
uint32_t local_ip() {   // the address of the interface the default route uses (no packet is sent)
    static uint32_t ip = 0;
    if (ip || !start()) return ip ? ip : 0x0100007F;
    SOCKET s = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(9);
    inet_pton(AF_INET, "192.0.2.1", &a.sin_addr);   // TEST-NET: only used to pick a route
    ip = 0x0100007F;
    if (s != INVALID_SOCKET && ::connect(s, (sockaddr*)&a, sizeof a) == 0) {
        sockaddr_in me{};
        int len = sizeof me;
        if (getsockname(s, (sockaddr*)&me, &len) == 0 && me.sin_addr.s_addr) ip = me.sin_addr.s_addr;
    }
    if (s != INVALID_SOCKET) closesocket(s);
    return ip;
}
}  // namespace

// One A-record lookup straight from a DNS server (UDP 53; four tries of 1.5 s): for names this
// PC's resolver doesn't know, as a PS2 asks the DNS server in its network settings.
bool dns_query_a(const std::string& server, const std::string& name, uint32_t& addr) {
    uint32_t srv = 0;
    if (inet_pton(AF_INET, server.c_str(), &srv) != 1) {   // (a server given by name)
        addrinfo hints{}, *res = nullptr;
        hints.ai_family = AF_INET;
        if (getaddrinfo(server.c_str(), nullptr, &hints, &res) != 0 || !res) return false;
        srv = ((sockaddr_in*)res->ai_addr)->sin_addr.s_addr;
        freeaddrinfo(res);
    }
    std::string q;
    uint16_t id = (uint16_t)(GetTickCount64() * 2654435761u >> 16);
    const uint8_t head[12] = {(uint8_t)(id >> 8), (uint8_t)id, 0x01, 0x00, 0, 1, 0, 0, 0, 0, 0, 0};   // RD, one question
    q.append((const char*)head, 12);
    size_t i = 0;
    while (i < name.size()) {
        size_t dot = name.find('.', i);
        std::string label = name.substr(i, dot == std::string::npos ? std::string::npos : dot - i);
        if (label.empty() || label.size() > 63) return false;
        q.push_back((char)label.size());
        q += label;
        i = dot == std::string::npos ? name.size() : dot + 1;
    }
    q.append("\0\0\x01\0\x01", 5);   // root, QTYPE A, QCLASS IN
    SOCKET s = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == INVALID_SOCKET) return false;
    sockaddr_in to{};
    to.sin_family = AF_INET;
    to.sin_port = htons(53);
    to.sin_addr.s_addr = srv;
    bool ok = false;
    for (int attempt = 0; attempt < 4 && !ok; attempt++) {
        ::sendto(s, q.data(), (int)q.size(), 0, (sockaddr*)&to, sizeof to);
        if (!wait_ready(s, false, 1500)) continue;
        uint8_t r[1500];
        int n = ::recv(s, (char*)r, sizeof r, 0);
        if (n < 12 || r[0] != head[0] || r[1] != head[1] || (r[3] & 15) != 0) continue;
        int an = r[6] << 8 | r[7];
        size_t p = 12;
        auto skip_name = [&](size_t& at) {
            while (at < (size_t)n) {
                uint8_t len = r[at];
                if (len == 0) { at++; return true; }
                if ((len & 0xC0) == 0xC0) { at += 2; return true; }
                at += 1 + len;
            }
            return false;
        };
        if (!skip_name(p)) continue;
        p += 4;   // QTYPE, QCLASS
        for (int k = 0; k < an && !ok; k++) {
            if (!skip_name(p) || p + 10 > (size_t)n) break;
            uint16_t type = (uint16_t)(r[p] << 8 | r[p + 1]), len = (uint16_t)(r[p + 8] << 8 | r[p + 9]);
            p += 10;
            if (type == 1 && len == 4 && p + 4 <= (size_t)n) { std::memcpy(&addr, r + p, 4); ok = true; }
            p += len;
        }
    }
    closesocket(s);
    return ok;
}

void net_add_resolve(const std::string& spec) {
    size_t eq = spec.find('=');
    if (eq != std::string::npos) g.resolve[spec.substr(0, eq)] = spec.substr(eq + 1);
}

void install_net_hooks(Emu& e, Hle& h) {
    // MGO_P2P_LOG=file: every in-match packet before scrambling / after descrambling, one line
    // "VBLANK S|R peer hex" (tools/p2p_decode.py reads it). The game passes each one to its
    // developers' packet recorder (peer, data, length, received), which does nothing on a retail
    // console; the guard only looks and lets that run. Holds chat and player names, no addresses.
    if (const char* path = std::getenv("MGO_P2P_LOG")) {
        if (FILE* f = std::fopen(path, "w")) {
            h.install(0x00178928u, "Net_DevPacketLog", [](Emu&) {}, [f](Emu& e) {
                uint32_t peer = Hle::arg(e, 0), p = Hle::arg(e, 1), n = Hle::arg(e, 2);
                if (e.mem.read8(peer) != 8 || n > 0x4000) return false;   // (established peers only: no handshakes)
                std::fprintf(f, "%llu %c %u ", (unsigned long long)e.dev->vblanks, Hle::arg(e, 3) ? 'R' : 'S',
                             (peer - e.mem.read32(0x0023BFA8u)) / 0xA0);
                for (uint32_t i = 0; i < n; i++) std::fprintf(f, "%02X", e.mem.read8(p + i));
                std::fputc('\n', f);
                std::fflush(f);
                return false;
            });
        }
    }

    // Net_WaitLinkEvent(mask, timeout_60ths, cancelable, ifindex) -> event flags
    h.install(0x0016CD50u, "Net_WaitLinkEvent", [](Emu& e) {
        uint32_t mask = Hle::arg(e, 0), timeout = Hle::arg(e, 1);
        uint32_t flags = e.mem.read32(NET_EVENT_FLAGS) | mask;
        e.mem.write32(NET_EVENT_FLAGS, flags);
        if (mask & 1) e.mem.write32(NET_IF_BITS, e.mem.read32(NET_IF_BITS) | 0x5);   // "smap0" entries 0 and 2 attached
        log(e, "Net_WaitLinkEvent(mask 0x%X, timeout %u) -> 0x%X (adapter present)", mask, timeout, flags);
        Hle::ret(e, flags);
    });

    // sceEENetGetIfinfo(ifname, code, buf, len*) -> 0 / error
    h.install(0x001C05D8u, "sceEENetGetIfinfo", [](Emu& e) {
        uint32_t name = Hle::arg(e, 0), code = Hle::arg(e, 1), buf = Hle::arg(e, 2);
        std::string ifname = e.mem.str(name, 16);
        if (code == 6) {   // link status: bit 0 valid, bit 1 link up
            e.mem.write16(buf, 3);
            Hle::ret(e, 0);
            return;
        }
        if (code == 5) {   // hardware (MAC) address, 6 bytes: Sony OUI 00:04:1F + bytes from the IP
            uint32_t ip = local_ip();
            const uint8_t mac[6] = {0x00, 0x04, 0x1F, (uint8_t)(ip >> 8), (uint8_t)(ip >> 16), (uint8_t)(ip >> 24)};
            for (int k = 0; k < 6; k++) e.mem.write8(buf + (uint32_t)k, mac[k]);
            Hle::ret(e, 0);
            return;
        }
        if (code == 8) {   // IPv4 address (network order)
            e.mem.write32(buf, local_ip());
            log(e, "sceEENetGetIfinfo(\"%s\", address) -> local address", ifname.c_str());
            Hle::ret(e, 0);
            return;
        }
        log(e, "sceEENetGetIfinfo(\"%s\", code %u) not emulated -> -1", ifname.c_str(), code);
        Hle::ret(e, (uint32_t)-1);
    });

    // Net_IfUp(env, mode) 0x0016DB60: from g_NetState 1 the original applies the
    // configuration (0x00176790) and asks eenetctl to bring "smap0" up
    // (0x0018E010), then enters state 2. Net_Poll (0x0016DCA0) then waits on the
    // event semaphore: event 10 (flag 0x2) = interface started -> state 4, where
    // it reads the MAC (ifinfo code 5) and IPv4 address (code 8) and enters
    // state 5 (connected); event 5 (flag 0x1000) = failure, back to state 1 with
    // the status at 0x0028B538. The host is already online, so the interface is
    // "started" at once here.
    h.install(0x0016DB60u, "Net_IfUp", [](Emu& e) {
        constexpr uint32_t STATE = 0x0023BF68u;
        if (e.mem.read32(STATE) != 1) {
            log(e, "Net_IfUp(mode %u) in state %u: nothing to do", Hle::arg(e, 1), e.mem.read32(STATE));
            Hle::ret(e, 0);
            return;
        }
        e.mem.write32(0x0028B534u, Hle::arg(e, 1));                     // connection mode
        e.mem.write32(NET_EVENT_FLAGS, 0x2);                             // event 10: interface started
        e.mem.write32(STATE, 2);
        e.mem.write16(STATE + 0x66, 0);
        // Start time = the SDK's GetTimerSystemTime (timer-2 count + overflows, scaled by the clock divider).
        uint64_t ovf = e.mem.read64(0x00244338u);
        uint32_t count = e.mem.read32(0x10001000u) & 0xFFFF, mode = e.mem.read32(0x10001010u) & 3;
        uint64_t now = (((ovf << 16) | count) << (mode * 4));
        e.mem.write64(STATE + 0x70, now);
        // Signal the event semaphore the poll checks.
        int sema = (int)e.mem.read32(0x0028B530u);
        auto it = e.kernel->semas.find(sema);
        if (it != e.kernel->semas.end() && it->second.count < it->second.max_count) it->second.count++;
        log(e, "Net_IfUp(mode %u): interface started", Hle::arg(e, 1));
        Hle::ret(e, 0);
    });

    // eenetctl status query (ifname, type, int* out): the game's in-match network
    // check (0x0016E0C8) wants type 2 == 3 (interface up), else error 5007
    // "Disconnected from network. Aborting game." The real code looks the name up in
    // eenetctl's interface list, which the HLE never fills (-28 = not found).
    h.install(0x0018E168u, "eenetctl_GetStatus", [](Emu& e) {
        uint32_t type = Hle::arg(e, 1), out = Hle::arg(e, 2);
        uint32_t v = type == 2 ? 3 : 0;
        if (out) e.mem.write32(out, v);
        static int logged = 0;
        if (type != 2 && ++logged <= 10) log(e, "eenetctl status type %u asked (answered 0)", type);
        Hle::ret(e, 0);
    });

    // eenetctl "interface down" (called by Net_IfDown 0x0016DC08, e.g. after a server
    // disconnect): the game then sits in state 3 until the event semaphore fires
    // with flag 0x4 (interface down), and Net_Poll returns to state 1 (idle).
    h.install(0x0018E030u, "eenetctl_DownInterface", [](Emu& e) {
        e.mem.write32(NET_EVENT_FLAGS, e.mem.read32(NET_EVENT_FLAGS) | 0x4);
        int sema = (int)e.mem.read32(0x0028B530u);
        auto it = e.kernel->semas.find(sema);
        if (it != e.kernel->semas.end() && it->second.count < it->second.max_count) it->second.count++;
        log(e, "network interface stopped");
        Hle::ret(e, 0);
    });

    // errno / h_errno accessors
    h.install(0x001BCC50u, "eenet_errno", [](Emu& e) { Hle::ret(e, ERRNO_ADDR); });
    h.install(0x001BCC88u, "eenet_h_errno", [](Emu& e) { Hle::ret(e, H_ERRNO_ADDR); });

    // socket(domain, type, protocol)
    h.install(0x001BCF50u, "socket", [](Emu& e) {
        uint32_t domain = Hle::arg(e, 0), type = Hle::arg(e, 1);
        if (domain != 2 || (type != 1 && type != 2)) {
            // e.g. eenetctl's routing socket (PF_ROUTE, SOCK_RAW) for interface events:
            // a placeholder with no host socket (never readable, writes are dropped).
            int fd = g.next_fd++;
            g.socks[fd] = Sock{INVALID_SOCKET, (int)type, true};
            log(e, "socket(domain %u, type %u, proto %u) -> %d (placeholder)", domain, type, Hle::arg(e, 2), fd);
            Hle::ret(e, (uint32_t)fd);
            return;
        }
        if (!start()) { set_errno(e, E_INVAL); Hle::ret(e, (uint32_t)-1); return; }
        SOCKET s = ::socket(AF_INET, type == 1 ? SOCK_STREAM : SOCK_DGRAM, type == 1 ? IPPROTO_TCP : IPPROTO_UDP);
        if (s == INVALID_SOCKET) { set_errno(e, map_wsa(WSAGetLastError())); Hle::ret(e, (uint32_t)-1); return; }
        u_long nb = 1;
        ioctlsocket(s, FIONBIO, &nb);   // never block the emulation thread
        if (type == 2) {
            // Windows fails the next recvfrom with WSAECONNRESET after a packet to a closed
            // port; on the PS2's stack an unconnected UDP socket never hears of it (the game
            // would take it for a socket error: in the port check, or when a player leaves).
            BOOL off = FALSE;
            DWORD got = 0;
            WSAIoctl(s, _WSAIOW(IOC_VENDOR, 12) /* SIO_UDP_CONNRESET */, &off, sizeof off, nullptr, 0, &got, nullptr, nullptr);
        }
        int fd = g.next_fd++;
        g.socks[fd] = Sock{s, (int)type, false};
        log(e, "socket(%s) -> %d", type == 1 ? "TCP" : "UDP", fd);
        Hle::ret(e, (uint32_t)fd);
    });

    // bind(fd, addr*, len): bound to any local address with the requested port
    h.install(0x001BD020u, "bind", [](Emu& e) {
        Sock* s = lookup(e, Hle::arg(e, 0));
        if (!s) { Hle::ret(e, (uint32_t)-1); return; }
        if (s->s == INVALID_SOCKET) { Hle::ret(e, 0); return; }
        sockaddr_in a = read_sa(e, Hle::arg(e, 1));
        a.sin_addr.s_addr = INADDR_ANY;
        int r = ::bind(s->s, (sockaddr*)&a, sizeof a);
        if (r != 0) {
            int w = WSAGetLastError();
            set_errno(e, map_wsa(w));
            report("%s port %u can't be opened (Winsock error %d%s)", s->type == 2 ? "UDP" : "TCP", ntohs(a.sin_port), w,
                   w == WSAEADDRINUSE || w == WSAEACCES ? ": another program uses it" : "");
        }
        log(e, "bind(%u, port %u) -> %d", Hle::arg(e, 0), ntohs(a.sin_port), r == 0 ? 0 : -1);
        Hle::ret(e, r == 0 ? 0 : (uint32_t)-1);
    });

    // connect(fd, addr*, len): blocking sockets wait up to 10 s
    h.install(0x001BD420u, "connect", [](Emu& e) {
        Sock* s = lookup(e, Hle::arg(e, 0));
        if (!s) { Hle::ret(e, (uint32_t)-1); return; }
        if (s->s == INVALID_SOCKET) { set_errno(e, E_INVAL); Hle::ret(e, (uint32_t)-1); return; }
        sockaddr_in a = read_sa(e, Hle::arg(e, 1));
        const uint32_t fd = Hle::arg(e, 0);
        const bool again = waiting(e, W_CONNECT, fd);   // (a parked connect: it is under way already)
        int r = again ? -1 : ::connect(s->s, (sockaddr*)&a, sizeof a);
        int err = again ? WSAEWOULDBLOCK : r == 0 ? 0 : WSAGetLastError();
        if (r != 0 && err == WSAEWOULDBLOCK) {
            if (s->nonblocking) { set_errno(e, E_INPROGRESS); Hle::ret(e, (uint32_t)-1); return; }
            bool ready = can_park(e) ? ready_now(s->s, true) : wait_ready(s->s, true, 10000);
            if (!ready && can_park(e) && park(e, W_CONNECT, fd, 10000)) return;
            done_waiting(e);
            if (ready) {
                int so = 0, len = sizeof so;
                getsockopt(s->s, SOL_SOCKET, SO_ERROR, (char*)&so, &len);
                err = so;
                r = so == 0 ? 0 : -1;
            } else {
                err = WSAETIMEDOUT;
            }
        }
        if (r != 0) set_errno(e, map_wsa(err));
        log(e, "connect(%u, %s) -> %s", Hle::arg(e, 0), addr_str(a).c_str(), r == 0 ? "connected" : "failed");
        Hle::ret(e, r == 0 ? 0 : (uint32_t)-1);
    });

    auto do_send = [](Emu& e, bool to) {
        Sock* s = lookup(e, Hle::arg(e, 0));
        if (!s) { Hle::ret(e, (uint32_t)-1); return; }
        uint32_t buf = Hle::arg(e, 1), len = Hle::arg(e, 2);
        if (s->s == INVALID_SOCKET) { Hle::ret(e, len); return; }   // placeholder: written data is dropped
        std::string data(len, '\0');
        for (uint32_t k = 0; k < len; k++) data[k] = (char)e.mem.read8(buf + k);
        int r;
        if (to) {
            sockaddr_in a = read_sa(e, Hle::arg(e, 4));
            // UPnP (the game's mrdUPnP port check): SSDP discovery to 239.255.255.250:1900
            // would lead to AddPortMapping requests that change the user's router
            // configuration. Dropped unless --allow-upnp: the game then sees no UPnP router.
            if (a.sin_addr.s_addr == htonl(0xEFFFFFFA) && ntohs(a.sin_port) == 1900 && !net_options.allow_upnp) {
                static bool told = false;
                if (!told) { told = true; log(e, "UPnP discovery (SSDP) suppressed; use --allow-upnp to let the game configure your router"); }
                Hle::ret(e, len);
                return;
            }
            r = ::sendto(s->s, data.data(), (int)len, 0, (sockaddr*)&a, sizeof a);
            if (r > 0 && s->type == 2) { note_peer(a); if (stun_port(a)) s->stun_sent++; }
        } else {
            r = ::send(s->s, data.data(), (int)len, 0);
            if (r < 0 && WSAGetLastError() == WSAEWOULDBLOCK && !s->nonblocking && wait_ready(s->s, true, 5000))
                r = ::send(s->s, data.data(), (int)len, 0);
        }
        if (r < 0) {
            int w = WSAGetLastError();
            static int send_errors = 0;
            if (++send_errors <= 30) log(e, "%s(%u, %u bytes) failed: Winsock error %d", to ? "sendto" : "send", Hle::arg(e, 0), len, w);
            set_errno(e, map_wsa(w)); Hle::ret(e, (uint32_t)-1); return;
        }
        static int sends_logged = 0;
        if (++sends_logged <= 40)
            log(e, "%s(%u, %u bytes%s%s)", to ? "sendto" : "send", Hle::arg(e, 0), len, to ? " to " : "",
                to ? addr_str(read_sa(e, Hle::arg(e, 4))).c_str() : "");
        g.sent += (uint64_t)r;
        Hle::ret(e, (uint32_t)r);
    };
    h.install(0x001BD590u, "send", [do_send](Emu& e) { do_send(e, false); });     // (fd, buf, len, flags)
    h.install(0x001BD640u, "sendto", [do_send](Emu& e) { do_send(e, true); });    // (fd, buf, len, flags, to*, tolen)

    auto do_recv = [](Emu& e, bool from) {
        Sock* s = lookup(e, Hle::arg(e, 0));
        if (!s) { Hle::ret(e, (uint32_t)-1); return; }
        uint32_t buf = Hle::arg(e, 1), len = Hle::arg(e, 2), flags = Hle::arg(e, 3);
        if (s->s == INVALID_SOCKET) { set_errno(e, E_AGAIN); Hle::ret(e, (uint32_t)-1); return; }   // placeholder: nothing to read
        bool dontwait = s->nonblocking || (flags & MSG_DONTWAIT_EE);
        std::string data(len ? len : 1, '\0');
        sockaddr_in a{};
        int alen = sizeof a;
        auto attempt = [&] {
            return from ? ::recvfrom(s->s, data.data(), (int)len, 0, (sockaddr*)&a, &alen) : ::recv(s->s, data.data(), (int)len, 0);
        };
        int r = attempt();
        if (r < 0 && WSAGetLastError() == WSAEWOULDBLOCK && !dontwait) {
            if (can_park(e)) { if (park(e, W_RECV, Hle::arg(e, 0), 2000)) return; }   // (nothing yet: wait in the game, not here)
            else if (wait_ready(s->s, false, 2000)) r = attempt();
        }
        if (can_park(e)) done_waiting(e);
        if (r < 0) {
            int w = WSAGetLastError();
            static int recv_errors = 0;
            if (w != WSAEWOULDBLOCK && ++recv_errors <= 30)
                log(e, "%s(%u) failed: Winsock error %d", from ? "recvfrom" : "recv", Hle::arg(e, 0), w);
            if (w == WSAEWOULDBLOCK && s->type == 1) {   // TCP polls with nothing to read: first few, then every 1000th
                static uint64_t tcp_empty = 0;
                if (++tcp_empty <= 5 || tcp_empty % 1000 == 0) log(e, "recv(%u): nothing yet (%llu such polls)", Hle::arg(e, 0), (unsigned long long)tcp_empty);
            }
            set_errno(e, map_wsa(w)); Hle::ret(e, (uint32_t)-1); return;
        }
        static int recvs_logged = 0;
        if (++recvs_logged <= 40)
            log(e, "%s(%u) -> %d bytes%s%s", from ? "recvfrom" : "recv", Hle::arg(e, 0), r, from ? " from " : "",
                from ? addr_str(a).c_str() : "");
        for (int k = 0; k < r; k++) e.mem.write8(buf + (uint32_t)k, (uint8_t)data[(size_t)k]);
        if (from && Hle::arg(e, 4)) {
            write_sa(e, Hle::arg(e, 4), a);
            if (Hle::arg(e, 5)) e.mem.write32(Hle::arg(e, 5), 16);
        }
        g.received += (uint64_t)r;
        if (r > 0) s->last_rx = GetTickCount64();
        if (r > 0 && from && s->type == 2) { note_peer(a); if (stun_port(a)) s->stun_got++; }
        Hle::ret(e, (uint32_t)r);
    };
    h.install(0x001BD9D8u, "recv", [do_recv](Emu& e) { do_recv(e, false); });      // (fd, buf, len, flags)
    h.install(0x001BDA88u, "recvfrom", [do_recv](Emu& e) { do_recv(e, true); });   // (fd, buf, len, flags, from*, fromlen*)

    // setsockopt(fd, level, option, value*, len)
    h.install(0x001BDFA0u, "setsockopt", [](Emu& e) {
        Sock* s = lookup(e, Hle::arg(e, 0));
        if (!s) { Hle::ret(e, (uint32_t)-1); return; }
        uint32_t level = Hle::arg(e, 1), opt = Hle::arg(e, 2), val = Hle::arg(e, 3) ? e.mem.read32(Hle::arg(e, 3)) : 0;
        if (level == 0xFFFF && opt == 0x1009) s->nonblocking = val != 0;
        else if (s->s == INVALID_SOCKET) {}
        else if (level == 0xFFFF && opt == 0x0004) { BOOL v = val != 0; setsockopt(s->s, SOL_SOCKET, SO_REUSEADDR, (char*)&v, sizeof v); }
        else if (level == 0xFFFF && opt == 0x0020) { BOOL v = val != 0; setsockopt(s->s, SOL_SOCKET, SO_BROADCAST, (char*)&v, sizeof v); }
        log(e, "setsockopt(%u, 0x%X, 0x%X, %u)", Hle::arg(e, 0), level, opt, val);
        Hle::ret(e, 0);
    });

    // select(nfds, read*, write*, except*, timeout*)
    h.install(0x001BE648u, "select", [](Emu& e) {
        uint32_t n = Hle::arg(e, 0), sets[3] = {Hle::arg(e, 1), Hle::arg(e, 2), Hle::arg(e, 3)}, tv = Hle::arg(e, 4);
        fd_set hs[3];
        bool any = false;
        for (int k = 0; k < 3; k++) {
            FD_ZERO(&hs[k]);
            if (!sets[k]) continue;
            for (uint32_t fd = 0; fd < n && fd < 256; fd++) {
                if (!((e.mem.read32(sets[k] + (fd >> 5) * 4) >> (fd & 31)) & 1)) continue;
                auto it = g.socks.find((int)fd);
                if (it != g.socks.end() && it->second.s != INVALID_SOCKET) { FD_SET(it->second.s, &hs[k]); any = true; }
            }
        }
        long ms = tv ? (long)e.mem.read32(tv) * 1000 + (long)e.mem.read32(tv + 4) / 1000 : 2000;
        if (ms > 2000) ms = 2000;                                // never stall the emulation for long
        const bool parkable = ms > 0 && any && can_park(e);      // (then: poll, and the thread waits in the game)
        timeval t{parkable ? 0 : ms / 1000, parkable ? 0 : (ms % 1000) * 1000};
        fd_set saved[3] = {hs[0], hs[1], hs[2]};
        int r = any ? ::select(0, sets[0] ? &hs[0] : nullptr, sets[1] ? &hs[1] : nullptr, sets[2] ? &hs[2] : nullptr, &t) : 0;
        if (parkable) {
            if (r == 0 && park(e, W_SELECT, sets[0] ^ sets[1] ^ sets[2], (int)ms)) return;
            done_waiting(e);
            if (r == 0) { for (int k = 0; k < 3; k++) hs[k] = saved[k]; FD_ZERO(&hs[0]); FD_ZERO(&hs[1]); FD_ZERO(&hs[2]); }
        }
        if (r == 0 && ms > 0 && any) note_timeout("select", (int)ms);
        static int selects_logged = 0;
        if (++selects_logged <= 30)
            log(e, "select(nfds %u,%s%s%s timeout %s) -> %d", n, sets[0] ? " read" : "", sets[1] ? " write" : "", sets[2] ? " except" : "",
                tv ? std::to_string(ms).append(" ms").c_str() : "none", r);
        if (r < 0) { set_errno(e, map_wsa(WSAGetLastError())); Hle::ret(e, (uint32_t)-1); return; }
        for (int k = 0; k < 3; k++) {
            if (!sets[k]) continue;
            for (uint32_t w = 0; w < (n + 31) / 32 && w < 8; w++) {
                uint32_t bits = 0;
                for (uint32_t b = 0; b < 32; b++) {
                    auto it = g.socks.find((int)(w * 32 + b));
                    if (it != g.socks.end() && it->second.s != INVALID_SOCKET && FD_ISSET(it->second.s, &hs[k])) bits |= 1u << b;
                }
                e.mem.write32(sets[k] + w * 4, bits);
            }
        }
        Hle::ret(e, (uint32_t)r);
    });

    // close(fd)
    h.install(0x001BF2E0u, "close", [](Emu& e) {
        auto it = g.socks.find((int)Hle::arg(e, 0));
        if (it == g.socks.end()) { set_errno(e, E_BADF); Hle::ret(e, (uint32_t)-1); return; }
        if (it->second.s != INVALID_SOCKET) closesocket(it->second.s);
        if (it->second.stun_sent) report("UDP port check: %u packets sent, %u replies", it->second.stun_sent, it->second.stun_got);
        g.socks.erase(it);
        log(e, "close(%u)", Hle::arg(e, 0));
        Hle::ret(e, 0);
    });

    // getsockname(fd, addr*, len*) / getpeername (libeenet: PRU_SOCKADDR 15 / PRU_PEERADDR 16).
    // The game's UPnP library asks for its socket's address right after bind; failing
    // that made its worker thread quit and the "Checking UDP port" step wait forever.
    auto sock_addr = [](Emu& e, bool peer) {
        Sock* s = lookup(e, Hle::arg(e, 0));
        if (!s) { Hle::ret(e, (uint32_t)-1); return; }
        sockaddr_in a{};
        a.sin_family = AF_INET;
        if (s->s != INVALID_SOCKET) {
            int alen = sizeof a;
            int r = peer ? ::getpeername(s->s, (sockaddr*)&a, &alen) : ::getsockname(s->s, (sockaddr*)&a, &alen);
            if (r != 0) {
                int w = WSAGetLastError();
                // An unbound Winsock socket fails getsockname; BSD returns 0.0.0.0:0.
                if (peer || w != WSAEINVAL) { set_errno(e, map_wsa(w)); Hle::ret(e, (uint32_t)-1); return; }
                a = sockaddr_in{};
            }
        } else if (peer) {
            set_errno(e, E_NOTCONN);
            Hle::ret(e, (uint32_t)-1);
            return;
        }
        if (uint32_t p = Hle::arg(e, 1)) write_sa(e, p, a);
        if (uint32_t lp = Hle::arg(e, 2)) e.mem.write32(lp, 16);
        log(e, "%s(%u) -> %s", peer ? "getpeername" : "getsockname", Hle::arg(e, 0), addr_str(a).c_str());
        Hle::ret(e, 0);
    };
    h.install(0x001BE2E0u, "getsockname", [sock_addr](Emu& e) { sock_addr(e, false); });
    h.install(0x001BE3E8u, "getpeername", [sock_addr](Emu& e) { sock_addr(e, true); });

    // getsockopt(fd, level, opt, val*, len*): SO_ERROR from the host socket, other options read as 0
    h.install(0x001BE0B0u, "getsockopt", [](Emu& e) {
        Sock* s = lookup(e, Hle::arg(e, 0));
        if (!s) { Hle::ret(e, (uint32_t)-1); return; }
        uint32_t level = Hle::arg(e, 1), opt = Hle::arg(e, 2), val = Hle::arg(e, 3), lenp = Hle::arg(e, 4);
        uint32_t v = 0;
        if (level == 0xFFFF && opt == 0x1007 && s->s != INVALID_SOCKET) {   // SO_ERROR
            int err = 0, elen = sizeof err;
            ::getsockopt(s->s, SOL_SOCKET, SO_ERROR, (char*)&err, &elen);
            v = err ? (uint32_t)map_wsa(err) : 0;
        } else if (level == 0xFFFF && opt == 0x1008) {                     // SO_TYPE
            v = (uint32_t)s->type;
        } else if (level == 0xFFFF && (opt == 0x1001 || opt == 0x1002)) {   // SO_SNDBUF / SO_RCVBUF
            v = 0x8000;
        }
        if (val) e.mem.write32(val, v);
        if (lenp) e.mem.write32(lenp, 4);
        log(e, "getsockopt(%u, 0x%X, 0x%X) -> %u", Hle::arg(e, 0), level, opt, v);
        Hle::ret(e, 0);
    });

    // listen(fd, backlog)
    h.install(0x001BD0E0u, "listen", [](Emu& e) {
        Sock* s = lookup(e, Hle::arg(e, 0));
        if (!s) { Hle::ret(e, (uint32_t)-1); return; }
        int r = s->s == INVALID_SOCKET ? 0 : ::listen(s->s, (int)Hle::arg(e, 1));
        if (r != 0) set_errno(e, map_wsa(WSAGetLastError()));
        log(e, "listen(%u) -> %d", Hle::arg(e, 0), r == 0 ? 0 : -1);
        Hle::ret(e, r == 0 ? 0 : (uint32_t)-1);
    });

    // accept(fd, addr*, len*): blocking sockets wait up to 2 s, then report EAGAIN
    h.install(0x001BD170u, "accept", [](Emu& e) {
        Sock* s = lookup(e, Hle::arg(e, 0));
        if (!s) { Hle::ret(e, (uint32_t)-1); return; }
        if (s->s == INVALID_SOCKET) { set_errno(e, E_INVAL); Hle::ret(e, (uint32_t)-1); return; }
        sockaddr_in a{};
        int alen = sizeof a;
        SOCKET c = ::accept(s->s, (sockaddr*)&a, &alen);
        if (c == INVALID_SOCKET && WSAGetLastError() == WSAEWOULDBLOCK && !s->nonblocking) {
            if (can_park(e)) { if (park(e, W_ACCEPT, Hle::arg(e, 0), 2000)) return; }
            else if (wait_ready(s->s, false, 2000)) c = ::accept(s->s, (sockaddr*)&a, &alen);
        }
        if (can_park(e)) done_waiting(e);
        if (c == INVALID_SOCKET) { set_errno(e, map_wsa(WSAGetLastError())); Hle::ret(e, (uint32_t)-1); return; }
        u_long nb = 1;
        ioctlsocket(c, FIONBIO, &nb);   // host sockets are always non-blocking (see socket)
        int fd = g.next_fd++;
        g.socks[fd] = Sock{c, 1, s->nonblocking};
        if (uint32_t p = Hle::arg(e, 1)) write_sa(e, p, a);
        if (uint32_t lp = Hle::arg(e, 2)) e.mem.write32(lp, 16);
        log(e, "accept(%u) -> %d from %s", Hle::arg(e, 0), fd, addr_str(a).c_str());
        Hle::ret(e, (uint32_t)fd);
    });

    // shutdown(fd, how)
    h.install(0x001BDF10u, "shutdown", [](Emu& e) {
        Sock* s = lookup(e, Hle::arg(e, 0));
        if (!s) { Hle::ret(e, (uint32_t)-1); return; }
        if (s->s != INVALID_SOCKET) ::shutdown(s->s, (int)Hle::arg(e, 1));
        log(e, "shutdown(%u, %u)", Hle::arg(e, 0), Hle::arg(e, 1));
        Hle::ret(e, 0);
    });

    // poll(fds*, nfds, timeout_ms): struct pollfd {int fd; short events; short revents;},
    // BSD bits POLLIN 1, POLLPRI 2, POLLOUT 4, POLLERR 8, POLLHUP 0x10, POLLNVAL 0x20.
    h.install(0x001BECB0u, "poll", [](Emu& e) {
        uint32_t fds = Hle::arg(e, 0), n = Hle::arg(e, 1);
        int32_t timeout = (int32_t)Hle::arg(e, 2);
        fd_set rd, wr, ex;
        FD_ZERO(&rd); FD_ZERO(&wr); FD_ZERO(&ex);
        bool any = false;
        for (uint32_t k = 0; k < n && k < 64; k++) {
            uint32_t p = fds + k * 8;
            auto it = g.socks.find((int)e.mem.read32(p));
            uint16_t ev = e.mem.read16(p + 4);
            if (it == g.socks.end() || it->second.s == INVALID_SOCKET) continue;
            if (ev & 3) FD_SET(it->second.s, &rd);
            if (ev & 4) FD_SET(it->second.s, &wr);
            FD_SET(it->second.s, &ex);
            any = true;
        }
        long ms = timeout < 0 || timeout > 2000 ? 2000 : timeout;   // never stall the emulation for long
        timeval t{ms / 1000, (ms % 1000) * 1000};
        if (any && ::select(0, &rd, &wr, &ex, &t) < 0) { set_errno(e, map_wsa(WSAGetLastError())); Hle::ret(e, (uint32_t)-1); return; }
        int ready = 0;
        for (uint32_t k = 0; k < n && k < 64; k++) {
            uint32_t p = fds + k * 8;
            auto it = g.socks.find((int)e.mem.read32(p));
            uint16_t ev = e.mem.read16(p + 4), rev = 0;
            if (it == g.socks.end()) rev = 0x20;
            else if (it->second.s != INVALID_SOCKET) {
                if ((ev & 3) && FD_ISSET(it->second.s, &rd)) rev |= ev & 1 ? 1 : 2;
                if ((ev & 4) && FD_ISSET(it->second.s, &wr)) rev |= 4;
                if (FD_ISSET(it->second.s, &ex)) rev |= 8;
            }
            e.mem.write16(p + 6, rev);
            if (rev) ready++;
        }
        if (!ready && any && ms > 0) note_timeout("poll", (int)ms);
        static int polls_logged = 0;
        if (++polls_logged <= 30) log(e, "poll(%u fds, timeout %d ms) -> %d", n, timeout, ready);
        Hle::ret(e, (uint32_t)ready);
    });

    // gethostbyname(name) 0x001C3408 and the reentrant form 0x001C3438(name, buf, len)
    // (used by the UDP port check) -> hostent* (or 0, h_errno set)
    auto resolve = [](Emu& e, const char* which) {
        std::string name = e.mem.str(Hle::arg(e, 0), 256);
        std::string ip;
        if (g.resolve.count(name)) ip = g.resolve[name];
        else if (g.resolve.count("*")) ip = g.resolve["*"];
        uint32_t addr = 0;
        bool ok = false;
        if (!ip.empty()) {
            ok = inet_pton(AF_INET, ip.c_str(), &addr) == 1;
        }
        bool via_dns = false;
        if (ip.empty() && start()) {
            // The lookup (this PC's resolver, then the --dns server) runs on its own thread;
            // meanwhile the calling EE thread is parked (a lookup to a distant DNS server took
            // the whole emulator with it). Answers are kept.
            struct Answer { bool ok = false, via_dns = false; uint32_t addr = 0; };
            static std::map<std::string, std::shared_future<Answer>> lookups;
            auto it = lookups.find(name);
            if (it == lookups.end()) {
                std::string dns = net_options.dns;
                it = lookups.emplace(name, std::async(std::launch::async, [name, dns] {
                    Answer an;
                    addrinfo hints{}, *res = nullptr;
                    hints.ai_family = AF_INET;
                    // Konami's names: the --dns server first, as on a PS2 (some providers' DNS
                    // answers names that no longer exist with an address of their own).
                    const std::string own = ".konamionline.com";
                    const bool konami = name.size() > own.size() && name.compare(name.size() - own.size(), own.size(), own) == 0;
                    if (konami && !dns.empty() && dns_query_a(dns, name, an.addr)) { an.ok = an.via_dns = true; return an; }
                    if (getaddrinfo(name.c_str(), nullptr, &hints, &res) == 0 && res) {
                        an.addr = ((sockaddr_in*)res->ai_addr)->sin_addr.s_addr;
                        an.ok = true;
                        freeaddrinfo(res);
                    }
                    if (!an.ok && !konami && !dns.empty() && dns_query_a(dns, name, an.addr)) an.ok = an.via_dns = true;
                    return an;
                }).share()).first;
            }
            const uint32_t key = (uint32_t)std::hash<std::string>{}(name);
            if (it->second.wait_for(std::chrono::seconds(0)) != std::future_status::ready) {
                if (can_park(e) && park(e, W_RESOLVE, key, 15000)) return;
                it->second.wait();   // (no kernel threads, or 15 s passed: as before)
            }
            if (can_park(e)) done_waiting(e);
            Answer an = it->second.get();
            ok = an.ok; addr = an.addr; via_dns = an.via_dns;
            if (!ok) lookups.erase(it);   // (asked again next time)
        }
        log(e, "%s(\"%s\") -> %s%s", which, name.c_str(), ok ? "resolved" : "not found",
            !ip.empty() ? " (--resolve)" : via_dns ? " (--dns)" : "");
        if (!ok) report("\"%s\" not found (%s)", name.c_str(), net_options.dns.empty() ? "no DNS server set" : "the DNS server didn't answer, or doesn't know it");
        if (!ok && net_options.dns.empty()) {
            static bool told = false;   // (once)
            if (!told) std::printf("[net] \"%s\" isn't known to this PC's DNS. Revival servers answer Konami's old names from their own DNS server: "
                                   "pass it with --dns <server> (or MGO_DNS, or play_local -Dns), the DNS server from your PS2 / PCSX2 network settings or the server's guide.\n",
                                   name.c_str());
            told = true;
        }
        if (!ok) { e.mem.write32(H_ERRNO_ADDR, 1); Hle::ret(e, 0); return; }
        // hostent at HOSTENT_ADDR: name @+0x40, alias list @+0x20 (empty), addr list @+0x28, address @+0x30
        uint32_t he = HOSTENT_ADDR;
        for (uint32_t k = 0; k < 0x140; k += 4) e.mem.write32(he + k, 0);
        for (size_t k = 0; k < name.size() && k < 255; k++) e.mem.write8(he + 0x40 + (uint32_t)k, (uint8_t)name[k]);
        e.mem.write32(he + 0x30, addr);
        e.mem.write32(he + 0x28, he + 0x30);   // h_addr_list = {&addr, 0}
        e.mem.write32(he + 0x2C, 0);
        e.mem.write32(he + 0x00, he + 0x40);   // h_name
        e.mem.write32(he + 0x04, he + 0x20);   // h_aliases = {0}
        e.mem.write32(he + 0x08, 2);           // AF_INET
        e.mem.write32(he + 0x0C, 4);
        e.mem.write32(he + 0x10, he + 0x28);
        Hle::ret(e, he);
    };
    h.install(0x001C3408u, "gethostbyname", [resolve](Emu& e) { resolve(e, "gethostbyname"); });
    h.install(0x001C3438u, "gethostbyname_r", [resolve](Emu& e) { resolve(e, "gethostbyname_r"); });

    // ioctl(fd, request, arg): interface queries (BSD SIOCGIF*), FIONBIO, FIONREAD;
    // interface "set" requests (SIOCSIF*, SIOCAIFADDR from libeenet's own setup) are accepted.
    h.install(0x001BF030u, "ioctl", [](Emu& e) {
        uint32_t fd = Hle::arg(e, 0), req = Hle::arg(e, 1), arg = Hle::arg(e, 2);
        uint32_t ip = local_ip(), mask = 0x00FFFFFF;   // 255.255.255.0 (network order)
        auto put_sa = [&](uint32_t v) { sockaddr_in a{}; a.sin_addr.s_addr = v; write_sa(e, arg + 16, a); };
        switch (req) {
            case 0xC0206921u: put_sa(ip); break;                        // SIOCGIFADDR
            case 0xC0206925u: put_sa(mask); break;                      // SIOCGIFNETMASK
            case 0xC0206923u: put_sa(ip | ~mask); break;                // SIOCGIFBRDADDR
            case 0xC0206911u: e.mem.write16(arg + 16, 0x8043); break;   // SIOCGIFFLAGS: up, broadcast, running, multicast
            case 0x8004667Eu: {                                         // FIONBIO
                Sock* s = lookup(e, fd);
                if (!s) { Hle::ret(e, (uint32_t)-1); return; }
                s->nonblocking = e.mem.read32(arg) != 0;
                break;
            }
            case 0x4004667Fu: {                                         // FIONREAD
                Sock* s = lookup(e, fd);
                if (!s) { Hle::ret(e, (uint32_t)-1); return; }
                u_long n = 0;
                if (s->s != INVALID_SOCKET) ioctlsocket(s->s, FIONREAD, &n);
                e.mem.write32(arg, (uint32_t)n);
                break;
            }
            default:
                if ((req & 0xE0000000u) == 0x80000000u && ((req >> 8) & 0xFF) == 'i') {   // _IOW('i', n, ...): interface set ops
                    log(e, "ioctl(%u, 0x%08X) interface setting ignored -> 0", fd, req);
                    Hle::ret(e, 0);
                    return;
                }
                log(e, "ioctl(%u, 0x%08X) not emulated -> -1", fd, req);
                set_errno(e, E_INVAL);
                Hle::ret(e, (uint32_t)-1);
                return;
        }
        log(e, "ioctl(%u, 0x%08X) -> 0", fd, req);
        Hle::ret(e, 0);
    });

    // --- Revival-server compatibility (what the community's PCSX2 patch does) ---
    // The online config (overlay data) is loaded once its web base string is in
    // place: "https://..." at 0x01322413, i.e. *(u16*)0x01322414 == "tt".
    auto online_config_loaded = [](Emu& e) { return e.mem.read16(0x01322414) == 0x7474; };
    // Dnas_Check (online-mode overlay 0x0036B1E8): DNAS servers are gone; succeed.
    if (!net_options.keep_dnas)
        h.install(0x0036B1E8u, "Dnas_Check (skipped)", [](Emu& e) {
            log(e, "DNAS check skipped");
            Hle::ret(e, 0);
        }, [online_config_loaded](Emu& e) {
            return online_config_loaded(e) && Hle::code_is(e, 0x0036B1E8u, {0x27BDFFC0u, 0x3C0E0024u});
        });
    // KMsg_BlowfishPayload (0x00199F38): revival servers expect plain payloads
    // (the XOR + MD5 header framing still applies).
    if (!net_options.kmsg_crypto)
        h.install(0x00199F38u, "KMsg_BlowfishPayload (off)", [](Emu&) {});
    // Web base URL for the HTTP services (account registration, rankings).
    if (!net_options.web_base.empty())
        h.frame_tasks.push_back([online_config_loaded](Emu& e) {
            const std::string& url = net_options.web_base;
            if (!online_config_loaded(e) && e.mem.read8(0x01322413) != 'h') return;
            if (e.mem.str(0x01322413, 64) == url || url.size() > 42) return;
            for (size_t k = 0; k <= url.size(); k++) e.mem.write8(0x01322413 + (uint32_t)k, k < url.size() ? (uint8_t)url[k] : 0);
            log(e, "web base set to %s", url.c_str());
        });

    // libeenet API entries not emulated (sendmsg 0x001BD708, recvmsg 0x001BDB60):
    // log, fail with EBADF (they would otherwise run the real stack's code on
    // sockets it doesn't know).
    static const uint32_t unknown[] = {0x001BD708u, 0x001BDB60u};
    for (uint32_t a : unknown) {
        char nm[32];
        std::snprintf(nm, sizeof nm, "eenet_%08X", a);
        h.install(a, nm, [a](Emu& e) {
            log(e, "unidentified libeenet call 0x%08X(%X, %X, %X, %X) from 0x%08X -> -1", a, Hle::arg(e, 0), Hle::arg(e, 1), Hle::arg(e, 2),
                Hle::arg(e, 3), e.cpu.r32(31));
            set_errno(e, E_BADF);
            Hle::ret(e, (uint32_t)-1);
        });
    }
}

// Savestates: host sockets can't be restored. Every socket comes back as a
// placeholder (sends are dropped, reads find nothing) under its old descriptor.
void net_state_save(Writer& w) {
    w.pod(g.next_fd);
    w.count(g.socks.size());
    for (auto& [fd, s] : g.socks) { w.pod(fd); w.pod(s.type); w.pod(s.nonblocking); }
}

bool net_state_load(Reader& r) {
    for (auto& [fd, s] : g.socks) if (s.s != INVALID_SOCKET) closesocket(s.s);
    g.socks.clear();
    start();
    r.pod(g.next_fd);
    size_t n = r.count();
    for (size_t k = 0; k < n && r.ok; k++) {
        int fd = 0;
        Sock s;
        r.pod(fd); r.pod(s.type); r.pod(s.nonblocking);
        g.socks[fd] = s;
    }
    return r.ok;
}

// The overlay's ping: the round trip to the host of the current match. Called about once a
// second: the busiest UDP peer since the last call (at least 5 datagrams: a match sends many
// a second; the lobby and STUN don't count) becomes the ping thread's target. When you host,
// that is one of your players. -1 outside a match, or while the host doesn't answer pings.
int net_ping_ms() {
    uint64_t best = 0;
    uint32_t most = 0;
    for (auto& [key, n] : g.peers) if (n > most) { most = n; best = key; }
    g.peers.clear();
    uint32_t ip = most >= 5 ? (uint32_t)(best >> 16) : 0;
    g_ping_target = ip;
    static bool started = false;
    if (ip && !started) { started = true; std::thread(ping_thread).detach(); }
    return ip ? g_ping_ms.load() : -1;
}

void net_report() {
    std::printf("network: %zu sockets open, %llu bytes sent, %llu received\n", g.socks.size(), (unsigned long long)g.sent,
                (unsigned long long)g.received);
}
