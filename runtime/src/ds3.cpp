// DualShock 3 through DsHidMini (SXS mode): see ds3.h.
//
// Report layout (feature report 0, as SDL's PS3 sixaxis-driver path reads it; offsets
// in the returned buffer, byte 0 = report id 0):
//   [3] select L3 R3 start up right down left   (bit 0 .. 7)
//   [4] L2 R2 L1 R1 triangle circle cross square
//   [5] bit 0 PS
//   [7] [8] left stick X Y, [9] [10] right stick X Y (0 = left / up)
//   [15..26] pressures: up right down left L2 R2 L1 R1 triangle circle cross square
// The two button bytes are libpad2's digital order (active-high), so they are the
// state's `buttons` as they are.
#include "ds3.h"

#define NOMINMAX
#include <windows.h>
#include <hidsdi.h>
#include <setupapi.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <mutex>
#include <thread>
#include <vector>

struct Ds3Reader::Impl {
    mutable std::mutex mtx;
    Ds3State st;
    std::string name;
    std::thread th;
    std::atomic<bool> quit{false};
    bool started = false;
    HANDLE dev = INVALID_HANDLE_VALUE;
    size_t feat_len = 64;

    bool open_device();
    bool poll();
    void run();
};

namespace {
constexpr USHORT SONY_VID = 0x054C, DS3_PID = 0x0268;
}

bool Ds3Reader::Impl::open_device() {
    GUID hid;
    HidD_GetHidGuid(&hid);
    HDEVINFO set = SetupDiGetClassDevsW(&hid, nullptr, nullptr, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    if (set == INVALID_HANDLE_VALUE) return false;
    bool found = false;
    SP_DEVICE_INTERFACE_DATA ifd{sizeof ifd};
    for (DWORD i = 0; !found && SetupDiEnumDeviceInterfaces(set, nullptr, &hid, i, &ifd); i++) {
        DWORD need = 0;
        SetupDiGetDeviceInterfaceDetailW(set, &ifd, nullptr, 0, &need, nullptr);
        if (!need) continue;
        std::vector<uint8_t> buf(need);
        auto* det = (SP_DEVICE_INTERFACE_DETAIL_DATA_W*)buf.data();
        det->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W);
        if (!SetupDiGetDeviceInterfaceDetailW(set, &ifd, det, need, nullptr, nullptr)) continue;
        // Shared, read / write (other programs may have it open too); access 0 is enough
        // for the attributes, so check those first.
        HANDLE h = CreateFileW(det->DevicePath, 0, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
        if (h == INVALID_HANDLE_VALUE) continue;
        HIDD_ATTRIBUTES at{sizeof at};
        bool match = HidD_GetAttributes(h, &at) && at.VendorID == SONY_VID && at.ProductID == DS3_PID;
        CloseHandle(h);
        if (!match) continue;
        h = CreateFileW(det->DevicePath, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
        if (h == INVALID_HANDLE_VALUE) continue;
        size_t len = 64;
        PHIDP_PREPARSED_DATA pp = nullptr;
        if (HidD_GetPreparsedData(h, &pp)) {
            HIDP_CAPS caps{};
            if (HidP_GetCaps(pp, &caps) == HIDP_STATUS_SUCCESS && caps.FeatureReportByteLength >= 27) len = caps.FeatureReportByteLength;
            HidD_FreePreparsedData(pp);
        }
        // It must answer the state request (a DS3 in another DsHidMini mode doesn't).
        std::vector<uint8_t> rep(std::max<size_t>(len, 64));
        rep[0] = 0;
        if (!HidD_GetFeature(h, rep.data(), (ULONG)len) || rep[0] != 0) {
            static bool told = false;   // (a DS3 in DsHidMini's other modes, or Sony's own driver)
            if (!told) std::printf("[pad] a DualShock 3 is connected but doesn't report pressure: set DsHidMini's HID device mode to SXS (as for PCSX2)\n");
            told = true;
            CloseHandle(h);
            continue;
        }
        wchar_t prod[128] = {};
        HidD_GetProductString(h, prod, sizeof prod);
        dev = h;
        feat_len = len;
        std::lock_guard<std::mutex> l(mtx);
        name.clear();
        for (wchar_t c : std::wstring(prod)) name.push_back(c < 128 ? (char)c : '?');
        if (name.empty()) name = "DualShock 3";
        found = true;
    }
    SetupDiDestroyDeviceInfoList(set);
    return found;
}

bool Ds3Reader::Impl::poll() {
    uint8_t rep[256] = {};
    rep[0] = 0;
    if (!HidD_GetFeature(dev, rep, (ULONG)std::min<size_t>(feat_len, sizeof rep)) || rep[0] != 0) return false;
    Ds3State s;
    s.connected = true;
    s.buttons = (uint16_t)(rep[3] | rep[4] << 8);
    s.ps = rep[5] & 1;
    s.sticks[0] = rep[9]; s.sticks[1] = rep[10]; s.sticks[2] = rep[7]; s.sticks[3] = rep[8];
    // Pressures into pad_button_bit order: up right down left (bits 4-7), L2 R2 L1 R1
    // triangle circle cross square (bits 8-15).
    for (int k = 0; k < 12; k++) s.press[4 + k] = rep[15 + k];
    for (int k = 0; k < 4; k++) s.press[k] = ((s.buttons >> k) & 1) ? 0xFF : 0;   // select / L3 / R3 / start: digital
    for (int k = 4; k < 16; k++) if (((s.buttons >> k) & 1) && !s.press[k]) s.press[k] = 1;   // (pressed, pressure not yet up)
    std::lock_guard<std::mutex> l(mtx);
    s.reports = st.reports + 1;
    st = s;
    return true;
}

void Ds3Reader::Impl::run() {
    auto last_scan = std::chrono::steady_clock::now() - std::chrono::seconds(10);
    while (!quit) {
        if (dev == INVALID_HANDLE_VALUE) {
            auto now = std::chrono::steady_clock::now();
            if (now - last_scan >= std::chrono::seconds(2)) {
                last_scan = now;
                if (open_device()) std::printf("[pad] DualShock 3 with pressure (DsHidMini SXS): %s\n", name.c_str());
            }
            if (dev == INVALID_HANDLE_VALUE) { std::this_thread::sleep_for(std::chrono::milliseconds(100)); continue; }
        }
        if (!poll()) {   // unplugged / switched off
            CloseHandle(dev);
            dev = INVALID_HANDLE_VALUE;
            std::lock_guard<std::mutex> l(mtx);
            st = Ds3State{};
            std::printf("[pad] DualShock 3 disconnected\n");
            continue;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(4));   // (~250 Hz; the game reads at 60)
    }
    if (dev != INVALID_HANDLE_VALUE) CloseHandle(dev);
}

Ds3Reader::Ds3Reader() : impl(new Impl) {}
Ds3Reader::~Ds3Reader() {
    impl->quit = true;
    if (impl->th.joinable()) impl->th.join();
}
void Ds3Reader::start() {
    if (impl->started) return;
    impl->started = true;
    impl->th = std::thread([this] { impl->run(); });
}
Ds3State Ds3Reader::state() const {
    std::lock_guard<std::mutex> l(impl->mtx);
    return impl->st;
}
std::string Ds3Reader::name() const {
    std::lock_guard<std::mutex> l(impl->mtx);
    return impl->name;
}
