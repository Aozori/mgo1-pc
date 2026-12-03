// VU recompiler: microcode blocks translated to x86-64 the first time they run.
//
// A block runs from its start to a branch or E-bit plus its delay slot (or 128
// pairs). Compiled code keeps the interpreter's model exactly: the upper result
// is written after the lower op, MAC/clip/FSSET land 4 pairs after issue through
// the same slot ring, and Q is read with the same ready check, so state matches
// pair for pair. Operations it doesn't translate call back into the interpreter.
#pragma once
#include <cstdint>
#include <string>

struct Vu1;
struct VuJit;

VuJit* vu_jit_new(Vu1& u);   // nullptr: no executable memory (the interpreter runs everything)
void vu_jit_free(VuJit* j);

// Runs the compiled block at u.pc. Returns -1 when the pair at u.pc must be
// interpreted, 0 to continue at u.pc, 1 when the program ended (E-bit).
// `steps` grows by the pairs run.
int vu_jit_step(VuJit& j, uint32_t& steps);

struct VuJitStats { uint64_t blocks = 0, flushes = 0, runs = 0, dead_flags = 0, reuses = 0; };   // dead_flags: FMAC results whose MAC flags were never landed; reuses: stale blocks matched again (no compile)
VuJitStats vu_jit_stats(const VuJit* j);
// Profiling: <prefix>.vumap (code range, first pc, pairs per block) and <prefix>.vucode (the code).
void vu_jit_dump(const VuJit* j, const std::string& prefix);
