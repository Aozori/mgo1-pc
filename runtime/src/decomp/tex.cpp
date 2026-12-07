// The texture registry (0x00127710-0x00128A98): the textures the game has loaded (resource
// kind 3: a header, its images, the pixels and the CLUT), each with a 0x360-byte record that
// holds its place in VRAM and two ready-made sets of GS transfers (one per frame) that upload
// it. Textures with header flag 2 share the dynamic part of VRAM, placed one after the other
// from 0x80000; the others go at block 0x2000. See docs/DECOMP.md.
#include "tex.h"
#include "mem.h"

namespace decomp {
namespace {

constexpr uint32_t TEX_COUNT = 0x0023A700;    // records in the list
constexpr uint32_t TEX_CURSOR = 0x0023A708;   // next free address of the dynamic VRAM (bytes / 4)
constexpr uint32_t TEX_FRAME = 0x0023AFD0;    // which upload set is in use
constexpr uint32_t TEX_MASK = 0x0026D1B8;     // (a 64-bit constant: the TEX0 bits kept)
constexpr uint32_t TEX_LAST = 0x002CF6D8;     // id of the texture added last
constexpr uint32_t TEX_LIST = 0x002CF6E0;     // the records (pointers)
constexpr uint32_t MEMSET = 0x001EE358;
constexpr uint32_t STUB = 0x00100B68;         // (returns 0: a debug report left empty)

// A record.
enum : uint32_t {
    R_UPLOADS = 0x000,  // two sets of 0x190 bytes: three image transfers, then a DMA end tag
    R_CLUT = 0x174,     // (in a set: where its CLUT transfer reads from)
    R_TEX0 = 0x320,     // the TEX0 base for the images (64-bit)
    R_ID = 0x328,
    R_VRAM = 0x32C,     // first VRAM block
    R_VRAM_END = 0x330,
    R_HEADER = 0x334,
    R_IMAGES = 0x338,   // 0xA0 bytes each
    R_PIXELS = 0x33C,
    R_PALETTE = 0x340,
    R_ALT_PALETTE = 0x344,
    R_SIZE = 0x348,
    R_34C = 0x34C,
    R_BYTES = 0x360,
    SET_BYTES = 0x190,
};
// The header (the resource's data).
enum : uint32_t {
    H_PIXEL_BLOCKS = 0x04,  // pixels, in 256-byte VRAM blocks
    H_CLUT_BLOCKS = 0x0C,
    H_IMAGES = 0x10,
    H_FLAGS = 0x14,         // 2: dynamic VRAM; 4: no other CLUT
    H_PIXEL_OFF = 0x18,
    H_CLUT_OFF = 0x1C,
    H_IMAGE0 = 0x20,
    F_DYNAMIC = 2,
    F_OWN_CLUT = 4,
};
// An image.
enum : uint32_t {
    I_TEXTURE = 0x14,  // the texture's id (bit 31: in dynamic VRAM)
    I_NAME = 0x10,
    I_POS = 0x1C,      // blocks from the texture's start: low 14 bits and bits 16-29
    I_TEX0 = 0x40,
    I_TEX0_2 = 0x50,
    I_BYTES = 0xA0,
};

uint64_t sx(uint32_t v) { return (uint64_t)(int64_t)(int32_t)v; }
// A register / 64, rounded toward zero (the game's `addiu +0x3F` when negative, then `sra 6`).
int32_t div64(uint64_t r) {
    uint32_t x = (uint32_t)r;
    if ((int64_t)r < 0) x += 0x3F;
    return (int32_t)x >> 6;
}
uint32_t rec_at(Ctx& ctx, int32_t i) { return ctx.u32(TEX_LIST + (uint32_t)i * 4); }
uint32_t flags_of(Ctx& ctx, uint32_t rec) { return ctx.u32(ctx.u32(rec + R_HEADER) + H_FLAGS); }

}  // namespace

// The GS packet that uploads an image (0x80 bytes: BITBLTBUF, TRXPOS, TRXREG, TRXDIR, then
// the IMAGE GIF tag, a DMA ref tag to the pixels and the VIF DIRECT for them). wx and hy:
// width / height in the low 16 bits, x / y above. Returns the end of the packet.
uint32_t Gs_ImageUpload(Ctx& ctx, uint32_t p, uint64_t psm, uint64_t wx, uint64_t hy, uint64_t dbp,
                        uint64_t dbw, uint64_t src) {
    const int32_t x = (int32_t)wx >> 16, y = (int32_t)hy >> 16;
    const uint64_t w = wx & 0xFFFF, h = hy & 0xFFFF;
    const int32_t pixels = (int32_t)((uint32_t)w * (uint32_t)h);
    int32_t per_qw = 4;   // pixels in a quadword
    if (psm < 0x2D) {
        switch ((uint32_t)psm) {
        case 0x02: case 0x0A: per_qw = 8; break;               // 16-bit
        case 0x13: case 0x1B: per_qw = 16; break;              // 8-bit
        case 0x14: case 0x24: case 0x2C: per_qw = 32; break;   // 4-bit
        default: break;
        }
    }
    const int32_t qw = pixels / per_qw;
    const int32_t bp = div64(dbp), bw = div64(dbw);
    ctx.w32(p + 0x74, (uint32_t)src);
    ctx.w32(p + 0x04, 0);
    ctx.w32(p + 0x08, 0);
    ctx.w64(p + 0x50, 0);   // TRXDIR: host to local
    ctx.w64(p + 0x68, 0);
    ctx.w32(p + 0x78, 0);
    ctx.w64(p + 0x20, ((uint64_t)(uint32_t)bp << 32) | ((uint64_t)(uint32_t)bw << 48) | (psm << 56));
    ctx.w32(p + 0x00, 0x10000006);   // DMA cnt, 6 quadwords
    ctx.w32(p + 0x0C, 0x50000006);   // VIF DIRECT, 6 quadwords
    ctx.w64(p + 0x10, 0x1000000000000004ull);   // GIF tag: 4 A+D
    ctx.w64(p + 0x30, ((uint64_t)(uint32_t)x << 32) | ((uint64_t)(uint32_t)y << 48));
    ctx.w64(p + 0x28, 0x50);
    ctx.w64(p + 0x40, w | (h << 32));
    ctx.w64(p + 0x38, 0x51);
    ctx.w64(p + 0x60, (sx((uint32_t)qw) | 0x8000) | (1ull << 59));   // GIF tag: IMAGE, EOP
    ctx.w32(p + 0x70, (uint32_t)qw | 0x30000000);                    // DMA ref
    ctx.w64(p + 0x48, 0x52);
    ctx.w64(p + 0x18, 0xE);
    ctx.w64(p + 0x58, 0x53);
    ctx.w32(p + 0x7C, qw ? (uint32_t)qw | 0x50000000 : 0);
    return p + 0x80;
}

// The GS packet that copies a rectangle within VRAM (0x60 bytes). stack: SPSM, SSAX, SSAY,
// width, height, DIR (the caller's stack arguments). Returns the end of the packet.
uint32_t Gs_VramCopy(Ctx& ctx, uint32_t p, uint64_t dbp, uint64_t dbw, uint64_t dpsm, uint64_t dx,
                     uint64_t dy, uint64_t sbp, uint64_t sbw, const uint64_t stack[6]) {
    ctx.w32(p + 0x04, 0);
    ctx.w32(p + 0x08, 0);
    ctx.w64(p + 0x20, sx((uint32_t)div64(sbp)) | (dpsm << 56) | ((uint64_t)(uint32_t)div64(dbp) << 32) |
                          (stack[0] << 24) | (sx((uint32_t)div64(sbw)) << 16) |
                          ((uint64_t)(uint32_t)div64(dbw) << 48));
    ctx.w64(p + 0x30, stack[1] | (stack[5] << 59) | (dx << 32) | (stack[2] << 16) | (dy << 48));
    ctx.w64(p + 0x40, stack[3] | (stack[4] << 32));
    ctx.w32(p + 0x00, 0x10000005);
    ctx.w32(p + 0x0C, 0x50000005);
    ctx.w64(p + 0x10, (1ull << 60) | 0x8004);
    ctx.w64(p + 0x18, 0xE);
    ctx.w64(p + 0x50, 2);   // TRXDIR: local to local
    ctx.w64(p + 0x28, 0x50);
    ctx.w64(p + 0x38, 0x51);
    ctx.w64(p + 0x48, 0x52);
    ctx.w64(p + 0x58, 0x53);
    return p + 0x60;
}

// An image's TEX0 words: the texture's base plus the image's offset; and its texture's id.
void Tex_PatchImage(Ctx& ctx, uint64_t id, uint32_t img, uint64_t base, uint64_t dynamic) {
    const int32_t pos = ctx.s32(img + I_POS);
    const uint64_t keep = ctx.u64(TEX_MASK);
    const uint64_t hi = (uint64_t)((pos >> 16) & 0x3FFF) << 37;
    const uint64_t t0 = ctx.u64(img + I_TEX0), t1 = ctx.u64(img + I_TEX0_2);
    ctx.w64(img + I_TEX0, ((t0 & keep) | hi) + base);
    ctx.w64(img + I_TEX0_2, ((t1 & keep) | hi | (uint64_t)(pos & 0x3FFF)) + base);
    ctx.w32(img + I_TEXTURE, dynamic ? (uint32_t)id | 0x80000000 : (uint32_t)id);
}

// The two upload sets of a texture at VRAM block base: the pixels in two transfers (VRAM pages
// of 0x7FF blocks at most), then the CLUT. Returns the end of the third transfer.
uint32_t Tex_BuildUploads(Ctx& ctx, uint32_t p, uint64_t base, uint64_t n, uint64_t src, uint64_t m,
                          uint64_t clut) {
    Frame f(ctx, 0x50);
    const uint64_t blocks = (int64_t)n < 0xFFF ? n : 0xFFE;
    uint64_t first, rest;
    if ((int64_t)blocks < 0x800) {
        first = blocks;
        rest = 0;
    } else {
        first = 0x7FF;
        rest = sx((uint32_t)blocks - 0x7FF);
    }
    const uint32_t b = (uint32_t)base;
    Gs_ImageUpload(ctx, p, 0, 0x40, first, sx(b << 6), 0x40, src);
    Gs_ImageUpload(ctx, p + 0x80, 0, 0x40, rest | ((first & 0x1F) << 16),
                   sx((b + ((uint32_t)first & ~0x1Fu)) << 6), 0x40, sx((uint32_t)src + ((uint32_t)first << 8)));
    const uint32_t r = Gs_ImageUpload(ctx, p + 0x100, 0, 0x40, m, sx((b + (uint32_t)blocks) << 6), 0x40, clut);
    ctx.w64(p + 0x60, ctx.u64(p + 0x60) & ~0x8000ull);   // (no EOP: more follows)
    ctx.w64(p + 0xE0, ctx.u64(p + 0xE0) & ~0x8000ull);
    ctx.w32(p + 0x18C, 0);
    ctx.w32(p + 0x180, 0x60000000);   // DMA end
    ctx.w32(p + 0x188, 0);
    return r;
}

// Gives a texture its VRAM (the next free part of the dynamic VRAM, or block 0x2000), patches
// its images and builds its uploads.
uint32_t Tex_Place(Ctx& ctx, uint32_t rec) {
    Frame f(ctx, 0x30);
    uint32_t hdr = ctx.u32(rec + R_HEADER);
    const uint32_t clut = (ctx.u32(hdr + H_CLUT_BLOCKS) + 0x1F) & ~0x1Fu;
    int32_t at;
    uint64_t dynamic;
    if (ctx.u32(hdr + H_FLAGS) & F_DYNAMIC) {
        dynamic = 1;
        const uint32_t c = ctx.u32(TEX_CURSOR);
        ctx.w32(TEX_CURSOR, c + ((ctx.u32(hdr + H_PIXEL_BLOCKS) + clut) << 6));
        at = div64(sx(c));
    } else {
        at = 0x2000;
        dynamic = 0;
    }
    ctx.w32(rec + R_VRAM, (uint32_t)at);
    const uint32_t end = (uint32_t)at + ctx.u32(hdr + H_PIXEL_BLOCKS);
    ctx.w32(rec + R_VRAM_END, end);
    ctx.w64(rec + R_TEX0, sx((uint32_t)at) + (sx(end) << 37));
    uint32_t img = ctx.u32(rec + R_IMAGES);
    for (int32_t n = ctx.s32(hdr + H_IMAGES); n > 0; n--, img += I_BYTES)
        Tex_PatchImage(ctx, sx(ctx.u32(rec + R_ID)), img, ctx.u64(rec + R_TEX0), dynamic);
    hdr = ctx.u32(rec + R_HEADER);
    Tex_BuildUploads(ctx, rec, sx((uint32_t)at), sx(ctx.u32(hdr + H_PIXEL_BLOCKS)), sx(ctx.u32(rec + R_PIXELS)),
                     sx(ctx.u32(hdr + H_CLUT_BLOCKS)), sx(ctx.u32(rec + R_PALETTE)));
    hdr = ctx.u32(rec + R_HEADER);
    return Tex_BuildUploads(ctx, rec + SET_BYTES, sx((uint32_t)at), sx(ctx.u32(hdr + H_PIXEL_BLOCKS)),
                            sx(ctx.u32(rec + R_PIXELS)), sx(ctx.u32(hdr + H_CLUT_BLOCKS)),
                            sx(ctx.u32(rec + R_PALETTE)));
}

// Adds the texture at hdr to the list, with record rec, and places it. Bit 31 of id goes
// unused (the original passes it to Tex_Place, which ignores it).
uint32_t Tex_Add(Ctx& ctx, uint32_t hdr, uint64_t id, uint32_t rec) {
    Frame f(ctx, 0x30);
    const uint32_t tid = (uint32_t)id & 0xFFFFFF;
    const uint32_t n = ctx.u32(TEX_COUNT);
    ctx.w32(TEX_LIST + n * 4, rec);
    ctx.w32(TEX_COUNT, n + 1);
    ctx.call(MEMSET, {rec, 0, R_BYTES});
    ctx.w32(rec + R_ID, tid);
    ctx.w32(rec + R_IMAGES, hdr + H_IMAGE0);
    ctx.w32(rec + R_HEADER, hdr);
    ctx.w32(rec + R_PIXELS, ctx.u32(hdr + H_PIXEL_OFF) + hdr);
    ctx.w32(rec + R_PALETTE, ctx.u32(hdr + H_CLUT_OFF) + hdr);
    ctx.w32(rec + R_SIZE, (ctx.u32(hdr + H_PIXEL_BLOCKS) + ctx.u32(hdr + H_CLUT_BLOCKS)) << 8);
    ctx.w16(rec + R_34C, 0);
    Tex_Place(ctx, rec);
    ctx.w32(TEX_LAST, tid);
    return 1;
}

// The cache's handler for kind 3: a record from the allocator (tag 0x10), then Tex_Add.
uint32_t Tex_LoadHandler(Ctx& ctx, uint64_t data, uint64_t id) {
    uint32_t rec;
    {
        Frame f(ctx, 0x20);
        rec = Mem_Alloc(ctx, -1, R_BYTES, 0);
        if (rec) Mem_SetTag(ctx, rec, 0x10);
    }
    return Tex_Add(ctx, (uint32_t)data, id, rec);
}

uint32_t Tex_Remove(Ctx& ctx, uint64_t hdr) {
    for (int32_t i = 0; i < ctx.s32(TEX_COUNT); i++) {
        const uint32_t rec = rec_at(ctx, i);
        if (sx(ctx.u32(rec + R_HEADER)) != hdr) continue;
        const int32_t n = ctx.s32(TEX_COUNT);
        for (int32_t j = i; j < n - 1; j++) ctx.w32(TEX_LIST + (uint32_t)j * 4, rec_at(ctx, j + 1));
        ctx.w32(TEX_COUNT, ctx.u32(TEX_COUNT) - 1);
        return rec;
    }
    return 0;
}

void Tex_Relayout(Ctx& ctx) {
    Frame f(ctx, 0x20);
    ctx.w32(TEX_CURSOR, 0x80000);
    for (int32_t i = 0; i < ctx.s32(TEX_COUNT); i++) Tex_Place(ctx, rec_at(ctx, i));
}

// Which CLUT upload set `frame` of every texture uses: its other CLUT when it has one (and
// isn't flagged to keep its own), else its own.
void Tex_SelectClut(Ctx& ctx, uint32_t frame) {
    const uint32_t off = frame * SET_BYTES;
    const int32_t n = ctx.s32(TEX_COUNT);
    for (int32_t i = 0; i < n; i++) {
        const uint32_t rec = rec_at(ctx, i);
        const uint32_t alt = ctx.u32(rec + R_ALT_PALETTE);
        const bool own = !alt || (flags_of(ctx, rec) & F_OWN_CLUT);
        ctx.w32(rec + off + R_CLUT, own ? ctx.u32(rec + R_PALETTE) : alt);
    }
}

void Tex_ResetClut(Ctx& ctx) {
    const int32_t n = ctx.s32(TEX_COUNT);
    for (int32_t i = 0; i < n; i++) ctx.w32(rec_at(ctx, i) + R_ALT_PALETTE, 0);
}

namespace {
// The image called name in the textures that pass `want`, newest first; 0: none.
template <class Want> uint32_t find_image(Ctx& ctx, uint64_t name, Want want) {
    for (int32_t i = ctx.s32(TEX_COUNT) - 1; i >= 0; i--) {
        const uint32_t rec = rec_at(ctx, i);
        if (!want(rec)) continue;
        uint32_t img = ctx.u32(rec + R_IMAGES);
        for (int32_t k = ctx.s32(ctx.u32(rec + R_HEADER) + H_IMAGES); k > 0; k--, img += I_BYTES)
            if (sx(ctx.u32(img + I_NAME)) == name) return img;
    }
    return 0;
}
// (Not found: the first texture's first image.)
uint32_t first_image(Ctx& ctx) { return ctx.u32(TEX_COUNT) ? ctx.u32(rec_at(ctx, 0) + R_IMAGES) : 0; }
}  // namespace

// An image by name: in the dynamic textures, then the others.
uint32_t Tex_FindImageAny(Ctx& ctx, uint64_t name) {
    Frame f(ctx, 0x10);
    if (uint32_t img = find_image(ctx, name, [&](uint32_t rec) { return (flags_of(ctx, rec) & F_DYNAMIC) != 0; }))
        return img;
    if (name) ctx.call(STUB);
    if (uint32_t img = find_image(ctx, name, [&](uint32_t rec) { return (flags_of(ctx, rec) & F_DYNAMIC) == 0; }))
        return img;
    return first_image(ctx);
}

// An image by name: in texture id, then in the dynamic textures.
uint32_t Tex_FindImage(Ctx& ctx, uint64_t id, uint64_t name) {
    Frame f(ctx, 0x10);
    if (uint32_t img = find_image(ctx, name, [&](uint32_t rec) { return sx(ctx.u32(rec + R_ID)) == id; }))
        return img;
    if (uint32_t img = find_image(ctx, name, [&](uint32_t rec) { return (flags_of(ctx, rec) & F_DYNAMIC) != 0; }))
        return img;
    if (name) ctx.call(STUB);
    return first_image(ctx);
}

namespace {
// The newest record whose id passes `match`, or 0.
template <class Match> uint32_t find_record(Ctx& ctx, Match match) {
    for (int32_t i = ctx.s32(TEX_COUNT) - 1; i >= 0; i--) {
        const uint32_t rec = rec_at(ctx, i);
        if (match(ctx.u32(rec + R_ID))) return rec;
    }
    return 0;
}
}  // namespace

// The upload set in use for texture id, or 0.
uint32_t Tex_Uploads(Ctx& ctx, uint64_t id) {
    const uint32_t off = ctx.u32(TEX_FRAME) * SET_BYTES;
    const uint32_t rec = find_record(ctx, [&](uint32_t v) { return sx(v) == id; });
    return rec ? rec + off : 0;
}

// The record of texture id (24 bits), or 0.
uint32_t Tex_Find(Ctx& ctx, uint64_t id) {
    return find_record(ctx, [&](uint32_t v) { return (uint64_t)(v & 0xFFFFFF) == id; });
}

// Where texture id is, counting from the newest (dynamic textures counted but never matched);
// the count when it isn't there.
uint32_t Tex_Index(Ctx& ctx, uint64_t id) {
    const int32_t n = ctx.s32(TEX_COUNT);
    if (n <= 0) return 0;
    int32_t k = 0;
    for (int32_t i = n - 1;; i--) {
        const uint32_t rec = rec_at(ctx, i);
        if (!(flags_of(ctx, rec) & F_DYNAMIC) && sx(ctx.u32(rec + R_ID)) == id) return (uint32_t)k;
        if (++k >= n) return (uint32_t)k;
    }
}

}  // namespace decomp

using namespace decomp;

// ---- Entry points (registers in, registers out).

DECOMP(0x00127710, Tex_Add_maybe, RET_V0) { ctx.ret(Tex_Add(ctx, ctx.arg(0), ctx.arg64(1), ctx.arg(2))); }
DECOMP(0x001277E8, Tex_LoadHandler_maybe, RET_V0) { ctx.ret(Tex_LoadHandler(ctx, ctx.arg64(0), ctx.arg64(1))); }
DECOMP(0x00127850, Tex_Remove_maybe, RET_V0) { ctx.ret(Tex_Remove(ctx, ctx.arg64(0))); }
DECOMP(0x001278E0, Tex_Relayout_maybe, RET_NONE) { Tex_Relayout(ctx); }
DECOMP(0x00127958, Tex_SelectClut_maybe, RET_NONE) { Tex_SelectClut(ctx, ctx.arg(0)); }
DECOMP(0x001279C0, Tex_ResetClut_maybe, RET_NONE) { Tex_ResetClut(ctx); }
DECOMP(0x00127A00, Tex_FindImageAny_maybe, RET_V0) { ctx.ret(Tex_FindImageAny(ctx, ctx.arg64(0))); }
DECOMP(0x00127B28, Tex_FindImage_maybe, RET_V0) { ctx.ret(Tex_FindImage(ctx, ctx.arg64(0), ctx.arg64(1))); }
DECOMP(0x00127C38, Tex_Uploads_maybe, RET_V0) { ctx.ret(Tex_Uploads(ctx, ctx.arg64(0))); }
DECOMP(0x00127C98, Tex_Find_maybe, RET_V0) { ctx.ret(Tex_Find(ctx, ctx.arg64(0))); }
DECOMP(0x00127CF8, Tex_Index_maybe, RET_V0) { ctx.ret(Tex_Index(ctx, ctx.arg64(0))); }
DECOMP(0x00127D60, TexHdr_ClutBlocks_maybe, RET_V0) { ctx.ret(ctx.u32(ctx.arg(0) + 0x0C)); }
DECOMP(0x00127D68, TexHdr_Flags_maybe, RET_V0) { ctx.ret(ctx.u32(ctx.arg(0) + 0x14)); }
DECOMP(0x00127D70, Gs_ImageUpload_maybe, RET_V0) {
    ctx.ret(Gs_ImageUpload(ctx, ctx.arg(0), ctx.arg64(1), ctx.arg64(2), ctx.arg64(3), ctx.arg64(4), ctx.arg64(5),
                           ctx.arg64(6)));
}
DECOMP(0x00127F00, Gs_VramCopy_maybe, RET_V0) {
    const uint32_t sp = (uint32_t)ctx.e.cpu.gpr[29].lo;
    uint64_t stack[6];
    for (int i = 0; i < 6; i++) stack[i] = sx(ctx.u32(sp + i * 8));
    ctx.ret(Gs_VramCopy(ctx, ctx.arg(0), ctx.arg64(1), ctx.arg64(2), ctx.arg64(3), ctx.arg64(4), ctx.arg64(5),
                        ctx.arg64(6), ctx.arg64(7), stack));
}
DECOMP(0x001287B8, Tex_PatchImage_maybe, RET_NONE) {
    Tex_PatchImage(ctx, ctx.arg64(0), ctx.arg(1), ctx.arg64(2), ctx.arg64(3));
}
DECOMP(0x00128828, Tex_Place_maybe, RET_V0) { ctx.ret(Tex_Place(ctx, ctx.arg(0))); }
DECOMP(0x00128958, Tex_BuildUploads_maybe, RET_V0) {
    ctx.ret(Tex_BuildUploads(ctx, ctx.arg(0), ctx.arg64(1), ctx.arg64(2), ctx.arg64(3), ctx.arg64(4), ctx.arg64(5)));
}
