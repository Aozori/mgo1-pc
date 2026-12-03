// USB keyboard for the game's libusbkb (chat / text entry). The IOP side of the
// library (server 0x80000211, see Iop::usbkb) hands out HID boot reports; these
// helpers turn typed characters and keys into them. The game selects the US (101-key)
// arrangement, so characters are sent as the US keys that type them, whatever the
// PC's own layout.
#pragma once
#include <cstdint>
#include <string>
#include <vector>

struct KbReport { uint8_t b[8] = {}; };   // modifiers, reserved, up to six key usages

// The US key for a character (printable ASCII, and \r \b \t ESC): HID usage and
// whether Shift is needed. False for anything else.
bool usbkb_char(uint32_t ch, uint8_t& usage, bool& shift);
// HID usage for a Windows virtual key that isn't a printable character (Enter,
// Backspace, Tab, Escape, arrows, Delete, Home / End, Page Up / Down, Insert, F1-F12), else 0.
uint8_t usbkb_vk(int vk);
// A tap: the key pressed (with Shift if asked), then everything released.
void usbkb_tap(std::vector<KbReport>& out, uint8_t usage, bool shift);
// Taps for a string (--type scripts; "\n" = Enter).
void usbkb_type(std::vector<KbReport>& out, const std::string& text);
