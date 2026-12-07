// Resource packs (0x00103110-0x00103440): a table of {id, offset} entries, then the resources
// (from the next 2 KiB boundary). Loading one hands every resource to the cache (its kind's
// handler, then cached); unloading takes them out again. A pack can itself be a resource
// (kind 0x60), listing other packs to load for region 3. See docs/DECOMP.md.
#include "cache.h"
#include "mem.h"
#include "tex.h"

namespace decomp {
namespace {

uint64_t sx(uint32_t v) { return (uint64_t)(int64_t)(int32_t)v; }

// An entry: {id, offset}; id 0 or kind 0x7F: none.
bool skipped(uint32_t id) { return id == 0 || (id & 0xFF000000) == 0x7F000000; }
uint32_t data_start(Ctx& ctx, uint32_t pack) { return pack + (((ctx.u32(pack) * 8 + 0x803) >> 11) << 11); }

}  // namespace

// Every resource of the pack to the cache, in region (3: bit 31 set in the id). New textures
// (kind 3; not in region 3, where bit 31 hides the kind) are laid out again at the end.
void Pack_Load(Ctx& ctx, uint32_t pack, uint64_t region) {
    bool relayout = false;
    {
        Frame f(ctx, 0x50);
        const uint32_t base = data_start(ctx, pack);
        for (int32_t i = 0; i < ctx.s32(pack); i++) {
            const uint32_t e = pack + 4 + (uint32_t)i * 8;
            const uint32_t id = ctx.u32(e), off = ctx.u32(e + 4);
            if (skipped(id)) continue;
            const uint64_t rid = region == 3 ? sx(id) | 0xFFFFFFFF80000000ull : sx(id);
            Cache_Load(ctx, sx(base + off), rid, region, sx(ctx.u32(e + 12) - off));
            if (((uint32_t)rid >> 24) == 3) relayout = true;
        }
    }
    if (relayout) Tex_Relayout(ctx);
}

// Every resource of the pack out: textures out of the registry (their records freed), and
// out of the cache when uncache is set.
void Pack_Unload(Ctx& ctx, uint32_t pack, uint32_t uncache) {
    bool relayout = false;
    {
        Frame f(ctx, 0x60);
        const uint32_t base = data_start(ctx, pack);
        for (int32_t i = 0; i < ctx.s32(pack); i++) {
            const uint32_t e = pack + 4 + (uint32_t)i * 8;
            const uint32_t id = ctx.u32(e);
            if (skipped(id)) continue;
            const uint32_t data = base + ctx.u32(e + 4);
            if ((id >> 24) == 3) {
                if (const uint32_t rec = Tex_Remove(ctx, sx(data))) {
                    Mem_SetDeferFree(ctx, rec);
                    relayout = true;
                    Mem_Free(ctx, rec);
                }
            }
            if (uncache) Cache_Remove(ctx, sx(id), sx(data));
        }
    }
    if (relayout) Tex_Relayout(ctx);
}

// The cache's handler for packs (kind 0x60): in region 3, the packs it lists are loaded.
uint32_t Pack_Handler(Ctx& ctx, uint32_t data, uint64_t region) {
    Frame f(ctx, 0x30);
    if (region == 3)
        for (int32_t i = 0; i < ctx.s32(data + 8); i++) Pack_Load(ctx, ctx.u32(data + 0x10 + (uint32_t)i * 8), region);
    return 1;
}

}  // namespace decomp

using namespace decomp;

// ---- Entry points (registers in, registers out).

DECOMP(0x00103110, Pack_Load_maybe, RET_NONE) { Pack_Load(ctx, ctx.arg(0), ctx.arg64(1)); }
DECOMP(0x00103238, Pack_Unload_maybe, RET_NONE) { Pack_Unload(ctx, ctx.arg(0), ctx.arg(1)); }
DECOMP(0x00103380, Pack_Get_maybe, RET_V0) { ctx.ret(Cache_Get(ctx, ctx.arg64(0) | 0x60000000)); }
DECOMP(0x001033A0, Pack_Handler_maybe, RET_V0) { ctx.ret(Pack_Handler(ctx, ctx.arg(0), ctx.arg64(2))); }
DECOMP(0x00103418, Pack_Init_maybe, RET_NONE) { Cache_AddHandler(ctx, 0x60, 0x001033A0, 0x80000000); }
