# Decompilation (hand-written C++ for the game's functions)

Step 2 of the road in [RECOMP.md](RECOMP.md): the game's functions are rewritten by hand, one
at a time, as readable C++ that does exactly what the original does, and each one is checked
against the recompiled original while the game runs. Decompiled functions are this project's
own code, written from what the game's code does (Ghidra's pseudocode and the disassembly are
the starting point); no game data goes in them, and they are committed like any other code.

## Writing one

Functions live in `runtime/src/decomp/`, a file per subsystem as one becomes clear
(`mem.cpp`: the block allocator and the top heap; `stage.cpp`: the stage loader;
`exe.cpp`: the rest of the executable's, by address). Each
is registered at its entry address with `DECOMP(address, name, returns)` (`decomp.h`):

```cpp
// The hash of a name (stage and file names): 24 bits, never 0.
DECOMP(0x00123150, Stage_NameHash, RET_V0) {
    uint32_t p = ctx.arg(0), h = 0;
    for (uint8_t b; (b = ctx.u8(p)) != 0; p++) h = ((h << 5 | h >> 19) + b) & 0xFFFFFF;
    ctx.ret(h ? h : 1);
}
```

- **`ctx`** is the game's state as the MIPS code sees it: `arg(i)` / `sarg(i)` / `arg64(i)`
  (a0-a3, then t0-t3), `farg(i)` (f12-f19); `ret(v)` (v0, a 32-bit value sign-extended into
  the 64-bit register as the EE's 32-bit instructions leave it), `ret64`, `ret_f`; memory by
  game address: `u8` / `u16` / `u32` / `s8` / `s16` / `s32` / `u64` / `f32` and `w8` ... `wf32`.
- **`returns`** says what the caller gets back, which is what the check compares:
  `RET_NONE`, `RET_V0`, `RET_V1`, `RET_V0V1` (both: a tail call), `RET_F0`.
- **Name**: the Ghidra name from `ghidra/symbols.txt` when there is one, else a name of our
  own (`_maybe` while it's a guess, `FUN_<address>` while there's no idea). The recompiler
  names its functions from `symbols.txt` too (`rc_elf_00123150_Stage_NameHash_maybe`), so
  the generated code and Ghidra agree.
- Do exactly what the original does, including the details a caller can see: 64-bit
  register halves (`sd` of a whole register: `arg64`), sign extension (`lb` vs `lbu`), wrap-
  around of 32-bit address arithmetic, the order of stores to memory others may read.
- Executable functions only for now; overlay (stage) functions come later, through the
  stage map.

## Subsystems: typed functions

Once the functions around one are known, they become plain C++ with typed arguments that
call each other directly, and the `DECOMP` entries are thin wrappers that move registers in
and out (`mem.cpp`):

```cpp
uint32_t Mem_Free(Ctx& ctx, uint32_t b) {
    const uint32_t h = Mem_Header(ctx, b);
    const uint8_t refs = ctx.u8(h + B_REFS) - 1;
    ctx.w8(h + B_REFS, refs);
    const uint8_t flags = ctx.u8(h + B_FLAGS) | 0x02;
    ctx.w8(h + B_FLAGS, flags);
    if ((int8_t)refs <= 0) give_back(ctx, h, flags);   // Mem_Defer or Mem_FreeToPool
    return h;
}
...
DECOMP(0x00121528, Mem_Free_maybe, RET_V0) {
    if (ctx.arg64(0) == 0) return;   // (v0 as it was)
    ctx.ret(Mem_Free(ctx, ctx.arg(0)));
}
```

A check of `Mem_Free` then checks the C++ it calls too (`Mem_Header`, `Mem_FreeToPool`,
`Mem_Defer`), and with `--decomp` the calls between them never go back into the game's code.
Code reached only by a jump from another function (`Mem_Defer` at 0x00121448) has no entry
of its own and is checked through its callers.

## Calling the game's other functions

```cpp
// 0x00124D20 with the current entry (0x00124F00).
DECOMP(0x00124F38, FUN_00124F38, RET_V0V1) {
    ctx.tail(0x00124D20, {ctx.call(0x00124F00)});
}
```

- **`ctx.call(address, {args})`** puts the arguments in a0, a1, ... (32-bit values sign-
  extended, as the game's code leaves them; `set_arg64` / `set_farg` for the others; with no
  list the registers stay as they are) and runs the function; it returns v0 (`v0_64()`,
  `v1_64()`, `f0()` for the rest). **`ctx.tail(...)`** is a tail call (`j`): v0 / v1 stay what
  the callee left, which is what the function returns.
- The callee is the game's code, run the way the main loop runs the EE (`ee_call`,
  runtime/src/interp.cpp): recompiled, the JIT or the interpreter, with devices and
  interrupts going on, until it returns to a magic address (`CALL_RETURN_MAGIC`, one per
  nesting level). With `--decomp` it may be another decompiled function. Like any MIPS callee
  it may clobber at, v0-v1, a0-a3, t0-t9, hi/lo and f0-f19: read arguments before a call.
- It runs on the game's stack below sp. Where the original keeps something in its stack frame
  and passes its address, use a `Frame f(ctx, size)` (sp goes down while it lives;
  `f.at(offset)` is the address).
- **A callee must not block** (wait for another thread). If it does, other threads run inside
  the call; if one of them reaches C++ that calls game code too, the two calls can't return in
  order and the emulator stops with a message. A check compares such a call only up to where
  the original's thread switched (below), so this shows up with `--decomp`.

## Running them: `--decomp`

`mgo1-run ... --decomp` (or `MGO_DECOMP=1`) runs every registered function instead of the
game's code, in any build (they are installed as HLE hooks). The report at the end of the
run lists them under `HLE hooks (calls)` as `decomp:<name>`.

## Checking them: `MGO_DECOMP_CHECK=N`

In a recompiler build (`MGO_RECOMP=ON`, RECOMP.md), `MGO_DECOMP_CHECK=N` checks every
decompiled function against the recompiled original as the game runs: at its first N calls,
then one call in 1000,

1. the state is saved (CPU, 32 MB of RAM, scratchpad);
2. the **original** (recompiled) function runs and its results are saved;
3. the state is put back and the **decompiled** function runs from the same state;
4. what the caller can see is compared: the declared results (v0, v1, f0), the registers
   a call must preserve (s0-s7, gp, sp, fp, f20-f31), and all of memory except the callee's
   own stack frame (64 KB below sp at the call);
5. the game goes on with the **original's** results, so a check run stays exactly the run it
   would have been (savestates at the end are byte-identical with and without the check).

A call is **inconclusive** (not compared, and the decompiled function isn't run) when the
original didn't run through to its return: it touched hardware registers, raised an
interrupt or stopped at an instruction the recompiler leaves to the interpreter (other than
a syscall, below). Calls a function makes while another check is running (its callers', or
its own callees') aren't checked: one check at a time.

A call that only **ran out of the instruction budget** (the emulator runs at most up to the
next device event before it syncs the devices: a long function, such as a 2 KB decrypt,
always stops there) is run again from the saved state with no budget (up to 50 million
instructions), for the comparison only; the game then goes on from where the budgeted run
stopped, as it would have without the check. The report counts these calls separately
("N checked (M past the budget)"). A rerun that stops short too (at a syscall, say) is
followed from where the budgeted run stopped, as below.

A call whose original **stops at a syscall** (a semaphore, a thread, a cache flush: the
recompiled code leaves them to the kernel) is followed as the game goes on: the interpreter
runs one instruction at a time and the check records the thread's syscalls (number,
arguments, results, and what the kernel wrote for the caller: a thread or semaphore status
block). When the original returns on the same thread, the decompiled function runs from the
saved state with those syscalls **replayed**: each one it makes must be the original's next,
with the same arguments (the ones that syscall reads), and gets the original's results
instead of going to the kernel. If one of the original's syscalls **switched threads** (it
woke a thread of higher priority, or blocked), the comparison ends there: the decompiled
function is stopped when it makes that syscall and memory is compared at that point (both
are in the middle: registers aren't). The check gives up (inconclusive) on an interrupt, a
DMA transfer, a hardware register access outside the syscalls, a thread switch that isn't
its syscall's, or 20 million instructions. The report counts these calls as "through
syscalls". In every check the decompiled function touching a hardware register is a
difference: the original didn't.

The decompiled function's calls run the game's code for real. They start where the original
did (the same instruction count) and must return before the count the original reached:
its callees were part of what it ran, so a correct decompiled function always fits. They
run without device syncs (what those would change isn't put back after the check). A call
that doesn't return in time ends the check as a difference ("ran past the original's
instruction count"). Differences print as they happen (the first 5 per function: the registers
and bytes that differ, original/ours), and the report at the end of the run has a line per
function:

```
decompiled functions checked against the original (MGO_DECOMP_CHECK):
  Stage_NameHash               0x00123150: 1350 calls, 90 checked: 90 same, 0 differ, 11 inconclusive
```

Checks are expensive (two 32 MB copies and a compare each), which is why only some calls are
checked. A function that only differs rarely is caught by running many states and boots, or
by checking all its calls: `MGO_DECOMP_ONLY=name,0xADDRESS,...` limits the check to those
functions, so `MGO_DECOMP_CHECK=100000 MGO_DECOMP_ONLY=Mem_Alloc_maybe` checks every
allocation of a run. (A decompiled function's code paths a run never takes aren't checked:
a temporary counter in each branch shows which ones a run reaches.)

## Status (December 2026)

- **The block allocator, whole** (`mem.cpp`, 0x00121158-0x001217A0): pools of blocks with
  16-byte headers, first fit with splitting, merging with both neighbours on free, reference
  counts and a deferred-free list. `Mem_Alloc` (pool, size, alignment), `Mem_Free`,
  `Mem_FreeToPool`, `Mem_Defer`, `Mem_FlushDeferred`, `Mem_Shrink`, `Mem_InitPool`,
  `Mem_InitBlock`, `Mem_Header`, `Mem_LargestFree`, `Mem_PoolAvail`, `Mem_SetDeferFree`,
  `Mem_SetTag`, and `Mem_AddRef` / `Mem_Release` (nothing in the executable calls those two:
  not checked).
- **The top heap** (`mem.cpp`, 0x00121C60 / 0x00121C90): `TopHeap_Alloc` and
  `TopHeap_AllocAligned`, blocks taken from the top down with a 16-byte header {bytes, tag}.
- **The stage loader** (`stage.cpp`, 0x00100C68-0x00102584), all of it but the I/O thread:
  - the archive's cipher (`Stage_SectionKey`, `Archive_DecryptWords`: each word XORed with a
    linear congruential sequence) and its table of files (`Archive_TocHeaderCallback`,
    `Archive_FindFile`: the archive in use, then the other one);
  - a load from start to end: `Stage_BeginLoad` (the loader's state, a buffer for the file,
    the work area and its I/O thread through `Stage_InitWorker`, the file's sector and key,
    the read of its first sector), `Stage_Update_maybe` every frame while it loads and
    `Stage_EndLoad_maybe` (`Stage_StopWorker_maybe` tells the thread to exit);
  - the scheduler `Stage_ScheduleSections`: it plans the reads (which sections, where in the
    file; the code section straight to its address), queues them one after another and hands
    the records of the sections read so far to the game;
  - the read callback that takes a stage file chunk by chunk (`Stage_ReadCallback`: the
    header, decrypted with the file's key, then its sections one by one through
    `Stage_NextSection`), which sections the stage keeps (`Stage_WantSection_maybe`,
    `Stage_SectionIndex_maybe`), their memory (`Stage_AllocSection_maybe`,
    `Stage_AllocDest_maybe`);
  - the I/O thread's requests (`Stage_LoadSectionAt`, `Stage_QueueDecompress` for compressed
    sections, `Stage_QueueRawRead`), the CD stream's completion interrupt
    (`Stage_ReadDoneIsr_maybe`), the read's progress (`Stage_IoProgress_maybe`) and the
    stage's sound sections (`Stage_SoundSector_maybe`, `Stage_PlaySound_maybe`).

  Not decompiled: the functions that block (wait on a semaphore or sleep) and so can't run
  as a C++ call yet: the I/O thread (`Stage_IoThread` 0x001010A0, `Stage_InflateSection`
  0x00100D80, `Stage_RawSection` 0x00100FB8), `Archive_LoadToc` (0x001013B8) and the stream
  read at 0x00100D10. Compressed sections go through zlib 1.1.3's inflate (0x0017E328-
  0x00180400), a library: left as it is.
- **Others** (`exe.cpp`): `Stage_NameHash` (0x00123150, 826 callers), `FUN_00124F00`,
  `FUN_00124F38` / `FUN_00124F58` (`FUN_00124F58` isn't called in the test runs: not checked),
  `GifAd_Push_maybe` (0x00140480, GS A+D pairs into a list in the scratchpad), `FUN_00146868`,
  `Pool_Count64_maybe`, `FlagBits_Test_maybe` (0x00179560) and newlib's `__sprint_maybe`.
- Checked with `MGO_DECOMP_CHECK=100` on the 7 test states (300 VBlanks each) and a cold boot
  (1,500 VBlanks): about 7,900 compared calls (about 500 of them run again past the
  budget), **none differ**; the savestates and the boot's RAM and memory card are
  byte-identical to a build without the recompiler. On the boot every allocator call was
  checked as well (`MGO_DECOMP_ONLY`): 2,425 allocations (11 of them aligned, the stage
  loader's 64- and 128-byte alignment), 1,366 deferred-free flushes, the three pools' setup,
  `Mem_Shrink` and `Mem_LargestFree`: none differ. What no run reaches: an allocation that
  fails (no block big enough).
- The stage loader is reached by the boot only (the test states don't load a stage). With
  all its functions checked at every call (`MGO_DECOMP_ONLY`), none differ and none are
  inconclusive: the 3 loads (`Stage_BeginLoad`, 6 updates and `Stage_EndLoad_maybe`, all
  through syscalls: the I/O thread's start and its semaphore), 7 section keys, 64 decrypts
  (all past the budget), the table of files' callback, 3 file lookups, 11 read callbacks,
  3 + 3 queued reads, 63 completion interrupts, 99 progress reads, 1 sound and 305 top-heap
  blocks. Calls made inside another function's check aren't checked on their own, so a
  second boot checks the inner ones without their callers: 7 next-section reads, 3
  compressed reads queued, 3 worker starts, 6 scheduler runs, 1 sound section, none differ.
  `Stage_AllocSection_maybe` isn't called in the boot.
- The check was tested by breaking functions on purpose: a wrong hash (`v0` differs on every
  call), a wrong bit in a stored register number (the byte in the scratchpad differs) and a
  wrong flag bit in `Mem_Free` (the block header's byte differs) were all caught, and so was
  a wrong cipher state in `Archive_DecryptWords` (all 69 calls of a boot, 68 of them through
  the rerun past the budget), and a wrong flag stored by `Stage_InitWorker` (all 3
  `Stage_BeginLoad` calls, compared up to the I/O thread's start). A bug the
  runs never trigger isn't (`arg` instead of `arg64` for a value whose upper half is always
  zero here).
- `--decomp` runs the game with all of them replaced (600 VBlanks on three states and a cold
  boot: thousands of allocations and frees through the C++ allocator; the boot loads its
  stages through the C++ loader and reaches the online mode's menus). The recompiler doesn't
  call into hooked functions, so their callers run in the JIT then: slower, not a way to play
  yet.

## Next

- Whole subsystems, bottom up: what the stage loader's records go to (0x00123078, the chunk
  tables through 0x00103110), and the other subsystems the boot runs through.
- Functions that block (a thread waiting on a semaphore): as C++ they'd need a thread of
  their own on the host (a fiber per game thread), so the I/O thread and `Archive_LoadToc`
  can run decompiled.
- With the checks clean, decompiled functions could run by default (`--decomp` on), so the
  game runs more and more of its own code as C++.
- Overlay functions: one decompiled function per group in `disc/overlays/stage_map.txt`,
  registered at its address in every stage it's in (the check runs in whichever is loaded).
- Names back into Ghidra: decompiled names added to `ghidra/symbols.txt`.
