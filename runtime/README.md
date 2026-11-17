# mgo1-run: EE runtime (interpreter + HLE kernel)

The first piece of the PC port: a harness that boots the PS2 MGO executable on the PC, logs what it asks of the PS2 kernel and hardware, and stops with a report at the first thing that isn't implemented yet.

The interpreter is the **reference** for the planned static recompiler (EE code → C running on this same runtime), and the fallback for code the recompiler can't handle yet.

## Build and run

```bash
runtime\build.cmd                                              # uses toolchain\ (llvm-mingw clang 23, CMake 4.5, Ninja 1.13)
runtime\build\mgo1-run.exe disc\MGS3_N.unpacked.bin --iso "<Disc 2 .iso>"   # executable + disc for cdrom0: file I/O
runtime\build\mgo1-run.exe disc\stage_ntmenu2.bin              # executable + online-menu overlay (tools\build_stage_image.py)
```

Options: `--iso PATH` (the disc image, used for `cdrom0:` files), `--max-steps N` (default 50M), `--entry HEX` (default `0x00100024`), `--trace` (every pc), `--trace-hw` (hardware register accesses), `--quiet` (no live syscall log).

Debugging options:
- `--watch-pc HEX` (repeatable): count how often execution reaches HEX, grouped by return address.
- `--watch-mem HEX`: print every change of that word, with pc, thread and step.
- `--peek HEX[:N]`: print N words at the end.
- `--dump-ram PATH`: write the 32 MB of EE RAM at the end.
- `--call HEX A0 A1 A2 A3`: run one function on its own and print v0/v1, for checking a routine in isolation.

The interpreter runs about 18M instructions/s. At 1 instruction per EE cycle that is roughly 1/16 of real time while the game is busy; idle time is skipped.

The run ends with a report: halt reason, registers, every thread's state, syscall counts, the hottest pcs (spots polling loops) and the most-read hardware registers.

## Layout

| File | What |
|---|---|
| `src/cpu.h` | EE state: 128-bit GPRs, HI/LO + HI1/LO1, SA, FPU + ACC, COP0. `USER_STATUS` = Status for user threads (IE set; the SDK checks it) |
| `src/memory.*` | 32 MB RAM (mirrored, with kseg0/kseg1 and the `0x20000000`/`0x30000000` uncached mirrors), 16 KB scratchpad at `0x70000000`, hardware registers as logged stubs (value store) |
| `src/interp.cpp` | interpreter: full MIPS integer set incl. 64-bit and unaligned loads/stores, branch delay slots and branch-likely, R5900 MULT-writes-rd, pipeline-1 multiply/divide, MTSAB/MTSAH, LQ/SQ, a working MMI subset, single-precision FPU incl. ACC ops, COP0 (MFC0/MTC0, EI/DI, ERET). Unimplemented → halt with pc + word |
| `src/vu0.*` | VU0 macro mode (COP2): VF/VI/control registers, ACC, Q/I/R, 4 KB data memory; arithmetic incl. broadcast/Q/I/ACC forms, integer ops, FTOI/ITOF, DIV/SQRT/RSQRT, MOVE/MR32/MTIR/MFIR, VU-memory loads/stores, CLIP, OPMULA/OPMSUB, R-register ops, QMFC2/QMTC2/CFC2/CTC2/LQC2/SQC2/BC2. Microprograms (VCALLMS) halt; flags not computed |
| `src/iop.*` | **HLE IOP (SIF):** 2 MB IOP RAM, SIF registers (status reg 4 is write-1-to-clear, ready bits return after a reset), EE→IOP DMA (`SifSetDma`) with command parsing (INIT, RESET, RPC BIND/CALL/RDATA), IOP→EE reply packets delivered as SIF0 DMA interrupts. RPC servers are logging stubs (zeroed results) plus per-server HLE: LOADFILE (`0x80000006`) answers version `"3000"` and accepts module loads; **FILEIO (`0x80000001`)** answers version `"3000"` and serves open/close/read/lseek on `cdrom0:` from the ISO. File I/O replies arrive asynchronously, as in the SDK: the RPC is accepted, then a completion record is written into the EE buffer and command `0x80000011` is sent |
| `src/jsifman.cpp` | **HLE of Konami's `jsifman` IOP module** (inside the encrypted `MODNCD.IPK`), which talks to its EE library with user SIF commands instead of RPC. **Handshake:** the EE announces its handlers in SIF software register 8 and the IOP answers with its own. **Disc streaming (cmd 2):** a status block in EE memory with 3 read slots, plus sub-operations init / open (path → disc LSN) / read in chunks (cmd 1 back per chunk, the EE's callback, then "continue") / cancel / read clock (`sceCdCLOCK` from the PC clock, Japan time). **Sound driver (cmd 1 setup + per-VBlank tick):** consumes the EE's 256-entry command ring and keeps the driver's state word consistent so bank-load waits finish. No audio |
| `src/iso.*` | read-only ISO 9660 reader for the user's disc (`--iso`), case-insensitive paths, `;1` ignored, raw sector reads by LSN |
| `src/devices.*` | **DMA controller:** 10 channels (CHCR/MADR/QWC/TADR/ASR/SADR), D_CTRL/D_STAT (status write-1-clear, mask write-1-toggle)/D_PCR/enable registers. A transfer runs completely when CHCR is written with STR: normal mode and source chain mode (refe/cnt/next/ref/refs/call/ret/end, TTE, IRQ+TIE stop, call/ret stack). Scratchpad channels (8/9) really copy; GIF/VIF/IPU data is counted but not processed yet. Completion clears STR, sets D_STAT, and raises the channel's DMAC interrupt if enabled. **Timing:** EE timers T0–T3 (COUNT/MODE/COMP/HOLD, write-1-to-clear flags, compare/overflow events, zero-return), INTC_STAT/INTC_MASK, and a VBlank generator (NTSC 59.94 Hz, causes 2/3). Clocked at 1 EE cycle per instruction (bus = cycles/2) and can report the cycles until the next enabled interrupt (for idle skipping) |
| `src/kernel.*` | HLE kernel (PS2SDK syscall numbering): threads with a priority scheduler (no time slicing), semaphores, SetupThread/SetupHeap, ReferThreadStatus, OSD config, interrupt delivery (INTC, DMAC, SIF0 packets), **kernel alarms** (SetAlarm/ReleaseAlarm and the SDK-patched `0xFC`–`0xFF`, in HSYNC units), SIF syscalls routed to the IOP, and **user-installed syscalls** (SetSyscall) run like the real kernel (own stack, caller registers restored except v0) |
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

About 242,000 instructions in, it slept on an SDK alarm driven by hardware timer 2, which wasn't emulated yet.

**With timers, INTC and VBlank added,** the SDK's alarms work: timer 2's compare interrupt runs `Timer2_Handler` and `DelayThread_sdk` wakes up. When every thread waits, the kernel **skips idle time** straight to the next enabled timer/VBlank interrupt.

It then looped in `Ipk_Load_maybe`, because the file I/O server stub failed its `"3000"` version check.

**With the file I/O server added** (and `--iso`), the boot loads **`MODNCD.IPK`**: open → fd 3, lseek → 650,160 bytes, read → EE `0x00F00000`, close. It then loads **`PLD.IRX`** and reaches graphics init. This takes about 0.4 s of emulated time.

It then stopped in graphics init, where the SDK's GIF DMA wait timed out (`D2_CHCR=00000105`).

**With the DMA controller added,** the boot runs to about 2.6 million instructions:
1. **Graphics init's VRAM clear:** 16 GIF transfers, 262,240 qwords (all 4 MB of GS memory); `sceGsSyncPath` (`0x00182090`) passes.
2. **Controller library:** binds `0x80001300`; prints `libdbc: Module version mismatch [libdbc.a = 3.20, dbcman.irx = 0.00]` because the stub's version reply is zero.
3. **File I/O fn 23 (devctl)** on `cdrom0:` gets EIO (not implemented).
4. **Network stack:** `*** libeenet version 1.1.33 ***`, five more threads (4–8), servers `0x80000F80` and `0x0A31108E`, then `eenetctl: Waiting I/F Event`.

It then appeared to idle forever in `eenetctl: Waiting I/F Event`. The real cause was simpler: `Net_WaitLinkEvent` has a 5-second timeout, but its delay (`DelayHsync`) uses **SetAlarm**. The SDK replaces SetAlarm/ReleaseAlarm (syscalls `0xFC`–`0xFF`) with kernel-mode patch code that hooks the real kernel's timer interrupt, so the alarm never fired.

**With kernel alarms implemented natively** (HSYNC units, run as interrupt-context handlers, part of idle skipping), the network wait times out as on a console with no cable. The boot continues:
1. **`jsifman`:** handshake via SIF software register 8, then the game opens its archives through the streaming module: `NET\STAGE_N.DAT`, `CODEC_2`, `BGM_2`, `MOVIE_2`, `VOX_2`, `DEMO_2`, `NET\SLOT_N.DAT`.
2. **Archive TOC and first stage:** the TOC of `STAGE_N.DAT` is read and decrypted, then the first stage loads (64 streamed reads, 6.9 MB, including a code overlay at `0x002DA680`).
3. **Sound driver init:** bank load requests (`0x4C`) complete.
4. **Clock:** the clock is read (`sceCdCLOCK`). With an all-zero clock the game's "now" was negative, and an anti-cheat routine that moves four buffers to a time-based offset (`rand % 256` style, but signed) overwrote the top-heap allocator, so the PC clock is now supplied.
5. **Controller library:** `libdbc` gets `dbcman` version 3.20 and binds the pad servers (`0x8000131C/1E/1F`).
6. **Main loop:** the game runs its main loop, sending display lists over VIF1 (124,000 transfers in a 6-billion-instruction run) and ticking the sound driver every frame.

It now runs **without halting**, but each frame waits on the "frame drawn" event until a timeout. The game ends each frame's drawing with a GS **FINISH**, and its GS interrupt handler (`0x00126C70`) waits for CSR bit 1. There is no GS yet, so the event never comes and only about one frame per 25 VBlanks is produced. Next: GS/GIF/VIF1/VU1 (see docs/NOTES.md roadmap).

How the IOP replies get in: the kernel delivers each queued IOP packet between instructions, as long as no handler or user syscall is running. It writes the packet into the EE receive buffer and calls the registered SIF0 DMA handler on its own stack, with the interrupted context restored afterwards. A thread blocked waiting for that reply doesn't count as a deadlock while a packet is pending.

## Known limitations
- Interrupts delivered: SIF0 DMA (IOP replies), DMAC channel completions, INTC causes with a registered handler (timers, VBlank) and kernel alarms. Only the first handler per cause is called. GS, VIF, IPU, SPU2 interrupts aren't generated.
- Timing is approximate (1 cycle per instruction). A thread waiting on something no interrupt will ever cause just idle-skips through timer events until the step limit (no "stuck forever" detection yet).
- IOP RPC servers are stubs except LOADFILE and FILEIO (open/close/read/lseek only; `cdrom0:` only). Results are zeroed elsewhere, which is "success" for many calls but not real data (CD/DVD `sceCdRead`, pad, sound, network all to do).
- DMA completes instantly (no timing) and GIF/VIF/IPU data isn't processed: nothing is drawn yet, and VU1 microprograms sent over VIF1 aren't run. Destination-chain mode (SPR_FROM with tags) isn't implemented.
- The IOP never calls RPC servers the EE registers (IOP → EE RPC): no network interface ever appears (the game behaves as with no cable). Pad servers answer with zeros (no controller input yet).
- No GS: GS interrupts (FINISH, SIGNAL, VSync via CSR) are never raised, so per-frame "drawing finished" waits time out.
- `jsifman` covers what the boot uses so far: stream sub-ops 3 and 0xB are acknowledged without effect, and only `cdrom` paths open. The sound driver ignores everything except bank loads.
- VU0 macro mode only: no VU0 microprograms and no VU1; MAC/status flags aren't computed. No GS or SPU2. The COP0 condition (BC0F/BC0T) is derived from D_STAT/D_PCR.
- FPU uses IEEE floats; the PS2 FPU has no NaN/Inf and different rounding (to fix where it matters).
- A syscall in a branch delay slot that switches threads would lose the branch target (not seen in practice).
- Instruction coverage grows as code demands it: an unimplemented opcode halts with its encoding.
