# mgo1-run: EE runtime (interpreter + HLE kernel)

The first piece of the PC port: a harness that boots the PS2 MGO executable on the PC, logs what it asks of the PS2 kernel and hardware, and stops with a report at the first thing that isn't implemented yet.

The interpreter is the **reference** for the planned static recompiler (EE code → C running on this same runtime), and the fallback for code the recompiler can't handle yet.

## Build and run

```bash
runtime\build.cmd                                              # uses toolchain\ (llvm-mingw clang 23, CMake 4.5, Ninja 1.13)
runtime\build\mgo1-run.exe disc\MGS3_N.unpacked.bin --iso "<Disc 2 .iso>"   # executable + disc for cdrom0: file I/O
runtime\build\mgo1-run.exe disc\stage_ntmenu2.bin              # executable + online-menu overlay (tools\build_stage_image.py)
```

The Vulkan renderer also needs two Khronos downloads in `toolchain\` (git-ignored): the Vulkan headers (`toolchain\vulkan-headers\Vulkan-Headers-1.4.363\`, from the `v1.4.363` tag of KhronosGroup/Vulkan-Headers) and glslang (`toolchain\glslang\bin\glslang.exe`, the 16.6.0 Windows release), which compiles `shaders\*.comp` to SPIR-V at build time. At run time only the system's `vulkan-1.dll` (any Vulkan 1.1 driver) is used; without one the software renderer runs.

**Renderer:** the live window (`--window`) draws with Vulkan when a Vulkan 1.1 driver is present (`src/gs_gpu.cpp`) and shows frames straight from the GPU (swapchain, no readback); everything else (headless runs, `--replay`) uses the threaded software renderer (`src/gs_worker.cpp`), the reference for debugging. `MGO_GS_GPU=0` forces software, `MGO_GS_GPU=1` forces Vulkan; `MGO_GS_GPU=2` draws with both and reports at every VBlank how much of GS memory differs; `MGO_VK_DEVICE=N` picks the Vulkan device. `tools/png_diff.py a.png b.png [diff.png]` compares two frames.

Options: `--iso PATH` (the disc image, used for `cdrom0:` files), `--memcard PATH` (memory card 1 as an 8 MB PCSX2 `.ps2` image; default `disc/memcard0.ps2`, created formatted if missing; `--no-memcard` for an empty slot), `--max-steps N` (default 50M), `--max-vblanks N` (stop after N frames), `--entry HEX` (default `0x00100024`), `--trace` (every pc), `--trace-hw` (hardware register accesses), `--quiet` (no live syscall log; network calls are still logged, `--no-net-log` hides them). `--no-sound`: no sound in the window.

**Live window** (`--window`, `src/window.*`): shows the displayed frame (4:3, letterboxed, resizable), feeds input to pad 1 and paces emulation to 59.94 VBlanks per second; there is no step limit unless `--max-steps` is given, and closing the window ends the run (with the usual report). The title shows the speed. Keyboard: arrows = D-pad, **I / J / K / L = triangle / square / cross / circle**, Enter = START, Backspace or Right Shift = SELECT, Q / E = L1 / R1, 1 / 3 = L2 / R2, Z / C = L3 / R3, **hold Tab = run as fast as possible**, **F9 = FPS / ping overlay** (top left: the game's own frames per second, 30 in a match as on the PS2, counted from display-buffer flips; the emulation speed in %, yellow / red below 97 / 85; and the ping: Windows' smoothed round-trip time of the TCP link to the server that received data last, `--` when there is none; `--overlay`, `MGO_OVERLAY=1` or `tools\play_local.cmd -Overlay` start with it on), F12 = screenshot to `disc/shots/`. Controllers: any connected XInput (Xbox-layout) pad, sticks included; otherwise the first other game controller Windows knows (generic USB/DirectInput pads, DualShock 4 / DualSense, PS2-to-USB adapters) through the Windows joystick API, with the PlayStation-style DirectInput layout (buttons 1-4 square / cross / circle / triangle, 5-8 L1 R1 L2 R2, 9 select, 10 start, 11-12 L3 R3, hat = D-pad, X/Y left stick, Z/R right stick). **`pad.ini`** (in the folder the game starts from, which is the repository root for `tools\play_local.cmd`; or `MGO_PAD_INI=path`; or next to the exe) changes the keyboard keys (`[keyboard]`, key names, several per button) and the controller's button numbers, stick axes and dead zone (`[controller]`); `pad.default.ini` lists every default with comments: copy it to `pad.ini` (git-ignored) and edit that. `show_input = 1` prints the raw button numbers, hat and axes as you press them, to find what to write. Mistakes are reported with their line number when the window opens. `MGO_PAD_MAP=cross=3,rx=u` still overrides controller entries. The controller in use is printed when it is found; it can be plugged in while running. `--pad` scripts still work and are merged with live input. NTSC-U menus confirm with circle (L).

The emulation thread flushes denormals to zero (FTZ + DAZ), as the PS2's FPU and VUs do; `MGO_FPU_DENORMALS=1` keeps x86 denormals (much slower where they occur).

Device time advances in exact 16-instruction ticks, caught up lazily: the EE runs up to the next device event (timer interrupt, VBlank, kernel alarm) or `MGO_BATCH` instructions (default 1024; `MGO_BATCH=16` = one tick at a time), with identical results. `MGO_CLOCK=<unix seconds>` pins the PS2 clock (the game reads it at boot), which makes cold boots reproducible for comparisons.

EE code runs through a block cache and x86 recompiler for common integer, load/store, branch, COP1 (FPU) and LQC2/SQC2 instructions (others, such as VU0 macro ops, are interpreted), with the interpreter's results; `MGO_EE_BLOCKS=0` uses the plain interpreter, `MGO_EE_JIT=0` the block cache without x86.

Texture filtering follows the game (TEX1: bilinear where it asks for it, as on the PS2); `MGO_TEX_FILTER=0` samples the nearest texel everywhere, which makes the software renderer ~17% faster in matches at the cost of blockier textures and text.

Debugging options:
- `--watch-pc HEX` (repeatable): count how often execution reaches HEX, grouped by return address.
- `--watch-mem HEX`: print every change of that word, with pc, thread and step.
- `--peek HEX[:N]`: print N words at the end.
- `--dump-ram PATH`: write the 32 MB of EE RAM at the end.
- `--call HEX A0 A1 A2 A3`: run one function on its own and print v0/v1, for checking a routine in isolation.
- `--screenshot PATH`: write the displayed frame (DISPFB/DISPLAY of the enabled circuit) as a PNG at the end.
- `--vram-png PATH`: write all 4 MB of GS memory as a 1024x1024 PSMCT32 PNG (shows where buffers and textures are).
- `--pad SCRIPT`: scripted controller-1 input, `"VBLANK:button[+button][/frames],..."` (buttons: select l3 r3 start up right down left l2 r2 l1 r1 triangle circle cross square; default hold 10 frames). Example: `--pad 900:circle`. In the game's NTSC-U menus **circle confirms**.
- `--shots DIR:N`: write the displayed frame to `DIR/frame_NNNNNN.png` every N VBlanks (`tools/montage.py` tiles them into one image).
- `MGO_CMD_LOG=FILE`: log every GS drawing command (buffers, rectangle, texture, tests, vertices) and the display registers at each VBlank; with `--replay` this shows what a captured frame draws.
- `MGO_CMD_LOG_RANGE=lo-hi` (hex blocks, with `MGO_CMD_LOG`): log only the commands that write into that part of GS memory (uploads, copies, frame writes, depth writes other than Z24), each with its VBlank; small enough to leave on during a long session.
- `MGO_WATCH_PIXEL=bp:bw:psm:x:y` (hex bp/psm, with `MGO_GS_THREAD=0`): report every write to that pixel's 32-bit word and the command that made it.
- `--vu1-hang-dump PATH`: if a VU1 microprogram doesn't reach its E-bit, write VU1 code, data and registers there (read with `tools/vudis.py`).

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
| `src/jsifman.cpp` | **HLE of Konami's `jsifman` IOP module** (inside the encrypted `MODNCD.IPK`), which talks to its EE library with user SIF commands instead of RPC. **Handshake:** the EE announces its handlers in SIF software register 8 and the IOP answers with its own. **Disc streaming (cmd 2):** a status block in EE memory with 3 read slots, plus sub-operations init / open (path → disc LSN) / read in chunks (cmd 1 back per chunk, the EE's callback, then "continue") / cancel / read clock (`sceCdCLOCK` from the PC clock, Japan time). **Sound driver (cmd 1 setup + per-VBlank tick):** consumes the EE's 256-entry command ring and keeps the driver's state word consistent so bank-load waits finish; bank loads and sound effects go to `src/snd.cpp` |
| `src/snd.cpp` | **Native sound driver** (instead of Konami's IOP driver `sddrv_mn.irx` + an SPU2): loads the stage sound banks (`IPSQ`: waves, patches, effect ID -> MIDI sequence) straight from the disc and plays the effects' MIDI sequences with its own sampler (PS-ADPCM, SPU ADSR, 44 voices allocated as the driver does: one per MIDI channel; the SPU2 reverb with libsd's presets, ducking, sdlib's volume curves and pan law, and the driver's surround pan table when the game picks surround), output through WASAPI in the window. `--no-sound` / `MGO_SOUND=0` turn it off; `MGO_SND_WAV=file` renders to a WAV per VBlank instead (headless tests); `MGO_SND_LOG=file` logs every command of the EE's ring. `MGO_SND_INJECT="VBLANK:CMD:A:C,..."` adds commands (testing effects from a log). Savestates keep the loaded banks (older states: recovered from the ring / stream slots / the menu bank). Konami's controller functions (envelopes, loops, sample start, key changes), portamento and vibrato on the driver's 100 Hz tick, and its never-cleared instrument registry are modelled; music and map ambience (MTAF songs, decoded and mixed as the driver does) and the two VAG stream channels (round jingles and other streamed sounds) play from the blocks the EE feeds, with the driver's status written back so it keeps feeding; savestates keep the stream state too |
| `src/gs.*` | **Graphics front end.** VIF1 command parser (STCYCL/OFFSET/BASE/ITOP/STMOD/MSKPATH3/MARK/FLUSH*/MSCAL/MSCALF/MSCNT/STMASK/STROW/STCOL/MPG/DIRECT/DIRECTHL/UNPACK with cycle, mask and row modes, TOPS/TOP double buffering) into VU1 data and micro memory. GIF tag decoding (PACKED/REGLIST/IMAGE) for PATH1/2/3 into a GS register file. GS privileged registers, CSR/IMR with SIGNAL/FINISH/VSync events raising INTC cause 0, GsGetIMR/GsPutIMR, the VIF1/GIF FIFOs, VU1 memory windows |
| `src/gs_mem.cpp` | **GS local memory** (4 MB, swizzled per format: PSMCT32/24/16/16S, T8/T4, T8H/T4HL/T4HH, Z formats). Host→local and local→local transfers. A simple software rasterizer: points, triangles/strips/fans, sprites; flat/Gouraud; nearest texturing with CLUT; alpha blend, alpha test, depth test/write, scissor, FBMSK. No fog, dithering or lines yet. PNG output of the displayed frame and of all of VRAM |
| `src/gs_worker.cpp` | **Threaded drawing:** primitives and transfers are queued with a snapshot of the registers they use and run on worker threads (default 4, `MGO_GS_THREADS=N`; `MGO_GS_THREAD=0` draws on the emulation thread). With the Vulkan renderer a single worker feeds the GPU instead (binning, segments, driver submits), and the emulation thread waits for it only before syncs, readbacks, presents and state loads. Each worker draws its own 8-row bands (host->local uploads too: every worker follows the data and writes its rows); per-page hazard tracking adds barriers for render-to-texture, uploads and reused buffers, so VRAM ends up byte-identical to single-threaded drawing. Anything that reads VRAM calls `gs_sync()` first |
| `src/gs_gpu.cpp`, `shaders/gs_raster.comp` | **Vulkan renderer** (`MGO_GS_GPU=1`): GS local memory in a GPU buffer, rasterized by a compute shader, one workgroup per 8x8 tile, from the same command stream as the drawing workers (segments between hazard barriers, binned into tiles in command order). Whole-primitive commands that read 64-byte columns they write sample from a snapshot of those columns; the others join the normal pass unless they read a column written (or write one read) earlier in it. Submits are asynchronous (three upload rings); `gs_sync()` reads GS memory back (the display only its pages). Vulkan is loaded at run time |
| `src/vu1.*` | **VU1 micro mode:** upper FMAC ops (MAC/status flags) and all lower ops (loads/stores, integer, branches and delay slots, flag tests, DIV/SQRT/RSQRT, EFU via P, XTOP/XITOP, XGKICK → GIF PATH1). Programs run to their E-bit instantly, but **flag (MAC/status/clip) and Q latencies are modelled**, because the microcode depends on them. The lower op of a pair reads registers before the upper op's result lands |
| `src/vu_jit.cpp` | **VU recompiler** (VU1 and VU0 micro mode; `MGO_VU_JIT=0` interprets): blocks up to a branch/E-bit plus delay slot are translated to x86-64 (SSE2) the first time they run, keeping the interpreter's flag/Q latencies and write order exactly; rare ops call back into the interpreter; blocks are checked again after code memory is written; one trampoline per VU runs blocks back to back and returns to C++ only to compile, at the E-bit end or the step limit |
| `src/hle.*`, `src/net.cpp` (sockets) | **Socket layer on Winsock:** socket/bind/connect/send/sendto/recv/recvfrom/setsockopt/select/close/ioctl, `gethostbyname` and the reentrant `gethostbyname_r` (`--resolve HOST=IP`), errno/h_errno accessors. Host sockets are non-blocking; "blocking" calls wait a bounded time (one emulation thread). Non-INET sockets (eenetctl's routing socket) are placeholders. Interface ioctls answer with the PC's LAN address; interface "set" ioctls are accepted. **Connection:** `Net_IfUp` raises "interface started" so the game's state machine reads MAC/IP (ifinfo codes 5/8) and reaches state 5 (connected). **Revival options:** DNAS check skipped (guarded hook on overlay code), KMsg Blowfish payloads off, `--web-base`. **UPnP SSDP is suppressed** unless `--allow-upnp` (the game would add port mappings on the LAN router) |
| `src/hle.*`, `src/net.cpp` | **HLE function hooks:** when execution reaches a hooked game/SDK function entry, C++ runs instead and returns to `ra` (one bit per RAM word, checked before each fetch outside delay slots). **Network:** `Net_WaitLinkEvent` reports the link events as happened and marks `smap0` attached; `sceEENetGetIfinfo` reports the link up. Next, the socket calls (`socket`/`bind`/`setsockopt`/`sendto`/`recvfrom`/`close`, plus the KMsg library's TCP and `gethostbyname`) map onto PC sockets |
| `src/dbc.cpp`, `src/mc.*` | **dbcman HLE** (Sony's SIO2 device manager, used through libdbc by both libpad2 and libmc2). Control server `0x80001300`: create/delete/find socket, device status table, version. Send server `0x8000131C`: device operations written back into the socket's EE receive buffers. **Memory card:** libmc2 implements the card filesystem on the EE and only asks for page operations (spec, detect, read, bulk read, write, erase), served from an 8 MB **PCSX2-format `.ps2` image** (`--memcard`, default `disc/memcard0.ps2`, created formatted if missing, ECC kept up to date). Slot 2 is empty. **Pads:** a DualShock 2 in port 1; every VBlank the IOP refreshes libpad2's double-buffered records (18 bytes: 16 active-low buttons, sticks, 12 pressures) from the `--pad` script |
| `src/netcnf.cpp` | **netcnfif HLE** (network configuration, RPC `0x80001101`): instead of reading "Your Network Configuration File" from the card, it reports one ready-made combination (Ethernet adaptor, DHCP): get count/list, load entry (`sceNetcnfifData_t`, 0x1340 bytes) and get address (data kept in IOP RAM for `sceSifGetOtherData`) |
| `src/iso.*` | read-only ISO 9660 reader for the user's disc (`--iso`), case-insensitive paths, `;1` ignored, raw sector reads by LSN |
| `src/devices.*` | **DMA controller:** 10 channels (CHCR/MADR/QWC/TADR/ASR/SADR), D_CTRL/D_STAT (status write-1-clear, mask write-1-toggle)/D_PCR/enable registers. A transfer runs completely when CHCR is written with STR: normal mode and source chain mode (refe/cnt/next/ref/refs/call/ret/end, TTE, IRQ+TIE stop, call/ret stack). Scratchpad channels (8/9) really copy; VIF1 and GIF data go to `src/gs.*` (IPU data is only counted). Completion clears STR, sets D_STAT, and raises the channel's DMAC interrupt if enabled. **Timing:** EE timers T0–T3 (COUNT/MODE/COMP/HOLD, write-1-to-clear flags, compare/overflow events, zero-return), INTC_STAT/INTC_MASK, and a VBlank generator (NTSC 59.94 Hz, causes 2/3). Clocked at 1 EE cycle per instruction (bus = cycles/2) and can report the cycles until the next enabled interrupt (for idle skipping) |
| `src/kernel.*` | HLE kernel (PS2SDK syscall numbering): threads with a priority scheduler (no time slicing), semaphores, SetupThread/SetupHeap, ReferThreadStatus, OSD config, interrupt delivery (INTC, DMAC, SIF0 packets), **kernel alarms** (SetAlarm/ReleaseAlarm and the SDK-patched `0xFC`–`0xFF`, in HSYNC units), SIF syscalls routed to the IOP, and **user-installed syscalls** (SetSyscall) run like the real kernel (own stack, caller registers restored except v0) |
| `src/main.cpp` | loader (flat image at `0x00100000`) and report |
| `src/profiler.*` | **Sampling profiler** (`MGO_PROFILE=1`, `MGO_PROFILE_OUT=file`; `MGO_PROFILE_GS=1` samples the GS workers instead): pauses the emulation thread ~1000 times a second and records where it is; `tools/profile_report.py` names the samples (llvm-symbolizer); the VU1 recompiler also writes `<out>.vumap` / `<out>.vucode` (its blocks' code ranges, pcs and microcode, and the code itself) so samples in generated code can be attributed; the EE recompiler writes `<out>.eemap`, and samples outside the executable carry their module (`ucrtbase.dll+0x...`) |
| `src/window.*` | **Live window** (`--window`): Win32 window showing the displayed frame (GDI, 4:3), keyboard and XInput controller as pad 1 (merged with `--pad` scripts), 59.94 Hz pacing, Tab fast-forward, F9 FPS / ping overlay (GDI text, copied onto the swapchain image on Vulkan), F12 screenshots |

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

It then ran **without halting**, but each frame waited on the "frame drawn" event until a timeout. The game ends each frame's drawing with a GS **FINISH**, and its GS interrupt handler (`0x00126C70`) waits for CSR bit 1, which nothing raised yet. Only about one frame per 25 VBlanks was produced.

**With VIF1, the GIF, a GS (registers, memory, rasterizer) and VU1 micro mode added**, FINISH/SIGNAL/VSync reach the game and the main loop runs at a steady 60 fps: one frame wait per VBlank, four render passes per frame. VU1 runs about 1.2 million microprograms with no errors in a 950-million-instruction run, and their XGKICK packets draw over PATH1. The first visible frame (`--screenshot`) is the game's own **"The Network Adaptor (Ethernet/modem) (for PlayStation®2) is not correctly connected to the PlayStation®2 console. (1)"** screen, which is correct: the HLE IOP never presents a network interface. Getting a VU1 microprogram to end needed the flag timing: a loop tests, with `FMAND`, the MAC flags of a compare issued four instructions earlier, with other flag-setting ops in between.

**With network HLE hooks**, the game sees a connected adapter (no 5 s timeout), skips the error screen and shows **"Checking memory card (PS2)..."**. It binds server `0x80001101` (functions 11, then 101) and stays there. That turned out to be two libraries. The "checking" screen belongs to **netcnfif** (`0x80001101`, the network-configuration service) and the game's memory-card manager, which uses **libmc2** over libdbc/dbcman.

**With dbcman and a memory card image**, the game detects the card in slot 1, reads its superblock and filesystem (about 6,700 page reads for a fresh card) and asks netcnfif for configurations. It then shows **"No valid 'Your Network Configuration File' exists. Create one now? YES / NO"**, the correct prompt for a blank card. Next: controller input (libpad2 over the same dbcman sockets) and/or an HLE network configuration so this step can be skipped on PC.

**With pads and netcnfif HLE:**
- **Pads:** the game sees a DualShock 2 in port 1 and reads the scripted input. Pressing circle on that prompt made the game call `LoadExecPS2("cdrom0:\NTCNF\MAIN.ELF")`, Sony's network configuration utility on the disc, where the runtime stops (no LoadExecPS2).
- **netcnfif:** with the HLE reporting one Ethernet/DHCP configuration, the game loads it (combination, interface, device) and reaches **MGO's online Start Menu**: "FIRST TIME / PLAY WITH ... SETTINGS / PLAY USING ... SETTINGS".
- **Next:** going online from there needs the socket layer (libeenet to PC sockets) and a server; the open-source mgops server can run locally.

**With the socket layer** (all hostnames resolved to 127.0.0.1 for safety): FIRST TIME → the **DNAS End User License Agreement** (up + circle to agree) → "Connect to Network: 01 PC network (automatic)" → YES → connected (DNAS skipped) → **"Checking UDP port..."**, where the game sends its UDP port test to the STUN host (`mgs3sstun.konamionline.com`, port 3478 from its own port 5730) and waits for a reply. Fixes on the way: config `ifc_type` must be 2/3 (3 = nic), the network init's libeenet loopback setup (routing socket, SIOCAIFADDR), the connect state machine (event 10, ifinfo 5/8), the reentrant resolver, and **StartThread must return the thread id** (the UPnP library asserts on it). Next: a server (local mgops) to answer STUN/gateway/web.

**Against the local test server** (`docs/LOCAL_SERVER.md`: mgops + MariaDB + `tools/stun_server.py` + `tools/mgo_web.py`, everything on 127.0.0.1): the STUN NAT test completes, the port check finishes (needed getsockname and correct thread deletion semantics: deleted threads read as status 0, Terminate/Delete return the thread id), the game fetches `text/policy_us_en.txt` over HTTP and shows **"View Online Mode Terms of Use"**.

How the IOP replies get in: the kernel delivers each queued IOP packet between instructions, as long as no handler or user syscall is running. It writes the packet into the EE receive buffer and calls the registered SIF0 DMA handler on its own stack, with the interrupted context restored afterwards. A thread blocked waiting for that reply doesn't count as a deadlock while a packet is pending.

## Known limitations
- Interrupts delivered: SIF0 DMA (IOP replies), DMAC channel completions, INTC causes with a registered handler (timers, VBlank) and kernel alarms. Only the first handler per cause is called. GS interrupts (SIGNAL, FINISH, VSync) are raised; VIF1 interrupt bits raise INTC cause 5. IPU and SPU2 interrupts aren't generated.
- Timing is approximate (1 cycle per instruction). A thread waiting on something no interrupt will ever cause just idle-skips through timer events until the step limit (no "stuck forever" detection yet).
- IOP RPC servers are stubs except LOADFILE and FILEIO (open/close/read/lseek only; `cdrom0:` only). Results are zeroed elsewhere, which is "success" for many calls but not real data (CD/DVD `sceCdRead`, pad, sound, network all to do).
- DMA, VU1 programs and drawing all complete instantly (no timing). Destination-chain mode (SPR_FROM with tags) and local→host transfers aren't implemented. The rasterizer is basic: no lines, fog or dithering; texture clamp modes and CLUT caching are approximated; output is 1x. A wide diagonal band drawn over the menu screens covers part of the text (an effect drawn wrongly, cause not found yet).
- No LoadExecPS2 (running another executable, e.g. the disc's network configuration utility): the run stops.
- Speed: with the threaded rasterizer, its fast paths and the VU recompiler, a match runs at roughly 52-55 VBlanks/s (about 90%) and menus at full speed. The emulation thread is the limit (GS front end and EE interpreter about equally, then compiled VU code); `MGO_GS_STATS=1` reports drawing time per draw mode.
- Sockets: no IPv6, no raw sockets, no sendmsg/recvmsg (they fail with EBADF and are logged). Blocking calls wait in real time for a bounded period (the emulator has one thread); waits that time out are logged.
- The IOP never calls RPC servers the EE registers (IOP → EE RPC): no network interface ever appears (the game behaves as with no cable). Pad servers answer with zeros (no controller input yet).
- `jsifman` covers what the boot uses so far: stream sub-ops 3 and 0xB are acknowledged without effect, and only `cdrom` paths open. The sound driver ignores everything except bank loads.
- VU0: macro mode only (no VU0 microprograms; MAC/status flags not computed). VU1: no overflow/underflow flags, IEEE floats clamped to ±max instead of the VU's own float format. No SPU2. The COP0 condition (BC0F/BC0T) is derived from D_STAT/D_PCR.
- FPU uses IEEE floats; the PS2 FPU has no NaN/Inf and different rounding (to fix where it matters).
- A syscall in a branch delay slot that switches threads would lose the branch target (not seen in practice).
- Instruction coverage grows as code demands it: an unimplemented opcode halts with its encoding.
