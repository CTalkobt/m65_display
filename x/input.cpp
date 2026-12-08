// input.cpp — MEGA65 keys and 1351 mouse to keysyms, positions and buttons.
#include "input.hpp"

#include <xkbcommon/xkbcommon-keysyms.h>

#include <algorithm>

namespace m65display::x {

std::optional<M65Key> keyFor(uint8_t code, uint8_t modifiers) {
    bool ctrl = modifiers & 0x04;
    uint32_t ks = 0;
    switch (code) {
    case 0x0D: ks = XKB_KEY_Return; break;
    case 0x14: ks = XKB_KEY_BackSpace; break;
    case 0x1B: ks = XKB_KEY_Escape; break;
    case 0x09: ks = XKB_KEY_Tab; break;
    case 0x1D: ks = XKB_KEY_Right; break;
    case 0x9D: ks = XKB_KEY_Left; break;
    case 0x11: ks = XKB_KEY_Down; break;
    case 0x91: ks = XKB_KEY_Up; break;
    case 0x13: ks = XKB_KEY_Home; break;
    case 0x93: ks = XKB_KEY_End; break;      // CLR
    case 0x94: ks = XKB_KEY_Insert; break;
    case 0x03: ks = XKB_KEY_Pause; break;    // RUN/STOP
    default: break;
    }
    if (!ks && code >= 1 && code <= 26) {
        ks = 'a' + code - 1;  // CTRL+letter (the codes above are taken first)
        ctrl = true;
    } else if (!ks && code >= 0xF1 && code <= 0xFE) {
        ks = XKB_KEY_F1 + (code - 0xF1);
    } else if (!ks && code >= 0x20 && code < 0x7F) {
        ks = code;  // Latin-1 keysyms are the ASCII codes
    }
    if (!ks) {
        return std::nullopt;
    }
    return M65Key{ks, ctrl};
}

void InputBridge::handle(const InputReport& in) {
    for (uint8_t k : in.keys) {
        if (k) {
            if (auto kp = keyFor(k, in.modifiers)) {
                sink_.key(kp->keysym, kp->ctrl);
            }
        }
    }
    mouse(in);
}

void InputBridge::mouse(const InputReport& in) {
    if (in.potX == 0xFF && in.potY == 0xFF) {
        return;  // nothing in the port
    }
    // A 1351 counts position in pot bits 1-6, wrapping every 64.
    int px = (in.potX >> 1) & 0x3F, py = (in.potY >> 1) & 0x3F;
    if (havePots_) {
        int dx = ((px - lastX_ + 32) & 63) - 32;
        int dy = ((py - lastY_ + 32) & 63) - 32;
        if (dx || dy) {
            x_ = std::clamp(x_ + dx * 2, 0, Display::WIDTH - 1);
            y_ = std::clamp(y_ - dy * 2, 0, Display::HEIGHT - 1);
            sink_.pointer(x_, y_);
        }
    }
    havePots_ = true;
    lastX_ = px;
    lastY_ = py;
    uint8_t lines = port_ == 2 ? in.cia1A : in.cia1B;
    bool left = !(lines & 0x10), right = !(lines & 0x01);
    if (left != left_) sink_.button(BTN_LEFT_CODE, left);
    if (right != right_) sink_.button(BTN_RIGHT_CODE, right);
    left_ = left;
    right_ = right;
}

} // namespace m65display::x
