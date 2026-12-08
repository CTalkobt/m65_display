// input.hpp — the MEGA65's keyboard and 1351 mouse, as a desktop sees them.
//
// The display's replies carry $D610 key codes, the modifiers, the mouse port's
// pots and its buttons (InputReport). InputBridge turns them into keysyms
// (xkbcommon's, the same numbers as X's), pointer positions on the 640x400
// screen and button presses, for a sink: XTEST on an X server, or the
// Wayland compositor's seat.
#pragma once

#include <cstdint>
#include <optional>

#include "display.hpp"

namespace m65display::x {

/** Where MEGA65 input goes. */
class InputSink {
public:
    virtual ~InputSink() = default;
    /** Press and release the key that types keysym (with Shift if it needs it), Ctrl held if ctrl. */
    virtual void key(uint32_t keysym, bool ctrl) = 0;
    /** The pointer is at x, y (0 <= x < 640, 0 <= y < 400). */
    virtual void pointer(int x, int y) = 0;
    /** Linux button code (BTN_LEFT 0x110, BTN_RIGHT 0x111) pressed or released. */
    virtual void button(uint32_t code, bool down) = 0;
};

constexpr uint32_t BTN_LEFT_CODE = 0x110, BTN_RIGHT_CODE = 0x111;

/** A MEGA65 $D610 key code (with $D611 modifiers) as a keysym and Ctrl. */
struct M65Key {
    uint32_t keysym;
    bool ctrl;
};
std::optional<M65Key> keyFor(uint8_t code, uint8_t modifiers);

class InputBridge {
public:
    /** mousePort: 1 or 2. */
    InputBridge(InputSink& sink, int mousePort) : sink_(sink), port_(mousePort) {}
    void handle(const InputReport& in);
    int x() const { return x_; }
    int y() const { return y_; }

private:
    void mouse(const InputReport& in);
    InputSink& sink_;
    int port_;
    bool havePots_ = false;
    int lastX_ = 0, lastY_ = 0;
    int x_ = Display::WIDTH / 2, y_ = Display::HEIGHT / 2;
    bool left_ = false, right_ = false;
};

} // namespace m65display::x
