// The script interpreter (0x00124750-0x00126938): the game's scripts (resource kind 2) are
// bytecode. A script has procedures (by number), a main block and a string table (decrypted
// when it's loaded); its code is a sequence of commands (each a 24-bit id looked up in tables
// of {id, function} the game registers), expressions (operands, then operators, evaluated on a
// small stack) and calls of procedures. Commands read their arguments through a cursor
// (Gcl_GetNextInt and friends) and their options (a letter, then values). Variables live in
// three areas (two of them with a saved copy). See docs/DECOMP.md.
//
// Several functions hand back values through addresses on the caller's stack, and some callers
// read them even when nothing was written (the end of the arguments): those outputs stay in the
// game's stack here, at the original's offsets, so a stale value reads back the same.
#include "cache.h"
#include "gcl.h"

namespace decomp {
namespace {

constexpr uint32_t ARGS = 0x002CF5B0;         // the argument cursor
constexpr uint32_t RESULT = 0x002CF5B4;       // the last result
constexpr uint32_t PROC_SEL = 0x002CF5B8;     // which variant of a procedure (bits 28-31 of its entry)
constexpr uint32_t ARG_SP = 0x002CF5BC;       // stack of the commands' argument ends
constexpr uint32_t ARG_STACK = 0x002CF5C0;
constexpr uint32_t FRAME_SP = 0x002CF620;     // stack of procedure frames
constexpr uint32_t FRAME_STACK = 0x002CF624;
constexpr uint32_t PROCS = 0x002873B0;        // the script: procedure table, its count, code, main
constexpr uint32_t P_COUNT = 0x002873B4;
constexpr uint32_t P_CODE = 0x002873B8;
constexpr uint32_t P_MAIN = 0x002873BC;
constexpr uint32_t HDR = 0x002873C0;          // its header, string offsets, strings, their end
constexpr uint32_t STR_OFFS = 0x002873C4;
constexpr uint32_t STR_DATA = 0x002873C8;
constexpr uint32_t STR_END = 0x002873CC;
constexpr uint32_t COMMANDS = 0x002873D0;     // tables of commands: {next, count, entries {id, fn}}
constexpr uint32_t LOCAL_VARS = 0x002873D8;   // 0x400 bytes
constexpr uint32_t SCRIPT_ID = 0x002877D8;    // the script the handler loads
constexpr uint32_t SCRIPT_TAG = 0x002C5EBC;
constexpr uint32_t SEED = 0x0023A670;
constexpr uint32_t VARS = 0x0023A678;         // pointers: variables, their copy, more, their copy
constexpr uint32_t VARS_SAVED = 0x0023A67C;
constexpr uint32_t VARS2 = 0x0023A680;
constexpr uint32_t VARS2_SAVED = 0x0023A684;
constexpr uint32_t MAIN_ARGS = 0x0023A668;
constexpr uint32_t BUILTINS = 0x0023A6B8;
constexpr uint32_t CUR_FUNC = 0x0023A5F4;     // the function running (g_CurrentActorFunc)
constexpr uint32_t MEMSET = 0x001EE358;
constexpr uint32_t MEMCPY = 0x001EE1A4;

uint64_t sx(uint32_t v) { return (uint64_t)(int64_t)(int32_t)v; }
uint32_t le32(Ctx& ctx, uint32_t a) {
    return ctx.u8(a) | ctx.u8(a + 1) << 8 | ctx.u8(a + 2) << 16 | (uint32_t)ctx.u8(a + 3) << 24;
}
uint32_t be32(Ctx& ctx, uint32_t a) {
    return (uint32_t)ctx.u8(a) << 24 | ctx.u8(a + 1) << 16 | ctx.u8(a + 2) << 8 | ctx.u8(a + 3);
}
// A variable's area, by bits 20-23 of its descriptor.
uint32_t area(Ctx& ctx, uint32_t desc) {
    switch (desc & 0xF00000) {
    case 0x800000: return ctx.u32(VARS);
    case 0x100000: return LOCAL_VARS;
    default: return ctx.u32(VARS2);
    }
}
uint32_t saved_area(Ctx& ctx, uint32_t desc) {
    return (desc & 0xF00000) == 0x800000 ? ctx.u32(VARS_SAVED) : ctx.u32(VARS2_SAVED);
}
bool is_array(uint32_t desc) { return ((desc >> 24) & 0xF0) == 0x20; }

}  // namespace

uint32_t Gcl_Decode(Ctx& ctx, uint32_t p, uint32_t type_at, uint32_t val_at);
uint32_t Gcl_Eval(Ctx& ctx, uint32_t p);
uint32_t Gcl_Exec(Ctx& ctx, uint64_t p, uint64_t args, uint64_t n);
uint32_t Gcl_WriteVar(Ctx& ctx, uint32_t p, uint64_t v);
uint32_t Gcl_ReadVar(Ctx& ctx, uint32_t p, uint32_t type_at, uint32_t out);

// ---- Lengths and values.

// A block's length: the low nibble, or the 1-3 bytes after it (0xD, 0xE, 0xF). Returns what
// follows.
uint32_t Gcl_SkipLen(Ctx& ctx, uint32_t p, uint32_t& len) {
    switch (ctx.u8(p) & 0xF) {
    case 0xE: len = ctx.u8(p + 1) | ctx.u8(p + 2) << 8; return p + 3;
    case 0xD: len = ctx.u8(p + 1); return p + 2;
    case 0xF: len = ctx.u8(p + 1) | ctx.u8(p + 2) << 8 | ctx.u8(p + 3) << 16; return p + 4;
    default: len = ctx.u8(p) & 0xF; return p + 1;
    }
}

// A command's argument length: a byte, or 15 bits in two (big-endian) when bit 7 is set.
uint32_t Gcl_CmdLen(Ctx& ctx, uint32_t p, uint32_t& len) {
    const uint32_t b = ctx.u8(p);
    if (b & 0x80) {
        len = ((b << 8) | ctx.u8(p + 1)) & 0x7FFF;
        return p + 2;
    }
    len = b;
    return p + 1;
}

// The frames of procedure calls: a frame ends with its argument list ({count, values}).
void Gcl_ResetFrames(Ctx& ctx) { ctx.w32(FRAME_SP, FRAME_STACK); }
uint32_t Gcl_PushFrame(Ctx& ctx, uint64_t args, uint32_t n) {
    if (!args) return 0;
    const uint32_t f = ctx.u32(FRAME_SP);
    ctx.w32(f + n * 4, (uint32_t)args);
    ctx.w32(FRAME_SP, f + n * 4 + 4);
    return f;
}
void Gcl_PopFrame(Ctx& ctx, uint64_t f) {
    if (f) ctx.w32(FRAME_SP, (uint32_t)f);
}
// Argument i of the procedure running (0: the last result).
uint32_t Gcl_Param(Ctx& ctx, uint32_t i) {
    if (!i) return ctx.u32(RESULT);
    const uint32_t args = ctx.u32(ctx.u32(FRAME_SP) - 4);
    return ctx.u32(ctx.u32(args + 4) + i * 4 - 4);
}
uint32_t Gcl_Local(Ctx& ctx, uint32_t i) { return ctx.u32(ctx.u32(FRAME_SP) - i * 4 - 4); }
void Gcl_SetLocal(Ctx& ctx, uint32_t i, uint32_t v) { ctx.w32(ctx.u32(FRAME_SP) - i * 4 - 4, v); }

void Gcl_ResetArgStack(Ctx& ctx) { ctx.w32(ARG_SP, ARG_STACK); }
void Gcl_PushArgs(Ctx& ctx, uint32_t end) {
    const uint32_t s = ctx.u32(ARG_SP);
    ctx.w32(s, end);
    ctx.w32(ARG_SP, s + 4);
}
void Gcl_PopArgs(Ctx& ctx) { ctx.w32(ARG_SP, ctx.u32(ARG_SP) - 4); }
void Gcl_SetCursor(Ctx& ctx, uint32_t p) { ctx.w32(ARGS, p); }

// The string table's entry i.
uint32_t Gcl_String(Ctx& ctx, uint32_t i) {
    return ctx.u32(STR_DATA) + (le32(ctx, ctx.u32(STR_OFFS) + i * 4) & 0x7FFFFFFF);
}

// One value at p: its type to type_at, the value to val_at (nothing for some types). Types:
// 0 end, 1 short, 2-4 byte, 6 24 bits, 7 string (8-bit length), 8 16 bits, 9/0xA/0xD 32 bits,
// 0xE a string from the table (becomes 7); 0x10/0x20 a variable, 0x30 an expression, 0x40 an
// argument, 0x50 an option (its letter in bits 16-23), 0x80 a block, 0x90 a local, 0xC0-0xFF a
// small number (the low 6 bits - 1). Returns what follows (0 at the end).
uint32_t Gcl_Decode(Ctx& ctx, uint32_t p, uint32_t type_at, uint32_t val_at) {
    Frame f(ctx, 0x30);
    const uint32_t b = ctx.u8(p);
    if ((b & 0xC0) == 0xC0) {
        ctx.w32(type_at, 9);
        ctx.w32(val_at, (ctx.u8(p) & 0x3F) - 1);
        return p + 1;
    }
    const uint32_t hi = b & 0xF0;
    if (!hi) {
        ctx.w32(type_at, b);
        const uint32_t q = p + 1;
        switch (b) {
        case 0x0: return 0;
        case 0x1: ctx.w32(val_at, (uint32_t)(int32_t)(int16_t)(ctx.u8(q) | ctx.u8(q + 1) << 8)); return p + 3;
        case 0x2: case 0x3: case 0x4: ctx.w32(val_at, ctx.u8(q)); return p + 2;
        case 0x6: ctx.w32(val_at, ctx.u8(q) | ctx.u8(q + 1) << 8 | ctx.u8(q + 2) << 16); return p + 4;
        case 0x7: ctx.w32(val_at, q + 1); return q + ctx.u8(q) + 1;
        case 0x8: ctx.w32(val_at, ctx.u8(q) | ctx.u8(q + 1) << 8); return p + 3;
        case 0x9: case 0xA: case 0xD: ctx.w32(val_at, le32(ctx, q)); return p + 5;
        case 0xE:
            ctx.w32(val_at, Gcl_String(ctx, ctx.u8(q) | ctx.u8(q + 1) << 8));
            ctx.w32(type_at, 7);
            return p + 3;
        default: return p + 1;   // (5, 0xB, 0xC, 0xF: no value)
        }
    }
    ctx.w32(type_at, hi);
    uint32_t len;
    switch (hi) {
    case 0x40: {
        uint32_t i = b & 0xF, q = p;
        if (i == 0xF) {
            i = ctx.u8(p + 1) + 0xF;
            q = p + 1;
        }
        ctx.w32(val_at, Gcl_Param(ctx, i));
        ctx.w32(type_at, 9);
        return q + 1;
    }
    case 0x90:
        ctx.w32(val_at, Gcl_Local(ctx, b & 0xF));
        ctx.w32(type_at, 9);
        return p + 1;
    case 0x10: case 0x20: return Gcl_ReadVar(ctx, p, type_at, val_at);
    case 0x30: {
        const uint32_t q = Gcl_SkipLen(ctx, p, len);
        ctx.w32(val_at, Gcl_Eval(ctx, q));
        return q + len;
    }
    case 0x80: {
        const uint32_t q = Gcl_SkipLen(ctx, p, len);
        ctx.w32(val_at, q);
        return q + len;
    }
    case 0x50: {
        const uint32_t q = Gcl_SkipLen(ctx, p, len);
        ctx.w32(type_at, ctx.u32(type_at) | ctx.u8(q) << 16);
        ctx.w32(val_at, q + 1);
        return q + len;
    }
    default: return p;   // (0x60, 0x70, 0xA0, 0xB0: not values)
    }
}

// ---- Arguments and options.

// The option with letter c among the running command's (from the end of its arguments):
// the cursor moves to its values, which are returned (0: none).
uint32_t Gcl_GetOption(Ctx& ctx, int32_t c) {
    Frame f(ctx, 0x30);
    uint32_t p = ctx.u32(ctx.u32(ARG_SP) - 4);
    for (;;) {
        p = Gcl_Decode(ctx, p, f.at(0), f.at(4));
        const uint32_t t = ctx.u32(f.at(0));
        if (!t) return 0;
        if ((t & 0xF0) == 0x50 && ((int32_t)t >> 16) == c) {
            const uint32_t v = ctx.u32(f.at(4));
            ctx.w32(ARGS, v);
            return v;
        }
    }
}

// The next option from the cursor: its letter (0: none); the cursor moves to its values.
uint32_t Gcl_NextOption(Ctx& ctx) {
    Frame f(ctx, 0x30);
    uint32_t p = ctx.u32(ARGS);
    if (!p || !ctx.u8(p)) return 0;
    for (;;) {
        p = Gcl_Decode(ctx, p, f.at(0), f.at(4));
        const uint32_t t = ctx.u32(f.at(0));
        if (!t) return 0;
        if ((t & 0xF0) == 0x50) {
            ctx.w32(ARGS, ctx.u32(f.at(4)));
            return (uint32_t)((int32_t)t >> 16);
        }
    }
}

uint32_t Gcl_ReadValue(Ctx& ctx, uint32_t p) {
    Frame f(ctx, 0x20);
    ctx.w32(ARGS, Gcl_Decode(ctx, p, f.at(0), f.at(4)));
    return ctx.u32(f.at(4));
}
uint32_t Gcl_ReadVec3(Ctx& ctx, uint32_t p, uint32_t out) {
    Frame f(ctx, 0x30);
    for (int i = 0; i < 3; i++) {
        p = Gcl_Decode(ctx, p, f.at(0), f.at(4));
        ctx.w32(out + i * 4, ctx.u32(f.at(4)));
    }
    ctx.w32(ARGS, p);
    return 0;
}
uint32_t Gcl_ReadVec3s(Ctx& ctx, uint32_t p, uint32_t out) {
    Frame f(ctx, 0x30);
    for (int i = 0; i < 3; i++) {
        p = Gcl_Decode(ctx, p, f.at(0), f.at(4));
        ctx.w16(out + i * 2, ctx.u16(f.at(4)));
    }
    ctx.w32(ARGS, p);
    return 0;
}
uint32_t Gcl_ReadString(Ctx& ctx, uint32_t p) {
    Frame f(ctx, 0x20);
    if (!p) return 0;
    const uint32_t q = Gcl_Decode(ctx, p, f.at(0), f.at(4));
    ctx.w32(ARGS, q);
    return q ? ctx.u32(f.at(4)) : 0;
}
uint32_t Gcl_ReadS16(Ctx& ctx, uint32_t p) {
    const int16_t v = (int16_t)(ctx.u8(p + 1) | ctx.u8(p + 2) << 8);
    ctx.w32(ARGS, p + 3);
    return (uint32_t)(int32_t)v;
}
// Skips the rest of the arguments; the cursor ends at 0.
uint32_t Gcl_SkipArgs(Ctx& ctx, uint32_t p) {
    Frame f(ctx, 0x20);
    do p = Gcl_Decode(ctx, p, f.at(0), f.at(4));
    while (ctx.u32(f.at(0)));
    ctx.w32(ARGS, 0);
    return p;
}

// The cursor, unless the arguments end there (0, or an option comes next).
uint32_t Gcl_GetArgs(Ctx& ctx) {
    const uint32_t p = ctx.u32(ARGS);
    if (!p) return 0;
    const uint32_t b = ctx.u8(p);
    return b == 0 || (b & 0xF0) == 0x50 ? 0 : p;
}
uint32_t Gcl_GetNextInt(Ctx& ctx) { return Gcl_ReadValue(ctx, Gcl_GetArgs(ctx)); }
// An option's value (dflt when it isn't there).
uint64_t Gcl_GetOptionInt(Ctx& ctx, int32_t c, uint64_t dflt) {
    {
        Frame f(ctx, 0x10);
        if (!Gcl_GetOption(ctx, c)) return dflt;
    }
    return sx(Gcl_GetNextInt(ctx));
}

// ---- Commands.

void Gcl_ResetStacks(Ctx& ctx) {
    Gcl_ResetFrames(ctx);
    Gcl_ResetArgStack(ctx);
}
void Gcl_ResetCommands(Ctx& ctx) { ctx.w32(COMMANDS, 0); }
uint32_t Gcl_AddCommands(Ctx& ctx, uint32_t table) {
    ctx.w32(table, ctx.u32(COMMANDS));
    ctx.w32(COMMANDS, table);
    return 0;
}
// Takes a table out of the list: 0, or -1 when it isn't there (also when it was the first).
uint32_t Gcl_RemoveCommands(Ctx& ctx, uint32_t table) {
    uint32_t n = ctx.u32(COMMANDS);
    if (n == table) {
        n = ctx.u32(table);
        ctx.w32(COMMANDS, n);
    }
    for (uint32_t prev = n; n; prev = n, n = ctx.u32(n)) {
        if (n == table) {
            ctx.w32(prev, ctx.u32(table));
            return 0;
        }
    }
    return 0xFFFFFFFF;
}
// The entry {id, function} of a command, or 0.
uint32_t Gcl_FindCommand(Ctx& ctx, uint64_t id) {
    for (uint32_t t = ctx.u32(COMMANDS); t; t = ctx.u32(t)) {
        uint32_t e = ctx.u32(t + 8);
        for (int32_t n = ctx.s32(t + 4); n > 0; n--, e += 8)
            if (sx(ctx.u32(e)) == id) return e;
    }
    return 0;
}
// Runs the command at p (its id, then its arguments): its function gets the arguments with the
// cursor on them. Returns what the function returns (1: return from the block).
uint64_t Gcl_RunCommand(Ctx& ctx, uint32_t p) {
    Frame f(ctx, 0x30);
    const uint32_t cmd = Gcl_FindCommand(ctx, ctx.u8(p) | ctx.u8(p + 1) << 8 | ctx.u8(p + 2) << 16);
    uint32_t len;
    const uint32_t args = Gcl_CmdLen(ctx, p + 3, len);
    Gcl_PushArgs(ctx, args + len);
    Gcl_SetCursor(ctx, args);
    const uint32_t fn = ctx.u32(cmd + 4);
    const uint32_t running = ctx.u32(CUR_FUNC);
    ctx.w32(CUR_FUNC, fn);
    ctx.set_arg(0, args);
    ctx.call(fn);
    const uint64_t r = ctx.v0_64();
    ctx.w32(CUR_FUNC, running);
    Gcl_PopArgs(ctx);
    return r;
}

// ---- Procedures and blocks.

void Gcl_SetProcSel(Ctx& ctx, uint32_t v) { ctx.w32(PROC_SEL, v); }
// Words up to -1: their count; returns what follows.
uint32_t Gcl_CountWords(Ctx& ctx, uint32_t p, uint32_t& n) {
    n = 0;
    while (ctx.u32(p) != 0xFFFFFFFF) {
        p += 4;
        n++;
    }
    return p + 4;
}
// Procedure id's code (bit 15: the first of its entries for the variant in PROC_SEL); its type
// to type_at.
uint32_t Gcl_ProcAddr(Ctx& ctx, uint64_t id, uint32_t type_at) {
    if (!id) return 0;
    uint32_t e = ctx.u32(PROCS) + (((uint32_t)id & 0x7FFF) - 1) * 4;
    if (id & 0x8000)
        while ((ctx.u32(e) >> 28) != ctx.u32(PROC_SEL)) e += 4;
    const uint32_t w = ctx.u32(e);
    ctx.w32(type_at, (w >> 24) & 0xF);
    return ctx.u32(P_CODE) + (w & 0xFFFFFF);
}

namespace {
uint32_t after_exec(Ctx& ctx, uint32_t r) {
    if (r != 1) {
        ctx.w32(RESULT, 0);
        return 0;
    }
    return ctx.u32(RESULT);
}
}  // namespace

// Runs a block with args (none: the main one's); the result, or 0 unless it returned.
uint32_t Gcl_RunProc(Ctx& ctx, uint64_t p, uint64_t args, uint64_t n) {
    Frame f(ctx, 0x10);
    return after_exec(ctx, Gcl_Exec(ctx, p, args ? args : MAIN_ARGS, n));
}
uint32_t Gcl_RunWith(Ctx& ctx, uint64_t p, uint64_t args) {
    Frame f(ctx, 0x10);
    return after_exec(ctx, Gcl_Exec(ctx, p, args, 0));
}
uint32_t Gcl_CallProc(Ctx& ctx, uint64_t id, uint64_t args) {
    Frame f(ctx, 0x20);
    const uint32_t a = Gcl_ProcAddr(ctx, id, f.at(0));
    uint32_t len;
    const uint32_t body = Gcl_SkipLen(ctx, a, len);
    return Gcl_RunProc(ctx, body, args, sx(ctx.u32(f.at(0))));
}
// A call in the code: the procedure (16 bits), then its arguments.
uint32_t Gcl_CallInline(Ctx& ctx, uint32_t p) {
    Frame f(ctx, 0x80);
    const int32_t id = (int16_t)(ctx.u8(p) | ctx.u8(p + 1) << 8);
    uint32_t q = p + 2, out = f.at(0), n = 0;
    for (;;) {
        q = Gcl_Decode(ctx, q, f.at(0x50), f.at(0x54));
        if (!ctx.u32(f.at(0x50))) break;
        n++;
        ctx.w32(out, ctx.u32(f.at(0x54)));
        out += 4;
    }
    ctx.w16(f.at(0x40), (uint16_t)n);
    ctx.w32(f.at(0x44), f.at(0));
    return Gcl_CallProc(ctx, sx((uint32_t)id), sx(f.at(0x40)));
}

// A block: commands (0x60), expressions (0x30: the result) and calls (0x70) up to the end (0).
// Returns 1 when a command returned 1.
uint32_t Gcl_RunBlock(Ctx& ctx, uint32_t p) {
    Frame f(ctx, 0x60);
    if (!p) return 0;
    for (;;) {
        const uint32_t t = ctx.u8(p) & 0xF0;
        uint32_t len;
        if (t == 0x60) {
            const uint32_t q = Gcl_SkipLen(ctx, p, len);
            if (Gcl_RunCommand(ctx, q) == 1) return 1;
            p = q + len;
        } else if (t == 0x30) {
            const uint32_t q = Gcl_SkipLen(ctx, p, len);
            ctx.w32(RESULT, Gcl_Eval(ctx, q));
            p = q + len;
        } else if (t == 0x70) {
            const uint32_t q = Gcl_SkipLen(ctx, p, len);
            ctx.w32(RESULT, Gcl_CallInline(ctx, q));
            p = q + len;
        } else if (t == 0) {
            return 0;
        }
        // (Anything else: the original doesn't move on either.)
        if (!p) return 0;
    }
}

uint32_t Gcl_Exec(Ctx& ctx, uint64_t p, uint64_t args, uint64_t n) {
    Frame f(ctx, 0x20);
    const uint32_t frame = Gcl_PushFrame(ctx, args, (uint32_t)n);
    const uint32_t r = Gcl_RunBlock(ctx, (uint32_t)p);
    Gcl_PopFrame(ctx, frame);
    return r;
}

uint32_t Gcl_RunMain(Ctx& ctx) {
    Frame f(ctx, 0x20);
    uint32_t len;
    const uint32_t q = Gcl_SkipLen(ctx, ctx.u32(P_MAIN), len);
    return Gcl_RunWith(ctx, q, MAIN_ARGS);
}

// Binary search of 8-byte entries {key, value} (n of them), or 0.
uint32_t Gcl_Search(Ctx& ctx, uint32_t table, uint64_t key, int32_t n) {
    int32_t lo = 0, hi = n - 1;
    if (hi > 0) {
        do {
            const int32_t mid = (lo + hi) / 2;
            if (sx(ctx.u32(table + (uint32_t)mid * 8)) < key) lo = mid + 1;
            else hi = mid;
        } while (lo < hi);
    }
    const uint32_t e = table + (uint32_t)lo * 8;
    return sx(ctx.u32(e)) == key ? e : 0;
}

// ---- Loading a script.

void Gcl_SetSeed(Ctx& ctx, uint32_t v) { ctx.w32(SEED, v); }
uint32_t Gcl_Rand(Ctx& ctx) {
    const uint32_t x = ctx.u32(SEED) * 0x7D2B89DDu + 0xCF9;
    ctx.w32(SEED, x);
    return x >> 15;
}
void Gcl_Decrypt(Ctx& ctx, uint32_t key, uint32_t p, int32_t n) {
    Frame f(ctx, 0x20);
    Gcl_SetSeed(ctx, key);
    for (; n > 0; n--, p++) ctx.w8(p, ctx.u8(p) ^ (uint8_t)Gcl_Rand(ctx));
}
// The script at p: {tag, procedure table up to -1, header {code, string offsets, strings,
// end, key}}; strings decrypted with the key (then cleared).
uint32_t Gcl_Load(Ctx& ctx, uint32_t p) {
    Frame f(ctx, 0x40);
    ctx.w32(SCRIPT_TAG, le32(ctx, p));
    uint32_t count;
    const uint32_t hdr = Gcl_CountWords(ctx, p + 4, count);
    ctx.w32(PROCS, p + 4);
    ctx.w32(HDR, hdr);
    ctx.w32(P_COUNT, count);
    ctx.w32(STR_OFFS, hdr + le32(ctx, hdr + 4));
    const uint32_t strings = hdr + le32(ctx, hdr + 8);
    ctx.w32(STR_DATA, strings);
    const uint32_t end = hdr + le32(ctx, hdr + 0xC);
    ctx.w32(STR_END, end);
    const uint32_t code = hdr + le32(ctx, hdr);
    if (const uint32_t key = le32(ctx, hdr + 0x10)) {
        Gcl_Decrypt(ctx, key, strings, (int32_t)(end - strings));
        ctx.call(MEMSET, {hdr + 0x10, 0, 4});
    }
    ctx.w32(P_CODE, code + 4);
    ctx.w32(P_MAIN, code + le32(ctx, code) + 8);
    return 0;
}
void Gcl_SaveScript(Ctx& ctx, uint32_t out) {
    for (uint32_t i = 0; i < 16; i += 4) {
        ctx.w32(out + i, ctx.u32(PROCS + i));
        ctx.w32(out + 0x10 + i, ctx.u32(HDR + i));
    }
}
void Gcl_RestoreScript(Ctx& ctx, uint32_t in) {
    for (uint32_t i = 0; i < 16; i += 4) {
        ctx.w32(PROCS + i, ctx.u32(in + i));
        ctx.w32(HDR + i, ctx.u32(in + 0x10 + i));
    }
}

// ---- Variables.

void Gcl_ClearVars(Ctx& ctx) {
    {
        Frame f(ctx, 0x10);
        ctx.call(MEMSET, {ctx.u32(VARS2), 0, 0x1800});
    }
    ctx.tail(MEMSET, {ctx.u32(VARS), 0, 0x3178});
}
void Gcl_SaveVars(Ctx& ctx) {
    {
        Frame f(ctx, 0x10);
        ctx.call(MEMCPY, {ctx.u32(VARS_SAVED), ctx.u32(VARS), 0x3178});
    }
    ctx.tail(MEMCPY, {ctx.u32(VARS2_SAVED), ctx.u32(VARS2), 0x1800});
}
void Gcl_RestoreVars(Ctx& ctx) {
    {
        Frame f(ctx, 0x10);
        ctx.call(MEMCPY, {ctx.u32(VARS), ctx.u32(VARS_SAVED), 0x3178});
    }
    ctx.tail(MEMCPY, {ctx.u32(VARS2), ctx.u32(VARS2_SAVED), 0x1800});
}
// Clears the variables but the first 0x34 bytes, then saves them.
void Gcl_ResetVars(Ctx& ctx) {
    {
        Frame f(ctx, 0x10);
        ctx.call(MEMSET, {ctx.u32(VARS2), 0, 0x1800});
        ctx.call(MEMSET, {ctx.u32(VARS) + 0x34, 0, 0x3144});
    }
    Gcl_SaveVars(ctx);
}
void Gcl_ClearLocalVars(Ctx& ctx) { ctx.tail(MEMSET, {LOCAL_VARS, 0, 0x400}); }

// Element idx of the variable at base (its descriptor's type in bits 24-27: 1 short, 2/3 byte,
// 4 bit (from bit (desc >> 16) & 0xF), 6/9 word, 8 24 bits) to out (nothing for other types).
void Gcl_ReadRaw(Ctx& ctx, uint32_t base, uint32_t desc, uint32_t idx, uint32_t out) {
    switch ((desc >> 24) & 0xF) {
    case 1: ctx.w32(out, (uint32_t)(int32_t)ctx.s16(base + idx * 2)); break;
    case 2: case 3: ctx.w32(out, ctx.u8(base + idx)); break;
    case 4: {
        const int32_t i = (int32_t)idx + (int32_t)((desc >> 16) & 0xF);
        const int32_t byte = (i < 0 ? i + 7 : i) >> 3;
        const uint32_t bit = (uint32_t)(i - byte * 8) & 31;
        ctx.w32(out, (ctx.u8(base + (uint32_t)byte) & (1u << bit)) != 0);
        break;
    }
    case 6: case 9: ctx.w32(out, le32(ctx, base + idx * 4)); break;
    case 8: {
        const uint32_t a = base + idx * 4;
        ctx.w32(out, ctx.u8(a) | ctx.u8(a + 1) << 8 | ctx.u8(a + 2) << 16);
        break;
    }
    default: break;
    }
}
void Gcl_WriteRaw(Ctx& ctx, uint32_t base, uint32_t desc, uint32_t idx, uint64_t v) {
    switch ((desc >> 24) & 0xF) {
    case 1: ctx.w16(base + idx * 2, (uint16_t)v); break;
    case 2: case 3: ctx.w8(base + idx, (uint8_t)v); break;
    case 4: {
        const int32_t i = (int32_t)idx + (int32_t)((desc >> 16) & 0xF);
        const int32_t byte = (i < 0 ? i + 7 : i) >> 3;
        const uint8_t mask = (uint8_t)(1u << ((uint32_t)(i - byte * 8) & 31));
        const uint32_t a = base + (uint32_t)byte;
        ctx.w8(a, v ? ctx.u8(a) | mask : ctx.u8(a) & ~mask);
        break;
    }
    case 6: case 9: ctx.w32(base + idx * 4, (uint32_t)v); break;
    case 8: {
        const uint32_t a = base + idx * 4;
        ctx.w8(a, (uint8_t)v);
        ctx.w8(a + 2, (uint8_t)(v >> 16));
        ctx.w8(a + 1, (uint8_t)(v >> 8));
        break;
    }
    default: break;
    }
}

// A variable in the code: a 4-byte big-endian descriptor (type, area, offset), then for arrays
// (0x2_) two values, the second the index. Its value to out, its type to type_at.
uint32_t Gcl_ReadVar(Ctx& ctx, uint32_t p, uint32_t type_at, uint32_t out) {
    Frame f(ctx, 0x40);
    const uint32_t desc = be32(ctx, p);
    ctx.w32(type_at, (desc >> 24) & 0xF);
    const uint32_t base = area(ctx, desc) + (desc & 0xFFFF);
    uint32_t next;
    if (is_array(desc)) {
        next = Gcl_Decode(ctx, p + 4, f.at(0), f.at(4));
        next = Gcl_Decode(ctx, next, f.at(0), f.at(8));
    } else {
        ctx.w32(f.at(8), 0);
        next = p + 4;
    }
    Gcl_ReadRaw(ctx, base, desc, ctx.u32(f.at(8)), out);
    return next;
}
uint32_t Gcl_WriteVar(Ctx& ctx, uint32_t p, uint64_t v) {
    Frame f(ctx, 0x40);
    const uint32_t desc = be32(ctx, p);
    const uint32_t base = area(ctx, desc) + (desc & 0xFFFF);
    uint32_t next;
    if (is_array(desc)) {
        next = Gcl_Decode(ctx, p + 4, f.at(0), f.at(4));
        next = Gcl_Decode(ctx, next, f.at(0), f.at(8));
    } else {
        ctx.w32(f.at(8), 0);
        next = p + 4;
    }
    Gcl_WriteRaw(ctx, base, desc, ctx.u32(f.at(8)), v);
    return next;
}
// A variable's descriptor to out (8 bytes: the 4, then the array's two values, or {1, 0}).
uint32_t Gcl_ReadVarDesc(Ctx& ctx, uint32_t p, uint32_t out) {
    Frame f(ctx, 0x30);
    ctx.call(MEMCPY, {out, p, 4});
    if ((ctx.u8(out) & 0xF0) == 0x20) {
        uint32_t q = Gcl_Decode(ctx, p + 4, f.at(0), f.at(4));
        q = Gcl_Decode(ctx, q, f.at(0), f.at(8));
        ctx.w16(out + 4, ctx.u16(f.at(4)));
        ctx.w16(out + 6, ctx.u16(f.at(8)));
        return q;
    }
    ctx.w16(out + 6, 0);
    ctx.w16(out + 4, 1);
    return p + 4;
}
void Gcl_WriteByDesc(Ctx& ctx, uint32_t d, uint32_t idx, uint64_t v) {
    const uint32_t desc = be32(ctx, d);
    const uint32_t base = area(ctx, desc) + (desc & 0xFFFF);
    if (is_array(desc)) idx += ctx.u16(d + 6);
    Gcl_WriteRaw(ctx, base, desc, idx, v);
}
uint32_t Gcl_ReadByDesc(Ctx& ctx, uint32_t d, uint32_t idx) {
    Frame f(ctx, 0x20);
    const uint32_t desc = be32(ctx, d);
    const uint32_t base = area(ctx, desc) + (desc & 0xFFFF);
    if (is_array(desc)) idx += ctx.u16(d + 6);
    Gcl_ReadRaw(ctx, base, desc, idx, f.at(0));
    return ctx.u32(f.at(0));
}
// Copies a variable's value to its saved copy.
uint32_t Gcl_SaveVar(Ctx& ctx, uint32_t p) {
    Frame f(ctx, 0x30);
    const uint32_t d = f.at(0);
    const uint32_t next = Gcl_ReadVarDesc(ctx, p, d);
    const uint32_t v = Gcl_ReadByDesc(ctx, d, 0);
    const uint32_t desc = be32(ctx, d);
    const uint32_t idx = is_array(desc) ? ctx.u16(d + 6) : 0;
    Gcl_WriteRaw(ctx, saved_area(ctx, desc) + (desc & 0xFFFF), desc, idx, sx(v));
    return next;
}
// A variable's saved value.
uint32_t Gcl_ReadSavedVar(Ctx& ctx, uint32_t p) {
    Frame f(ctx, 0x30);
    const uint32_t d = f.at(0);
    Gcl_ReadVarDesc(ctx, p, d);
    const uint32_t desc = be32(ctx, d);
    const uint32_t idx = is_array(desc) ? ctx.u16(d + 6) : 0;
    Gcl_ReadRaw(ctx, saved_area(ctx, desc) + (desc & 0xFFFF), desc, idx, f.at(0x10));
    return ctx.u32(f.at(0x10));
}

// ---- Expressions.

// Operator op on a and b (as the EE's instructions give them).
uint64_t Gcl_Op(uint32_t op, uint64_t a, uint64_t b) {
    const uint32_t x = (uint32_t)a, y = (uint32_t)b;
    switch (op) {
    case 1: return sx(0 - y);
    case 2: return b == 0;
    case 3: return ~b;
    case 4: return sx(x + y);
    case 5: return sx(x - y);
    case 6: return sx((uint32_t)((int64_t)(int32_t)x * (int32_t)y));
    case 7:
    case 8: {
        // (A zero divisor traps on the EE.)
        if (!y) return 0;
        if ((int32_t)x == INT32_MIN && (int32_t)y == -1) return op == 7 ? sx(x) : 0;
        return sx((uint32_t)(op == 7 ? (int32_t)x / (int32_t)y : (int32_t)x % (int32_t)y));
    }
    case 9: return sx(x << (y & 31));
    case 10: return sx(x >> (y & 31));
    case 11: return a == b;
    case 12: return a != b;
    case 13: return (int64_t)a < (int64_t)b;
    case 14: return !((int64_t)b < (int64_t)a);
    case 15: return (int64_t)b < (int64_t)a;
    case 16: return !((int64_t)a < (int64_t)b);
    case 17: return a | b;
    case 18: return a & b;
    case 19: return a ^ b;
    case 20: return a != 0 || b != 0;
    case 21: return a != 0 ? b != 0 : 0;
    case 23: return b;
    default: return 0;   // (0, 22 (the assignment: Gcl_Eval) and 24-31)
    }
}

// An expression: operands pushed (8 bytes each: the value and where it came from) until an
// operator (0xA0-0xBF) takes the top two; operator 0 ends it (the top is the result).
uint32_t Gcl_Eval(Ctx& ctx, uint32_t p) {
    Frame f(ctx, 0xA0);
    const uint32_t type_at = f.at(0x40), val_at = f.at(0x44);
    uint32_t top = f.at(0);
    for (;;) {
        const uint32_t b = ctx.u8(p);
        ctx.w32(type_at, b);
        if ((b & 0xE0) != 0xA0) {
            ctx.w32(top + 4, p);
            p = Gcl_Decode(ctx, p, type_at, val_at);
            uint32_t v;
            if (ctx.u32(type_at) == 0x80) {
                Gcl_Exec(ctx, sx(ctx.u32(val_at)), 0, 0);
                v = ctx.u32(RESULT);
            } else {
                v = ctx.u32(val_at);
            }
            ctx.w32(top, v);
            top += 8;
            continue;
        }
        const uint32_t op = b & 0x1F;
        top -= 8;
        if (op == 0) return ctx.u32(top);
        if (op == 0x16) {   // (assignment: to a local or a variable)
            const uint32_t src = ctx.u32(top - 4);
            const uint32_t sb = ctx.u8(src);
            if ((sb & 0xF0) == 0x90) Gcl_SetLocal(ctx, sb & 0xF, ctx.u32(top));
            else Gcl_WriteVar(ctx, src, sx(ctx.u32(top)));
            ctx.w32(top - 8, ctx.u32(top));
        } else {
            ctx.w32(top - 8, (uint32_t)Gcl_Op(op, sx(ctx.u32(top - 8)), sx(ctx.u32(top))));
            ctx.w32(top - 4, 0);
        }
        p++;
    }
}

// ---- Built-in commands.

// The branch of an if: {condition, block}, then 'i' (else if) or 'e' (else). Returns the
// block to run, or 0.
uint32_t Gcl_IfBranch(Ctx& ctx, uint32_t p) {
    Frame f(ctx, 0x20);
    const uint32_t t = f.at(0), cond = f.at(4), block = f.at(8);
    uint32_t v = p;
    bool known = false;
    for (;;) {
        if (!known) v = Gcl_Decode(ctx, v, t, cond);
        known = false;
        v = Gcl_Decode(ctx, v, t, block);
        if (ctx.u32(cond)) return ctx.u32(block);
        v = Gcl_Decode(ctx, v, t, cond);
        if (!v) return 0;
        const int32_t opt = ctx.s16(t + 2);
        v = ctx.u32(cond);
        ctx.w32(t, (uint32_t)opt);
        if (opt == 'e') {
            ctx.w32(cond, 1);
            known = true;
        } else if (opt != 'i') {
            return 0;
        }
    }
}
uint32_t Gcl_CmdIf(Ctx& ctx, uint32_t p) {
    uint32_t b;
    {
        Frame f(ctx, 0x10);
        b = Gcl_IfBranch(ctx, p);
        if (!b) return 0;
    }
    return Gcl_Exec(ctx, sx(b), 0, 0);
}
// switch value: 'c' cases (a value, then a block), 'd' the default.
uint32_t Gcl_CmdSwitch(Ctx& ctx, uint32_t p) {
    Frame f(ctx, 0x30);
    ctx.w32(f.at(8), 0);
    Gcl_SetCursor(ctx, Gcl_Decode(ctx, p, f.at(0), f.at(4)));
    for (;;) {
        const uint32_t opt = Gcl_NextOption(ctx);
        if (!opt) return 0;
        if (opt == 'c') {
            if (Gcl_GetNextInt(ctx) == ctx.u32(f.at(4))) break;
        } else if (opt == 'd') {
            break;
        }
    }
    Gcl_Decode(ctx, Gcl_GetArgs(ctx), f.at(0), f.at(8));
    return Gcl_Exec(ctx, sx(ctx.u32(f.at(8))), 0, 0);
}
uint32_t Gcl_CmdEval(Ctx& ctx, uint32_t p) {
    Frame f(ctx, 0x20);
    Gcl_Decode(ctx, p, f.at(0), f.at(4));
    ctx.w32(RESULT, ctx.u32(f.at(4)));
    return 0;
}
uint32_t Gcl_CmdReturn(Ctx& ctx) {
    Frame f(ctx, 0x10);
    ctx.w32(RESULT, Gcl_GetArgs(ctx) ? Gcl_GetNextInt(ctx) : 0);
    return 1;
}
// (A debug print with its output taken out: only walks the arguments.)
uint32_t Gcl_CmdPrint(Ctx& ctx, uint32_t p) {
    Frame f(ctx, 0x30);
    if (!p) return 0;
    do {
        p = Gcl_Decode(ctx, p, f.at(0), f.at(4));
        if (!ctx.u32(f.at(0))) return 0;
    } while (p);
    return 0;
}
// call proc args...
uint32_t Gcl_CmdCall(Ctx& ctx) {
    Frame f(ctx, 0x80);
    const uint32_t id = Gcl_GetNextInt(ctx);
    uint32_t n = 0, out = f.at(0);
    for (uint32_t v = Gcl_GetArgs(ctx); v;) {
        v = Gcl_Decode(ctx, v, f.at(0x50), f.at(0x54));
        if (!ctx.u32(f.at(0x50))) break;
        n++;
        ctx.w32(out, ctx.u32(f.at(0x54)));
        out += 4;
    }
    ctx.w16(f.at(0x40), (uint16_t)n);
    ctx.w32(f.at(0x44), f.at(0));
    return Gcl_CallProc(ctx, sx(id), sx(f.at(0x40)));
}

// The cache's handler for kind 2: the script the game asked for is loaded.
uint32_t Gcl_LoadHandler(Ctx& ctx, uint32_t data, uint64_t id) {
    Frame f(ctx, 0x10);
    if ((id & 0xFFFFFF) == sx(ctx.u32(SCRIPT_ID))) Gcl_Load(ctx, data);
    return 1;
}
void Gcl_Init(Ctx& ctx) {
    {
        Frame f(ctx, 0x10);
        Gcl_ResetStacks(ctx);
        Gcl_ClearVars(ctx);
        Gcl_ResetCommands(ctx);
        Gcl_AddCommands(ctx, BUILTINS);
        Cache_AddHandler(ctx, 2, 0x001262F0, 0);
    }
    ctx.w32(SCRIPT_ID, 0x00180720);
}

}  // namespace decomp

using namespace decomp;

// ---- Entry points (registers in, registers out).

DECOMP(0x00124750, Gcl_SkipLen_maybe, RET_V0) {
    uint32_t len;
    ctx.ret(Gcl_SkipLen(ctx, ctx.arg(0), len));
    ctx.w32(ctx.arg(1), len);
}
DECOMP(0x001247E0, Gcl_CmdLen_maybe, RET_V0) {
    uint32_t len;
    ctx.ret(Gcl_CmdLen(ctx, ctx.arg(0), len));
    ctx.w32(ctx.arg(1), len);
}
DECOMP(0x00124820, Gcl_Decode_maybe, RET_V0) { ctx.ret(Gcl_Decode(ctx, ctx.arg(0), ctx.arg(1), ctx.arg(2))); }
DECOMP(0x00124AE8, Gcl_ResetFrames_maybe, RET_NONE) { Gcl_ResetFrames(ctx); }
DECOMP(0x00124B00, Gcl_PushFrame_maybe, RET_V0) { ctx.ret(Gcl_PushFrame(ctx, ctx.arg64(0), ctx.arg(1))); }
DECOMP(0x00124B38, Gcl_PopFrame_maybe, RET_NONE) { Gcl_PopFrame(ctx, ctx.arg64(0)); }
DECOMP(0x00124B50, Gcl_Param_maybe, RET_V0) { ctx.ret(Gcl_Param(ctx, ctx.arg(0))); }
DECOMP(0x00124B80, Gcl_Local_maybe, RET_V0) { ctx.ret(Gcl_Local(ctx, ctx.arg(0))); }
DECOMP(0x00124B98, Gcl_SetLocal_maybe, RET_NONE) { Gcl_SetLocal(ctx, ctx.arg(0), ctx.arg(1)); }
DECOMP(0x00124BB0, Gcl_ResetArgStack_maybe, RET_NONE) { Gcl_ResetArgStack(ctx); }
DECOMP(0x00124BC8, Gcl_PushArgs_maybe, RET_NONE) { Gcl_PushArgs(ctx, ctx.arg(0)); }
DECOMP(0x00124BE8, Gcl_PopArgs_maybe, RET_NONE) { Gcl_PopArgs(ctx); }
DECOMP(0x00124C00, Gcl_SetCursor_maybe, RET_NONE) { Gcl_SetCursor(ctx, ctx.arg(0)); }
DECOMP(0x00124C10, Gcl_GetOption_maybe, RET_V0) { ctx.ret(Gcl_GetOption(ctx, (int8_t)ctx.arg(0))); }
DECOMP(0x00124CA0, Gcl_NextOption_maybe, RET_V0) { ctx.ret(Gcl_NextOption(ctx)); }
DECOMP(0x00124D20, Gcl_ReadValue_maybe, RET_V0) { ctx.ret(Gcl_ReadValue(ctx, ctx.arg(0))); }
DECOMP(0x00124D50, Gcl_ReadVec3_maybe, RET_V0) { ctx.ret(Gcl_ReadVec3(ctx, ctx.arg(0), ctx.arg(1))); }
DECOMP(0x00124DB0, Gcl_ReadVec3s_maybe, RET_V0) { ctx.ret(Gcl_ReadVec3s(ctx, ctx.arg(0), ctx.arg(1))); }
DECOMP(0x00124E10, Gcl_ReadString_maybe, RET_V0) { ctx.ret(Gcl_ReadString(ctx, ctx.arg(0))); }
DECOMP(0x00124E50, Gcl_ReadString2_maybe, RET_V0) { ctx.ret(Gcl_ReadString(ctx, ctx.arg(0))); }
DECOMP(0x00124E68, Gcl_ReadS16_maybe, RET_V0) { ctx.ret(Gcl_ReadS16(ctx, ctx.arg(0))); }
DECOMP(0x00124E90, Gcl_GetNextVarDesc_maybe, RET_V0) {
    const uint32_t out = ctx.arg(0);
    Frame f(ctx, 0x10);
    const uint32_t q = Gcl_ReadVarDesc(ctx, Gcl_GetArgs(ctx), out);
    ctx.w32(0x002CF5B0, q);
    ctx.ret(q);
}
DECOMP(0x00124EC8, Gcl_SkipArgs_maybe, RET_V0) { ctx.ret(Gcl_SkipArgs(ctx, ctx.arg(0))); }
DECOMP(0x00124F00, Gcl_GetArgs_maybe, RET_V0) { ctx.ret(Gcl_GetArgs(ctx)); }
DECOMP(0x00124F38, Gcl_GetNextInt_maybe, RET_V0) { ctx.ret(Gcl_GetNextInt(ctx)); }
DECOMP(0x00124F58, Gcl_GetNextVec3_maybe, RET_V0) { ctx.ret(Gcl_ReadVec3(ctx, Gcl_GetArgs(ctx), ctx.arg(0))); }
DECOMP(0x00124F88, Gcl_GetNextVec3s_maybe, RET_V0) { ctx.ret(Gcl_ReadVec3s(ctx, Gcl_GetArgs(ctx), ctx.arg(0))); }
DECOMP(0x00124FB8, Gcl_GetNextString_maybe, RET_V0) { ctx.ret(Gcl_ReadString(ctx, Gcl_GetArgs(ctx))); }
DECOMP(0x00124FD8, Gcl_GetNextString2_maybe, RET_V0) { ctx.ret(Gcl_ReadString(ctx, Gcl_GetArgs(ctx))); }
DECOMP(0x00124FF8, Gcl_GetNextS16_maybe, RET_V0) { ctx.ret(Gcl_ReadS16(ctx, Gcl_GetArgs(ctx))); }
DECOMP(0x00125018, Gcl_GetOptionInt_maybe, RET_V0) {
    ctx.ret64(Gcl_GetOptionInt(ctx, (int8_t)ctx.arg(0), ctx.arg64(1)));
}
DECOMP(0x00125070, Gcl_ResetStacks_maybe, RET_NONE) { Gcl_ResetStacks(ctx); }
DECOMP(0x00125090, Gcl_ResetCommands_maybe, RET_NONE) { Gcl_ResetCommands(ctx); }
DECOMP(0x001250A0, Gcl_AddCommands_maybe, RET_V0) { ctx.ret(Gcl_AddCommands(ctx, ctx.arg(0))); }
DECOMP(0x001250B8, Gcl_RemoveCommands_maybe, RET_V0) { ctx.ret(Gcl_RemoveCommands(ctx, ctx.arg(0))); }
DECOMP(0x00125108, Gcl_FindCommand_maybe, RET_V0) { ctx.ret(Gcl_FindCommand(ctx, ctx.arg64(0))); }
DECOMP(0x00125158, Gcl_RunCommand_maybe, RET_V0) { ctx.ret64(Gcl_RunCommand(ctx, ctx.arg(0))); }
DECOMP(0x00125200, Gcl_SetProcSel_maybe, RET_NONE) { Gcl_SetProcSel(ctx, ctx.arg(0)); }
DECOMP(0x00125210, Gcl_CountWords_maybe, RET_V0) {
    uint32_t n;
    ctx.ret(Gcl_CountWords(ctx, ctx.arg(0), n));
    ctx.w32(ctx.arg(1), n);
}
DECOMP(0x00125250, Gcl_ProcAddr_maybe, RET_V0) { ctx.ret(Gcl_ProcAddr(ctx, ctx.arg64(0), ctx.arg(1))); }
DECOMP(0x001252D0, Gcl_CallProc_maybe, RET_V0) { ctx.ret(Gcl_CallProc(ctx, ctx.arg64(0), ctx.arg64(1))); }
DECOMP(0x00125318, Gcl_CallInline_maybe, RET_V0) { ctx.ret(Gcl_CallInline(ctx, ctx.arg(0))); }
DECOMP(0x001253A8, Gcl_Search_maybe, RET_V0) { ctx.ret(Gcl_Search(ctx, ctx.arg(0), ctx.arg64(1), ctx.sarg(2))); }
DECOMP(0x00125408, Gcl_String_maybe, RET_V0) { ctx.ret(Gcl_String(ctx, ctx.arg(0))); }
DECOMP(0x00125460, Gcl_SetSeed_maybe, RET_NONE) { Gcl_SetSeed(ctx, ctx.arg(0)); }
DECOMP(0x00125470, Gcl_Rand_maybe, RET_V0) { ctx.ret(Gcl_Rand(ctx)); }
DECOMP(0x001254A8, Gcl_Decrypt_maybe, RET_NONE) { Gcl_Decrypt(ctx, ctx.arg(0), ctx.arg(1), ctx.sarg(2)); }
DECOMP(0x00125500, Gcl_Load_maybe, RET_V0) { ctx.ret(Gcl_Load(ctx, ctx.arg(0))); }
DECOMP(0x001256E8, Gcl_StringsEnd_maybe, RET_V0) { ctx.ret(ctx.u32(0x002873CC) + 4); }
DECOMP(0x001256F8, Gcl_SaveScript_maybe, RET_NONE) { Gcl_SaveScript(ctx, ctx.arg(0)); }
DECOMP(0x00125750, Gcl_RestoreScript_maybe, RET_NONE) { Gcl_RestoreScript(ctx, ctx.arg(0)); }
DECOMP(0x001257A8, Gcl_Exec_maybe, RET_V0) { ctx.ret(Gcl_Exec(ctx, ctx.arg64(0), ctx.arg64(1), ctx.arg64(2))); }
DECOMP(0x001257F8, Gcl_RunWith_maybe, RET_V0) { ctx.ret(Gcl_RunWith(ctx, ctx.arg64(0), ctx.arg64(1))); }
DECOMP(0x00125838, Gcl_RunProc_maybe, RET_V0) { ctx.ret(Gcl_RunProc(ctx, ctx.arg64(0), ctx.arg64(1), ctx.arg64(2))); }
DECOMP(0x00125888, Gcl_RunMain_maybe, RET_V0) { ctx.ret(Gcl_RunMain(ctx)); }
DECOMP(0x001258C0, Gcl_RunBlock_maybe, RET_V0) { ctx.ret(Gcl_RunBlock(ctx, ctx.arg(0))); }
DECOMP(0x001259E0, Gcl_ClearVars_maybe, RET_V0V1) { Gcl_ClearVars(ctx); }
DECOMP(0x00125A18, Gcl_ResetVars_maybe, RET_V0V1) { Gcl_ResetVars(ctx); }
DECOMP(0x00125A58, Gcl_SaveVars_maybe, RET_V0V1) { Gcl_SaveVars(ctx); }
DECOMP(0x00125A98, Gcl_RestoreVars_maybe, RET_V0V1) { Gcl_RestoreVars(ctx); }
DECOMP(0x00125AD8, Gcl_SaveVarBytes_maybe, RET_V0V1) {
    const uint64_t p = ctx.arg64(0), n = ctx.arg64(1);
    ctx.set_arg(0, ctx.u32(VARS_SAVED) + ((uint32_t)p - ctx.u32(VARS)));
    ctx.set_arg64(1, p);
    ctx.set_arg64(2, n);
    ctx.tail(MEMCPY);
}
DECOMP(0x00125B10, Gcl_SavedVarAddr_maybe, RET_V0) { ctx.ret(ctx.u32(VARS_SAVED) + (ctx.arg(0) - ctx.u32(VARS))); }
DECOMP(0x00125B30, Gcl_ClearLocalVars_maybe, RET_V0V1) { Gcl_ClearLocalVars(ctx); }
DECOMP(0x00125B58, Gcl_ReadRaw_maybe, RET_NONE) { Gcl_ReadRaw(ctx, ctx.arg(0), ctx.arg(1), ctx.arg(2), ctx.arg(3)); }
DECOMP(0x00125C50, Gcl_ReadVar_maybe, RET_V0) { ctx.ret(Gcl_ReadVar(ctx, ctx.arg(0), ctx.arg(1), ctx.arg(2))); }
DECOMP(0x00125D50, Gcl_WriteRaw_maybe, RET_NONE) { Gcl_WriteRaw(ctx, ctx.arg(0), ctx.arg(1), ctx.arg(2), ctx.arg64(3)); }
DECOMP(0x00125E28, Gcl_WriteVar_maybe, RET_V0) { ctx.ret(Gcl_WriteVar(ctx, ctx.arg(0), ctx.arg64(1))); }
DECOMP(0x00125F20, Gcl_ReadVarDesc_maybe, RET_V0) { ctx.ret(Gcl_ReadVarDesc(ctx, ctx.arg(0), ctx.arg(1))); }
DECOMP(0x00125FB8, Gcl_WriteByDesc_maybe, RET_NONE) { Gcl_WriteByDesc(ctx, ctx.arg(0), ctx.arg(1), ctx.arg64(2)); }
DECOMP(0x00126060, Gcl_ReadByDesc_maybe, RET_V0) { ctx.ret(Gcl_ReadByDesc(ctx, ctx.arg(0), ctx.arg(1))); }
DECOMP(0x00126110, Gcl_SaveVar_maybe, RET_V0) { ctx.ret(Gcl_SaveVar(ctx, ctx.arg(0))); }
DECOMP(0x001261C8, Gcl_ReadSavedVar_maybe, RET_V0) { ctx.ret(Gcl_ReadSavedVar(ctx, ctx.arg(0))); }
DECOMP(0x00126268, Gcl_SavedVars_maybe, RET_V0) { ctx.ret(ctx.u32(VARS_SAVED)); }
DECOMP(0x00126278, Gcl_SavedVars2_maybe, RET_V0) { ctx.ret(ctx.u32(VARS2_SAVED)); }
DECOMP(0x00126288, Gcl_GetNextVec3b_maybe, RET_V0) { ctx.ret(Gcl_ReadVec3(ctx, Gcl_GetArgs(ctx), ctx.arg(0))); }
DECOMP(0x001262A0, Gcl_GetNextVec3sb_maybe, RET_V0) { ctx.ret(Gcl_ReadVec3s(ctx, Gcl_GetArgs(ctx), ctx.arg(0))); }
DECOMP(0x001262F0, Gcl_LoadHandler_maybe, RET_V0) { ctx.ret(Gcl_LoadHandler(ctx, ctx.arg(0), ctx.arg64(1))); }
DECOMP(0x00126330, Gcl_SetScriptId_maybe, RET_NONE) { ctx.w32(SCRIPT_ID, ctx.arg(0)); }
DECOMP(0x00126340, Gcl_Init_maybe, RET_NONE) { Gcl_Init(ctx); }
DECOMP(0x00126390, Gcl_ClearLocalVars2_maybe, RET_V0V1) { Gcl_ClearLocalVars(ctx); }
DECOMP(0x001263A8, Gcl_Op_maybe, RET_V0) { ctx.ret64(Gcl_Op(ctx.arg64(0) < 0x18 ? ctx.arg(0) : 0, ctx.arg64(1), ctx.arg64(2))); }
DECOMP(0x001264C0, Gcl_Eval_maybe, RET_V0) { ctx.ret(Gcl_Eval(ctx, ctx.arg(0))); }
DECOMP(0x00126600, Gcl_IfBranch_maybe, RET_V0) { ctx.ret(Gcl_IfBranch(ctx, ctx.arg(0))); }
DECOMP(0x00126690, Gcl_CmdIf_maybe, RET_V0) { ctx.ret(Gcl_CmdIf(ctx, ctx.arg(0))); }
DECOMP(0x001266C8, Gcl_CmdSwitch_maybe, RET_V0) { ctx.ret(Gcl_CmdSwitch(ctx, ctx.arg(0))); }
DECOMP(0x00126778, Gcl_CmdEval_maybe, RET_V0) { ctx.ret(Gcl_CmdEval(ctx, ctx.arg(0))); }
DECOMP(0x001267A8, Gcl_CmdReturn_maybe, RET_V0) { ctx.ret(Gcl_CmdReturn(ctx)); }
DECOMP(0x001267F0, Gcl_CmdPrint_maybe, RET_V0) { ctx.ret(Gcl_CmdPrint(ctx, ctx.arg(0))); }
DECOMP(0x00126890, Gcl_CmdCall_maybe, RET_V0) { ctx.ret(Gcl_CmdCall(ctx)); }
DECOMP(0x00126918, Gcl_AddBuiltins_maybe, RET_V0) { ctx.ret(Gcl_AddCommands(ctx, BUILTINS)); }
