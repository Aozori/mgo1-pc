// VU0 in macro mode (COP2): instructions issued directly by the EE.
// Microprograms (VCALLMS/VCALLMSR) are not run yet and halt with a report.
#pragma once
#include <cstdint>

struct Emu;

struct Vu0 {
    float vf[32][4] = {};      // vf0 reads as (0,0,0,1); writes to it are ignored
    uint16_t vi[16] = {};      // vi0 reads as 0
    float acc[4] = {};
    float q = 0.0f, i = 0.0f, r = 1.0f;   // Q, I, R (R = random seed, 23-bit mantissa)
    uint32_t clip = 0;         // VI18 clipping flags
    uint32_t status = 0, mac = 0;   // VI16 / VI17 (flags not computed yet)
    uint32_t cmsar0 = 0, fbrst = 0;
    uint8_t mem[4096] = {};    // VU0 data memory (macro VLQI/VSQI/VILWR/VISWR)

    Vu0() { vf[0][3] = 1.0f; }

    // Control register read/write by number (CFC2/CTC2, VI0..VI31).
    uint32_t ctrl_read(int reg) const;
    void ctrl_write(int reg, uint32_t value);
};

// interp.cpp dispatches these.
void exec_cop2(Emu& e, uint32_t word, uint32_t pc);
// The EE recompiler calls a plain macro-mode arithmetic operation (VADD, VMULbc, ...,
// not the specials) straight through this: exactly what exec_cop2 does for that word.
// nullptr for every other COP2 word.
using Cop2Arith = void (*)(Vu0& v, uint32_t word);
Cop2Arith cop2_arith_fn(uint32_t word);
void exec_lqc2(Emu& e, uint32_t word, uint32_t pc);
void exec_sqc2(Emu& e, uint32_t word, uint32_t pc);
