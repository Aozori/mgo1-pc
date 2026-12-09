// The resource cache's other load handlers (Cache_Load_maybe calls one per kind of resource,
// the top byte of its id): resources are read into memory as they are on the disc, with
// offsets from their start where they point inside themselves, and the handler turns those
// into addresses ("relocates" them). Kinds 6, 8, 9, 0xA, 0xC, 0xD (models), 0xF, 0x10 and 0x12;
// textures (3), scripts (2) and packs (0x60) have files of their own. The models' handler also
// remaps their texture coordinates into the textures' place in VRAM, with the EE FPU's
// arithmetic. A handler returns 1 to have the resource cached (0: not this format). See
// docs/DECOMP.md.
#include "cache.h"
#include "mem.h"
#include "tex.h"

#include <cstdlib>
#include <cstring>

// Each MULA / MADD of the original is a rounding of its own: no fused multiply-add.
#pragma STDC FP_CONTRACT OFF

namespace decomp {
namespace {

constexpr uint32_t RESC_COUNT = 0x0023BDB8;    // kind 0xC: entries in the list below
constexpr uint32_t RESC_LIST = 0x002891E0;     // {data, 24-bit id}, 8 bytes each
constexpr uint32_t RESF_STATE = 0x0023BF48;    // kind 0xF: state and its four blocks
constexpr uint32_t RESF_BLOCK1 = 0x0023BF4C;
constexpr uint32_t RESF_BLOCK2 = 0x0023BF50;
constexpr uint32_t RESF_BLOCK3 = 0x002D5818;
constexpr uint32_t RESF_BLOCK4 = 0x002D5810;
constexpr uint32_t RES12_STATE = 0x0023BF64;

int32_t sx(uint32_t v) { return (int32_t)v; }

// A word that holds an offset from base, made an address; 0 (no table) stays 0.
void reloc_nz(Ctx& ctx, uint32_t at, uint32_t base) {
    const uint32_t v = ctx.u32(at);
    if (v) ctx.w32(at, v + base);
}

// ---- The EE FPU as the runtime runs it (interp.cpp, exec_cop1).

// An operand: an all-ones exponent (no infinities or NaNs on the PS2) reads as the largest
// float of its sign; MGO_FPU_IEEE=1: as it is.
float fpu_in(uint32_t u) {
    static const bool ieee = std::getenv("MGO_FPU_IEEE") != nullptr;
    if ((u & 0x7F800000u) == 0x7F800000u && !ieee) u = (u & 0x80000000u) | 0x7F7FFFFFu;
    float f;
    std::memcpy(&f, &u, 4);
    return f;
}
float fpu_in(float f) {
    uint32_t u;
    std::memcpy(&u, &f, 4);
    return fpu_in(u);
}
// CVT.W.S: toward zero, saturating.
int32_t cvt_w_s(float f) {
    const float a = fpu_in(f);
    return a >= 2147483520.0f ? INT32_MAX : (a <= -2147483648.0f ? INT32_MIN : (int32_t)a);
}
// A texture coordinate into its image's place: c * {scale} + {offset} * k, as
// MULA.S (acc = c * scale), MADD.S (acc + offset * k), CVT.W.S. tr: the image's 4 floats
// {offset u, offset v, scale u, scale v}; which: 0 u, 1 v.
int16_t remap(Ctx& ctx, int16_t c, uint32_t tr, int which, float k) {
    const float acc = fpu_in((float)(int32_t)c) * fpu_in(ctx.u32(tr + 8 + which * 4));
    const float r = acc + fpu_in(ctx.u32(tr + which * 4)) * fpu_in(k);
    return (int16_t)cvt_w_s(r);
}

}  // namespace

// ---- Kind 6.

// Entries of 0x30 from +0x20 (+0x18 of them): +0x28 their records (an offset), +0x20 how many,
// +0x24 which layout; in each record with flag 0x8000 in its flags word, flag 0x4000 is set
// too. Layouts: 1: records of 0x20, flags at +0x1C; 2 or 4: 0x50, +0x4C; 0x10: 0x40, +0x34;
// 0x20: 0x40, +0x3C (the lowest bit set wins).
void Res6_Relocate(Ctx& ctx, uint32_t p) {
    int32_t n = sx(ctx.u32(p + 0x18));
    for (int32_t i = 0; i < n; i++) {
        const uint32_t e = p + 0x20 + i * 0x30;
        const uint32_t recs = ctx.u32(e + 0x28) + p;
        const uint32_t layout = ctx.u32(e + 0x24);
        ctx.w32(e + 0x28, recs);
        uint32_t size, flags;
        if (layout & 0x01) size = 0x20, flags = 0x1C;
        else if (layout & 0x02) size = 0x50, flags = 0x4C;
        else if (layout & 0x04) size = 0x50, flags = 0x4C;
        else if (layout & 0x10) size = 0x40, flags = 0x34;
        else if (layout & 0x20) size = 0x40, flags = 0x3C;
        else continue;
        int32_t m = sx(ctx.u32(e + 0x20));
        if (m <= 0) continue;
        for (uint32_t r = ctx.u32(e + 0x28); m > 0; m--, r += size) {
            const uint32_t f = ctx.u32(r + flags);
            if (f & 0x8000) ctx.w32(r + flags, f | 0x4000);
        }
        n = sx(ctx.u32(p + 0x18));
    }
}
DECOMP(0x00147AB8, Res6_Relocate_maybe, RET_NONE) { Res6_Relocate(ctx, ctx.arg(0)); }
DECOMP(0x00148018, Res6_LoadHandler_maybe, RET_V0) {
    if ((int64_t)ctx.arg64(1) >= 0) {
        Frame f(ctx, 0x10);
        Res6_Relocate(ctx, ctx.arg(0));
    }
    ctx.ret(1);
}

// ---- Models (kind 0xD): "MDC " / "MDCl" and "MDB ".

// The texture coordinates of n meshes (0x20 each from m): +0 flags (0x40, 0x80, 0x100: which
// of three coordinate pairs a vertex has, at +0x10, +0x18, +0x20), +4 vertices, +8 their
// stride in 8 bytes, +0x0C-0x14 the names of three images of texture tex (made the images'
// addresses, 0 when there's no such image), +0x18 the vertices. scale: the constant k.
void Model_RemapUvs(Ctx& ctx, uint32_t m, int32_t n, uint64_t tex, uint32_t scale) {
    Frame f(ctx, 0x50);   // (the images, at +0 to +8)
    for (; n > 0; n--, m += 0x20) {
        for (int i = 0; i < 3; i++) {
            const uint32_t name = ctx.u32(m + 0x0C + i * 4);
            ctx.w32(f.at(i * 4), 0);
            if (name) ctx.w32(f.at(i * 4), Tex_FindImage(ctx, tex, sx(name)));
            ctx.w32(m + 0x0C + i * 4, ctx.u32(f.at(i * 4)));
        }
        uint32_t v = ctx.u32(m + 0x18);
        int32_t count = sx(ctx.u32(m + 4));
        if (count <= 0) continue;
        const uint32_t img[3] = {ctx.u32(f.at(0)), ctx.u32(f.at(4)), ctx.u32(f.at(8))};
        const float k = fpu_in(ctx.u32(scale));
        const uint32_t stride = ctx.u32(m + 8) << 3, flags = ctx.u32(m);
        for (; count != 0; count--, v += stride)
            for (int i = 0; i < 3; i++) {
                if (!(flags & (0x40u << i))) continue;
                const uint32_t uv = v + 0x10 + i * 8;
                const int16_t cu = ctx.s16(uv), cv = ctx.s16(uv + 2);
                ctx.w16(uv, remap(ctx, cu, img[i], 0, k));
                ctx.w16(uv + 2, remap(ctx, cv, img[i], 1, k));
            }
    }
}
DECOMP(0x00138890, Model_RemapUvs_maybe, RET_NONE) {
    Model_RemapUvs(ctx, ctx.arg(0), ctx.sarg(1), ctx.arg64(2), 0x0026D3B8);
}
DECOMP(0x00138D40, Model_RemapUvsB_maybe, RET_NONE) {
    Model_RemapUvs(ctx, ctx.arg(0), ctx.sarg(1), ctx.arg64(2), 0x0026D3C0);
}
// The same for the other kind of mesh: 16-bit flags at +0 and vertex count at +0x0C (both
// read again as it goes), images at +0x10-0x18, vertices at +0x1C, 0x30 apart.
void Model_RemapUvs2(Ctx& ctx, uint32_t m, int32_t n, uint64_t tex) {
    Frame f(ctx, 0x50);
    for (; n > 0; n--, m += 0x20) {
        for (int i = 0; i < 3; i++) {
            const uint32_t name = ctx.u32(m + 0x10 + i * 4);
            ctx.w32(f.at(i * 4), 0);
            if (name) ctx.w32(f.at(i * 4), Tex_FindImage(ctx, tex, sx(name)));
            ctx.w32(m + 0x10 + i * 4, ctx.u32(f.at(i * 4)));
        }
        uint32_t v = ctx.u32(m + 0x1C);
        if (ctx.u16(m + 0x0C) == 0) continue;
        const uint32_t img[3] = {ctx.u32(f.at(0)), ctx.u32(f.at(4)), ctx.u32(f.at(8))};
        const float k = fpu_in(ctx.u32(0x0026D3BC));
        for (int32_t j = 0; j < (int32_t)ctx.u16(m + 0x0C); j++, v += 0x30)
            for (int i = 0; i < 3; i++) {
                if (!(ctx.u16(m) & (0x40u << i))) continue;
                const uint32_t uv = v + 0x10 + i * 8;
                const int16_t cu = ctx.s16(uv), cv = ctx.s16(uv + 2);
                ctx.w16(uv, remap(ctx, cu, img[i], 0, k));
                ctx.w16(uv + 2, remap(ctx, cv, img[i], 1, k));
            }
    }
}
DECOMP(0x00138A90, Model_RemapUvs2_maybe, RET_NONE) {
    Model_RemapUvs2(ctx, ctx.arg(0), ctx.sarg(1), ctx.arg64(2));
}

// An MDC's mesh groups (+0x0C of them, 0x40 each from +0x1C): +4 low nibble the kind of
// mesh (0 or 1), +8 how many, +0x0C the meshes.
void Model_MdcUvs(Ctx& ctx, uint64_t tex, uint32_t hdr) {
    Frame f(ctx, 0x30);
    int32_t n = sx(ctx.u32(hdr + 0x0C));
    uint32_t g = ctx.u32(hdr + 0x1C);
    for (int32_t i = 0; i < n; i++, g += 0x40) {
        const uint32_t kind = ctx.u32(g + 4) & 0xF;
        if (kind == 0) Model_RemapUvs(ctx, ctx.u32(g + 0x0C), sx(ctx.u32(g + 8)), tex, 0x0026D3B8);
        else if (kind == 1) Model_RemapUvs2(ctx, ctx.u32(g + 0x0C), sx(ctx.u32(g + 8)), tex);
        else continue;
        n = sx(ctx.u32(hdr + 0x0C));
    }
}
DECOMP(0x00138C98, Model_MdcUvs_maybe, RET_NONE) { Model_MdcUvs(ctx, ctx.arg64(0), ctx.arg(1)); }
void Model_MdbUvs(Ctx& ctx, uint64_t tex, uint32_t hdr) {
    Frame f(ctx, 0x40);
    uint32_t g = ctx.u32(hdr + 0x18);
    if (sx(ctx.u32(hdr + 0x0C)) <= 0) return;
    for (int32_t i = 0; i < sx(ctx.u32(hdr + 0x0C)); g += 0x40)
        Model_RemapUvs(ctx, ctx.u32(g + 0x0C), sx(ctx.u32(g + 8)), tex, 0x0026D3C0), i++;
}
DECOMP(0x00138F40, Model_MdbUvs_maybe, RET_NONE) { Model_MdbUvs(ctx, ctx.arg64(0), ctx.arg(1)); }

// An MDC: +0x14, +0x18 tables, +0x1C the mesh groups (+0x0C of them; in each, +0x0C its
// meshes, whose +0x18 / +0x1C (kind 0) or +0x1C (kind 1) point into the file too); then the
// texture coordinates, for the texture in +0x10.
void Model_RelocateMdc(Ctx& ctx, uint32_t p) {
    reloc_nz(ctx, p + 0x14, p);
    reloc_nz(ctx, p + 0x18, p);
    reloc_nz(ctx, p + 0x1C, p);
    uint32_t g = ctx.u32(p + 0x1C);
    const int32_t n = sx(ctx.u32(p + 0x0C));
    for (int32_t i = 0; i < n; i++, g += 0x40) {
        reloc_nz(ctx, g + 0x0C, p);
        const uint32_t kind = ctx.u32(g + 4) & 0xF;
        if (kind == 0) {
            uint32_t m = ctx.u32(g + 0x0C);
            const int32_t c = sx(ctx.u32(g + 8));
            for (int32_t j = 0; j < c; j++, m += 0x20) {
                reloc_nz(ctx, m + 0x18, p);
                reloc_nz(ctx, m + 0x1C, p);
            }
        } else if (kind == 1) {
            int32_t c = sx(ctx.u32(g + 8));
            uint32_t m = ctx.u32(g + 0x0C);
            for (; c > 0; c--, m += 0x20) reloc_nz(ctx, m + 0x1C, p);
        }
    }
    Model_MdcUvs(ctx, sx(ctx.u32(p + 0x10)), p);
}
DECOMP(0x00147C20, Model_RelocateMdc_maybe, RET_NONE) { Model_RelocateMdc(ctx, ctx.arg(0)); }
// An MDB: the same with one kind of mesh, groups from +0x18.
void Model_RelocateMdb(Ctx& ctx, uint32_t p) {
    reloc_nz(ctx, p + 0x14, p);
    reloc_nz(ctx, p + 0x18, p);
    uint32_t g = ctx.u32(p + 0x18);
    for (int32_t n = sx(ctx.u32(p + 0x0C)); n > 0; n--, g += 0x40) {
        reloc_nz(ctx, g + 0x0C, p);
        uint32_t m = ctx.u32(g + 0x0C);
        for (int32_t c = sx(ctx.u32(g + 8)); c > 0; c--, m += 0x20) {
            reloc_nz(ctx, m + 0x18, p);
            reloc_nz(ctx, m + 0x1C, p);
        }
    }
    Model_MdbUvs(ctx, sx(ctx.u32(p + 0x10)), p);
}
DECOMP(0x00147D38, Model_RelocateMdb_maybe, RET_NONE) { Model_RelocateMdb(ctx, ctx.arg(0)); }
DECOMP(0x00147EE8, Model_LoadHandler_maybe, RET_V0) {
    if ((int64_t)ctx.arg64(1) < 0) return ctx.ret(1);
    Frame f(ctx, 0x10);
    const uint32_t p = ctx.arg(0), tag = ctx.u32(p);
    if (tag == 0x2043444D || tag == 0x6C43444D) Model_RelocateMdc(ctx, p);       // "MDC ", "MDCl"
    else if (tag == 0x2042444D) Model_RelocateMdb(ctx, p);                       // "MDB "
    else return ctx.ret(0);
    ctx.ret(1);
}

// ---- Kind 0x10: "CVD ".

// +0x10 a table of 0x20-byte entries (+8 of them; six words each that point into the file
// when nonzero), +0x14 one of 0x10-byte entries (+0x0C of them: +8 how many 8-byte items
// at +0x0C, whose +4 points into the file when nonzero).
void Cvd_Relocate(Ctx& ctx, uint32_t p) {
    uint32_t a = ctx.u32(p + 0x10), b = ctx.u32(p + 0x14);
    if (a) ctx.w32(p + 0x10, a += p);
    if (b) ctx.w32(p + 0x14, b += p);
    for (int32_t n = sx(ctx.u32(p + 8)); n > 0; n--, a += 0x20)
        for (uint32_t o = 8; o <= 0x1C; o += 4) reloc_nz(ctx, a + o, p);
    for (int32_t n = sx(ctx.u32(p + 0x0C)); n > 0; n--, b += 0x10) {
        reloc_nz(ctx, b + 0x0C, p);
        uint32_t it = ctx.u32(b + 0x0C);
        for (int32_t c = sx(ctx.u32(b + 8)); c > 0; c--, it += 8) reloc_nz(ctx, it + 4, p);
    }
}
DECOMP(0x00147DE0, Cvd_Relocate_maybe, RET_NONE) { Cvd_Relocate(ctx, ctx.arg(0)); }
DECOMP(0x00147FD8, Cvd_LoadHandler_maybe, RET_V0) {
    if ((int64_t)ctx.arg64(1) < 0) return ctx.ret(1);
    const uint32_t p = ctx.arg(0);
    if (ctx.u32(p) != 0x20445643) return ctx.ret(0);   // "CVD "
    Frame f(ctx, 0x10);
    Cvd_Relocate(ctx, p);
    ctx.ret(1);
}

// ---- Kinds 8, 9 and 0xA.

// Kind 8, "Mtar": +4 n, +8 entries, +0x0C where their data starts, +0x10 flags. With flag
// 0x10000 three tables follow the 0x20-byte header (+0x14: n words, +0x18: n words, +0x1C:
// the entries, 8 bytes each), else only the entries (+0x14, +0x18 zero). Each entry {offset,
// word} becomes {address, the word at the address}, and the word at +0x10 there an address
// too. Another format: +0x10 is made an address.
DECOMP(0x00162678, Mtar_LoadHandler_maybe, RET_V0) {
    ctx.ret(1);
    if ((int64_t)ctx.arg64(1) < 0) return;
    const uint32_t p = ctx.arg(0);
    const uint32_t flags = ctx.u32(p + 0x10);
    if (ctx.u32(p) != 0x7261744D) return ctx.w32(p + 0x10, p + flags);   // "Mtar"
    if (flags & 0x10000) {
        const uint32_t n = ctx.u32(p + 4);
        ctx.w32(p + 0x14, p + 0x20);
        ctx.w32(p + 0x18, p + 0x20 + n * 4);
        ctx.w32(p + 0x1C, p + n * 8 + 0x20);
    } else {
        ctx.w32(p + 0x14, 0);
        ctx.w32(p + 0x1C, p + 0x20);
        ctx.w32(p + 0x18, 0);
    }
    if (sx(ctx.u32(p + 8)) <= 0) return;
    uint32_t e = ctx.u32(p + 0x1C);
    for (int32_t i = 0, n;; e += 8) {
        const uint32_t d = ctx.u32(e) + p + ctx.u32(p + 0x0C);
        const uint32_t w = ctx.u32(d), x = ctx.u32(d + 0x10);
        i++;
        ctx.w32(e + 4, w);
        ctx.w32(e, d);
        n = sx(ctx.u32(p + 8));   // (read before the last store, as the original does)
        ctx.w32(d + 0x10, x + d);
        if (i >= n) break;
    }
}
// Kind 9: +4 entries of 16 bytes from +0x20, then their data; each +4 an offset into it.
DECOMP(0x00162748, Res9_LoadHandler_maybe, RET_V0) {
    ctx.ret(1);
    if ((int64_t)ctx.arg64(1) < 0) return;
    const uint32_t p = ctx.arg(0);
    const int32_t n = sx(ctx.u32(p + 4));
    const uint32_t data = p + 0x20 + (uint32_t)n * 16;
    if (n <= 0) return;
    uint32_t e = p + 0x20;
    for (int32_t i = 0; i < sx(ctx.u32(p + 4)); e += 16) {
        const uint32_t v = ctx.u32(e + 4);
        i++;
        ctx.w32(e + 4, data + v);
    }
}
// Kind 0xA, two formats by their first word: 0xB1E4D3: +0x20 and +0x28 offsets, +0x18
// entries of 16 bytes at +0x28 whose +8 is an offset; 0x8CD9D7: +4 entries of 16 bytes from
// +0x10 whose +4 is an offset from +0x0C.
DECOMP(0x00162790, ResA_LoadHandler_maybe, RET_V0) {
    ctx.ret(1);
    if ((int64_t)ctx.arg64(1) < 0) return;
    const uint32_t p = ctx.arg(0), tag = ctx.u32(p);
    if (tag == 0x00B1E4D3) {
        const uint32_t a = ctx.u32(p + 0x20), b = ctx.u32(p + 0x28);
        const int32_t n = sx(ctx.u32(p + 0x18));
        ctx.w32(p + 0x20, a + p);
        ctx.w32(p + 0x28, b + p);
        uint32_t e = b + p;
        for (int32_t i = 0; i < n; i++, e += 16) ctx.w32(e + 8, ctx.u32(e + 8) + p);
    } else if (tag == 0x008CD9D7) {
        int32_t n = sx(ctx.u32(p + 4));
        if (n <= 0) return;
        const uint32_t base = ctx.u32(p + 0x0C);
        for (uint32_t e = p + 0x10; n != 0; n--, e += 16) ctx.w32(e + 4, ctx.u32(e + 4) + p + base);
    }
}
DECOMP(0x00162840, Res89A_Init_maybe, RET_NONE) {
    Frame f(ctx, 0x10);
    Cache_AddHandler(ctx, 8, 0x00162678, 0);
    Cache_AddHandler(ctx, 9, 0x00162748, 0);
    Cache_AddHandler(ctx, 0xA, 0x00162790, 0);
}

// ---- Kind 0xC: a list of what was loaded, {data, 24-bit id} (4 entries are cleared; the
// handler doesn't check the count).
void ResC_Reset(Ctx& ctx) {
    ctx.w32(RESC_COUNT, 0);
    for (int i = 3; i >= 0; i--) {
        ctx.w32(RESC_LIST + i * 8, 0);
        ctx.w32(RESC_LIST + i * 8 + 4, 0);
    }
}
DECOMP(0x00157F50, ResC_Reset_maybe, RET_NONE) { ResC_Reset(ctx); }
DECOMP(0x00158000, ResC_Reset2_maybe, RET_NONE) { ResC_Reset(ctx); }
DECOMP(0x00157F90, ResC_LoadHandler_maybe, RET_V0) {
    const uint32_t n = ctx.u32(RESC_COUNT), e = RESC_LIST + n * 8;
    ctx.w32(e + 4, ctx.arg(1) & 0xFFFFFF);
    ctx.ret(1);
    ctx.w32(e, ctx.arg(0));
    ctx.w32(RESC_COUNT, n + 1);
}
DECOMP(0x00157FD0, ResC_Init_maybe, RET_NONE) {
    Frame f(ctx, 0x10);
    ResC_Reset(ctx);
    Cache_AddHandler(ctx, 0xC, 0x00157F90, 0);
}

// ---- Kind 0xF.

// A 16-bit header word (bit 15: done already), +4 groups (0x24 bytes each, from +8): in each,
// lists of 0x18-byte items (+0 of them at +0x0C; an item with first word -1 has +0x0C (when
// its +8 is nonzero, else 0) and +0x10 into the file), of 0x14-byte items (+4 of them at
// +0x14: +0x10 when +0x0C is nonzero, else 0), of 8-byte items (+6 at +0x18: +4 when +0 is
// nonzero, else 0), of 0x1C-byte items (+0x0A at +0x1C: five words), and +8 8-byte items at
// +0x20 whose halfword at +2 is cleared. Then +6 lists (0x10 each, from +0x0C): +8 references
// {group << 12 | item} in pairs at +0x0C; +0x0A gets bit 0 when an item of a pair has bit
// 0x10000 in its flags (+0x24 of the 0x28-byte items at the group's +0x10), bit 1 for bit
// 0x10. Last, +0x10 and the word it points to (when there are lists).
void ResF_Relocate(Ctx& ctx, uint64_t p64) {
    if (p64 == 0) return;
    const uint32_t p = (uint32_t)p64;
    const uint16_t h = ctx.u16(p);
    if (h & 0x8000) return;
    const uint32_t groups = p + ctx.u32(p + 8);
    ctx.w32(p + 8, groups);
    // (A branch for (h >> 8 & 0x7F) < 0 clears +6, +0x0C and +0x10 instead: never taken.)
    uint32_t g = groups;
    for (uint32_t gi = 0; gi < ctx.u16(p + 4); gi++, g += 0x24) {
        const uint32_t a = ctx.u32(g + 0x10), items = ctx.u32(g + 0x0C), c = ctx.u32(g + 0x14), d = ctx.u32(g + 0x18);
        uint16_t n = ctx.u16(g);
        ctx.w32(g + 0x10, p + a);
        ctx.w32(g + 0x14, p + c);
        ctx.w32(g + 0x18, p + d);
        ctx.w32(g + 0x0C, p + items);
        uint32_t it = p + items;
        for (int32_t i = 0; i < n; it += 0x18) {
            if (ctx.u32(it) != 0xFFFFFFFF) {
                i++;
                continue;
            }
            if (ctx.u16(it + 8)) ctx.w32(it + 0x0C, p + ctx.u32(it + 0x0C));
            else ctx.w32(it + 0x0C, 0);
            reloc_nz(ctx, it + 0x10, p);
            n = ctx.u16(g);
            i++;
        }
        uint32_t t = ctx.u32(g + 0x14);
        for (uint32_t k = ctx.u16(g + 4); k; k--, t += 0x14) {
            if (ctx.u16(t + 0x0C)) ctx.w32(t + 0x10, p + ctx.u32(t + 0x10));
            else ctx.w32(t + 0x10, 0);
        }
        t = ctx.u32(g + 0x18);
        for (uint32_t k = ctx.u16(g + 6); k; k--, t += 8) {
            if (ctx.u16(t)) ctx.w32(t + 4, p + ctx.u32(t + 4));
            else ctx.w32(t + 4, 0);
        }
        t = p + ctx.u32(g + 0x1C);
        const uint32_t k5 = ctx.u16(g + 0x0A);
        ctx.w32(g + 0x1C, t);
        for (uint32_t k = k5; k; k--, t += 0x1C)
            for (uint32_t o = 8; o <= 0x18; o += 4) ctx.w32(t + o, p + ctx.u32(t + o));
        t = p + ctx.u32(g + 0x20);
        ctx.w32(g + 0x20, t);
        for (int32_t k = 0; k < (int32_t)ctx.u16(g + 8); k++) ctx.w16(t + 2 + k * 8, 0);
    }
    const int32_t lists = ctx.u16(p + 6);
    if (lists > 0) {
        uint32_t l = p + ctx.u32(p + 0x0C);
        ctx.w32(p + 0x0C, l);
        for (int32_t li = 0; li < lists; li++, l += 0x10) {
            const uint32_t refs = p + ctx.u32(l + 0x0C);
            const uint16_t n = ctx.u16(l + 8);
            ctx.w16(l + 0x0A, 0);
            ctx.w32(l + 0x0C, refs);
            // Bit 0 for an item flagged 0x10000, bit 1 for 0x10: the first pair that has one.
            for (int pass = 0; pass < 2 && n; pass++) {
                const uint32_t want = pass ? 0x10 : 0x10000;
                const uint32_t grp = ctx.u32(p + 8);
                uint32_t r = pass ? ctx.u32(l + 0x0C) : refs;
                for (uint32_t i = 0; i < n; i++, r += 4) {
                    const uint16_t x = ctx.u16(r), y = ctx.u16(r + 2);
                    const uint32_t ix = ctx.u32(grp + (x >> 12) * 0x24 + 0x10) + (x & 0xFFF) * 0x28;
                    const uint32_t iy = ctx.u32(grp + (y >> 12) * 0x24 + 0x10) + (y & 0xFFF) * 0x28;
                    if ((ctx.u32(ix + 0x24) & want) || (ctx.u32(iy + 0x24) & want)) {
                        ctx.w16(l + 0x0A, ctx.u16(l + 0x0A) | (pass ? 2 : 1));
                        break;
                    }
                }
            }
        }
    }
    const uint32_t last = p + ctx.u32(p + 0x10);
    ctx.w32(p + 0x10, last);
    if (ctx.u16(p + 6)) ctx.w32(last, p + ctx.u32(last));
    ctx.w16(p, ctx.u16(p) | 0x8000);
}
DECOMP(0x00162D30, ResF_Relocate_maybe, RET_NONE) {
    Frame f(ctx, 0x10);
    ResF_Relocate(ctx, ctx.arg64(0));
}
DECOMP(0x00163168, ResF_LoadHandler_maybe, RET_V0) {
    {
        Frame f(ctx, 0x10);
        ResF_Relocate(ctx, ctx.arg64(0));
    }
    ctx.ret(1);
}
// Frees the four blocks.
DECOMP(0x00163338, ResF_Free_maybe, RET_NONE) {
    Frame f(ctx, 0x10);
    ctx.w32(RESF_STATE, 0);
    for (uint32_t at : {RESF_BLOCK1, RESF_BLOCK2, RESF_BLOCK3, RESF_BLOCK4}) {
        const uint32_t b = ctx.u32(at);
        if (!b) continue;
        Mem_Free(ctx, b);
        ctx.w32(at, 0);
    }
}
DECOMP(0x001633D0, ResF_Init_maybe, RET_NONE) {
    Frame f(ctx, 0x10);
    ctx.w32(RESF_STATE, 0);
    ctx.w32(RESF_BLOCK1, 0);
    ctx.w32(RESF_BLOCK2, 0);
    ctx.w32(RESF_BLOCK3, 0);
    ctx.w32(RESF_BLOCK4, 0);
    Cache_AddHandler(ctx, 0xF, 0x00163168, 0);
}

// ---- Kind 0x12: word 0 (bit 31: done already), +8 entries of 0x14 bytes at +0x0C; their
// +0x0C and +0x10 point into the file when nonzero.
void Res12_Relocate(Ctx& ctx, uint64_t p64) {
    if (p64 == 0) return;
    const uint32_t p = (uint32_t)p64, w = ctx.u32(p);
    if (sx(w) < 0) return;
    reloc_nz(ctx, p + 0x0C, p);
    uint32_t e = ctx.u32(p + 0x0C);
    for (int32_t n = sx(ctx.u32(p + 8)); n > 0; n--, e += 0x14) {
        reloc_nz(ctx, e + 0x0C, p);
        reloc_nz(ctx, e + 0x10, p);
    }
    ctx.w32(p, w | 0x80000000u);
}
DECOMP(0x0016CA20, Res12_Relocate_maybe, RET_NONE) { Res12_Relocate(ctx, ctx.arg64(0)); }
DECOMP(0x0016CA98, Res12_LoadHandler_maybe, RET_V0) {
    {
        Frame f(ctx, 0x10);
        Res12_Relocate(ctx, ctx.arg64(0));
    }
    ctx.ret(1);
}
DECOMP(0x0016CB38, Res12_Reset_maybe, RET_NONE) { ctx.w32(RES12_STATE, 0); }
DECOMP(0x0016CB48, Res12_Init_maybe, RET_NONE) {
    Frame f(ctx, 0x10);
    ctx.w32(RES12_STATE, 0);
    Cache_AddHandler(ctx, 0x12, 0x0016CA98, 0);
}

}  // namespace decomp
