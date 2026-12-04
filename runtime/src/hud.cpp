// Widescreen HUD at its 4:3 proportions: in the middle (--widescreen-hud) or with its elements at
// the edges of the 16:9 picture (--widescreen-edges).
//
// The game draws its 2D overlay (HUD, menus, effects) from command lists, one per element (a
// list object: the timer, the life bar, the radar, ...), which one function turns into VU1
// packets. The GS stream doesn't say which list a primitive came from. So here each list's first
// packet gets a small one in front that writes a tag to a GS register address that doesn't exist
// (0x7F: ignored by a real GS, Gs::hud_tag here), and its last packet one that clears it. The tag
// says how that element's coordinates are narrowed to 4:3 proportions (Gs::submit_draw). It
// depends on where the whole element is, so it is filled in at the end of the list.
//
// The hooks only prepare something; the game's own code always runs.
#include "hud.h"

#include <algorithm>
#include <cstring>

#include "emu.h"
#include "gs.h"
#include "hle.h"

namespace {
constexpr uint32_t RUN_LIST = 0x00132348u;     // (commands, "the object before was a list too"); s0: the list object
constexpr uint32_t APPEND = 0x00132410u;       // (stream, packet, quadwords): adds a packet to the VIF1 chain
constexpr uint32_t PACKET = 0x70000030u;       // where the 2D code builds its packets (scratchpad)
constexpr uint32_t TEXT_OBJECT = 0x00229F10u;  // a ready-made chain, not a list (strings)
// Return addresses of APPEND calls that mean something.
constexpr uint32_t RA_LIST_END = 0x001303F4u, RA_OBJECT = 0x001301E4u, RA_LAYER_END = 0x00130220u;

struct Element {
    int layer = 0, prio = 0, pass = 0;    // (pass 0: screen effects, 1: the HUD)
    uint32_t tag_at = 0;                  // where the tag's register value went (0: nothing to fill in)
    float unit = 1, win = 1 / 256.0f, off = -1;   // raw units -> window -> screen
    float tx = 0, scale = 1;              // the current group's transform
    float x0 = 1e9f, x1 = -1e9f;          // what it covers, in pixels of the 512 wide screen
    bool bar = false;                     // has a bar across the whole screen
    // Item and weapon boxes (list 239): which places have one. Closed: the bottom corners only.
    // Open (L2 / R2 held): that corner's column and a row towards the other side.
    bool left = false, right = false, column_left = false, column_right = false, row = false;
    bool starting = false, open = false;
    bool empty() const { return x1 < x0; }
    float px(float raw) const { return ((tx + raw * scale) * unit * win + off + 1) * 256; }
    void add(float a, float b) {
        if (a > b) std::swap(a, b);
        if (b - a < 0.5f) return;
        if (a <= 1 && b >= 511) { bar = true; return; }
        x0 = std::min(x0, a); x1 = std::max(x1, b);
    }
} el;
bool menu_up = false;                     // a menu's list drew something in this layer
uint32_t boxes = 0;                       // the tag of the item and weapon boxes' text (0: no boxes)
bool edges = false;                       // elements at the picture's edges (or everything in the middle)

float f32(Emu& e, uint32_t at) { uint32_t w = e.mem.read32(at); float f; std::memcpy(&f, &w, 4); return f; }
float s16(Emu& e, uint32_t at) { return (int16_t)e.mem.read16(at); }

void put_tag(Emu& e, uint32_t at, uint32_t tag) {
    const uint32_t w[12] = {0x10000002u, 0, 0x11000000u, 0x50000002u,   // DMA: 2 quadwords follow; FLUSH, DIRECT 2
                            0x00008001u, 0x10000000u, 0xEu, 0,          // GIF: one A+D write, end of packet
                            tag, 0, 0x7Fu, 0};
    for (int i = 0; i < 12; i++) e.mem.write32(at + 4 * i, w[i]);
}

// Puts a tag in front of the packet being added.
void prefix(Emu& e, uint32_t tag) {
    uint32_t n = Hle::arg(e, 2);
    for (uint32_t i = n * 4; i-- > 0;) e.mem.write32(PACKET + 48 + i * 4, e.mem.read32(PACKET + i * 4));
    put_tag(e, PACKET, tag);
    e.cpu.set32s(6, n + 3);
}
void suffix(Emu& e, uint32_t tag) {
    uint32_t n = Hle::arg(e, 2);
    put_tag(e, PACKET + n * 16, tag);
    e.cpu.set32s(6, n + 3);
}

// The stream goes through a scratchpad buffer to RAM; its linear position stays the same.
uint32_t stream_pos(Emu& e, uint32_t st) { return e.mem.read32(st + 0x10) + e.mem.read32(st + 4) * 16; }
void patch(Emu& e, uint32_t st, uint32_t at, uint32_t tag) {
    uint32_t p = at >= e.mem.read32(st + 0x10) ? e.mem.read32(st + 0xC) - (stream_pos(e, st) - at) : at;
    if (e.mem.read32(p + 8) == 0x7Fu && e.mem.read32(p) == HUD_CENTRE) e.mem.write32(p, tag);   // (dropped when the buffer was full)
}

bool is_lens(const Element& b) { return b.layer == 2 && b.prio == 145 && b.pass == 0; }

uint32_t place(const Element& b) {
    if (is_lens(b)) return HUD_DONE;
    if (b.layer != 2 || b.empty() || !edges) return HUD_CENTRE;
    if (b.prio == 239) {
        if (b.column_right || b.column_left) return b.column_right ? HUD_RIGHT : HUD_LEFT;
        if (b.row) return b.right ? HUD_RIGHT : HUD_LEFT;
        return b.left && b.right ? HUD_SIDES : b.left ? HUD_LEFT : b.right ? HUD_RIGHT : HUD_CENTRE;
    }
    if (b.prio == 131 && menu_up) return HUD_CENTRE;   // the map next to the pause menu
    if (b.prio != 127 && b.prio != 128 && b.prio != 131 && b.prio != 170) return HUD_CENTRE;
    if (b.bar) return HUD_CENTRE;
    if (b.x0 <= 40 && b.x1 <= 460) return HUD_LEFT;    // name and life bar, kill messages
    if (b.x1 >= 472 && b.x0 >= 52) return HUD_RIGHT;   // radar, map, camouflage index
    return HUD_CENTRE;
}

void look(Emu& e) {   // the packet about to be added: coordinate system, group transform, primitives
    uint32_t v = e.mem.read32(PACKET + 12), n = Hle::arg(e, 2);
    if (v == 0x64018000u && e.mem.read32(PACKET + 28) == 0x14000111u) el.unit = f32(e, PACKET + 16);
    else if (v == 0x64028000u) { el.win = f32(e, PACKET + 16); el.off = f32(e, PACKET + 24); }
    else if (v == 0x64038000u) {
        el.tx = f32(e, PACKET + 16); el.scale = f32(e, PACKET + 28);
        if (float y = f32(e, PACKET + 20); el.prio == 239 && y > 0) {   // a box's corner: x 14 + 98 n or 404 - 98 n, bottom row y 316
            bool l = el.tx < 60, r = el.tx > 355;
            (l ? el.left : r ? el.right : el.row) = true;
            if (y < 300) (l ? el.column_left : el.column_right) = true;
        }
    }
    else if (v == 0x6D048000u && n >= 4) {          // a line (two points) or a sprite (point and size)
        float a = s16(e, PACKET + 16), b = s16(e, PACKET + 32);
        bool line = e.mem.read32(PACKET + 48) == 0x14000016u;
        el.add(el.px(a), el.px(line ? b : a + b));
    } else if (v == 0x6D068000u && n >= 4) {        // a triangle
        float a = el.px(s16(e, PACKET + 16)), b = el.px(s16(e, PACKET + 32)), c = el.px(s16(e, PACKET + 48));
        el.add(std::min({a, b, c}), std::max({a, b, c}));
    }
}

// The text chain (per string a GIF packet with its font and colour, then one with its letters): the item
// and weapon boxes' text, their help window, and names of items on the ground. Those follow the item, so
// they are narrowed around their own middle. A string's tag replaces its PRIM write, which moves into the GIF tag.
void strings(Emu& e) {
    uint32_t at = (e.mem.read32(PACKET + 4) & 0x1FFFFFF) + 16, dma = e.mem.read32(at);   // (after the common settings)
    if (dma >> 28 != 6) return;
    uint32_t p = at + 16, end = p + (dma & 0xFFFF) * 16, set = 0;
    while (p < end) {
        uint32_t tag = p, n = e.mem.read32(p) & 0x7FFF, hi = e.mem.read32(p + 4), regs = hi >> 28;
        p += 16;
        if ((hi >> 26 & 3) == 0) {
            if (n == 4 && (e.mem.read32(p + 56) & ~0x7Fu) == 0) set = tag;
            p += n * 16;
            continue;
        }
        if (set && n && regs == 4) {                        // letters: UV, XYZ, UV, XYZ
            uint32_t prim = set + 64, font = e.mem.read32(set + 36) >> 24 & 31, colour = e.mem.read32(set + 48) & 0xFFFFFF;
            float a = e.mem.read16(p + 8) / 16.0f - 1792, b = e.mem.read16(p + n * 32 - 8) / 16.0f - 1792;
            uint32_t way = font == 1 && colour != 0x8CA0A0 ? hud_about((a + b) / 2) : boxes;   // (that colour: the help window's title)
            if (e.mem.read32(prim + 8) == 0) e.mem.write32(set + 4, e.mem.read32(set + 4) | 1 << 14 | e.mem.read32(prim) << 15);
            e.mem.write32(prim, way); e.mem.write32(prim + 8, 0x7F);
        }
        set = 0;
        p += (n * regs + 1) / 2 * 16;
    }
}

// The sniper scope, the binoculars and the thermal goggles in first person: a lens shape with markings,
// a dark surround and a tint, all made for 4:3. Their view is narrowed here, not in Gs::submit_draw, so that the surround isn't
// clipped too early; what reaches past the screen stays where it was, so it still covers the picture.
void lens(Emu& e) {
    uint32_t v = e.mem.read32(PACKET + 12);
    const float k = Gs::hud_squeeze;
    auto put = [&](uint32_t at, float f) { uint32_t w; std::memcpy(&w, &f, 4); e.mem.write32(at, w); };
    auto widen = [&](uint32_t at, float x) { e.mem.write16(at, (uint16_t)(int16_t)std::lround(x * 16)); };   // (positions: 1/16 pixel, 512 x 400)
    if (v == 0x64028000u) {
        put(PACKET + 16, f32(e, PACKET + 16) * k);
        put(PACKET + 24, f32(e, PACKET + 24) * k);
    } else if (v == 0x6D048000u && Hle::arg(e, 2) >= 4) {   // the tint
        float x = s16(e, PACKET + 16) / 16, w = s16(e, PACKET + 32) / 16;
        if (x <= 0 && x + w >= 512) { widen(PACKET + 16, 256 + (x - 256) / k); widen(PACKET + 32, w / k); }
    } else if (v == 0x6D068000u && Hle::arg(e, 2) >= 4) {
        for (uint32_t at = PACKET + 16; at <= PACKET + 48; at += 16) {
            float x = s16(e, at) / 16 - 256, y = s16(e, at + 2) / 16 - 200;
            if (x * x / (256 * 256) + y * y / (200 * 200) > 1.6f) widen(at, 256 + x / k);   // (the surround's outer ring)
        }
    }
}
}  // namespace

void install_hud_hooks(Hle& h, bool at_edges) {
    edges = at_edges;
    h.install(RUN_LIST, "Hud_RunList", [](Emu&) {}, [](Emu& e) {
        uint32_t o = e.cpu.r32(16);
        el = Element();
        el.layer = (int16_t)e.mem.read16(o + 0x14);
        el.prio = (int16_t)e.mem.read16(o + 0x16);
        el.pass = (int16_t)e.mem.read16(o + 0xC);
        el.starting = el.open = true;
        return false;
    });
    h.install(APPEND, "Hud_Append", [](Emu&) {}, [](Emu& e) {
        uint32_t st = Hle::arg(e, 0), ra = e.cpu.r32(31);
        if (Hle::arg(e, 1) != PACKET) return false;
        if (ra == RA_LAYER_END) { menu_up = false; boxes = 0; return false; }
        if (ra == RA_OBJECT && !el.open) {
            uint32_t o = e.cpu.r32(16);
            if (o == TEXT_OBJECT) { strings(e); suffix(e, HUD_CENTRE); prefix(e, boxes); return false; }
            uint32_t tag = e.mem.read32(o + 0x14) == (146u << 16 | 2) ? HUD_BOXES_CENTRE : 0;   // (146: the binoculars' digits)
            if (tag) { suffix(e, HUD_CENTRE); prefix(e, tag); }
            return false;
        }
        if (!el.open) return false;
        if (ra == RA_LIST_END) {
            uint32_t tag = place(el);
            if (el.tag_at) patch(e, st, el.tag_at, tag);
            if (el.prio == 129 && !el.empty()) menu_up = true;
            if (el.layer == 2 && el.prio == 239 && !el.empty())
                boxes = tag == HUD_LEFT ? HUD_BOXES_LEFT : tag == HUD_RIGHT ? HUD_BOXES_RIGHT : tag == HUD_SIDES ? HUD_BOXES_SIDES : HUD_BOXES_CENTRE;
            suffix(e, HUD_CENTRE);
            el.open = false;
            return false;
        }
        look(e);
        if (is_lens(el)) lens(e);
        if (el.layer == 1 && e.mem.read32(PACKET + 12) == 0x64038000u) {   // markers over 3D positions (name tags): around their own point
            if (float x = el.tx * el.unit) prefix(e, hud_about(x));
        } else if (el.starting) {
            el.tag_at = stream_pos(e, st) + 32;
            prefix(e, HUD_CENTRE);
        }
        el.starting = false;
        return false;
    });
}
