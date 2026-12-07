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
some to build faster). The build runs the generator (about two minutes; with all 14 stages
about 1.1 GB of C++ in 130 files) and compiles it (7-10 minutes on 20 threads; the exe is
then about 630 MB). `MGO_RECOMP=0` in the environment turns it off at run time. The report
at the end of a run adds a `recompiled code:` line (functions, entries, instructions).

**`MGO_RECOMP_LOG=file`** writes where recompiled code falls short, at the end of the run:
`refused` (call targets with no recompiled function), `stopped` (where functions stopped and
handed back) and `outside` (instructions run by the JIT / interpreter from each dispatcher
pc; block linking is off while logging, so every block start is counted). Each line names
the module and function with a block starting at that pc, or `-`.

## How it works

- **Modules**: the executable, and one per stage overlay. Overlays are linked separately and
  all load at `0x002DA680` (one stage at a time), so the same address is different code in
  every stage: each module keeps its first six words (the overlay header), and `rc_find`
  looks a pc up in the executable, then in the overlay whose header is in RAM.
- **Code ranges** (`code_ranges`): runs of 4 KB pages with `jr ra` in them. The executable's
  code is `0x00100000-0x00202000` and `0x00243000-0x00245000`; an overlay starts with its data
  (`0x002DA680` up to about `0x002FC000`). Nothing outside them is treated as code.
- **Functions** (`find_functions`): the entry points (the executable's; an overlay's header
  entries and command-table handlers); every `jal` target in the code (a linear sweep: whole
  call trees hang off functions only reached through pointers built at run time); `lui` +
  `addiu` / `ori` constants that point into the code (how the overlays' rendering routines
  are reached); overlays' calls into the executable; and words in data that point into the
  code where a function starts (after `jr ra` and its delay slot, maybe a padding word, or
  at a stack frame, `addiu sp, sp, -n`). Where the boundaries are doesn't affect
  correctness: a function is the code reachable from its entry, translated exactly.
- **Body** (`explore`): instructions reachable through branches and jumps, up to another
  function's entry: falling or branching into one, or `j` to one, is a tail call. Switch
  tables (`jr` through GCC's `sltiu` / `lui` / `addiu` / `addu` / `lw` pattern) are read and
  their cases are part of the body. After an instruction left to the interpreter it goes on
  where the code would: both ways of a BC0x / BC2x branch (wait loops on DMA), after a
  syscall.
- **Block starts**: the entry, branch / jump / switch targets, after every branch / call (with
  its delay slot), where the code goes on after an instruction left to the interpreter, after
  a load / store through a hardware register's address (a `lui` of `0x1000`-`0x1FFF`: it may
  stop there), and addresses in data that point into the body. A function can be entered at
  any block start (a `switch` at the top), so the dispatcher comes back into it after a stop.
- **State**: the interpreter's own (`Cpu`, `Memory`, `Emu::steps`): `g[n].lo` is GPR n. Loads
  and stores to plain RAM (the first 32 MB) and the scratchpad are inline; anything else
  (mirrors, hardware registers through `Memory`) is one out-of-line function per size.
- **Translated inline**: integer ALU, shifts, multiply / divide, HI / LO / SA moves, loads and
  stores (byte to quadword, LWC1 / SWC1), branches (also likely and BC1x), J / JAL / JR / JALR.
  **Through the interpreter** (`rc_interp`, one instruction with `execute()`): MMI, COP1
  arithmetic, VU0 macro, COP0, unaligned loads / stores, traps.
- **Calls**: `jal` to a recompiled function is a C call; it must come back through `jr ra` to
  the expected address, or the caller stops too. `jalr` and `jr` to other registers look the
  target up at run time (a switch table's `jr` first goes to its cases with a `switch` on the
  actual target, so a misread table can't matter). Tail calls go through `rc_tail` with
  `[[clang::musttail]]`: a jump, so a loop through several functions doesn't grow the stack.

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
(`--iso`, through `init_n` and `ntmenu2`; 92% of its 856M instructions recompiled).

## Status (December 2026)

- 15 modules (the executable and 14 stages: `init_n`, `ntmenu2`, the `n0xxa` maps), 100,073
  functions, 1.53M block starts, 8.73M instructions.
- They run **about 98% of the EE's instructions** in matches (268.6M of 274.2M and 751.5M of
  769.6M over 300 VBlanks on two states) and 92% of a cold boot; the rest is mostly the
  dispatcher coming back in at a pc that isn't a block start (after a stop) or a block that
  doesn't fit in what's left of the budget, both of which the JIT runs.
- Speed: the same as the block JIT (a 3% difference over 1,500 VBlanks that is the same with
  `MGO_RECOMP=0`: the bigger binary). Speed isn't the aim of this stage.
- The JIT never links a block to a pc where a recompiled function starts (a block that ran
  there once, when the function's first block didn't fit in the budget, would otherwise keep
  bypassing it).

## The stages' shared code

The 14 overlays are the same engine linked 14 times with each stage's own code, so almost no
function is at the same address with the same words in two stages. `tools/match_stages.py`
matches them, so each function is decompiled once:

```
python -I tools/match_stages.py      # disc/overlays/*.bin -> disc/overlays/stage_map.txt
```

- **Normalized code**: references into the overlay (`j` / `jal` targets, `lui` high halves and
  the `%lo` parts used with them) are masked; references to the executable stay (they are
  the same in every stage). No `gp`-relative addressing is used.
- **Matching** (repeated until nothing changes): normalized code that is unique in each
  stage; the call graph (matched functions with the same code call the same functions in
  the same order); position (stages are linked in the same order: between two matched
  neighbours, what's left is aligned by code). A merge that would put two functions of one
  stage in one group is refused.
- **Result**: 8.47M instructions in all 14 stages are **1.16M to decompile (13.7%)**. 5,419
  functions (487k instructions) are in every stage; 6,969 in more than one (410 of them
  differ somewhere: stage changes); 5,968 (539k) in one stage only: 75-400 per map stage
  and 3,869 in `ntmenu2` (the online menu). Checked: in groups whose code is the same in
  every stage, every call goes to the same group in each stage (2,395 sampled call sites, no
  exception).
- `stage_map.txt` lists every function found in more than one stage: a number, its size,
  `same` / `differs`, and its address in each stage. It holds addresses only, but describes
  the game's code, so it stays under `disc/`.

## Next

1. **Fewer fallbacks** (`MGO_RECOMP_LOG`): calls into HLE-hooked functions (call the hook
   from recompiled code instead of stopping); a first block that doesn't fit in the budget
   could run up to the budget instead of being left to the JIT.
2. **Inline the rest**: MMI, COP1 and VU0 macro instructions as C (from the interpreter's own
   helpers), so `rc_interp` becomes rare.
3. **One copy of the stage code**: done for the analysis (below); the recompiler still
   builds each stage on its own.
4. **Decompilation**: started ([DECOMP.md](DECOMP.md)): generated functions are named from
   `ghidra/symbols.txt` (`rc_elf_00123150_Stage_NameHash_maybe`), hand-written functions
   replace the game's (`--decomp`) and are checked against the recompiled ones as the game
   runs (`MGO_DECOMP_CHECK`).
