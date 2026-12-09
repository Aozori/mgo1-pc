// The script interpreter (gcl.cpp), for the commands the game registers with it (cmd.cpp).
#pragma once
#include "decomp.h"

namespace decomp {

// The option with letter c among the running command's arguments: the cursor moves to its
// values, which are returned (0: none). (0x00124C10)
uint32_t Gcl_GetOption(Ctx& ctx, int32_t c);
// The next argument at the cursor, or 0 at the end (or at an option). (0x00124F00)
uint32_t Gcl_GetArgs(Ctx& ctx);
// The next argument's value. (0x00124F38)
uint32_t Gcl_GetNextInt(Ctx& ctx);
// An option's value, sign-extended (dflt when it isn't there). (0x00125018)
uint64_t Gcl_GetOptionInt(Ctx& ctx, int32_t c, uint64_t dflt);
// The string an argument at p names. (0x00124E10)
uint32_t Gcl_ReadString(Ctx& ctx, uint32_t p);
// Decodes the value at p: its type to type_at, its value to val_at. Returns what follows.
// (0x00124820)
uint32_t Gcl_Decode(Ctx& ctx, uint32_t p, uint32_t type_at, uint32_t val_at);
// Links a command table {next, count, entries} into the list the interpreter searches.
// Returns 0. (0x001250A0)
uint32_t Gcl_AddCommands(Ctx& ctx, uint32_t table);
// Binary search of n {key, value} pairs sorted by key: the pair, or 0. (0x001253A8)
uint32_t Gcl_Search(Ctx& ctx, uint32_t table, uint64_t key, int32_t n);

}  // namespace decomp
