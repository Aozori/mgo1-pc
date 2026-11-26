// Canonical gamepad layout -> PS2 pad, and the PCSX2 [Pad1] import: see pad_map.h.
#include "pad_map.h"

#define NOMINMAX
#include <windows.h>
#include <knownfolders.h>
#include <shlobj.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace {
// libpad2 bit order: select l3 r3 start up right down left l2 r2 l1 r1 triangle circle cross square
const int STANDARD[16] = {C_BACK, C_LSTICK, C_RSTICK, C_START, C_DUP, C_DRIGHT, C_DDOWN, C_DLEFT,
                          C_LTRIGGER, C_RTRIGGER, C_LSHOULDER, C_RSHOULDER, C_NORTH, C_EAST, C_SOUTH, C_WEST};
// PCSX2's [Pad1] keys, in the same order.
const char* const PCSX2_BUTTONS[16] = {"Select", "L3", "R3", "Start", "Up", "Right", "Down", "Left",
                                       "L2", "R2", "L1", "R1", "Triangle", "Circle", "Cross", "Square"};
// PS2 stick half-axes in PadMapping::half order, as PCSX2 names them.
const char* const PCSX2_HALVES[8] = {"LLeft", "LRight", "LUp", "LDown", "RLeft", "RRight", "RUp", "RDown"};

std::string trim(std::string v) {
    size_t a = v.find_first_not_of(" \t\r\n"), b = v.find_last_not_of(" \t\r\n");
    return a == std::string::npos ? std::string() : v.substr(a, b - a + 1);
}

// A binding's control name (after "SDL-0/" or "XInput-0/") -> a source, -1 if unusable.
int source_of(const std::string& n) {
    static const struct { const char* name; int src; } names[] = {
        // SDL (PCSX2's SDL source)
        {"FaceSouth", C_SOUTH}, {"FaceEast", C_EAST}, {"FaceWest", C_WEST}, {"FaceNorth", C_NORTH},
        {"Back", C_BACK}, {"Start", C_START}, {"Guide", C_GUIDE}, {"LeftStick", C_LSTICK}, {"RightStick", C_RSTICK},
        {"LeftShoulder", C_LSHOULDER}, {"RightShoulder", C_RSHOULDER},
        {"DPadUp", C_DUP}, {"DPadRight", C_DRIGHT}, {"DPadDown", C_DDOWN}, {"DPadLeft", C_DLEFT},
        {"+LeftTrigger", C_LTRIGGER}, {"+RightTrigger", C_RTRIGGER}, {"LeftTrigger", C_LTRIGGER}, {"RightTrigger", C_RTRIGGER},
        // XInput (PCSX2's XInput source)
        {"A", C_SOUTH}, {"B", C_EAST}, {"X", C_WEST}, {"Y", C_NORTH},
        // sticks
        {"-LeftX", HALF + 0}, {"+LeftX", HALF + 1}, {"-LeftY", HALF + 2}, {"+LeftY", HALF + 3},
        {"-RightX", HALF + 4}, {"+RightX", HALF + 5}, {"-RightY", HALF + 6}, {"+RightY", HALF + 7},
    };
    for (auto& e : names) if (n == e.name) return e.src;
    // SDL's DualShock 3 pressure axes (SXS): JoyAxis6..15 = cross circle square triangle
    // L1 R1 up down left right. Bound to a PS2 button, they mean that button.
    const char* p = n.c_str();
    if (*p == '+' || *p == '-') p++;
    if (!std::strncmp(p, "FullJoyAxis", 11)) p += 4;
    if (!std::strncmp(p, "JoyAxis", 7)) {
        static const int axis_button[10] = {C_SOUTH, C_EAST, C_WEST, C_NORTH, C_LSHOULDER, C_RSHOULDER, C_DUP, C_DDOWN, C_DLEFT, C_DRIGHT};
        int a = std::atoi(p + 7);
        if (a >= 6 && a <= 15) return axis_button[a - 6];
    }
    return -1;
}

std::string documents_pcsx2_ini() {
    PWSTR docs = nullptr;
    std::string out;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Documents, 0, nullptr, &docs)) && docs) {
        std::wstring w = std::wstring(docs) + L"\\PCSX2\\inis\\PCSX2.ini";
        int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, nullptr, 0, nullptr, nullptr);
        if (n > 1) { out.resize((size_t)n - 1); WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, out.data(), n, nullptr, nullptr); }
    }
    if (docs) CoTaskMemFree(docs);
    return out;
}

FILE* open_utf8(const std::string& path) {
    int n = MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, nullptr, 0);
    std::wstring w((size_t)std::max(n, 1), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, w.data(), n);
    return _wfopen(w.c_str(), L"r");
}

// A canonical half-axis' value, 0..1.
float half_value(const CanonState& c, int h) {
    uint8_t v = (h >> 1) == 0 ? c.lx : (h >> 1) == 1 ? c.ly : (h >> 1) == 2 ? c.rx : c.ry;
    float x = ((float)v - 128.0f) / 127.0f;
    return std::clamp((h & 1) ? x : -x, 0.0f, 1.0f);
}
}  // namespace

namespace {
// A pad.ini [gamepad] control name -> source, -1 if unknown.
int gamepad_source(const std::string& n) {
    static const struct { const char* name; int src; } names[] = {
        {"cross", C_SOUTH}, {"circle", C_EAST}, {"square", C_WEST}, {"triangle", C_NORTH},
        {"select", C_BACK}, {"start", C_START}, {"ps", C_GUIDE}, {"l1", C_LSHOULDER}, {"r1", C_RSHOULDER},
        {"l2", C_LTRIGGER}, {"r2", C_RTRIGGER}, {"l3", C_LSTICK}, {"r3", C_RSTICK},
        {"up", C_DUP}, {"down", C_DDOWN}, {"left", C_DLEFT}, {"right", C_DRIGHT},
        {"a", C_SOUTH}, {"b", C_EAST}, {"x", C_WEST}, {"y", C_NORTH}, {"back", C_BACK}, {"view", C_BACK},
        {"menu", C_START}, {"guide", C_GUIDE}, {"lb", C_LSHOULDER}, {"rb", C_RSHOULDER},
        {"lt", C_LTRIGGER}, {"rt", C_RTRIGGER}, {"ls", C_LSTICK}, {"rs", C_RSTICK},
        {"lx-", HALF + 0}, {"lx+", HALF + 1}, {"ly-", HALF + 2}, {"ly+", HALF + 3},
        {"rx-", HALF + 4}, {"rx+", HALF + 5}, {"ry-", HALF + 6}, {"ry+", HALF + 7},
    };
    for (auto& e : names) if (n == e.name) return e.src;
    return -1;
}

bool parse_sources(const std::string& val, std::vector<int>& out) {
    out.clear();
    if (val == "none") return true;
    size_t i = 0;
    while (i <= val.size()) {
        size_t comma = val.find(',', i);
        std::string n = trim(val.substr(i, comma == std::string::npos ? std::string::npos : comma - i));
        i = comma == std::string::npos ? val.size() + 1 : comma + 1;
        if (n.empty()) continue;
        int s = gamepad_source(n);
        if (s < 0) return false;
        out.push_back(s);
    }
    return !out.empty();
}

bool parse_number(const std::string& v, float lo, float hi, float& out) {
    char* end = nullptr;
    float x = std::strtof(v.c_str(), &end);
    if (end == v.c_str() || *end || x < lo || x > hi) return false;
    out = x;
    return true;
}
}  // namespace

bool apply_gamepad_entry(PadMapping& m, const std::string& key, const std::string& val) {
    static const char* const PS2[16] = {"select", "l3", "r3", "start", "up", "right", "down", "left",
                                        "l2", "r2", "l1", "r1", "triangle", "circle", "cross", "square"};
    static const char* const HALVES[8] = {"lleft", "lright", "lup", "ldown", "rleft", "rright", "rup", "rdown"};
    std::vector<int> src;
    for (int b = 0; b < 16; b++)
        if (key == PS2[b]) { if (!parse_sources(val, src)) return false; m.button[b] = src; return true; }
    for (int h = 0; h < 8; h++)
        if (key == HALVES[h]) { if (!parse_sources(val, src)) return false; m.half[h] = src; return true; }
    float x;
    if (key == "modifier") { if (!parse_sources(val, src)) return false; m.modifier = src; return true; }
    if (key == "deadzone") { if (!parse_number(val, 0, 90, x)) return false; m.deadzone = x / 100; return true; }
    if (key == "button_deadzone") { if (!parse_number(val, 0, 90, x)) return false; m.button_deadzone = x / 100; return true; }
    if (key == "pressure_modifier") { if (!parse_number(val, 1, 100, x)) return false; m.pressure_modifier = x / 100; return true; }
    if (key == "axis_scale") { if (!parse_number(val, 0.1f, 4, x)) return false; m.axis_scale = x; return true; }
    if (key == "invert_l" || key == "invert_r") {
        int inv = val == "x" ? 1 : val == "y" ? 2 : val == "xy" || val == "yx" ? 3 : val == "none" || val == "0" ? 0 : -1;
        if (inv < 0) return false;
        (key == "invert_l" ? m.invert_l : m.invert_r) = inv;
        return true;
    }
    return false;
}

PadMapping default_pad_mapping() {
    PadMapping m;
    for (int b = 0; b < 16; b++) m.button[b] = {STANDARD[b]};
    for (int h = 0; h < 8; h++) m.half[h] = {HALF + h};
    m.deadzone = 0.2f;   // (XInput sticks rest up to ~24% off centre)
    return m;
}

bool load_pcsx2_mapping(const std::string& where, PadMapping& out, std::string& info) {
    std::string path = where == "auto" || where.empty() ? documents_pcsx2_ini() : where;
    if (path.empty()) { info = "no Documents folder"; return false; }
    FILE* f = open_utf8(path);
    if (!f) { info = "no " + path; return false; }
    PadMapping m;   // (empty: only what [Pad1] binds)
    std::string section, type;
    int used = 0;
    char line[1024];
    while (std::fgets(line, sizeof line, f)) {
        std::string l = trim(line);
        if (l.empty() || l[0] == ';' || l[0] == '#') continue;
        if (l[0] == '[') { section = trim(l.substr(1, l.find(']') - 1)); continue; }
        if (section != "Pad1") continue;
        size_t eq = l.find('=');
        if (eq == std::string::npos) continue;
        std::string key = trim(l.substr(0, eq)), val = trim(l.substr(eq + 1));
        if (key == "Type") { type = val; continue; }
        if (key == "Deadzone") { m.deadzone = std::clamp((float)std::atof(val.c_str()), 0.0f, 0.95f); continue; }
        if (key == "AxisScale") { m.axis_scale = std::clamp((float)std::atof(val.c_str()), 0.1f, 4.0f); continue; }
        if (key == "ButtonDeadzone") { m.button_deadzone = std::clamp((float)std::atof(val.c_str()), 0.0f, 0.95f); continue; }
        if (key == "PressureModifier") { m.pressure_modifier = std::clamp((float)std::atof(val.c_str()), 0.01f, 1.0f); continue; }
        if (key == "InvertL") { m.invert_l = std::atoi(val.c_str()) & 3; continue; }
        if (key == "InvertR") { m.invert_r = std::atoi(val.c_str()) & 3; continue; }
        // A binding: "SDL-0/FaceSouth", "XInput-0/A"; several may share a key. Chords
        // ("a & b"), keyboard and mouse bindings aren't used (the window has pad.ini).
        if (val.find('&') != std::string::npos) continue;
        size_t slash = val.find('/');
        if (slash == std::string::npos) continue;
        std::string dev = val.substr(0, slash), ctl = val.substr(slash + 1);
        if (dev.rfind("SDL-", 0) != 0 && dev.rfind("XInput-", 0) != 0) continue;
        int src = source_of(ctl);
        if (src < 0) continue;
        std::vector<int>* dst = nullptr;
        for (int b = 0; b < 16; b++) if (key == PCSX2_BUTTONS[b]) dst = &m.button[b];
        for (int h = 0; h < 8; h++) if (key == PCSX2_HALVES[h]) dst = &m.half[h];
        if (key == "Pressure") dst = &m.modifier;
        if (!dst) continue;   // (Analog, motors, ...)
        dst->push_back(src);
        used++;
    }
    std::fclose(f);
    if (!type.empty() && type != "DualShock2") { info = path + ": port 1 is a " + type + ", not a DualShock 2"; return false; }
    if (!used) { info = path + ": [Pad1] has no SDL / XInput controller bindings"; return false; }
    m.origin = "PCSX2 [Pad1] (" + path + ")";
    out = m;
    char b[64];
    std::snprintf(b, sizeof b, ": %d bindings", used);
    info = m.origin + b;
    return true;
}

void map_pad(const PadMapping& m, const CanonState& c, uint32_t& buttons, uint8_t press[16], uint8_t sticks[4]) {
    auto value = [&](int src) -> float {   // 0..1
        if (src >= HALF) return half_value(c, src - HALF);
        return src >= 0 && src < C_COUNT ? c.press[src] / 255.0f : 0.0f;
    };
    bool mod = false;
    for (int s : m.modifier) mod |= value(s) > 0.5f;
    for (int b = 0; b < 16; b++) {
        float v = 0;
        for (int s : m.button[b]) v = std::max(v, value(s));
        if (v <= m.button_deadzone || v <= 0) continue;
        if (mod) v *= m.pressure_modifier;
        int p = std::clamp((int)std::lround(v * 255.0f), 1, 255);
        buttons |= 1u << b;
        press[b] = (uint8_t)std::max<int>(press[b], p);
    }
    // Sticks: each axis from its two halves, dead zone on the stick's magnitude, then
    // the scale (PCSX2's AxisScale), clamped.
    float ax[4];   // LX LY RX RY, -1..1
    for (int a = 0; a < 4; a++) {
        float neg = 0, pos = 0;
        for (int s : m.half[a * 2]) neg = std::max(neg, value(s));
        for (int s : m.half[a * 2 + 1]) pos = std::max(pos, value(s));
        ax[a] = pos - neg;
    }
    for (int st = 0; st < 2; st++) {
        float& x = ax[st * 2];
        float& y = ax[st * 2 + 1];
        float mag = std::sqrt(x * x + y * y);
        if (mag <= m.deadzone) { x = y = 0; continue; }
        float k = m.deadzone > 0 ? (mag - m.deadzone) / (1.0f - m.deadzone) / mag : 1.0f;
        x *= k * m.axis_scale; y *= k * m.axis_scale;
        int inv = st == 0 ? m.invert_l : m.invert_r;
        if (inv & 1) x = -x;
        if (inv & 2) y = -y;
    }
    auto to_ps2 = [](float v) {
        if (v == 0) return (uint8_t)0x80;
        return (uint8_t)std::clamp((int)std::lround(128.0f + v * 127.5f), 0, 255);
    };
    sticks[2] = to_ps2(ax[0]); sticks[3] = to_ps2(ax[1]);
    sticks[0] = to_ps2(ax[2]); sticks[1] = to_ps2(ax[3]);
}
