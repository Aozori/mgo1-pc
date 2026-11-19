// Live window (--window): shows the displayed GS frame, feeds keyboard / XInput
// controller input to pad 1 and paces emulation to real time (60 VBlanks/s).
#pragma once
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

struct PadInput {
    uint32_t buttons = 0;                         // libpad2 bit order (see pad_button_bit): 1 = held
    uint8_t sticks[4] = {0x80, 0x80, 0x80, 0x80}; // RX RY LX LY, 0x80 = centre
};

class Window {
public:
    Window();
    ~Window();
    bool open(const std::string& title, int client_w, int client_h);
    // Once per VBlank: pump messages, present the frame (at most ~60 times per
    // real second), then wait so emulation doesn't run ahead of real time.
    // Returns false once the window was closed.
    using FrameSource = std::function<void(std::vector<uint32_t>& px, uint32_t& w, uint32_t& h)>;
    bool vblank(const FrameSource& frame);   // the frame is read only when it will be shown
    PadInput input() const;
    // Optional: show frames another way (the Vulkan renderer presents from the GPU);
    // when it returns false the frame is drawn from `frame` as before.
    using GpuPresent = std::function<bool(void* hwnd, int client_w, int client_h)>;
    void set_gpu_present(GpuPresent p);
    bool screenshot_requested();   // F12 pressed since the last call
    bool report_requested();       // F11 pressed since the last call (thread report)
    bool capture_requested();      // F10 pressed since the last call (graphics capture)
    bool state_requested();        // F5 pressed since the last call (savestate)
    struct Impl;
private:
    std::unique_ptr<Impl> impl;
};
