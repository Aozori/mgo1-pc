// Live window (--window): shows the displayed GS frame, feeds keyboard / XInput
// controller input to pad 1 and paces emulation to real time (60 VBlanks/s).
#pragma once
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

struct KbReport;

// The picture's display aspect, width : height (4 : 3, or 16 : 9 with --widescreen): the
// window and the GPU present letterbox to it.
extern int g_display_aspect_w, g_display_aspect_h;

struct PadInput {
    uint32_t buttons = 0;                         // libpad2 bit order (see pad_button_bit): 1 = held
    uint8_t sticks[4] = {0x80, 0x80, 0x80, 0x80}; // RX RY LX LY, 0x80 = centre
    uint8_t press[16] = {};                       // pressure per button (same order; 0 = a held button counts as full)
};

class Window {
public:
    Window();
    ~Window();
    // Set before open().
    struct Options {
        // Public builds (the launcher, --public): no debug / development hotkeys (F5 savestate,
        // F9 overlay, F10 capture, F11 report, F12 screenshot, Tab fast-forward, F2 typing
        // mode), and the keyboard is only the game's USB keyboard (chat and its F1-F12
        // shortcuts), as on the PS2, or nothing when `keyboard` is off.
        bool public_mode = false;
        bool keyboard = true;      // the game's USB keyboard (public: always typing; else F2 toggles)
        bool fullscreen = false;   // borderless fullscreen (Alt+Enter toggles)
        int monitor = -1;          // which monitor (EnumDisplayMonitors order), -1: the primary
        bool rumble = true;        // controller vibration
        std::string title;         // window title (public mode keeps it; development adds the speed)
    };
    void set_options(const Options& o);
    bool open(const std::string& title, int client_w, int client_h);
    // Once per VBlank: pump messages, present the frame (at most ~60 times per
    // real second), then wait so emulation doesn't run ahead of real time.
    // Returns false once the window was closed.
    using FrameSource = std::function<void(std::vector<uint32_t>& px, uint32_t& w, uint32_t& h)>;
    bool vblank(const FrameSource& frame);   // the frame is read only when it will be shown
    PadInput input() const;
    // The game's vibration for controller port 1 (small motor on / off, large 0-255).
    void set_rumble(bool small, uint8_t large);
    // USB keyboard reports typed since the last call (typing mode: F2, or always in public mode),
    // appended to out. While typing, F1-F12 go to the game (its chat shortcuts) and the
    // development hotkeys move to Ctrl+F-key.
    void take_keyboard(std::vector<KbReport>& out);
    // Optional: show frames another way (the Vulkan renderer presents from the GPU);
    // when it returns false the frame is drawn from `frame` as before.
    // `overlay` (when not null): the stats overlay, ow x oh pixels, premultiplied 0xAARRGGBB,
    // top-down, to be blended over the client area at (ox, oy).
    // The frame queue on the GPU: snapshot(slot) takes the displayed frame at a VBlank;
    // show(slot) puts it on screen later (false: not possible, the frame goes through GDI).
    using GpuSnapshot = std::function<bool(void* hwnd, int slot)>;
    using GpuShow = std::function<bool(void* hwnd, int client_w, int client_h, int slot, const uint32_t* overlay, int ow, int oh, int ox, int oy)>;
    void set_gpu(GpuSnapshot snapshot, GpuShow show);
    // Between instruction batches: shows a queued frame whose time has come (cheap otherwise).
    void poll();
    // Stats overlay (F9 toggles; --overlay starts with it on): the game's frames per
    // second, emulation speed and the ping. The source is read about once a second.
    struct Stats { uint64_t game_frames = 0; int ping_ms = -1; };
    using StatsSource = std::function<Stats()>;
    void set_stats_source(StatsSource s);
    void set_overlay(bool on);
    void set_overlay_mode(int mode);   // which lines: 1 FPS, 2 ping, 3 both (0: off)
    bool screenshot_requested();   // F12 pressed since the last call
    bool report_requested();       // F11 pressed since the last call (thread report)
    bool capture_requested();      // F10 pressed since the last call (graphics capture)
    bool state_requested();        // F5 pressed since the last call (savestate)
    struct Impl;
private:
    std::unique_ptr<Impl> impl;
};
