// Win32 window for live play/testing. Keyboard (defaults):
//   arrows = D-pad        I / J / K / L = triangle / square / cross / circle
//   Enter = START         Backspace or Right Shift = SELECT
//   Q / E = L1 / R1       1 / 3 = L2 / R2        Z / C = L3 / R3
//   Tab (hold) = run as fast as possible           F12 = screenshot   F11 = thread report   F10 = graphics capture   F5 = savestate
//   F9 = FPS / ping overlay   F2 = typing mode (the keyboard types on the game's USB keyboard, for chat)
//   While typing, F1-F12 go to the game (its chat shortcuts): the hotkeys are Ctrl+F-key then.
//   Alt+Enter = borderless fullscreen on / off.
// Public mode (the launcher): none of these hotkeys but Alt+Enter; the keyboard is only
// the game's USB keyboard (or nothing), the controller plays.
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
#undef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00   // (display scaling functions)
#include "window.h"

#include "ds3.h"
#include "pad_map.h"
#include "usbkb.h"

#define NOMINMAX
#include <windows.h>
#include <algorithm>
#include <atomic>
#include <deque>
#include <mutex>
#include <thread>
#include <cmath>
#include <xmmintrin.h>
#include <mmsystem.h>

#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <string>
#include <vector>

// The emulation thread runs with the PS2's rounding toward zero (main.cpp), and the C
// library's number formatting follows MXCSR: 59.94 printed with %.0f came out as "59".
// Text for people (title, overlay, stats) is formatted with round-to-nearest.
struct HostRounding {
    unsigned saved = _mm_getcsr();
    HostRounding() { _mm_setcsr(saved & ~0x6000u); }
    ~HostRounding() { _mm_setcsr(saved); }
};

int g_display_aspect_w = 4, g_display_aspect_h = 3;   // (window.h)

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
struct XVibration { WORD left, right; };   // left: the low-frequency (large) motor
typedef DWORD(WINAPI* XInputSetStateFn)(DWORD, XVibration*);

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
    bool rumble = true;           // pass the game's vibration on to the controller
    bool ds3_rumble = false;      // ... including the DualShock 3 (an output report through DsHidMini): off by default,
                                  // DsHidMini (SXS) disturbed the pad's input when it got them (experiment: ds3_rumble = on)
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
                    else if (key == "rumble") c.rumble = on(val);
                    else if (key == "ds3_rumble") c.ds3_rumble = on(val);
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
    Window::Options opt;
    // Borderless fullscreen (window thread): the windowed placement to go back to.
    bool fs = false;
    RECT windowed{};
    RECT monitor_rect(int index) const;   // (index -1 or unknown: the primary / the window's own)
    void set_fullscreen(bool on);
    // The window lives on its own thread (its message loop keeps running while the window
    // is dragged or resized, which blocks the thread that pumps it): what the window
    // procedure sets and the emulation thread reads is atomic.
    std::thread ui;
    std::atomic<bool> closed{false}, focused{true}, shot{false}, report{false}, capture{false}, state{false};
    std::atomic<bool> keys[256] = {};
    // Typing mode (F2): the keyboard types on the game's USB keyboard (chat) instead of
    // driving the pad. Like a real keyboard, a report goes out when the set of held keys
    // changes (key down / key up; Windows' auto-repeat is ignored): the game's libusbkb
    // repeats a held key itself. Reports queue here (window thread) until the emulation
    // thread takes them.
    std::atomic<bool> typing{false}, title_dirty{false};
    std::mutex kb_mtx;
    std::vector<KbReport> kb_out;
    struct HeldKey { int vk; uint8_t usage; bool shift; };
    std::vector<HeldKey> kb_held;     // in press order (window thread)
    KbReport kb_last{};
    void kb_emit() {   // the held keys as a boot report (the six pressed last), if it changed
        KbReport r;
        size_t first = kb_held.size() > 6 ? kb_held.size() - 6 : 0;
        for (size_t i = first, n = 0; i < kb_held.size(); i++, n++) {
            r.b[2 + n] = kb_held[i].usage;
            if (kb_held[i].shift) r.b[0] |= 0x02;   // (left Shift)
        }
        if (std::memcmp(r.b, kb_last.b, 8) == 0) return;
        kb_last = r;
        std::lock_guard<std::mutex> l(kb_mtx);
        kb_out.push_back(r);
    }
    void kb_release_all() { kb_held.clear(); kb_emit(); }
    // The US key for what this key types now (with the current Shift state), or 0.
    static uint8_t kb_usage(WPARAM vk, LPARAM l, bool& shift) {
        shift = false;
        if (uint8_t u = usbkb_vk((int)vk)) return u;   // Enter, Backspace, arrows, ...
        BYTE ks[256];
        if (!GetKeyboardState(ks)) return 0;
        ks[VK_CONTROL] = ks[VK_LCONTROL] = ks[VK_RCONTROL] = 0;   // (Ctrl+key types a control code)
        wchar_t buf[4];
        // Flag 4: leave the keyboard state (dead keys) alone.
        int n = ToUnicode((UINT)vk, (UINT)((l >> 16) & 0xFF), ks, buf, 4, 4);
        uint8_t u = 0;
        if (n == 1 && !usbkb_char(buf[0], u, shift)) u = 0;
        return n == 1 ? u : 0;
    }
    BITMAPINFO bmi{};
    LARGE_INTEGER freq{}, base{}, last_present{}, title_at{};
    uint64_t vblanks = 0, vblanks_at_title = 0;
    XInputGetStateFn xinput = nullptr;
    XInputSetStateFn xinput_set = nullptr;
    int rumble_sent = -1, rumble_slot = -1;   // last vibration sent to an XInput pad (small | large << 8), its slot
    bool xinput_used = false;                 // an XInput pad was read this frame
    int xpad = 0;                     // XInput slot last seen connected
    int joy = -1;                     // joystick id in use (-1: none found yet)
    bool sony_pad = false;            // (a DualShock 4 / DualSense: touchpad = select)
    JOYCAPSW joycaps{};
    PadConfig pad;
    DWORD shown_buttons = 0, shown_pov = JOY_POVCENTERED;   // (show_input: last state printed)
    int shown_axes[6] = {};
    LARGE_INTEGER joy_scan_at{};      // (look for a controller again about once a second)
    Window::GpuSnapshot gpu_snapshot;
    Window::GpuShow gpu_show;
    // The frame queue: a snapshot of the displayed frame at each VBlank, shown one VBlank
    // later at an exact time (from the emulation loop as that time comes), so the uneven
    // cost of VBlanks (a 30 fps game does a whole frame's work in one of two) doesn't make
    // frames reach the screen unevenly. GPU snapshots live in the renderer; GDI ones here.
    struct Shot { bool gpu = false; LONGLONG deadline = 0, taken = 0; std::vector<uint32_t> px; uint32_t w = 0, h = 0; };
    Shot shots[3];
    std::deque<int> queue;            // slots waiting to be shown, oldest first
    void show_shot(int slot);
    void wait_until(LONGLONG target);   // (showing queued frames as their time comes)
    void precise_wait(LONGLONG target);
    std::wstring title;
    Ds3Reader ds3;                    // DualShock 3 with pressure (DsHidMini SXS)
    PadMapping map;                   // canonical controls -> PS2 (standard, or PCSX2's [Pad1])
    bool ready = false, ready_held = false, ready_key_held = false;   // the ready / unready weapon toggle
    bool ds3_seen = false;
    bool read_xinput_canon(CanonState& c);
    // Stats overlay: text drawn with GDI into a DIB section, redrawn when it changes.
    std::atomic<bool> overlay{false}, overlay_dirty{true};
    std::atomic<int> ov_mode{3};      // lines shown: 1 FPS, 2 ping
    Window::StatsSource stats;
    uint64_t game_frames_at_title = 0;
    double game_fps = 0, speed = 0;
    int pace_resets = 0;              // the schedule was reset after running > 0.1 s behind (MGO_PACE_STATS)
    double pace_lost = 0;             // seconds lost that way
    LARGE_INTEGER emu_from{};         // when vblank() last returned: the time to the next call is emulation (MGO_PACE_STATS)
    double emu_sum = 0, emu_max = 0;  // (ms, per stats line)
    int emu_n = 0;
    int ping_ms = -1, ov_font_h = 0;
    HDC ov_dc = nullptr, mask_dc = nullptr;      // the overlay (premultiplied BGRA) and its text mask
    HBITMAP ov_bmp = nullptr, mask_bmp = nullptr;
    HFONT ov_font = nullptr;
    uint32_t* ov_bits = nullptr;
    uint32_t* mask_bits = nullptr;
    int ov_w = 0, ov_h = 0, ov_x = 0, ov_y = 0, ov_pad = 0, ov_line = 0, ov_lead = 0;
    int ov_scale = 1, mask_w = 0, mask_h = 0;   // (a bitmap font is drawn at its size, then scaled by whole pixels)
    bool ov_bitmap_font = false;
    void draw_overlay(int client_w, int client_h);
    bool read_joystick(PadInput& in);

    static LRESULT CALLBACK proc(HWND h, UINT m, WPARAM w, LPARAM l) {
        auto* self = (Impl*)GetWindowLongPtrW(h, GWLP_USERDATA);
        if (self) {
            switch (m) {
                case WM_CLOSE: self->closed = true; return 0;
                case WM_DPICHANGED:   // (moved to a monitor with other display scaling: Windows' suggested size)
                    if (!self->fs) {
                        const RECT* s = (const RECT*)l;
                        SetWindowPos(h, nullptr, s->left, s->top, s->right - s->left, s->bottom - s->top, SWP_NOZORDER | SWP_NOACTIVATE);
                    }
                    return 0;
                case WM_SETFOCUS: self->focused = true; break;
                case WM_KILLFOCUS: self->focused = false; for (auto& k : self->keys) k = false; self->kb_release_all(); break;
                case WM_SETCURSOR:
                    if (self->fs && LOWORD(l) == HTCLIENT) { SetCursor(nullptr); return TRUE; }   // (no pointer over the fullscreen picture)
                    break;
                case WM_KEYDOWN: case WM_SYSKEYDOWN: {
                    const bool first = !(l & (1 << 30)), alt = (l & (1 << 29)) != 0;
                    if (w == VK_RETURN && alt) { if (first) self->set_fullscreen(!self->fs); return 0; }
                    if (w == VK_F4 && alt) break;   // (Alt+F4 closes, also while typing)
                    if (!self->opt.public_mode) {
                        // Hotkeys; while typing the F-keys belong to the game, so Ctrl+F-key then.
                        const bool hot = first && (!self->typing || (GetKeyState(VK_CONTROL) & 0x8000));
                        bool used = hot;
                        if (hot && w == VK_F12) self->shot = true;
                        else if (hot && w == VK_F11) self->report = true;
                        else if (hot && w == VK_F10) self->capture = true;
                        else if (hot && w == VK_F5) self->state = true;
                        else if (hot && w == VK_F9) { self->overlay = !self->overlay; self->overlay_dirty = true; }
                        else if (hot && w == VK_F2 && self->opt.keyboard) {   // typing mode on / off
                            self->typing = !self->typing;
                            for (auto& k : self->keys) k = false;
                            self->kb_release_all();
                            self->title_dirty = true;
                            std::printf("[kbd] typing mode %s\n", self->typing ? "on: the keyboard types (USB keyboard; F1-F12 go to the game), F2 or Ctrl+F2 for the pad" : "off");
                        } else used = false;
                        if (used) return 0;
                    }
                    if (self->opt.public_mode && !self->opt.keyboard) return 0;   // (the keyboard isn't connected)
                    if (self->typing) {
                        bool shift;
                        uint8_t u = (l & (1 << 30)) ? 0 : kb_usage(w, l, shift);   // (auto-repeat: already held)
                        if (u) {
                            bool held = false;
                            for (const HeldKey& k : self->kb_held) held |= k.vk == (int)w;
                            if (!held) { self->kb_held.push_back({(int)w, u, shift}); self->kb_emit(); }
                        }
                        return 0;   // (no WM_CHAR, no pad)
                    }

                    if (w < 256) self->keys[w] = true;
                    if (w == VK_SHIFT) self->keys[(GetKeyState(VK_RSHIFT) & 0x8000) ? VK_RSHIFT : VK_LSHIFT] = true;
                    if (m == WM_SYSKEYDOWN) return 0;   // keep Alt from opening the menu
                    break;
                }
                case WM_KEYUP: case WM_SYSKEYUP:
                    if (self->typing) {
                        auto& h = self->kb_held;
                        size_t before = h.size();
                        h.erase(std::remove_if(h.begin(), h.end(), [&](const HeldKey& k) { return k.vk == (int)w; }), h.end());
                        if (h.size() != before) self->kb_emit();
                        return 0;
                    }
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
        // The PS2 picture is 4:3 (16:9 with --widescreen) whatever the framebuffer width; letterbox to fit.
        int vw = cw, vh = cw * g_display_aspect_h / g_display_aspect_w;
        if (vh > ch) { vh = ch; vw = ch * g_display_aspect_w / g_display_aspect_h; }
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
            draw_overlay(cw, ch);
            BLENDFUNCTION bf{AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};   // (per-pixel, premultiplied)
            if (ov_dc && ov_w > 0) AlphaBlend(dc, ov_x, ov_y, ov_w, ov_h, ov_dc, 0, 0, ov_w, ov_h, bf);
        }
        ReleaseDC(hwnd, dc);
    }
};

// The overlay: "FPS 30" (the game's own frames per second; the emulation speed after it,
// yellow / red, only while below full speed) and "PING 42 ms", white text with a soft drop
// shadow and no box, in the top-left corner of the game picture, above the HUD's name and
// health bar, scaled with the picture (the font's height is 1.9% of the picture's). The font
// is Bahnschrift (square, digital-looking; built into Windows 10+), else Lucida Console /
// Consolas. Drawn into a premultiplied BGRA bitmap (AlphaBlend; the GPU blends the same
// pixels), again only when the numbers change.
void Window::Impl::draw_overlay(int cw, int ch) {
    HostRounding nearest;   // ("FPS 29" for 29.97 otherwise)
    int vw = cw, vh = cw * g_display_aspect_h / g_display_aspect_w;   // (the picture, letterboxed: as present)
    if (vh > ch) { vh = ch; vw = ch * g_display_aspect_w / g_display_aspect_h; }
    if (vw <= 0 || vh <= 0) return;   // (minimised: keep the bitmap; nothing is presented now)
    int vx = (cw - vw) / 2, vy = (ch - vh) / 2;
    int fh = std::max(11, (int)std::lround(vh * 0.019));   // (Consolas: its height; Terminal: picks the scale)
    int scale = std::max(1, (int)std::lround(vh / 600.0));
    int key = fh * 16 + scale;
    if (key != ov_font_h || !ov_dc) {
        if (ov_bmp) DeleteObject(ov_bmp);
        if (mask_bmp) DeleteObject(mask_bmp);
        if (ov_font) DeleteObject(ov_font);
        if (!ov_dc) ov_dc = CreateCompatibleDC(nullptr);
        if (!mask_dc) mask_dc = CreateCompatibleDC(nullptr);
        // A square, digital-looking face that ships with Windows: Bahnschrift (Windows 10+,
        // SemiBold), else Lucida Console, else Consolas; TrueType, antialiased, at the
        // picture's size (so it scales smoothly with the window).
        static const struct { const wchar_t* face; int weight; } faces[] = {
            {L"Bahnschrift SemiBold", FW_NORMAL}, {L"Bahnschrift", FW_SEMIBOLD}, {L"Lucida Console", FW_NORMAL}, {L"Consolas", FW_BOLD}};
        for (auto& f : faces) {
            if (ov_font) DeleteObject(ov_font);
            ov_font = CreateFontW(-fh, 0, 0, 0, f.weight, 0, 0, 0, DEFAULT_CHARSET, OUT_TT_PRECIS, CLIP_DEFAULT_PRECIS,
                                  ANTIALIASED_QUALITY, DEFAULT_PITCH | FF_DONTCARE, f.face);
            SelectObject(mask_dc, ov_font);
            wchar_t got[64] = {};
            GetTextFaceW(mask_dc, 64, got);
            if (_wcsicmp(got, f.face) == 0) break;   // (else Windows substituted another font: try the next)
        }
        ov_bitmap_font = false;
        ov_scale = 1;
        (void)scale;
        TEXTMETRICW tm{};
        GetTextMetricsW(mask_dc, &tm);
        ov_lead = tm.tmInternalLeading;                         // (caps and digits only: start at the cap line)
        int cap = std::max(1, (int)tm.tmAscent - ov_lead);
        int gap = ov_bitmap_font ? 3 : std::max(2, fh / 3);
        ov_line = cap + gap;                                    // (all in the mask's pixels)
        int pad = ov_bitmap_font ? 2 : std::max(2, fh / 4);     // room for the shadow
        SIZE sz{};
        GetTextExtentPoint32W(mask_dc, L"PING 9999 ms", 12, &sz);
        mask_w = sz.cx + pad * 2;
        mask_h = ov_line + cap + std::max(1, (int)tm.tmDescent / 2) + pad * 2;
        ov_pad = pad;
        ov_w = mask_w * ov_scale;
        ov_h = mask_h * ov_scale;
        BITMAPINFO bi{};
        bi.bmiHeader.biSize = sizeof bi.bmiHeader;
        bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32;
        bi.bmiHeader.biCompression = BI_RGB;
        void* bits = nullptr;
        bi.bmiHeader.biWidth = ov_w;
        bi.bmiHeader.biHeight = -ov_h;   // top-down
        ov_bmp = CreateDIBSection(ov_dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
        ov_bits = (uint32_t*)bits;
        bits = nullptr;
        bi.bmiHeader.biWidth = mask_w;
        bi.bmiHeader.biHeight = -mask_h;
        mask_bmp = CreateDIBSection(mask_dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
        mask_bits = (uint32_t*)bits;
        if (!ov_bmp || !mask_bmp) { ov_w = ov_h = 0; return; }
        SelectObject(ov_dc, ov_bmp);
        SelectObject(mask_dc, mask_bmp);
        ov_font_h = key;
        overlay_dirty = true;
    }
    ov_x = vx + std::max(2, (int)std::lround(vw * 0.012)) - ov_pad * ov_scale;
    ov_y = vy + std::max(2, (int)std::lround(vh * 0.008)) - ov_pad * ov_scale;
    if (!overlay_dirty) return;
    overlay_dirty = false;
    // The text, white on black (its coverage) at the font's size, each piece with its colour.
    struct Piece { int x0, x1; int y0, y1; uint32_t rgb; };
    std::vector<Piece> pieces;
    RECT all{0, 0, mask_w, mask_h};
    FillRect(mask_dc, &all, (HBRUSH)GetStockObject(BLACK_BRUSH));
    SetBkMode(mask_dc, TRANSPARENT);
    SetTextColor(mask_dc, RGB(255, 255, 255));
    auto text = [&](int x, int row, const char* s, uint32_t rgb) {   // (ASCII: the same in the OEM set)
        wchar_t w[64];
        int n = 0;
        for (; s[n] && n < 63; n++) w[n] = (wchar_t)(unsigned char)s[n];
        int y = ov_pad + row * ov_line - ov_lead;
        TextOutW(mask_dc, x, y, w, n);
        SIZE sz{};
        GetTextExtentPoint32W(mask_dc, w, n, &sz);
        pieces.push_back({x, x + sz.cx, y, std::min(mask_h, y + (int)sz.cy), rgb});
        return x + sz.cx;
    };
    char line[64];
    const int mode = ov_mode;
    int row = 0;
    if (mode & 1) {
        std::snprintf(line, sizeof line, "FPS %.0f", game_fps);
        int x = text(ov_pad, row, line, 0xF2F2F2);
        if (speed > 0 && speed < 97) {   // (emulation below full speed)
            std::snprintf(line, sizeof line, " %.0f%%", speed);
            text(x, row, line, speed >= 85 ? 0xF0C83C : 0xF05046);
        }
        row++;
    }
    if (mode & 2) {
        if (ping_ms < 0) std::snprintf(line, sizeof line, "PING --");
        else std::snprintf(line, sizeof line, "PING %d ms", std::min(ping_ms, 9999));
        text(ov_pad, row, line, 0xF2F2F2);
    }
    GdiFlush();
    // Coverage (scaled up by whole pixels for the bitmap font), then the shadow: the coverage
    // offset down-right and blurred (two box passes each way, close to a gaussian), black at
    // up to 80%.
    const int k = ov_scale, n = ov_w * ov_h;
    const int unit = ov_bitmap_font ? 12 * k : fh;   // (shadow size from the text height)
    const int off = std::max(1, unit / 12), rad = std::max(1, unit / 8);
    std::vector<float> cov(n), sh(n, 0.0f), tmp(std::max(ov_w, ov_h));
    std::vector<uint32_t> col(n);
    for (int y = 0; y < ov_h; y++)
        for (int x2 = 0; x2 < ov_w; x2++) {
            int mx = x2 / k, my = y / k;
            uint32_t m = mask_bits[my * mask_w + mx];
            cov[y * ov_w + x2] = std::max({m & 0xFF, (m >> 8) & 0xFF, (m >> 16) & 0xFF}) / 255.0f;
            uint32_t rgb = 0xF2F2F2;
            for (const Piece& p : pieces) if (mx >= p.x0 && mx < p.x1 && my >= p.y0 && my < p.y1) { rgb = p.rgb; break; }
            col[y * ov_w + x2] = rgb;
        }
    for (int y = off; y < ov_h; y++)
        for (int x2 = off; x2 < ov_w; x2++) sh[y * ov_w + x2] = cov[(y - off) * ov_w + x2 - off];
    auto blur = [&](bool horizontal) {
        int len = horizontal ? ov_w : ov_h, lines = horizontal ? ov_h : ov_w;
        for (int l = 0; l < lines; l++) {
            auto at = [&](int i2) -> float& { return horizontal ? sh[l * ov_w + i2] : sh[i2 * ov_w + l]; };
            float sum = 0;
            for (int i2 = 0; i2 <= rad && i2 < len; i2++) sum += at(i2);
            for (int i2 = 0; i2 < len; i2++) {
                tmp[i2] = sum / (2 * rad + 1);
                int a = i2 - rad, b = i2 + rad + 1;
                if (a >= 0) sum -= at(a);
                if (b < len) sum += at(b);
            }
            for (int i2 = 0; i2 < len; i2++) at(i2) = tmp[i2];
        }
    };
    for (int pass = 0; pass < 2; pass++) { blur(true); blur(false); }
    for (int i = 0; i < n; i++) {
        uint32_t rgb = col[i];
        float t = cov[i], s2 = std::min(1.0f, sh[i] * 1.8f) * 0.8f;
        float a = t + s2 * (1.0f - t);
        uint32_t A = (uint32_t)std::lround(a * 255.0f);
        uint32_t R = (uint32_t)std::lround(((rgb >> 16) & 0xFF) * t), G = (uint32_t)std::lround(((rgb >> 8) & 0xFF) * t),
                 B = (uint32_t)std::lround((rgb & 0xFF) * t);
        ov_bits[i] = A << 24 | std::min(R, A) << 16 | std::min(G, A) << 8 | std::min(B, A);
    }
}

Window::Window() : impl(new Impl) {}
Window::~Window() {
    if (impl->xinput_set && impl->rumble_sent > 0 && impl->rumble_slot >= 0) { XVibration off{0, 0}; impl->xinput_set((DWORD)impl->rumble_slot, &off); }
    if (impl->hwnd) PostMessageW(impl->hwnd, WM_APP + 1, 0, 0);   // (the window thread destroys it and ends)
    if (impl->ui.joinable()) impl->ui.join();
    if (impl->ov_dc) DeleteDC(impl->ov_dc);
    if (impl->ov_bmp) DeleteObject(impl->ov_bmp);
    if (impl->mask_dc) DeleteDC(impl->mask_dc);
    if (impl->mask_bmp) DeleteObject(impl->mask_bmp);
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
    // The window works in real pixels, so Windows doesn't draw it smaller and stretch it when the
    // display is scaled (125% and so on); its size in windowed mode follows the scaling instead.
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    const std::string& t = impl->opt.title.empty() ? title : impl->opt.title;
    impl->title = std::wstring(t.begin(), t.end());
    if (impl->opt.public_mode && impl->opt.keyboard) impl->typing = true;   // (the keyboard is the game's USB keyboard)
    // The window and its message loop on their own thread: a drag or resize (Windows' modal
    // move loop) then never stops emulation, presenting, sound or the network.
    std::atomic<int> made{0};   // 1 ok, -1 failed
    impl->ui = std::thread([this, inst, client_w, client_h, &made] {
        Impl* d = impl.get();
        // Centred on the chosen monitor, at its display scaling (scaled down to fit it if needed).
        RECT mon = d->monitor_rect(d->opt.monitor);
        int mw = mon.right - mon.left, mh = mon.bottom - mon.top;
        UINT dpi = 96;
        if (HMODULE shcore = LoadLibraryW(L"shcore.dll")) {   // (GetDpiForMonitor)
            using Fn = HRESULT(WINAPI*)(HMONITOR, int, UINT*, UINT*);
            UINT dx = 96, dy = 96;
            if (auto f = (Fn)(void*)GetProcAddress(shcore, "GetDpiForMonitor"))
                if (f(MonitorFromPoint(POINT{mon.left + mw / 2, mon.top + mh / 2}, MONITOR_DEFAULTTONEAREST), 0, &dx, &dy) == S_OK) dpi = dx;
            FreeLibrary(shcore);
        }
        RECT r{0, 0, MulDiv(client_w, dpi, 96), MulDiv(client_h, dpi, 96)};
        AdjustWindowRectExForDpi(&r, WS_OVERLAPPEDWINDOW, FALSE, 0, dpi);
        int ww = r.right - r.left, wh = r.bottom - r.top;
        if (ww > mw || wh > mh) { double k = std::min((double)mw / ww, (double)mh / wh) * 0.9; ww = (int)(ww * k); wh = (int)(wh * k); }
        d->hwnd = CreateWindowExW(0, CLASS_NAME, d->title.c_str(), WS_OVERLAPPEDWINDOW, mon.left + (mw - ww) / 2, mon.top + (mh - wh) / 2,
                                  ww, wh, nullptr, nullptr, inst, nullptr);
        if (!d->hwnd) { made = -1; return; }
        SetWindowLongPtrW(d->hwnd, GWLP_USERDATA, (LONG_PTR)d);
        if (HICON icon = (HICON)LoadImageW(inst, MAKEINTRESOURCEW(1), IMAGE_ICON, 0, 0, LR_DEFAULTSIZE)) {
            SendMessageW(d->hwnd, WM_SETICON, ICON_BIG, (LPARAM)icon);
            SendMessageW(d->hwnd, WM_SETICON, ICON_SMALL, (LPARAM)icon);
        }
        ShowWindow(d->hwnd, SW_SHOW);
        if (d->opt.fullscreen) d->set_fullscreen(true);
        made = 1;
        MSG msg;
        while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
            if (msg.message == WM_APP + 1) { DestroyWindow(d->hwnd); PostQuitMessage(0); continue; }
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    });
    while (!made) Sleep(1);
    if (made < 0) { impl->ui.join(); impl->hwnd = nullptr; return false; }
    QueryPerformanceFrequency(&impl->freq);
    QueryPerformanceCounter(&impl->base);
    impl->title_at = impl->base;
    for (const char* dll : {"xinput1_4.dll", "xinput1_3.dll", "xinput9_1_0.dll"})
        if (HMODULE m = LoadLibraryA(dll)) {
            impl->xinput = (XInputGetStateFn)(void*)GetProcAddress(m, "XInputGetState");
            impl->xinput_set = (XInputSetStateFn)(void*)GetProcAddress(m, "XInputSetState");
            if (impl->xinput) break;
        }
    impl->pad = load_pad_config();
    if (!impl->opt.rumble) impl->pad.rumble = false;
    if (impl->opt.public_mode) impl->pad.pcsx2 = "off";   // (public: the standard layouts, not another program's settings)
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

// Waits until `target` (QPC ticks): a high-resolution timer to ~1.2 ms before, then a spin.
void Window::Impl::precise_wait(LONGLONG target) {
    static HANDLE timer = [] {
        HANDLE h = CreateWaitableTimerExW(nullptr, nullptr, 0x00000002 /* CREATE_WAITABLE_TIMER_HIGH_RESOLUTION */, TIMER_ALL_ACCESS);
        if (!h) { timeBeginPeriod(1); h = CreateWaitableTimerW(nullptr, TRUE, nullptr); }   // (older Windows)
        return h;
    }();
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    double coarse = double(target - now.QuadPart) / double(freq.QuadPart) - 0.0012;
    if (coarse > 0 && timer) {
        LARGE_INTEGER rel;
        rel.QuadPart = -(LONGLONG)(coarse * 1e7);   // (100 ns units, relative)
        if (SetWaitableTimer(timer, &rel, 0, nullptr, nullptr, FALSE)) WaitForSingleObject(timer, 100);
    }
    for (;;) {
        QueryPerformanceCounter(&now);
        if (now.QuadPart >= target) return;
        YieldProcessor();
    }
}

void Window::Impl::show_shot(int slot) {
    Shot& s = shots[slot];
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    RECT rc{};
    GetClientRect(hwnd, &rc);
    int cw = rc.right - rc.left, ch = rc.bottom - rc.top;
    if (overlay) draw_overlay(cw, ch);
    bool ov = overlay && ov_bits && ov_w > 0;
    if (!(s.gpu && gpu_show && gpu_show(hwnd, cw, ch, slot, ov ? ov_bits : nullptr, ov_w, ov_h, ov_x, ov_y)))
        if (!s.px.empty()) present(s.px, s.w, s.h);
    {   // MGO_PACE_STATS=1: how evenly frames were shown (per 600)
        static const bool on = std::getenv("MGO_PACE_STATS") != nullptr;
        static LARGE_INTEGER prev{};
        static double sum = 0, sum2 = 0, worst = 0, held = 0, held_max = 0;
        static int count = 0;
        if (on) {
            double hd = double(now.QuadPart - s.taken) / double(freq.QuadPart) * 1000.0;   // (how long the queue held it)
            held += hd; held_max = std::max(held_max, hd);
            if (prev.QuadPart) {
                double dt = double(now.QuadPart - prev.QuadPart) / double(freq.QuadPart) * 1000.0;
                sum += dt; sum2 += dt * dt; worst = std::max(worst, std::fabs(dt - 1000.0 / 59.94)); count++;
                if (count == 600) {
                    HostRounding nearest;
                    double mean = sum / count;
                    std::printf("[pace] present interval: mean %.3f ms, spread (sd) %.3f ms, worst off %.2f ms; queue delay mean %.1f ms, max %.1f ms; fell behind %d times (%.0f ms lost in all); emulation %.1f ms per VBlank (max %.1f, of 16.7)\n",
                                mean, std::sqrt(std::max(0.0, sum2 / count - mean * mean)), worst, held / count, held_max, pace_resets, pace_lost * 1000.0,
                                emu_n ? emu_sum / emu_n : 0.0, emu_max);
                    emu_sum = emu_max = 0; emu_n = 0;
                    std::fflush(stdout);
                    sum = sum2 = worst = held = held_max = 0; count = 0;
                }
            }
            prev = now;
        }
    }
    last_present = now;
}

void Window::Impl::wait_until(LONGLONG target) {
    for (;;) {
        LONGLONG next = target;
        bool shot = !queue.empty() && shots[queue.front()].deadline < target;
        if (shot) next = shots[queue.front()].deadline;
        LARGE_INTEGER now;
        QueryPerformanceCounter(&now);
        if (now.QuadPart < next) precise_wait(next);
        if (!shot) return;
        int slot = queue.front();
        queue.pop_front();
        show_shot(slot);
    }
}

void Window::poll() {
    Impl& d = *impl;
    if (d.queue.empty()) return;
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    if (now.QuadPart < d.shots[d.queue.front()].deadline) return;
    int slot = d.queue.front();   // (several due: only the newest is worth showing)
    d.queue.pop_front();
    while (!d.queue.empty() && now.QuadPart >= d.shots[d.queue.front()].deadline) { slot = d.queue.front(); d.queue.pop_front(); }
    d.show_shot(slot);
}

bool Window::vblank(const FrameSource& source) {
    Impl& d = *impl;
    if (d.closed) return false;   // (messages are handled on the window's own thread)
    d.vblanks++;
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    if (d.emu_from.QuadPart) {   // (MGO_PACE_STATS: the emulation's own time for this VBlank, waits for the GPU included)
        double ms = double(now.QuadPart - d.emu_from.QuadPart) / double(d.freq.QuadPart) * 1000.0;
        d.emu_sum += ms; d.emu_max = std::max(d.emu_max, ms); d.emu_n++;
    }
    // VBlank n is due at base + n / 59.94 s; running behind by more than 0.1 s resets the
    // schedule (and drops the queue) instead of bursting to catch up.
    const double period = double(d.freq.QuadPart) / 59.94;
    bool fast = d.keys[VK_TAB];   // (keys are cleared when the window loses focus)
    LONGLONG due = d.base.QuadPart + (LONGLONG)(double(d.vblanks) * period);
    if (fast || double(now.QuadPart - due) > 0.1 * double(d.freq.QuadPart)) {
        if (!fast) { d.pace_resets++; d.pace_lost += double(now.QuadPart - due) / double(d.freq.QuadPart); }
        d.base.QuadPart = now.QuadPart - (LONGLONG)(double(d.vblanks) * period);
        due = now.QuadPart;
        d.queue.clear();
    }
    // This VBlank's picture into the queue, to be shown one VBlank from now (fast-forward:
    // now, at most ~60 a second).
    double since_present = double(now.QuadPart - d.last_present.QuadPart) / double(d.freq.QuadPart);
    if (!fast || since_present >= 1.0 / 62) {
        int slot = (int)(d.vblanks % 3);
        for (auto it = d.queue.begin(); it != d.queue.end(); ++it) if (*it == slot) { d.queue.erase(it); break; }   // (overrun)
        Impl::Shot& s = d.shots[slot];
        s.gpu = d.gpu_snapshot && d.gpu_snapshot(d.hwnd, slot);
        if (!s.gpu) source(s.px, s.w, s.h);
        // (MGO_FRAME_QUEUE=0: shown at this VBlank's own due time: lower latency, uneven on heavy scenes.)
        static const bool queue_on = [] { const char* v = std::getenv("MGO_FRAME_QUEUE"); return !(v && v[0] == '0'); }();
        s.deadline = fast ? now.QuadPart : due + (queue_on ? (LONGLONG)period : 0);
        s.taken = now.QuadPart;
        d.queue.push_back(slot);
        if (fast) poll();
    }
    // Pace: emulation of the next VBlank starts at this one's due time; queued frames are
    // shown at theirs meanwhile (and from poll() during emulation).
    d.wait_until(due);
    QueryPerformanceCounter(&now);
    double since_title = double(now.QuadPart - d.title_at.QuadPart) / double(d.freq.QuadPart);
    if (since_title >= 1.0 || (d.title_dirty.exchange(false) && since_title >= 0.1)) {
        HostRounding nearest;   // ("59 VBlanks/s" for 59.94 otherwise)
        double fps = double(d.vblanks - d.vblanks_at_title) / since_title;
        if (!d.opt.public_mode) {   // (public: the title stays the game's name)
            wchar_t buf[256];
            _snwprintf(buf, 256, L"%ls  -  %.0f VBlanks/s (%.0f%%)%ls%ls", d.title.c_str(), fps, fps / 59.94 * 100.0, fast ? L"  [fast]" : L"",
                       d.typing ? L"  [typing: F1-F12 to the game, F2 for the pad]" : L"");
            SetWindowTextW(d.hwnd, buf);
        }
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
    QueryPerformanceCounter(&d.emu_from);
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

void Window::set_gpu(GpuSnapshot snapshot, GpuShow show) { impl->gpu_snapshot = std::move(snapshot); impl->gpu_show = std::move(show); }
void Window::set_stats_source(StatsSource s) { impl->stats = std::move(s); }
void Window::set_overlay(bool on) { impl->overlay = on; impl->overlay_dirty = true; }
void Window::set_overlay_mode(int mode) {
    impl->ov_mode = mode & 3;
    impl->overlay = (mode & 3) != 0;
    impl->overlay_dirty = true;
}
void Window::set_options(const Options& o) { impl->opt = o; }

// The monitors in EnumDisplayMonitors order (the launcher lists them the same way).
RECT Window::Impl::monitor_rect(int index) const {
    struct Ctx { int want, at = 0; RECT r{}; bool found = false; } c{index};
    if (index >= 0)
        EnumDisplayMonitors(nullptr, nullptr, [](HMONITOR, HDC, LPRECT r, LPARAM p) -> BOOL {
            Ctx& c = *(Ctx*)p;
            if (c.at++ == c.want) { c.r = *r; c.found = true; return FALSE; }
            return TRUE;
        }, (LPARAM)&c);
    if (c.found) return c.r;
    MONITORINFO mi{}; mi.cbSize = sizeof mi;
    HMONITOR m = hwnd ? MonitorFromWindow(hwnd, MONITOR_DEFAULTTOPRIMARY) : MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
    GetMonitorInfoW(m, &mi);
    return mi.rcMonitor;
}

// Borderless fullscreen on the window's monitor (window thread: from Alt+Enter, or open()).
void Window::Impl::set_fullscreen(bool on) {
    if (on == fs || !hwnd) return;
    if (on) {
        GetWindowRect(hwnd, &windowed);
        MONITORINFO mi{}; mi.cbSize = sizeof mi;
        GetMonitorInfoW(MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST), &mi);
        RECT m = mi.rcMonitor;
        SetWindowLongPtrW(hwnd, GWL_STYLE, WS_POPUP | WS_VISIBLE);
        SetWindowPos(hwnd, HWND_TOP, m.left, m.top, m.right - m.left, m.bottom - m.top, SWP_FRAMECHANGED | SWP_SHOWWINDOW);
    } else {
        SetWindowLongPtrW(hwnd, GWL_STYLE, WS_OVERLAPPEDWINDOW | WS_VISIBLE);
        SetWindowPos(hwnd, nullptr, windowed.left, windowed.top, windowed.right - windowed.left, windowed.bottom - windowed.top,
                     SWP_NOZORDER | SWP_FRAMECHANGED | SWP_SHOWWINDOW);
    }
    fs = on;
    overlay_dirty = true;
}

void Window::take_keyboard(std::vector<KbReport>& out) {
    std::lock_guard<std::mutex> l(impl->kb_mtx);
    out.insert(out.end(), impl->kb_out.begin(), impl->kb_out.end());
    impl->kb_out.clear();
}

// The game's vibration for controller port 1 (once a VBlank): the small motor on / off
// and the large one 0-255, to the DualShock 3 and / or the XInput pad in use (large ->
// its low-frequency motor, small -> the high-frequency one). Sent when it changes.
void Window::set_rumble(bool small, uint8_t large) {
    Impl& d = *impl;
    if (!d.pad.rumble) { small = false; large = 0; }
    if (d.pad.use_ds3 && d.pad.ds3_rumble) d.ds3.set_rumble(small, large);
    int v = (small ? 1 : 0) | large << 8;
    if (d.xinput_set && d.xinput_used && (v != d.rumble_sent || d.xpad != d.rumble_slot)) {
        if (d.rumble_slot >= 0 && d.rumble_slot != d.xpad) { XVibration off{0, 0}; d.xinput_set((DWORD)d.rumble_slot, &off); }
        XVibration x{(WORD)(large * 257), (WORD)(small ? 0xFFFF : 0)};
        d.xinput_set((DWORD)d.xpad, &x);
        d.rumble_sent = v;
        d.rumble_slot = d.xpad;
    }
}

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
        d.xinput_used = d.read_xinput_canon(c);
        if (d.xinput_used) map_pad(d.map, c, in.buttons, in.press, in.sticks);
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
    return impl->shot.exchange(false);
}

bool Window::report_requested() {
    return impl->report.exchange(false);
}

bool Window::capture_requested() {
    return impl->capture.exchange(false);
}

bool Window::state_requested() {
    return impl->state.exchange(false);
}
