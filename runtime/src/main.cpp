// mgo1-run: boot the MGO executable (optionally with a stage overlay) in the
// EE interpreter + HLE kernel and report how far it gets.
//
// Usage: mgo1-run <flat image at 0x00100000> [options]
//   image: disc/MGS3_N.unpacked.bin, or disc/stage_ntmenu2.bin (ELF + overlay)
//   --entry HEX      entry point (default 0x00100024)
//   --max-steps N    stop after N instructions (default 50,000,000)
//   --trace          print every executed pc
//   --trace-hw       print hardware register accesses
//   --quiet          don't print syscalls as they happen
//   --iso PATH       the disc image; serves cdrom0: to the game's file I/O
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#include "devices.h"
#include "emu.h"
#include "iop.h"
#include "kernel.h"

int main(int argc, char** argv) {
    if (argc < 2) {
        std::fprintf(stderr, "usage: %s <image at 0x00100000> [--entry HEX] [--max-steps N] [--trace] [--trace-hw] [--quiet]\n", argv[0]);
        return 1;
    }
    const char* image = argv[1];
    uint32_t base = 0x00100000, entry = 0x00100024;
    uint64_t max_steps = 50'000'000;
    std::string iso_path;
    Emu emu;
    for (int i = 2; i < argc; i++) {
        std::string a = argv[i];
        if (a == "--entry" && i + 1 < argc) entry = (uint32_t)std::strtoul(argv[++i], nullptr, 16);
        else if (a == "--max-steps" && i + 1 < argc) max_steps = std::strtoull(argv[++i], nullptr, 10);
        else if (a == "--trace") emu.trace = true;
        else if (a == "--trace-hw") emu.mem.trace_hw = true;
        else if (a == "--quiet") emu.trace_syscalls = false;
        else if (a == "--iso" && i + 1 < argc) iso_path = argv[++i];
        else { std::fprintf(stderr, "unknown option %s\n", a.c_str()); return 1; }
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
    if (!iso_path.empty()) {
        if (!iop.iso.open(iso_path)) { std::fprintf(stderr, "cannot open ISO %s\n", iso_path.c_str()); return 1; }
        std::printf("disc image: %s\n", iso_path.c_str());
    }
    Devices dev(emu);
    emu.dev = &dev;
    emu.mem.devices = &dev;
    kernel.boot_main_thread(entry);

    std::map<uint32_t, uint64_t> hot;   // sampled pcs
    while (!emu.halted && emu.steps < max_steps) {
        if ((emu.steps & 1023) == 0) hot[emu.cpu.pc]++;
        uint64_t before = emu.steps;
        ee_step(emu);
        // 1 EE cycle per executed instruction; advance devices in small batches.
        if (emu.steps != before && (emu.steps & 15) == 0) dev.advance(16);
    }

    std::printf("\n=== stopped after %llu instructions ===\n", (unsigned long long)emu.steps);
    std::printf("reason: %s\n", emu.halted ? emu.halt_reason.c_str() : "step limit reached");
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
    std::printf("IOP: %llu SIF0 interrupts delivered, %zu packets still queued, %zu RPC servers bound\n",
                (unsigned long long)kernel.irqs_delivered, iop.to_ee.size(), iop.servers.size());
    std::printf("file I/O: %zu files open, %llu bytes read from the disc\n", iop.files.size(), (unsigned long long)iop.bytes_read);
    for (auto& m : iop.modules_loaded) std::printf("  module loaded: %s\n", m.c_str());
    for (auto& [sid, s] : iop.servers)
        std::printf("  server 0x%08X: %llu calls\n", sid, (unsigned long long)s.calls);
    std::printf("RPC calls (server:function count):\n");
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
    return emu.halted ? 2 : 0;
}
