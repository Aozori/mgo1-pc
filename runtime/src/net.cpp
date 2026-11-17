// Network HLE: the game talks to Sony's libeenet (an EE-side TCP/IP stack whose
// Ethernet driver sits on the IOP). A PC port doesn't need that stack, so the
// game-facing entry points are replaced here: the link/interface checks report a
// connected adapter, and (as the game reaches them) the socket calls map onto
// the host's sockets.
//
// Interface events (game callback 0x0016CB78, registered with eenetctl) set bits
// in g_NetEventFlags (0x0023C008), which Net_WaitLinkEvent polls:
//   event 1 (attach)  -> bit 0x1, plus per-interface bits in 0x0023C02C for
//                        each name-table entry ("smap0", "ppp0", "smap0") that matches
//   event 5           -> bit 0x1000 (and fetches addresses into 0x0028B538/3C)
//   event 10 / 11     -> bits 0x2 / 0x4
//   event 12          -> bit 0x8
#include <cstdio>

#include "emu.h"
#include "hle.h"

namespace {
constexpr uint32_t NET_EVENT_FLAGS = 0x0023C008u;
constexpr uint32_t NET_IF_BITS = 0x0023C02Cu;
}  // namespace

void install_net_hooks(Emu& e, Hle& h) {
    // Net_WaitLinkEvent(mask, timeout_60ths, cancelable, ifindex) -> event flags
    h.install(0x0016CD50u, "Net_WaitLinkEvent", [](Emu& e) {
        uint32_t mask = Hle::arg(e, 0), timeout = Hle::arg(e, 1);
        uint32_t flags = e.mem.read32(NET_EVENT_FLAGS) | mask;
        e.mem.write32(NET_EVENT_FLAGS, flags);
        if (mask & 1) e.mem.write32(NET_IF_BITS, e.mem.read32(NET_IF_BITS) | 0x5);   // "smap0" entries 0 and 2 attached
        if (e.trace_syscalls) std::printf("[net] Net_WaitLinkEvent(mask 0x%X, timeout %u) -> 0x%X (adapter present)\n", mask, timeout, flags);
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
        if (e.trace_syscalls) std::printf("[net] sceEENetGetIfinfo(\"%s\", code %u) not emulated -> -1\n", ifname.c_str(), code);
        Hle::ret(e, (uint32_t)-1);
    });
}
