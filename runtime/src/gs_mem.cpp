// GS local memory (4 MB, swizzled), image transfers, a basic software
// rasterizer and PNG output of the displayed frame.
//
// Memory layout follows the GS block/page/column swizzle for each pixel format
// (as documented by the PCSX2/GSdx sources): pages are 8 KB (32 blocks of 256
// bytes); a page holds 64x32 PSMCT32, 64x64 PSMCT16, 128x64 PSMT8, 128x128 PSMT4.
// PSMT8H / PSMT4HL / PSMT4HH store their index in the top bits of a CT32 word.
//
// The rasterizer is deliberately simple: points, triangles (+strip/fan) and
// sprites, flat/Gouraud colour, nearest-neighbour texturing (CT32/24/16, T8/T4
// with a CT32/CT16 CLUT read straight from memory), the standard alpha blend
// formula, scissor, alpha test, depth test, FBMSK and fog. No dithering yet.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "gs.h"
#include "gs_psm.h"
#include "gs_gpu.h"

namespace {
const uint8_t blockTable32[4][8] = {
    {0, 1, 4, 5, 16, 17, 20, 21}, {2, 3, 6, 7, 18, 19, 22, 23}, {8, 9, 12, 13, 24, 25, 28, 29}, {10, 11, 14, 15, 26, 27, 30, 31}};
const uint8_t blockTable16[8][4] = {{0, 2, 8, 10},   {1, 3, 9, 11},   {4, 6, 12, 14},  {5, 7, 13, 15},
                                    {16, 18, 24, 26}, {17, 19, 25, 27}, {20, 22, 28, 30}, {21, 23, 29, 31}};
const uint8_t blockTable16S[8][4] = {{0, 2, 16, 18},  {1, 3, 17, 19},  {8, 10, 24, 26}, {9, 11, 25, 27},
                                     {4, 6, 20, 22},  {5, 7, 21, 23},  {12, 14, 28, 30}, {13, 15, 29, 31}};
const uint8_t blockTable8[4][8] = {
    {0, 1, 4, 5, 16, 17, 20, 21}, {2, 3, 6, 7, 18, 19, 22, 23}, {8, 9, 12, 13, 24, 25, 28, 29}, {10, 11, 14, 15, 26, 27, 30, 31}};
const uint8_t blockTable4[8][4] = {{0, 2, 8, 10},   {1, 3, 9, 11},   {4, 6, 12, 14},  {5, 7, 13, 15},
                                   {16, 18, 24, 26}, {17, 19, 25, 27}, {20, 22, 28, 30}, {21, 23, 29, 31}};
const uint8_t columnTable32[8][8] = {{0, 1, 4, 5, 8, 9, 12, 13},         {2, 3, 6, 7, 10, 11, 14, 15},
                                     {16, 17, 20, 21, 24, 25, 28, 29},   {18, 19, 22, 23, 26, 27, 30, 31},
                                     {32, 33, 36, 37, 40, 41, 44, 45},   {34, 35, 38, 39, 42, 43, 46, 47},
                                     {48, 49, 52, 53, 56, 57, 60, 61},   {50, 51, 54, 55, 58, 59, 62, 63}};
const uint8_t columnTable16[8][16] = {
    {0, 2, 8, 10, 16, 18, 24, 26, 1, 3, 9, 11, 17, 19, 25, 27},
    {4, 6, 12, 14, 20, 22, 28, 30, 5, 7, 13, 15, 21, 23, 29, 31},
    {32, 34, 40, 42, 48, 50, 56, 58, 33, 35, 41, 43, 49, 51, 57, 59},
    {36, 38, 44, 46, 52, 54, 60, 62, 37, 39, 45, 47, 53, 55, 61, 63},
    {64, 66, 72, 74, 80, 82, 88, 90, 65, 67, 73, 75, 81, 83, 89, 91},
    {68, 70, 76, 78, 84, 86, 92, 94, 69, 71, 77, 79, 85, 87, 93, 95},
    {96, 98, 104, 106, 112, 114, 120, 122, 97, 99, 105, 107, 113, 115, 121, 123},
    {100, 102, 108, 110, 116, 118, 124, 126, 101, 103, 109, 111, 117, 119, 125, 127}};
const uint8_t columnTable8[16][16] = {
    {0, 4, 16, 20, 32, 36, 48, 52, 2, 6, 18, 22, 34, 38, 50, 54},
    {8, 12, 24, 28, 40, 44, 56, 60, 10, 14, 26, 30, 42, 46, 58, 62},
    {33, 37, 49, 53, 1, 5, 17, 21, 35, 39, 51, 55, 3, 7, 19, 23},
    {41, 45, 57, 61, 9, 13, 25, 29, 43, 47, 59, 63, 11, 15, 27, 31},
    {96, 100, 112, 116, 64, 68, 80, 84, 98, 102, 114, 118, 66, 70, 82, 86},
    {104, 108, 120, 124, 72, 76, 88, 92, 106, 110, 122, 126, 74, 78, 90, 94},
    {65, 69, 81, 85, 97, 101, 113, 117, 67, 71, 83, 87, 99, 103, 115, 119},
    {73, 77, 89, 93, 105, 109, 121, 125, 75, 79, 91, 95, 107, 111, 123, 127},
    {128, 132, 144, 148, 160, 164, 176, 180, 130, 134, 146, 150, 162, 166, 178, 182},
    {136, 140, 152, 156, 168, 172, 184, 188, 138, 142, 154, 158, 170, 174, 186, 190},
    {161, 165, 177, 181, 129, 133, 145, 149, 163, 167, 179, 183, 131, 135, 147, 151},
    {169, 173, 185, 189, 137, 141, 153, 157, 171, 175, 187, 191, 139, 143, 155, 159},
    {224, 228, 240, 244, 192, 196, 208, 212, 226, 230, 242, 246, 194, 198, 210, 214},
    {232, 236, 248, 252, 200, 204, 216, 220, 234, 238, 250, 254, 202, 206, 218, 222},
    {193, 197, 209, 213, 225, 229, 241, 245, 195, 199, 211, 215, 227, 231, 243, 247},
    {201, 205, 217, 221, 233, 237, 249, 253, 203, 207, 219, 223, 235, 239, 251, 255}};
const uint16_t columnTable4[16][32] = {
    {0, 8, 32, 40, 64, 72, 96, 104, 2, 10, 34, 42, 66, 74, 98, 106, 4, 12, 36, 44, 68, 76, 100, 108, 6, 14, 38, 46, 70, 78, 102, 110},
    {16, 24, 48, 56, 80, 88, 112, 120, 18, 26, 50, 58, 82, 90, 114, 122, 20, 28, 52, 60, 84, 92, 116, 124, 22, 30, 54, 62, 86, 94, 118, 126},
    {65, 73, 97, 105, 1, 9, 33, 41, 67, 75, 99, 107, 3, 11, 35, 43, 69, 77, 101, 109, 5, 13, 37, 45, 71, 79, 103, 111, 7, 15, 39, 47},
    {81, 89, 113, 121, 17, 25, 49, 57, 83, 91, 115, 123, 19, 27, 51, 59, 85, 93, 117, 125, 21, 29, 53, 61, 87, 95, 119, 127, 23, 31, 55, 63},
    {192, 200, 224, 232, 128, 136, 160, 168, 194, 202, 226, 234, 130, 138, 162, 170, 196, 204, 228, 236, 132, 140, 164, 172, 198, 206, 230, 238, 134, 142, 166, 174},
    {208, 216, 240, 248, 144, 152, 176, 184, 210, 218, 242, 250, 146, 154, 178, 186, 212, 220, 244, 252, 148, 156, 180, 188, 214, 222, 246, 254, 150, 158, 182, 190},
    {129, 137, 161, 169, 193, 201, 225, 233, 131, 139, 163, 171, 195, 203, 227, 235, 133, 141, 165, 173, 197, 205, 229, 237, 135, 143, 167, 175, 199, 207, 231, 239},
    {145, 153, 177, 185, 209, 217, 241, 249, 147, 155, 179, 187, 211, 219, 243, 251, 149, 157, 181, 189, 213, 221, 245, 253, 151, 159, 183, 191, 215, 223, 247, 255},
    {256, 264, 288, 296, 320, 328, 352, 360, 258, 266, 290, 298, 322, 330, 354, 362, 260, 268, 292, 300, 324, 332, 356, 364, 262, 270, 294, 302, 326, 334, 358, 366},
    {272, 280, 304, 312, 336, 344, 368, 376, 274, 282, 306, 314, 338, 346, 370, 378, 276, 284, 308, 316, 340, 348, 372, 380, 278, 286, 310, 318, 342, 350, 374, 382},
    {321, 329, 353, 361, 257, 265, 289, 297, 323, 331, 355, 363, 259, 267, 291, 299, 325, 333, 357, 365, 261, 269, 293, 301, 327, 335, 359, 367, 263, 271, 295, 303},
    {337, 345, 369, 377, 273, 281, 305, 313, 339, 347, 371, 379, 275, 283, 307, 315, 341, 349, 373, 381, 277, 285, 309, 317, 343, 351, 375, 383, 279, 287, 311, 319},
    {448, 456, 480, 488, 384, 392, 416, 424, 450, 458, 482, 490, 386, 394, 418, 426, 452, 460, 484, 492, 388, 396, 420, 428, 454, 462, 486, 494, 390, 398, 422, 430},
    {464, 472, 496, 504, 400, 408, 432, 440, 466, 474, 498, 506, 402, 410, 434, 442, 468, 476, 500, 508, 404, 412, 436, 444, 470, 478, 502, 510, 406, 414, 438, 446},
    {385, 393, 417, 425, 449, 457, 481, 489, 387, 395, 419, 427, 451, 459, 483, 491, 389, 397, 421, 429, 453, 461, 485, 493, 391, 399, 423, 431, 455, 463, 487, 495},
    {401, 409, 433, 441, 465, 473, 497, 505, 403, 411, 435, 443, 467, 475, 499, 507, 405, 413, 437, 445, 469, 477, 501, 509, 407, 415, 439, 447, 471, 479, 503, 511}};

constexpr uint32_t VRAM_BLOCKS = 16384;   // 4 MB / 256 bytes

inline uint32_t addr32(uint32_t bp, uint32_t bw, uint32_t x, uint32_t y) {   // word address
    uint32_t block = (bp + (y >> 5) * bw * 32 + (x >> 6) * 32 + blockTable32[(y >> 3) & 3][(x >> 3) & 7]) % VRAM_BLOCKS;
    return block * 64 + columnTable32[y & 7][x & 7];
}
inline uint32_t addr16(uint32_t bp, uint32_t bw, uint32_t x, uint32_t y, bool s) {   // halfword address
    const uint8_t (*bt)[4] = s ? blockTable16S : blockTable16;
    uint32_t block = (bp + (y >> 6) * bw * 32 + (x >> 6) * 32 + bt[(y >> 3) & 7][(x >> 4) & 3]) % VRAM_BLOCKS;
    return block * 128 + columnTable16[y & 7][x & 15];
}
inline uint32_t addr8(uint32_t bp, uint32_t bw, uint32_t x, uint32_t y) {   // byte address
    uint32_t block = (bp + (y >> 6) * (bw >> 1) * 32 + (x >> 7) * 32 + blockTable8[(y >> 4) & 3][(x >> 4) & 7]) % VRAM_BLOCKS;
    return block * 256 + columnTable8[y & 15][x & 15];
}
inline uint32_t addr4(uint32_t bp, uint32_t bw, uint32_t x, uint32_t y) {   // nibble address
    uint32_t block = (bp + (y >> 7) * (bw >> 1) * 32 + (x >> 7) * 32 + blockTable4[(y >> 4) & 7][(x >> 5) & 3]) % VRAM_BLOCKS;
    return block * 512 + columnTable4[y & 15][x & 31];
}
inline uint32_t c16to32(uint32_t c) {
    return ((c & 0x1F) << 3) | (((c >> 5) & 0x1F) << 11) | (((c >> 10) & 0x1F) << 19) | ((c & 0x8000) ? 0x80000000u : 0);
}
inline uint32_t c32to16(uint32_t c) {
    return ((c >> 3) & 0x1F) | (((c >> 11) & 0x1F) << 5) | (((c >> 19) & 0x1F) << 10) | ((c >> 31) << 15);
}
}  // namespace

uint32_t Gs::column_of(uint32_t bp, uint32_t bw, uint32_t psm, uint32_t x, uint32_t y) {
    switch (psm) {
        case PSMCT16: case PSMZ16: return addr16(bp, bw, x, y, false) >> 5;
        case PSMCT16S: case PSMZ16S: return addr16(bp, bw, x, y, true) >> 5;
        case PSMT8: return addr8(bp, bw, x, y) >> 6;
        case PSMT4: return addr4(bp, bw, x, y) >> 7;
        default: return addr32(bp, bw, x, y) >> 4;
    }
}

uint32_t Gs::block_of(uint32_t bp, uint32_t bw, uint32_t psm, uint32_t x, uint32_t y) {
    switch (psm) {
        case PSMCT16: case PSMZ16: return addr16(bp, bw, x, y, false) >> 7;
        case PSMCT16S: case PSMZ16S: return addr16(bp, bw, x, y, true) >> 7;
        case PSMT8: return addr8(bp, bw, x, y) >> 8;
        case PSMT4: return addr4(bp, bw, x, y) >> 9;
        default: return addr32(bp, bw, x, y) >> 6;
    }
}

uint32_t Gs::read_pixel(uint32_t bp, uint32_t bw, uint32_t psm, uint32_t x, uint32_t y) const {
    uint8_t* bytes = (uint8_t*)vram.data();
    uint16_t* halves = (uint16_t*)vram.data();
    switch (psm) {
        case PSMCT32: case PSMZ32: return vram[addr32(bp, bw, x, y)];
        case PSMCT24: case PSMZ24: return vram[addr32(bp, bw, x, y)] & 0xFFFFFF;
        case PSMCT16: case PSMZ16: return halves[addr16(bp, bw, x, y, false)];
        case PSMCT16S: case PSMZ16S: return halves[addr16(bp, bw, x, y, true)];
        case PSMT8: return bytes[addr8(bp, bw, x, y)];
        case PSMT4: { uint32_t a = addr4(bp, bw, x, y); return (bytes[a >> 1] >> ((a & 1) * 4)) & 0xF; }
        case PSMT8H: return vram[addr32(bp, bw, x, y)] >> 24;
        case PSMT4HL: return (vram[addr32(bp, bw, x, y)] >> 24) & 0xF;
        case PSMT4HH: return vram[addr32(bp, bw, x, y)] >> 28;
        default: return vram[addr32(bp, bw, x, y)];
    }
}

void Gs::watch_hit(uint32_t word, uint32_t v) const {
    std::printf("[watch] cmd #%llu writes word 0x%05X = 0x%08X (before 0x%08X)", (unsigned long long)cmd_count, word, v, vram[word]);
    if (cur_cmd && cur_cmd->kind <= 2) {
        const DrawCtx& d = cur_cmd->ctx();
        std::printf(": %s f=%X/%u/%X z=%X/%X zt%u zw%u te%u t=%X/%X at=%u/%u/%u v0=(%.1f,%.1f z%u)", cur_cmd->kind == 1 ? "spr" : cur_cmd->kind == 2 ? "tri" : "pt",
                    d.fbp, d.fbw, d.psm, d.zbp, d.zpsm, d.ztst, d.zwrite, d.tme, d.tbp, d.tpsm, d.atst, d.aref, d.afail,
                    (cur_cmd->vtx(0).x - d.ofx16) / 16.0, (cur_cmd->vtx(0).y - d.ofy16) / 16.0, cur_cmd->vtx(0).z);
    } else if (cur_cmd) {
        std::printf(": kind %u", cur_cmd->kind);
    }
    std::printf("\n");
}

void Gs::write_pixel(uint32_t bp, uint32_t bw, uint32_t psm, uint32_t x, uint32_t y, uint32_t v) {
    if (watch_word >= 0) {
        uint32_t w;
        switch (psm) {
            case PSMCT16: case PSMZ16: w = addr16(bp, bw, x, y, false) >> 1; break;
            case PSMCT16S: case PSMZ16S: w = addr16(bp, bw, x, y, true) >> 1; break;
            case PSMT8: w = addr8(bp, bw, x, y) >> 2; break;
            case PSMT4: w = addr4(bp, bw, x, y) >> 3; break;
            default: w = addr32(bp, bw, x, y); break;
        }
        if ((int64_t)w == watch_word) watch_hit(w, v);
    }
    uint8_t* bytes = (uint8_t*)vram.data();
    uint16_t* halves = (uint16_t*)vram.data();
    switch (psm) {
        case PSMCT32: case PSMZ32: vram[addr32(bp, bw, x, y)] = v; break;
        case PSMCT24: case PSMZ24: { uint32_t& w = vram[addr32(bp, bw, x, y)]; w = (w & 0xFF000000u) | (v & 0xFFFFFF); break; }
        case PSMCT16: case PSMZ16: halves[addr16(bp, bw, x, y, false)] = (uint16_t)v; break;
        case PSMCT16S: case PSMZ16S: halves[addr16(bp, bw, x, y, true)] = (uint16_t)v; break;
        case PSMT8: bytes[addr8(bp, bw, x, y)] = (uint8_t)v; break;
        case PSMT4: {
            uint32_t a = addr4(bp, bw, x, y);
            uint8_t& b = bytes[a >> 1];
            b = (a & 1) ? (uint8_t)((b & 0x0F) | ((v & 0xF) << 4)) : (uint8_t)((b & 0xF0) | (v & 0xF));
            break;
        }
        case PSMT8H: { uint32_t& w = vram[addr32(bp, bw, x, y)]; w = (w & 0x00FFFFFFu) | (v << 24); break; }
        case PSMT4HL: { uint32_t& w = vram[addr32(bp, bw, x, y)]; w = (w & 0xF0FFFFFFu) | ((v & 0xF) << 24); break; }
        case PSMT4HH: { uint32_t& w = vram[addr32(bp, bw, x, y)]; w = (w & 0x0FFFFFFFu) | ((v & 0xF) << 28); break; }
        default: vram[addr32(bp, bw, x, y)] = v; break;
    }
}

// ---------------------------------------------------------------------------
// Transfers (BITBLTBUF 0x50, TRXPOS 0x51, TRXREG 0x52, TRXDIR 0x53)

void Gs::trx_start_exec(uint32_t dir, uint64_t bb, uint64_t pos, uint64_t rr, Raster& rs) {
    uint32_t sbp = bb & 0x3FFF, sbw = (bb >> 16) & 0x3F, spsm = (bb >> 24) & 0x3F;
    uint32_t dbp = (bb >> 32) & 0x3FFF, dbw = (bb >> 48) & 0x3F, dpsm = (bb >> 56) & 0x3F;
    uint32_t ssax = pos & 0x7FF, ssay = (pos >> 16) & 0x7FF, dsax = (pos >> 32) & 0x7FF, dsay = (pos >> 48) & 0x7FF;
    uint32_t w = rr & 0xFFF, h = (rr >> 32) & 0xFFF;
    if (dir == 0) {   // host -> local: IMAGE data follows
        Trx& t = trx_of(rs);
        t = Trx{};
        t.active = w && h;
        t.bp = dbp; t.bw = dbw; t.psm = dpsm; t.x0 = dsax; t.y0 = dsay; t.w = w; t.h = h;
    } else if (dir == 2) {   // local -> local (copy through a temporary so overlaps behave)
        std::vector<uint32_t> tmp((size_t)w * h);
        for (uint32_t y = 0; y < h; y++)
            for (uint32_t x = 0; x < w; x++) tmp[(size_t)y * w + x] = read_pixel(sbp, sbw, spsm, (ssax + x) & 2047, (ssay + y) & 2047);
        for (uint32_t y = 0; y < h; y++)
            for (uint32_t x = 0; x < w; x++) write_pixel(dbp, dbw, dpsm, (dsax + x) & 2047, (dsay + y) & 2047, tmp[(size_t)y * w + x]);
        local_copies++;
    }
    // dir 1 (local -> host) would need the data read back through the FIFO: not supported.
}

void Gs::trx_qword(const uint8_t* q, size_t n, Raster& rs) {
    Trx& t = trx_of(rs);
    if (!t.active || !n) return;
    const uint32_t bpp = trx_bits_per_pixel(t.psm);
    t.pend.insert(t.pend.end(), q, q + n);
    const uint8_t* p = t.pend.data();
    const size_t bits = t.pend.size() * 8;
    size_t used = 0;
    const bool count = rs.band == 0;   // (every worker sees every pixel; one counts them)
    uint32_t* words = vram.data();
    uint16_t* halves = (uint16_t*)vram.data();
    uint8_t* bytes = (uint8_t*)vram.data();
    while (t.active && used + bpp <= bits) {
        const uint32_t y = (t.y0 + t.y) & 2047;
        // Pixels of this row that are here.
        uint32_t run = (uint32_t)std::min<uint64_t>(t.w - t.x, (bits - used) / bpp);
        if (owns_row(rs, (int)y)) {
            // One row segment; the common layouts without the per-pixel format switch.
            const uint32_t x0 = t.x0 + t.x;
            switch (t.psm) {
                case PSMCT32: case PSMZ32:
                    for (uint32_t k = 0; k < run; k++, used += 32) { uint32_t v; std::memcpy(&v, p + used / 8, 4); words[addr32(t.bp, t.bw, (x0 + k) & 2047, y)] = v; }
                    break;
                case PSMCT16: case PSMZ16:
                    for (uint32_t k = 0; k < run; k++, used += 16) halves[addr16(t.bp, t.bw, (x0 + k) & 2047, y, false)] = (uint16_t)(p[used / 8] | (p[used / 8 + 1] << 8));
                    break;
                case PSMT8:
                    for (uint32_t k = 0; k < run; k++, used += 8) bytes[addr8(t.bp, t.bw, (x0 + k) & 2047, y)] = p[used / 8];
                    break;
                case PSMT4:
                    for (uint32_t k = 0; k < run; k++, used += 4) {
                        uint32_t v = (p[used / 8] >> (used & 4)) & 0xF;
                        uint32_t a = addr4(t.bp, t.bw, (x0 + k) & 2047, y);
                        uint8_t& bt = bytes[a >> 1];
                        bt = (a & 1) ? (uint8_t)((bt & 0x0F) | (v << 4)) : (uint8_t)((bt & 0xF0) | v);
                    }
                    break;
                default:
                    for (uint32_t k = 0; k < run; k++, used += bpp) {
                        uint32_t v = 0;
                        size_t byte = used / 8;
                        switch (bpp) {
                            case 32: std::memcpy(&v, p + byte, 4); break;
                            case 24: v = p[byte] | (p[byte + 1] << 8) | (p[byte + 2] << 16); break;
                            case 16: v = p[byte] | (p[byte + 1] << 8); break;
                            case 8: v = p[byte]; break;
                            case 4: v = (p[byte] >> (used & 4)) & 0xF; break;
                        }
                        write_pixel(t.bp, t.bw, t.psm, (x0 + k) & 2047, y, v);
                    }
                    break;
            }
        } else {
            used += (size_t)run * bpp;   // another worker's row
        }
        if (count) trx_pixels += run;
        t.x += run;
        if (t.x >= t.w) { t.x = 0; if (++t.y >= t.h) t.active = false; }
    }
    t.pend.erase(t.pend.begin(), t.pend.begin() + (long)(used / 8));
}

// ---------------------------------------------------------------------------
// Rasterizer

void Gs::vertex_kick(bool draw) {
    // The new vertex is built in its place (strips keep the last two).
    Vertex* dst;
    if (nverts < 3) { vtag[nverts] = 0; dst = &verts[nverts++]; }
    else {
        verts[0] = verts[1]; verts[1] = verts[2];
        vtag[0] = vtag[1]; vtag[1] = vtag[2]; vtag[2] = 0;
        dst = &verts[2];
    }
    Vertex& v = *dst;
    uint64_t xyz = reg[last_xyz_reg];
    v.x = (int32_t)(xyz & 0xFFFF);
    v.z = (last_xyz_reg == 0x04 || last_xyz_reg == 0x0C) ? (uint32_t)((xyz >> 32) & 0xFFFFFF) : (uint32_t)(xyz >> 32);
    v.y = (int32_t)((xyz >> 16) & 0xFFFF);
    uint64_t c = reg[0x01];
    v.r = c & 0xFF; v.g = (c >> 8) & 0xFF; v.b = (c >> 16) & 0xFF; v.a = (c >> 24) & 0xFF;
    uint32_t qbits = (uint32_t)(c >> 32), sbits = (uint32_t)reg[0x02], tbits = (uint32_t)(reg[0x02] >> 32);
    std::memcpy(&v.q, &qbits, 4); std::memcpy(&v.s, &sbits, 4); std::memcpy(&v.t, &tbits, 4);
    v.u = (float)(reg[0x03] & 0x3FFF) * 0.0625f;           // (/ 16, exactly)
    v.v = (float)((reg[0x03] >> 16) & 0x3FFF) * 0.0625f;
    v.f = (uint32_t)(reg[0x0A] >> 56);   // (XYZF2/XYZF3 set it just before the kick)
    uint32_t prim = (uint32_t)reg[0x00] & 0x7FF;
    uint32_t type = prim & 7;
    auto need = [&](uint32_t n) { return nverts >= n; };
    // A line is drawn as a one-pixel-wide quad (two triangles) offset by one pixel
    // across its major axis and moved half a pixel up-left: triangles are sampled at
    // integer pixel positions, so that covers the pixels a line walk rounds to, end
    // pixel excluded, and the corners of a line strip are drawn once. Flat lines take
    // the second vertex's colour.
    auto line = [&](const Vertex& a0, const Vertex& b0) {
        if (!draw) return;
        int dx = b0.x - a0.x, dy = b0.y - a0.y;
        if (!dx && !dy) return;
        Vertex a = a0, b = b0;
        a.x -= 8; a.y -= 8; b.x -= 8; b.y -= 8;
        Vertex a1 = a, a2 = a, b2 = b;
        if (std::abs(dx) >= std::abs(dy)) { a2.y += 16; b2.y += 16; } else { a2.x += 16; b2.x += 16; }
        if (!(prim & 0x08)) { a1.r = a2.r = b.r; a1.g = a2.g = b.g; a1.b = a2.b = b.b; a1.a = a2.a = b.a; }
        submit_draw(2, a1, b, b2);
        submit_draw(2, a1, b2, a2);
    };
    switch (type) {
        case 0: if (draw) submit_draw(0, verts[0], verts[0], verts[0], &vtag[0], &vtag[0], &vtag[0]); nverts = 0; break;
        case 1: if (need(2)) { line(verts[0], verts[1]); nverts = 0; } break;
        case 2: if (need(2)) { line(verts[0], verts[1]); verts[0] = verts[1]; vtag[0] = vtag[1]; nverts = 1; } break;
        case 3: if (need(3)) { if (draw) submit_draw(2, verts[0], verts[1], verts[2], &vtag[0], &vtag[1], &vtag[2]); nverts = 0; } break;
        case 4: if (need(3)) { if (draw) submit_draw(2, verts[0], verts[1], verts[2], &vtag[0], &vtag[1], &vtag[2]); nverts = 3; } break;
        case 5:
            if (nverts == 1) { fan0 = verts[0]; fan_tag = vtag[0]; }
            if (need(3)) {
                if (draw) submit_draw(2, fan0, verts[1], verts[2], &fan_tag, &vtag[1], &vtag[2]);
                verts[1] = verts[2]; vtag[1] = vtag[2]; nverts = 2; verts[0] = fan0; vtag[0] = fan_tag;
            }
            break;
        case 6: if (need(2)) { if (draw) submit_draw(1, verts[0], verts[1], verts[1], &vtag[0], &vtag[1], &vtag[1]); nverts = 0; } break;
        default: nverts = 0; break;
    }
}

void Gs::prim_reset() { nverts = 0; }

Gs::DrawCtx Gs::draw_ctx() const {
    DrawCtx d{};
    uint32_t c = ctx();
    uint64_t sc = reg[c ? 0x41 : 0x40];
    d.scax0 = sc & 0x7FF; d.scax1 = (sc >> 16) & 0x7FF; d.scay0 = (sc >> 32) & 0x7FF; d.scay1 = (sc >> 48) & 0x7FF;
    uint64_t test = reg[c ? 0x48 : 0x47];
    d.ate = test & 1; d.atst = (test >> 1) & 7; d.aref = (test >> 4) & 0xFF; d.afail = (test >> 12) & 3;
    d.zte = (test & 0x10000) != 0; d.ztst = (test >> 17) & 3;
    uint64_t frame = reg[c ? 0x4D : 0x4C];
    d.fbp = (frame & 0x1FF) * 32; d.fbw = (frame >> 16) & 0x3F; d.psm = (frame >> 24) & 0x3F; d.fbmsk = (uint32_t)(frame >> 32);
    d.fb16 = d.psm == PSMCT16 || d.psm == PSMCT16S;
    uint64_t zbuf = reg[c ? 0x4F : 0x4E];
    d.zbp = (zbuf & 0x1FF) * 32; d.zpsm = 0x30 | ((zbuf >> 24) & 0xF); d.zwrite = !((zbuf >> 32) & 1);
    d.zmax = d.zpsm == 0x30 ? 0xFFFFFFFFu : d.zpsm == 0x31 ? 0xFFFFFFu : 0xFFFFu;
    uint32_t prim = (uint32_t)reg[0x00];
    d.abe = (prim & 0x40) != 0;
    uint64_t al = reg[c ? 0x43 : 0x42];
    d.sa = al & 3; d.sb = (al >> 2) & 3; d.sc = (al >> 4) & 3; d.sd = (al >> 6) & 3; d.fix = (al >> 32) & 0xFF;
    d.tme = (prim & 0x10) != 0; d.fst = (prim & 0x100) != 0;
    uint64_t tex0 = reg[c ? 0x07 : 0x06];
    d.tbp = tex0 & 0x3FFF; d.tbw = (tex0 >> 14) & 0x3F; d.tpsm = (tex0 >> 20) & 0x3F;
    d.tw = 1u << ((tex0 >> 26) & 0xF); d.th = 1u << ((tex0 >> 30) & 0xF);
    d.cbp = (tex0 >> 37) & 0x3FFF; d.cpsm = (tex0 >> 51) & 0xF; d.csa = (tex0 >> 56) & 0x1F;
    d.tfx = (tex0 >> 35) & 3; d.tcc = (tex0 >> 34) & 1;
    d.four = d.tpsm == PSMT4 || d.tpsm == PSMT4HL || d.tpsm == PSMT4HH;
    uint64_t clamp = reg[c ? 0x09 : 0x08];
    d.wms = clamp & 3; d.wmt = (clamp >> 2) & 3;
    d.minu = (clamp >> 4) & 0x3FF; d.maxu = (clamp >> 14) & 0x3FF; d.minv = (clamp >> 24) & 0x3FF; d.maxv = (clamp >> 34) & 0x3FF;
    d.texa = reg[0x3B];
    // TEX1: magnification / minification filter. The LOD is taken as K (the GS adds
    // log2(1/Q) << L when LCM = 0; that only matters when the two filters differ).
    // LOD <= 0 magnifies (MMAG: 1 = linear); else MMIN (1, 4, 5 sample bilinearly
    // within a level; without mipmaps the base level is used).
    uint64_t tex1 = reg[c ? 0x15 : 0x14];
    int k = (int)((tex1 >> 32) & 0xFFF);
    if (k & 0x800) k -= 0x1000;   // signed 7.4
    uint32_t mmin = (uint32_t)(tex1 >> 6) & 7;
    d.linear = k <= 0 ? ((tex1 >> 5) & 1) != 0 : (mmin == 1 || mmin == 4 || mmin == 5);
    static const bool filter = [] { const char* v = std::getenv("MGO_TEX_FILTER"); return !(v && v[0] == '0'); }();
    if (!filter) d.linear = false;   // MGO_TEX_FILTER=0: nearest everywhere (faster software drawing)
    d.prim = prim;
    d.fge = (prim & 0x20) != 0;
    d.fogcol = (uint32_t)reg[0x3D] & 0xFFFFFF;
    uint64_t of = reg[c ? 0x19 : 0x18];
    d.ofx16 = (int)(of & 0xFFFF); d.ofy16 = (int)((of >> 32) & 0xFFFF);
    d.gouraud = (prim & 0x08) != 0;
    d.twf = (float)d.tw; d.thf = (float)d.th;
    // An alpha test that never passes (ATST NEVER) writes Z only when AFAIL is ZB_ONLY:
    // otherwise no pixel writes Z, whatever ZBUF.ZMSK says. Clearing zwrite draws the same
    // and keeps the hazard tracking from seeing Z writes that never happen (the thermal
    // goggles' 8-bit pass reads the Z buffer with such sprites: each one seemed to read
    // what the one before wrote, ~1,800 GPU segments a frame).
    if (d.ate && d.atst == 0 && d.afail != 2) d.zwrite = false;
    return d;
}

uint32_t Gs::sample_texture(const DrawCtx& d, float u, float v) const {
    if (!d.linear) {
        int iu = (int)std::floor(u), iv = (int)std::floor(v);
        return texel(d, wrap_tex(iu, d.tw, d.wms, d.minu, d.maxu), wrap_tex(iv, d.th, d.wmt, d.minv, d.maxv));
    }
    // Bilinear, as the GS: texel centres at +0.5, weights with 4 fractional bits.
    int iu = (int)std::floor((u - 0.5f) * 16.0f), iv = (int)std::floor((v - 0.5f) * 16.0f);
    int x0 = iu >> 4, y0 = iv >> 4;
    uint32_t fx = (uint32_t)iu & 15, fy = (uint32_t)iv & 15;
    uint32_t xa = wrap_tex(x0, d.tw, d.wms, d.minu, d.maxu), xb = wrap_tex(x0 + 1, d.tw, d.wms, d.minu, d.maxu);
    uint32_t ya = wrap_tex(y0, d.th, d.wmt, d.minv, d.maxv), yb = wrap_tex(y0 + 1, d.th, d.wmt, d.minv, d.maxv);
    uint32_t c00 = texel(d, xa, ya), c10 = texel(d, xb, ya), c01 = texel(d, xa, yb), c11 = texel(d, xb, yb);
    uint32_t out = 0;
    for (int sh = 0; sh < 32; sh += 8) {
        uint32_t top = ((c00 >> sh) & 0xFF) * (16 - fx) + ((c10 >> sh) & 0xFF) * fx;
        uint32_t bot = ((c01 >> sh) & 0xFF) * (16 - fx) + ((c11 >> sh) & 0xFF) * fx;
        out |= ((top * (16 - fy) + bot * fy) >> 8) << sh;
    }
    return out;
}

uint32_t Gs::texel(const DrawCtx& d, uint32_t x, uint32_t y) const {
    uint32_t t = read_pixel(d.tbp, d.tbw, d.tpsm, x, y);
    auto expand16 = [&](uint32_t c) {
        uint32_t o = c16to32(c) & 0xFFFFFF;
        uint32_t a = (c & 0x8000) ? (uint32_t)((d.texa >> 32) & 0xFF) : (uint32_t)(d.texa & 0xFF);
        return o | (a << 24);
    };
    // CLUT in CSM1 layout, read straight from memory (the real GS caches it on TEX0 writes).
    // 8-bit: 16x16 entries with bits 3 and 4 of the index swapped. 4-bit: 8x2 entries;
    // CSA picks the 16-entry group.
    auto clut = [&](uint32_t idx) -> uint32_t {
        uint32_t cx, cy;
        if (d.four) { cx = (idx & 7) + (d.csa & 1) * 8; cy = ((idx >> 3) & 1) + ((d.csa >> 1) & 7) * 2; }
        else { uint32_t i = (idx & 0xE7) | ((idx & 0x08) << 1) | ((idx & 0x10) >> 1); cx = i & 15; cy = i >> 4; }
        if (d.cpsm == PSMCT32 || d.cpsm == PSMCT24) return read_pixel(d.cbp, 1, PSMCT32, cx, cy);
        return expand16(read_pixel(d.cbp, 1, d.cpsm == PSMCT16S ? PSMCT16S : PSMCT16, cx, cy));
    };
    switch (d.tpsm) {
        case PSMCT32: return t;
        case PSMCT24: return (t & 0xFFFFFF) | ((uint32_t)(d.texa & 0xFF) << 24);
        case PSMCT16: case PSMCT16S: return expand16(t);
        case PSMT8: case PSMT8H: case PSMT4: case PSMT4HL: case PSMT4HH: return clut(t);
        default: return t;
    }
}

namespace {
// GS fog (PRIM.FGE): C = (F * C + (255 - F) * FOGCOL) >> 8 per colour channel, alpha
// untouched, after the texture function and before the alpha test and blending. F is
// the per-vertex coefficient (255 = no fog), interpolated across triangles.
inline void fog(const Gs::DrawCtx& d, float f, uint32_t& R, uint32_t& G, uint32_t& B) {
    uint32_t F = (uint32_t)std::clamp(f, 0.0f, 255.0f), K = 255 - F;
    R = (F * R + K * (d.fogcol & 0xFF)) >> 8;
    G = (F * G + K * ((d.fogcol >> 8) & 0xFF)) >> 8;
    B = (F * B + K * ((d.fogcol >> 16) & 0xFF)) >> 8;
}
}  // namespace

void Gs::put_pixel(const DrawCtx& d, Raster& rs, int x, int y, uint32_t r, uint32_t g, uint32_t b, uint32_t a) {
    if (x < d.scax0 || x > d.scax1 || y < d.scay0 || y > d.scay1) return;
    bool write_fb = true, write_z = d.zte && d.zwrite;
    uint32_t msk = d.fbmsk;
    if (d.ate) {   // alpha test
        bool pass = true;
        switch (d.atst) {
            case 0: pass = false; break;
            case 1: pass = true; break;
            case 2: pass = a < d.aref; break;
            case 3: pass = a <= d.aref; break;
            case 4: pass = a == d.aref; break;
            case 5: pass = a >= d.aref; break;
            case 6: pass = a > d.aref; break;
            case 7: pass = a != d.aref; break;
        }
        // AFAIL picks what a failing pixel still writes: 0 KEEP nothing, 1 FB_ONLY
        // the frame (no depth), 2 ZB_ONLY depth only, 3 RGB_ONLY the frame's colour
        // (not its alpha; 32-bit frames only, else as FB_ONLY), no depth. Games use
        // ATST = NEVER + FB_ONLY to draw without touching the depth buffer.
        if (!pass) {
            switch (d.afail) {
                case 0: return;
                case 1: write_z = false; break;
                case 2: write_fb = false; break;
                default: write_z = false; if (!d.fb16) msk |= 0xFF000000u; break;
            }
        }
    }
    // Depth test (TEST.ZTE / ZTST) against ZBUF (ZBP, PSM Z32/Z24/Z16/Z16S, ZMSK).
    uint32_t z = std::min(rs.z, d.zmax);
    if (d.zte) {
        if (d.ztst == 0) return;
        if (d.ztst >= 2) {
            uint32_t zd = read_pixel(d.zbp, d.fbw, d.zpsm, (uint32_t)x, (uint32_t)y);
            if (d.ztst == 2 ? z < zd : z <= zd) return;
        }
    }
    if (!write_fb) {   // (ZB_ONLY)
        if (write_z) write_pixel(d.zbp, d.fbw, d.zpsm, (uint32_t)x, (uint32_t)y, z);
        rs.pixels++;
        return;
    }
    uint32_t dst = read_pixel(d.fbp, d.fbw, d.psm, (uint32_t)x, (uint32_t)y);
    if (d.fb16) dst = c16to32(dst);
    if (d.abe) {   // ((A - B) * C >> 7) + D
        int cs[3] = {(int)r, (int)g, (int)b}, cd[3] = {(int)(dst & 0xFF), (int)((dst >> 8) & 0xFF), (int)((dst >> 16) & 0xFF)};
        int alpha = d.sc == 0 ? (int)a : d.sc == 1 ? (int)(dst >> 24) : (int)d.fix;
        int out[3];
        for (int k = 0; k < 3; k++) {
            int A = d.sa == 0 ? cs[k] : d.sa == 1 ? cd[k] : 0;
            int B = d.sb == 0 ? cs[k] : d.sb == 1 ? cd[k] : 0;
            int D = d.sd == 0 ? cs[k] : d.sd == 1 ? cd[k] : 0;
            out[k] = std::min(std::max(((A - B) * alpha >> 7) + D, 0), 255);
        }
        r = out[0]; g = out[1]; b = out[2];
    }
    uint32_t col = r | (g << 8) | (b << 16) | (std::min(a, 255u) << 24);
    col = (col & ~msk) | (dst & msk);
    if (d.fb16) col = c32to16(col);
    write_pixel(d.fbp, d.fbw, d.psm, (uint32_t)x, (uint32_t)y, col);
    if (write_z) write_pixel(d.zbp, d.fbw, d.zpsm, (uint32_t)x, (uint32_t)y, z);
    rs.pixels++;
}

void Gs::shade(const DrawCtx& d, Raster& rs, int x, int y, float r, float g, float b, float a, float u, float v, float f) {
    uint32_t R = (uint32_t)std::max(0.0f, r), G = (uint32_t)std::max(0.0f, g), B = (uint32_t)std::max(0.0f, b), A = (uint32_t)std::max(0.0f, a);
    if (d.tme) {
        uint32_t t = sample_texture(d, u, v);
        uint32_t tr = t & 0xFF, tg = (t >> 8) & 0xFF, tb = (t >> 16) & 0xFF, ta = t >> 24;
        switch (d.tfx) {
            case 0: R = std::min(tr * R >> 7, 255u); G = std::min(tg * G >> 7, 255u); B = std::min(tb * B >> 7, 255u); if (d.tcc) A = std::min(ta * A >> 7, 255u); break;
            case 1: R = tr; G = tg; B = tb; if (d.tcc) A = ta; break;
            default: R = std::min((tr * R >> 7) + A, 255u); G = std::min((tg * G >> 7) + A, 255u); B = std::min((tb * B >> 7) + A, 255u); if (d.tcc) A = d.tfx == 2 ? std::min(ta + A, 255u) : ta; break;
        }
    }
    if (d.fge) fog(d, f, R, G, B);
    put_pixel(d, rs, x, y, R, G, B, A);
}


// ---------------------------------------------------------------------------
// Fast path: shade() and put_pixel() specialised for a CT32/CT24 frame with a
// Z32/Z24 depth buffer (or none), per texture kind. Frame and depth share one
// swizzle (same width, both 32-bit layouts: they differ only by base), texture
// reads skip the format switch, and a 4-bit CLUT is read once per primitive.
// Every step mirrors the generic code, so the pixels are identical.

namespace {
enum TexKind { TK_NONE, TK_GENERIC, TK_CT32, TK_CT24, TK_T8, TK_T4 };
inline uint32_t addr32_off(uint32_t bw, uint32_t x, uint32_t y) { return addr32(0, bw, x, y); }   // + bp * 64, mod 4 MB
inline uint32_t clut8_index(uint32_t idx, uint32_t& cx, uint32_t& cy) {
    uint32_t i = (idx & 0xE7) | ((idx & 0x08) << 1) | ((idx & 0x10) >> 1);
    cx = i & 15; cy = i >> 4;
    return i;
}
}  // namespace

int Gs::pick_shade(const DrawCtx& d, Raster& rs) const {
    bool fb32 = d.psm == PSMCT32 || d.psm == PSMCT24;
    bool zused = d.zte && (d.ztst >= 2 || d.zwrite);
    bool z32 = d.zpsm == PSMZ32 || d.zpsm == PSMZ24;
    if (!fb32 || (zused && !z32) || watch_word >= 0) return -1;
    if (!d.tme) return TK_NONE;
    bool clut32 = d.cpsm == PSMCT32 || d.cpsm == PSMCT24;
    switch (d.tpsm) {
        case PSMCT32: return TK_CT32;
        case PSMCT24: return TK_CT24;
        case PSMT8: if (clut32) return TK_T8; break;
        case PSMT4:
            if (clut32) {
                // The CLUT is read once, so it must not be in pages this primitive writes.
                PageSpan cs = page_span(d.cbp, 1, PSMCT32, 16, 16);
                PageSpan fs = page_span(d.fbp, d.fbw, d.psm, (uint32_t)d.scax1 + 1, (uint32_t)d.scay1 + 1);
                PageSpan zs = zused ? page_span(d.zbp, d.fbw, d.zpsm, (uint32_t)d.scax1 + 1, (uint32_t)d.scay1 + 1) : PageSpan{};
                auto overlap = [](PageSpan x, PageSpan y) {
                    if (!x.count || !y.count) return false;
                    if (x.count >= 512 || y.count >= 512) return true;
                    for (uint32_t i = 0; i < x.count; i++)
                        if ((((x.first + i) - y.first) & 511) < y.count) return true;
                    return false;
                };
                if (overlap(cs, fs) || overlap(cs, zs)) break;
                for (uint32_t idx = 0; idx < 16; idx++) {
                    uint32_t cx = (idx & 7) + (d.csa & 1) * 8, cy = ((idx >> 3) & 1) + ((d.csa >> 1) & 7) * 2;
                    rs.pal[idx] = vram[(d.cbp * 64 + addr32_off(1, cx, cy)) & 0xFFFFF];
                }
                return TK_T4;
            }
            break;
        default: break;
    }
    return TK_GENERIC;
}

template <int TK>
[[gnu::always_inline]] inline void Gs::shade_fast(const DrawCtx& d, Raster& rs, int x, int y, float r, float g, float b, float a, float u, float v, float f) {
    // Scissor and depth test first: a pixel that fails either is dropped with no
    // effect whatever the texture and alpha test say, so it needn't be textured.
    if (x < d.scax0 || x > d.scax1 || y < d.scay0 || y > d.scay1) return;
    const uint32_t off = addr32_off(d.fbw, (uint32_t)x, (uint32_t)y);
    const uint32_t za = (d.zbp * 64 + off) & 0xFFFFF, fa = (d.fbp * 64 + off) & 0xFFFFF;
    const bool z24 = d.zpsm == PSMZ24, f24 = d.psm == PSMCT24;
    uint32_t z = std::min(rs.z, d.zmax);
    if (d.zte) {
        if (d.ztst == 0) return;
        if (d.ztst >= 2) {
            uint32_t zd = z24 ? vram[za] & 0xFFFFFF : vram[za];
            if (d.ztst == 2 ? z < zd : z <= zd) return;
        }
    }
    uint32_t R = (uint32_t)std::max(0.0f, r), G = (uint32_t)std::max(0.0f, g), B = (uint32_t)std::max(0.0f, b), A = (uint32_t)std::max(0.0f, a);
    if (TK != TK_NONE) {
        uint32_t t;
        if (TK == TK_GENERIC) {
            t = sample_texture(d, u, v);
        } else {
            const uint8_t* bytes = (const uint8_t*)vram.data();
            auto fetch = [&](uint32_t tx, uint32_t ty) -> uint32_t {   // (as texel(), per kind)
                if (TK == TK_CT32) return vram[addr32(d.tbp, d.tbw, tx, ty)];
                if (TK == TK_CT24) return (vram[addr32(d.tbp, d.tbw, tx, ty)] & 0xFFFFFF) | ((uint32_t)(d.texa & 0xFF) << 24);
                if (TK == TK_T8) {
                    uint32_t cx, cy;
                    clut8_index(bytes[addr8(d.tbp, d.tbw, tx, ty)], cx, cy);
                    return vram[(d.cbp * 64 + addr32_off(1, cx, cy)) & 0xFFFFF];
                }
                uint32_t na = addr4(d.tbp, d.tbw, tx, ty);   // TK_T4
                return rs.pal[(bytes[na >> 1] >> ((na & 1) * 4)) & 0xF];
            };
            if (!d.linear) {
                t = fetch(wrap_tex((int)std::floor(u), d.tw, d.wms, d.minu, d.maxu), wrap_tex((int)std::floor(v), d.th, d.wmt, d.minv, d.maxv));
            } else {   // bilinear (as sample_texture)
                int iu = (int)std::floor((u - 0.5f) * 16.0f), iv = (int)std::floor((v - 0.5f) * 16.0f);
                int x0 = iu >> 4, y0 = iv >> 4;
                uint32_t fx = (uint32_t)iu & 15, fy = (uint32_t)iv & 15;
                uint32_t xa = wrap_tex(x0, d.tw, d.wms, d.minu, d.maxu), xb = wrap_tex(x0 + 1, d.tw, d.wms, d.minu, d.maxu);
                uint32_t ya = wrap_tex(y0, d.th, d.wmt, d.minv, d.maxv), yb = wrap_tex(y0 + 1, d.th, d.wmt, d.minv, d.maxv);
                uint32_t c00 = fetch(xa, ya), c10 = fetch(xb, ya), c01 = fetch(xa, yb), c11 = fetch(xb, yb);
                t = 0;
                for (int sh = 0; sh < 32; sh += 8) {
                    uint32_t top = ((c00 >> sh) & 0xFF) * (16 - fx) + ((c10 >> sh) & 0xFF) * fx;
                    uint32_t bot = ((c01 >> sh) & 0xFF) * (16 - fx) + ((c11 >> sh) & 0xFF) * fx;
                    t |= ((top * (16 - fy) + bot * fy) >> 8) << sh;
                }
            }
        }
        uint32_t tr = t & 0xFF, tg = (t >> 8) & 0xFF, tb = (t >> 16) & 0xFF, ta = t >> 24;
        switch (d.tfx) {
            case 0: R = std::min(tr * R >> 7, 255u); G = std::min(tg * G >> 7, 255u); B = std::min(tb * B >> 7, 255u); if (d.tcc) A = std::min(ta * A >> 7, 255u); break;
            case 1: R = tr; G = tg; B = tb; if (d.tcc) A = ta; break;
            default: R = std::min((tr * R >> 7) + A, 255u); G = std::min((tg * G >> 7) + A, 255u); B = std::min((tb * B >> 7) + A, 255u); if (d.tcc) A = d.tfx == 2 ? std::min(ta + A, 255u) : ta; break;
        }
    }
    if (d.fge) fog(d, f, R, G, B);
    // ---- put_pixel, CT32/CT24 frame and Z32/Z24 depth ----
    bool write_fb = true, write_z = d.zte && d.zwrite;
    uint32_t msk = d.fbmsk;
    if (d.ate) {
        bool pass = true;
        switch (d.atst) {
            case 0: pass = false; break;
            case 1: pass = true; break;
            case 2: pass = A < d.aref; break;
            case 3: pass = A <= d.aref; break;
            case 4: pass = A == d.aref; break;
            case 5: pass = A >= d.aref; break;
            case 6: pass = A > d.aref; break;
            case 7: pass = A != d.aref; break;
        }
        // AFAIL picks what a failing pixel still writes: 0 KEEP nothing, 1 FB_ONLY
        // the frame (no depth), 2 ZB_ONLY depth only, 3 RGB_ONLY the frame's colour
        // (not its alpha; 32-bit frames only, else as FB_ONLY), no depth. Games use
        // ATST = NEVER + FB_ONLY to draw without touching the depth buffer.
        if (!pass) {
            switch (d.afail) {
                case 0: return;
                case 1: write_z = false; break;
                case 2: write_fb = false; break;
                default: write_z = false; if (!false) msk |= 0xFF000000u; break;
            }
        }
    }
    if (!write_fb) {   // (ZB_ONLY)
        if (write_z) {
            if (z24) vram[za] = (vram[za] & 0xFF000000u) | (z & 0xFFFFFF);
            else vram[za] = z;
        }
        rs.pixels++;
        return;
    }
    uint32_t dst = f24 ? vram[fa] & 0xFFFFFF : vram[fa];
    if (d.abe) {
        int cs[3] = {(int)R, (int)G, (int)B}, cd[3] = {(int)(dst & 0xFF), (int)((dst >> 8) & 0xFF), (int)((dst >> 16) & 0xFF)};
        int alpha = d.sc == 0 ? (int)A : d.sc == 1 ? (int)(dst >> 24) : (int)d.fix;
        int out[3];
        for (int k = 0; k < 3; k++) {
            int Av = d.sa == 0 ? cs[k] : d.sa == 1 ? cd[k] : 0;
            int Bv = d.sb == 0 ? cs[k] : d.sb == 1 ? cd[k] : 0;
            int Dv = d.sd == 0 ? cs[k] : d.sd == 1 ? cd[k] : 0;
            out[k] = std::min(std::max(((Av - Bv) * alpha >> 7) + Dv, 0), 255);
        }
        R = out[0]; G = out[1]; B = out[2];
    }
    uint32_t col = R | (G << 8) | (B << 16) | (std::min(A, 255u) << 24);
    col = (col & ~msk) | (dst & msk);
    if (f24) vram[fa] = (vram[fa] & 0xFF000000u) | (col & 0xFFFFFF);
    else vram[fa] = col;
    if (write_z) {
        if (z24) vram[za] = (vram[za] & 0xFF000000u) | (z & 0xFFFFFF);
        else vram[za] = z;
    }
    rs.pixels++;
}


template <class Body>
void Gs::dispatch_shade(const DrawCtx& d, Raster& rs, int kind, Body&& body) {
#define MGO_SHADE_CASE(K) \
    case K: body([&](int x, int y, float r, float g, float b, float a, float u, float v, float f) { shade_fast<K>(d, rs, x, y, r, g, b, a, u, v, f); }); break;
    switch (kind) {
        MGO_SHADE_CASE(TK_NONE)
        MGO_SHADE_CASE(TK_GENERIC)
        MGO_SHADE_CASE(TK_CT32)
        MGO_SHADE_CASE(TK_CT24)
        MGO_SHADE_CASE(TK_T8)
        MGO_SHADE_CASE(TK_T4)
        default: body([&](int x, int y, float r, float g, float b, float a, float u, float v, float f) { shade(d, rs, x, y, r, g, b, a, u, v, f); }); break;
    }
#undef MGO_SHADE_CASE
}

void Gs::tex_coords(const DrawCtx& d, const Vertex& v, float& u, float& t) const {
    if (d.fst) { u = v.u; t = v.v; return; }   // FST: UV
    float q = v.q != 0.0f ? v.q : 1.0f;
    u = v.s / q * d.twf; t = v.t / q * d.thf;
}

bool Gs::tex_stq(const DrawCtx& d, const Vertex* const v[3], float S[3], float T[3], float Q[3]) const {
    bool persp = !d.fst && !(v[0]->q == v[1]->q && v[1]->q == v[2]->q);
    if (persp) {
        bool pos = true, neg = true;
        for (int i = 0; i < 3; i++) { pos = pos && v[i]->q > 0.0f; neg = neg && v[i]->q < 0.0f; }
        persp = pos || neg;
    }
    for (int i = 0; i < 3; i++) {
        if (persp) { S[i] = v[i]->s * d.twf; T[i] = v[i]->t * d.thf; Q[i] = v[i]->q; }
        else { tex_coords(d, *v[i], S[i], T[i]); Q[i] = 1.0f; }
    }
    return persp;
}

bool Gs::tex_read_runs(const GsCmd& c, Runs& us, Runs& vs) const {
    const DrawCtx& d = c.ctx();
    if (!d.tme) return false;
    float umin = 0, umax = 0, vmin = 0, vmax = 0;
    int nv = c.kind == 2 ? 3 : c.kind == 1 ? 2 : 1;
    for (int i = 0; i < nv; i++) {
        float u, t;
        tex_coords(d, c.vtx(i), u, t);
        if (i == 0) { umin = umax = u; vmin = vmax = t; }
        else { umin = std::min(umin, u); umax = std::max(umax, u); vmin = std::min(vmin, t); vmax = std::max(vmax, t); }
    }
    // Sampled coordinates stay within the vertices' range (also with perspective, for
    // Q of one sign); 1/64 texel covers float rounding.
    const float m = 1.0f / 64;
    int iu0 = (int)std::floor(umin - m), iu1 = (int)std::floor(umax + m), iv0 = (int)std::floor(vmin - m), iv1 = (int)std::floor(vmax + m);
    if (c.kind == 1) {
        // A sprite samples at its pixels' top-left corners (draw_sprite / the shader:
        // u0 + (u1 - u0) * fx), so only the first to the last pixel's coordinates are
        // read, not the far vertex. The first pixel of an aligned sprite samples u0 / v0
        // exactly (fx = 0), and an exact integer needs no margin below it; the others keep
        // 1/64 texel for rounding. (The thermal-goggle passes draw bilinear 8x2 sprites
        // reading a 32-bit buffer as 8-bit at v 4.5..5.5: from the vertices (v up to 6.5)
        // each row of them seemed to read the previous row's column, ~1,300 GPU segments
        // a frame.)
        const Vertex& a = c.vtx(0);
        const Vertex& b = c.vtx(1);
        int x0 = a.x - d.ofx16, y0 = a.y - d.ofy16, x1 = b.x - d.ofx16, y1 = b.y - d.ofy16;
        float u0, v0, u1, v1;
        tex_coords(d, a, u0, v0);
        tex_coords(d, b, u1, v1);
        if (x0 > x1) { std::swap(x0, x1); std::swap(u0, u1); }
        if (y0 > y1) { std::swap(y0, y1); std::swap(v0, v1); }
        int px0 = (x0 + 15) >> 4, px1 = (x1 + 15) >> 4, py0 = (y0 + 15) >> 4, py1 = (y1 + 15) >> 4;
        if (px0 < px1 && py0 < py1) {
            float dx = (float)(x1 - x0) / 16.0f, dy = (float)(y1 - y0) / 16.0f;
            auto at = [](float c0, float c1, int p, int p0_16, float dd) { float f = dd > 0 ? ((float)p - p0_16 / 16.0f) / dd : 0.0f; return c0 + (c1 - c0) * f; };
            float ua = at(u0, u1, px0, x0, dx), ub = at(u0, u1, px1 - 1, x0, dx);
            float va = at(v0, v1, py0, y0, dy), vb = at(v0, v1, py1 - 1, y0, dy);
            // (bilinear: the texel at floor(t - 0.5) and the next one)
            float h = d.linear ? 0.5f : 0.0f;
            int e = d.linear ? 1 : 0;
            auto lo = [&](float t) { t -= h; return t == std::floor(t) ? (int)t : (int)std::floor(t - m); };
            iu0 = lo(std::min(ua, ub)); iu1 = (int)std::floor(std::max(ua, ub) - h + m) + e;
            iv0 = lo(std::min(va, vb)); iv1 = (int)std::floor(std::max(va, vb) - h + m) + e;
        }
    }
    if (d.linear && c.kind != 1) {   // (bilinear reads the texel at floor(u - 0.5) and the next one)
        iu0 = (int)std::floor(umin - 0.5f - m); iu1 = (int)std::floor(umax - 0.5f + m) + 1;
        iv0 = (int)std::floor(vmin - 0.5f - m); iv1 = (int)std::floor(vmax - 0.5f + m) + 1;
    }
    auto span = [](int c0, int c1, uint32_t size, uint32_t mode, uint32_t mn, uint32_t mx, Runs& out) {
        out.clear();
        if (mode == 0 && (c0 < 0 || c1 >= (int)size)) { out.push_back({0, size - 1}); return; }
        if (c1 - c0 > 2048) { out.push_back({0, mode == 3 ? 1023u : size - 1}); return; }
        uint64_t seen[2048 / 64] = {};   // (texture sizes are at most 1024; wrapped values stay below)
        uint32_t lo = ~0u, hi = 0;
        for (int k = c0; k <= c1; k++) {
            uint32_t t = std::min<uint32_t>(wrap_tex(k, size, mode, mn, mx), 2047);
            seen[t >> 6] |= 1ull << (t & 63);
            lo = std::min(lo, t); hi = std::max(hi, t);
        }
        for (uint32_t x = lo; x <= hi; x++) {
            if (!((seen[x >> 6] >> (x & 63)) & 1)) continue;
            if (!out.empty() && x == out.back().second + 1) out.back().second = x;
            else out.push_back({x, x});
        }
    };
    span(iu0, iu1, d.tw, d.wms, d.minu, d.maxu, us);
    span(iv0, iv1, d.th, d.wmt, d.minv, d.maxv, vs);
    return true;
}

void Gs::draw_point(const DrawCtx& d, Raster& rs, const Vertex& v) {
    int x = (v.x - d.ofx16) >> 4, y = (v.y - d.ofy16) >> 4;
    if (!owns_row(rs, y)) return;
    float u, t;
    tex_coords(d, v, u, t);
    rs.z = v.z;
    dispatch_shade(d, rs, pick_shade(d, rs), [&](auto sh) { sh(x, y, (float)v.r, (float)v.g, (float)v.b, (float)v.a, u, t, (float)v.f); });
}

void Gs::draw_sprite(const DrawCtx& d, Raster& rs, const Vertex& a, const Vertex& b) {
    if (rs.band == 0) sprites_drawn++;
    int x0 = a.x - d.ofx16, y0 = a.y - d.ofy16, x1 = b.x - d.ofx16, y1 = b.y - d.ofy16;   // 12.4 window coordinates
    if (rs.band == 0 && prim_log && prim_logged < prim_log) {
        prim_logged++;
        std::printf("spr path%u prog 0x%X prim 0x%03X  (%.1f,%.1f)-(%.1f,%.1f) z%u\n", d.dbg_path, d.dbg_prog, d.prim & 0x7FF,
                    x0 / 16.0, y0 / 16.0, x1 / 16.0, y1 / 16.0, b.z);
    }
    float u0, v0, u1, v1;
    tex_coords(d, a, u0, v0);
    tex_coords(d, b, u1, v1);
    if (x0 > x1) { std::swap(x0, x1); std::swap(u0, u1); }
    if (y0 > y1) { std::swap(y0, y1); std::swap(v0, v1); }
    int px0 = (x0 + 15) >> 4, px1 = (x1 + 15) >> 4, py0 = (y0 + 15) >> 4, py1 = (y1 + 15) >> 4;   // [start, end)
    px0 = std::max(px0, 0); py0 = std::max(py0, 0); px1 = std::min(px1, 2048); py1 = std::min(py1, 2048);
    px0 = std::max(px0, d.scax0); py0 = std::max(py0, d.scay0); px1 = std::min(px1, d.scax1 + 1); py1 = std::min(py1, d.scay1 + 1);   // (scissor)
    float dx = (float)(x1 - x0) / 16.0f, dy = (float)(y1 - y0) / 16.0f;
    if (px0 >= px1 || py0 >= py1) return;
    dispatch_shade(d, rs, pick_shade(d, rs), [&](auto sh) {
        for (int y = py0; y < py1; y++) {
            if (!owns_row(rs, y)) { y |= 7; continue; }   // skip the rest of another worker's band
            float fy = dy > 0 ? ((float)y - y0 / 16.0f) / dy : 0.0f;
            for (int x = px0; x < px1; x++) {
                float fx = dx > 0 ? ((float)x - x0 / 16.0f) / dx : 0.0f;
                rs.z = b.z;
                sh(x, y, (float)b.r, (float)b.g, (float)b.b, (float)b.a, u0 + (u1 - u0) * fx, v0 + (v1 - v0) * fy, (float)b.f);
            }
        }
    });
}

void Gs::draw_triangle(const DrawCtx& d, Raster& rs, const Vertex& a, const Vertex& b, const Vertex& c) {
    if (rs.band == 0) triangles_drawn++;
    float ox = (float)d.ofx16 / 16.0f, oy = (float)d.ofy16 / 16.0f;
    const Vertex* v[3] = {&a, &b, &c};
    float X[3], Y[3], U[3], T[3];
    for (int i = 0; i < 3; i++) { X[i] = v[i]->x / 16.0f - ox; Y[i] = v[i]->y / 16.0f - oy; }
    if (rs.band == 0 && prim_log && prim_logged < prim_log) {
        prim_logged++;
        std::printf("tri run%llu path%u prog 0x%X prim 0x%03X  (%.1f,%.1f z%u) (%.1f,%.1f z%u) (%.1f,%.1f z%u)\n",
                    (unsigned long long)d.dbg_run, d.dbg_path, d.dbg_prog,
                    d.prim & 0x7FF, X[0], Y[0], v[0]->z, X[1], Y[1], v[1]->z, X[2], Y[2], v[2]->z);
    }
    float area = (X[1] - X[0]) * (Y[2] - Y[0]) - (X[2] - X[0]) * (Y[1] - Y[0]);
    if (std::fabs(area) < 1e-6f) return;
    int minx = std::max(0, (int)std::floor(std::min({X[0], X[1], X[2]}))), maxx = std::min(2047, (int)std::ceil(std::max({X[0], X[1], X[2]})));
    int miny = std::max(0, (int)std::floor(std::min({Y[0], Y[1], Y[2]}))), maxy = std::min(2047, (int)std::ceil(std::max({Y[0], Y[1], Y[2]})));
    bool gouraud = d.gouraud;
    // Edge functions: w0 = E0 / area with E0 = A0*px + B0*py + C0 (and the same for
    // w1); stepping one pixel right adds A, so the loop has no division. Sums in
    // double keep the error far below a pixel even for large coordinates.
    double A0 = (double)Y[1] - Y[2], B0 = (double)X[2] - X[1], C0 = (double)X[1] * Y[2] - (double)X[2] * Y[1];
    double A1 = (double)Y[2] - Y[0], B1 = (double)X[0] - X[2], C1 = (double)X[2] * Y[0] - (double)X[0] * Y[2];
    double A2 = (double)Y[0] - Y[1], B2 = (double)X[1] - X[0], C2 = (double)X[0] * Y[1] - (double)X[1] * Y[0];
    // Pixels are sampled at their integer coordinates (x, y), not at (x + 0.5, y + 0.5):
    // the GS covers rows ceil(top) .. ceil(bottom) - 1, as for sprites. (Sampling at the
    // centre shifted triangles half a pixel up-left of sprites: MGS3's timer box, a band
    // of sprites between gradient triangles, had a one-row gap under its top gradient.)
    // Coverage is decided on the exact edge values (12.4 coordinates and integer pixel
    // positions make every term an exact multiple of 1/256 in double) with a top-left
    // rule: a sample point exactly on an edge belongs to the triangle for which that edge is a
    // left or top edge, so two triangles sharing an edge draw each pixel on it exactly
    // once (testing rounded float weights could drop it from both, or draw it twice).
    // The edges are oriented so the interior is positive; the rule becomes a bias of
    // +-1/512 per edge, so the test is three additions and compares.
    const double area2 = C0 + C1 + C2;   // twice the signed area (exact)
    if (area2 == 0) return;
    if (area2 < 0) { A0 = -A0; B0 = -B0; C0 = -C0; A1 = -A1; B1 = -B1; C1 = -C1; A2 = -A2; B2 = -B2; C2 = -C2; }
    const double inv_area = 1.0 / std::fabs(area2);
    auto bias = [](double A, double B) { return A > 0 || (A == 0 && B > 0) ? 1.0 / 512 : -1.0 / 512; };
    const double k0 = bias(A0, B0), k1 = bias(A1, B1), k2 = bias(A2, B2);
    // Only pixels inside the scissor can be written (put_pixel rejects the rest
    // before any effect). Rows outside it are skipped outright; on a row, the edge
    // sums still start at minx and are stepped across the clipped part, so every
    // drawn pixel gets bit-for-bit the same weights as before.
    const int ys = std::max(miny, d.scay0), ye = std::min(maxy, d.scay1);
    const int xs = std::max(minx, d.scax0), xe = std::min(maxx, d.scax1);
    if (xs > xe || ys > ye) return;
    if (rs.nbands > 1) {   // none of this worker's rows: done before any per-vertex work
        int g = ys >> 3, k = ((rs.band - g % rs.nbands) + rs.nbands) % rs.nbands;
        if (std::max(ys, (g + k) * 8) > ye) return;
    }
    float Q[3];
    const bool persp = tex_stq(d, v, U, T, Q);
    dispatch_shade(d, rs, pick_shade(d, rs), [&](auto sh) {
    for (int y = ys; y <= ye; y++) {
        if (!owns_row(rs, y)) { y |= 7; continue; }   // skip the rest of another worker's band
        double py = y;   // (the GS samples at the pixel's integer coordinates, as for sprites)
        double e0 = A0 * minx + B0 * py + C0 + k0, e1 = A1 * minx + B1 * py + C1 + k1, e2 = A2 * minx + B2 * py + C2 + k2;
        for (int x = minx; x < xs; x++) { e0 += A0; e1 += A1; e2 += A2; }
        for (int x = xs; x <= xe; x++, e0 += A0, e1 += A1, e2 += A2) {
            if (!(e0 > 0) || !(e1 > 0) || !(e2 > 0)) continue;
            float w0 = (float)((e0 - k0) * inv_area), w1 = (float)((e1 - k1) * inv_area);
            float w2 = 1.0f - w0 - w1;
            float r, g, bb, al;
            if (gouraud) {
                r = w0 * a.r + w1 * b.r + w2 * c.r; g = w0 * a.g + w1 * b.g + w2 * c.g;
                bb = w0 * a.b + w1 * b.b + w2 * c.b; al = w0 * a.a + w1 * b.a + w2 * c.a;
            } else { r = (float)c.r; g = (float)c.g; bb = (float)c.b; al = (float)c.a; }
            // Depth relative to vertex c's integer depth (as the GPU renderer): exact for
            // constant depth. (w0*za + w1*zb + w2*zc with weights summing to 1 - epsilon
            // dropped a constant depth by 1, failing GEQUAL against an equal depth: the
            // dashed HUD bars.)
            {
                float zf = w0 * (float)((int64_t)a.z - (int64_t)c.z) + w1 * (float)((int64_t)b.z - (int64_t)c.z);
                int64_t fl = (int64_t)zf;
                if ((float)fl > zf) fl--;   // floor
                int64_t zi = (int64_t)c.z + fl;
                rs.z = (uint32_t)std::clamp<int64_t>(zi, 0, 4294967295LL);
            }
            float uu = w0 * U[0] + w1 * U[1] + w2 * U[2], tt = w0 * T[0] + w1 * T[1] + w2 * T[2];
            if (persp) { float iq = 1.0f / (w0 * Q[0] + w1 * Q[1] + w2 * Q[2]); uu *= iq; tt *= iq; }
            // Fog: interpolated across the triangle whatever the shading mode.
            float ff = d.fge ? w0 * (float)a.f + w1 * (float)b.f + w2 * (float)c.f : 255.0f;
            sh(x, y, r, g, bb, al, uu, tt, ff);
        }
    }
    });
}

// ---------------------------------------------------------------------------
// Output

namespace {
uint32_t crc_table[256];
uint32_t crc32(const uint8_t* d, size_t n, uint32_t c = 0) {
    if (!crc_table[1])
        for (uint32_t i = 0; i < 256; i++) { uint32_t k = i; for (int j = 0; j < 8; j++) k = (k & 1) ? 0xEDB88320u ^ (k >> 1) : k >> 1; crc_table[i] = k; }
    c = ~c;
    for (size_t i = 0; i < n; i++) c = crc_table[(c ^ d[i]) & 0xFF] ^ (c >> 8);
    return ~c;
}
void put_be32(std::vector<uint8_t>& v, uint32_t x) { for (int i = 3; i >= 0; i--) v.push_back((uint8_t)(x >> (i * 8))); }
void chunk(std::vector<uint8_t>& out, const char* type, const std::vector<uint8_t>& data) {
    put_be32(out, (uint32_t)data.size());
    std::vector<uint8_t> td(type, type + 4);
    td.insert(td.end(), data.begin(), data.end());
    out.insert(out.end(), td.begin(), td.end());
    put_be32(out, crc32(td.data(), td.size()));
}
}  // namespace

// RGB PNG with stored (uncompressed) deflate blocks.
bool write_png(const std::string& path, uint32_t w, uint32_t h, const std::vector<uint8_t>& rgb) {
    std::vector<uint8_t> raw;
    raw.reserve((size_t)(w * 3 + 1) * h);
    for (uint32_t y = 0; y < h; y++) { raw.push_back(0); raw.insert(raw.end(), rgb.begin() + (size_t)y * w * 3, rgb.begin() + (size_t)(y + 1) * w * 3); }
    std::vector<uint8_t> z = {0x78, 0x01};
    for (size_t off = 0; off < raw.size() || off == 0; off += 65535) {
        size_t n = std::min<size_t>(65535, raw.size() - off);
        z.push_back(off + n >= raw.size() ? 1 : 0);
        z.push_back((uint8_t)n); z.push_back((uint8_t)(n >> 8)); z.push_back((uint8_t)~n); z.push_back((uint8_t)(~n >> 8));
        z.insert(z.end(), raw.begin() + (long)off, raw.begin() + (long)(off + n));
        if (raw.empty()) break;
    }
    uint32_t s1 = 1, s2 = 0;
    for (uint8_t b : raw) { s1 = (s1 + b) % 65521; s2 = (s2 + s1) % 65521; }
    put_be32(z, (s2 << 16) | s1);
    std::vector<uint8_t> out = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
    std::vector<uint8_t> ihdr;
    put_be32(ihdr, w); put_be32(ihdr, h);
    ihdr.insert(ihdr.end(), {8, 2, 0, 0, 0});
    chunk(out, "IHDR", ihdr);
    chunk(out, "IDAT", z);
    chunk(out, "IEND", {});
    FILE* f = std::fopen(path.c_str(), "wb");
    if (!f) return false;
    std::fwrite(out.data(), 1, out.size(), f);
    std::fclose(f);
    return true;
}

// The frame the display circuits show: read circuit 1 (or 2) through DISPFB/DISPLAY.
// The displayed frame (DISPFB/DISPLAY of the enabled read circuit) as 0x00BBGGRR pixels.
bool Gs::present_gpu(void* hwnd, int cw, int ch, const uint32_t* overlay, int ow, int oh, int ox, int oy) const {
    if (gpu_mode != 1) return false;
    bool en1 = priv[0] & 1;   // (the same read circuit and area as display_frame)
    uint64_t dispfb = en1 ? priv[7] : priv[9], display = en1 ? priv[8] : priv[10];
    uint32_t fbw = (dispfb >> 9) & 0x3F;
    uint32_t magh = ((display >> 23) & 0xF) + 1, dw = ((display >> 32) & 0xFFF) + 1, dh = ((display >> 44) & 0x7FF) + 1;
    uint32_t disp[7] = {(uint32_t)(dispfb & 0x1FF) * 32, fbw, (uint32_t)(dispfb >> 15) & 0x1F, (uint32_t)(dispfb >> 32) & 0x7FF,
                        (uint32_t)(dispfb >> 43) & 0x7FF, std::max(1u, std::min(dw / magh, fbw ? fbw * 64 : 640)),
                        std::max(1u, std::min(dh, 1024u))};
    gpu_drain();
    return gs_gpu_present(*gpu, hwnd, disp, cw, ch, overlay, ow, oh, ox, oy);
}

bool Gs::snapshot_gpu(void* hwnd, int slot) const {
    if (gpu_mode != 1) return false;
    bool en1 = priv[0] & 1;   // (as present_gpu)
    uint64_t dispfb = en1 ? priv[7] : priv[9], display = en1 ? priv[8] : priv[10];
    uint32_t fbw = (dispfb >> 9) & 0x3F;
    uint32_t magh = ((display >> 23) & 0xF) + 1, dw = ((display >> 32) & 0xFFF) + 1, dh = ((display >> 44) & 0x7FF) + 1;
    uint32_t disp[7] = {(uint32_t)(dispfb & 0x1FF) * 32, fbw, (uint32_t)(dispfb >> 15) & 0x1F, (uint32_t)(dispfb >> 32) & 0x7FF,
                        (uint32_t)(dispfb >> 43) & 0x7FF, std::max(1u, std::min(dw / magh, fbw ? fbw * 64 : 640)),
                        std::max(1u, std::min(dh, 1024u))};
    if (gif_async && !cap) {   // queued behind the GIF data so far: the GIF thread makes it a command there
        snap_hwnd = hwnd;
        snapshot_cmd(disp, slot);
        slot_seq[slot % 3] = ++snaps_queued;
        return !snap_failed.load();
    }
    if (threaded) {   // a command in the worker's stream: it runs at this point of the drawing
        flush_stage();
        snap_hwnd = hwnd;
        GsCmd& c = ring_slot();
        c.kind = 6; c.excl = false;
        c.bb = (uint64_t)disp[0] | (uint64_t)disp[1] << 32;
        c.pos = (uint64_t)disp[2] | (uint64_t)disp[3] << 32;
        c.rr = (uint64_t)disp[4] | (uint64_t)disp[5] << 32;
        c.dir = disp[6] | (uint32_t)slot << 16;
        ring_commit();
        gs_publish();
        slot_seq[slot % 3] = ++snaps_queued;
        return !snap_failed.load();
    }
    gpu_drain();
    return gs_gpu_snapshot(*gpu, hwnd, disp, slot);
}

bool Gs::show_gpu(void* hwnd, int cw, int ch, int slot, const uint32_t* overlay, int ow, int oh, int ox, int oy) const {
    if (gpu_mode != 1) return false;
    if (threaded) {   // only until the worker ran this slot's snapshot (normally long done)
        gs_publish();
        while (snaps_done.load(std::memory_order_acquire) < slot_seq[slot % 3]) std::this_thread::yield();
    } else {
        gpu_drain();
    }
    return gs_gpu_show(*gpu, hwnd, cw, ch, slot, overlay, ow, oh, ox, oy);
}

void Gs::display_frame(std::vector<uint32_t>& out, uint32_t& w, uint32_t& h) const {
    bool en1 = priv[0] & 1;
    uint64_t dispfb = en1 ? priv[7] : priv[9], display = en1 ? priv[8] : priv[10];
    uint32_t fbp = (dispfb & 0x1FF) * 32, fbw = (dispfb >> 9) & 0x3F, psm = (dispfb >> 15) & 0x1F;
    uint32_t dbx = (dispfb >> 32) & 0x7FF, dby = (dispfb >> 43) & 0x7FF;
    uint32_t magh = ((display >> 23) & 0xF) + 1, dw = ((display >> 32) & 0xFFF) + 1, dh = ((display >> 44) & 0x7FF) + 1;
    w = std::max(1u, std::min(dw / magh, fbw ? fbw * 64 : 640));
    h = std::max(1u, std::min(dh, 1024u));
    if (gpu_mode == 1) {   // only the displayed buffer comes back from the GPU (every frame)
        gpu_drain();
        PageSpan s = page_span(fbp, fbw, psm, dbx + w, dby + h);
        gs_gpu_flush_pages(*gpu, const_cast<uint32_t*>(vram.data()), s.first, s.count + 1);
        hazard_reset();
    } else {
        gs_sync();
    }
    out.resize((size_t)w * h);
    bool c16 = psm == 0x02 || psm == 0x0A;
    uint32_t rpsm = c16 ? psm : (psm == 1 ? 1 : 0);
    for (uint32_t y = 0; y < h; y++)
        for (uint32_t x = 0; x < w; x++) {
            uint32_t c = read_pixel(fbp, fbw, rpsm, dbx + x, dby + y);
            if (c16) c = c16to32(c);
            out[(size_t)y * w + x] = c & 0xFFFFFF;
        }
}

bool Gs::screenshot(const std::string& path) const {
    std::vector<uint32_t> px;
    uint32_t w = 0, h = 0;
    display_frame(px, w, h);
    if (gpu_mode == 1 && gs_gpu_scale(*gpu) > 1) {   // scaled: every plane, interleaved (as gs_display.comp)
        const uint32_t S = gs_gpu_scale(*gpu);
        std::vector<uint32_t> big((size_t)w * S * h * S), plane(vram.size());
        std::vector<uint32_t>& mem = const_cast<std::vector<uint32_t>&>(vram);
        for (uint32_t p = 0; p < S * S; p++) {
            gs_gpu_read_plane(*gpu, p, plane.data());
            mem.swap(plane);   // (read_pixel reads `vram`; plane 0 = the native memory, put back below)
            std::vector<uint32_t> one;
            uint32_t w2 = 0, h2 = 0;
            bool en1 = priv[0] & 1;
            uint64_t dispfb = en1 ? priv[7] : priv[9];
            uint32_t fbp = (dispfb & 0x1FF) * 32, fbw = (dispfb >> 9) & 0x3F, psm = (dispfb >> 15) & 0x1F;
            uint32_t dbx = (dispfb >> 32) & 0x7FF, dby = (dispfb >> 43) & 0x7FF;
            bool c16 = psm == 0x02 || psm == 0x0A;
            uint32_t rpsm = c16 ? psm : (psm == 1 ? 1 : 0);
            (void)w2; (void)h2; (void)one;
            for (uint32_t y = 0; y < h; y++)
                for (uint32_t x = 0; x < w; x++) {
                    uint32_t c = read_pixel(fbp, fbw, rpsm, dbx + x, dby + y);
                    if (c16) c = c16to32(c);
                    big[(size_t)(y * S + p / S) * (w * S) + x * S + p % S] = c & 0xFFFFFF;
                }
            mem.swap(plane);
        }
        px.swap(big);
        w *= S; h *= S;
    }
    std::vector<uint8_t> rgb((size_t)w * h * 3);
    for (size_t k = 0; k < px.size(); k++) {
        rgb[k * 3] = px[k] & 0xFF; rgb[k * 3 + 1] = (px[k] >> 8) & 0xFF; rgb[k * 3 + 2] = (px[k] >> 16) & 0xFF;
    }
    return write_png(path, w, h, rgb);
}

// All 4 MB viewed as a 1024 x 1024 PSMCT32 buffer (debugging: where things are).
bool Gs::vram_png(const std::string& path) const {
    gs_sync();
    const uint32_t w = 1024, h = 1024;
    std::vector<uint8_t> rgb((size_t)w * h * 3);
    for (uint32_t y = 0; y < h; y++)
        for (uint32_t x = 0; x < w; x++) {
            uint32_t c = read_pixel(0, 16, PSMCT32, x, y);
            uint8_t* p = &rgb[((size_t)y * w + x) * 3];
            p[0] = c & 0xFF; p[1] = (c >> 8) & 0xFF; p[2] = (c >> 16) & 0xFF;
        }
    return write_png(path, w, h, rgb);
}
