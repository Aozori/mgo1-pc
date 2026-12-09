// The texture registry (tex.cpp), for the other subsystems' typed functions.
#pragma once
#include "decomp.h"

namespace decomp {

// The image called name in texture id, else in the dynamic textures, else the first
// texture's first image. (0x00127B28)
uint32_t Tex_FindImage(Ctx& ctx, uint64_t id, uint64_t name);
// Takes the texture whose header is hdr out of the list. Returns its record, or 0. (0x00127850)
uint32_t Tex_Remove(Ctx& ctx, uint64_t hdr);
// Every texture placed again, from the start of the dynamic VRAM. (0x001278E0)
void Tex_Relayout(Ctx& ctx);

}  // namespace decomp
