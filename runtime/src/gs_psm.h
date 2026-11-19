// GS pixel storage formats (PSM) shared by the rasterizer and the drawing workers.
#pragma once
#include <cstdint>

constexpr uint32_t PSMCT32 = 0x00, PSMCT24 = 0x01, PSMCT16 = 0x02, PSMCT16S = 0x0A, PSMT8 = 0x13, PSMT4 = 0x14,
                   PSMT8H = 0x1B, PSMT4HL = 0x24, PSMT4HH = 0x2C, PSMZ32 = 0x30, PSMZ24 = 0x31, PSMZ16 = 0x32, PSMZ16S = 0x3A;

// Bits per pixel of image transfer data (host <-> local). PSMT8H / PSMT4HL / PSMT4HH
// are stored in the top bits of 32-bit words but transferred as 8 / 4 bits per
// pixel (MGS3 uploads its HUD item icons as PSMT4HH this way).
inline uint32_t trx_bits_per_pixel(uint32_t psm) {
    switch (psm) {
        case PSMCT32: case PSMZ32: return 32;
        case PSMT8H: return 8;
        case PSMT4HL: case PSMT4HH: return 4;
        case PSMCT24: case PSMZ24: return 24;
        case PSMCT16: case PSMCT16S: case PSMZ16: case PSMZ16S: return 16;
        case PSMT8: return 8;
        case PSMT4: return 4;
        default: return 32;
    }
}
