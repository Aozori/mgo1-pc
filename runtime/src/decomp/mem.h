// The block allocator (mem.cpp), for the other subsystems' typed functions.
#pragma once
#include "decomp.h"

namespace decomp {

// size bytes from pool i (negative: the default pool), aligned to align when that's more than
// 16. Returns the block (0: none fits, or size <= 0). (Mem_Alloc, 0x001211F0)
uint32_t Mem_Alloc(Ctx& ctx, int64_t pool, int64_t size, int64_t align);
// One reference less; at none, the block goes back to its pool. Returns the header. (0x00121528)
uint32_t Mem_Free(Ctx& ctx, uint32_t b);
// The block's 16-byte header. (0x00121468)
uint32_t Mem_Header(Ctx& ctx, uint32_t b);
// Gives the end of block b back to its pool, keeping size bytes. Returns the header. (0x00121670)
uint32_t Mem_Shrink(Ctx& ctx, uint32_t b, uint32_t size);
// The largest block pool i could hand out. (0x00121728)
uint32_t Mem_LargestFree(Ctx& ctx, uint32_t i);
// The block is freed when its last reference goes (flag 0x40). Returns the header. (0x001215B8)
uint32_t Mem_SetDeferFree(Ctx& ctx, uint32_t b);
// The block's tag byte. Returns the header. (0x001217A0)
uint32_t Mem_SetTag(Ctx& ctx, uint32_t b, uint8_t tag);

// The top heap (grows down, 16-byte headers {bytes, tag}). (0x00121C60, 0x00121C90)
uint32_t TopHeap_Alloc(Ctx& ctx, uint32_t size, uint32_t tag);
uint32_t TopHeap_AllocAligned(Ctx& ctx, uint32_t size, uint32_t tag, uint32_t align);

}  // namespace decomp
