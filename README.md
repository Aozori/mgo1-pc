# mgo1-pc

Native PC port of the PS2 *Metal Gear Online* (from *Metal Gear Solid 3: Subsistence*, NTSC-U).

**This repo contains code and tools only.** It contains no Konami data. You supply your own disc image, and the tools extract what they need into `disc/` (git-ignored).

## Layout

| Path | Purpose |
|---|---|
| `tools/` | Python helpers for the disc and its executables (read-only on the ISO) |
| `docs/NOTES.md` | Reverse-engineering notes and findings so far |
| `disc/` | *(ignored)* files extracted from your disc |
| `ghidra/` | Ghidra scripts, launchers and `symbols.txt` (the project database and `out/` are ignored) |
| `jdk/`, `ghidra_12.2_PUBLIC/` | *(ignored)* project-local JDK 25 and Ghidra 12.2 with the EE plugin |
| `runtime/` | PC runtime (`mgo1-run`): EE interpreter + HLE kernel; boots into `GameThread` (see runtime/README.md) |
| `launcher/` | `MGOLauncher.exe`: picks the disc image, checks it and builds the game's files from it, settings, starts `mgo1-run` (see runtime/README.md, "Launcher") |
| `dist/` | *(ignored)* packaged launcher builds (`tools/package_launcher.ps1`) |
| `toolchain/` | *(ignored)* project-local llvm-mingw (clang 23), CMake 4.5, Ninja 1.13 |
| `recomp/` | *(later)* static-recompiler config and output |

## Quick start

```bash
python tools/iso9660.py ls  "<Disc 2 (Persistence).iso>"
python tools/iso9660.py extract "<iso>" /MGS/NET/MGS3_N.ELF disc/MGS3_N.ELF
python tools/unpack_elf.py disc/MGS3_N.ELF disc/MGS3_N.unpacked.bin --elf disc/MGS3_N.unpacked.elf
python tools/elfinfo.py disc/MGS3_N.unpacked.elf
python tools/mipsdis.py disc/MGS3_N.unpacked.bin 24 100024 40   # peek at the entry point
```

Ghidra (uses the project-local JDK; no system Java needed):

```bash
ghidra\analyze.cmd                          # full import + analysis + symbols + string report
ghidra\run_script.cmd ApplySymbols.java     # re-apply ghidra/symbols.txt after editing it
ghidra\decompile.cmd 00100498 00100950      # dump C to ghidra/out/decomp/
```

Archives and stage overlays (read-only on the ISO; output goes under the git-ignored `disc/`):

```bash
python tools/dat_toc.py "<iso>" MGS/NET/STAGE_N.DAT                                  # list stages
python tools/stage_extract.py "<iso>" MGS/NET/STAGE_N.DAT ntmenu2 --out disc/stages/STAGE_N
```

Section `7F010000.bin` of a stage is its code overlay, loaded at `0x002DA680` (`ntmenu2` = online menus, `n0xxa` = match maps).

Disc-only Ghidra program for a stage (executable + that stage's overlay; no savestate needed):

```bash
python tools/build_stage_image.py "<iso>" MGS/NET/STAGE_N.DAT ntmenu2 disc/stage_ntmenu2.bin
ghidra\analyze_ram.cmd disc\stage_ntmenu2.bin symbols_ram.txt      # extra symbol files are optional
set MGO_PROG=stage_ntmenu2.bin
ghidra\run_script.cmd ApplyOverlayHeader.java                       # label header, entry, command table
```

Runtime code from savestates (the older route, still useful for checking runtime state):

```bash
python tools/p2s_extract.py savestates/after.p2s disc/savestates/after    # needs Python 3.14+
ghidra\analyze_ram.cmd disc\savestates\after\ram_after.bin symbols_ram.txt   # RAM 0x00100000-0x00620000
set MGO_PROG=ram_after.bin                                                # point decompile/run_script at it
```

Cut `ram_after.bin` from `eeMemory.bin` (offsets `0x100000`–`0x620000`) first; see docs/NOTES.md.

The required disc is **Disc 2 (Persistence)**, which holds the online mode (`/MGS/NET/`).
