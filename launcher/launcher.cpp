// MGO Launcher: picks the player's disc 2 image, checks it and builds the game's files from
// it (through mgo1-run --verify-disc / --build-game), keeps the settings (launcher.ini next
// to the exe) and starts mgo1-run with them. Native Win32, drawn with GDI in the style of a
// game menu: a column of sections on the left, their options on the right.
//
// The launcher's folder holds: MGOLauncher.exe, mgo1-run.exe, launcher.ini, game\ (the
// built executable), memcard\ (the memory card), logs\ (the last run's output) and
// crash_*.txt / .dmp (crash reports for support).
#define NOMINMAX
#define _WIN32_WINNT 0x0A00
#define WINVER 0x0A00
#define UNICODE
#define _UNICODE
#include <windows.h>
#include <commdlg.h>
#include <shellapi.h>
#include <shlobj.h>
#include <windowsx.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <functional>
#include <string>
#include <thread>
#include <vector>

#include "ds3.h"
#include "pad_map.h"

#ifndef MGO_VERSION
#define MGO_VERSION "dev"
#endif

namespace fs = std::filesystem;

namespace {

// ---------------------------------------------------------------------------
// Settings (launcher.ini)

struct Settings {
    std::wstring iso;
    int renderer = 0;    // 0 Vulkan, 1 software
    int scale = 1;       // 1-4 (Vulkan)
    int aspect = 0;      // 0 4:3, 1 16:9, 2 16:9 with the HUD kept 4:3 in the middle, 3 the same at the picture's edges
    int display = 0;     // 0 windowed, 1 borderless fullscreen
    int monitor = 0;
    int overlay = 0;     // 0 off, 1 FPS, 2 ping, 3 both
    std::wstring dns;
    bool keyboard = true;
    bool vibration = true;
    bool operator==(const Settings& o) const {
        return iso == o.iso && renderer == o.renderer && scale == o.scale && aspect == o.aspect && display == o.display &&
               monitor == o.monitor && overlay == o.overlay && dns == o.dns && keyboard == o.keyboard &&
               vibration == o.vibration;
    }
};

std::wstring g_root;   // the launcher's folder (with a trailing backslash)
std::wstring ini_path() { return g_root + L"launcher.ini"; }

std::wstring ini_get(const wchar_t* sec, const wchar_t* key, const wchar_t* def = L"") {
    wchar_t buf[2048];
    GetPrivateProfileStringW(sec, key, def, buf, 2048, ini_path().c_str());
    return buf;
}
int ini_int(const wchar_t* sec, const wchar_t* key, int def) { return (int)GetPrivateProfileIntW(sec, key, def, ini_path().c_str()); }
void ini_set(const wchar_t* sec, const wchar_t* key, const std::wstring& v) { WritePrivateProfileStringW(sec, key, v.c_str(), ini_path().c_str()); }

Settings load_settings() {
    Settings s;
    s.iso = ini_get(L"game", L"iso");
    s.renderer = std::clamp(ini_int(L"picture", L"renderer", 0), 0, 1);
    s.scale = std::clamp(ini_int(L"picture", L"scale", 1), 1, 4);
    s.aspect = std::clamp(ini_int(L"picture", L"aspect", 0), 0, 3);
    s.display = std::clamp(ini_int(L"picture", L"display", 0), 0, 1);
    s.monitor = std::max(0, ini_int(L"picture", L"monitor", 0));
    s.overlay = std::clamp(ini_int(L"picture", L"overlay", 0), 0, 3);
    s.dns = ini_get(L"network", L"dns");
    s.keyboard = ini_int(L"controls", L"keyboard", 1) != 0;
    s.vibration = ini_int(L"controls", L"vibration", 1) != 0;
    return s;
}

void save_settings(const Settings& s) {
    ini_set(L"game", L"iso", s.iso);
    ini_set(L"picture", L"renderer", std::to_wstring(s.renderer));
    ini_set(L"picture", L"scale", std::to_wstring(s.scale));
    ini_set(L"picture", L"aspect", std::to_wstring(s.aspect));
    ini_set(L"picture", L"display", std::to_wstring(s.display));
    ini_set(L"picture", L"monitor", std::to_wstring(s.monitor));
    ini_set(L"picture", L"overlay", std::to_wstring(s.overlay));
    ini_set(L"network", L"dns", s.dns);
    ini_set(L"controls", L"keyboard", s.keyboard ? L"1" : L"0");
    ini_set(L"controls", L"vibration", s.vibration ? L"1" : L"0");
}

std::wstring widen(const std::string& s) {
    if (s.empty()) return L"";
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), w.data(), n);
    return w;
}

std::wstring game_exe() { return g_root + L"game\\MGS3_N.bin"; }
std::wstring runtime_exe() { return g_root + L"mgo1-run.exe"; }

// The monitors, in EnumDisplayMonitors order (mgo1-run --monitor uses the same order).
std::vector<std::wstring> list_monitors() {
    std::vector<std::wstring> out;
    EnumDisplayMonitors(nullptr, nullptr, [](HMONITOR m, HDC, LPRECT r, LPARAM p) -> BOOL {
        auto& v = *(std::vector<std::wstring>*)p;
        MONITORINFOEXW mi{};
        mi.cbSize = sizeof mi;
        GetMonitorInfoW(m, &mi);
        std::wstring name;
        DISPLAY_DEVICEW dd{};
        dd.cb = sizeof dd;
        if (EnumDisplayDevicesW(mi.szDevice, 0, &dd, 0)) name = dd.DeviceString;
        wchar_t buf[256];
        _snwprintf(buf, 256, L"%d: %ls (%ldx%ld)%ls", (int)v.size() + 1, name.empty() ? L"Display" : name.c_str(), r->right - r->left,
                   r->bottom - r->top, (mi.dwFlags & MONITORINFOF_PRIMARY) ? L", main" : L"");
        v.push_back(buf);
        return TRUE;
    }, (LPARAM)&out);
    return out;
}

bool vulkan_present() {
    HMODULE m = LoadLibraryW(L"vulkan-1.dll");
    if (!m) return false;
    FreeLibrary(m);
    return true;
}

// ---------------------------------------------------------------------------
// Child processes: mgo1-run's disc tools (output read line by line) and the game.

constexpr UINT WM_TOOL_LINE = WM_APP + 1, WM_TOOL_DONE = WM_APP + 2, WM_GAME_EXIT = WM_APP + 3;

std::wstring quote(const std::wstring& a) {
    if (!a.empty() && a.find_first_of(L" \t\"") == std::wstring::npos) return a;
    std::wstring q = L"\"";
    for (size_t i = 0; i < a.size(); i++) {
        size_t bs = 0;
        while (i < a.size() && a[i] == L'\\') { bs++; i++; }
        if (i == a.size()) { q.append(bs * 2, L'\\'); break; }
        if (a[i] == L'"') { q.append(bs * 2 + 1, L'\\'); q += L'"'; }
        else { q.append(bs, L'\\'); q += a[i]; }
    }
    return q + L"\"";
}

// Starts mgo1-run with args; each output line goes to the window as WM_TOOL_LINE (a
// heap std::string), then WM_TOOL_DONE with the exit code.
bool run_tool(HWND hwnd, const std::vector<std::wstring>& args) {
    SECURITY_ATTRIBUTES sa{sizeof sa, nullptr, TRUE};
    HANDLE rd = nullptr, wr = nullptr;
    if (!CreatePipe(&rd, &wr, &sa, 0)) return false;
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
    std::wstring cmd = quote(runtime_exe());
    for (auto& a : args) cmd += L" " + quote(a);
    STARTUPINFOW si{sizeof si};
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = si.hStdError = wr;
    si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    PROCESS_INFORMATION pi{};
    BOOL ok = CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, g_root.c_str(), &si, &pi);
    CloseHandle(wr);
    if (!ok) { CloseHandle(rd); return false; }
    CloseHandle(pi.hThread);
    std::thread([hwnd, rd, proc = pi.hProcess] {
        std::string pending;
        char buf[4096];
        DWORD n;
        while (ReadFile(rd, buf, sizeof buf, &n, nullptr) && n) {
            pending.append(buf, n);
            size_t nl;
            while ((nl = pending.find('\n')) != std::string::npos) {
                std::string line = pending.substr(0, nl);
                if (!line.empty() && line.back() == '\r') line.pop_back();
                PostMessageW(hwnd, WM_TOOL_LINE, 0, (LPARAM) new std::string(line));
                pending.erase(0, nl + 1);
            }
        }
        WaitForSingleObject(proc, INFINITE);
        DWORD code = 1;
        GetExitCodeProcess(proc, &code);
        CloseHandle(proc);
        CloseHandle(rd);
        PostMessageW(hwnd, WM_TOOL_DONE, code, 0);
    }).detach();
    return true;
}

// ---------------------------------------------------------------------------
// Pad tester: the controller the game would use, read the same way (DualShock 3 with
// pressure through DsHidMini SXS, else XInput, else another game controller).

struct XGamepad { WORD buttons; BYTE lt, rt; SHORT lx, ly, rx, ry; };
struct XState { DWORD packet; XGamepad pad; };
typedef DWORD(WINAPI* XInputGetStateFn)(DWORD, XState*);

struct PadView {
    int source = 0;   // 0 none, 1 DualShock 3 (pressure), 2 XInput, 3 other controller
    std::wstring name;
    uint32_t buttons = 0;
    uint8_t press[16] = {};
    uint8_t sticks[4] = {0x80, 0x80, 0x80, 0x80};   // RX RY LX LY
};

struct PadTester {
    Ds3Reader ds3;
    bool started = false;
    XInputGetStateFn xinput = nullptr;
    PadMapping map = default_pad_mapping();
    int joy = -1;
    std::wstring joy_name;
    DWORD joy_scan = 0;
    void start() {
        if (started) return;
        started = true;
        ds3.start();
        for (const wchar_t* dll : {L"xinput1_4.dll", L"xinput1_3.dll", L"xinput9_1_0.dll"})
            if (HMODULE m = LoadLibraryW(dll)) {
                xinput = (XInputGetStateFn)(void*)GetProcAddress(m, "XInputGetState");
                if (xinput) break;
            }
    }
    PadView read() {
        PadView v;
        Ds3State s = ds3.state();
        CanonState c;
        if (s.connected) {
            v.source = 1;
            v.name = L"DualShock 3 (DsHidMini SXS, pressure-sensitive)";
            c.press[C_SOUTH] = s.press[14]; c.press[C_EAST] = s.press[13]; c.press[C_WEST] = s.press[15]; c.press[C_NORTH] = s.press[12];
            c.press[C_BACK] = s.press[0]; c.press[C_LSTICK] = s.press[1]; c.press[C_RSTICK] = s.press[2]; c.press[C_START] = s.press[3];
            c.press[C_DUP] = s.press[4]; c.press[C_DRIGHT] = s.press[5]; c.press[C_DDOWN] = s.press[6]; c.press[C_DLEFT] = s.press[7];
            c.press[C_LTRIGGER] = s.press[8]; c.press[C_RTRIGGER] = s.press[9]; c.press[C_LSHOULDER] = s.press[10]; c.press[C_RSHOULDER] = s.press[11];
            c.lx = s.sticks[2]; c.ly = s.sticks[3]; c.rx = s.sticks[0]; c.ry = s.sticks[1];
            map_pad(map, c, v.buttons, v.press, v.sticks);
            return v;
        }
        if (xinput)
            for (DWORD slot = 0; slot < 4; slot++) {
                XState x{};
                if (xinput(slot, &x) != 0) continue;
                v.source = 2;
                v.name = L"Xbox-style controller (XInput)";
                WORD b = x.pad.buttons;
                static const struct { WORD x; int c; } m[] = {
                    {0x0001, C_DUP}, {0x0002, C_DDOWN}, {0x0004, C_DLEFT}, {0x0008, C_DRIGHT}, {0x0010, C_START}, {0x0020, C_BACK},
                    {0x0040, C_LSTICK}, {0x0080, C_RSTICK}, {0x0100, C_LSHOULDER}, {0x0200, C_RSHOULDER},
                    {0x1000, C_SOUTH}, {0x2000, C_EAST}, {0x4000, C_WEST}, {0x8000, C_NORTH}};
                for (auto& e : m) if (b & e.x) c.press[e.c] = 0xFF;
                c.press[C_LTRIGGER] = x.pad.lt > 30 ? x.pad.lt : 0;
                c.press[C_RTRIGGER] = x.pad.rt > 30 ? x.pad.rt : 0;
                auto axis = [](SHORT a, bool inv) { int q = inv ? -(int)a - 1 : (int)a; return (uint8_t)((q + 32768) >> 8); };
                c.lx = axis(x.pad.lx, false); c.ly = axis(x.pad.ly, true); c.rx = axis(x.pad.rx, false); c.ry = axis(x.pad.ry, true);
                map_pad(map, c, v.buttons, v.press, v.sticks);
                return v;
            }
        // Another game controller (the game's PlayStation-style DirectInput layout).
        if (joy < 0 && GetTickCount() - joy_scan > 1000) {
            joy_scan = GetTickCount();
            for (UINT id = 0; id < 16; id++) {
                JOYCAPSW caps{};
                if (joyGetDevCapsW(id, &caps, sizeof caps) != JOYERR_NOERROR) continue;
                std::wstring n = caps.szPname;
                if (n.find(L"XBOX") != std::wstring::npos || n.find(L"Xbox") != std::wstring::npos || n.find(L"XInput") != std::wstring::npos) continue;
                JOYINFOEX ji{};
                ji.dwSize = sizeof ji;
                ji.dwFlags = JOY_RETURNALL;
                if (joyGetPosEx(id, &ji) != JOYERR_NOERROR) continue;
                joy = (int)id;
                joy_name = n;
                break;
            }
        }
        if (joy >= 0) {
            JOYINFOEX ji{};
            ji.dwSize = sizeof ji;
            ji.dwFlags = JOY_RETURNALL;
            if (joyGetPosEx((UINT)joy, &ji) != JOYERR_NOERROR) { joy = -1; return v; }
            v.source = 3;
            v.name = joy_name + L" (PlayStation-style layout)";
            static const int button[16] = {8, 10, 11, 9, -1, -1, -1, -1, 6, 7, 4, 5, 3, 2, 1, 0};   // (the runtime's default)
            for (int b = 0; b < 16; b++) if (button[b] >= 0 && ((ji.dwButtons >> button[b]) & 1)) v.buttons |= 1u << b;
            DWORD p = ji.dwPOV;
            if (p <= 36000) {
                if (p >= 31500 || p <= 4500) v.buttons |= 1u << 4;
                if (p >= 4500 && p <= 13500) v.buttons |= 1u << 5;
                if (p >= 13500 && p <= 22500) v.buttons |= 1u << 6;
                if (p >= 22500 && p <= 31500) v.buttons |= 1u << 7;
            }
            JOYCAPSW caps{};
            joyGetDevCapsW((UINT)joy, &caps, sizeof caps);
            const DWORD pos[4] = {ji.dwZpos, ji.dwRpos, ji.dwXpos, ji.dwYpos};
            const UINT lo[4] = {caps.wZmin, caps.wRmin, caps.wXmin, caps.wYmin}, hi[4] = {caps.wZmax, caps.wRmax, caps.wXmax, caps.wYmax};
            for (int a = 0; a < 4; a++) if (hi[a] > lo[a]) v.sticks[a] = (uint8_t)(((uint64_t)(pos[a] - lo[a]) * 255) / (hi[a] - lo[a]));
        }
        return v;
    }
};

// ---------------------------------------------------------------------------
// The window

enum Page { P_PLAY, P_PICTURE, P_NETWORK, P_CONTROLS, P_COUNT };
const wchar_t* const PAGE_NAMES[P_COUNT] = {L"PLAY", L"PICTURE AND PERFORMANCE", L"NETWORK SETTINGS", L"CONTROLS"};

// Colours: near-black olive background, khaki accent, as the game's menus.
const COLORREF C_BG2 = RGB(20, 23, 18), C_PANEL = RGB(17, 20, 16), C_LINE = RGB(58, 62, 48);
const COLORREF C_TEXT = RGB(226, 224, 210), C_DIM = RGB(132, 134, 118), C_ACCENT = RGB(206, 186, 112), C_ACCENT_DK = RGB(118, 104, 58);
const COLORREF C_BAD = RGB(214, 96, 78), C_GOOD = RGB(140, 190, 110), C_DISABLED = RGB(72, 74, 64);

struct Region { RECT r; std::function<void()> act; };

struct App {
    HWND hwnd = nullptr, dns_edit = nullptr;
    RECT dns_rect{};
    HINSTANCE inst = nullptr;
    int dpi = 96;
    HFONT f_title = nullptr, f_sub = nullptr, f_menu = nullptr, f_head = nullptr, f_body = nullptr, f_small = nullptr, f_big = nullptr, f_sym = nullptr;
    HBRUSH edit_brush = nullptr;
    Settings cur, saved;
    Page page = P_PLAY;
    std::vector<Region> regions;
    POINT mouse{-1, -1};
    bool vulkan = true;
    std::vector<std::wstring> monitors;
    // Disc tasks.
    enum Task { T_NONE, T_VERIFY, T_BUILD_VERIFY, T_BUILD } task = T_NONE;
    double progress = -1;    // 0..1 while a task runs
    std::wstring status;     // the last result, shown on the Play page
    bool status_bad = false;
    std::vector<std::string> bad_files;
    std::string result_line;
    // The game.
    bool running = false;
    FILETIME launched{};
    PadTester pad;

    int S(double v) const { return (int)std::lround(v * dpi / 96.0); }
    std::wstring built_from;   // the image the game's files were built from ([game] built_from)
    bool game_there = false;
    bool built() const { return game_there && !cur.iso.empty() && built_from == cur.iso; }

    void make_fonts() {
        for (HFONT* f : {&f_title, &f_sub, &f_menu, &f_head, &f_body, &f_small, &f_big, &f_sym}) if (*f) DeleteObject(*f), *f = nullptr;
        auto mk = [&](int px, int weight, const wchar_t* face) {
            return CreateFontW(-S(px), 0, 0, 0, weight, 0, 0, 0, DEFAULT_CHARSET, OUT_TT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                               DEFAULT_PITCH | FF_DONTCARE, face);
        };
        f_title = mk(30, FW_SEMIBOLD, L"Bahnschrift SemiBold SemiCondensed");
        f_sub = mk(13, FW_NORMAL, L"Bahnschrift");
        f_menu = mk(19, FW_NORMAL, L"Bahnschrift SemiCondensed");
        f_head = mk(22, FW_SEMIBOLD, L"Bahnschrift SemiBold SemiCondensed");
        f_body = mk(15, FW_NORMAL, L"Segoe UI");
        f_small = mk(13, FW_NORMAL, L"Segoe UI");
        f_big = mk(26, FW_SEMIBOLD, L"Bahnschrift SemiBold SemiCondensed");
        f_sym = mk(15, FW_BOLD, L"Segoe UI Symbol");
        if (dns_edit) SendMessageW(dns_edit, WM_SETFONT, (WPARAM)f_body, TRUE);
    }

    // ---- drawing helpers ----
    HDC dc = nullptr;
    bool hover(const RECT& r) const { return PtInRect(&r, mouse) != 0; }
    void fill(RECT r, COLORREF c) { HBRUSH b = CreateSolidBrush(c); FillRect(dc, &r, b); DeleteObject(b); }
    void frame(RECT r, COLORREF c) {
        HBRUSH b = CreateSolidBrush(c);
        FrameRect(dc, &r, b);
        DeleteObject(b);
    }
    int text(int x, int y, const std::wstring& s, HFONT f, COLORREF c, UINT fmt = DT_LEFT | DT_TOP | DT_SINGLELINE | DT_NOPREFIX, int w = 4000, int h = 400) {
        SelectObject(dc, f);
        SetTextColor(dc, c);
        RECT r{x, y, x + w, y + h};
        DrawTextW(dc, s.c_str(), (int)s.size(), &r, fmt);
        return y + h;
    }
    // Wrapped paragraph; returns the y below it.
    int para(int x, int y, int w, const std::wstring& s, HFONT f = nullptr, COLORREF c = C_DIM) {
        SelectObject(dc, f ? f : f_body);
        SetTextColor(dc, c);
        RECT r{x, y, x + w, y + 10000};
        DrawTextW(dc, s.c_str(), (int)s.size(), &r, DT_WORDBREAK | DT_NOPREFIX | DT_CALCRECT);
        int h = r.bottom - r.top;
        r = RECT{x, y, x + w, y + h};
        DrawTextW(dc, s.c_str(), (int)s.size(), &r, DT_WORDBREAK | DT_NOPREFIX);
        return y + h;
    }
    void region(RECT r, std::function<void()> act) { regions.push_back({r, std::move(act)}); }
    // A button; returns its rectangle.
    RECT button(int x, int y, int w, int h, const std::wstring& label, bool enabled, std::function<void()> act, bool primary = false, HFONT f = nullptr) {
        RECT r{x, y, x + w, y + h};
        bool hv = enabled && hover(r);
        COLORREF bg = !enabled ? C_BG2 : primary ? (hv ? RGB(226, 206, 128) : C_ACCENT) : (hv ? RGB(44, 48, 38) : C_BG2);
        COLORREF fg = !enabled ? C_DISABLED : primary ? RGB(16, 16, 12) : (hv ? C_ACCENT : C_TEXT);
        fill(r, bg);
        frame(r, !enabled ? C_LINE : primary ? C_ACCENT : (hv ? C_ACCENT : C_LINE));
        text(r.left, r.top, label, f ? f : f_menu, fg, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX, w, h);
        if (enabled) region(r, std::move(act));
        return r;
    }
    // An option row: LABEL ........ < value >  (click the arrows / the value to change it).
    int option(int x, int y, int w, const std::wstring& label, const std::vector<std::wstring>& values, int value, std::function<void(int)> set,
               bool enabled = true, const std::wstring& note = L"") {
        int h = S(40);
        RECT row{x, y, x + w, y + h};
        bool hv = enabled && hover(row);
        if (hv) fill(row, RGB(24, 28, 21));
        fill(RECT{x, y + h - 1, x + w, y + h}, C_LINE);
        text(x + S(10), y, label, f_menu, enabled ? (hv ? C_ACCENT : C_TEXT) : C_DISABLED, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX, w, h);
        int vw = S(330);
        int vx = x + w - vw;
        std::wstring v = value >= 0 && value < (int)values.size() ? values[value] : L"";
        if (!note.empty() && !enabled) v = note;
        text(vx + S(30), y, v, f_menu, enabled ? C_TEXT : C_DISABLED, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS,
             vw - S(60), h);
        if (enabled && values.size() > 1) {
            RECT l{vx, y, vx + S(30), y + h}, r{vx + vw - S(30), y, vx + vw, y + h};
            text(l.left, y, L"◂", f_sym, hover(l) ? C_ACCENT : C_ACCENT_DK, DT_CENTER | DT_VCENTER | DT_SINGLELINE, S(30), h);
            text(r.left, y, L"▸", f_sym, hover(r) ? C_ACCENT : C_ACCENT_DK, DT_CENTER | DT_VCENTER | DT_SINGLELINE, S(30), h);
            int n = (int)values.size();
            region(row, [=] { set((value + 1) % n); changed(); });
            region(RECT{vx + S(30), y, vx + vw, y + h}, [=] { set((value + 1) % n); changed(); });
            region(l, [=] { set((value + n - 1) % n); changed(); });
        }
        return y + h;
    }
    int toggle(int x, int y, int w, const std::wstring& label, bool v, std::function<void(bool)> set, bool enabled = true) {
        return option(x, y, w, label, {L"OFF", L"ON"}, v ? 1 : 0, [set](int i) { set(i != 0); }, enabled);
    }
    void changed() {
        InvalidateRect(hwnd, nullptr, FALSE);
    }

    void paint();
    void draw(HDC target, int W, int H);
    void snap(const std::wstring& dir);
    void page_play(int x, int y, int w, int bottom);
    void page_picture(int x, int y, int w);
    void page_network(int x, int y, int w);
    void page_controls(int x, int y, int w, int bottom);
    void draw_pad(RECT box, const PadView& v);

    // ---- actions ----
    void browse();
    void start_task(Task t);
    void tool_line(const std::string& line);
    void tool_done(DWORD code);
    void play();
    void game_exit(DWORD code);
    bool confirm_close();
};

App g;

void App::browse() {
    wchar_t file[MAX_PATH] = {};
    if (!cur.iso.empty()) wcsncpy(file, cur.iso.c_str(), MAX_PATH - 1);
    OPENFILENAMEW of{sizeof of};
    of.hwndOwner = hwnd;
    of.lpstrFilter = L"Disc images (*.iso)\0*.iso\0All files\0*.*\0";
    of.lpstrFile = file;
    of.nMaxFile = MAX_PATH;
    of.lpstrTitle = L"Metal Gear Solid 3: Subsistence - Disc 2 (Persistence), USA";
    of.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_HIDEREADONLY;
    if (GetOpenFileNameW(&of)) {
        cur.iso = file;
        status = built() ? L"Ready to play." : L"Disc image selected: press BUILD GAME to check it and build the game's files.";
        status_bad = false;
        changed();
    }
}

void App::start_task(Task t) {
    if (task != T_NONE || running) return;
    std::error_code ec;
    if (!fs::exists(runtime_exe(), ec)) {
        status = L"mgo1-run.exe is missing from the launcher's folder: download the launcher again.";
        status_bad = true;
        changed();
        return;
    }
    if (cur.iso.empty() || !fs::exists(cur.iso, ec)) {
        status = L"Choose your disc 2 image first (BROWSE).";
        status_bad = true;
        changed();
        return;
    }
    bad_files.clear();
    result_line.clear();
    progress = 0;
    task = t;
    bool ok = t == T_BUILD ? run_tool(hwnd, {L"--build-game", cur.iso, game_exe()}) : run_tool(hwnd, {L"--verify-disc", cur.iso});
    if (!ok) {
        task = T_NONE;
        progress = -1;
        status = L"Couldn't start mgo1-run.exe.";
        status_bad = true;
    } else {
        status = t == T_BUILD ? L"Building the game's files..." : L"Checking the disc image...";
        status_bad = false;
    }
    changed();
}

void App::tool_line(const std::string& line) {
    unsigned long long a, b;
    if (std::sscanf(line.c_str(), "progress %llu %llu", &a, &b) == 2 && b) { progress = (double)a / (double)b; changed(); return; }
    if (line.rfind("file ", 0) == 0) {
        size_t sp = line.rfind(' ');
        if (sp != std::string::npos && line.substr(sp + 1) != "ok") bad_files.push_back(line.substr(5, sp - 5) + " (" + line.substr(sp + 1) + ")");
        return;
    }
    if (line.rfind("result ", 0) == 0) result_line = line;
}

void App::tool_done(DWORD code) {
    Task t = task;
    task = T_NONE;
    progress = -1;
    bool ok = code == 0 && result_line.rfind("result ok", 0) == 0;
    std::wstring msg = result_line.size() > 12 ? widen(result_line.substr(result_line.find(' ', 7) + 1)) : L"";
    if (t == T_VERIFY || t == T_BUILD_VERIFY) {
        if (ok) {
            status = L"Disc image verified: every file matches the original disc.";
            status_bad = false;
            if (t == T_BUILD_VERIFY) { start_task(T_BUILD); return; }
        } else if (!bad_files.empty() && result_line.find("don't match") != std::string::npos) {
            std::wstring list;
            for (size_t i = 0; i < bad_files.size() && i < 12; i++) list += L"  " + widen(bad_files[i]) + L"\n";
            status = L"The disc image doesn't match the original disc (" + std::to_wstring(bad_files.size()) + L" files).";
            status_bad = true;
            bool exe_bad = false;
            for (auto& f : bad_files) exe_bad |= f.find("MGS3_N.ELF") != std::string::npos || f.find("/MGS/NET/") != std::string::npos ||
                                                 f.find("/MODULES/") != std::string::npos;
            std::wstring text = L"These files differ from the original disc:\n\n" + list +
                                L"\nThe image may be damaged, modified or a different version. A clean 1:1 copy of your disc (Redump) is recommended.";
            if (t == T_BUILD_VERIFY && !exe_bad) {
                text += L"\n\nThe online mode's own files are fine. Build anyway?";
                if (MessageBoxW(hwnd, text.c_str(), L"MGO Launcher", MB_YESNO | MB_ICONWARNING) == IDYES) { start_task(T_BUILD); return; }
            } else {
                MessageBoxW(hwnd, text.c_str(), L"MGO Launcher", MB_OK | MB_ICONWARNING);
            }
        } else {
            status = msg.empty() ? L"The disc image couldn't be checked." : msg;
            status_bad = true;
        }
    } else if (t == T_BUILD) {
        if (ok) {
            ini_set(L"game", L"built_from", cur.iso);
            built_from = cur.iso;
            std::error_code ec2;
            game_there = fs::exists(game_exe(), ec2);
            saved.iso = cur.iso;
            ini_set(L"game", L"iso", cur.iso);
            status = L"Game built. Ready to play.";
            status_bad = false;
        } else {
            status = msg.empty() ? L"Building the game failed." : msg;
            status_bad = true;
        }
    }
    changed();
}

void App::play() {
    if (running || task != T_NONE) return;
    if (!built()) { status = L"Build the game first (BUILD GAME)."; status_bad = true; changed(); return; }
    std::error_code ec;
    if (!fs::exists(cur.iso, ec)) { status = L"The disc image isn't there any more: choose it again."; status_bad = true; changed(); return; }
    if (!(cur == saved)) { save_settings(cur); saved = cur; }
    fs::create_directories(g_root + L"memcard", ec);
    fs::create_directories(g_root + L"logs", ec);
    std::wstring log = g_root + L"logs\\mgo1-run.log";
    if (fs::exists(log, ec)) fs::rename(log, g_root + L"logs\\mgo1-run.previous.log", ec);
    std::vector<std::wstring> a = {game_exe(), L"--iso", cur.iso, L"--window", L"--public", L"--quiet", L"--no-net-log", L"--server", L"live",
                                   L"--memcard", g_root + L"memcard\\memcard0.ps2", L"--log", log, L"--crash-dir", g_root,
                                   L"--title", L"Metal Gear Online"};
    if (!cur.dns.empty()) { a.push_back(L"--dns"); a.push_back(cur.dns); }
    a.push_back(L"--allow-upnp");   // (the game's own AUTO ROUTER SETTING decides)
    a.push_back(L"--renderer");
    a.push_back(cur.renderer == 1 || !vulkan ? L"software" : L"vulkan");
    if (cur.renderer == 0 && vulkan && cur.scale > 1) { a.push_back(L"--scale"); a.push_back(std::to_wstring(cur.scale)); }
    if (cur.aspect == 1) a.push_back(L"--widescreen");
    if (cur.aspect == 2) a.push_back(L"--widescreen-hud");
    if (cur.aspect == 3) a.push_back(L"--widescreen-edges");
    if (cur.display == 1) a.push_back(L"--fullscreen");
    a.push_back(L"--monitor");
    a.push_back(std::to_wstring(monitors.size() > 1 ? std::min<int>(cur.monitor, (int)monitors.size() - 1) : 0));
    a.push_back(L"--overlay-mode");
    a.push_back(cur.overlay == 1 ? L"fps" : cur.overlay == 2 ? L"ping" : cur.overlay == 3 ? L"both" : L"off");
    a.push_back(L"--keyboard");
    a.push_back(cur.keyboard ? L"on" : L"off");
    if (!cur.vibration) a.push_back(L"--no-rumble");
    std::wstring cmd = quote(runtime_exe());
    for (auto& s : a) cmd += L" " + quote(s);
    STARTUPINFOW si{sizeof si};
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, g_root.c_str(), &si, &pi)) {
        status = L"Couldn't start mgo1-run.exe.";
        status_bad = true;
        changed();
        return;
    }
    CloseHandle(pi.hThread);
    GetSystemTimeAsFileTime(&launched);
    running = true;
    status = L"The game is running.";
    status_bad = false;
    std::thread([h = hwnd, proc = pi.hProcess] {
        WaitForSingleObject(proc, INFINITE);
        DWORD code = 0;
        GetExitCodeProcess(proc, &code);
        CloseHandle(proc);
        PostMessageW(h, WM_GAME_EXIT, code, 0);
    }).detach();
    ShowWindow(hwnd, SW_MINIMIZE);
    changed();
}

void App::game_exit(DWORD code) {
    running = false;
    ShowWindow(hwnd, SW_RESTORE);
    SetForegroundWindow(hwnd);
    if (code == 0) {
        status = L"Ready to play.";
        status_bad = false;
        changed();
        return;
    }
    // The newest crash report written since the launch.
    std::wstring report;
    std::error_code ec;
    fs::file_time_type best{};
    for (auto& e : fs::directory_iterator(g_root, ec)) {
        std::wstring n = e.path().filename().wstring();
        if (n.rfind(L"crash_", 0) != 0 || e.path().extension() != L".txt") continue;
        auto t = e.last_write_time(ec);
        if (report.empty() || t > best) { best = t; report = n; }
    }
    status = L"The game closed because of an error (code " + std::to_wstring(code) + L").";
    status_bad = true;
    std::wstring text = L"The game closed because of an error.\n\n";
    if (!report.empty()) text += L"A crash report was saved in the launcher's folder:\n  " + report + L"\n\n";
    else {   // (an error before the game started: the end of the log says what)
        std::string tail;
        if (FILE* f = _wfopen((g_root + L"logs\\mgo1-run.log").c_str(), L"rb")) {
            std::fseek(f, 0, SEEK_END);
            long size = std::ftell(f), from = size > 600 ? size - 600 : 0;
            std::fseek(f, from, SEEK_SET);
            tail.resize(size - from);
            tail.resize(std::fread(tail.data(), 1, tail.size(), f));
            std::fclose(f);
            size_t cut = tail.find('\n');
            if (from > 0 && cut != std::string::npos) tail.erase(0, cut + 1);
        }
        if (!tail.empty()) text += L"The last lines of the game's log:\n\n" + widen(tail) + L"\n\n";
    }
    text += L"When reporting the problem, please send the crash report and logs\\mgo1-run.log.\n\nOpen the launcher's folder now?";
    if (MessageBoxW(hwnd, text.c_str(), L"MGO Launcher", MB_YESNO | MB_ICONERROR) == IDYES)
        ShellExecuteW(hwnd, L"open", g_root.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    changed();
}

bool App::confirm_close() {
    if (task != T_NONE) {
        if (MessageBoxW(hwnd, L"The disc image is still being processed. Close anyway?", L"MGO Launcher", MB_YESNO | MB_ICONQUESTION) != IDYES) return false;
    }
    if (cur == saved) return true;
    int r = MessageBoxW(hwnd, L"Save your changes before closing?", L"MGO Launcher", MB_YESNOCANCEL | MB_ICONQUESTION);
    if (r == IDCANCEL) return false;
    if (r == IDYES) save_settings(cur);
    return true;
}

// ---------------------------------------------------------------------------
// Pages

void App::page_play(int x, int y, int w, int bottom) {
    y = text(x, y, L"GAME DISC", f_head, C_ACCENT, DT_LEFT | DT_TOP | DT_SINGLELINE, w, S(30));
    y = para(x, y + S(4), w,
             L"Metal Gear Solid 3: Subsistence, Disc 2 (\"Persistence\", the online disc), USA version: SLUS-21243, as an .iso disc image "
             L"of your own disc. Other regions and discs aren't supported.") + S(14);
    // The image: path and BROWSE.
    int bw = S(120), h = S(36);
    RECT pr{x, y, x + w - bw - S(10), y + h};
    fill(pr, C_BG2);
    frame(pr, C_LINE);
    text(pr.left + S(10), pr.top, cur.iso.empty() ? L"No disc image chosen" : cur.iso, f_body, cur.iso.empty() ? C_DIM : C_TEXT,
         DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_PATH_ELLIPSIS | DT_NOPREFIX, pr.right - pr.left - S(20), h);
    region(pr, [this] { browse(); });
    button(x + w - bw, y, bw, h, L"BROWSE", task == T_NONE && !running, [this] { browse(); });
    y += h + S(18);
    int b2 = (w - S(10)) / 2;
    button(x, y, b2, h, L"VERIFY FILES", task == T_NONE && !running && !cur.iso.empty(), [this] { start_task(T_VERIFY); });
    button(x + b2 + S(10), y, b2, h, built() ? L"REBUILD GAME" : L"BUILD GAME", task == T_NONE && !running && !cur.iso.empty(),
           [this] { start_task(T_BUILD_VERIFY); });
    y += h + S(16);
    // Progress / status.
    if (progress >= 0) {
        RECT bar{x, y, x + w, y + S(8)};
        fill(bar, C_BG2);
        fill(RECT{x, y, x + (int)(w * std::clamp(progress, 0.0, 1.0)), y + S(8)}, C_ACCENT);
        y += S(16);
    }
    std::wstring st = status;
    COLORREF sc = status_bad ? C_BAD : C_GOOD;
    if (st.empty()) {
        if (cur.iso.empty()) { st = L"Choose your disc image to begin."; sc = C_DIM; }
        else if (built()) { st = L"Ready to play."; sc = C_GOOD; }
        else { st = L"Not built yet: press BUILD GAME. It checks the disc image and builds the game's files from it (a few seconds)."; sc = C_DIM; }
    }
    y = para(x, y, w, st, f_body, sc);
    if (cur.dns.empty() && built() && !running)
        para(x, y + S(8), w, L"No DNS server set: the game won't find the online servers (\"UDP port check failed\", 518:1024). Enter it in NETWORK SETTINGS.",
             f_body, C_BAD);
    // PLAY.
    int ph = S(64);
    button(x, bottom - ph, w, ph, running ? L"RUNNING..." : L"PLAY", built() && task == T_NONE && !running, [this] { play(); }, true, f_big);
}

void App::page_picture(int x, int y, int w) {
    y = option(x, y, w, L"RENDERER", {L"VULKAN (GPU)", L"SOFTWARE (CPU)"}, cur.renderer, [this](int v) { cur.renderer = v; }, vulkan,
               L"SOFTWARE (no Vulkan driver)");
    bool gpu = cur.renderer == 0 && vulkan;
    y = option(x, y, w, L"RESOLUTION", {L"1x NATIVE (640x448)", L"2x (1280x896)", L"3x (1920x1344)", L"4x (2560x1792)"}, cur.scale - 1,
               [this](int v) { cur.scale = v + 1; }, gpu, L"1x (VULKAN ONLY)");
    y = option(x, y, w, L"ASPECT RATIO", {L"4:3 (ORIGINAL)", L"16:9 WIDESCREEN", L"16:9, HUD KEPT 4:3", L"16:9, HUD AT EDGES"}, cur.aspect, [this](int v) { cur.aspect = v; });
    y = option(x, y, w, L"DISPLAY MODE", {L"WINDOWED", L"BORDERLESS FULLSCREEN"}, cur.display, [this](int v) { cur.display = v; });
    if (monitors.size() > 1)
        y = option(x, y, w, L"MONITOR", monitors, std::min<int>(cur.monitor, (int)monitors.size() - 1), [this](int v) { cur.monitor = v; });
    y = option(x, y, w, L"PERFORMANCE OVERLAY", {L"OFF", L"FPS", L"PING", L"FPS + PING"}, cur.overlay, [this](int v) { cur.overlay = v; });
    y += S(14);
    std::wstring notes;
    if (!vulkan) notes += L"Vulkan isn't available on this PC (update the graphics driver to use it): the software renderer is used. ";
    notes += L"Resolution: higher settings need a faster graphics card (each step multiplies the GPU work: 2x about 4 times, 4x about 16 times). "
             L"\"16:9, HUD kept 4:3\" widens the 3D view and keeps the HUD and menus in their original shape in the middle; \"HUD at edges\" also moves the HUD to the sides of the picture. "
             L"In the game, Alt+Enter switches between windowed and fullscreen.";
    para(x, y, w, notes);
}

void App::page_network(int x, int y, int w) {
    y = text(x, y, L"DNS SERVER", f_head, C_ACCENT, DT_LEFT | DT_TOP | DT_SINGLELINE, w, S(30));
    int h = S(36);
    RECT er{x, y + S(6), x + w, y + S(6) + h};
    fill(er, C_BG2);
    frame(er, GetFocus() == dns_edit ? C_ACCENT : C_LINE);
    // (moved only when the layout changes: moving it on every redraw made its text flicker)
    const RECT want{er.left + S(10), er.top + (h - S(22)) / 2, er.right - S(10), er.top + (h - S(22)) / 2 + S(22)};
    if (!EqualRect(&want, &dns_rect)) {
        dns_rect = want;
        MoveWindow(dns_edit, want.left, want.top, want.right - want.left, want.bottom - want.top, TRUE);
    }
    y = er.bottom + S(10);
    y = para(x, y, w,
             L"The revival service's DNS server, as in its setup guide for PS2 and PCSX2 (the same address you'd put in the "
             L"console's network settings). It answers the game's old server names, so the game finds the servers. Change it here if "
             L"the service ever moves. It's saved with the launcher's settings and used each time the game starts: on the PC the game "
             L"looks names up through this setting, so the memory card's network settings don't need changing.") + S(20);
    y = text(x, y, L"HOSTING A MATCH", f_head, C_ACCENT, DT_LEFT | DT_TOP | DT_SINGLELINE, w, S(30));
    para(x, y, w,
         L"Other players connect to you on UDP port 5730. With AUTO ROUTER SETTING on in the game's network settings, the game "
         L"asks your router to open a port (UPnP, if the router allows it); with it off, forward the port to this PC yourself. "
         L"Joining other players' matches doesn't need either.");
}

void App::draw_pad(RECT box, const PadView& v) {
    fill(box, C_BG2);
    frame(box, C_LINE);
    int x0 = box.left, y0 = box.top, bw = box.right - box.left;
    text(x0 + S(12), y0 + S(8), v.source ? v.name : L"No controller found: connect one (it's picked up in a second or two).", f_small,
         v.source ? C_TEXT : C_DIM, DT_LEFT | DT_TOP | DT_SINGLELINE | DT_END_ELLIPSIS, bw - S(24), S(20));
    // PS2 buttons (libpad2 bit order): select L3 R3 start up right down left L2 R2 L1 R1 triangle circle cross square.
    auto pressed = [&](int b) { return (v.buttons >> b) & 1; };
    auto amount = [&](int b) { return !pressed(b) ? 0.0 : v.press[b] ? v.press[b] / 255.0 : 1.0; };
    // A button, centred on (kx, ky), hw x hh half size; filled from the bottom with its pressure.
    auto key = [&](int kx, int ky, int hw, int hh, const wchar_t* label, int b, HFONT f) {
        RECT k{kx - hw, ky - hh, kx + hw, ky + hh};
        double a = amount(b);
        fill(k, RGB(30, 33, 27));
        if (a > 0) {
            int fh = (int)std::lround((k.bottom - k.top) * a);
            fill(RECT{k.left, k.bottom - fh, k.right, k.bottom}, a >= 0.99 ? C_ACCENT : C_ACCENT_DK);
        }
        frame(k, pressed(b) ? C_ACCENT : C_LINE);
        text(k.left, k.top, label, f, pressed(b) ? RGB(16, 16, 12) : C_DIM, DT_CENTER | DT_VCENTER | DT_SINGLELINE, 2 * hw, 2 * hh);
        if (v.source == 1 && pressed(b) && v.press[b])
            text(k.left - S(10), k.bottom + S(1), std::to_wstring(v.press[b]), f_small, C_DIM, DT_CENTER | DT_TOP | DT_SINGLELINE, 2 * hw + S(20), S(16));
    };
    // Three columns: directions, SELECT / START and the sticks, face buttons; each side's
    // shoulder buttons sit centred above its cross, clear of it.
    const int cy = y0 + S(142), lx = x0 + S(112), rx = box.right - S(112), mx = (box.left + box.right) / 2;
    const int r = S(15), d = S(33), sy = y0 + S(54), shw = S(29), shh = S(13), sdx = S(33);
    key(lx - sdx, sy, shw, shh, L"L2", 8, f_small); key(lx + sdx, sy, shw, shh, L"L1", 10, f_small);
    key(rx - sdx, sy, shw, shh, L"R1", 11, f_small); key(rx + sdx, sy, shw, shh, L"R2", 9, f_small);
    key(lx, cy - d, r, r, L"▲", 4, f_sym); key(lx, cy + d, r, r, L"▼", 6, f_sym);
    key(lx - d, cy, r, r, L"◀", 7, f_sym); key(lx + d, cy, r, r, L"▶", 5, f_sym);
    key(rx, cy - d, r, r, L"△", 12, f_sym); key(rx, cy + d, r, r, L"✕", 14, f_sym);
    key(rx - d, cy, r, r, L"□", 15, f_sym); key(rx + d, cy, r, r, L"○", 13, f_sym);
    key(mx - S(48), sy, S(32), shh, L"SELECT", 0, f_small);
    key(mx + S(48), sy, S(32), shh, L"START", 3, f_small);
    auto stick = [&](int scx, int scy, uint8_t sx, uint8_t sy, int b) {
        int R = S(30);
        HBRUSH br = CreateSolidBrush(RGB(30, 33, 27));
        HPEN pen = CreatePen(PS_SOLID, 1, pressed(b) ? C_ACCENT : C_LINE);
        SelectObject(dc, br); SelectObject(dc, pen);
        Ellipse(dc, scx - R, scy - R, scx + R, scy + R);
        DeleteObject(br); DeleteObject(pen);
        int dx = (int)std::lround((sx - 128) / 128.0 * (R - S(6))), dy = (int)std::lround((sy - 128) / 128.0 * (R - S(6)));
        HBRUSH dot = CreateSolidBrush(C_ACCENT);
        SelectObject(dc, dot);
        SelectObject(dc, GetStockObject(NULL_PEN));
        Ellipse(dc, scx + dx - S(6), scy + dy - S(6), scx + dx + S(6), scy + dy + S(6));
        DeleteObject(dot);
        text(scx - R, scy + R + S(2), b == 1 ? L"L3" : L"R3", f_small, pressed(b) ? C_ACCENT : C_DIM, DT_CENTER | DT_TOP | DT_SINGLELINE, 2 * R, S(16));
    };
    stick(mx - S(48), cy - S(8), v.sticks[2], v.sticks[3], 1);
    stick(mx + S(48), cy - S(8), v.sticks[0], v.sticks[1], 2);
}

void App::page_controls(int x, int y, int w, int bottom) {
    PadView v = pad.read();
    std::wstring scheme = v.source == 1 ? L"ORIGINAL (PRESSURE-SENSITIVE)" : L"MASTER COLLECTION LAYOUT";
    text(x + S(10), y, L"CONTROL SCHEME", f_menu, C_TEXT, DT_LEFT | DT_VCENTER | DT_SINGLELINE, w, S(40));
    text(x, y, scheme, f_menu, C_ACCENT, DT_RIGHT | DT_VCENTER | DT_SINGLELINE, w - S(10), S(40));
    fill(RECT{x, y + S(39), x + w, y + S(40)}, C_LINE);
    y += S(48);
    RECT box{x, y, x + w, y + S(214)};
    draw_pad(box, v);
    y = box.bottom + S(10);
    y = para(x, y, w,
             v.source == 1
                 ? L"DualShock 3 with pressure-sensitive buttons: the game's original controls (a light press on square raises the "
                   L"weapon, a full press fires)."
                 : L"Without a pressure-sensitive controller the game uses the MGS3 Master Collection layout: the same buttons, and L3 "
                   L"toggles weapon ready (as a light square press: aim without firing), square fires. For the original pressure "
                   L"controls use a DualShock 3: install the DsHidMini driver, open its DsHidMini Control App, select the controller, set "
                   L"HID Device Mode to SXS, apply, then reconnect the controller (USB or Bluetooth).",
             f_small) + S(10);
    y = toggle(x, y, w, L"KEYBOARD FOR CHAT", cur.keyboard, [this](bool v) { cur.keyboard = v; });
    y = toggle(x, y, w, L"CONTROLLER VIBRATION", cur.vibration, [this](bool v) { cur.vibration = v; });
    para(x, y + S(8), w,
         L"The keyboard types in the game's chat, like a USB keyboard on the PS2, including the F1-F12 quick messages; it doesn't "
         L"control the game. Vibration works with Xbox-style controllers (DualShock 3 vibration isn't supported yet).",
         f_small);
    (void)bottom;
}

void App::paint() {
    PAINTSTRUCT ps;
    HDC wdc = BeginPaint(hwnd, &ps);
    RECT cr;
    GetClientRect(hwnd, &cr);
    int W = cr.right, H = cr.bottom;
    HDC mdc = CreateCompatibleDC(wdc);
    HBITMAP bmp = CreateCompatibleBitmap(wdc, W, H);
    HGDIOBJ old = SelectObject(mdc, bmp);
    draw(mdc, W, H);
    BitBlt(wdc, 0, 0, W, H, mdc, 0, 0, SRCCOPY);
    SelectObject(mdc, old);
    DeleteObject(bmp);
    DeleteDC(mdc);
    EndPaint(hwnd, &ps);
}

// Development: every page drawn into DIR\page_N.bmp (--snap DIR), to look at the layout.
void App::snap(const std::wstring& dir) {
    RECT cr;
    GetClientRect(hwnd, &cr);
    int W = cr.right, H = cr.bottom;
    for (int p = 0; p < P_COUNT; p++) {
        page = (Page)p;
        BITMAPINFO bi{};
        bi.bmiHeader.biSize = sizeof bi.bmiHeader;
        bi.bmiHeader.biWidth = W;
        bi.bmiHeader.biHeight = -H;
        bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32;
        void* bits = nullptr;
        HDC mdc = CreateCompatibleDC(nullptr);
        HBITMAP bmp = CreateDIBSection(mdc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
        HGDIOBJ old = SelectObject(mdc, bmp);
        draw(mdc, W, H);
        GdiFlush();
        std::wstring path = dir + L"\\page_" + std::to_wstring(p) + L".bmp";
        if (FILE* f = _wfopen(path.c_str(), L"wb")) {
            BITMAPFILEHEADER fh{};
            fh.bfType = 0x4D42;
            fh.bfOffBits = sizeof fh + sizeof bi.bmiHeader;
            fh.bfSize = fh.bfOffBits + W * H * 4;
            std::fwrite(&fh, sizeof fh, 1, f);
            std::fwrite(&bi.bmiHeader, sizeof bi.bmiHeader, 1, f);
            std::fwrite(bits, 4, (size_t)W * H, f);
            std::fclose(f);
        }
        SelectObject(mdc, old);
        DeleteObject(bmp);
        DeleteDC(mdc);
    }
    page = P_PLAY;
}

void App::draw(HDC target, int W, int H) {
    dc = target;
    SetBkMode(dc, TRANSPARENT);
    regions.clear();
    // Background: dark, a faint gradient, the left column a shade lighter.
    for (int i = 0; i < 32; i++) {
        int t = i * 255 / 31;
        fill(RECT{0, H * i / 32, W, H * (i + 1) / 32}, RGB(10 + t * 8 / 255, 12 + t * 9 / 255, 10 + t * 6 / 255));
    }
    int lw = S(300);
    fill(RECT{0, 0, lw, H}, C_PANEL);
    fill(RECT{lw, 0, lw + 1, H}, C_LINE);
    // Title.
    text(S(28), S(30), L"METAL GEAR ONLINE", f_title, C_TEXT, DT_LEFT | DT_TOP | DT_SINGLELINE, lw, S(40));
    text(S(30), S(68), L"PC LAUNCHER  •  PUBLIC TEST", f_sub, C_ACCENT, DT_LEFT | DT_TOP | DT_SINGLELINE, lw, S(20));
    fill(RECT{S(30), S(96), lw - S(30), S(97)}, C_LINE);
    // Sections.
    int my = S(140);
    for (int p = 0; p < P_COUNT; p++) {
        RECT r{0, my, lw, my + S(52)};
        bool sel = p == page, hv = hover(r);
        if (sel) {
            fill(RECT{S(18), my + S(8), lw - S(18), my + S(44)}, RGB(36, 38, 28));
            fill(RECT{S(18), my + S(8), S(22), my + S(44)}, C_ACCENT);
        }
        text(S(36), my, PAGE_NAMES[p], f_menu, sel ? C_ACCENT : hv ? C_TEXT : C_DIM, DT_LEFT | DT_VCENTER | DT_SINGLELINE, lw - S(40), S(52));
        region(r, [this, p] { page = (Page)p; changed(); });
        my += S(52);
    }
    text(S(30), H - S(34), widen(std::string("v") + MGO_VERSION), f_small, C_DIM, DT_LEFT | DT_TOP | DT_SINGLELINE, lw, S(20));
    // The section's page.
    int px = lw + S(40), pw = W - px - S(40), py = S(30);
    text(px, py, PAGE_NAMES[page], f_head, C_TEXT, DT_LEFT | DT_TOP | DT_SINGLELINE, pw, S(30));
    fill(RECT{px, py + S(36), px + pw, py + S(37)}, C_LINE);
    int top = py + S(54), bottom = H - S(80);
    if ((page == P_NETWORK) != (IsWindowVisible(dns_edit) != 0)) ShowWindow(dns_edit, page == P_NETWORK ? SW_SHOW : SW_HIDE);
    switch (page) {
        case P_PLAY: page_play(px, top, pw, bottom); break;
        case P_PICTURE: page_picture(px, top, pw); break;
        case P_NETWORK: page_network(px, top, pw); break;
        case P_CONTROLS: page_controls(px, top, pw, bottom); break;
        default: break;
    }
    // Bottom bar: SAVE.
    fill(RECT{lw + 1, H - S(60), W, H - S(59)}, C_LINE);
    bool dirty = !(cur == saved);
    text(px, H - S(60), dirty ? L"Unsaved changes" : L"Settings saved", f_small, dirty ? C_ACCENT : C_DIM, DT_LEFT | DT_VCENTER | DT_SINGLELINE, pw,
         S(60));
    button(W - S(40) - S(140), H - S(48), S(140), S(36), L"SAVE", dirty, [this] { save_settings(cur); saved = cur; changed(); });
    dc = nullptr;
}

LRESULT CALLBACK wndproc(HWND h, UINT m, WPARAM w, LPARAM l) {
    App& a = g;
    switch (m) {
        case WM_CREATE: {
            a.hwnd = h;
            a.dns_edit = CreateWindowExW(0, L"EDIT", a.cur.dns.c_str(), WS_CHILD | ES_AUTOHSCROLL, 0, 0, 10, 10, h, (HMENU)100, a.inst, nullptr);
            SendMessageW(a.dns_edit, EM_SETCUEBANNER, TRUE, (LPARAM)L"Address or name of the DNS server");
            SendMessageW(a.dns_edit, EM_SETLIMITTEXT, 253, 0);
            a.edit_brush = CreateSolidBrush(C_BG2);
            a.make_fonts();
            SetTimer(h, 1, 33, nullptr);
            return 0;
        }
        case WM_TIMER:
            if (a.page == P_CONTROLS && !IsIconic(h)) InvalidateRect(h, nullptr, FALSE);   // (the pad tester)
            return 0;
        case WM_COMMAND:
            // (The box also reports a change while it's being created with the saved text, before
            // dns_edit is set: reading it then emptied the setting.)
            if (LOWORD(w) == 100 && HIWORD(w) == EN_CHANGE && a.dns_edit) {
                wchar_t buf[300];
                GetWindowTextW(a.dns_edit, buf, 300);
                std::wstring s = buf;
                s.erase(0, s.find_first_not_of(L" \t"));
                s.erase(s.find_last_not_of(L" \t") + 1);
                a.cur.dns = s;
                InvalidateRect(h, nullptr, FALSE);
            }
            if (LOWORD(w) == 100 && (HIWORD(w) == EN_SETFOCUS || HIWORD(w) == EN_KILLFOCUS)) InvalidateRect(h, nullptr, FALSE);
            return 0;
        case WM_CTLCOLOREDIT:
            SetTextColor((HDC)w, C_TEXT);
            SetBkColor((HDC)w, C_BG2);
            return (LRESULT)a.edit_brush;
        case WM_MOUSEMOVE: {
            POINT p{GET_X_LPARAM(l), GET_Y_LPARAM(l)};
            if (p.x != a.mouse.x || p.y != a.mouse.y) { a.mouse = p; InvalidateRect(h, nullptr, FALSE); }
            TRACKMOUSEEVENT t{sizeof t, TME_LEAVE, h, 0};
            TrackMouseEvent(&t);
            return 0;
        }
        case WM_MOUSELEAVE: a.mouse = POINT{-1, -1}; InvalidateRect(h, nullptr, FALSE); return 0;
        case WM_LBUTTONDOWN: {
            POINT p{GET_X_LPARAM(l), GET_Y_LPARAM(l)};
            SetFocus(h);
            for (size_t i = a.regions.size(); i-- > 0;)   // (the topmost, last drawn, first)
                if (PtInRect(&a.regions[i].r, p)) { auto act = a.regions[i].act; act(); break; }
            InvalidateRect(h, nullptr, FALSE);
            return 0;
        }
        case WM_KEYDOWN:
            if (w == VK_UP || w == VK_DOWN) {
                a.page = (Page)((a.page + (w == VK_UP ? P_COUNT - 1 : 1)) % P_COUNT);
                InvalidateRect(h, nullptr, FALSE);
            }
            if (w == 'S' && (GetKeyState(VK_CONTROL) & 0x8000)) { save_settings(a.cur); a.saved = a.cur; InvalidateRect(h, nullptr, FALSE); }
            return 0;
        case WM_TOOL_LINE: {
            std::string* s = (std::string*)l;
            a.tool_line(*s);
            delete s;
            return 0;
        }
        case WM_TOOL_DONE: a.tool_done((DWORD)w); return 0;
        case WM_GAME_EXIT: a.game_exit((DWORD)w); return 0;
        case WM_DPICHANGED: {
            a.dpi = HIWORD(w);
            a.make_fonts();
            RECT* r = (RECT*)l;
            SetWindowPos(h, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top, SWP_NOZORDER | SWP_NOACTIVATE);
            return 0;
        }
        case WM_ERASEBKGND: return 1;
        case WM_PAINT: a.paint(); return 0;
        case WM_CLOSE:
            if (a.running) {
                MessageBoxW(h, L"Close the game first.", L"MGO Launcher", MB_OK | MB_ICONINFORMATION);
                return 0;
            }
            if (a.confirm_close()) DestroyWindow(h);
            return 0;
        case WM_DESTROY: PostQuitMessage(0); return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

}  // namespace

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR cmdline, int show) {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    // One launcher at a time.
    HANDLE once = CreateMutexW(nullptr, TRUE, L"Local\\MGOLauncher");
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        if (HWND other = FindWindowW(L"MGOLauncher", nullptr)) { ShowWindow(other, SW_RESTORE); SetForegroundWindow(other); }
        return 0;
    }
    wchar_t path[MAX_PATH];
    DWORD n = GetModuleFileNameW(nullptr, path, MAX_PATH);
    g_root.assign(path, n);
    g_root.erase(g_root.find_last_of(L"\\/") + 1);
    g.inst = inst;
    g.cur = g.saved = load_settings();
    g.built_from = ini_get(L"game", L"built_from");
    {
        std::error_code ec;
        g.game_there = fs::exists(game_exe(), ec);
    }
    g.vulkan = vulkan_present();
    g.monitors = list_monitors();
    g.pad.start();

    WNDCLASSW wc{};
    wc.lpfnWndProc = wndproc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursorW(nullptr, (LPCWSTR)IDC_ARROW);
    wc.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(1));
    wc.lpszClassName = L"MGOLauncher";
    RegisterClassW(&wc);
    UINT dpi = GetDpiForSystem();
    g.dpi = (int)dpi;
    RECT r{0, 0, g.S(1040), g.S(680)};
    AdjustWindowRectExForDpi(&r, WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX, FALSE, 0, dpi);
    HWND h = CreateWindowExW(0, L"MGOLauncher", L"MGO Launcher", WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX | WS_CLIPCHILDREN, CW_USEDEFAULT,
                             CW_USEDEFAULT, r.right - r.left, r.bottom - r.top, nullptr, nullptr, inst, nullptr);
    if (!h) return 1;
    g.dpi = (int)GetDpiForWindow(h);
    g.make_fonts();
    // Dark title bar (Windows 10 2004+ / 11).
    BOOL dark = TRUE;
    typedef HRESULT(WINAPI * DwmSet)(HWND, DWORD, LPCVOID, DWORD);
    if (HMODULE dwm = LoadLibraryW(L"dwmapi.dll"))
        if (auto set = (DwmSet)(void*)GetProcAddress(dwm, "DwmSetWindowAttribute")) set(h, 20 /* DWMWA_USE_IMMERSIVE_DARK_MODE */, &dark, sizeof dark);
    {   // (development: --snap DIR draws every page into DIR and exits)
        int argc = 0;
        LPWSTR* argv = CommandLineToArgvW(cmdline && *cmdline ? GetCommandLineW() : L"x", &argc);
        for (int i = 1; argv && i + 1 < argc; i++)
            if (std::wstring(argv[i]) == L"--snap") { g.snap(argv[i + 1]); return 0; }
    }
    ShowWindow(h, show);
    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    (void)once;
    return 0;
}
