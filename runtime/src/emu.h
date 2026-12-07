// Top-level emulator state shared by the interpreter and the HLE kernel.
#pragma once
#include <cstdint>
#include <cstdlib>
#include <ctime>
#include <string>

#include "cpu.h"
#include "memory.h"
#include "vu0.h"

struct Kernel;
struct Iop;
struct Devices;
struct Gs;
struct Hle;

// Returning to this address from a thread's entry function exits the thread.
constexpr uint32_t THREAD_EXIT_MAGIC = 0x1FC0F000u;
// A user-installed syscall handler (SetSyscall) returns here; the kernel then
// restores the caller's registers except v0 and resumes after the syscall.
constexpr uint32_t SYSCALL_RETURN_MAGIC = 0x1FC0F010u;
// An interrupt/DMA handler returns here; the kernel restores the interrupted context.
constexpr uint32_t IRQ_RETURN_MAGIC = 0x1FC0F020u;
// A call from C++ into game code (ee_call) returns here: CALL_RETURN_MAGIC + 4 * depth for
// nested calls (16 levels). ee_step stops there without running anything.
constexpr uint32_t CALL_RETURN_MAGIC = 0x1FC0F040u;
constexpr uint32_t IRQ_STACK_TOP = 0x000FE000u;
// Stack used while running user-installed syscall handlers (unused kernel RAM).
constexpr uint32_t KERNEL_STACK_TOP = 0x000FFF00u;
// Fake kernel syscall table (kseg0 address; physical 0x2000), one u32 per
// syscall number. The PS2SDK's _InitSys locates the real table by searching
// kernel RAM 0x80000000-0x80080000 for handlers it installed with SetSyscall.
constexpr uint32_t KERNEL_SYSCALL_TABLE = 0x80002000u;
// Per-syscall trampolines ("v1 = n; syscall; jr ra"), 16 bytes each, that the
// table's default entries point to, so calling a "kernel function" read from the
// table lands in the HLE syscall.
constexpr uint32_t KERNEL_TRAMPOLINES = 0x80004000u;
constexpr int KERNEL_SYSCALL_COUNT = 256;

// Wall-clock time for the PS2 clock (RTC, memory card dates). MGO_CLOCK=<unix seconds>
// pins it: the game reads the clock at boot (it seeds a shuffle), so cold boots are only
// reproducible with a fixed clock.
inline std::time_t host_time() {
    static const char* v = std::getenv("MGO_CLOCK");
    return v ? (std::time_t)std::strtoll(v, nullptr, 10) : std::time(nullptr);
}

struct Emu {
    Cpu cpu;
    Memory mem;
    Vu0 vu0;     // shared by all threads (the EE kernel does not switch VU0 state)
    Kernel* kernel = nullptr;
    Iop* iop = nullptr;
    Devices* dev = nullptr;   // timers, INTC, VBlank, DMA
    Gs* gs = nullptr;         // VIF1 / GIF / GS front end
    Hle* hle = nullptr;       // high-level function replacements

    uint64_t steps = 0;
    bool halted = false;
    std::string halt_reason;
    bool trace = false;          // print every instruction's pc
    bool trace_syscalls = true;
    bool trace_net = true;        // [net] lines (kept on under --quiet; --no-net-log turns them off)

    void halt(const std::string& why) {
        if (!halted) { halted = true; halt_reason = why; }
    }
};

// interp.cpp: execute one instruction at cpu.pc (handles delay slots).
void ee_step(Emu& emu);
// Up to `budget` instructions, with ee_step's per-instruction checks skipped while
// they can't change (same results as calling ee_step that many times).
void ee_run(Emu& emu, uint64_t budget, bool to_tick = false);   // to_tick: see interp.cpp
// Call game code from C++ (decompiled functions, src/decomp/): runs the function at target
// with the arguments already in the registers, as the main loop runs the EE (devices and
// interrupts go on), until it returns. false: it didn't return before e.steps reached
// `limit` (the caller's state is then wherever the run stopped) or the emulator halted.
bool ee_call(Emu& emu, uint32_t target, uint64_t limit = UINT64_MAX, bool devices = true);
void ee_block_report();   // block cache / recompiler counters (report)
// Lift the write protection of EE code pages (and count them all as changed): before
// anything outside this process's user-mode code writes RAM (a savestate read with
// fread goes through the kernel, which fails instead of faulting).
void ee_code_release();
void ee_jit_dump(const std::string& prefix);   // PREFIX.eemap: compiled EE code by block (profiling)
