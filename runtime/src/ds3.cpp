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
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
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
    size_t feat_len = 64, out_len = 49, out_caps = 0;   // (out_caps: the output report length the device declares)
    // Rumble runs on its own thread with its own handle: a HID handle opened for synchronous
    // I/O serialises its requests, so an output report the driver is slow to take (or never
    // takes) must not sit in front of the state reads (the pad would freeze, buttons held).
    // Nothing is sent until the game asks for vibration; one refused report turns it off.
    std::mutex rm;
    std::condition_variable rcv;
    int rumble_want = 0;                  // small | large << 8 (under rm)
    std::wstring rumble_path;             // the device in use, empty while none (under rm)
    bool rumble_failed = false;
    std::thread rth;
    void rumble_run();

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
            out_caps = caps.OutputReportByteLength;
            if (caps.OutputReportByteLength >= 36) out_len = caps.OutputReportByteLength;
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
        {
            std::lock_guard<std::mutex> rl(rm);
            rumble_path = det->DevicePath;
        }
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
    auto t0 = std::chrono::steady_clock::now();
    if (!HidD_GetFeature(dev, rep, (ULONG)std::min<size_t>(feat_len, sizeof rep)) || rep[0] != 0) return false;
    {   // (diagnostics for DS3 vibration: a slow state read means something queued in front of it)
        static int told = 0;
        auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
        if (ms > 50 && told < 20) { told++; std::printf("[pad] DualShock 3 state read took %lld ms\n", (long long)ms); }
    }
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

// The DS3 output report (id 1, as the Linux / SDL sixaxis drivers send it): rumble
// {0, right (small) duration, right on, left (large) duration, left force}, 4 bytes, the
// LED bitmap (LED 1 = 0x02), four LED blocks {0xFF, 0x27, 0x10, 0x00, 0x32} and a fifth.
void Ds3Reader::Impl::rumble_run() {
    HANDLE out = INVALID_HANDLE_VALUE;
    std::wstring opened;
    int sent = 0;   // (the motors are off until something is sent)
    bool told = false;
    auto send = [&](int v) {
        std::vector<uint8_t> r(std::max<size_t>(out_len, 49), 0);
        r[0] = 0x01;
        r[2] = 0xFF; r[3] = (uint8_t)(v & 1);
        r[4] = 0xFF; r[5] = (uint8_t)(v >> 8);
        r[10] = 0x02;
        for (int k = 0; k < 4; k++) { uint8_t* l = &r[11 + 5 * k]; l[0] = 0xFF; l[1] = 0x27; l[2] = 0x10; l[3] = 0x00; l[4] = 0x32; }
        // As SDL / hidapi send it (what PCSX2 uses with DsHidMini): a write on the interrupt
        // channel, overlapped, given up after half a second; DsHidMini (SXS) rejects
        // HidD_SetOutputReport (a control transfer, error 1), so that is only the fallback.
        OVERLAPPED ov{};
        ov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        DWORD wr = 0;
        bool ok = WriteFile(out, r.data(), (DWORD)out_len, nullptr, &ov) != 0;
        if (!ok && GetLastError() == ERROR_IO_PENDING) {
            if (WaitForSingleObject(ov.hEvent, 500) == WAIT_OBJECT_0) ok = GetOverlappedResult(out, &ov, &wr, FALSE) != 0;
            else { CancelIoEx(out, &ov); GetOverlappedResult(out, &ov, &wr, TRUE); SetLastError(WAIT_TIMEOUT); }
        }
        DWORD werr = ok ? 0 : GetLastError();
        CloseHandle(ov.hEvent);
        if (!ok) ok = HidD_SetOutputReport(out, r.data(), (ULONG)out_len) != 0;
        if (!ok) SetLastError(werr);   // (report the write's error)
        return ok;
    };
    // At most one report per MIN_GAP, and only for a change the motors would show (small on /
    // off, large on / off or by 16+): the game changes the large motor's strength every frame.
    const auto MIN_GAP = std::chrono::milliseconds(50);
    auto last = std::chrono::steady_clock::now() - MIN_GAP;
    int slow_told = 0;
    std::unique_lock<std::mutex> l(rm);
    while (!quit) {
        rcv.wait_for(l, std::chrono::milliseconds(20));
        if (quit) break;
        std::wstring path = rumble_path;
        int v = rumble_want;
        if (path != opened) {   // (re)connected or gone: a new handle, motors assumed off
            if (out != INVALID_HANDLE_VALUE) { CloseHandle(out); out = INVALID_HANDLE_VALUE; }
            opened = path;
            sent = 0;
        }
        if (path.empty() || rumble_failed || v == sent) continue;
        int sl = v >> 8, ol = sent >> 8;
        bool visible = (v & 1) != (sent & 1) || (sl == 0) != (ol == 0) || std::abs(sl - ol) >= 16;
        if (!visible) continue;
        auto now = std::chrono::steady_clock::now();
        if (now - last < MIN_GAP) continue;   // (tried again on the next wake-up)
        last = now;
        l.unlock();
        if (out == INVALID_HANDLE_VALUE)
            out = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr);
        auto t0 = std::chrono::steady_clock::now();
        bool ok = out != INVALID_HANDLE_VALUE && send(v);
        DWORD err = ok ? 0 : GetLastError();
        auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
        if (ms > 20 && slow_told < 20) { slow_told++; std::printf("[pad] DualShock 3 vibration report took %lld ms\n", (long long)ms); }
        l.lock();
        if (!ok) {
            rumble_failed = true;
            std::printf("[pad] the DualShock 3 didn't take a vibration report (error %lu, output report %zu bytes): vibration off for it\n", err, out_caps);
        } else {
            if (!told) { told = true; std::printf("[pad] DualShock 3 vibration in use\n"); }
            sent = v;
        }
    }
    l.unlock();
    if (out != INVALID_HANDLE_VALUE) {
        if (sent > 0 && !rumble_failed) send(0);   // (motors off when leaving)
        CloseHandle(out);
    }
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
            {
                std::lock_guard<std::mutex> rl(rm);
                rumble_path.clear();
            }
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
    impl->rcv.notify_all();
    if (impl->rth.joinable()) {
        CancelSynchronousIo((HANDLE)impl->rth.native_handle());   // (a report the driver never took)
        impl->rth.join();
    }
    if (impl->th.joinable()) impl->th.join();
}
void Ds3Reader::start() {
    if (impl->started) return;
    impl->started = true;
    impl->th = std::thread([this] { impl->run(); });
    impl->rth = std::thread([this] { impl->rumble_run(); });
}
Ds3State Ds3Reader::state() const {
    std::lock_guard<std::mutex> l(impl->mtx);
    return impl->st;
}
std::string Ds3Reader::name() const {
    std::lock_guard<std::mutex> l(impl->mtx);
    return impl->name;
}
void Ds3Reader::set_rumble(bool small, uint8_t large) {
    int v = (small ? 1 : 0) | large << 8;
    std::lock_guard<std::mutex> l(impl->rm);
    if (v == impl->rumble_want) return;
    impl->rumble_want = v;
    impl->rcv.notify_one();
}
