// Widescreen: how the 2D element being drawn is narrowed to its 4:3 proportions (hud.cpp puts
// these tags into the GS stream, Gs::submit_draw applies them).
#pragma once
#include <cmath>
#include <cstdint>

constexpr uint32_t HUD_CENTRE = 0;   // towards the middle; bars that reach an edge keep reaching it (menus, anything untagged)
constexpr uint32_t HUD_SIDES = 1;    // each primitive towards its own side
constexpr uint32_t HUD_ABOUT = 2;    // around a point: | (x in 1/16 pixel, signed) << 16
inline uint32_t hud_about(float x) { return HUD_ABOUT | (uint32_t)(uint16_t)(int16_t)std::lround(x * 16) << 16; }
constexpr uint32_t HUD_BOXES = 3;    // the item and weapon boxes' text, and the open one's help window in the middle: | side << 16
constexpr uint32_t HUD_BOXES_LEFT = HUD_BOXES, HUD_BOXES_RIGHT = HUD_BOXES | 1 << 16, HUD_BOXES_SIDES = HUD_BOXES | 2 << 16,
                   HUD_BOXES_CENTRE = HUD_BOXES | 3 << 16;
constexpr uint32_t HUD_DONE = 4;     // narrowed already (hud.cpp, lens)
constexpr uint32_t HUD_LEFT = HUD_ABOUT, HUD_RIGHT = HUD_ABOUT | 512 * 16 << 16;
