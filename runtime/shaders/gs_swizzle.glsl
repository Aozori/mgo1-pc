// GS local memory layout (block / page / column swizzle per pixel format), as in
// gs_mem.cpp; shared by the compute shaders.

// ---- swizzle (GS block/page/column layout per format) ----
// The block and column tables of gs_mem.cpp are bit permutations (with one XOR in the
// 8- and 4-bit column layouts), written here as bit formulas: checked equal to the
// tables for every index. (Constant arrays indexed per pixel are slow on GPUs: a warp's
// different indices are served one at a time.)
uint sb(uint v, uint b, uint to) { return ((v >> b) & 1u) << to; }
uint bt32(uint bx, uint by) { return sb(bx, 0u, 0u) | sb(by, 0u, 1u) | sb(bx, 1u, 2u) | sb(by, 1u, 3u) | sb(bx, 2u, 4u); }
uint bt16(uint bx, uint by) { return sb(by, 0u, 0u) | sb(bx, 0u, 1u) | sb(by, 1u, 2u) | sb(bx, 1u, 3u) | sb(by, 2u, 4u); }
uint bt16s(uint bx, uint by) { return sb(by, 0u, 0u) | sb(bx, 0u, 1u) | sb(by, 2u, 2u) | sb(by, 1u, 3u) | sb(bx, 1u, 4u); }
uint ct32(uint x, uint y) { return sb(x, 0u, 0u) | sb(y, 0u, 1u) | sb(x, 1u, 2u) | sb(x, 2u, 3u) | sb(y, 1u, 4u) | sb(y, 2u, 5u); }
uint ct16(uint x, uint y) { return sb(x, 3u, 0u) | sb(x, 0u, 1u) | sb(y, 0u, 2u) | sb(x, 1u, 3u) | sb(x, 2u, 4u) | sb(y, 1u, 5u) | sb(y, 2u, 6u); }
uint ct8(uint x, uint y) {
    return sb(y, 1u, 0u) | sb(x, 3u, 1u) | sb(x, 0u, 2u) | sb(y, 0u, 3u) | sb(x, 1u, 4u) | sb(x ^ (y << 1) ^ y, 2u, 5u) | sb(y, 2u, 6u) | sb(y, 3u, 7u);
}
uint ct4(uint x, uint y) {
    return sb(y, 1u, 0u) | sb(x, 3u, 1u) | sb(x, 4u, 2u) | sb(x, 0u, 3u) | sb(y, 0u, 4u) | sb(x, 1u, 5u) | sb(x ^ (y << 1) ^ y, 2u, 6u) | sb(y, 2u, 7u) | sb(y, 3u, 8u);
}

const uint PSMCT32 = 0x00u, PSMCT24 = 0x01u, PSMCT16 = 0x02u, PSMCT16S = 0x0Au, PSMT8 = 0x13u, PSMT4 = 0x14u;
const uint PSMT8H = 0x1Bu, PSMT4HL = 0x24u, PSMT4HH = 0x2Cu;
const uint PSMZ32 = 0x30u, PSMZ24 = 0x31u, PSMZ16 = 0x32u, PSMZ16S = 0x3Au;
const uint VRAM_BLOCKS = 16384u;

uint addr32(uint bp, uint bw, uint x, uint y) {   // word address
    uint block = (bp + (y >> 5) * bw * 32u + (x >> 6) * 32u + bt32((x >> 3) & 7u, (y >> 3) & 3u)) % VRAM_BLOCKS;
    return block * 64u + ct32(x & 7u, y & 7u);
}
uint addr16(uint bp, uint bw, uint x, uint y, bool s) {   // halfword address
    uint bt = s ? bt16s((x >> 4) & 3u, (y >> 3) & 7u) : bt16((x >> 4) & 3u, (y >> 3) & 7u);
    uint block = (bp + (y >> 6) * bw * 32u + (x >> 6) * 32u + bt) % VRAM_BLOCKS;
    return block * 128u + ct16(x & 15u, y & 7u);
}
uint addr8(uint bp, uint bw, uint x, uint y) {   // byte address
    uint block = (bp + (y >> 6) * (bw >> 1) * 32u + (x >> 7) * 32u + bt32((x >> 4) & 7u, (y >> 4) & 3u)) % VRAM_BLOCKS;
    return block * 256u + ct8(x & 15u, y & 15u);
}
uint addr4(uint bp, uint bw, uint x, uint y) {   // nibble address
    uint block = (bp + (y >> 7) * (bw >> 1) * 32u + (x >> 7) * 32u + bt16((x >> 5) & 3u, (y >> 4) & 7u)) % VRAM_BLOCKS;
    return block * 512u + ct4(x & 31u, y & 15u);
}

uint c16to32(uint c) {
    return ((c & 0x1Fu) << 3) | (((c >> 5) & 0x1Fu) << 11) | (((c >> 10) & 0x1Fu) << 19) | (((c & 0x8000u) != 0u) ? 0x80000000u : 0u);
}
uint c32to16(uint c) {
    return ((c >> 3) & 0x1Fu) | (((c >> 11) & 0x1Fu) << 5) | (((c >> 19) & 0x1Fu) << 10) | ((c >> 31) << 15);
}

