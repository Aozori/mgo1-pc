# Decompilation (hand-written C++ for the game's functions)

Step 2 of the road in [RECOMP.md](RECOMP.md): the game's functions are rewritten by hand, one
at a time, as readable C++ that does exactly what the original does, and each one is checked
against the recompiled original while the game runs. Decompiled functions are this project's
own code, written from what the game's code does (Ghidra's pseudocode and the disassembly are
the starting point); no game data goes in them, and they are committed like any other code.

## Writing one

Functions live in `runtime/src/decomp/`, a file per subsystem as one becomes clear
(`mem.cpp`: the block allocator and the top heap; `stage.cpp`: the stage loader;
`cache.cpp`: the resource cache; `tex.cpp`: the texture registry; `pack.cpp`: resource packs;
`gcl.cpp`: the script interpreter; `cmd.cpp`: the executable's script commands; `res.cpp`: the other resource kinds' load handlers; `exe.cpp`: the rest of the executable's, by address). Each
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
// Clears a 40-byte structure and sets it up (exe.cpp; abridged).
DECOMP(0x00146868, FUN_00146868, RET_V0) {
    const uint32_t p = ctx.arg(0);
    ctx.call(0x001EE358, {p, 0, 0x28});   // memset; v0 (p) stays as the result
    ctx.w16(p + 0x12, (uint16_t)-9999);
    ...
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

1. the state is saved (CPU, VU0's registers and memory, 32 MB of RAM, scratchpad);
2. the **original** (recompiled) function runs and its results are saved;
3. the state is put back and the **decompiled** function runs from the same state;
4. what the caller can see is compared: the declared results (v0, v1, f0), the registers
   a call must preserve (s0-s7, gp, sp, fp, f20-f31), VU0's state, and all of memory except
   the callee's own stack frame (64 KB below sp at the call);
5. the game goes on with the **original's** results, so a check run stays exactly the run it
   would have been (savestates at the end are byte-identical with and without the check).

A call is **inconclusive** (not compared, and the decompiled function isn't run) when the
original didn't run through to its return: it touched hardware registers (its own code, or
an instruction the recompiled code hands to the interpreter), raised an interrupt or
stopped at an instruction the recompiler leaves to the interpreter (other than a syscall,
below). Calls a function makes while another check is running (its callers', or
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
run as the recompiled original did: without device syncs (the devices stay where the game
is; what they'd change isn't put back after the check) and without interrupts (one pending
behind a `di` waits, as the original's did, until the game goes on). A call that doesn't
return in time ends the check as a difference ("ran past the original's instruction
count"), and so does a syscall in a plain check (one the original didn't make: it's stopped
there, not run). Differences print as they happen (the first 5 per function: the registers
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

Code the test runs never reach (a match stage's resources: the boot loads only the menus')
can be given input: `MGO_DECOMP_FEED=FN:ID:FILE;...` (hex; check mode, with `--load-state`)
copies each file into RAM at 0x01800000 and calls FN with (that address, ID), the way the
cache calls a resource kind's load handler, at the first decompiled function's entry after
the state is loaded (when a thread is running). It goes through a two-instruction stub
(`j FN; nop`), so the call reaches the recompiled function's entry where the check hooks in.
RAM, the scratchpad, the registers and the instruction count are put back after each call,
and the run goes on as if nothing had happened. A call gets 300 million instructions (a
function waiting for an interrupt never returns while the devices are stopped); a check it
leaves open is dropped. The files are the user's: extracted from their disc (a stage's files
are `{id, offset}` entries of its header, `tools/stage_extract.py` decodes the sections),
kept outside the repository.

Script commands are fed the same way: a command record (its id, its length, its arguments)
taken from a stage's script, given to `Gcl_RunCommand_maybe` (0x00125158), runs the command
as a script would. Records whose arguments use a procedure's parameters (`$1`...) don't
belong in a feed: outside their procedure the parameter list is the menu's stale stack,
which the original's helpers and ours leave differently.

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
- **The resource cache, whole** (`cache.cpp`, 0x00122B00-0x0012314C): what the game has
  loaded, by a 32-bit id (a name hash with the kind of resource in its top byte). 16 binary
  trees by bits 3-6 of the id, 16-byte nodes {left, right, id, value} in blocks of 64 from
  the allocator with a free list; an id stored again keeps its node and the old entry moves
  below it. Bit 31 of a stored id is the entry's region, not part of the id. `Cache_Find`,
  `Cache_Get`, `Cache_Set`, `Cache_Insert`, `Cache_Remove` (with `Cache_TakeMin`,
  `Cache_FreeNode`), `Cache_Swap`, `Cache_Delete_maybe`, `Cache_NewNode`, `Cache_Reset`,
  `Cache_FreeAll`, and the handlers by kind (`Cache_AddHandler_maybe`,
  `Cache_FindHandler_maybe`): `Cache_Load_maybe` gives each resource the stage loader reads
  to its kind's handler, then caches it unless the handler says not to.
- **The texture registry** (`tex.cpp`, 0x00127710-0x00128A98): the handler of resource kind 3
  (`Tex_LoadHandler_maybe`, `Tex_Add_maybe`) gives each texture a 0x360-byte record in a
  list: its place in VRAM (`Tex_Place_maybe`: textures with header flag 2 one after another
  in the dynamic part from 0x80000, the others at block 0x2000; `Tex_Relayout_maybe` places
  them all again), its images' TEX0 words (`Tex_PatchImage_maybe`) and two ready-made sets
  of GS transfers that upload it, one per frame (`Tex_BuildUploads_maybe`: the pixels in two
  transfers, then the CLUT, each built by `Gs_ImageUpload_maybe`). Also the lookups
  (`Tex_Find_maybe`, `Tex_FindImage_maybe`, `Tex_FindImageAny_maybe`, `Tex_Uploads_maybe`,
  `Tex_Index_maybe`, `Tex_Remove_maybe`), the CLUT each set uploads
  (`Tex_SelectClut_maybe`, `Tex_ResetClut_maybe`) and the VRAM-to-VRAM copy packet
  (`Gs_VramCopy_maybe`). Not yet: 0x00128020 (UV maths with FPU rounding) and 0x00128A98
  (waits for frames and kicks the DMA).
- **Resource packs** (`pack.cpp`, 0x00103110-0x00103440): a table of {id, offset} and the
  resources from the next 2 KiB. `Pack_Load_maybe` hands each one to `Cache_Load_maybe`
  (then lays the textures out again), `Pack_Unload_maybe` takes them out of the texture
  registry and the cache; packs are a resource kind of their own (0x60, `Pack_Handler_maybe`,
  `Pack_Init_maybe`) that lists other packs.
- **The script interpreter** (`gcl.cpp`, 0x00124750-0x00126938): the game's scripts
  (resource kind 2, `Gcl_LoadHandler_maybe`) are bytecode with numbered procedures, a main
  block and a string table, decrypted on load (`Gcl_Decrypt_maybe`: a linear congruential
  generator, `Gcl_Rand_maybe`). The code is commands (a 24-bit id looked up in tables of
  {id, function} the game registers: `Gcl_AddCommands_maybe`, `Gcl_FindCommand_maybe`,
  `Gcl_RunCommand_maybe`), expressions (operands and operators on a small stack,
  `Gcl_Eval_maybe` and `Gcl_Op_maybe`, exact to the 64-bit registers) and procedure calls
  (`Gcl_ProcAddr_maybe`, `Gcl_RunProc_maybe`, a stack of frames for their parameters and
  locals). Commands read their arguments through a cursor (`Gcl_GetNextInt_maybe` and
  friends, `Gcl_GetOption_maybe` for the options: a letter, then values); variables live in
  three areas, two with a saved copy (`Gcl_ReadVar_maybe`, `Gcl_WriteVar_maybe`,
  `Gcl_SaveVars_maybe`...). The built-in commands are done too: if, switch, return, eval,
  print and call. 90 entries, the hidden ones (reached only by a jump) included; outputs the
  original passes by stack address stay in the game's stack at its offsets, since some
  callers read them when nothing was written. Not yet: 0x001262B8 (VU0 conversions) and
  0x00126938 (VIF1 DMA).
- **The executable's script commands** (`cmd.cpp`): the table of 7 it registers
  (`Cmd_Init_maybe`, 0x0011B3D0), named by their ids, the 24-bit hashes of `load`,
  `chara`, `command`, `restart`, `trap` and `mesg` (one, 0xCCBDE3, a `mesg` into the
  message queue's current bank, has no name found and no use in the scripts). `chara` and
  `command` run a function of the stage overlay by id (`Overlay_FindFunc_maybe`); `trap`
  makes an object from its options; `load` and `restart` set the game's flags. With them,
  their small helpers (`Game_Busy_maybe`, the two name setters). Some overlay functions read
  registers the original never set on purpose (v0 holds the function's address when
  `command` calls it, a0-a2 what the search left), so the C++ leaves them the same. 13
  entries. The built-ins' names were swapped: the one that ends a block with a value is
  `return` (0x001267A8), the one that evaluates an expression is `eval` (0x00126778).
- **The other resource kinds' load handlers** (`res.cpp`): resources come off the disc with
  offsets from their own start, and each kind's handler turns them into addresses. Models
  (kind 0xD, "MDC " / "MDCl" and "MDB ": `Model_LoadHandler_maybe`, `Model_RelocateMdc_maybe`,
  `Model_RelocateMdb_maybe`), which also remap their meshes' texture coordinates into their
  images' place (`Model_RemapUvs_maybe` and two variants: each coordinate `c * scale +
  offset * 4096`, truncated, with the EE FPU's arithmetic: MULA then MADD, each rounded
  toward zero on its own, operands with an all-ones exponent read as the largest float, the
  saturating CVT.W.S), "Mtar" (kind 8), kinds 9 and 0xA, "CVD " (0x10), kind 6, a list of
  what was loaded (kind 0xC), kind 0xF (groups of tables, then lists flagged by what their
  items reference) and kind 0x12; their setup and reset functions. 28 entries.
- **Others** (`exe.cpp`): `Stage_NameHash` (0x00123150, 826 callers), `GifAd_Push_maybe` (0x00140480, GS A+D pairs into a list in the scratchpad), `FUN_00146868`,
  `Pool_Count64_maybe`, `FlagBits_Test_maybe` (0x00179560) and newlib's `__sprint_maybe`.
- Checked with `MGO_DECOMP_CHECK=100` on the 7 test states (300 VBlanks each) and a cold boot
  (1,500 VBlanks): about 14,300 compared calls (about 1,300 of them run again past the
  budget), **none differ**; 7 are inconclusive, all script commands the check couldn't finish
  comparing (through syscalls) and the main blocks that ran them. The savestates and the boot's RAM and memory card are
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
- The cache, on the boot with every call checked: 755 loads (each through its kind's
  handler: those run the game's code, some of it with VU0 and behind `di`), 14 handler
  registrations, about 300 sets (the rest inside the loads' checks), 8 lookups and the 3
  times it's emptied; on their own, 759 inserts, 754 handler lookups, 8 finds and 56 new
  nodes. None differ. Not called in the boot: `Cache_Remove` (with `Cache_TakeMin`,
  `Cache_FreeNode`), `Cache_Swap`, `Cache_Delete_maybe` (stage overlays may call them).
- The textures, on the boot with every call checked: 130 textures loaded (each check runs
  its placement, image patches and uploads), about 1,400 CLUT selections and resets, 1,436
  image and 3,997 texture lookups, 5,380 upload packets and the 2 VRAM copies; on their own,
  132 placements, 815 image patches, 257 upload sets and 6,076 upload packets. None differ,
  RAM and memory card identical. The test states add about 500 CLUT and upload calls and the
  lookups the boot doesn't make (`Tex_FindImageAny_maybe`, `Tex_Index_maybe`). Not called in
  either: `Tex_Remove_maybe`, `Tex_Relayout_maybe`, `Tex_Uploads_maybe` and the packs but
  `Pack_Init_maybe` (stage overlays load and unload them).
- The scripts, on the boot with every call checked: the 3 scripts loaded and decrypted
  (about 200,000 random numbers, 100,000 of them checked), 96 lengths, 37 decodes, 69
  expressions, 89 integer arguments, 21 variable writes; RAM and memory card identical. On
  their own, without their callers: 452 decodes, 143 values, 103 + 93 raw variable reads and
  writes, 88 + 74 variable reads and writes, 35 command lookups, 7 procedure lookups, 6
  procedure runs, 17 frames, 5 if branches, 3 decrypts. None differ. The test states add 97
  calls from the stages' scripts. Not called, among others: the vector arguments, the saved-variable
  functions and `Gcl_RestoreScript_maybe`; return, eval and call aren't used by the boot's
  scripts.
- The load handlers, on the boot with every call checked: 241 models (each with its
  relocation and texture coordinates; on their own, 170 + 30 + 1 remaps), 19 Mtar, 19 kind
  9, 2 CVD, the setup and reset functions. RAM and memory card identical. The boot loads only
  the menus' resources, so a match stage's were fed to the handlers (`MGO_DECOMP_FEED`, from
  three match stages): 8 kind 6, 3 kind 0xC and 3 kind 0xF loads (and their relocations on
  their own), 47 more models (118 remaps), 4 Mtar, 4 kind 9, 2 CVD. None differ. No MGO
  stage has resources of kinds 0xA or 0x12, nor kind 0xF lists (the flagging pass): those
  are written from the disassembly, not checked.
- The script commands, on the boot with every call checked: `load`, `chara` (2), `command`
  (16), the registration and 1,351 `Game_Busy_maybe` calls. The menus' scripts use no other,
  so command records from the twelve match stages' scripts were fed to `Gcl_RunCommand_maybe`:
  146 `trap`, 32 `mesg`, 1 `restart`, and 277 `command` and 164 `chara` records without
  procedure parameters (241 and 153 calls checked; the rest inconclusive, overlay functions
  that touch the hardware). None differ. Not checked: the 0xCCBDE3 command (no script uses it).
- The check was tested by breaking functions on purpose: a wrong hash (`v0` differs on every
  call), a wrong bit in a stored register number (the byte in the scratchpad differs) and a
  wrong flag bit in `Mem_Free` (the block header's byte differs) were all caught, and so was
  a wrong cipher state in `Archive_DecryptWords` (all 69 calls of a boot, 68 of them through
  the rerun past the budget), and a wrong flag stored by `Stage_InitWorker` (all 3
  `Stage_BeginLoad` calls, compared up to the I/O thread's start), and region 1 entries
  cached with bit 31 set by `Cache_Load_maybe` (all 152 such calls of a boot), and an
  end-of-packet bit `Tex_BuildUploads_maybe` didn't clear (all 257 calls), and a small number
  1 that `Gcl_Decode_maybe` decoded as 2 (24 of 452 calls, the value in the caller's stack),
  and texture coordinates rounded to nearest instead of truncated (5 of 23 remaps: a
  coordinate 1 off), and `trap`'s "no value" marker 0x8001 instead of 0x8000 (28 of the 146
  fed records). A bug the runs never trigger isn't: `arg` instead of `arg64` for a
  value whose upper half is always zero here, the same decode bug for the number 4, which
  the boot's scripts don't contain, or the coordinates' MADD done in double precision (the
  games' coordinates and scales are exact in single precision: the rounding of each step
  never shows).
- `--decomp` runs the game with all of them replaced (600 VBlanks on three states and a cold
  boot: thousands of allocations and frees through the C++ allocator; the boot loads its
  stages through the C++ loader, its resources into the C++ cache and its textures into the
  C++ registry with C++-built GS uploads, runs its scripts and their commands in the C++ interpreter, relocates
  its models (240) and other resources in C++, and reaches the
  online mode's menus with the memory card byte-identical). The recompiler doesn't
  call into hooked functions, so their callers run in the JIT then: slower, not a way to play
  yet.

## Next

- Whole subsystems, bottom up: the message queue `mesg` posts to (0x00124288-0x00124410),
  the objects (`Actor_New_maybe`, 0x00161838, and the trap's update, 0x0011E8A8), the rest
  of the texture code (0x00128020, 0x00128A98) and the graphics functions that use the
  registry and the models, and the other subsystems the boot runs through. (The
  executable's resource handlers and script commands are all done; the stage overlays
  register their own resource kinds 0x11, 0x5F, 0x68, 0x69, 0x6C and 0x6E, and most of the
  scripts' functions, which `chara` and `command` run: overlay code comes later, by stage.)
- Functions that block (a thread waiting on a semaphore): as C++ they'd need a thread of
  their own on the host (a fiber per game thread), so the I/O thread and `Archive_LoadToc`
  can run decompiled.
- With the checks clean, decompiled functions could run by default (`--decomp` on), so the
  game runs more and more of its own code as C++.
- Overlay functions: one decompiled function per group in `disc/overlays/stage_map.txt`,
  registered at its address in every stage it's in (the check runs in whichever is loaded).
- Names back into Ghidra: every decompiled function with a name is in
  `ghidra/symbols.txt`; the Ghidra project picks them up on its next `ApplySymbols` run.
