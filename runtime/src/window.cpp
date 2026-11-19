// Win32 window for live play/testing. Keyboard (defaults):
//   arrows = D-pad        I / J / K / L = triangle / square / cross / circle
//   Enter = START         Backspace or Right Shift = SELECT
//   Q / E = L1 / R1       1 / 3 = L2 / R2        Z / C = L3 / R3
//   Tab (hold) = run as fast as possible           F12 = screenshot   F11 = thread report   F10 = graphics capture   F5 = savestate
// Controllers: any connected XInput pad (Xbox layout: A cross, B circle, X square,
// Y triangle, Back select, Start start, shoulders L1/R1, triggers L2/R2, sticks),
// or else the first other game controller Windows knows (joystick API: generic
// USB/DirectInput pads, DualShock 4 / DualSense, PS2-to-USB adapters). Those use
// the PlayStation-style DirectInput layout by default (buttons 1-4 square /
// cross / circle / triangle, 5-8 L1 R1 L2 R2, 9 select, 10 start, 11-12 L3 R3,
// hat = D-pad, X/Y left stick, Z/R right stick); MGO_PAD_MAP changes it, e.g.
// MGO_PAD_MAP="triangle=1,circle=2,cross=3,square=4,rx=u,ry=r" (buttons are
// 1-based, axes x y z r u v; up/down/left/right can be buttons too).
#include "window.h"

#include <windows.h>
#include <mmsystem.h>

#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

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
// axis (0 X, 1 Y, 2 Z, 3 R, 4 U, 5 V).
struct JoyMap {
    int button[16] = {8, 10, 11, 9, -1, -1, -1, -1, 6, 7, 4, 5, 3, 2, 1, 0};
    int axis[4] = {2, 3, 0, 1};
};

JoyMap joy_map_from_env() {
    JoyMap m;
    const char* e = std::getenv("MGO_PAD_MAP");
    if (!e) return m;
    static const char* names[16] = {"select", "l3", "r3", "start", "up", "right", "down", "left",
                                    "l2", "r2", "l1", "r1", "triangle", "circle", "cross", "square"};
    static const char* sticks[4] = {"rx", "ry", "lx", "ly"};
    std::string s = e;
    size_t i = 0;
    while (i < s.size()) {
        size_t comma = s.find(',', i);
        std::string item = s.substr(i, comma == std::string::npos ? std::string::npos : comma - i);
        i = comma == std::string::npos ? s.size() : comma + 1;
        size_t eq = item.find('=');
        if (eq == std::string::npos) continue;
        std::string key = item.substr(0, eq), val = item.substr(eq + 1);
        for (char& c : key) c = (char)std::tolower((unsigned char)c);
        for (char& c : val) c = (char)std::tolower((unsigned char)c);
        for (int b = 0; b < 16; b++) if (key == names[b]) m.button[b] = val == "none" ? -1 : std::atoi(val.c_str()) - 1;
        for (int a = 0; a < 4; a++)
            if (key == sticks[a] && val.size() == 1) {
                const char* ax = std::strchr("xyzruv", val[0]);
                if (ax) m.axis[a] = (int)(ax - "xyzruv");
            }
    }
    return m;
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
    JOYCAPSW joycaps{};
    JoyMap joymap;
    LARGE_INTEGER joy_scan_at{};      // (look for a controller again about once a second)
    Window::GpuPresent gpu_present;
    std::wstring title;
    bool read_xinput(PadInput& in);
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
        ReleaseDC(hwnd, dc);
    }
};

Window::Window() : impl(new Impl) {}
Window::~Window() { if (impl->hwnd) DestroyWindow(impl->hwnd); }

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
    impl->joymap = joy_map_from_env();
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
        if (d.gpu_present && d.gpu_present(d.hwnd, rc.right - rc.left, rc.bottom - rc.top)) {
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
        d.title_at = now;
        d.vblanks_at_title = d.vblanks;
    }
    return true;
}

bool Window::Impl::read_xinput(PadInput& in) {
    if (!xinput) return false;
    for (int k = 0; k < 4; k++) {   // the slot that worked last time first
        int slot = (xpad + k) & 3;
        XState s{};
        if (xinput((DWORD)slot, &s) != 0) continue;
        xpad = slot;
        WORD b = s.pad.buttons;
        struct { WORD x; uint32_t bit; } map[] = {
            {0x0001, B_UP}, {0x0002, B_DOWN}, {0x0004, B_LEFT}, {0x0008, B_RIGHT}, {0x0010, B_START}, {0x0020, B_SELECT},
            {0x0040, B_L3}, {0x0080, B_R3}, {0x0100, B_L1}, {0x0200, B_R1},
            {0x1000, B_CROSS}, {0x2000, B_CIRCLE}, {0x4000, B_SQUARE}, {0x8000, B_TRIANGLE}};
        for (auto& m : map) if (b & m.x) in.buttons |= m.bit;
        if (s.pad.lt > 64) in.buttons |= B_L2;
        if (s.pad.rt > 64) in.buttons |= B_R2;
        auto axis = [](SHORT v, bool invert) {
            int x = invert ? -(int)v - 1 : (int)v;      // XInput up = +, PS2 up = 0x00
            if (x > -7849 && x < 7849) return (uint8_t)0x80;   // dead zone
            return (uint8_t)((x + 32768) >> 8);
        };
        in.sticks[0] = axis(s.pad.rx, false);
        in.sticks[1] = axis(s.pad.ry, true);
        in.sticks[2] = axis(s.pad.lx, false);
        in.sticks[3] = axis(s.pad.ly, true);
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
            std::printf("[pad] controller: %ls (%u buttons, %u axes)\n", caps.szPname, caps.wNumButtons, caps.wNumAxes);
            break;
        }
        if (joy < 0) return false;
    }
    JOYINFOEX ji{};
    ji.dwSize = sizeof ji;
    ji.dwFlags = JOY_RETURNALL;
    if (joyGetPosEx((UINT)joy, &ji) != JOYERR_NOERROR) { joy = -1; joy_scan_at = now; return false; }   // unplugged
    for (int b = 0; b < 16; b++) {
        int jb = joymap.button[b];
        if (jb >= 0 && jb < 32 && (ji.dwButtons >> jb) & 1) in.buttons |= 1u << b;
    }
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
        int ax = joymap.axis[a];
        if (ax < 0 || ax > 5 || hi[ax] <= lo[ax]) continue;
        int v = (int)(((uint64_t)(pos[ax] - lo[ax]) * 255) / (hi[ax] - lo[ax]));   // 0..255, down / right = 255 (as PS2)
        if (v > 128 - 31 && v < 128 + 31) v = 0x80;   // dead zone
        in.sticks[a] = (uint8_t)std::min(std::max(v, 0), 255);
    }
    return true;
}

void Window::set_gpu_present(GpuPresent p) { impl->gpu_present = std::move(p); }

PadInput Window::input() const {
    Impl& d = *impl;
    PadInput in;
    for (const KeyMap& k : KEYS) if (k.bit && d.keys[k.vk]) in.buttons |= k.bit;
    if (!d.read_xinput(in)) d.read_joystick(in);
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
