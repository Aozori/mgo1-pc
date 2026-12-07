# Static recompiler (EE code -> C++)

The road to a native port: the game's own MIPS code becomes C++ that runs on this runtime,
exactly as the interpreter runs it. That C++ is then the scaffold for the decompilation:
functions are rewritten by hand into real C one at a time, each checked against what it
replaces. Last, the PS2 hardware layers underneath (GS, VU1, IOP, SPU2) give way to native ones.

1. **Recompile** (started, below): every function of `MGS3_N.ELF`, then the stage overlays.
2. **Decompile**: replace recompiled functions with hand-written C, function by function,
   through the same entry table (`RcFn`), each one verified by running both on the same states.
3. **Go native**: once the code calling the hardware is C, swap the hardware for native code.

## Generated code stays local

`tools/ee_recomp.py` reads the unpacked executable from the user's own disc
(`disc/MGS3_N.unpacked.bin`, `tools/unpack_elf.py`) and writes C++ into the **build directory**.
That output is derived from the game: it is never committed, packaged or distributed, and the
recompiler is off in normal builds. To build it in:

```
cmake -S runtime -B <dir> -G Ninja -DCMAKE_CXX_COMPILER=clang++ -DMGO_RECOMP=ON
cmake --build <dir> --target mgo1-run
```

The build runs the generator (a few seconds: 16 files of about 1 MB plus `rc_table.cpp`)
and compiles them in. `MGO_RECOMP=0` in the environment turns it off at run time. The report
at the end of a run adds a `recompiled code:` line (functions, entries, instructions).

## How it works

- **Functions** (`find_functions`): the entry point, `jal` targets followed recursively, and
  words in the image that point into it at a place where a function can start (after `jr ra`
  and its delay slot, or after padding). Where the boundaries are doesn't affect correctness:
  a function is the code reachable from its entry, translated exactly.
- **Body** (`explore`): instructions reachable through branches and jumps; `j` to another
  function's entry is a tail call. Blocks start at the entry, branch and jump targets and after
  every branch / call (with its delay slot), and a function can be entered at any block start
  (a `switch` at the top), so the interpreter can come back into it after a stop.
- **State**: the interpreter's own (`Cpu`, `Memory`, `Emu::steps`): `g[n].lo` is GPR n, loads
  and stores go straight to RAM / scratchpad and through `Memory` for hardware registers.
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
- **Calls to code that isn't recompiled** (overlays, HLE-hooked functions, unknown pointers):
  stop at the call's target. A function with an HLE hook anywhere inside is never used.
- **Code that changed**: before a function runs, its words are compared with the image it was
  made from; afterwards the code-watch page versions (the block cache's write protection) keep
  that answer until a page is written. Patched code (DNAS, crypto) or another overlay is simply
  interpreted.

**Checked:** savestates after 300 VBlanks byte-identical with and without it on five states
(thermal, explosion, grass, city, a match), and EE RAM after a 1,500-VBlank cold boot.

## Status (December 2026)

- 1,710 functions, 23,755 block starts. They run **19-34% of the EE's instructions** in matches
  and most of the boot (642M instructions in 1,500 VBlanks); the rest is mainly stage overlay
  code (`0x002DA680`+, not recompiled yet).
- Speed: the same as the block JIT (within 3%). Speed isn't the aim of this stage.

## Next

1. **Overlays**: one module per stage (`tools/build_stage_image.py`). They share the address
   range, so `rc_find` should give every candidate at a pc and `rc_usable` picks the one whose
   words match.
2. **More of the executable**: functions the discovery misses (Ghidra finds ~3,800 in the
   executable's range); jump tables (`jr` through a table: resolve the table, emit a `switch`);
   calls into HLE-hooked functions (call the hook from recompiled code instead of stopping).
3. **Inline the rest**: MMI, COP1 and VU0 macro instructions as C (from the interpreter's own
   helpers), so `rc_interp` becomes rare.
4. **Toward decompilation**: names from `ghidra/symbols.txt` in the generated code; a way to
   override a function with a hand-written one, and a differential test that runs both from
   the same savestates.
