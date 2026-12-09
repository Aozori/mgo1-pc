// The script commands the executable registers with the interpreter (gcl.cpp has the built-in
// ones: if, switch, eval, return, call, print). A command runs with the interpreter's cursor
// on its arguments and reads them with Gcl_GetNextInt and the like, options (`-x value`) with
// Gcl_GetOption. Its id is the name's 24-bit hash (Stage_NameHash); the names below are the
// ones whose hash matches. The stage overlays register commands of their own. See
// docs/DECOMP.md.
#include "gcl.h"

namespace decomp {
namespace {

constexpr uint32_t COMMANDS_TABLE = 0x0023A538;  // {next, 7, entries at 0x0023A500}
constexpr uint32_t GAME = 0x002C5238;            // the game's state: flags first
constexpr uint32_t NAME_CHANGED = 0x002C5298;    // set when the name at vars+0x14 changes
constexpr uint32_t OVERLAY_CMDS = 0x002C52C8;    // the stage overlay's {id, function} table
constexpr uint32_t OVERLAY_CMD_COUNT = 0x00229C98;
constexpr uint32_t VARS = 0x0023A678;            // the script variables (gcl.cpp)
constexpr uint32_t RESULT = 0x002CF5B4;          // the interpreter's last result (gcl.cpp)
constexpr uint32_t CUR_FUNC = 0x0023A5F4;        // the overlay function a command is running
constexpr uint32_t CUR_ARG = 0x0023A4F4;         // chara's argument for it
constexpr uint32_t CMD_MODE = 0x0023A4F0;        // 1 while `command` runs one
constexpr uint32_t CMD_STATE = 0x0023A5D4;       // 5 while `command` runs one
constexpr uint32_t ACTOR_NEW = 0x00161838;       // (a, update, cleanup, size) -> object, or 0
constexpr uint32_t TRAP_UPDATE = 0x0011E8A8;
constexpr uint32_t TRAP_CLEANUP = 0x0011ECD0;
constexpr uint32_t MESG_POST = 0x00124288;       // a message into the queue's next bank
constexpr uint32_t MESG_POST_NOW = 0x001243C8;   // the same into the current bank
constexpr uint32_t STRCMP = 0x001EF644;
constexpr uint32_t STRCPY = 0x001EF788;

uint64_t sx(uint32_t v) { return (uint64_t)(int64_t)(int32_t)v; }
void or16(Ctx& ctx, uint32_t a, uint16_t bits) { ctx.w16(a, ctx.u16(a) | bits); }
void or32(Ctx& ctx, uint32_t a, uint32_t bits) { ctx.w32(a, ctx.u32(a) | bits); }

}  // namespace

// 1 while the game can't take a new load: either of two counters negative, or +0x3C set.
uint32_t Game_Busy(Ctx& ctx) {
    if ((int32_t)(ctx.u32(GAME + 0x10) | ctx.u32(GAME + 0x14)) < 0) return 1;
    return ctx.u32(GAME + 0x3C) != 0;
}

// The stage overlay's function with this id, or 0. Leaves a0-a2 as the original's search
// does (the table, the id, where the search ended): `command` calls the function with them,
// and some overlay functions read them.
uint32_t Overlay_FindFunc(Ctx& ctx, uint64_t id) {
    Frame f(ctx, 0x10);
    const uint32_t table = ctx.u32(OVERLAY_CMDS);
    const int32_t n = ctx.s32(OVERLAY_CMD_COUNT);
    const uint32_t e = Gcl_Search(ctx, table, id, n);
    int32_t lo = 0, hi = n - 1;   // (the search again, for where it ended)
    if (hi > 0) {
        do {
            const int32_t mid = (lo + hi) / 2;
            if (sx(ctx.u32(table + (uint32_t)mid * 8)) < id) lo = mid + 1;
            else hi = mid;
        } while (lo < hi);
    }
    ctx.set_arg64(0, sx(table));
    ctx.set_arg64(1, id);
    ctx.set_arg64(2, sx((uint32_t)hi));
    return e ? ctx.u32(e + 4) : 0;
}

// Copies s to the name at vars+0x14, flagging a change. Returns strcpy's result.
void Vars_SetName14(Ctx& ctx, uint32_t s) {
    {
        Frame f(ctx, 0x20);
        if (ctx.call(STRCMP, {ctx.u32(VARS) + 0x14, s})) ctx.w32(NAME_CHANGED, 1);
    }
    ctx.tail(STRCPY, {ctx.u32(VARS) + 0x14, s});
}
// Copies s to the name at vars+0x24. (The original takes s as its second argument.)
void Vars_SetName24(Ctx& ctx, uint32_t s) { ctx.tail(STRCPY, {ctx.u32(VARS) + 0x24, s}); }

// load "name" [-n 0|1] [-r "name"]: asks for a load (flag 1). A name goes to vars+0x24, and
// flag 0x10 unless -n is given without a 0. -r: a name for vars+0x14. Nothing while the
// game is busy.
uint32_t Cmd_Load(Ctx& ctx) {
    Frame f(ctx, 0x20);
    if (Game_Busy(ctx)) return 0;
    const uint32_t s = Gcl_ReadString(ctx, Gcl_GetArgs(ctx));
    if (ctx.u8(s) != 0) {
        bool flag;
        if (!Gcl_GetOption(ctx, 'n')) flag = true;
        else if (!Gcl_GetArgs(ctx)) flag = false;
        else flag = Gcl_GetNextInt(ctx) == 0;
        if (flag) or32(ctx, GAME, 0x10);
        Vars_SetName24(ctx, s);
    }
    or32(ctx, GAME, 1);
    if (Gcl_GetOption(ctx, 'r')) Vars_SetName14(ctx, Gcl_ReadString(ctx, Gcl_GetArgs(ctx)));
    return 0;
}

// chara id arg: runs the stage overlay's function id with arg in CUR_ARG. -1: no such function.
uint32_t Cmd_Chara(Ctx& ctx) {
    Frame f(ctx, 0x20);
    const uint32_t fn = Overlay_FindFunc(ctx, sx(Gcl_GetNextInt(ctx)));
    if (!fn) return 0xFFFFFFFF;
    const uint32_t arg = Gcl_GetNextInt(ctx);
    const uint32_t saved = ctx.u32(CUR_FUNC);
    ctx.w32(CUR_ARG, arg);
    ctx.w32(CUR_FUNC, fn);
    ctx.ret(arg);   // (v0 on entry, as the original leaves it: Gcl_GetNextInt's result)
    ctx.call(fn);
    ctx.w32(CUR_FUNC, saved);
    return 0;
}

// command id: runs the stage overlay's function id (in mode 1, state 5); its result becomes
// the script's. -1: no such function. The original calls it through v0, so a function that
// doesn't set v0 returns its own address.
uint32_t Cmd_Command(Ctx& ctx) {
    Frame f(ctx, 0x40);
    const uint32_t fn = Overlay_FindFunc(ctx, sx(Gcl_GetNextInt(ctx)));
    if (!fn) return 0xFFFFFFFF;
    const uint32_t state = ctx.u32(CMD_STATE), func = ctx.u32(CUR_FUNC), mode = ctx.u32(CMD_MODE);
    ctx.w32(CMD_STATE, 5);
    ctx.w32(CMD_MODE, 1);
    ctx.w32(CUR_FUNC, fn);
    ctx.ret(fn);   // (v0 on entry: see above)
    const uint32_t r = ctx.call(fn);
    ctx.w32(CMD_MODE, mode);
    ctx.w32(CUR_FUNC, func);
    ctx.w32(RESULT, r);
    ctx.w32(CMD_STATE, state);
    return 0;
}

// restart [-s]: flag 0x40 (and 0x10 with -s).
uint32_t Cmd_Restart(Ctx& ctx) {
    Frame f(ctx, 0x10);
    or32(ctx, GAME, 0x40);
    if (Gcl_GetOption(ctx, 's')) or32(ctx, GAME, 0x10);
    return 0;
}

// mesg id values...: posts a message {id, ?, values, count} (the values up to the end of the
// arguments: room for 16). -1 when the queue is full.
uint32_t Cmd_Post(Ctx& ctx, uint32_t post) {
    Frame f(ctx, 0x70);
    const uint32_t m = f.at(0);
    ctx.w32(m, Gcl_GetNextInt(ctx));
    ctx.w32(m + 8, f.at(0x10));
    uint32_t n = 0;
    for (uint32_t p = f.at(0x10); Gcl_GetArgs(ctx); p += 4) {
        n++;
        ctx.w32(p, Gcl_GetNextInt(ctx));
    }
    ctx.w32(m + 0xC, n);
    ctx.call(post, {m});
    return (int64_t)ctx.v0_64() < 0 ? 0xFFFFFFFF : 0;
}

// trap a kind [options]: an object (0x48 bytes, updated by TRAP_UPDATE) set up from its
// options: -d, -b, -s, -i, -w up to 4 values each (+0x1E: the most given), -m a mode by name
// (+8), -a, -H, -L, -c, -I, and -e (an expression) or -p (a value) at +0x18.
uint32_t Cmd_Trap(Ctx& ctx) {
    Frame f(ctx, 0x50);
    const uint32_t a = Gcl_GetNextInt(ctx);
    const uint32_t kind = Gcl_GetNextInt(ctx);
    const uint32_t o = ctx.call(ACTOR_NEW, {a, TRAP_UPDATE, TRAP_CLEANUP, 0x48});
    if (!o) return 0xFFFFFFFF;
    ctx.w32(o + 4, kind);
    ctx.w32(o + 0xC, 0);
    ctx.w16(o + 0x14, (uint16_t)Gcl_GetOptionInt(ctx, 'd', 0));
    ctx.w16(o + 0x10, 0);
    ctx.w16(o + 0x12, 0);
    if (ctx.u32(o + 4) == 0x3F) ctx.w32(o + 4, 0x14C9);
    uint32_t mode = 0;
    switch ((int64_t)Gcl_GetOptionInt(ctx, 'm', 0x00670D6B)) {
    case 0x2A: case 0x1516: mode = 7; break;
    case 0x3F: case 0x14C9: mode = 3; break;
    case 0x0054A56B: mode = 5; break;
    case 0x0061D56B: mode = 2; break;
    case 0x00670D6B: mode = 1; break;
    }
    if (mode) ctx.w32(o + 8, mode);
    if (Gcl_GetOption(ctx, 'a')) or16(ctx, o + 0x12, 0x1000);
    ctx.w8(o + 0x1C, (uint8_t)Gcl_GetOptionInt(ctx, 'H', 0));
    ctx.w8(o + 0x1E, 0);
    // Up to 4 values (absent ones set to none); +0x1E becomes the most values any option has.
    auto most = [&](uint32_t n) {
        if ((int8_t)ctx.u8(o + 0x1E) < (int32_t)n) ctx.w8(o + 0x1E, (uint8_t)n);
    };
    if (Gcl_GetOption(ctx, 'd')) {
        or16(ctx, o + 0x12, 1);
        uint32_t n = 0;
        for (uint32_t i = 0; i < 4; i++) {
            if (Gcl_GetArgs(ctx)) {
                n = i + 1;
                ctx.w16(o + 0x20 + i * 2, (uint16_t)Gcl_GetNextInt(ctx));
                ctx.w16(o + 0x28 + i * 2, (uint16_t)Gcl_GetNextInt(ctx));
            } else {
                ctx.w16(o + 0x28 + i * 2, 0x8000);
            }
        }
        ctx.w8(o + 0x1E, (uint8_t)n);
    }
    if (Gcl_GetOption(ctx, 'b')) {
        or16(ctx, o + 0x12, 4);
        uint32_t n = 0;
        for (uint32_t i = 0; i < 4; i++) {
            const bool arg = Gcl_GetArgs(ctx) != 0;
            if (arg) n = i + 1;
            ctx.w16(o + 0x30 + i * 2, arg ? (uint16_t)Gcl_GetNextInt(ctx) : 0);
        }
        most(n);
    }
    if (Gcl_GetOption(ctx, 's')) {
        or16(ctx, o + 0x12, 2);
        uint32_t n = 0;
        for (uint32_t i = 0; i < 4; i++) {
            const bool arg = Gcl_GetArgs(ctx) != 0;
            if (arg) n = i + 1;
            ctx.w16(o + 0x38 + i * 2, arg ? (uint16_t)Gcl_GetNextInt(ctx) : 0xFFFF);
        }
        most(n);
    }
    if (Gcl_GetOption(ctx, 'i')) {
        or16(ctx, o + 0x12, 8);
        uint32_t n = 0;
        for (uint32_t i = 0; i < 4; i++) {
            const bool arg = Gcl_GetArgs(ctx) != 0;
            if (arg) n = i + 1;
            ctx.w8(o + 0x40 + i, arg ? (uint8_t)Gcl_GetNextInt(ctx) : 0xFF);
        }
        most(n);
    }
    if (Gcl_GetOption(ctx, 'w')) {
        or16(ctx, o + 0x12, 0x10);
        uint32_t n = 0;
        for (uint32_t i = 0; i < 4; i++) {
            const bool arg = Gcl_GetArgs(ctx) != 0;
            if (arg) n = i + 1;
            ctx.w8(o + 0x44 + i, arg ? (uint8_t)Gcl_GetNextInt(ctx) : 0xFF);
        }
        most(n);
    }
    if (Gcl_GetOption(ctx, 'L')) {
        or16(ctx, o + 0x12, 0x20);
        ctx.w8(o + 0x1D, (uint8_t)Gcl_GetNextInt(ctx));
    }
    if (Gcl_GetOption(ctx, 'c')) or16(ctx, o + 0x10, 1);
    if (Gcl_GetOption(ctx, 'I')) or16(ctx, o + 0x10, 4);
    if (Gcl_GetOption(ctx, 'e')) {
        Gcl_Decode(ctx, Gcl_GetArgs(ctx), f.at(0), f.at(4));
        ctx.w32(o + 0x18, ctx.u32(f.at(4)));
    } else if (Gcl_GetOption(ctx, 'p')) {
        or16(ctx, o + 0x10, 2);
        ctx.w32(o + 0x18, Gcl_GetNextInt(ctx));
    }
    return 0;
}

// ---- Entry points (registers in, registers out).

DECOMP(0x00104B38, Overlay_FindFunc_maybe, RET_V0) { ctx.ret(Overlay_FindFunc(ctx, ctx.arg64(0))); }
DECOMP(0x00106C40, Vars_SetName14_maybe, RET_V0V1) { Vars_SetName14(ctx, ctx.arg(0)); }
DECOMP(0x00106CA0, Vars_SetName24_maybe, RET_V0V1) { Vars_SetName24(ctx, ctx.arg(1)); }
DECOMP(0x00117AD8, Game_Busy_maybe, RET_V0) { ctx.ret(Game_Busy(ctx)); }
DECOMP(0x0011B088, Cmd_Load_maybe, RET_V0) { ctx.ret(Cmd_Load(ctx)); }
DECOMP(0x0011B168, Cmd_Chara_maybe, RET_V0) { ctx.ret(Cmd_Chara(ctx)); }
DECOMP(0x0011B1D8, Cmd_Command_maybe, RET_V0) { ctx.ret(Cmd_Command(ctx)); }
DECOMP(0x0011B288, Cmd_Restart_maybe, RET_V0) { ctx.ret(Cmd_Restart(ctx)); }
DECOMP(0x0011B2D8, Cmd_Mesg_maybe, RET_V0) { ctx.ret(Cmd_Post(ctx, MESG_POST)); }
DECOMP(0x0011B350, Cmd_CCBDE3_maybe, RET_V0) { ctx.ret(Cmd_Post(ctx, MESG_POST_NOW)); }
DECOMP(0x0011B3C8, FUN_0011B3C8, RET_NONE) {}   // (empty: called before the commands are added)
DECOMP(0x0011B3D0, Cmd_Init_maybe, RET_V0) { ctx.ret(Gcl_AddCommands(ctx, COMMANDS_TABLE)); }
DECOMP(0x0011EDD8, Cmd_Trap_maybe, RET_V0) { ctx.ret(Cmd_Trap(ctx)); }

}  // namespace decomp
