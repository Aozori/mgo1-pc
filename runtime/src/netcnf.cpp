// HLE of netcnfif (Sony's network configuration service, RPC 0x80001101): the
// "Your Network Configuration File" on the memory card. A PC port has no use for
// PS2 network setup, so instead of reading BWNETCNF files from the card this
// reports one ready-made configuration: Ethernet (the network adaptor), DHCP.
//
// Request (sceNetcnfifArg_t, at the start of the 4 KB buffer):
//   +0x000 data   +0x004 f_no_decode   +0x008 type   +0x00C addr (EE)
//   +0x010 fname[256] ("mc0:")  +0x110 usr_name[256]  +0x210 new_usr_name[256]
// Reply: word 0 = result (count / 0 / negative error); fn 100 puts the IOP
// address of the loaded data in word 3 (the EE then pulls it with
// sceSifGetOtherData, served by Iop::rpc_rdata).
// Types: 0 combination, 1 interface (ifc), 2 device (dev).
// List entry (0x240 bytes): {int type, int stat, sys_name[256] @+8, usr_name[256] @+0x108}.
// Loaded data = sceNetcnfifData_t (0x1340 bytes): 19 x char[256] (attach_ifc,
// attach_dev, dhcp_host_name, address, netmask, gateway, dns1, dns2, phone 1-3,
// auth_name, auth_key, peer_name, vendor, product, chat_additional,
// outside_number, outside_delay), then ints ifc_type, mtu, ifc_idle_timeout,
// dev_type, phy_config, dialing_type, dev_idle_timeout, p0 (0x1300..0x131F),
// then u8 dhcp, dns1_nego, dns2_nego, f_auth, auth, pppoe, prc_nego, acc_nego,
// accm_nego (0x1320..).
#include <cstdio>
#include <cstring>
#include <string>

#include "emu.h"
#include "iop.h"

namespace {
struct Entry { uint32_t type; const char* sys_name; const char* usr_name; };
// The combination's attach_ifc / attach_dev name the ifc / dev entries by sys_name.
const Entry ENTRIES[] = {
    {0, "Combination1", "Combination1"},
    {1, "ifc000.cnf", "PC network (automatic)"},
    {2, "dev000.cnf", "Network Adaptor (Ethernet)"},
};
constexpr uint32_t DATA_SIZE = 0x1340;
constexpr uint32_t IOP_DATA_ADDR = 0x001F0000u;   // where "loaded" data lives in IOP RAM

std::string cstr(const uint8_t* in, uint32_t size, uint32_t off) {
    std::string s;
    for (uint32_t i = off; in && i < size && i < off + 256 && in[i]; i++) s += (char)in[i];
    return s;
}

void build_data(uint8_t* d) {
    std::memset(d, 0, DATA_SIZE);
    auto str = [&](int index, const char* v) { std::strncpy((char*)d + index * 256, v, 255); };
    auto i32 = [&](uint32_t off, uint32_t v) { std::memcpy(d + off, &v, 4); };
    str(0, "ifc000.cnf");                    // attach_ifc
    str(1, "dev000.cnf");                    // attach_dev
    str(14, "SCE");                          // vendor
    str(15, "Ethernet (Network Adaptor)");   // product
    i32(0x1300, 3);                          // ifc_type: nic (network adaptor); the game accepts 2 (ppp) or 3
    i32(0x130C, 3);                          // dev_type: nic
    i32(0x1310, 1);                          // phy_config: auto
    d[0x1320] = 1;                           // dhcp
}
}  // namespace

void Iop::netcnfif(uint32_t fn, const uint8_t* in, uint32_t size, std::vector<uint8_t>& out) {
    auto put32 = [&](size_t off, uint32_t v) { if (off + 4 <= out.size()) std::memcpy(&out[off], &v, 4); };
    auto rd = [&](uint32_t off) { uint32_t v = 0; if (in && off + 4 <= size) std::memcpy(&v, in + off, 4); return v; };
    uint32_t type = rd(8), addr = rd(12), data = rd(0);
    std::string fname = cstr(in, size, 0x10), usr = cstr(in, size, 0x110);
    int32_t result = 0;
    switch (fn) {
        case 0: {   // get count
            result = 0;
            for (auto& e : ENTRIES) if (e.type == type) result++;
            break;
        }
        case 1: {   // get list -> EE addr, at most `data` entries
            uint32_t max = data, n = 0;
            for (auto& e : ENTRIES) {
                if (e.type != type || n >= max) continue;
                uint32_t p = addr + n * 0x240;
                for (uint32_t k = 0; k < 0x240; k += 4) emu.mem.write32(p + k, 0);
                emu.mem.write32(p + 0, e.type);
                emu.mem.write32(p + 4, 0);
                for (size_t k = 0; e.sys_name[k]; k++) emu.mem.write8(p + 8 + (uint32_t)k, (uint8_t)e.sys_name[k]);
                for (size_t k = 0; e.usr_name[k]; k++) emu.mem.write8(p + 0x108 + (uint32_t)k, (uint8_t)e.usr_name[k]);
                n++;
            }
            result = (int32_t)n;
            break;
        }
        case 2: {   // load entry -> EE addr (and the IOP copy for fn 100)
            bool found = false;
            for (auto& e : ENTRIES) if (e.type == type && usr == e.usr_name) found = true;
            if (!found) { result = -8; break; }
            uint8_t d[DATA_SIZE];
            build_data(d);
            if (uint8_t* p = iop_ptr(IOP_DATA_ADDR, DATA_SIZE)) std::memcpy(p, d, DATA_SIZE);
            if (addr) for (uint32_t k = 0; k < DATA_SIZE; k++) emu.mem.write8(addr + k, d[k]);
            result = 0;
            break;
        }
        case 100: {   // get address of the loaded data (IOP)
            uint8_t d[DATA_SIZE];
            build_data(d);
            if (uint8_t* p = iop_ptr(IOP_DATA_ADDR, DATA_SIZE)) std::memcpy(p, d, DATA_SIZE);
            result = 0;
            put32(12, IOP_DATA_ADDR);
            break;
        }
        default:      // 3..10 edits/checks, 11 init, 15 end, 101/102 work area, 103 set env
            result = 0;
            break;
    }
    put32(0, (uint32_t)result);
    if (trace && ++netcnf_logged <= 24)
        std::printf("[netcnfif] fn %u type %u \"%s\" user \"%s\" addr 0x%08X -> %d\n", fn, type, fname.c_str(), usr.c_str(), addr, result);
}
