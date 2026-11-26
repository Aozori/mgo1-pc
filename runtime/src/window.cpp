// Win32 window for live play/testing. Keyboard (defaults):
//   arrows = D-pad        I / J / K / L = triangle / square / cross / circle
//   Enter = START         Backspace or Right Shift = SELECT
//   Q / E = L1 / R1       1 / 3 = L2 / R2        Z / C = L3 / R3
//   Tab (hold) = run as fast as possible           F12 = screenshot   F11 = thread report   F10 = graphics capture   F5 = savestate
//   F9 = FPS / ping overlay
// Controllers: any connected XInput pad (Xbox layout: A cross, B circle, X square,
// Y triangle, Back select, Start start, shoulders L1/R1, triggers L2/R2, sticks),
// or else the first other game controller Windows knows (joystick API: generic
// USB/DirectInput pads, DualShock 4 / DualSense, PS2-to-USB adapters), by default
// with the PlayStation-style DirectInput layout (buttons 1-4 square / cross /
// circle / triangle, 5-8 L1 R1 L2 R2, 9 select, 10 start, 11-12 L3 R3, hat = D-pad,
// X/Y left stick, Z/R right stick).
//
// pad.ini (MGO_PAD_INI, else pad.ini in the current folder, else next to the exe)
// changes the keyboard keys and the controller buttons/axes; see the commented
// pad.ini at the top of the repository. MGO_PAD_MAP="cross=3,rx=u,..." still
// overrides controller entries.
#include "window.h"

#include "ds3.h"
#include "pad_map.h"

#define NOMINMAX
#include <windows.h>
#include <algorithm>
#include <mmsystem.h>

#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <string>
#include <vector>

namespace {
// libpad2 digital bit numbers (pad_button_bit order)
enum : uint32_t {
    B_SELECT = 1u << 0, B_L3 = 1u << 1, B_R3 = 1u << 2, B_START = 1u << 3, B_UP = 1u << 4, B_RIGHT = 1u << 5,
    B_DOWN = 1u << 6, B_LEFT = 1u << 7, B_L2 = 1u << 8, B_R2 = 1u << 9, B_L1 = 1u << 10, B_R1 = 1u << 11,
    B_TRIANGLE = 1u << 12, B_CIRCLE = 1u << 13, B_CROSS = 1u << 14, B_SQUARE = 1u << 15,
};

struct KeyMap { int vk; uint32_t bit; };
const KeyMap KEYS[] = {
    {VK_UP, B_UP}, {VK_DOWN, B_DOWN}, {VK_LEFT, B_LEFT}, {VK_RIGHT, B_RIGHT},
    {'I', B_TRIANGLE}, {'J', B_SQUARE}, {'K', B_CROSS}, {'L', B_CIRCLE},
    {VK_RETURN, B_START}, {VK_BACK, B_SELECT}, {VK_RSHIFT, B_SELECT}, {VK_SHIFT, 0},
    {'Q', B_L1}, {'E', B_R1}, {'1', B_L2}, {'3', B_R2}, {'Z', B_L3}, {'C', B_R3},
};

// XInput, loaded at run time (no import dependency).
struct XGamepad { WORD buttons; BYTE lt, rt; SHORT lx, ly, rx, ry; };
struct XState { DWORD packet; XGamepad pad; };
typedef DWORD(WINAPI* XInputGetStateFn)(DWORD, XState*);

const wchar_t* CLASS_NAME = L"mgo1-run-window";

// Generic controller mapping: per PS2 button (pad_button_bit order) the joystick
// button number (0-based, -1 none), and per stick axis (RX RY LX LY) the joystick
// axis (0 X, 1 Y, 2 Z, 3 R, 4 U, 5 V, -1 none).
struct JoyMap {
    int button[16] = {8, 10, 11, 9, -1, -1, -1, -1, 6, 7, 4, 5, 3, 2, 1, 0};
    int axis[4] = {2, 3, 0, 1};
};

// Everything pad.ini can change.
struct PadConfig {
    std::vector<KeyMap> keys = std::vector<KeyMap>(std::begin(KEYS), std::end(KEYS));
    JoyMap joy;
    int deadzone = 31;            // stick dead zone around the centre, in 0..127 steps
    bool show_input = false;      // print raw controller buttons / hat / axes as they change
    // [options]
    int ready_button = 1;         // ready / unready weapon toggle (Master Collection: L3) on pads without pressure; -1 none
    int ready_pressure = 64;      // the light square press it holds (the game: ~20-112 raises the weapon, >= ~120 fires)
    bool ready_on_ds3 = false;    // also on a DualShock 3 (it has real pressure)
    bool use_ds3 = true;          // DualShock 3 with pressure through DsHidMini (SXS)
    std::string pcsx2 = "auto";   // PCSX2.ini to take [Pad1] from: auto (Documents\PCSX2\inis), off, or a path
    int ready_vk = 0;             // [keyboard] ready = key
    // [gamepad]: DualShock 3 / XInput mapping entries, applied over PCSX2's [Pad1] (or the
    // standard layout) when the window opens.
    std::vector<std::pair<std::string, std::string>> gamepad;
};

const char* const BUTTON_NAMES[16] = {"select", "l3", "r3", "start", "up", "right", "down", "left",
                                      "l2", "r2", "l1", "r1", "triangle", "circle", "cross", "square"};
const char* const STICK_NAMES[4] = {"rx", "ry", "lx", "ly"};

std::string lower_trim(std::string v) {
    size_t a = v.find_first_not_of(" \t\r\n"), b = v.find_last_not_of(" \t\r\n");
    v = a == std::string::npos ? std::string() : v.substr(a, b - a + 1);
    for (char& c : v) c = (char)std::tolower((unsigned char)c);
    return v;
}

std::string trim_keep_case(std::string v) {
    size_t cm = v.find_first_of(";#");
    if (cm != std::string::npos) v = v.substr(0, cm);
    size_t a = v.find_first_not_of(" \t\r\n"), b = v.find_last_not_of(" \t\r\n");
    return a == std::string::npos ? std::string() : v.substr(a, b - a + 1);
}

int button_index(const std::string& name) {
    for (int b = 0; b < 16; b++) if (name == BUTTON_NAMES[b]) return b;
    if (name == "x") return 14;   // (common aliases)
    if (name == "o") return 13;
    return -1;
}

// Key name -> virtual-key code (0 if unknown).
int vk_from_name(const std::string& n) {
    if (n.size() == 1 && ((n[0] >= 'a' && n[0] <= 'z') || (n[0] >= '0' && n[0] <= '9'))) return std::toupper((unsigned char)n[0]);
    static const struct { const char* name; int vk; } table[] = {
        {"up", VK_UP}, {"down", VK_DOWN}, {"left", VK_LEFT}, {"right", VK_RIGHT},
        {"enter", VK_RETURN}, {"return", VK_RETURN}, {"backspace", VK_BACK}, {"space", VK_SPACE}, {"tab", VK_TAB},
        {"escape", VK_ESCAPE}, {"esc", VK_ESCAPE}, {"shift", VK_SHIFT}, {"lshift", VK_LSHIFT}, {"rshift", VK_RSHIFT},
        {"ctrl", VK_CONTROL}, {"control", VK_CONTROL}, {"alt", VK_MENU}, {"insert", VK_INSERT}, {"delete", VK_DELETE},
        {"home", VK_HOME}, {"end", VK_END}, {"pageup", VK_PRIOR}, {"pagedown", VK_NEXT},
        {"comma", VK_OEM_COMMA}, {"period", VK_OEM_PERIOD}, {"minus", VK_OEM_MINUS}, {"equals", VK_OEM_PLUS},
        {"semicolon", VK_OEM_1}, {"slash", VK_OEM_2}, {"grave", VK_OEM_3}, {"lbracket", VK_OEM_4},
        {"backslash", VK_OEM_5}, {"rbracket", VK_OEM_6}, {"quote", VK_OEM_7},
        {"num0", VK_NUMPAD0}, {"num1", VK_NUMPAD1}, {"num2", VK_NUMPAD2}, {"num3", VK_NUMPAD3}, {"num4", VK_NUMPAD4},
        {"num5", VK_NUMPAD5}, {"num6", VK_NUMPAD6}, {"num7", VK_NUMPAD7}, {"num8", VK_NUMPAD8}, {"num9", VK_NUMPAD9},
        {"numplus", VK_ADD}, {"numminus", VK_SUBTRACT}, {"nummultiply", VK_MULTIPLY}, {"numdivide", VK_DIVIDE},
        {"numdecimal", VK_DECIMAL},
    };
    for (auto& t : table) if (n == t.name) return t.vk;
    if (n.size() >= 2 && n[0] == 'f') {
        int k = std::atoi(n.c_str() + 1);
        if (k >= 1 && k <= 12) return VK_F1 + k - 1;
    }
    return 0;
}

// One controller entry ("cross = 3", "rx = u", "deadzone = 25", "show_input = 1").
bool apply_controller(PadConfig& c, const std::string& key, const std::string& val) {
    int b = button_index(key);
    if (b >= 0) {
        if (val == "none") c.joy.button[b] = -1;
        else if (std::atoi(val.c_str()) >= 1 && std::atoi(val.c_str()) <= 32) c.joy.button[b] = std::atoi(val.c_str()) - 1;
        else return false;
        return true;
    }
    for (int a = 0; a < 4; a++)
        if (key == STICK_NAMES[a]) {
            if (val == "none") { c.joy.axis[a] = -1; return true; }
            const char* ax = val.size() == 1 ? std::strchr("xyzruv", val[0]) : nullptr;
            if (!ax || !*ax) return false;
            c.joy.axis[a] = (int)(ax - "xyzruv");
            return true;
        }
    if (key == "deadzone") {   // percent of the stick's travel
        int pct = std::atoi(val.c_str());
        if (pct < 0 || pct > 90) return false;
        c.deadzone = pct * 127 / 100;
        return true;
    }
    if (key == "show_input") { c.show_input = val == "1" || val == "yes" || val == "true" || val == "on"; return true; }
    return false;
}

std::string exe_dir() {
    wchar_t path[MAX_PATH];
    DWORD n = GetModuleFileNameW(nullptr, path, MAX_PATH);
    std::wstring w(path, n);
    size_t slash = w.find_last_of(L"\\/");
    w = slash == std::wstring::npos ? std::wstring() : w.substr(0, slash + 1);
    return std::string(w.begin(), w.end());
}

PadConfig load_pad_config() {
    PadConfig c;
    std::string path;
    if (const char* e = std::getenv("MGO_PAD_INI")) path = e;
    else {
        for (const std::string& cand : {std::string("pad.ini"), exe_dir() + "pad.ini"})
            if (FILE* t = std::fopen(cand.c_str(), "r")) { std::fclose(t); path = cand; break; }
    }
    if (!path.empty()) {
        FILE* f = std::fopen(path.c_str(), "r");
        if (!f) {
            std::printf("[pad] cannot open %s\n", path.c_str());
        } else {
            std::string section;
            bool cleared[16] = {};   // (a [keyboard] entry replaces that button's default keys)
            char line[512];
            int lineno = 0, used = 0;
            while (std::fgets(line, sizeof line, f)) {
                lineno++;
                std::string l = line;
                size_t cm = l.find_first_of(";#");
                if (cm != std::string::npos) l = l.substr(0, cm);
                l = lower_trim(l);
                if (l.empty()) continue;
                if (l.front() == '[') { section = lower_trim(l.substr(1, l.find(']') - 1)); continue; }
                size_t eq = l.find('=');
                if (eq == std::string::npos) { std::printf("[pad] %s:%d: expected name = value\n", path.c_str(), lineno); continue; }
                std::string key = lower_trim(l.substr(0, eq)), val = lower_trim(l.substr(eq + 1));
                bool ok = false;
                if (section == "keyboard" && key == "ready") {
                    c.ready_vk = vk_from_name(val);
                    ok = c.ready_vk != 0;
                } else if (section == "keyboard") {
                    int b = button_index(key);
                    if (b >= 0) {
                        ok = true;
                        bool none = false;
                        std::vector<int> vks;
                        size_t i = 0;
                        while (i <= val.size()) {   // several keys: "cross = k, space"
                            size_t comma = val.find(',', i);
                            std::string name = lower_trim(val.substr(i, comma == std::string::npos ? std::string::npos : comma - i));
                            i = comma == std::string::npos ? val.size() + 1 : comma + 1;
                            if (name.empty()) continue;
                            if (name == "none") { none = true; continue; }
                            int vk = vk_from_name(name);
                            if (!vk) { std::printf("[pad] %s:%d: unknown key \"%s\"\n", path.c_str(), lineno, name.c_str()); ok = false; continue; }
                            if (vk == VK_TAB || vk == VK_F5 || vk == VK_F10 || vk == VK_F11 || vk == VK_F12)
                                std::printf("[pad] %s:%d: note: \"%s\" is also a window hotkey\n", path.c_str(), lineno, name.c_str());
                            vks.push_back(vk);
                        }
                        // The button's default keys go only when this line gives it keys (or "none").
                        if ((!vks.empty() || none) && !cleared[b]) {
                            cleared[b] = true;
                            for (KeyMap& k : c.keys) if (k.bit == (1u << b)) k.bit = 0;
                        }
                        for (int vk : vks) c.keys.push_back({vk, 1u << b});
                    }
                } else if (section == "controller") {
                    ok = apply_controller(c, key, val);
                } else if (section == "gamepad") {
                    PadMapping check = default_pad_mapping();   // (checked now, for the line number)
                    ok = apply_gamepad_entry(check, key, val);
                    if (ok) c.gamepad.emplace_back(key, val);
                } else if (section == "options") {
                    auto on = [&](const std::string& v) { return v == "1" || v == "on" || v == "yes" || v == "true"; };
                    ok = true;
                    if (key == "ready_toggle") { c.ready_button = val == "none" ? -1 : button_index(val); ok = val == "none" || c.ready_button >= 0; }
                    else if (key == "ready_pressure") { c.ready_pressure = std::atoi(val.c_str()); ok = c.ready_pressure >= 1 && c.ready_pressure <= 255; }
                    else if (key == "ready_on_ds3") c.ready_on_ds3 = on(val);
                    else if (key == "ds3") c.use_ds3 = on(val);
                    else if (key == "pcsx2") {   // (a path keeps its case: from the line as written)
                        std::string raw = line;
                        size_t e2 = raw.find('=');
                        c.pcsx2 = val == "auto" || val == "off" || e2 == std::string::npos ? val : trim_keep_case(raw.substr(e2 + 1));
                    }
                    else ok = false;
                } else {
                    std::printf("[pad] %s:%d: entry outside [keyboard] / [controller] / [gamepad] / [options]\n", path.c_str(), lineno);
                    continue;
                }
                if (ok) used++;
                else std::printf("[pad] %s:%d: not understood: %s = %s\n", path.c_str(), lineno, key.c_str(), val.c_str());
            }
            std::fclose(f);
            std::printf("[pad] mapping from %s (%d entries)\n", path.c_str(), used);
        }
    }
    if (const char* e = std::getenv("MGO_PAD_MAP")) {   // controller entries, comma-separated (over pad.ini)
        std::string s = e;
        size_t i = 0;
        while (i < s.size()) {
            size_t comma = s.find(',', i);
            std::string item = s.substr(i, comma == std::string::npos ? std::string::npos : comma - i);
            i = comma == std::string::npos ? s.size() : comma + 1;
            size_t eq = item.find('=');
            if (eq != std::string::npos) apply_controller(c, lower_trim(item.substr(0, eq)), lower_trim(item.substr(eq + 1)));
        }
    }
    return c;
}
}  // namespace

struct Window::Impl {
    HWND hwnd = nullptr;
    bool closed = false, focused = true, shot = false, report = false, capture = false, state = false;
    bool keys[256] = {};
    BITMAPINFO bmi{};
    LARGE_INTEGER freq{}, base{}, last_present{}, title_at{};
    uint64_t vblanks = 0, vblanks_at_title = 0;
    XInputGetStateFn xinput = nullptr;
    int xpad = 0;                     // XInput slot last seen connected
    int joy = -1;                     // joystick id in use (-1: none found yet)
    bool sony_pad = false;            // (a DualShock 4 / DualSense: touchpad = select)
    JOYCAPSW joycaps{};
    PadConfig pad;
    DWORD shown_buttons = 0, shown_pov = JOY_POVCENTERED;   // (show_input: last state printed)
    int shown_axes[6] = {};
    LARGE_INTEGER joy_scan_at{};      // (look for a controller again about once a second)
    Window::GpuPresent gpu_present;
    std::wstring title;
    Ds3Reader ds3;                    // DualShock 3 with pressure (DsHidMini SXS)
    PadMapping map;                   // canonical controls -> PS2 (standard, or PCSX2's [Pad1])
    bool ready = false, ready_held = false, ready_key_held = false;   // the ready / unready weapon toggle
    bool ds3_seen = false;
    bool read_xinput_canon(CanonState& c);
    // Stats overlay: text drawn with GDI into a DIB section, redrawn when it changes.
    bool overlay = false, overlay_dirty = true;
    Window::StatsSource stats;
    uint64_t game_frames_at_title = 0;
    double game_fps = 0, speed = 0;
    int ping_ms = -1, ov_font_h = 0;
    HDC ov_dc = nullptr;
    HBITMAP ov_bmp = nullptr;
    HFONT ov_font = nullptr;
    uint32_t* ov_bits = nullptr;
    int ov_w = 0, ov_h = 0;
    void draw_overlay(int client_h);
    bool read_joystick(PadInput& in);

    static LRESULT CALLBACK proc(HWND h, UINT m, WPARAM w, LPARAM l) {
        auto* self = (Impl*)GetWindowLongPtrW(h, GWLP_USERDATA);
        if (self) {
            switch (m) {
                case WM_CLOSE: self->closed = true; return 0;
                case WM_SETFOCUS: self->focused = true; break;
                case WM_KILLFOCUS: self->focused = false; std::memset(self->keys, 0, sizeof self->keys); break;
                case WM_KEYDOWN: case WM_SYSKEYDOWN:
                    if (w == VK_F12 && !(l & (1 << 30))) self->shot = true;
                    if (w == VK_F11 && !(l & (1 << 30))) self->report = true;
                    if (w == VK_F10 && !(l & (1 << 30))) self->capture = true;
                    if (w == VK_F5 && !(l & (1 << 30))) self->state = true;
                    if (w == VK_F9 && !(l & (1 << 30))) { self->overlay = !self->overlay; self->overlay_dirty = true; }
                    if (w < 256) self->keys[w] = true;
                    if (w == VK_SHIFT) self->keys[(GetKeyState(VK_RSHIFT) & 0x8000) ? VK_RSHIFT : VK_LSHIFT] = true;
                    if (m == WM_SYSKEYDOWN && w != VK_F4) return 0;   // keep Alt from opening the menu
                    break;
                case WM_KEYUP: case WM_SYSKEYUP:
                    if (w < 256) self->keys[w] = false;
                    if (w == VK_SHIFT) { self->keys[VK_RSHIFT] = (GetKeyState(VK_RSHIFT) & 0x8000) != 0; self->keys[VK_LSHIFT] = (GetKeyState(VK_LSHIFT) & 0x8000) != 0; }
                    break;
                case WM_ERASEBKGND: return 1;
            }
        }
        return DefWindowProcW(h, m, w, l);
    }

    void present(const std::vector<uint32_t>& frame, uint32_t w, uint32_t h) {
        if (!hwnd || frame.empty()) return;
        RECT rc;
        GetClientRect(hwnd, &rc);
        int cw = rc.right - rc.left, ch = rc.bottom - rc.top;
        if (cw <= 0 || ch <= 0) return;
        // The PS2 picture is 4:3 whatever the framebuffer width; letterbox to fit.
        int vw = cw, vh = cw * 3 / 4;
        if (vh > ch) { vh = ch; vw = ch * 4 / 3; }
        int vx = (cw - vw) / 2, vy = (ch - vh) / 2;
        bmi.bmiHeader.biSize = sizeof bmi.bmiHeader;
        bmi.bmiHeader.biWidth = (LONG)w;
        bmi.bmiHeader.biHeight = -(LONG)h;   // top-down
        bmi.bmiHeader.biPlanes = 1;
        bmi.bmiHeader.biBitCount = 32;
        bmi.bmiHeader.biCompression = BI_RGB;
        // GS pixels are 0x00BBGGRR; a 32-bit DIB wants 0x00RRGGBB.
        static std::vector<uint32_t> bgr;
        bgr.resize(frame.size());
        for (size_t k = 0; k < frame.size(); k++) {
            uint32_t c = frame[k];
            bgr[k] = ((c & 0xFF) << 16) | (c & 0xFF00) | ((c >> 16) & 0xFF);
        }
        HDC dc = GetDC(hwnd);
        SetStretchBltMode(dc, COLORONCOLOR);
        if (vx > 0) { RECT a{0, 0, vx, ch}, b{vx + vw, 0, cw, ch}; FillRect(dc, &a, (HBRUSH)GetStockObject(BLACK_BRUSH)); FillRect(dc, &b, (HBRUSH)GetStockObject(BLACK_BRUSH)); }
        if (vy > 0) { RECT a{0, 0, cw, vy}, b{0, vy + vh, cw, ch}; FillRect(dc, &a, (HBRUSH)GetStockObject(BLACK_BRUSH)); FillRect(dc, &b, (HBRUSH)GetStockObject(BLACK_BRUSH)); }
        StretchDIBits(dc, vx, vy, vw, vh, 0, 0, (int)w, (int)h, bgr.data(), &bmi, DIB_RGB_COLORS, SRCCOPY);
        if (overlay) {
            draw_overlay(ch);
            if (ov_dc) BitBlt(dc, Window::OVERLAY_MARGIN, Window::OVERLAY_MARGIN, ov_w, ov_h, ov_dc, 0, 0, SRCCOPY);
        }
        ReleaseDC(hwnd, dc);
    }
};

// The overlay: two lines ("FPS 30  100%" = the game's frames per second and the emulation
// speed; "Ping 42 ms") on a dark box, sized with the window (font = 1/44 of its height).
void Window::Impl::draw_overlay(int client_h) {
    int fh = std::max(13, client_h / 44);
    if (fh != ov_font_h || !ov_dc) {
        if (ov_bmp) DeleteObject(ov_bmp);
        if (ov_font) DeleteObject(ov_font);
        if (!ov_dc) ov_dc = CreateCompatibleDC(nullptr);
        ov_font = CreateFontW(-fh, 0, 0, 0, FW_BOLD, 0, 0, 0, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                              NONANTIALIASED_QUALITY, FIXED_PITCH | FF_MODERN, L"Consolas");
        SelectObject(ov_dc, ov_font);
        SIZE sz{};
        GetTextExtentPoint32W(ov_dc, L"FPS 60  100%", 12, &sz);
        int pad = std::max(3, fh / 4);
        ov_w = sz.cx + pad * 2;
        ov_h = sz.cy * 2 + pad * 2;
        BITMAPINFO bi{};
        bi.bmiHeader.biSize = sizeof bi.bmiHeader;
        bi.bmiHeader.biWidth = ov_w;
        bi.bmiHeader.biHeight = -ov_h;   // top-down
        bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32;
        bi.bmiHeader.biCompression = BI_RGB;
        void* bits = nullptr;
        ov_bmp = CreateDIBSection(ov_dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
        ov_bits = (uint32_t*)bits;
        if (!ov_bmp) { ov_w = ov_h = 0; return; }
        SelectObject(ov_dc, ov_bmp);
        ov_font_h = fh;
        overlay_dirty = true;
    }
    if (!overlay_dirty) return;
    overlay_dirty = false;
    RECT all{0, 0, ov_w, ov_h};
    HBRUSH bg = CreateSolidBrush(RGB(16, 16, 16));
    FillRect(ov_dc, &all, bg);
    DeleteObject(bg);
    SetBkMode(ov_dc, TRANSPARENT);
    SIZE sz{};
    GetTextExtentPoint32W(ov_dc, L"P", 1, &sz);
    int pad = std::max(3, fh / 4);
    wchar_t line[64];
    int n = _snwprintf(line, 64, L"FPS %2.0f", game_fps);
    SetTextColor(ov_dc, RGB(235, 235, 235));
    TextOutW(ov_dc, pad, pad, line, n);
    n = _snwprintf(line, 64, L"%3.0f%%", speed);
    SetTextColor(ov_dc, speed >= 97 ? RGB(150, 150, 150) : speed >= 85 ? RGB(240, 200, 60) : RGB(240, 80, 70));
    TextOutW(ov_dc, pad + sz.cx * 8, pad, line, n);
    if (ping_ms < 0) n = _snwprintf(line, 64, L"Ping  --");
    else n = _snwprintf(line, 64, L"Ping %d ms", std::min(ping_ms, 9999));
    SetTextColor(ov_dc, ping_ms < 0 ? RGB(150, 150, 150) : ping_ms < 80 ? RGB(110, 220, 110) : ping_ms < 150 ? RGB(240, 200, 60) : RGB(240, 80, 70));
    TextOutW(ov_dc, pad, pad + sz.cy, line, n);
    GdiFlush();   // (the Vulkan path reads the bits directly)
}

Window::Window() : impl(new Impl) {}
Window::~Window() {
    if (impl->hwnd) DestroyWindow(impl->hwnd);
    if (impl->ov_dc) DeleteDC(impl->ov_dc);
    if (impl->ov_bmp) DeleteObject(impl->ov_bmp);
    if (impl->ov_font) DeleteObject(impl->ov_font);
}

bool Window::open(const std::string& title, int client_w, int client_h) {
    HINSTANCE inst = GetModuleHandleW(nullptr);
    WNDCLASSW wc{};
    wc.lpfnWndProc = Impl::proc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursorW(nullptr, (LPCWSTR)IDC_ARROW);
    wc.lpszClassName = CLASS_NAME;
    RegisterClassW(&wc);
    RECT r{0, 0, client_w, client_h};
    AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
    impl->title = std::wstring(title.begin(), title.end());
    impl->hwnd = CreateWindowExW(0, CLASS_NAME, impl->title.c_str(), WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT,
                                 r.right - r.left, r.bottom - r.top, nullptr, nullptr, inst, nullptr);
    if (!impl->hwnd) return false;
    SetWindowLongPtrW(impl->hwnd, GWLP_USERDATA, (LONG_PTR)impl.get());
    ShowWindow(impl->hwnd, SW_SHOW);
    QueryPerformanceFrequency(&impl->freq);
    QueryPerformanceCounter(&impl->base);
    impl->title_at = impl->base;
    for (const char* dll : {"xinput1_4.dll", "xinput1_3.dll", "xinput9_1_0.dll"})
        if (HMODULE m = LoadLibraryA(dll)) { impl->xinput = (XInputGetStateFn)(void*)GetProcAddress(m, "XInputGetState"); if (impl->xinput) break; }
    impl->pad = load_pad_config();
    impl->map = default_pad_mapping();
    if (impl->pad.pcsx2 != "off") {   // a controller set up for PCSX2 works the same here
        std::string info;
        if (load_pcsx2_mapping(impl->pad.pcsx2, impl->map, info)) std::printf("[pad] controller mapping: %s\n", info.c_str());
        else std::printf("[pad] controller mapping: standard layout (PCSX2's not used: %s)\n", info.c_str());
    }
    if (!impl->pad.gamepad.empty()) {   // pad.ini [gamepad] over it
        for (auto& [k, v] : impl->pad.gamepad) apply_gamepad_entry(impl->map, k, v);
        impl->map.origin += " + pad.ini [gamepad]";
        std::printf("[pad] controller mapping: %s (%zu entries)\n", impl->map.origin.c_str(), impl->pad.gamepad.size());
    }
    if (impl->pad.use_ds3) impl->ds3.start();
    return true;
}

bool Window::vblank(const FrameSource& source) {
    Impl& d = *impl;
    MSG msg;
    while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) { TranslateMessage(&msg); DispatchMessageW(&msg); }
    if (d.closed) return false;
    d.vblanks++;
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    double since_present = double(now.QuadPart - d.last_present.QuadPart) / double(d.freq.QuadPart);
    if (since_present >= 1.0 / 62) {
        RECT rc{};
        GetClientRect(d.hwnd, &rc);
        if (d.overlay) d.draw_overlay(rc.bottom - rc.top);
        bool ov = d.overlay && d.ov_bits && d.ov_w > 0;
        if (d.gpu_present && d.gpu_present(d.hwnd, rc.right - rc.left, rc.bottom - rc.top, ov ? d.ov_bits : nullptr, d.ov_w, d.ov_h)) {
            d.last_present = now;
        } else {
        static std::vector<uint32_t> frame;
        uint32_t w = 0, h = 0;
        source(frame, w, h);
        d.present(frame, w, h);
        d.last_present = now;
        }
    }
    // Pace: VBlank n is due at base + n / 59.94 s. Running behind by more than
    // 0.1 s resets the schedule instead of bursting to catch up.
    bool fast = d.keys[VK_TAB];   // (keys are cleared when the window loses focus)
    double due = double(d.vblanks) / 59.94;
    double t = double(now.QuadPart - d.base.QuadPart) / double(d.freq.QuadPart);
    if (fast || t - due > 0.1) {
        d.base.QuadPart = now.QuadPart - (LONGLONG)(due * double(d.freq.QuadPart));
    } else if (due > t) {
        DWORD ms = (DWORD)((due - t) * 1000.0);
        if (ms > 0) Sleep(ms);
    }
    double since_title = double(now.QuadPart - d.title_at.QuadPart) / double(d.freq.QuadPart);
    if (since_title >= 1.0) {
        double fps = double(d.vblanks - d.vblanks_at_title) / since_title;
        wchar_t buf[256];
        _snwprintf(buf, 256, L"%ls  -  %.0f VBlanks/s (%.0f%%)%ls", d.title.c_str(), fps, fps / 59.94 * 100.0, fast ? L"  [fast]" : L"");
        SetWindowTextW(d.hwnd, buf);
        if (d.stats) {   // (the overlay's numbers, once a second)
            Window::Stats st = d.stats();
            d.game_fps = double(st.game_frames - std::min(st.game_frames, d.game_frames_at_title)) / since_title;
            d.game_frames_at_title = st.game_frames;
            d.ping_ms = st.ping_ms;
        }
        d.speed = fps / 59.94 * 100.0;
        d.overlay_dirty = true;
        d.title_at = now;
        d.vblanks_at_title = d.vblanks;
    }
    return true;
}

// XInput into the canonical layout: buttons full, triggers as pressures, sticks.
bool Window::Impl::read_xinput_canon(CanonState& c) {
    if (!xinput) return false;
    for (int k = 0; k < 4; k++) {   // the slot that worked last time first
        int slot = (xpad + k) & 3;
        XState s{};
        if (xinput((DWORD)slot, &s) != 0) continue;
        xpad = slot;
        WORD b = s.pad.buttons;
        static const struct { WORD x; int c; } map[] = {
            {0x0001, C_DUP}, {0x0002, C_DDOWN}, {0x0004, C_DLEFT}, {0x0008, C_DRIGHT}, {0x0010, C_START}, {0x0020, C_BACK},
            {0x0040, C_LSTICK}, {0x0080, C_RSTICK}, {0x0100, C_LSHOULDER}, {0x0200, C_RSHOULDER},
            {0x1000, C_SOUTH}, {0x2000, C_EAST}, {0x4000, C_WEST}, {0x8000, C_NORTH}};
        for (auto& m : map) if (b & m.x) c.press[m.c] = 0xFF;
        c.press[C_LTRIGGER] = s.pad.lt > 30 ? s.pad.lt : 0;   // (XInput's trigger threshold)
        c.press[C_RTRIGGER] = s.pad.rt > 30 ? s.pad.rt : 0;
        auto axis = [](SHORT v, bool invert) {
            int x = invert ? -(int)v - 1 : (int)v;      // XInput up = +, PS2 up = 0x00
            return (uint8_t)((x + 32768) >> 8);
        };
        c.lx = axis(s.pad.lx, false); c.ly = axis(s.pad.ly, true);
        c.rx = axis(s.pad.rx, false); c.ry = axis(s.pad.ry, true);
        return true;
    }
    return false;
}

bool Window::Impl::read_joystick(PadInput& in) {
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    if (joy < 0) {   // find one (not too often: enumeration is slow)
        if (now.QuadPart - joy_scan_at.QuadPart < freq.QuadPart) return false;
        joy_scan_at = now;
        UINT n = joyGetNumDevs();
        for (UINT id = 0; id < n && id < 16; id++) {
            JOYCAPSW caps{};
            if (joyGetDevCapsW(id, &caps, sizeof caps) != JOYERR_NOERROR) continue;
            std::wstring name = caps.szPname;
            if (name.find(L"XBOX") != std::wstring::npos || name.find(L"Xbox") != std::wstring::npos ||
                name.find(L"XInput") != std::wstring::npos) continue;   // (read through XInput)
            JOYINFOEX ji{};
            ji.dwSize = sizeof ji;
            ji.dwFlags = JOY_RETURNALL;
            if (joyGetPosEx(id, &ji) != JOYERR_NOERROR) continue;
            joy = (int)id;
            joycaps = caps;
            sony_pad = name.find(L"Wireless Controller") != std::wstring::npos || name.find(L"DualSense") != std::wstring::npos ||
                       name.find(L"DUALSHOCK") != std::wstring::npos;
            std::printf("[pad] controller: %ls (%u buttons, %u axes)\n", caps.szPname, caps.wNumButtons, caps.wNumAxes);
            break;
        }
        if (joy < 0) return false;
    }
    JOYINFOEX ji{};
    ji.dwSize = sizeof ji;
    ji.dwFlags = JOY_RETURNALL;
    if (joyGetPosEx((UINT)joy, &ji) != JOYERR_NOERROR) { joy = -1; joy_scan_at = now; return false; }   // unplugged
    if (pad.show_input) {   // (pad.ini show_input = 1: which numbers to put in pad.ini)
        const DWORD pos[6] = {ji.dwXpos, ji.dwYpos, ji.dwZpos, ji.dwRpos, ji.dwUpos, ji.dwVpos};
        const UINT lo[6] = {joycaps.wXmin, joycaps.wYmin, joycaps.wZmin, joycaps.wRmin, joycaps.wUmin, joycaps.wVmin};
        const UINT hi[6] = {joycaps.wXmax, joycaps.wYmax, joycaps.wZmax, joycaps.wRmax, joycaps.wUmax, joycaps.wVmax};
        int axes[6];   // -1 / 0 / +1: pushed past half of its travel
        for (int a = 0; a < 6; a++) {
            axes[a] = 0;
            if (hi[a] > lo[a]) {
                int v = (int)(((uint64_t)(pos[a] - lo[a]) * 200) / (hi[a] - lo[a])) - 100;
                axes[a] = v < -50 ? -1 : v > 50 ? 1 : 0;
            }
        }
        DWORD pov = ji.dwPOV <= 36000 ? ji.dwPOV : JOY_POVCENTERED;
        if (ji.dwButtons != shown_buttons || pov != shown_pov || std::memcmp(axes, shown_axes, sizeof axes)) {
            std::printf("[pad] input:");
            for (int k = 0; k < 32; k++) if ((ji.dwButtons >> k) & 1) std::printf(" button %d", k + 1);
            if (pov != JOY_POVCENTERED) std::printf(" hat %u", (unsigned)(pov / 100));
            for (int a = 0; a < 6; a++) if (axes[a]) std::printf(" axis %c%c", "xyzruv"[a], axes[a] < 0 ? '-' : '+');
            if (!ji.dwButtons && pov == JOY_POVCENTERED && !axes[0] && !axes[1] && !axes[2] && !axes[3] && !axes[4] && !axes[5]) std::printf(" (released)");
            std::printf("\n");
            std::fflush(stdout);
            shown_buttons = ji.dwButtons;
            shown_pov = pov;
            std::memcpy(shown_axes, axes, sizeof axes);
        }
    }
    for (int b = 0; b < 16; b++) {
        int jb = pad.joy.button[b];
        if (jb >= 0 && jb < 32 && (ji.dwButtons >> jb) & 1) in.buttons |= 1u << b;
    }
    // DualShock 4 / DualSense (DirectInput button 14 = the touchpad click): the touchpad
    // opens the codec, as the Master Collection's layout (PS2 select).
    if (sony_pad && joycaps.wNumButtons >= 14 && ((ji.dwButtons >> 13) & 1)) in.buttons |= B_SELECT;
    if (ji.dwPOV != JOY_POVCENTERED && ji.dwPOV <= 36000) {   // hat in hundredths of a degree, 0 = up
        DWORD p = ji.dwPOV;
        if (p >= 31500 || p <= 4500) in.buttons |= B_UP;
        if (p >= 4500 && p <= 13500) in.buttons |= B_RIGHT;
        if (p >= 13500 && p <= 22500) in.buttons |= B_DOWN;
        if (p >= 22500 && p <= 31500) in.buttons |= B_LEFT;
    }
    const DWORD pos[6] = {ji.dwXpos, ji.dwYpos, ji.dwZpos, ji.dwRpos, ji.dwUpos, ji.dwVpos};
    const UINT lo[6] = {joycaps.wXmin, joycaps.wYmin, joycaps.wZmin, joycaps.wRmin, joycaps.wUmin, joycaps.wVmin};
    const UINT hi[6] = {joycaps.wXmax, joycaps.wYmax, joycaps.wZmax, joycaps.wRmax, joycaps.wUmax, joycaps.wVmax};
    for (int a = 0; a < 4; a++) {
        int ax = pad.joy.axis[a];
        if (ax < 0 || ax > 5 || hi[ax] <= lo[ax]) continue;
        int v = (int)(((uint64_t)(pos[ax] - lo[ax]) * 255) / (hi[ax] - lo[ax]));   // 0..255, down / right = 255 (as PS2)
        if (v > 128 - pad.deadzone && v < 128 + pad.deadzone) v = 0x80;   // dead zone
        in.sticks[a] = (uint8_t)std::min(std::max(v, 0), 255);
    }
    return true;
}

void Window::set_gpu_present(GpuPresent p) { impl->gpu_present = std::move(p); }
void Window::set_stats_source(StatsSource s) { impl->stats = std::move(s); }
void Window::set_overlay(bool on) { impl->overlay = on; impl->overlay_dirty = true; }

PadInput Window::input() const {
    Impl& d = *impl;
    PadInput in;
    for (const KeyMap& k : d.pad.keys) if (k.bit && d.keys[k.vk]) in.buttons |= k.bit;
    // Controllers, first found: a DualShock 3 with pressure (DsHidMini SXS), an XInput
    // pad (both through the canonical layout and the mapping: standard or PCSX2's
    // [Pad1]), else any other game controller (pad.ini [controller]).
    Ds3State s = d.pad.use_ds3 ? d.ds3.state() : Ds3State{};
    CanonState c;
    bool pressure_pad = false;
    if (s.connected) {
        if (!d.ds3_seen) { d.ds3_seen = true; std::printf("[pad] DualShock 3 in use, with pressure; mapping: %s\n", d.map.origin.c_str()); }
        c.press[C_SOUTH] = s.press[14]; c.press[C_EAST] = s.press[13]; c.press[C_WEST] = s.press[15]; c.press[C_NORTH] = s.press[12];
        c.press[C_BACK] = s.press[0]; c.press[C_LSTICK] = s.press[1]; c.press[C_RSTICK] = s.press[2]; c.press[C_START] = s.press[3];
        c.press[C_DUP] = s.press[4]; c.press[C_DRIGHT] = s.press[5]; c.press[C_DDOWN] = s.press[6]; c.press[C_DLEFT] = s.press[7];
        c.press[C_LTRIGGER] = s.press[8]; c.press[C_RTRIGGER] = s.press[9]; c.press[C_LSHOULDER] = s.press[10]; c.press[C_RSHOULDER] = s.press[11];
        c.press[C_GUIDE] = s.ps ? 0xFF : 0;
        c.lx = s.sticks[2]; c.ly = s.sticks[3]; c.rx = s.sticks[0]; c.ry = s.sticks[1];
        map_pad(d.map, c, in.buttons, in.press, in.sticks);
        pressure_pad = true;
    } else {
        if (d.ds3_seen) { d.ds3_seen = false; }
        if (d.read_xinput_canon(c)) map_pad(d.map, c, in.buttons, in.press, in.sticks);
        else d.read_joystick(in);
    }
    // Ready / unready weapon (the Master Collection's L3), for pads without pressure:
    // its button toggles a light square press (raises the weapon without firing);
    // pressing square while ready fires (a full press) and returns to ready; toggling
    // off releases from the light press, which lowers the weapon without firing.
    bool on_pad = d.pad.ready_button >= 0 && (!pressure_pad || d.pad.ready_on_ds3);
    if (on_pad) {
        uint32_t rb = 1u << d.pad.ready_button;
        bool held = (in.buttons & rb) != 0;
        if (held && !d.ready_held) d.ready = !d.ready;
        d.ready_held = held;
        in.buttons &= ~rb;   // (used by the toggle, not passed on)
        in.press[d.pad.ready_button] = 0;
    }
    if (d.pad.ready_vk) {
        bool k = d.keys[d.pad.ready_vk];
        if (k && !d.ready_key_held) d.ready = !d.ready;
        d.ready_key_held = k;
    }
    if (!on_pad && !d.pad.ready_vk) d.ready = false;
    if (d.ready) {
        const int SQ = 15;
        if (in.buttons & (1u << SQ)) { if (!in.press[SQ]) in.press[SQ] = 0xFF; }
        else { in.buttons |= 1u << SQ; in.press[SQ] = (uint8_t)d.pad.ready_pressure; }
    }
    return in;
}

bool Window::screenshot_requested() {
    bool s = impl->shot;
    impl->shot = false;
    return s;
}

bool Window::report_requested() {
    bool r = impl->report;
    impl->report = false;
    return r;
}

bool Window::capture_requested() {
    bool c = impl->capture;
    impl->capture = false;
    return c;
}

bool Window::state_requested() {
    bool r = impl->state;
    impl->state = false;
    return r;
}
