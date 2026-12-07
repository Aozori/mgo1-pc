// Decompiled functions of the executable (MGS3_N.ELF), by address. They move to files by
// subsystem as those become clear. See decomp.h and docs/DECOMP.md.
#include "decomp.h"

// The hash of a name (stage and file names): 24 bits, never 0.
DECOMP(0x00123150, Stage_NameHash, RET_V0) {
    uint32_t p = ctx.arg(0), h = 0;
    for (uint8_t b; (b = ctx.u8(p)) != 0; p++) h = ((h << 5 | h >> 19) + b) & 0xFFFFFF;
    ctx.ret(h ? h : 1);
}

// The current entry at the pointer in 0x002CF5B0, unless there is none, it's empty (first byte
// 0) or its first byte is 0x5_.
DECOMP(0x00124F00, FUN_00124F00, RET_V0) {
    const uint32_t p = ctx.u32(0x002CF5B0);
    if (!p) return ctx.ret(0);
    const uint8_t b = ctx.u8(p);
    ctx.ret(b == 0 || (b & 0xF0) == 0x50 ? 0 : p);
}

// GifAd_Push(reg, data): appends a 16-byte (data, register) pair to the list whose base is in
// 0x00288A10 (count in 0x00288A08, entries from +0x20): a GS A+D packet. The registers seen
// are GS registers (FRAME_2, SCISSOR_2, XYOFFSET_2, TEX0_2, TEX1_2...); the list is in the
// scratchpad. Returns where the next pair goes.
DECOMP(0x00140480, GifAd_Push_maybe, RET_V0) {
    const uint32_t i = ctx.u32(0x00288A08), base = ctx.u32(0x00288A10);
    ctx.w32(0x00288A08, i + 1);
    ctx.w64(base + i * 16 + 0x20, ctx.arg64(1));
    ctx.w64(base + i * 16 + 0x28, ctx.arg64(0));
    ctx.ret(base + (i + 1) * 16 + 0x20);
}

// (word at 0x0023BC34 - word at 0x0023BC3C) / 64, rounded down: 64-byte entries between two
// pointers.
DECOMP(0x00150AD0, Pool_Count64_maybe, RET_V0) {
    ctx.ret((uint32_t)((int32_t)(ctx.u32(0x0023BC34) - ctx.u32(0x0023BC3C)) >> 6));
}

// Bit n of the bit array at 0x0023C7AC (nonzero: set), as the mask it was tested with.
DECOMP(0x00179560, FlagBits_Test_maybe, RET_V0) {
    const uint32_t n = ctx.arg(0);
    ctx.ret(ctx.u32(0x0023C7AC + (n >> 5) * 4) & 1u << (n & 31));
}
