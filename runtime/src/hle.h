// High-level replacements for game/SDK functions. When execution reaches a
// hooked address (a function entry, not in a branch delay slot), the C++
// handler runs instead: it reads its arguments from a0..a3 / t0..t3, sets v0
// and returns to ra. The static recompiler will use the same hooks.
#pragma once
#include <cstdint>
#include <functional>
#include <initializer_list>
#include <map>
#include <string>
#include <vector>

struct Emu;

struct Hle {
    using Fn = std::function<void(Emu&)>;
    using Guard = std::function<bool(Emu&)>;   // false: run the original code instead (e.g. overlay not loaded)
    struct Hook { std::string name; Fn fn; Guard guard; uint64_t calls = 0, declined = 0; };

    std::map<uint32_t, Hook> hooks;               // by physical address
    std::vector<uint64_t> mark = std::vector<uint64_t>(32 * 1024 * 1024 / 4 / 64, 0);   // one bit per word of RAM
    bool trace = true;
    bool retry = false;   // set by a hook that parked its thread: the call runs again when it wakes (pc stays)
    std::vector<Fn> frame_tasks;                  // run at every VBlank (memory patches that wait for data to load)
    void vblank(Emu& e) { for (auto& f : frame_tasks) f(e); }

    void install(uint32_t addr, const std::string& name, Fn fn, Guard guard = nullptr);
    // Guard helper: the words at addr must match (code-signature check for overlay addresses).
    static bool code_is(Emu& e, uint32_t addr, std::initializer_list<uint32_t> words);
    bool hooked(uint32_t pc) const {
        uint32_t w = (pc & 0x01FFFFFFu) >> 2;
        return (mark[w >> 6] >> (w & 63)) & 1;
    }
    bool call(Emu& e, uint32_t pc);               // run the hook at pc and return to ra; false if its guard declined

    // Argument / return helpers (EE ABI: a0-a3 = $4-$7, then t0-t3 = $8-$11).
    static uint32_t arg(Emu& e, int i);
    static void ret(Emu& e, uint32_t v);
};

void install_net_hooks(Emu& e, Hle& h);           // net.cpp
void install_hud_hooks(Hle& h, bool edges);       // hud.cpp
void net_add_resolve(const std::string& spec);    // --resolve HOST=IP
void net_report();
int net_ping_ms();                                // round trip to the match's host in ms (-1: none)
struct Writer;
struct Reader;
void net_state_save(Writer& w);                // savestates (sockets come back as placeholders)
bool net_state_load(Reader& r);
// dns: a DNS server (address or name) asked for names this PC's resolver can't find, as the
// DNS server in a PS2's network settings (revival services answer Konami's old host names).
struct NetOptions { bool keep_dnas = false, kmsg_crypto = false, allow_upnp = false; std::string web_base, dns; };
extern NetOptions net_options;                    // --keep-dnas, --kmsg-crypto, --web-base, --dns
