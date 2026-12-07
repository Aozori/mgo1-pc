// The resource cache (cache.cpp), for the other subsystems' typed functions.
#pragma once
#include "decomp.h"

namespace decomp {

// The value of id, or 0. (Cache_Get, 0x00122F18)
uint32_t Cache_Get(Ctx& ctx, uint64_t id);
// Removes the entry {id, value} (1), if there is one (0). (Cache_Remove, 0x00122E18)
uint32_t Cache_Remove(Ctx& ctx, uint64_t id, uint64_t value);
// Registers the handler of a kind of resource. (Cache_AddHandler_maybe, 0x00122FE8)
void Cache_AddHandler(Ctx& ctx, uint8_t kind, uint32_t fn, uint32_t flags);
// A resource just loaded: its kind's handler, then cached. (Cache_Load_maybe, 0x00123078)
uint64_t Cache_Load(Ctx& ctx, uint64_t data, uint64_t id, uint64_t region, uint64_t arg);

}  // namespace decomp
