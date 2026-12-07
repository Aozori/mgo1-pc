// The block allocator (0x00121158-0x001217A0): first-fit pools of blocks with 16-byte
// headers, reference counts and a deferred-free list. Typed functions that call each other
// directly; the DECOMP wrappers at the bottom are their entry points from the game's code.
// See docs/DECOMP.md.
#include "mem.h"

namespace decomp {
namespace {

// Pools: 24-byte descriptors, from 0x002C5DE0 (two are flushed by Mem_FlushDeferred).
constexpr uint32_t POOLS = 0x002C5DE0;
enum : uint32_t {
    P_BASE = 0x00,    // first block
    P_END = 0x04,     // end of the pool's memory
    P_FREE = 0x08,    // free list (by address)
    P_DEFER = 0x0C,   // blocks waiting to be freed (Mem_Defer, Mem_FlushDeferred)
    P_SIZE = 0x10,    // bytes in all
    P_AVAIL = 0x14,   // bytes free (headers included)
};
// Block header, 16 bytes before the block.
enum : uint32_t {
    B_NEXT = 0x00,    // free: next free block; in use: the owner (g_CurrentActorFunc at the time)
    B_PREV = 0x04,    // the block before it in memory
    B_FLAGS = 0x08,   // 0x01 in use, 0x02 freed, 0x04 deferred, 0x40 defer its free, 0x80 aligned
                      // (the word at +8 is 0 while the block is free)
    B_POOL = 0x09,
    B_REFS = 0x0A,    // reference count (signed byte)
    B_TAG = 0x0B,
    B_SIZE = 0x0C,    // bytes, header included
    B_STAMP = 0x10,   // freed blocks: g_CurrentActorFunc at the time; aligned ones: the padding
};
constexpr uint32_t g_CurrentActorFunc = 0x0023A5F4;
constexpr uint32_t DEFAULT_POOL = 0x0023A610;
constexpr uint32_t DEFER_HOLD = 0x0023B8FC, DEFER_FORCE = 0x0023B900;   // (Mem_FlushDeferred)

uint32_t pool_at(uint32_t i) { return POOLS + i * 0x18; }

void Mem_InitBlock(Ctx& ctx, uint32_t h, uint32_t size) {
    ctx.w32(h + B_SIZE, size);
    ctx.w32(h + B_FLAGS, 0);
    ctx.w32(h + B_PREV, 0);
    ctx.w32(h + B_NEXT, 0);
}

// Pool i covers size bytes from base (none: an empty pool).
void Mem_InitPool(Ctx& ctx, uint32_t i, uint64_t base64, uint32_t size) {
    const uint32_t p = pool_at(i), base = (uint32_t)base64;
    if (base64) {
        Mem_InitBlock(ctx, base, size);
        ctx.w32(base + B_FLAGS, 0);
    }
    ctx.w32(p + P_FREE, base);
    ctx.w32(p + P_AVAIL, size);
    ctx.w32(p + P_BASE, base);
    ctx.w32(p + P_SIZE, size);
    ctx.w32(p + P_DEFER, 0);
    ctx.w32(p + P_END, base + size);
}

}  // namespace

// size bytes from pool i (negative: the default pool), aligned to align when that's more
// than 16 (a power of two). The first free block that fits is split when more than 32
// bytes would be left. Returns the block (0: none fits, or size <= 0).
uint32_t Mem_Alloc(Ctx& ctx, int64_t i64, int64_t size, int64_t align) {
    if (i64 < 0) i64 = ctx.s32(DEFAULT_POOL);
    const uint32_t i = (uint32_t)i64, p = pool_at(i);
    if (size <= 0) return 0;
    int32_t need = (int32_t)((((uint32_t)size + 15) & ~15u) + 16);
    const bool small = align < 17;
    const uint32_t mask = 0u - (uint32_t)align;
    for (uint32_t link = p + P_FREE, h = ctx.u32(link); h; link = h, h = ctx.u32(h + B_NEXT)) {
        int32_t have = ctx.s32(h + B_SIZE);
        const int32_t was = have;
        if (have < need) continue;
        uint32_t block;
        uint8_t aligned = 0;
        if (small) {
            block = h + 16;
        } else {
            const uint32_t a = (h + (uint32_t)align + 15) & mask;
            const int32_t pad = (int32_t)(a - h - 16);
            const int32_t with = need + pad;
            if (have < with) continue;
            need = with;
            if (pad > 0) {
                aligned = 0x80;
                const uint32_t v = (uint32_t)pad | 0x80000000u;
                ctx.w32(a - 4, v);
                ctx.w32(h + B_STAMP, v);
                have = ctx.s32(h + B_SIZE);
            }
            block = a;
        }
        const uint32_t rest = h + (uint32_t)need;
        if (need + 32 < was) {   // split: the rest stays free, in this block's place in the list
            ctx.w32(h + B_SIZE, (uint32_t)need);
            ctx.w32(rest + B_PREV, h);
            const uint32_t next = ctx.u32(h + B_NEXT);
            const uint32_t after = h + (uint32_t)have;
            const uint32_t end = ctx.u32(p + P_END);
            ctx.w32(rest + B_SIZE, (uint32_t)(was - need));
            ctx.w32(rest + B_NEXT, next);
            if (after < end) ctx.w32(after + B_PREV, rest);
            ctx.w32(link, rest);
            ctx.w32(rest + B_FLAGS, 0);
            have = ctx.s32(h + B_SIZE);
        } else {
            ctx.w32(link, ctx.u32(h + B_NEXT));
        }
        const uint8_t flags = ctx.u8(h + B_FLAGS);
        ctx.w8(h + B_REFS, 1);
        ctx.w8(h + B_POOL, (uint8_t)i);
        ctx.w8(h + B_FLAGS, flags | 0x01 | aligned);
        const uint32_t avail = ctx.u32(p + P_AVAIL);
        ctx.w32(h + B_NEXT, ctx.u32(g_CurrentActorFunc));
        ctx.w32(p + P_AVAIL, avail - (uint32_t)have);
        return block;
    }
    return 0;
}

namespace {

// The block h goes back to pool p: merged with the free block before it, or put in the
// free list (kept by address); then merged with the free block after it.
void Mem_FreeToPool(Ctx& ctx, uint32_t p, uint32_t h) {
    ctx.w32(h + B_FLAGS, 0);
    ctx.w32(p + P_AVAIL, ctx.u32(p + P_AVAIL) + ctx.u32(h + B_SIZE));
    const uint32_t prev = ctx.u32(h + B_PREV);
    ctx.w32(h + B_STAMP, ctx.u32(g_CurrentActorFunc));
    uint32_t end;
    if (prev && ctx.u32(prev + B_FLAGS) == 0) {
        const uint32_t size = ctx.u32(h + B_SIZE);
        end = ctx.u32(p + P_END);
        const uint32_t next = h + size;
        if (next < end) {
            ctx.w32(next + B_PREV, prev);
            end = ctx.u32(p + P_END);
        }
        ctx.w32(prev + B_SIZE, ctx.u32(prev + B_SIZE) + size);
        h = prev;
    } else {
        uint32_t link = p + P_FREE;
        if (!link) {
            end = ctx.u32(p + P_END);
        } else {
            uint32_t next;
            for (;;) {
                next = ctx.u32(link + B_NEXT);
                if (h < next || !next) break;
                link = next;
            }
            ctx.w32(h + B_NEXT, next);
            end = ctx.u32(p + P_END);
            ctx.w32(link, h);
        }
    }
    const uint32_t size = ctx.u32(h + B_SIZE);
    const uint32_t next = h + size;
    if (next >= end || ctx.u32(next + B_FLAGS) != 0) return;
    const uint32_t next_size = ctx.u32(next + B_SIZE);
    const uint32_t after = next + next_size;
    if (after < end) ctx.w32(after + B_PREV, h);
    const uint32_t next_next = ctx.u32(next + B_NEXT);
    ctx.w32(h + B_SIZE, size + next_size);
    ctx.w32(h + B_NEXT, next_next);
}

// The block h waits in pool p's deferred list (Mem_FlushDeferred frees it).
void Mem_Defer(Ctx& ctx, uint32_t p, uint32_t h) {
    const uint32_t first = ctx.u32(p + P_DEFER);
    ctx.w32(p + P_DEFER, h);
    ctx.w32(h + B_NEXT, first);
    ctx.w8(h + B_FLAGS, ctx.u8(h + B_FLAGS) | 0x04);
}

// Frees the deferred blocks of the first two pools (not while DEFER_HOLD is set, unless
// DEFER_FORCE is).
void Mem_FlushDeferred(Ctx& ctx) {
    if (ctx.u32(DEFER_HOLD) != 0 && ctx.u32(DEFER_FORCE) == 0) return;
    for (uint32_t p = POOLS; p < POOLS + 0x30; p += 0x18) {
        for (uint32_t h = ctx.u32(p + P_DEFER); h;) {
            const uint32_t next = ctx.u32(h + B_NEXT);
            Mem_FreeToPool(ctx, p, h);
            h = next;
        }
        ctx.w32(p + P_DEFER, 0);
    }
}

}  // namespace

// The header of the block at b: 16 bytes before it, or, when the word before the block is
// negative (an aligned block), that many more (its low 31 bits) before.
uint32_t Mem_Header(Ctx& ctx, uint32_t b) {
    const int32_t w = ctx.s32(b - 4);
    if (w < 0) b -= (uint32_t)w & 0x7FFFFFFF;
    return b - 16;
}

namespace {

// The block goes back to its pool, or to the deferred list when it's flagged 0x40.
void give_back(Ctx& ctx, uint32_t h, uint8_t flags) {
    const uint32_t p = pool_at(ctx.u8(h + B_POOL));
    if (flags & 0x40) Mem_Defer(ctx, p, h);
    else Mem_FreeToPool(ctx, p, h);
}

}  // namespace

// One reference less, the block flagged freed; at no references it's given back. Returns
// the header.
uint32_t Mem_Free(Ctx& ctx, uint32_t b) {
    const uint32_t h = Mem_Header(ctx, b);
    const uint8_t refs = ctx.u8(h + B_REFS) - 1;
    ctx.w8(h + B_REFS, refs);
    const uint8_t flags = ctx.u8(h + B_FLAGS) | 0x02;
    ctx.w8(h + B_FLAGS, flags);
    if ((int8_t)refs <= 0) give_back(ctx, h, flags);
    return h;
}

// Gives the end of block b back to its pool, keeping size bytes (when more than 32 would be
// freed). Returns the header.
uint32_t Mem_Shrink(Ctx& ctx, uint32_t b, uint32_t size) {
    const uint32_t h = Mem_Header(ctx, b);
    const uint32_t keep = b + ((size + 31) & ~15u) - h;
    const uint32_t rest = h + keep;
    const uint32_t rest_size = ctx.u32(h + B_SIZE) - keep;
    if (rest_size < 33) return h;
    const uint32_t p = pool_at(ctx.u8(h + B_POOL));
    ctx.w32(rest + B_SIZE, rest_size);
    ctx.w32(rest + B_PREV, h);
    const uint32_t old_size = ctx.u32(h + B_SIZE);
    ctx.w32(rest + B_NEXT, 0);
    const uint32_t after = h + old_size;
    if (after < ctx.u32(p + P_END)) ctx.w32(after + B_PREV, rest);
    ctx.w32(h + B_SIZE, keep);
    Mem_FreeToPool(ctx, p, rest);
    return h;
}

// The largest block pool i could hand out (its largest free block, less the header).
uint32_t Mem_LargestFree(Ctx& ctx, uint32_t i) {
    uint32_t best = 0;
    for (uint32_t h = ctx.u32(pool_at(i) + P_FREE); h; h = ctx.u32(h + B_NEXT)) {
        const uint32_t size = ctx.u32(h + B_SIZE);
        if (best < size) best = size;
    }
    return best - 16;
}


uint32_t Mem_SetDeferFree(Ctx& ctx, uint32_t b) {
    const uint32_t h = Mem_Header(ctx, b);
    ctx.w8(h + B_FLAGS, ctx.u8(h + B_FLAGS) | 0x40);
    return h;
}

uint32_t Mem_SetTag(Ctx& ctx, uint32_t b, uint8_t tag) {
    const uint32_t h = Mem_Header(ctx, b);
    ctx.w8(h + B_TAG, tag);
    return h;
}

// The top heap: grows down from the address in TOP_HEAP, never freed block by block; each
// block has a 16-byte header {bytes, tag}.
constexpr uint32_t TOP_HEAP = 0x002C5E10;

uint32_t TopHeap_Alloc(Ctx& ctx, uint32_t size, uint32_t tag) {
    const uint32_t n = (size + 0x1F) & ~0xFu;
    const uint32_t top = ctx.u32(TOP_HEAP) - n;
    ctx.w32(TOP_HEAP, top);
    ctx.w32(top, n);
    ctx.w32(top + 4, tag);
    return top + 16;
}

// The same with the space for size bytes below the top aligned down to align (the header
// right below it, the block after it).
uint32_t TopHeap_AllocAligned(Ctx& ctx, uint32_t size, uint32_t tag, uint32_t align) {
    const uint32_t top0 = ctx.u32(TOP_HEAP);
    const uint32_t x = top0 - size;
    const uint32_t rem = align ? x % align : x;   // (the game traps on 0: teq)
    const uint32_t n = top0 - (x - rem) + 16;
    const uint32_t top = top0 - n;
    ctx.w32(TOP_HEAP, top);
    ctx.w32(top, n);
    ctx.w32(top + 4, tag);
    return top + 16;
}
}  // namespace decomp

using namespace decomp;

// ---- Entry points (registers in, registers out).

DECOMP(0x00121158, Mem_InitBlock_maybe, RET_NONE) { Mem_InitBlock(ctx, ctx.arg(0), ctx.arg(1)); }
DECOMP(0x00121170, Mem_InitPool_maybe, RET_NONE) { Mem_InitPool(ctx, ctx.arg(0), ctx.arg64(1), ctx.arg(2)); }
DECOMP(0x001211F0, Mem_Alloc_maybe, RET_V0) {
    ctx.ret(Mem_Alloc(ctx, (int64_t)ctx.arg64(0), (int64_t)ctx.arg64(1), (int64_t)ctx.arg64(2)));
}
DECOMP(0x00121360, Mem_FreeToPool_maybe, RET_NONE) { Mem_FreeToPool(ctx, ctx.arg(0), ctx.arg(1)); }
// (0x00121448, Mem_Defer, is reached only by `j` from the functions below: no entry of its own.)
DECOMP(0x00121468, Mem_Header_maybe, RET_V0) { ctx.ret(Mem_Header(ctx, ctx.arg(0))); }

// One reference more. (Not checked yet: nothing in the executable calls it.)
DECOMP(0x00121488, Mem_AddRef_maybe, RET_V0) {
    const uint32_t h = Mem_Header(ctx, ctx.arg(0));
    ctx.w8(h + B_REFS, ctx.u8(h + B_REFS) + 1);
    ctx.ret(h);
}

// One reference less; at none, the block is given back. (Not checked yet: nothing in the
// executable calls it.)
DECOMP(0x001214B0, Mem_Release_maybe, RET_V0) {
    const uint32_t h = Mem_Header(ctx, ctx.arg(0));
    const uint8_t refs = ctx.u8(h + B_REFS) - 1;
    ctx.w8(h + B_REFS, refs);
    if ((int8_t)refs <= 0) give_back(ctx, h, ctx.u8(h + B_FLAGS));
    ctx.ret(h);
}

// Mem_Free; nothing for a null pointer (v0 as it was).
DECOMP(0x00121528, Mem_Free_maybe, RET_V0) {
    if (ctx.arg64(0) == 0) return;
    ctx.ret(Mem_Free(ctx, ctx.arg(0)));
}

DECOMP(0x001215B8, Mem_SetDeferFree_maybe, RET_V0) { ctx.ret(Mem_SetDeferFree(ctx, ctx.arg(0))); }

DECOMP(0x001215E0, Mem_FlushDeferred_maybe, RET_NONE) { Mem_FlushDeferred(ctx); }
DECOMP(0x00121670, Mem_Shrink_maybe, RET_V0) { ctx.ret(Mem_Shrink(ctx, ctx.arg(0), ctx.arg(1))); }
DECOMP(0x00121728, Mem_LargestFree_maybe, RET_V0) { ctx.ret(Mem_LargestFree(ctx, ctx.arg(0))); }
DECOMP(0x00121770, Mem_PoolAvail_maybe, RET_V0) { ctx.ret(ctx.u32(pool_at(ctx.arg(0)) + P_AVAIL)); }

DECOMP(0x001217A0, Mem_SetTag_maybe, RET_V0) { ctx.ret(Mem_SetTag(ctx, ctx.arg(0), (uint8_t)ctx.arg(1))); }
DECOMP(0x00121C60, TopHeap_Alloc, RET_V0) { ctx.ret(TopHeap_Alloc(ctx, ctx.arg(0), ctx.arg(1))); }
DECOMP(0x00121C90, TopHeap_AllocAligned, RET_V0) {
    ctx.ret(TopHeap_AllocAligned(ctx, ctx.arg(0), ctx.arg(1), ctx.arg(2)));
}
