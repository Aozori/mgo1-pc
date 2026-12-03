#include "usbkb.h"

bool usbkb_char(uint32_t ch, uint8_t& usage, bool& shift) {
    shift = false;
    if (ch >= 'a' && ch <= 'z') { usage = (uint8_t)(0x04 + (ch - 'a')); return true; }
    if (ch >= 'A' && ch <= 'Z') { usage = (uint8_t)(0x04 + (ch - 'A')); shift = true; return true; }
    if (ch >= '1' && ch <= '9') { usage = (uint8_t)(0x1E + (ch - '1')); return true; }
    switch (ch) {
        case '0': usage = 0x27; return true;
        case '\r': case '\n': usage = 0x28; return true;   // Enter
        case 0x1B: usage = 0x29; return true;              // Escape
        case '\b': usage = 0x2A; return true;              // Backspace
        case '\t': usage = 0x2B; return true;              // Tab
        case ' ': usage = 0x2C; return true;
        default: break;
    }
    // US layout: the unshifted / shifted character of each punctuation key.
    static const struct { uint8_t usage; char plain, shifted; } punct[] = {
        {0x1E, 0, '!'}, {0x1F, 0, '@'}, {0x20, 0, '#'}, {0x21, 0, '$'}, {0x22, 0, '%'},
        {0x23, 0, '^'}, {0x24, 0, '&'}, {0x25, 0, '*'}, {0x26, 0, '('}, {0x27, 0, ')'},
        {0x2D, '-', '_'}, {0x2E, '=', '+'}, {0x2F, '[', '{'}, {0x30, ']', '}'}, {0x31, '\\', '|'},
        {0x33, ';', ':'}, {0x34, '\'', '"'}, {0x35, '`', '~'}, {0x36, ',', '<'}, {0x37, '.', '>'},
        {0x38, '/', '?'},
    };
    for (const auto& p : punct) {
        if (p.plain && ch == (uint8_t)p.plain) { usage = p.usage; return true; }
        if (ch == (uint8_t)p.shifted) { usage = p.usage; shift = true; return true; }
    }
    return false;
}

uint8_t usbkb_vk(int vk) {
    switch (vk) {   // (Windows virtual-key codes)
        case 0x0D: return 0x28;   // Enter
        case 0x1B: return 0x29;   // Escape
        case 0x08: return 0x2A;   // Backspace
        case 0x09: return 0x2B;   // Tab
        case 0x2D: return 0x49;   // Insert
        case 0x24: return 0x4A;   // Home
        case 0x21: return 0x4B;   // Page Up
        case 0x2E: return 0x4C;   // Delete
        case 0x23: return 0x4D;   // End
        case 0x22: return 0x4E;   // Page Down
        case 0x27: return 0x4F;   // Right
        case 0x25: return 0x50;   // Left
        case 0x28: return 0x51;   // Down
        case 0x26: return 0x52;   // Up
        default:
            if (vk >= 0x70 && vk <= 0x7B) return (uint8_t)(0x3A + (vk - 0x70));   // F1-F12 (the game's chat shortcuts)
            return 0;
    }
}

void usbkb_tap(std::vector<KbReport>& out, uint8_t usage, bool shift) {
    KbReport down;
    down.b[0] = shift ? 0x02 : 0x00;   // left Shift
    down.b[2] = usage;
    out.push_back(down);
    out.push_back(KbReport{});
}

void usbkb_type(std::vector<KbReport>& out, const std::string& text) {
    for (unsigned char ch : text) {
        uint8_t usage;
        bool shift;
        if (usbkb_char(ch, usage, shift)) usbkb_tap(out, usage, shift);
    }
}
