// Gamepad mapping for the window: controllers are read into one canonical layout
// (SDL / XInput naming: south / east / west / north face buttons, shoulders, analog
// triggers, ...), with a pressure (0-255) per button where the controller has one
// (DualShock 3 through DsHidMini; triggers), then mapped to the PS2 pad. The mapping
// is the standard one (south = cross, ...) or PCSX2's own [Pad1] bindings, read from
// PCSX2.ini, so a controller set up for PCSX2 works the same here.
#pragma once
#include <cstdint>
#include <string>
#include <vector>

enum CanonButton {
    C_SOUTH, C_EAST, C_WEST, C_NORTH, C_BACK, C_START, C_LSTICK, C_RSTICK, C_LSHOULDER, C_RSHOULDER,
    C_LTRIGGER, C_RTRIGGER, C_DUP, C_DRIGHT, C_DDOWN, C_DLEFT, C_GUIDE, C_COUNT
};

struct CanonState {
    uint8_t press[C_COUNT] = {};                  // 0 = released, else how hard (255 = full)
    uint8_t lx = 0x80, ly = 0x80, rx = 0x80, ry = 0x80;   // 0 = left / up
};

// A source of a PS2 control: a canonical button (0..C_COUNT-1) or a canonical stick
// half-axis (HALF + 0..7: LX- LX+ LY- LY+ RX- RX+ RY- RY+).
constexpr int HALF = 100;

struct PadMapping {
    std::vector<int> button[16];   // per PS2 button (libpad2 bit order): its sources
    std::vector<int> half[8];      // per PS2 stick half-axis: LX- LX+ LY- LY+ RX- RX+ RY- RY+
    std::vector<int> modifier;     // PCSX2's "Pressure" binding: held = pressures x pressure_modifier
    float deadzone = 0.0f;         // stick dead zone (fraction of the travel)
    float axis_scale = 1.0f;       // stick sensitivity (PCSX2 AxisScale)
    float button_deadzone = 0.0f;  // pressures below this fraction count as released
    float pressure_modifier = 0.5f;
    int invert_l = 0, invert_r = 0;   // bit 0 X, bit 1 Y
    std::string origin = "standard layout";
};

PadMapping default_pad_mapping();
// Reads [Pad1] of PCSX2.ini ("auto": Documents\PCSX2\inis\PCSX2.ini). True when it has
// controller bindings (SDL-n / XInput-n) this can use; info says what was found.
bool load_pcsx2_mapping(const std::string& where, PadMapping& m, std::string& info);
// One pad.ini [gamepad] entry (lower case, trimmed), over the mapping in use:
//   PS2 button = controller controls     "cross = cross, r1"   ("none": unbound)
//   PS2 stick half = controller controls "lup = ly-"           (lleft lright lup ldown rleft rright rup rdown)
//   deadzone = 20 (%), axis_scale = 1.33, button_deadzone = 0 (%), pressure_modifier = 50 (%),
//   modifier = l3 (held: pressures x pressure_modifier), invert_l / invert_r = x | y | xy | none.
// Controller controls by PlayStation name (cross circle square triangle select start ps
// l1 r1 l2 r2 l3 r3 up down left right) or Xbox name (a b x y back view menu guide lb rb
// lt rt ls rs), and stick halves lx- lx+ ly- ly+ rx- rx+ ry- ry+ (y- = up).
// False (and m unchanged) if it isn't understood.
bool apply_gamepad_entry(PadMapping& m, const std::string& key, const std::string& val);

// Canonical state -> PS2 buttons (libpad2 bits), pressures (same order) and sticks (RX RY LX LY).
void map_pad(const PadMapping& m, const CanonState& c, uint32_t& buttons, uint8_t press[16], uint8_t sticks[4]);
