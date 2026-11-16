# mgo1-run: EE runtime (interpreter + HLE kernel)

The first piece of the PC port: a harness that boots the PS2 MGO executable on the PC, logs what it asks of the PS2 kernel and hardware, and stops with a report at the first thing that isn't implemented yet.

The interpreter is the **reference** for the planned static recompiler (EE code → C running on this same runtime), and the fallback for code the recompiler can't handle yet.

## Build and run

```bash
runtime\build.cmd                                              # uses toolchain\ (llvm-mingw clang 23, CMake 4.5, Ninja 1.13)
runtime\build\mgo1-run.exe disc\MGS3_N.unpacked.bin            # executable only
runtime\build\mgo1-run.exe disc\stage_ntmenu2.bin              # executable + online-menu overlay (tools\build_stage_image.py)
```

Options: `--max-steps N` (default 50M), `--entry HEX` (default `0x00100024`), `--trace` (every pc), `--trace-hw` (hardware register accesses), `--quiet` (no live syscall log).

The run ends with a report: halt reason, registers, every thread's state, syscall counts, the hottest pcs (spots polling loops) and the most-read hardware registers.

## Layout

| File | What |
|---|---|
| `src/cpu.h` | EE state: 128-bit GPRs, HI/LO + HI1/LO1, SA, FPU + ACC, COP0. `USER_STATUS` = Status for user threads (IE set; the SDK checks it) |
| `src/memory.*` | 32 MB RAM (mirrored, with kseg0/kseg1 and the `0x20000000`/`0x30000000` uncached mirrors), 16 KB scratchpad at `0x70000000`, hardware registers as logged stubs (value store) |
| `src/interp.cpp` | interpreter: full MIPS integer set incl. 64-bit and unaligned loads/stores, branch delay slots and branch-likely, R5900 MULT-writes-rd, pipeline-1 multiply/divide, MTSAB/MTSAH, LQ/SQ, a working MMI subset, single-precision FPU incl. ACC ops, COP0 (MFC0/MTC0, EI/DI, ERET). Unimplemented → halt with pc + word |
| `src/vu0.*` | VU0 macro mode (COP2): VF/VI/control registers, ACC, Q/I/R, 4 KB data memory; arithmetic incl. broadcast/Q/I/ACC forms, integer ops, FTOI/ITOF, DIV/SQRT/RSQRT, MOVE/MR32/MTIR/MFIR, VU-memory loads/stores, CLIP, OPMULA/OPMSUB, R-register ops, QMFC2/QMTC2/CFC2/CTC2/LQC2/SQC2/BC2. Microprograms (VCALLMS) halt; flags not computed |
| `src/kernel.*` | HLE kernel (PS2SDK syscall numbering): threads with a priority scheduler (no time slicing), semaphores, SetupThread/SetupHeap, ReferThreadStatus, OSD config, interrupt/alarm/SIF stubs, and **user-installed syscalls** (SetSyscall) run like the real kernel (own stack, caller registers restored except v0) |
| `src/main.cpp` | loader (flat image at `0x00100000`) and report |

### How the SDK's kernel patching is supported

`_InitSys` locates the kernel's syscall table by installing two handlers and searching kernel RAM `0x80000000`–`0x80080000` for them, then copies code into kernel memory and installs more handlers. The HLE kernel keeps a **fake syscall table at `0x80002000`**. Every default entry points to a 16-byte **trampoline** at `0x80004000 + n*16` (`v1 = n; syscall; jr ra`), so code that reads an original kernel entry and calls it lands in the HLE syscall.

## Status (first milestone)

Boots `_start` → crt0 (`.bss` clear, SetupThread, SetupHeap) → `_InitSys` (kernel table located, 0x740 bytes of kernel patch installed, 18 SetSyscall installs, OSD config) → `main` → `GameThread` (priority 18) via the SDK's StartThread wrapper.

About 227,700 instructions in. The first run stopped in `GameThread`'s third SDK init call (`0x00185DD8`) at `CFC2` (VU0 macro mode).

**With VU0 macro mode added,** `GameThread` gets through that init and into SIF setup:
- `SifSetDChain`
- `AddDmacHandler(5 = SIF0)` and `_EnableDmac(5)`

It then **polls `SifGetReg(0x80000000)`** (the PS2SDK's "IOP command buffer address" system register) forever, waiting for an IOP that doesn't exist yet. The hot loop is at `0x001F84C0` / `0x001F5AB4`. Next: an IOP/SIF HLE layer.

## Known limitations
- No interrupts, alarms or VBlank: a thread waiting for one blocks forever (reported as "all threads are blocked").
- No IOP/SIF: SIF syscalls are stubbed, so anything that waits for the IOP will stall (expected next: `Dnas_RebootIop`'s IOP reset, `Net_LoadModules_Cdrom`).
- VU0 macro mode only: no VU0 microprograms and no VU1; MAC/status flags aren't computed. No GS, DMA or SPU2 (halt or stub).
- FPU uses IEEE floats; the PS2 FPU has no NaN/Inf and different rounding (to fix where it matters).
- A syscall in a branch delay slot that switches threads would lose the branch target (not seen in practice).
- Instruction coverage grows as code demands it: an unimplemented opcode halts with its encoding.
