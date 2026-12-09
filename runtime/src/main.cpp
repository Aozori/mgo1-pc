// mgo1-run: boot the MGO executable (optionally with a stage overlay) in the
// EE interpreter + HLE kernel and report how far it gets.
//
// Usage: mgo1-run <flat image at 0x00100000> [options]
//   image: disc/MGS3_N.unpacked.bin, or disc/stage_ntmenu2.bin (ELF + overlay)
//   --entry HEX      entry point (default 0x00100024)
//   --max-steps N    stop after N instructions (default 50,000,000)
//   --max-vblanks N  stop after N VBlanks (frames), whichever limit comes first
//   --capture-at N PATH  start a graphics capture (8 VBlanks) at VBlank N; replay with --replay PATH [PNG-DIR]
//   --load-state PATH    start from a savestate (F5 in the window, or --save-state-at N PATH)
//   --window         live window: frame display, keyboard/controller as pad 1, real-time pacing
//   --widescreen     16:9: the game's 3D view widened (patch) and the picture shown 16:9 (MGO_WIDESCREEN=1 too)
//   --widescreen-hud 16:9 with the 2D HUD and menus kept 4:3 in the middle, not stretched (MGO_WIDESCREEN=2 too)
//   --widescreen-edges 16:9 with the HUD unstretched and its elements at the picture's edges (MGO_WIDESCREEN=3 too)
//   --overlay        start the window with the FPS / ping overlay on (F9 toggles it; also MGO_OVERLAY=1)
//                    (no step limit unless --max-steps is given; closing the window ends the run)
//   --overlay-mode M FPS / ping overlay lines: fps, ping, both or off
//   --public         public build (the launcher): no development hotkeys, the keyboard only as
//                    the game's USB keyboard, a crash report if the emulator stops on an error
//   --keyboard on|off  the game's USB keyboard (chat) in the window (default on)
//   --renderer R     vulkan (default with the window; software if Vulkan isn't available) or software
//   --scale N        render at N times the PS2's resolution (1-4, Vulkan; as MGO_SCALE)
//   --fullscreen     borderless fullscreen (Alt+Enter toggles)   --monitor N  which monitor (0 = first)
//   --no-rumble      no controller vibration
//   --log FILE       console output to FILE (crash reports include its end)
//   --crash-dir DIR  where crash reports go (default: the current folder)
//   --title TEXT     the window's title
// Launcher helpers (instead of an image):
//   mgo1-run --verify-disc ISO            check the disc image against the manifest (progress lines)
//   mgo1-run --build-game ISO OUT.bin     unpack the game's executable from the disc image
//   --trace          print every executed pc
//   --trace-hw       print hardware register accesses
//   --quiet          don't print syscalls as they happen (network calls are still logged)
//   --no-net-log     don't print [net] lines
//   --no-sound       no sound (the window plays it by default; MGO_SND_WAV=FILE renders it to a WAV instead,
//                    advanced per VBlank, also headless)
//   --iso PATH       the disc image; serves cdrom0: to the game's file I/O
//   --resolve H=IP   answer gethostbyname(H) with IP ("*=IP" for every name)
//   --web-base URL   rewrite the online web base (e.g. http://127.0.0.1/us/mgs3/)
//   --dns SERVER     DNS server (address or name) for names this PC can't resolve, as a
//                    PS2's network settings name one (revival servers answer Konami's old
//                    host names there). Also MGO_DNS.
//   --server MODE    which servers: "local" (the local test server: every name -> 127.0.0.1,
//                    web base http://127.0.0.1/us/mgs3/) or "live" (SaveMGO: web base
//                    http://savemgo.com/us/mgs3/, names through this PC's DNS). Also MGO_SERVER.
//   --keep-dnas / --kmsg-crypto  keep the DNAS check / KMsg payload encryption (skipped / off by default)
//   --allow-upnp     let the game's UPnP code reach the LAN (it may add port mappings on your router)
//   --pad SCRIPT     scripted pad 1 input: "VBLANK:button[+button][/frames],..." (e.g. 2400:cross,2600:start/30)
//   --type VB:TEXT   type TEXT on the USB keyboard at VBlank VB (a backslash-n = Enter; repeatable)
//   --key VB:U/N     hold the USB key with HID usage U (hex) for N VBlanks from VBlank VB (repeatable)
//   --shots DIR:N    write the displayed frame to DIR every N VBlanks
//   --memcard PATH   memory card 1 as an 8 MB PCSX2 .ps2 image (default disc/memcard0.ps2, created
//                    formatted if missing); --no-memcard: slot empty
//   --call HEX A0 A1 A2 A3   (debugging) run one function with 64-bit args, print v0/v1, exit
//   --watch-pc HEX   count how often pc reaches HEX, by return address
//   --watch-mem HEX  print every change of the word at HEX (pc, thread)
//   --screenshot PATH  write the displayed frame (DISPFB/DISPLAY) as a PNG at the end
//   --vram-png PATH  write all 4 MB of GS memory as a 1024x1024 PNG at the end
//   --dump-ram PATH  write EE RAM (32 MB) to PATH at the end
//   --peek HEX[:N]   at the end, print N (default 4) words of EE memory at HEX
//   --decomp         run the decompiled functions (src/decomp/) instead of the game's code (also
//                    MGO_DECOMP=1); MGO_DECOMP_CHECK=N checks them instead (docs/DECOMP.md)
#include <chrono>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <io.h>
#include <xmmintrin.h>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "crash.h"
#include "devices.h"
#include "disc.h"
#include "iso.h"
#include "gs.h"
#include "vu_jit.h"
#include "gs_gpu.h"
#include "hle.h"
#include "decomp/decomp.h"
#ifdef MGO_DEV_LOCAL
void dev_local_install(Emu& e, Hle& h);
#endif
#include "profiler.h"
#include "savestate.h"
#include "window.h"
#include "snd.h"
#include "emu.h"
#include "iop.h"
#include "kernel.h"

#ifndef MGO_VERSION
#define MGO_VERSION "dev"
#endif

namespace {
// --verify-disc / --build-game: the launcher reads these lines from the output.
//   progress DONE TOTAL / file PATH ok|missing|size|hash / result ok / result fail MESSAGE
int disc_tool(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    std::string mode = argv[1];
    if (argc < 3 || (mode == "--build-game" && argc < 4)) { std::printf("result fail missing arguments\n"); return 1; }
    Iso iso;
    std::string err;
    if (!iso.open(argv[2])) { std::printf("result fail cannot open the disc image (not an ISO 9660 image?)\n"); return 1; }
    if (!disc_identify(iso, err)) { std::printf("result fail %s\n", err.c_str()); return 1; }
    if (mode == "--verify-disc") {
        std::vector<DiscCheck> checks;
        int last = -1;
        bool ok = disc_verify(iso, checks, [&](uint64_t done, uint64_t total) {
            int pct = total ? (int)(done * 1000 / total) : 1000;
            if (pct != last) { last = pct; std::printf("progress %llu %llu\n", (unsigned long long)done, (unsigned long long)total); }
        });
        int bad = 0;
        for (const DiscCheck& c : checks) {
            const char* st = c.hash_ok ? "ok" : !c.found ? "missing" : !c.size_ok ? "size" : "hash";
            if (!c.hash_ok) bad++;
            std::printf("file %s %s\n", c.path.c_str(), st);
        }
        if (ok) std::printf("result ok all %zu files match\n", checks.size());
        else std::printf("result fail %d of %zu files don't match the original disc\n", bad, checks.size());
        return ok ? 0 : 1;
    }
    std::vector<uint8_t> img;
    if (!disc_build_exe(iso, img, err)) { std::printf("result fail %s\n", err.c_str()); return 1; }
    std::error_code ec;
    std::filesystem::path out = argv[3];
    if (out.has_parent_path()) std::filesystem::create_directories(out.parent_path(), ec);
    std::string tmp = out.string() + ".tmp";
    FILE* f = std::fopen(tmp.c_str(), "wb");
    if (!f || std::fwrite(img.data(), 1, img.size(), f) != img.size()) {
        if (f) std::fclose(f);
        std::printf("result fail cannot write %s\n", out.string().c_str());
        return 1;
    }
    std::fclose(f);
    std::filesystem::rename(tmp, out, ec);
    if (ec) { std::printf("result fail cannot write %s\n", out.string().c_str()); return 1; }
    std::printf("result ok %zu bytes\n", img.size());
    return 0;
}
}  // namespace

int main(int argc, char** argv) {
    if (argc >= 2 && (std::string(argv[1]) == "--verify-disc" || std::string(argv[1]) == "--build-game")) return disc_tool(argc, argv);
    if (argc >= 2 && std::string(argv[1]) == "--version") { std::printf("mgo1-run %s\n", MGO_VERSION); return 0; }
    // PS2 float behaviour on the emulation thread (the EE FPU, VU0 and VU1 all run here;
    // the drawing threads keep their own state):
    // - Rounding toward zero (MXCSR RC = 11), as the EE FPU and the VUs do. Games rely on
    //   it: MGS3 draws its snow-capped hills twice (rock, then snow blended over it with
    //   a GEQUAL depth test) and the snow pass computes its Z separately with a small
    //   bias; with x86 round-to-nearest some snow vertices came out 1 below the rock
    //   and the snow vanished in triangle-shaped patches, frame to frame.
    //   MGO_FPU_NEAREST=1 keeps x86 rounding (the old behaviour).
    // - No denormals (FTZ + DAZ): the PS2 units read and produce zero, and on x86 an SSE
    //   operation that meets one takes a microcode assist (~100+ cycles; in grass-heavy
    //   scenes one multiply in VU1's vertex loop took ~40% of that loop).
    //   MGO_FPU_DENORMALS=1 keeps x86 denormals.
    {
        uint32_t csr = _mm_getcsr();
        if (!std::getenv("MGO_FPU_NEAREST")) csr = (csr & ~0x6000u) | 0x6000u;
        if (!std::getenv("MGO_FPU_DENORMALS")) csr |= 0x8000u | 0x0040u;
        _mm_setcsr(csr);
    }
    if (argc < 2) {
        std::fprintf(stderr, "usage: %s <image at 0x00100000> [--entry HEX] [--max-steps N] [--trace] [--trace-hw] [--quiet]\n", argv[0]);
        return 1;
    }
    if (std::string(argv[1]) == "--replay") {
        // Debugging: replay a graphics capture (F10 in the window) through VIF1/VU1/GS only.
        if (argc < 3) { std::fprintf(stderr, "usage: %s --replay CAPTURE [PNG-DIR]\n", argv[0]); return 1; }
        static Emu remu;
        static Gs rgs(remu);
        remu.gs = &rgs;
        if (const char* n = std::getenv("MGO_PRIM_LOG")) rgs.prim_log = (uint32_t)std::strtoul(n, nullptr, 10);
        if (const char* n = std::getenv("MGO_VU1_TRACE")) rgs.vu1.trace_program = std::strtoull(n, nullptr, 10);
        if (const char* n = std::getenv("MGO_SKIP_SOURCE")) rgs.skip_source = (uint32_t)std::strtoul(n, nullptr, 16);
        return gs_replay(rgs, argv[2], argc > 3 ? argv[3] : "");
    }
    const char* image = argv[1];
    uint32_t base = 0x00100000, entry = 0x00100024;
    uint64_t max_steps = 50'000'000;
    uint64_t max_vblanks = 0;   // 0 = no frame limit
    bool widescreen = false;   // --widescreen
    bool widescreen_hud = false;   // --widescreen-hud
    bool widescreen_edges = false; // --widescreen-edges
    bool max_steps_given = false, use_window = false, no_sound = false, overlay = false, resolve_given = false;
    bool decomp_run = false;   // --decomp
    int overlay_mode = -1;      // --overlay-mode (-1: --overlay / F9 decide)
    Window::Options wopt;       // --public, --keyboard, --fullscreen, --monitor, --no-rumble, --title
    std::string renderer, scale_arg, log_path, crash_dir;
    std::string server_mode;   // --server / MGO_SERVER: local | live
    uint64_t capture_at = 0;     // --capture-at VBLANK: start a graphics capture there (headless)
    uint64_t save_state_at = 0;  // --save-state-at VBLANK PATH
    std::string save_state_path, load_state_path;
    std::string capture_path;
    std::string iso_path;
    std::vector<std::pair<uint64_t, std::string>> type_script;   // --type
    struct KeyHold { uint64_t vblank; uint8_t usage; uint64_t frames; };
    std::vector<KeyHold> key_script;   // --key
    std::string pad_spec, shots_spec;            // --pad scripted input, --shots DIR:EVERY_N_VBLANKS
    std::string memcard_path = "disc/memcard0.ps2";   // --memcard: 8 MB .ps2 image for slot 1 ("" = no card)
    std::vector<std::pair<uint32_t, uint32_t>> peeks;
    std::string dump_path;   // --dump-ram: write the 32 MB of EE RAM at the end
    std::string shot_path, vram_path, vu1_dump;   // --screenshot / --vram-png: PNGs written at the end
    struct Watch { uint64_t hits = 0; std::map<uint32_t, uint64_t> callers; };
    std::map<uint32_t, Watch> watch_pcs;   // --watch-pc: hit counts by ra
    std::map<uint32_t, uint64_t> trace_calls;   // --trace-call HEX[:N]: log args/return of the first N calls
    struct ActiveCall { uint32_t func, ra, sp; int thread; };
    std::vector<ActiveCall> active_calls;
    uint32_t watch_mem = 0, watch_val = 0; // --watch-mem: report every change of this word
    uint32_t call_func = 0;
    uint64_t call_args[4] = {};
    Emu emu;
    for (int i = 2; i < argc; i++) {
        std::string a = argv[i];
        if (a == "--entry" && i + 1 < argc) entry = (uint32_t)std::strtoul(argv[++i], nullptr, 16);
        else if (a == "--max-steps" && i + 1 < argc) { max_steps = std::strtoull(argv[++i], nullptr, 10); max_steps_given = true; }
        else if (a == "--window") use_window = true;
        else if (a == "--widescreen") widescreen = true;
        else if (a == "--widescreen-hud") widescreen = widescreen_hud = true;
        else if (a == "--widescreen-edges") widescreen = widescreen_hud = widescreen_edges = true;
        else if (a == "--overlay") overlay = true;
        else if (a == "--decomp") decomp_run = true;
        else if (a == "--overlay-mode" && i + 1 < argc) {
            std::string m = argv[++i];
            overlay_mode = m == "fps" ? 1 : m == "ping" ? 2 : m == "both" ? 3 : m == "off" ? 0 : -2;
            if (overlay_mode == -2) { std::fprintf(stderr, "--overlay-mode: fps, ping, both or off\n"); return 1; }
        }
        else if (a == "--public") wopt.public_mode = true;
        else if (a == "--keyboard" && i + 1 < argc) wopt.keyboard = std::string(argv[++i]) != "off";
        else if (a == "--renderer" && i + 1 < argc) renderer = argv[++i];
        else if (a == "--scale" && i + 1 < argc) scale_arg = argv[++i];
        else if (a == "--fullscreen") wopt.fullscreen = true;
        else if (a == "--monitor" && i + 1 < argc) wopt.monitor = std::atoi(argv[++i]);
        else if (a == "--no-rumble") wopt.rumble = false;
        else if (a == "--title" && i + 1 < argc) wopt.title = argv[++i];
        else if (a == "--log" && i + 1 < argc) log_path = argv[++i];
        else if (a == "--crash-dir" && i + 1 < argc) crash_dir = argv[++i];
        else if (a == "--load-state" && i + 1 < argc) load_state_path = argv[++i];
        else if (a == "--save-state-at" && i + 2 < argc) { save_state_at = std::strtoull(argv[++i], nullptr, 10); save_state_path = argv[++i]; }
        else if (a == "--capture-at" && i + 2 < argc) { capture_at = std::strtoull(argv[++i], nullptr, 10); capture_path = argv[++i]; }
        else if (a == "--max-vblanks" && i + 1 < argc) max_vblanks = std::strtoull(argv[++i], nullptr, 10);
        else if (a == "--trace") emu.trace = true;
        else if (a == "--trace-hw") emu.mem.trace_hw = true;
        else if (a == "--quiet") emu.trace_syscalls = false;
        else if (a == "--no-net-log") emu.trace_net = false;
        else if (a == "--no-sound") no_sound = true;
        else if (a == "--iso" && i + 1 < argc) iso_path = argv[++i];
        else if (a == "--memcard" && i + 1 < argc) memcard_path = argv[++i];
        else if (a == "--no-memcard") memcard_path.clear();
        else if (a == "--pad" && i + 1 < argc) pad_spec = argv[++i];
        else if (a == "--key" && i + 1 < argc) {   // VBLANK:usage/frames (hold one USB key, HID usage in hex)
            std::string v = argv[++i];
            size_t c = v.find(':'), sl = v.find('/');
            if (c == std::string::npos) { std::fprintf(stderr, "bad --key (VBLANK:usage/frames)\n"); return 1; }
            key_script.push_back({std::strtoull(v.c_str(), nullptr, 10), (uint8_t)std::strtoul(v.c_str() + c + 1, nullptr, 16),
                                  sl == std::string::npos ? 30ull : std::strtoull(v.c_str() + sl + 1, nullptr, 10)});
        }
        else if (a == "--type" && i + 1 < argc) {   // VBLANK:text (USB keyboard; a backslash-n = Enter)
            std::string v = argv[++i];
            size_t c = v.find(':');
            if (c == std::string::npos) { std::fprintf(stderr, "bad --type (VBLANK:text)\n"); return 1; }
            std::string text;
            for (size_t k = c + 1; k < v.size(); k++) {
                if (v[k] == '\\' && k + 1 < v.size() && v[k + 1] == 'n') { text += '\n'; k++; }
                else text += v[k];
            }
            type_script.push_back({std::strtoull(v.c_str(), nullptr, 10), text});
        }
        else if (a == "--resolve" && i + 1 < argc) { net_add_resolve(argv[++i]); resolve_given = true; }
        else if (a == "--server" && i + 1 < argc) server_mode = argv[++i];
        else if (a == "--keep-dnas") net_options.keep_dnas = true;
        else if (a == "--kmsg-crypto") net_options.kmsg_crypto = true;
        else if (a == "--allow-upnp") net_options.allow_upnp = true;
        else if (a == "--web-base" && i + 1 < argc) net_options.web_base = argv[++i];
        else if (a == "--dns" && i + 1 < argc) net_options.dns = argv[++i];
        else if (a == "--shots" && i + 1 < argc) shots_spec = argv[++i];
        else if (a == "--call" && i + 5 < argc) {
            call_func = (uint32_t)std::strtoul(argv[++i], nullptr, 16);
            for (int k = 0; k < 4; k++) call_args[k] = std::strtoull(argv[++i], nullptr, 0);
        }
        else if (a == "--screenshot" && i + 1 < argc) shot_path = argv[++i];
        else if (a == "--vu1-hang-dump" && i + 1 < argc) vu1_dump = argv[++i];
        else if (a == "--vram-png" && i + 1 < argc) vram_path = argv[++i];
        else if (a == "--dump-ram" && i + 1 < argc) dump_path = argv[++i];
        else if (a == "--watch-mem" && i + 1 < argc) watch_mem = (uint32_t)std::strtoul(argv[++i], nullptr, 16);
        else if (a == "--trace-call" && i + 1 < argc) {
            std::string t = argv[++i];
            size_t c = t.find(':');
            trace_calls[(uint32_t)std::strtoul(t.c_str(), nullptr, 16)] = c == std::string::npos ? 50 : std::strtoull(t.c_str() + c + 1, nullptr, 10);
        }
        else if (a == "--watch-pc" && i + 1 < argc) watch_pcs[(uint32_t)std::strtoul(argv[++i], nullptr, 16)];
        else if (a == "--peek" && i + 1 < argc) {
            char* end;
            uint32_t addr = (uint32_t)std::strtoul(argv[++i], &end, 16);
            peeks.push_back({addr, *end == ':' ? (uint32_t)std::strtoul(end + 1, nullptr, 10) : 4});
        }
        else { std::fprintf(stderr, "unknown option %s\n", a.c_str()); return 1; }
    }
    if (!log_path.empty()) {   // (the launcher: everything printed goes to the log file)
        if (std::freopen(log_path.c_str(), "w", stdout)) {
            std::setvbuf(stdout, nullptr, _IOFBF, 1 << 16);
            _dup2(_fileno(stdout), _fileno(stderr));
        }
    }
    std::printf("mgo1-run %s\n", MGO_VERSION);
    if (!std::getenv("MGO_ECOQOS")) no_power_throttling();   // (MGO_ECOQOS=1: leave it to Windows)
    crash_install(crash_dir, log_path, [&emu] {
        char b[256];
        std::snprintf(b, sizeof b, "VBlank %llu, %llu instructions, EE pc 0x%08X ra 0x%08X%s%s",
                      emu.dev ? (unsigned long long)emu.dev->vblanks : 0ull, (unsigned long long)emu.steps, emu.cpu.pc, emu.cpu.r32(31),
                      emu.halted ? ", halted: " : "", emu.halted ? emu.halt_reason.c_str() : "");
        return std::string(b);
    });
    if (const char* t = std::getenv("MGO_CRASH_TEST")) {   // (testing the crash reports: 1 = access violation, 2 = halt)
        if (t[0] == '1') *(volatile int*)nullptr = 0;
        if (t[0] == '2') emu.halt("crash report test");
    }
    // Renderer and scale (read by the GS when it starts).
    if (renderer == "software") _putenv_s("MGO_GS_GPU", "0");
    else if (!renderer.empty() && renderer != "vulkan") { std::fprintf(stderr, "--renderer: vulkan or software\n"); return 1; }
    if (!scale_arg.empty()) _putenv_s("MGO_SCALE", scale_arg.c_str());
    // Which servers (--server / MGO_SERVER). The live revival service needs what its
    // PCSX2 cheat does: DNAS skipped and plain KMsg payloads (both already the default
    // here) and its web base; the game then downloads its config there, which names the
    // gateway and STUN hosts, resolved through this PC's DNS.
    if (server_mode.empty()) if (const char* v = std::getenv("MGO_SERVER")) server_mode = v;
    if (net_options.dns.empty()) if (const char* v = std::getenv("MGO_DNS")) net_options.dns = v;
    if (server_mode == "live") {
        if (net_options.web_base.empty()) net_options.web_base = "http://savemgo.com/us/mgs3/";
        if (resolve_given) std::printf("network: note: --resolve also given; those names won't reach the live servers\n");
        std::printf("network: live servers (web base %s; host names through this PC's DNS%s)\n", net_options.web_base.c_str(),
                    net_options.dns.empty() ? ", no --dns given" : ", then the --dns server");
    } else if (server_mode == "local") {
        if (!resolve_given) net_add_resolve("*=127.0.0.1");
        if (net_options.web_base.empty()) net_options.web_base = "http://127.0.0.1/us/mgs3/";
        std::printf("network: local test server (%s)\n", net_options.web_base.c_str());
    } else if (!server_mode.empty()) {
        std::fprintf(stderr, "--server / MGO_SERVER: \"%s\" is not local or live\n", server_mode.c_str());
        return 1;
    }

    FILE* f = std::fopen(image, "rb");
    if (!f) { std::fprintf(stderr, "cannot open %s\n", image); return 1; }
    size_t n = std::fread(emu.mem.ram.data() + base, 1, RAM_SIZE - base, f);
    std::fclose(f);
    std::printf("loaded %s: %zu bytes at 0x%08X, entry 0x%08X\n", image, n, base, entry);

    Kernel kernel(emu);
    emu.kernel = &kernel;
    Iop iop(emu);
    emu.iop = &iop;
    iop.trace = emu.trace_syscalls;
    if (!memcard_path.empty()) {
        if (!iop.mc[0].open(memcard_path)) { std::fprintf(stderr, "cannot open memory card %s\n", memcard_path.c_str()); return 1; }
        std::printf("memory card 1: %s%s\n", memcard_path.c_str(), iop.mc[0].created ? " (new, formatted)" : "");
    }
    if (!iso_path.empty()) {
        if (!iop.iso.open(iso_path)) { std::fprintf(stderr, "cannot open ISO %s\n", iso_path.c_str()); return 1; }
        std::printf("disc image: %s\n", iso_path.c_str());
    }
    Devices dev(emu);
    emu.dev = &dev;
    emu.mem.devices = &dev;
    Gs::prefer_gpu = use_window;   // (the live window draws with Vulkan when it can; MGO_GS_GPU=0 forces software)
    Gs gs(emu);
    emu.gs = &gs;
    Hle hle;
    emu.hle = &hle;
    install_net_hooks(emu, hle);
    if (const char* v = std::getenv("MGO_DECOMP")) decomp_run = decomp_run || (*v && *v != '0');
    if (decomp_run && decomp::check_calls())
        std::printf("decomp: MGO_DECOMP_CHECK is set: the decompiled functions are checked, not run instead\n");
    else if (decomp_run)
        decomp_install(hle);
#ifdef MGO_DEV_LOCAL
    dev_local_install(emu, hle);   // (src/dev_local.cpp: local, git-ignored experiments)
#endif
    gs.trace = emu.trace_syscalls;
    if (!pad_spec.empty() && !iop.parse_pad_script(pad_spec)) { std::fprintf(stderr, "bad --pad script\n"); return 1; }
    iop.kb_script = type_script;
    if (const char* ws = std::getenv("MGO_WIDESCREEN"); ws && ws[0] >= '1' && ws[0] <= '3') { widescreen = true; widescreen_hud |= ws[0] >= '2'; widescreen_edges |= ws[0] == '3'; }
    if (widescreen) { g_display_aspect_w = 16; g_display_aspect_h = 9; }
    if (widescreen_hud) {
        Gs::hud_squeeze = 0.75f;   // (4:3 inside 16:9)
        install_hud_hooks(hle, widescreen_edges);
    }
    {   // a USB keyboard for the game's chat: with the window (typing mode, F2) or a --type script
        const char* kb = std::getenv("MGO_USB_KEYBOARD");
        iop.kb_attached = ((use_window && wopt.keyboard) || !type_script.empty() || !key_script.empty()) && !(kb && kb[0] == '0');
    }
    if (!shots_spec.empty()) {
        size_t colon = shots_spec.rfind(':');
        gs.shot_dir = shots_spec.substr(0, colon);
        gs.shot_every = colon == std::string::npos ? 60 : (uint32_t)std::strtoul(shots_spec.c_str() + colon + 1, nullptr, 10);
    }
    gs.vu1.hang_dump = vu1_dump;
    kernel.boot_main_thread(entry);
    if (const char* t = std::getenv("MGO_VU0_TRACE")) {   // debugging: "first[-last]" VU0 micro runs (1-based, counted from start/load)
        gs.vu0_micro.trace_program = std::strtoull(t, nullptr, 10);
        const char* dash = std::strchr(t, '-');
        gs.vu0_micro.trace_until = dash ? std::strtoull(dash + 1, nullptr, 10) : gs.vu0_micro.trace_program;
    }
    // Sound: the native driver (snd.h) follows the game's sound command ring.
    {
        const char* wav = std::getenv("MGO_SND_WAV");
        const char* off = std::getenv("MGO_SOUND");
        if (!no_sound && !(off && off[0] == '0') && (use_window || wav) && iop.iso.is_open()) {
            std::string info;
            iop.snd = snd_create(use_window && !wav, wav ? wav : "", info);
            std::printf("sound: %s\n", info.c_str());
        }
    }
    if (!load_state_path.empty()) {
        std::string err;
        if (!load_state(emu, load_state_path, err)) { std::fprintf(stderr, "%s\n", err.c_str()); return 1; }
        std::printf("state loaded: %s (VBlank %llu, %llu instructions)\n", load_state_path.c_str(), (unsigned long long)dev.vblanks,
                    (unsigned long long)emu.steps);
        decomp_feed(emu);
    }
    auto print_peeks = [&] {
        for (auto& [addr, cnt] : peeks) {
            std::printf("peek 0x%08X:", addr);
            for (uint32_t k = 0; k < cnt; k++) std::printf(" %08X", emu.mem.read32(addr + 4 * k));
            std::printf("\n");
        }
    };
    if (call_func) {
        // Debug: call one function directly on thread 1's stack and stop when it returns.
        constexpr uint32_t CALL_DONE = 0x1FC0F100;
        for (int k = 0; k < 4; k++) emu.cpu.gpr[4 + k].lo = call_args[k];
        emu.cpu.set32s(31, CALL_DONE);
        emu.cpu.set32s(29, 0x01F00000);
        emu.cpu.pc = call_func;
        while (!emu.halted && emu.cpu.pc != CALL_DONE && emu.steps < max_steps) ee_step(emu);
        std::printf("call 0x%08X -> v0 0x%016llX v1 0x%016llX (%llu instructions)%s\n", call_func,
                    (unsigned long long)emu.cpu.gpr[2].lo, (unsigned long long)emu.cpu.gpr[3].lo,
                    (unsigned long long)emu.steps, emu.halted ? emu.halt_reason.c_str() : "");
        print_peeks();
        return 0;
    }

    std::unique_ptr<Window> window;
    if (use_window) {
        window.reset(new Window);
        window->set_options(wopt);
        if (!window->open("mgo1-run", widescreen ? 1280 : 960, 720)) { std::fprintf(stderr, "cannot open the window\n"); return 1; }
        if (gs.gpu_mode == 1)
            window->set_gpu([&gs](void* hwnd, int slot) { return gs.snapshot_gpu(hwnd, slot); },
                            [&gs](void* hwnd, int w, int h, int slot, const uint32_t* ov, int ow, int oh, int ox, int oy) {
                                return gs.show_gpu(hwnd, w, h, slot, ov, ow, oh, ox, oy);
                            });
        window->set_stats_source([&gs] { return Window::Stats{gs.game_frames, net_ping_ms()}; });
        if (const char* v = std::getenv("MGO_OVERLAY")) overlay = overlay || (*v && *v != '0');
        window->set_overlay(overlay);
        if (overlay_mode >= 0) window->set_overlay_mode(overlay_mode);
        if (!max_steps_given) max_steps = UINT64_MAX;   // run until the window is closed
        if (!wopt.public_mode) std::printf("window: arrows = D-pad, I/J/K/L = triangle/square/cross/circle, Enter = START, Backspace = SELECT,\n"
                    "        Q/E = L1/R1, 1/3 = L2/R2, Z/C = L3/R3, hold Tab = fast, F9 = FPS / ping overlay, F12 = screenshot (disc/shots/)\n");
    }
    uint64_t window_vblank = 0, window_shots = 0, type_vblank = 0;
    const char* stop_reason = "step limit reached";
    auto frame_source = [&gs](std::vector<uint32_t>& px, uint32_t& w, uint32_t& h) { gs.display_frame(px, w, h); };

    if (std::getenv("MGO_PROFILE")) profiler_start(!std::getenv("MGO_PROFILE_GS"));   // debugging: sample where the emulator spends its time
    std::map<uint32_t, uint64_t> hot;   // sampled pcs
    // Instructions the EE may run before the main loop looks again (a multiple of 16).
    // Device time still advances in exact 16-instruction ticks (Devices::sync); a batch
    // only spans ticks up to the next device event, so results don't depend on it.
    // MGO_BATCH=16 runs one tick per batch (as before).
    const uint64_t batch_len = [] { const char* v = std::getenv("MGO_BATCH"); uint64_t t = v ? std::strtoull(v, nullptr, 10) : 1024; return t >= 16 ? t & ~15ull : 16; }();
    dev.tick_steps = emu.steps & ~15ull;
    // MGO_SECONDS=1 (measuring): the speed of every 60 VBlanks, so a scene's worst second shows.
    const bool seconds = std::getenv("MGO_SECONDS") != nullptr;
    uint64_t sec_vb = dev.vblanks;
    auto sec_t = std::chrono::steady_clock::now();
    GsGpuStats sec_g{};
    while (!emu.halted && emu.steps < max_steps) {
        if (max_vblanks && dev.vblanks >= max_vblanks) { stop_reason = "VBlank limit reached"; break; }
        if (seconds && dev.vblanks >= sec_vb + 60) {
            auto now = std::chrono::steady_clock::now();
            std::fprintf(stderr, "[second] VBlank %llu: %.1f VBlanks/s", (unsigned long long)dev.vblanks,
                         (dev.vblanks - sec_vb) / std::chrono::duration<double>(now - sec_t).count());
            if (gs.gpu) {   // (read while the GS worker runs: approximate)
                GsGpuStats g = gs_gpu_stats(*gs.gpu);
                std::fprintf(stderr, ", GPU %.0f ms, waited %.0f ms, %llu flushes, %llu submits, %llu segments",
                             (g.gpu_ns - sec_g.gpu_ns) / 1e6, (g.fence_wait_ns - sec_g.fence_wait_ns) / 1e6,
                             (unsigned long long)(g.flushes - sec_g.flushes), (unsigned long long)(g.submits - sec_g.submits),
                             (unsigned long long)(g.segments - sec_g.segments));
                sec_g = g;
            }
            std::fputc(10, stderr);
            sec_vb = dev.vblanks; sec_t = now;
        }
        if (widescreen) {
            // 16:9 (PCSX2's widescreen patch for this disc, at MGO's address): the projection's
            // horizontal scale (MGS3_N 0x0026D1DC, 1.0, read by the camera setup at 0x00129080)
            // becomes 0.75, so the 3D view is 4/3 wider and shown stretched to 16:9. Kept as a
            // pnach patch=1 line is (every VBlank, so a savestate load can't undo it), and only
            // while the word holds 1.0.
            if (emu.mem.read32(0x0026D1DC) == 0x3F800000u) emu.mem.write32(0x0026D1DC, 0x3F400000u);
        }
        if (iop.left_online) {   // End Online Mode -> YES: the PS2 would go back to the disc's menu; the port ends
            stop_reason = "the game left online mode";
            std::printf("online mode ended (quit from the menu): closing\n");
            break;
        }
        if (save_state_at && dev.vblanks == save_state_at) {
            std::printf("state: %s%s\n", save_state_path.c_str(), save_state(emu, save_state_path) ? "" : " (failed)");
            save_state_at = 0;
        }
        if ((!iop.kb_script.empty() || !key_script.empty()) && dev.vblanks != type_vblank) {
            type_vblank = dev.vblanks;
            for (const KeyHold& k : key_script) {
                KbReport r;
                if (k.vblank == dev.vblanks) { r.b[2] = k.usage; iop.kb_push({r}); }
                else if (k.vblank + k.frames == dev.vblanks) iop.kb_push({r});
            }
            for (auto& [vb, text] : iop.kb_script)
                if (vb == dev.vblanks) {
                    std::vector<KbReport> typed;
                    usbkb_type(typed, text);
                    iop.kb_push(typed);
                    std::printf("[kbd] vblank %llu: typed %zu characters\n", (unsigned long long)vb, text.size());
                }
        }
        if (capture_at && dev.vblanks == capture_at && !gs.cap) {
            std::printf("capture: %s%s\n", capture_path.c_str(), gs.capture_start(capture_path, 8) ? " (8 VBlanks)" : " (failed)");
            capture_at = 0;
        }
        if (window && dev.vblanks != window_vblank) {
            window_vblank = dev.vblanks;
            if (!window->vblank(frame_source)) { stop_reason = "window closed"; break; }
            PadInput in = window->input();
            iop.live_buttons = in.buttons;
            std::memcpy(iop.live_press, in.press, sizeof iop.live_press);
            std::memcpy(iop.live_sticks, in.sticks, 4);
            {
                std::vector<KbReport> typed;
                window->take_keyboard(typed);
                iop.kb_push(typed);
            }
            window->set_rumble(iop.rumble_small != 0, iop.rumble_large);
            if (window->state_requested()) {
                static unsigned states = 0;
                char name[96];
                std::snprintf(name, sizeof name, "disc/states/state_%03u_%06llu.bin", ++states, (unsigned long long)dev.vblanks);
                std::error_code ec;
                std::filesystem::create_directories("disc/states", ec);
                std::printf("state: %s%s\n", name, save_state(emu, name) ? "" : " (failed)");
                std::fflush(stdout);
            }
            if (window->capture_requested() && !gs.cap) {
                static unsigned captures = 0;
                char name[96];
                std::snprintf(name, sizeof name, "disc/captures/gs_%03u_%06llu.bin", ++captures, (unsigned long long)dev.vblanks);
                std::error_code ec;
                std::filesystem::create_directories("disc/captures", ec);
                std::printf("capture: %s%s\n", name, gs.capture_start(name, 8) ? " (8 VBlanks)" : " (failed)");
                std::fflush(stdout);
            }
            if (window->report_requested()) {
                std::printf("\n=== F11 report at VBlank %llu, %llu instructions ===\npc 0x%08X  ra 0x%08X  thread %d\n%s",
                            (unsigned long long)dev.vblanks, (unsigned long long)emu.steps, emu.cpu.pc, emu.cpu.r32(31), kernel.current,
                            kernel.describe_threads().c_str());
                std::fflush(stdout);
            }
            if (window->screenshot_requested()) {
                char name[96];
                std::snprintf(name, sizeof name, "disc/shots/window_%03llu_%06llu.png", (unsigned long long)++window_shots, (unsigned long long)dev.vblanks);
                std::printf("screenshot: %s%s\n", name, gs.screenshot(name) ? "" : " (failed)");
            }
        }
        // Instructions until the next device step (or a VBlank from an idle skip):
        // nothing checked above can change in between.
        const uint64_t batch_vblanks = dev.vblanks;
        const bool per_step = !trace_calls.empty() || !watch_pcs.empty() || watch_mem;   // (debugging: look at every instruction)
        do {
            if ((emu.steps & 1023) == 0) hot[emu.cpu.pc]++;
            if (!trace_calls.empty()) {
                uint32_t pc = emu.cpu.pc;
                for (size_t k = active_calls.size(); k-- > 0;) {
                    ActiveCall& ac = active_calls[k];
                    if (pc == ac.ra && emu.cpu.r32(29) == ac.sp && kernel.current == ac.thread) {
                        std::printf("  <- 0x%08X returns v0=0x%08X (%g as float, f0=%g)\n", ac.func, emu.cpu.r32(2),
                                    [&] { float f; uint32_t u = emu.cpu.r32(2); std::memcpy(&f, &u, 4); return (double)f; }(), (double)emu.cpu.fpr[0]);
                        active_calls.erase(active_calls.begin() + (long)k);
                        break;
                    }
                }
                auto tc = trace_calls.find(pc);
                if (tc != trace_calls.end() && tc->second > 0 && !emu.cpu.branch_pending) {
                    tc->second--;
                    std::printf("-> 0x%08X(a0=%08X a1=%08X a2=%08X a3=%08X t0=%08X t1=%08X  f12=%g f13=%g) ra=%08X VBlank %llu\n", pc,
                                emu.cpu.r32(4), emu.cpu.r32(5), emu.cpu.r32(6), emu.cpu.r32(7), emu.cpu.r32(8), emu.cpu.r32(9),
                                (double)emu.cpu.fpr[12], (double)emu.cpu.fpr[13], emu.cpu.r32(31), (unsigned long long)dev.vblanks);
                    active_calls.push_back({pc, emu.cpu.r32(31), emu.cpu.r32(29), kernel.current});
                }
            }
            if (!watch_pcs.empty()) {
                auto w = watch_pcs.find(emu.cpu.pc);
                if (w != watch_pcs.end()) { w->second.hits++; w->second.callers[emu.cpu.r32(31)]++; }
            }
            uint64_t before = emu.steps;
            uint32_t step_pc = emu.cpu.pc, step_ra = emu.cpu.r32(31);
            if (per_step) ee_step(emu);
            else {
                // Up to the tick boundary where the next interrupt, VBlank edge or kernel
                // alarm would be raised (the EE sees it after that tick, as before).
                uint64_t target = (emu.steps & ~15ull) + batch_len;
                uint64_t ev = std::min(dev.cycles_to_next_event(), kernel.cycles_to_next_alarm());
                if (ev != UINT64_MAX) target = std::min(target, dev.tick_steps + 16 * std::max<uint64_t>(1, (ev + 15) / 16));
                target = std::max(target, (emu.steps & ~15ull) + 16);
                target = std::min(target, max_steps);
                ee_run(emu, target - emu.steps, batch_len > 16);
            }
            // 1 EE cycle per executed instruction; devices advance in 16-cycle ticks.
            const bool tick = (emu.steps & ~15ull) != (before & ~15ull);
            dev.sync();
            if (tick) gs.gs_publish();
            if (watch_mem) {
                uint32_t v = emu.mem.read32(watch_mem);
                if (v != watch_val) {
                    std::printf("[watch-mem] 0x%08X: 0x%08X -> 0x%08X at pc 0x%08X (ra 0x%08X, thread %d, step %llu)\n", watch_mem,
                                watch_val, v, step_pc, step_ra, kernel.current, (unsigned long long)emu.steps);
                    watch_val = v;
                }
            }
            if (window) window->poll();   // (a queued frame due now is shown, even mid-VBlank)
            if (tick) break;
        } while (!emu.halted && emu.steps < max_steps && dev.vblanks == batch_vblanks);
    }

    gs.gs_sync();   // the drawing thread finishes before the report reads its counters
    if (std::getenv("MGO_PROFILE")) {
        const char* out = std::getenv("MGO_PROFILE_OUT") ? std::getenv("MGO_PROFILE_OUT") : "profile.txt";
        profiler_stop(out);
        vu_jit_dump(gs.vu1.jit, out);   // (VU1 code map, to attribute samples in generated code)
        ee_jit_dump(out);               // (EE code map)
    }
    _mm_setcsr(_mm_getcsr() & ~0x6000u);   // (the report's numbers rounded to nearest: emulation is over)
    std::printf("\n=== stopped after %llu instructions ===\n", (unsigned long long)emu.steps);
    std::printf("reason: %s\n", emu.halted ? emu.halt_reason.c_str() : stop_reason);
    std::printf("pc 0x%08X  ra 0x%08X  sp 0x%08X  thread %d\n", emu.cpu.pc, emu.cpu.r32(31), emu.cpu.r32(29), kernel.current);
    std::printf("threads:\n%s", kernel.describe_threads().c_str());

    std::printf("syscalls (count):\n");
    for (auto& [num, cnt] : kernel.syscall_counts)
        std::printf("  %-22s %llu\n", syscall_name(num).c_str(), (unsigned long long)cnt);

    std::printf("time: %.3f s emulated (%llu EE cycles; %llu idle skips covering %llu cycles); %llu VBlanks, %llu timer events\n",
                dev.cycles / 294912000.0, (unsigned long long)dev.cycles, (unsigned long long)kernel.idle_skips,
                (unsigned long long)kernel.idle_cycles, (unsigned long long)dev.vblanks, (unsigned long long)dev.timer_irqs);
    std::printf("INTC mask 0x%08X; interrupts delivered by cause:", dev.intc_mask);
    for (auto& [cause, cnt] : kernel.intc_delivered) std::printf(" %d:%llu", cause, (unsigned long long)cnt);
    std::printf("\n");
    std::printf("DMA:");
    for (int ch = 0; ch < DMA_CHANNELS; ch++)
        if (dev.dma[ch].transfers)
            std::printf(" %s %llu transfers/%llu qw;", DMA_CHANNEL_NAME[ch], (unsigned long long)dev.dma[ch].transfers,
                        (unsigned long long)dev.dma[ch].qwords);
    std::printf(" DMAC interrupts:");
    for (auto& [ch, cnt] : kernel.dmac_delivered) std::printf(" %s:%llu", DMA_CHANNEL_NAME[ch], (unsigned long long)cnt);
    std::printf("\n");
    std::printf("kernel alarms: %llu fired, %zu pending\n", (unsigned long long)kernel.alarms_fired, kernel.alarms.size());
    std::printf("game frames: %llu (display flips) in %llu VBlanks\n", (unsigned long long)gs.game_frames, (unsigned long long)gs.frames_displayed);
    std::printf("GS: %llu FINISH, %llu SIGNAL, %llu vertex kicks, %llu image qwords; CSR 0x%llX IMR 0x%llX; GIF tags/qwords PATH1 %llu/%llu PATH2 %llu/%llu PATH3 %llu/%llu\n",
                (unsigned long long)gs.finish_events, (unsigned long long)gs.signal_events, (unsigned long long)gs.vertex_kicks,
                (unsigned long long)gs.image_qwords, (unsigned long long)gs.csr, (unsigned long long)gs.imr,
                (unsigned long long)gs.gif_tags[0], (unsigned long long)gs.gif_qwords[0], (unsigned long long)gs.gif_tags[1],
                (unsigned long long)gs.gif_qwords[1], (unsigned long long)gs.gif_tags[2], (unsigned long long)gs.gif_qwords[2]);
    std::printf("  PMODE %llX DISPFB1 %llX DISPLAY1 %llX DISPFB2 %llX DISPLAY2 %llX SMODE2 %llX FRAME_1 %llX\n",
                (unsigned long long)gs.priv[0], (unsigned long long)gs.priv[7], (unsigned long long)gs.priv[8],
                (unsigned long long)gs.priv[9], (unsigned long long)gs.priv[10], (unsigned long long)gs.priv[2],
                (unsigned long long)gs.reg[0x4C]);
    std::printf("  drawing: %llu sprites, %llu triangles, %llu pixels; %llu pixels uploaded, %llu local copies\n", (unsigned long long)gs.sprites_drawn, (unsigned long long)gs.triangles_drawn, (unsigned long long)gs.pixels_drawn, (unsigned long long)gs.trx_pixels, (unsigned long long)gs.local_copies);
    if (gs.threaded) std::printf("  GS workers: %d, %llu barriers, %llu whole-primitive commands; waited %llu times for queue space, %llu at syncs, %llu for vertex / context entries\n",
                                 gs.gs_workers(), (unsigned long long)gs.barriers, (unsigned long long)gs.excl_cmds,
                                 (unsigned long long)gs.full_waits, (unsigned long long)gs.sync_waits, (unsigned long long)gs.ring_waits);
    if (gs.gif_async) std::printf("  GIF thread: %llu entries queued; the emulation thread woke it %llu times, waited %llu times for room, %llu times for it to catch up\n",
                                  (unsigned long long)gs.gif_entries, (unsigned long long)gs.gif_wakes, (unsigned long long)gs.gif_full_waits, (unsigned long long)gs.gif_drains);
    if (gs.vu_async) std::printf("  VU1 thread: %llu actions queued; the emulation thread woke it %llu times, waited %llu times for room, %llu times for it to catch up; %llu SIGNAL / FINISH / LABEL in VU1 output%s\n",
                                 (unsigned long long)gs.vq.entries, (unsigned long long)gs.vq.wakes, (unsigned long long)gs.vq.full_waits,
                                 (unsigned long long)gs.vq.drains, (unsigned long long)gs.vu_path1_events, gs.vu_path1_events ? " (not timed exactly: MGO_VU1_THREAD=0)" : "");
    ee_block_report();
    if (iop.snd) { std::printf("  %s\n", snd_report(iop.snd).c_str()); snd_free(iop.snd); iop.snd = nullptr; }
    if (gs.fog_prims) std::printf("  fog (PRIM.FGE) on %llu primitives; FOGCOL %06llX\n",(unsigned long long)gs.fog_prims, (unsigned long long)(gs.reg[0x3D] & 0xFFFFFF));
    if (gs.rast_stats) gs.print_rast_stats();
    if (gs.gpu) {
        gs.gpu_drain();
        GsGpuStats st = gs_gpu_stats(*gs.gpu);
        std::printf("  Vulkan: %llu segments, %llu primitives, %llu tile passes, %llu submits, %llu frames presented, %.1f ms GPU time",
                    (unsigned long long)st.segments, (unsigned long long)st.prims, (unsigned long long)st.tiles, (unsigned long long)st.submits,
                    (unsigned long long)st.presents, st.gpu_ns / 1e6);
        std::printf(" (waited %.1f ms for it)", st.fence_wait_ns / 1e6);
        std::printf("; whole-primitive: %llu (%llu reading own output), %llu snapshot segments, splits %llu read-after-write %llu write-after-read",
                    (unsigned long long)st.excl_prims, (unsigned long long)st.excl_self, (unsigned long long)st.snap_segments,
                    (unsigned long long)st.split_raw, (unsigned long long)st.split_war);
        if (st.tex_cache)
            std::printf("; texture cache: %llu primitives from it, %llu sampled directly, %llu decodes (%.1f M texels)",
                        (unsigned long long)st.tc_hits, (unsigned long long)st.tc_direct, (unsigned long long)st.tc_decodes, st.tc_texels / 1e6);
        if (gs.gpu_mode == 2) std::printf("; compared %llu syncs, %llu differed (%llu words in all)",
                                         (unsigned long long)gs.gpu_syncs, (unsigned long long)gs.gpu_diff_syncs, (unsigned long long)gs.gpu_diff_words);
        std::printf("\n");
        gs_gpu_seg_report(*gs.gpu);
    }
    std::printf("  GS register writes:");
    for (size_t r = 0; r < gs.gs_writes.size(); r++) if (gs.gs_writes[r]) std::printf(" %02zX:%llu", r, (unsigned long long)gs.gs_writes[r]);
    std::printf("\nVIF1: %llu unpacked qwords, %llu MPG bytes, %llu DIRECT qwords, %llu MSCAL; commands:",
                (unsigned long long)gs.vif_unpack_qwords, (unsigned long long)gs.vif_mpg_bytes, (unsigned long long)gs.vif_direct_qwords,
                (unsigned long long)gs.vif_mscal);
    for (size_t c = 0; c < gs.vif_cmds.size(); c++) if (gs.vif_cmds[c]) std::printf(" %02zX:%llu", c, (unsigned long long)gs.vif_cmds[c]);
    std::printf("\nVU0 micro: %llu programs (%llu instructions); VIF0: %llu MPG bytes, %llu unpacked qwords, %llu unknown commands",
                (unsigned long long)gs.vu0_programs, (unsigned long long)gs.vu0_micro.instructions, (unsigned long long)gs.vif0_mpg_bytes,
                (unsigned long long)gs.vif0_unpack_qwords, (unsigned long long)gs.vif0_errors);
    if (gs.vu0_micro.jit) {
        VuJitStats js = vu_jit_stats(gs.vu0_micro.jit);
        std::printf("\n  recompiler: %llu blocks compiled (%llu flushes, %llu reused), %llu block runs, %.1f%% of instructions compiled",
                    (unsigned long long)js.blocks, (unsigned long long)js.flushes, (unsigned long long)js.reuses, (unsigned long long)js.runs,
                    gs.vu0_micro.instructions ? 100.0 * (double)gs.vu0_micro.jit_pairs / (double)gs.vu0_micro.instructions : 0.0);
    }
    std::printf("\nVU1:%llu microprograms, %llu instructions, %llu XGKICKs, %llu errors", (unsigned long long)gs.vu1.programs,
                (unsigned long long)gs.vu1.instructions, (unsigned long long)gs.vu1.kicks, (unsigned long long)gs.vu1.errors);
    if (gs.vu1.jit) {
        VuJitStats js = vu_jit_stats(gs.vu1.jit);
        std::printf("\n  recompiler: %llu blocks compiled (%llu flushes, %llu reused), %llu block runs, %.1f%% of instructions compiled, %llu dead MAC results",
                    (unsigned long long)js.blocks, (unsigned long long)js.flushes, (unsigned long long)js.reuses, (unsigned long long)js.runs,
                    gs.vu1.instructions ? 100.0 * (double)gs.vu1.jit_pairs / (double)gs.vu1.instructions : 0.0,
                    (unsigned long long)js.dead_flags);
    }
    std::printf("\n  microprogram starts (byte address:count):");
    int shown = 0;
    for (auto& [a, n] : gs.mscal_addrs) if (shown++ < 16) std::printf(" %X:%llu", a, (unsigned long long)n);
    std::printf("\n");
    std::printf("IOP: %llu SIF0 interrupts delivered, %zu packets still queued, %zu RPC servers bound\n",
                (unsigned long long)kernel.irqs_delivered, iop.to_ee.size(), iop.servers.size());
    std::printf("file I/O: %zu files open, %llu bytes read from the disc\n", iop.files.size(), (unsigned long long)iop.bytes_read);
    std::printf("memory card 1: %llu pages read, %llu written, %llu blocks erased%s; dbc ops (type.op count):",
                (unsigned long long)iop.mc[0].pages_read, (unsigned long long)iop.mc[0].pages_written,
                (unsigned long long)iop.mc[0].blocks_erased, iop.mc[0].flush() ? "" : " (SAVE FAILED)");
    for (auto& [k, n] : iop.dbc_ops) std::printf(" %u.%u:%llu", k >> 8, k & 0xFF, (unsigned long long)n);
    std::printf("; pad actuator commands %llu", (unsigned long long)iop.act_commands);
    std::printf("\n");
    std::printf("jsifman streaming: %llu reads, %llu chunks, %llu bytes; ops (cmd.sub count):",
                (unsigned long long)iop.js_reads, (unsigned long long)iop.js_chunks, (unsigned long long)iop.js_bytes);
    for (auto& [k, n] : iop.js_ops) std::printf(" %u.%u:%llu", k >> 8, k & 0xFF, (unsigned long long)n);
    std::printf("\nsound driver commands (cmd count):");
    for (auto& [op, n] : iop.snd_cmds) std::printf(" %02X:%llu", op, (unsigned long long)n);
    std::printf("\n");
    for (auto& m : iop.modules_loaded) std::printf("  module loaded: %s\n", m.c_str());
    for (auto& [sid, s] : iop.servers)
        std::printf("  server 0x%08X: %llu calls\n", sid, (unsigned long long)s.calls);
    net_report();
    std::printf("HLE hooks (calls):");
    for (auto& [a, h] : hle.hooks) if (h.calls) std::printf(" %s:%llu", h.name.c_str(), (unsigned long long)h.calls);
    std::printf("\nRPC calls (server:function count):\n");
    for (auto& [key, cnt] : iop.rpc_log) std::printf("  %-14s %llu\n", key.c_str(), (unsigned long long)cnt);

    std::vector<std::pair<uint64_t, uint32_t>> top;
    for (auto& [pc, cnt] : hot) top.push_back({cnt, pc});
    std::sort(top.rbegin(), top.rend());
    std::printf("hottest pcs (sampled every 1024 instructions):\n");
    for (size_t i = 0; i < top.size() && i < 8; i++) std::printf("  0x%08X  %llu\n", top[i].second, (unsigned long long)top[i].first);

    std::vector<std::pair<uint64_t, uint32_t>> hw;
    for (auto& [a, cnt] : emu.mem.hw_read_count) hw.push_back({cnt, a});
    std::sort(hw.rbegin(), hw.rend());
    std::printf("hardware registers: %llu reads, %llu writes; most read:\n",
                (unsigned long long)emu.mem.hw_reads, (unsigned long long)emu.mem.hw_writes);
    for (size_t i = 0; i < hw.size() && i < 8; i++) std::printf("  0x%08X  %llu\n", hw[i].second, (unsigned long long)hw[i].first);
    print_peeks();
    if (!shot_path.empty()) std::printf("%s %s\n", gs.screenshot(shot_path) ? "displayed frame written to" : "cannot write", shot_path.c_str());
    if (!vram_path.empty()) std::printf("%s %s\n", gs.vram_png(vram_path) ? "VRAM written to" : "cannot write", vram_path.c_str());
    if (!dump_path.empty()) {
        if (FILE* df = std::fopen(dump_path.c_str(), "wb")) {
            std::fwrite(emu.mem.ram.data(), 1, RAM_SIZE, df);
            std::fclose(df);
            std::printf("EE RAM written to %s\n", dump_path.c_str());
        }
    }
    for (auto& [pc, w] : watch_pcs) {
        std::printf("watch 0x%08X: %llu hits; by ra:", pc, (unsigned long long)w.hits);
        for (auto& [ra, n] : w.callers) std::printf(" %08X:%llu", ra, (unsigned long long)n);
        std::printf("\n");
    }
    if (emu.halted && wopt.public_mode) {
        std::string r = crash_report("the emulator stopped: " + emu.halt_reason);
        if (!r.empty()) std::fprintf(stderr, "crash report: %s\n", r.c_str());
    }
    std::fflush(stdout);
    return emu.halted ? 2 : 0;
}
