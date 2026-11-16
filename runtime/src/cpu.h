// EE (R5900) CPU state.
#pragma once
#include <cstdint>

// COP0 Status for a user-mode thread: CU0-2 usable, EDI + EIE, IM2/IM3 (INT0/INT1),
// KSU = user, IE = 1. SDK code checks IE (bit 0) before e.g. StartThread.
constexpr uint32_t USER_STATUS = 0x70030C11u;

struct u128 {
    uint64_t lo = 0, hi = 0;
};

struct Cpu {
    u128 gpr[32];          // r0 is forced to zero after every instruction
    uint64_t hi = 0, lo = 0;      // pipeline 0
    uint64_t hi1 = 0, lo1 = 0;    // pipeline 1 (MULT1/DIV1, MFHI1...)
    uint32_t sa = 0;               // shift amount register (QFSRV)
    uint32_t pc = 0;

    float fpr[32] = {};
    float acc = 0.0f;              // FPU accumulator (ADDA/MADD...)
    uint32_t fcr31 = 0;            // bit 23 = condition
    uint32_t cop0[32] = {};

    // Delay slot handling: when a branch is taken, the next instruction (delay
    // slot) executes, then pc jumps to branch_target.
    bool branch_pending = false;
    uint32_t branch_target = 0;

    uint32_t r32(int r) const { return (uint32_t)gpr[r].lo; }
    void set32s(int r, uint32_t v) { gpr[r].lo = (uint64_t)(int64_t)(int32_t)v; }  // sign-extend to 64
};
