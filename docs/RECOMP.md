# Static recompiler (EE code -> C++)

The road to a native port: the game's own MIPS code becomes C++ that runs on this runtime,
exactly as the interpreter runs it. That C++ is then the scaffold for the decompilation:
functions are rewritten by hand into real C one at a time, each checked against what it
replaces. Last, the PS2 hardware layers underneath (GS, VU1, IOP, SPU2) give way to native ones.

1. **Recompile** (started, below): every function of `MGS3_N.ELF` and of the stage overlays.
2. **Decompile**: replace recompiled functions with hand-written C, function by function,
   through the same entry table (`RcFn`), each one verified by running both on the same states.
3. **Go native**: once the code calling the hardware is C, swap the hardware for native code.

## Generated code stays local

`tools/ee_recomp.py` reads the unpacked executable from the user's own disc
(`disc/MGS3_N.unpacked.bin`, `tools/unpack_elf.py`) and the stage code overlays
(`disc/overlays/<stage>.bin`, `tools/extract_overlays.py`), and writes C++ into the **build
directory**. That output is derived from the game: it is never committed, packaged or
distributed, and the recompiler is off in normal builds. To build it in:

```
python -I tools/extract_overlays.py <disc 2 image>      # optional: the stages' code
cmake -S runtime -B <dir> -G Ninja -DCMAKE_CXX_COMPILER=clang++ -DMGO_RECOMP=ON
cmake --build <dir> --target mgo1-run
```

The overlays present in `disc/overlays/` when CMake configures are the ones built in (delete
some to build faster). The build runs the generator (about a minute; with all 14 stages
about 1 GB of C++ in 130 files) and compiles it (about 6 minutes on 20 threads; the exe is
then about 540 MB). `MGO_RECOMP=0` in the environment turns it off at run time. The report
at the end of a run adds a `recompiled code:` line (functions, entries, instructions).

## How it works

- **Modules**: the executable, and one per stage overlay. Overlays are linked separately and
  all load at `0x002DA680` (one stage at a time), so the same address is different code in
  every stage: each module keeps its first six words (the overlay header), and `rc_find`
  looks a pc up in the executable, then in the overlay whose header is in RAM.
- **Functions** (`find_functions`): the entry points (the executable's; an overlay's header
  entries and command-table handlers), every `jal` target in the code area (a linear sweep:
  whole call trees hang off functions only reached through pointers built at run time; the
  code area ends at the last 4 KB page with a few `jr ra`), overlays' calls into the
  executable, `jal` targets followed recursively, and words in the
  image that point into it at a place where a function can start (after `jr ra` and its delay
  slot, or after padding when it starts with a stack frame, `addiu sp, sp, -n`: data is full
  of pointers to data). Where the boundaries are doesn't affect correctness: a function is
  the code reachable from its entry, translated exactly.
- **Body** (`explore`): instructions reachable through branches and jumps, up to another
  function's entry: falling or branching into one, or `j` to one, is a tail call (so no code
  is translated twice). Blocks start at the entry, branch and jump targets and after
  every branch / call (with its delay slot), and a function can be entered at any block start
  (a `switch` at the top), so the interpreter can come back into it after a stop.
- **State**: the interpreter's own (`Cpu`, `Memory`, `Emu::steps`): `g[n].lo` is GPR n. Loads
  and stores to plain RAM (the first 32 MB) and the scratchpad are inline; anything else
  (mirrors, hardware registers through `Memory`) is one out-of-line function per size.
- **Translated inline**: integer ALU, shifts, multiply / divide, HI / LO / SA moves, loads and
  stores (byte to quadword, LWC1 / SWC1), branches (also likely and BC1x), J / JAL / JR / JALR.
  **Through the interpreter** (`rc_interp`, one instruction with `execute()`): MMI, COP1
  arithmetic, VU0 macro, COP0, unaligned loads / stores, traps.
- **Calls**: `jal` to a recompiled function is a C call; it must come back through `jr ra` to
  the expected address, or the caller stops too. `jalr` and `jr` to other registers look the
  target up at run time.

### Exactly the interpreter's results

A function stops (cpu.pc set, `RC_BAIL`) and the interpreter goes on from there wherever doing
otherwise could differ:
- **Instruction budget**: each block checks that it fits in what `ee_run` may still run
  (`rc_target`) before it starts, and counts its instructions; a block that doesn't fit is left
  to the interpreter, which stops at the exact instruction.
- **Hardware**: an access that goes to `Memory`'s slow path runs with the step count the
  interpreter would have at that instruction (devices read it), and if it changed what the
  interpreter checks between instructions (`Devices::irq_epoch`), the function stops after it.
- **Syscalls, ERET, BC0x / BC2x, BLTZAL and the like, jumps in delay slots**: never translated.
- **Calls to code that isn't recompiled** (HLE-hooked functions, unknown pointers): stop at
  the call's target. A function with an HLE hook anywhere inside is never used.
- **Code that changed**: before a function runs, its words in RAM are hashed and compared
  with the hash of the code it was made from; afterwards the code-watch page versions (the
  block cache's write protection) keep that answer until a page is written. Patched code
  (DNAS, crypto) or an overlay that wasn't built in is simply interpreted.

**Checked** (all 14 stages built in): savestates after 300 VBlanks byte-identical with and
without it on seven match states (four stages), and EE RAM after a 1,500-VBlank cold boot
(`--iso`, through `init_n` and `ntmenu2`; 86% of its 856M instructions recompiled).

## Status (December 2026)

- 15 modules (the executable and 14 stages: `init_n`, `ntmenu2`, the `n0xxa` maps), 78,269
  functions, 1.24M block starts, 7.33M instructions. The executable's code area is covered
  completely (262,952 instructions, none translated twice).
- They run **about 94% of the EE's instructions** in matches (258.7M of 274.2M over 300
  VBlanks); the rest is mostly interpreter fallbacks (pointer calls to code the discovery
  misses, functions entered mid-block, stops).
- Speed: the same as the block JIT (a 3% difference over 1,500 VBlanks that is the same with
  `MGO_RECOMP=0`: the bigger binary). Speed isn't the aim of this stage.
- The JIT never links a block to a pc where a recompiled function starts (a block that ran
  there once, when the function's first block didn't fit in the budget, would otherwise keep
  bypassing it).

## Next

1. **Fewer fallbacks**: calls through pointers to functions the discovery misses (log refused
   targets and add them: data tables of code pointers, `lui`/`addiu` pairs); jump tables (`jr`
   through a table: resolve it, emit a `switch`); calls into HLE-hooked functions (call the
   hook from recompiled code instead of stopping).
2. **Inline the rest**: MMI, COP1 and VU0 macro instructions as C (from the interpreter's own
   helpers), so `rc_interp` becomes rare.
3. **One copy of the stage code**: the 14 overlays are the same engine linked 14 times at
   slightly different addresses (almost no function is at the same address with the same
   words in two stages). For the decompilation, match functions across stages (instruction
   shape with addresses masked, call graph) so each is written once.
4. **Toward decompilation**: names from `ghidra/symbols.txt` in the generated code; a way to
   override a function with a hand-written one, and a differential test that runs both from
   the same savestates.
