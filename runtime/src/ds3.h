// DualShock 3 with pressure-sensitive buttons, through the DsHidMini driver in its SXS
// mode (Sony sixaxis.sys emulation: the setup PCSX2 2.x uses for pressure). Read
// straight from the HID device on a background thread, as SDL's sixaxis-driver path
// does: Sony 054C:0268, input state as feature report 0 (byte 0 = report id 0, the
// DS3 state from byte 1).
#pragma once
#include <cstdint>
#include <memory>
#include <string>

struct Ds3State {
    bool connected = false;
    uint16_t buttons = 0;        // active-high, libpad2 bit order (pad_button_bit): the DS3's own byte order
    bool ps = false;             // PS button
    uint8_t sticks[4] = {0x80, 0x80, 0x80, 0x80};   // RX RY LX LY (0 = left / up)
    uint8_t press[16] = {};      // pressure per button (pad_button_bit order; select / L3 / R3 / start: 0 or 255)
    uint64_t reports = 0;        // state reports read so far
};

class Ds3Reader {
public:
    Ds3Reader();
    ~Ds3Reader();
    void start();                         // starts the polling thread (idempotent)
    Ds3State state() const;               // the latest state (connected = false when none)
    std::string name() const;             // the device found (empty while none)
    // Vibration: the small motor on / off, the large one 0-255 (sent when it changes).
    void set_rumble(bool small, uint8_t large);
    struct Impl;
private:
    std::unique_ptr<Impl> impl;
};
