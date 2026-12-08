// wayland.hpp — a small Wayland compositor whose screen is the MEGA65's.
//
// Clients draw into shared-memory buffers (wl_shm); the compositor stacks
// their windows (xdg-shell toplevels and popups, with sub-surfaces) on a
// 640x400 screen, which m65xdisplay sends to the MEGA65 like any frame. The
// MEGA65's keyboard and mouse come back as this seat's keyboard (an xkb
// keymap, US layout) and pointer.
//
// Window management is simple: a new window is centred and focused; a click
// raises and focuses; a client's own title bar can move and maximize its
// window (xdg_toplevel.move, set_maximized). Clients that render with the
// GPU need a software path (GSK_RENDERER=cairo for GTK 4, and so on): there
// is no dmabuf or EGL here.
#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "input.hpp"

namespace m65display::x {

class Compositor : public InputSink {
public:
    Compositor(int width, int height);
    ~Compositor() override;
    Compositor(const Compositor&) = delete;
    Compositor& operator=(const Compositor&) = delete;

    /** The socket clients use: WAYLAND_DISPLAY=socketName() (in $XDG_RUNTIME_DIR). */
    const std::string& socketName() const;

    /** Handle client requests for up to timeoutMs, then flush the replies. */
    void dispatch(int timeoutMs);

    /** True if something changed since the last render(). */
    bool damaged() const;
    /** True if a client waits for a frame callback. */
    bool wantsFrame() const;
    /** Draw the screen (0x00RRGGBB, width x height); clearDamage: it will be shown. */
    void render(std::vector<uint32_t>& out, bool clearDamage = true);
    /** The frame is shown: answer the clients' frame callbacks. */
    void frameDone();

    /** Windows mapped now (for the status line). */
    size_t windows() const;

    // InputSink: the MEGA65's keyboard and mouse.
    void key(uint32_t keysym, bool ctrl) override;
    void pointer(int x, int y) override;
    void button(uint32_t code, bool down) override;

    struct Impl;

private:
    std::unique_ptr<Impl> impl_;
};

} // namespace m65display::x
