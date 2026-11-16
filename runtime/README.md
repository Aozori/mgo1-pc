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
| `src/iop.*` | **HLE IOP (SIF):** 2 MB IOP RAM, SIF registers (status reg 4 is write-1-to-clear, ready bits return after a reset), EE→IOP DMA (`SifSetDma`) with command parsing (INIT, RESET, RPC BIND/CALL/RDATA), IOP→EE reply packets delivered as SIF0 DMA interrupts. RPC servers are logging stubs (zeroed results) plus per-server HLE: LOADFILE (`0x80000006`) answers version `"3000"` and accepts module loads |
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

It then polled `SifGetReg(0x80000000)` forever, waiting for an IOP.

**With the IOP HLE added,** the boot runs through:
1. **SIF handshake:** command init (IOP buffer `0x1000`, EE receive structure `0x002BE458`), RPC init (the IOP sets sreg 0)
2. **CD/DVD library init:** bind `0x80000592` (call fn 0) and `0x80000593` (fn 34)
3. **`Dnas_RebootIop`:** `SifStopDma`, then IOP reset with `rom0:UDNL cdrom0:\MODULES\DNAS300.IMG;1`, sync, full SIF re-init, CD/DVD re-bind
4. **Module loader:** bind LOADFILE `0x80000006`, version `"3000"`, load **`cdrom0:\MODULES\DEV9.IRX;1`**
5. **File I/O init:** bind `0x80000001` (fn 255 with two EE buffer addresses)

About 242,000 instructions. It then **sleeps on an SDK alarm**. The delay function at `0x001F6760` sets an alarm (`0x002003E8`, callback `0x001F6958`) driven by **hardware timer 2** (interrupt cause 11, handler `0x001FF608`). Timers aren't emulated yet, so it reports "all threads are blocked". Next: interrupts and timing.

How the IOP replies get in: the kernel delivers each queued IOP packet between instructions, as long as no handler or user syscall is running. It writes the packet into the EE receive buffer and calls the registered SIF0 DMA handler on its own stack, with the interrupted context restored afterwards. A thread blocked waiting for that reply doesn't count as a deadlock while a packet is pending.

## Known limitations
- Only the SIF0 DMA interrupt is delivered (IOP replies). No timers, alarms, VBlank or other INTC causes yet: a thread waiting for one blocks forever (reported as "all threads are blocked").
- IOP RPC servers are stubs except LOADFILE: results are zeroed, which is "success" for many calls but not real data (CD/DVD, file I/O, pad, sound, network all to do).
- VU0 macro mode only: no VU0 microprograms and no VU1; MAC/status flags aren't computed. No GS, DMA or SPU2 (halt or stub).
- FPU uses IEEE floats; the PS2 FPU has no NaN/Inf and different rounding (to fix where it matters).
- A syscall in a branch delay slot that switches threads would lose the branch target (not seen in practice).
- Instruction coverage grows as code demands it: an unimplemented opcode halts with its encoding.
