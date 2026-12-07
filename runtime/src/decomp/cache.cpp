// The resource cache (0x00122B00-0x0012314C): what the game has loaded, by a 32-bit id (a
// name hash with the kind of resource in its top byte). 16 binary trees of 16-byte nodes,
// by bits 3-6 of the id; the nodes come in blocks of 64 from the allocator and go back to a
// free list. Bit 31 of a stored id is the entry's lifetime (set: the stage's), not part of
// the id. A table of handlers by the id's top byte takes each resource as it's loaded
// (Cache_Load_maybe: the stage loader's records). See docs/DECOMP.md.
#include "cache.h"
#include "mem.h"

namespace decomp {
namespace {

constexpr uint32_t CACHE = 0x002847B0;
enum : uint32_t {
    C_BLOCKS = 0x00,    // blocks of nodes, newest first: {next, nodes used, 64 nodes}
    C_FREE = 0x04,      // free nodes (linked through N_LEFT)
    C_TREES = 0x08,     // 16 roots
    C_HANDLERS = 0x48,  // handlers registered
    C_LAST = 0x4C,      // the handler found last
    C_TABLE = 0x50,     // 16 handlers, 8 bytes: {kind, flags (1: also in region 3), -, -, function}
};
// A node.
enum : uint32_t {
    N_LEFT = 0x00,      // smaller ids
    N_RIGHT = 0x04,     // larger ids, and older entries with the same id
    N_ID = 0x08,
    N_VALUE = 0x0C,
};
constexpr uint32_t ID_MASK = 0x7FFFFFFF;
constexpr uint32_t MEMSET = 0x001EE358;

uint32_t tree(uint64_t id) { return CACHE + C_TREES + (((uint32_t)id >> 1) & 0x3C); }
// Where id goes from a node: < 0 left, > 0 right (bit 31 left out).
int32_t order(uint32_t id, uint32_t node_id) { return (int32_t)((id & ID_MASK) - (node_id & ID_MASK)); }

}  // namespace

void Cache_Reset(Ctx& ctx) {
    ctx.w32(CACHE + C_BLOCKS, 0);
    ctx.w32(CACHE + C_FREE, 0);
    ctx.tail(MEMSET, {CACHE + C_TREES, 0, 0x40});
}

// Every block of nodes back to the allocator, and the cache empty.
void Cache_FreeAll(Ctx& ctx) {
    {
        Frame f(ctx, 0x10);
        for (uint32_t b = ctx.u32(CACHE + C_BLOCKS); b;) {
            const uint32_t next = ctx.u32(b);
            Mem_Free(ctx, b);
            b = next;
        }
    }
    Cache_Reset(ctx);
}

// A node {id, value}: from the free list, else the newest block (a new one when it's full).
uint32_t Cache_NewNode(Ctx& ctx, uint32_t id, uint32_t value) {
    Frame f(ctx, 0x30);
    uint32_t n = ctx.u32(CACHE + C_FREE);
    if (n) {
        ctx.w32(CACHE + C_FREE, ctx.u32(n + N_LEFT));
    } else {
        uint32_t b = ctx.u32(CACHE + C_BLOCKS), used = 0;
        if (!b || (used = ctx.u32(b + 4)) == 0x40) {
            b = Mem_Alloc(ctx, 0, 0x408, 0x10);
            Mem_SetTag(ctx, b, 3);
            ctx.call(MEMSET, {b, 0, 0x408});
            used = ctx.u32(b + 4);
            ctx.w32(b, ctx.u32(CACHE + C_BLOCKS));
            ctx.w32(CACHE + C_BLOCKS, b);
        }
        ctx.w32(b + 4, used + 1);
        n = b + 8 + used * 16;
    }
    ctx.w32(n + N_ID, id);
    ctx.w32(n + N_VALUE, value);
    ctx.w32(n + N_RIGHT, 0);
    ctx.w32(n + N_LEFT, 0);
    return n;
}

// Adds {id, value}. An id already there keeps its node, which takes the new entry; the old
// one goes below it to the right (returns that node; 0 for a new one).
uint32_t Cache_Insert(Ctx& ctx, uint64_t id, uint64_t value) {
    Frame f(ctx, 0x20);
    const uint32_t root = tree(id);
    uint32_t n = ctx.u32(root);
    if (!n) {
        ctx.w32(root, Cache_NewNode(ctx, (uint32_t)id, (uint32_t)value));
        return 0;
    }
    for (;;) {
        const int32_t d = order((uint32_t)id, ctx.u32(n + N_ID));
        if (d == 0) break;
        const uint32_t link = n + (d < 0 ? N_LEFT : N_RIGHT);
        if (!ctx.u32(link)) {
            ctx.w32(link, Cache_NewNode(ctx, (uint32_t)id, (uint32_t)value));
            return 0;
        }
        n = ctx.u32(link);
    }
    const uint32_t old = Cache_NewNode(ctx, ctx.u32(n + N_ID), ctx.u32(n + N_VALUE));
    const uint32_t right = ctx.u32(n + N_RIGHT);
    ctx.w32(n + N_ID, (uint32_t)id);
    ctx.w32(old + N_RIGHT, right);
    ctx.w32(n + N_VALUE, (uint32_t)value);
    ctx.w32(n + N_RIGHT, old);
    return n;
}

// The node of id (the newest entry), or 0.
uint32_t Cache_Find(Ctx& ctx, uint64_t id) {
    for (uint32_t n = ctx.u32(tree(id)); n;) {
        const int32_t d = order((uint32_t)id, ctx.u32(n + N_ID));
        if (d == 0) return n;
        n = ctx.u32(n + (d < 0 ? N_LEFT : N_RIGHT));
    }
    return 0;
}

void Cache_FreeNode(Ctx& ctx, uint32_t n) {
    ctx.w32(n + N_LEFT, ctx.u32(CACHE + C_FREE));
    ctx.w32(CACHE + C_FREE, n);
}

// Unlinks the smallest node of the subtree at link (its right subtree takes its place).
uint32_t Cache_TakeMin(Ctx& ctx, uint32_t link) {
    uint32_t n = ctx.u32(link);
    while (ctx.u32(n + N_LEFT)) {
        link = n + N_LEFT;
        n = ctx.u32(n + N_LEFT);
    }
    ctx.w32(link, ctx.u32(n + N_RIGHT));
    return n;
}

// Removes the entry {id, value} (1), if there is one (0).
uint32_t Cache_Remove(Ctx& ctx, uint64_t id, uint64_t value) {
    Frame f(ctx, 0x20);
    uint32_t link = tree(id);
    for (uint32_t n = ctx.u32(link); n; n = ctx.u32(link)) {
        const int32_t d = order((uint32_t)id, ctx.u32(n + N_ID));
        if (d == 0 && (uint64_t)(int64_t)ctx.s32(n + N_VALUE) == value) {
            const uint32_t left = ctx.u32(n + N_LEFT), right = ctx.u32(n + N_RIGHT);
            if (!left) {
                ctx.w32(link, right);
            } else if (!right) {
                ctx.w32(link, left);
            } else {   // (both: the smallest on the right takes its place)
                const uint32_t m = Cache_TakeMin(ctx, n + N_RIGHT);
                ctx.w32(link, m);
                const uint32_t r = ctx.u32(n + N_RIGHT), l = ctx.u32(n + N_LEFT);
                ctx.w32(m + N_RIGHT, r);
                ctx.w32(ctx.u32(link) + N_LEFT, l);
            }
            Cache_FreeNode(ctx, n);
            return 1;
        }
        link = n + (d < 0 ? N_LEFT : N_RIGHT);
    }
    return 0;
}

// The value of id, or 0.
uint32_t Cache_Get(Ctx& ctx, uint64_t id) {
    Frame f(ctx, 0x10);
    const uint32_t n = Cache_Find(ctx, id);
    return n ? ctx.u32(n + N_VALUE) : 0;
}

// Adds {id, value}: returns value, or 0 when the id was there (the old entry is kept below).
uint64_t Cache_Set(Ctx& ctx, uint64_t id, uint64_t value) {
    Frame f(ctx, 0x10);
    return Cache_Insert(ctx, id, value) ? 0 : value;
}

// Swaps the values of two ids (when both are there). Returns the second one's node.
uint32_t Cache_Swap(Ctx& ctx, uint64_t a, uint64_t b) {
    Frame f(ctx, 0x20);
    const uint32_t na = Cache_Find(ctx, a);
    const uint32_t nb = Cache_Find(ctx, b);
    if (na && nb) {
        const uint32_t va = ctx.u32(na + N_VALUE), vb = ctx.u32(nb + N_VALUE);
        ctx.w32(na + N_VALUE, vb);
        ctx.w32(nb + N_VALUE, va);
    }
    return nb;
}

// Registers the handler of a kind of resource (an id's top byte). Bit 31 of flags: it's also
// called for region 3.
void Cache_AddHandler(Ctx& ctx, uint8_t kind, uint32_t fn, uint32_t flags) {
    const uint32_t h = CACHE + C_TABLE + ctx.u32(CACHE + C_HANDLERS) * 8;
    ctx.w8(h + 1, (uint8_t)(flags >> 31));
    ctx.w8(h + 0, kind);
    ctx.w32(h + 4, fn);
    ctx.w32(CACHE + C_HANDLERS, ctx.u32(CACHE + C_HANDLERS) + 1);
}

// The handler of id's kind (the last one found first), or 0.
uint32_t Cache_FindHandler(Ctx& ctx, uint64_t id) {
    const uint32_t kind = (uint32_t)id >> 24;
    const uint32_t last = ctx.u32(CACHE + C_LAST);
    if (ctx.u8(last) == kind) return last;
    for (int i = 0; i < 16; i++) {
        const uint32_t h = CACHE + C_TABLE + i * 8;
        if (ctx.u8(h) == kind) {
            ctx.w32(CACHE + C_LAST, h);
            return h;
        }
    }
    return 0;
}

// A resource just loaded (data, its id): its kind's handler takes it (region 3 only when the
// handler asks for it); unless the handler says otherwise (anything but 1), it's cached in
// region 1 (the id as it is) or any other but 0 (bit 31 set). Returns the handler's result
// (1 without one).
uint64_t Cache_Load(Ctx& ctx, uint64_t data, uint64_t id, uint64_t region, uint64_t arg) {
    Frame f(ctx, 0x30);
    uint64_t r = 1;
    if (const uint32_t h = Cache_FindHandler(ctx, id & ID_MASK); h && (region != 3 || (ctx.u8(h + 1) & 1))) {
        if (const uint32_t fn = ctx.u32(h + 4)) {
            ctx.set_arg64(0, data);
            ctx.set_arg64(1, id);
            ctx.set_arg64(2, region);
            ctx.set_arg64(3, arg);
            ctx.call(fn);
            r = ctx.v0_64();
        }
    }
    if (r != 1 || region == 0) return r;
    Cache_Set(ctx, id | (region == 1 ? 0 : 0xFFFFFFFF80000000ull), data);
    return 1;
}

}  // namespace decomp

using namespace decomp;

// ---- Entry points (registers in, registers out).

DECOMP(0x00122B00, Cache_Reset, RET_V0V1) { Cache_Reset(ctx); }
DECOMP(0x00122B30, Cache_FreeAll, RET_V0V1) { Cache_FreeAll(ctx); }
DECOMP(0x00122B70, Cache_NewNode, RET_V0) { ctx.ret(Cache_NewNode(ctx, ctx.arg(0), ctx.arg(1))); }
DECOMP(0x00122C50, Cache_Insert, RET_V0) { ctx.ret(Cache_Insert(ctx, ctx.arg64(0), ctx.arg64(1))); }
DECOMP(0x00122D50, Cache_Find, RET_V0) { ctx.ret(Cache_Find(ctx, ctx.arg64(0))); }
DECOMP(0x00122DC0, Cache_FreeNode, RET_NONE) { Cache_FreeNode(ctx, ctx.arg(0)); }
DECOMP(0x00122DD8, Cache_TakeMin, RET_V0) { ctx.ret(Cache_TakeMin(ctx, ctx.arg(0))); }
DECOMP(0x00122E18, Cache_Remove, RET_V0) { ctx.ret(Cache_Remove(ctx, ctx.arg64(0), ctx.arg64(1))); }
DECOMP(0x00122F18, Cache_Get, RET_V0) { ctx.ret(Cache_Get(ctx, ctx.arg64(0))); }
DECOMP(0x00122F48, Cache_Set, RET_V0) { ctx.ret64(Cache_Set(ctx, ctx.arg64(0), ctx.arg64(1))); }
DECOMP(0x00122F78, Cache_Delete_maybe, RET_V0) { ctx.ret(Cache_Remove(ctx, ctx.arg64(0), ctx.arg64(1))); }
DECOMP(0x00122F90, Cache_Swap, RET_V0) { ctx.ret(Cache_Swap(ctx, ctx.arg64(0), ctx.arg64(1))); }
DECOMP(0x00122FE8, Cache_AddHandler_maybe, RET_NONE) { Cache_AddHandler(ctx, (uint8_t)ctx.arg(0), ctx.arg(1), ctx.arg(2)); }
DECOMP(0x00123020, Cache_FindHandler_maybe, RET_V0) { ctx.ret(Cache_FindHandler(ctx, ctx.arg64(0))); }
DECOMP(0x00123078, Cache_Load_maybe, RET_V0) {
    ctx.ret64(Cache_Load(ctx, ctx.arg64(0), ctx.arg64(1), ctx.arg64(2), ctx.arg64(3)));
}
