# Decompilation (hand-written C++ for the game's functions)

Step 2 of the road in [RECOMP.md](RECOMP.md): the game's functions are rewritten by hand, one
at a time, as readable C++ that does exactly what the original does, and each one is checked
against the recompiled original while the game runs. Decompiled functions are this project's
own code, written from what the game's code does (Ghidra's pseudocode and the disassembly are
the starting point); no game data goes in them, and they are committed like any other code.

## Writing one

Functions live in `runtime/src/decomp/` (for now `exe.cpp`, the executable's, by address;
they move to files by subsystem as those become clear). Each is registered at its entry
address with `DECOMP(address, name, returns)` (`decomp.h`):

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
  `RET_NONE`, `RET_V0`, `RET_V1`, `RET_F0` (or-ed).
- **Name**: the Ghidra name from `ghidra/symbols.txt` when there is one, else a name of our
  own (`_maybe` while it's a guess, `FUN_<address>` while there's no idea). The recompiler
  names its functions from `symbols.txt` too (`rc_main_00123150_Stage_NameHash_maybe`), so
  the generated code and Ghidra agree.
- Do exactly what the original does, including the details a caller can see: 64-bit
  register halves (`sd` of a whole register: `arg64`), sign extension (`lb` vs `lbu`), wrap-
  around of 32-bit address arithmetic, the order of stores to memory others may read.
- For now a decompiled function can't call other game functions (it's checked as a whole),
  so the first ones are leaves. Overlay (stage) functions come later, through the stage map.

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
original didn't run through to its return: it reached the instruction budget, stopped at an
instruction the recompiler leaves to the interpreter, touched hardware registers or raised
an interrupt. Differences print as they happen (the first 5 per function: the registers
and bytes that differ, original/ours), and the report at the end of the run has a line per
function:

```
decompiled functions checked against the original (MGO_DECOMP_CHECK):
  Stage_NameHash               0x00123150: 1350 calls, 90 checked: 90 same, 0 differ, 11 inconclusive
```

Checks are expensive (two 32 MB copies and a compare each), which is why only some calls are
checked. A function that only differs rarely is caught by running many states and boots.

## Status (December 2026)

- 5 functions of the executable, all leaves: `Stage_NameHash` (0x00123150, 826 callers),
  `FUN_00124F00`, `GifAd_Push_maybe` (0x00140480, GS A+D pairs into a list in the
  scratchpad), `Pool_Count64_maybe` (0x00150AD0), `FlagBits_Test_maybe` (0x00179560, 195
  callers).
- Checked with `MGO_DECOMP_CHECK=100` on the 7 test states (300 VBlanks each) and a cold
  boot (1,500 VBlanks): about 4,000 compared calls, **none differ**, each function checked
  at least 100 times; the savestates and the boot's RAM and memory card are byte-identical
  to a build without the recompiler.
- The check was tested by breaking functions on purpose: a wrong hash (`v0` differs on every
  call) and a wrong bit in a stored register number (the byte in the scratchpad differs) were
  both caught. A bug the states never trigger isn't (`arg` instead of `arg64` for a value
  whose upper half is always zero here): more states and boots make the check stronger.
- `--decomp` runs the game with all 5 replaced (about 300,000 calls in 600 VBlanks).

## Next

- Calls from decompiled code into the game's other functions (`ctx.call(address)`: into
  the recompiled function, or the interpreter), so functions with callees can be decompiled
  and checked; then whole subsystems, bottom up.
- Overlay functions: one decompiled function per group in `disc/overlays/stage_map.txt`,
  registered at its address in every stage it's in (the check runs in whichever is loaded).
- Names back into Ghidra: decompiled names added to `ghidra/symbols.txt`.
