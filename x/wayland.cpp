// wayland.cpp — the m65xdisplay Wayland compositor (see wayland.hpp).
//
// Globals: wl_compositor 5, wl_subcompositor 1, wl_shm (libwayland's),
// wl_seat 7 (pointer, keyboard), wl_output 4, wl_data_device_manager 3 (a
// stub: no clipboard), xdg_wm_base 5.
//
// Surfaces copy their shm buffer at commit and release it at once, so the
// screen can be drawn at any time. Sub-surfaces take their position at
// once (as if desynchronized). Scale is 1.
#include "wayland.hpp"

#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>
#include <wayland-server.h>
#include <xkbcommon/xkbcommon.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <map>
#include <optional>
#include <stdexcept>

#include "xdg-shell-server-protocol.h"

namespace m65display::x {

namespace {

struct Rect {
    int x = 0, y = 0, w = 0, h = 0;
    bool contains(int px, int py) const { return px >= x && py >= y && px < x + w && py < y + h; }
};

/** A wl_region: rectangles added and taken away, in order. */
struct Region {
    std::vector<std::pair<Rect, bool>> ops;
    bool contains(int x, int y) const {
        bool in = false;
        for (auto& [r, add] : ops) {
            if (r.contains(x, y)) in = add;
        }
        return in;
    }
};

struct Surface;
struct XdgSurface;
struct Toplevel;
struct Popup;
struct Subsurface;

struct BufferListener {
    wl_listener l;  // first: the listener's address is this one's
    Surface* surface;
};

struct Surface {
    Compositor::Impl* c = nullptr;
    wl_resource* res = nullptr;
    // Pending state (applied by commit).
    wl_resource* buffer = nullptr;
    bool attached = false;
    BufferListener bufferGone{};
    int dx = 0, dy = 0;
    std::vector<wl_resource*> pendingFrames;
    bool inputSet = false;
    std::optional<Region> pendingInput;
    // Current state.
    std::vector<wl_resource*> frames;
    std::optional<Region> input;  // none: everywhere
    int w = 0, h = 0;
    std::vector<uint32_t> px;     // premultiplied ARGB
    bool opaque = false;
    bool mapped = false;          // has content
    XdgSurface* xdg = nullptr;    // its xdg_surface
    Subsurface* sub = nullptr;    // as a sub-surface
    std::vector<Subsurface*> above, below;  // its sub-surfaces, bottom to top
};

struct Subsurface {
    wl_resource* res = nullptr;
    Surface* surface = nullptr;
    Surface* parent = nullptr;
    int x = 0, y = 0;
};

struct Positioner {
    int w = 1, h = 1;
    Rect anchor{0, 0, 1, 1};
    uint32_t anchorEdge = 0, gravity = 0;
    int ox = 0, oy = 0;
};

struct XdgSurface {
    Compositor::Impl* c = nullptr;
    wl_resource* res = nullptr;
    Surface* surface = nullptr;
    Toplevel* top = nullptr;
    Popup* popup = nullptr;
    bool geomSet = false;
    Rect geom;
    bool configured = false;
};

struct Toplevel {
    wl_resource* res = nullptr;
    XdgSurface* xs = nullptr;
    int x = 0, y = 0;  // where its window geometry starts on the screen
    bool placed = false;
    bool maximized = false;
    int savedX = 0, savedY = 0;
    int cw = 0, ch = 0;  // the size asked for (0: the client's choice)
    bool activated = false;
};

struct Popup {
    wl_resource* res = nullptr;
    XdgSurface* xs = nullptr;
    XdgSurface* parent = nullptr;
    Positioner pos;
    int x = 0, y = 0;  // relative to the parent's window geometry
};

template <class T>
T* self(wl_resource* r) {
    return static_cast<T*>(wl_resource_get_user_data(r));
}

template <class T>
void erase(std::vector<T>& v, const T& x) {
    v.erase(std::remove(v.begin(), v.end(), x), v.end());
}

const char* ARROW[] = {
    "X           ", "XX          ", "X.X         ", "X..X        ", "X...X       ", "X....X      ",
    "X.....X     ", "X......X    ", "X.......X   ", "X........X  ", "X.........X ", "X......XXXXX",
    "X...X..X    ", "X..XX..X    ", "X.X  X..X   ", "XX   X..X   ", "X     X..X  ", "      X..X  ",
    "       XX   ",
};

} // namespace

// ---------------------------------------------------------------- Impl

struct Compositor::Impl {
    int W, H;
    wl_display* dpy = nullptr;
    wl_event_loop* loop = nullptr;
    std::string socket;
    std::chrono::steady_clock::time_point t0 = std::chrono::steady_clock::now();

    xkb_context* xkb = nullptr;
    xkb_keymap* keymap = nullptr;
    std::string keymapText;
    uint32_t shiftMask = 0, ctrlMask = 0;
    std::map<uint32_t, std::pair<uint32_t, int>> keyOf;  // keysym -> keycode, level

    std::vector<Surface*> surfaces;
    std::vector<Toplevel*> windows;  // bottom to top
    std::vector<Popup*> popups;      // open, oldest first
    std::vector<wl_resource*> pointers, keyboards;
    Surface* pfocus = nullptr;
    Surface* kfocus = nullptr;
    Surface* cursor = nullptr;
    bool cursorSet = false;  // the focused client chose a cursor (cursor null: hidden)
    int hotX = 0, hotY = 0;
    int px, py;
    bool leftDown = false;
    Toplevel* moving = nullptr;
    int grabDx = 0, grabDy = 0;
    bool damage = true;
    bool refocus = false;

    uint32_t now() const {
        return static_cast<uint32_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count());
    }
    uint32_t serial() { return wl_display_next_serial(dpy); }

    // ---- geometry
    Rect geomOf(XdgSurface* xs) const {
        if (xs->geomSet) return xs->geom;
        return {0, 0, xs->surface ? xs->surface->w : 0, xs->surface ? xs->surface->h : 0};
    }
    /** Where xs's window geometry starts on the screen. */
    bool geomOrigin(XdgSurface* xs, int& gx, int& gy) const {
        if (!xs) return false;
        if (xs->top) {
            gx = xs->top->x;
            gy = xs->top->y;
            return true;
        }
        if (xs->popup && xs->popup->parent && geomOrigin(xs->popup->parent, gx, gy)) {
            gx += xs->popup->x;
            gy += xs->popup->y;
            return true;
        }
        return false;
    }
    /** Where xs's surface (0, 0) is on the screen. */
    bool origin(XdgSurface* xs, int& ox, int& oy) const {
        if (!geomOrigin(xs, ox, oy)) return false;
        Rect g = geomOf(xs);
        ox -= g.x;
        oy -= g.y;
        return true;
    }

    // ---- relations
    Surface* root(Surface* s) const {
        while (s && s->sub && s->sub->parent) s = s->sub->parent;
        return s;
    }
    Toplevel* toplevelOf(Surface* s) const {
        s = root(s);
        while (s && s->xdg) {
            if (s->xdg->top) return s->xdg->top;
            if (s->xdg->popup && s->xdg->popup->parent) {
                s = root(s->xdg->popup->parent->surface);
            } else {
                return nullptr;
            }
        }
        return nullptr;
    }
    bool inPopup(Surface* s) const {
        s = root(s);
        return s && s->xdg && s->xdg->popup;
    }
    bool showing(Toplevel* t) const { return t->placed && t->xs && t->xs->surface && t->xs->surface->mapped; }

    template <class F>
    void forClient(const std::vector<wl_resource*>& list, Surface* s, F f) {
        if (!s) return;
        wl_client* cl = wl_resource_get_client(s->res);
        for (wl_resource* r : list) {
            if (wl_resource_get_client(r) == cl) f(r);
        }
    }

    // ---- hit testing (surface coordinates out)
    Surface* hitTree(Surface* s, int x, int y, int ox, int oy, int& sx, int& sy) {
        for (auto it = s->above.rbegin(); it != s->above.rend(); ++it) {
            if ((*it)->surface && (*it)->surface->mapped) {
                if (Surface* h = hitTree((*it)->surface, x, y, ox + (*it)->x, oy + (*it)->y, sx, sy)) return h;
            }
        }
        int lx = x - ox, ly = y - oy;
        if (s->mapped && lx >= 0 && ly >= 0 && lx < s->w && ly < s->h && (!s->input || s->input->contains(lx, ly))) {
            sx = lx;
            sy = ly;
            return s;
        }
        for (auto it = s->below.rbegin(); it != s->below.rend(); ++it) {
            if ((*it)->surface && (*it)->surface->mapped) {
                if (Surface* h = hitTree((*it)->surface, x, y, ox + (*it)->x, oy + (*it)->y, sx, sy)) return h;
            }
        }
        return nullptr;
    }
    Surface* surfaceAt(int x, int y, int& sx, int& sy) {
        for (auto it = popups.rbegin(); it != popups.rend(); ++it) {
            int ox, oy;
            XdgSurface* xs = (*it)->xs;
            if (xs && xs->surface && xs->surface->mapped && origin(xs, ox, oy)) {
                if (Surface* h = hitTree(xs->surface, x, y, ox, oy, sx, sy)) return h;
            }
        }
        for (auto it = windows.rbegin(); it != windows.rend(); ++it) {
            int ox, oy;
            if (showing(*it) && origin((*it)->xs, ox, oy)) {
                if (Surface* h = hitTree((*it)->xs->surface, x, y, ox, oy, sx, sy)) return h;
            }
        }
        return nullptr;
    }

    // ---- windows
    void configure(Toplevel* t) {
        if (!t->xs) return;
        wl_array states;
        wl_array_init(&states);
        auto add = [&](uint32_t v) { *static_cast<uint32_t*>(wl_array_add(&states, sizeof v)) = v; };
        if (t->maximized) add(XDG_TOPLEVEL_STATE_MAXIMIZED);
        if (t->activated) add(XDG_TOPLEVEL_STATE_ACTIVATED);
        if (wl_resource_get_version(t->res) >= XDG_TOPLEVEL_CONFIGURE_BOUNDS_SINCE_VERSION) {
            xdg_toplevel_send_configure_bounds(t->res, W, H);
        }
        xdg_toplevel_send_configure(t->res, t->cw, t->ch, &states);
        wl_array_release(&states);
        xdg_surface_send_configure(t->xs->res, serial());
        t->xs->configured = true;
    }
    void placePopup(Popup* p) {
        const Positioner& q = p->pos;
        int ax = q.anchor.x + q.anchor.w / 2, ay = q.anchor.y + q.anchor.h / 2;
        switch (q.anchorEdge) {
        case XDG_POSITIONER_ANCHOR_TOP: ay = q.anchor.y; break;
        case XDG_POSITIONER_ANCHOR_BOTTOM: ay = q.anchor.y + q.anchor.h; break;
        case XDG_POSITIONER_ANCHOR_LEFT: ax = q.anchor.x; break;
        case XDG_POSITIONER_ANCHOR_RIGHT: ax = q.anchor.x + q.anchor.w; break;
        case XDG_POSITIONER_ANCHOR_TOP_LEFT: ax = q.anchor.x; ay = q.anchor.y; break;
        case XDG_POSITIONER_ANCHOR_BOTTOM_LEFT: ax = q.anchor.x; ay = q.anchor.y + q.anchor.h; break;
        case XDG_POSITIONER_ANCHOR_TOP_RIGHT: ax = q.anchor.x + q.anchor.w; ay = q.anchor.y; break;
        case XDG_POSITIONER_ANCHOR_BOTTOM_RIGHT: ax = q.anchor.x + q.anchor.w; ay = q.anchor.y + q.anchor.h; break;
        default: break;
        }
        int x = ax - q.w / 2, y = ay - q.h / 2;
        switch (q.gravity) {
        case XDG_POSITIONER_GRAVITY_TOP: y = ay - q.h; break;
        case XDG_POSITIONER_GRAVITY_BOTTOM: y = ay; break;
        case XDG_POSITIONER_GRAVITY_LEFT: x = ax - q.w; break;
        case XDG_POSITIONER_GRAVITY_RIGHT: x = ax; break;
        case XDG_POSITIONER_GRAVITY_TOP_LEFT: x = ax - q.w; y = ay - q.h; break;
        case XDG_POSITIONER_GRAVITY_BOTTOM_LEFT: x = ax - q.w; y = ay; break;
        case XDG_POSITIONER_GRAVITY_TOP_RIGHT: x = ax; y = ay - q.h; break;
        case XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT: x = ax; y = ay; break;
        default: break;
        }
        x += q.ox;
        y += q.oy;
        // Keep it on the screen (slide).
        int gx, gy;
        if (p->parent && geomOrigin(p->parent, gx, gy)) {
            int sx = std::clamp(gx + x, 0, std::max(0, W - q.w)), sy = std::clamp(gy + y, 0, std::max(0, H - q.h));
            x = sx - gx;
            y = sy - gy;
        }
        p->x = x;
        p->y = y;
    }
    void configure(Popup* p) {
        if (!p->xs) return;
        xdg_popup_send_configure(p->res, p->x, p->y, p->pos.w, p->pos.h);
        xdg_surface_send_configure(p->xs->res, serial());
        p->xs->configured = true;
    }
    void raise(Toplevel* t) {
        erase(windows, t);
        windows.push_back(t);
        damage = true;
    }
    Toplevel* topWindow() {
        for (auto it = windows.rbegin(); it != windows.rend(); ++it) {
            if (showing(*it)) return *it;
        }
        return nullptr;
    }
    void focusKeyboard(Surface* s) {
        if (s == kfocus) return;
        Toplevel* oldTop = toplevelOf(kfocus);
        Toplevel* newTop = toplevelOf(s);
        uint32_t ser = serial();
        forClient(keyboards, kfocus, [&](wl_resource* k) { wl_keyboard_send_leave(k, ser, kfocus->res); });
        kfocus = s;
        forClient(keyboards, kfocus, [&](wl_resource* k) {
            wl_array keys;
            wl_array_init(&keys);
            wl_keyboard_send_enter(k, ser, kfocus->res, &keys);
            wl_array_release(&keys);
            wl_keyboard_send_modifiers(k, ser, 0, 0, 0, 0);
        });
        if (oldTop != newTop) {
            if (oldTop) {
                oldTop->activated = false;
                configure(oldTop);
            }
            if (newTop) {
                newTop->activated = true;
                configure(newTop);
            }
        }
    }
    void mapToplevel(Toplevel* t) {
        Rect g = geomOf(t->xs);
        if (!t->maximized && (g.w > W || g.h > H)) {
            t->cw = std::min(g.w, W);  // ask for a size that fits
            t->ch = std::min(g.h, H);
            configure(t);
        }
        int n = 0;
        for (Toplevel* o : windows) n += showing(o);
        t->x = std::max(0, (W - std::min(g.w, W)) / 2 + (n % 5) * 16);
        t->y = std::max(0, (H - std::min(g.h, H)) / 2 + (n % 5) * 16);
        t->placed = true;
        raise(t);
        focusKeyboard(t->xs->surface);
    }
    void dismissPopups() {
        for (auto it = popups.rbegin(); it != popups.rend(); ++it) {
            xdg_popup_send_popup_done((*it)->res);
        }
    }

    // ---- pointer
    void updatePointer() {
        damage = true;  // the cursor moved
        if (moving) {
            moving->x = std::clamp(px - grabDx, -W / 2, W - 24);
            moving->y = std::clamp(py - grabDy, 0, H - 16);
            return;
        }
        int sx = 0, sy = 0;
        Surface* s = surfaceAt(px, py, sx, sy);
        uint32_t ser = serial(), t = now();
        if (s != pfocus) {
            forClient(pointers, pfocus, [&](wl_resource* p) {
                wl_pointer_send_leave(p, ser, pfocus->res);
                if (wl_resource_get_version(p) >= WL_POINTER_FRAME_SINCE_VERSION) wl_pointer_send_frame(p);
            });
            pfocus = s;
            cursor = nullptr;
            cursorSet = false;
            forClient(pointers, pfocus, [&](wl_resource* p) {
                wl_pointer_send_enter(p, ser, pfocus->res, wl_fixed_from_int(sx), wl_fixed_from_int(sy));
                if (wl_resource_get_version(p) >= WL_POINTER_FRAME_SINCE_VERSION) wl_pointer_send_frame(p);
            });
        } else {
            forClient(pointers, pfocus, [&](wl_resource* p) {
                wl_pointer_send_motion(p, t, wl_fixed_from_int(sx), wl_fixed_from_int(sy));
                if (wl_resource_get_version(p) >= WL_POINTER_FRAME_SINCE_VERSION) wl_pointer_send_frame(p);
            });
        }
    }

    // ---- drawing
    void draw(std::vector<uint32_t>& out, Surface* s, int ox, int oy) {
        int x0 = std::max(0, ox), y0 = std::max(0, oy);
        int x1 = std::min(W, ox + s->w), y1 = std::min(H, oy + s->h);
        for (int y = y0; y < y1; ++y) {
            const uint32_t* src = &s->px[static_cast<size_t>(y - oy) * s->w + (x0 - ox)];
            uint32_t* dst = &out[static_cast<size_t>(y) * W + x0];
            for (int x = x0; x < x1; ++x, ++src, ++dst) {
                uint32_t p = *src;
                uint32_t a = s->opaque ? 255 : p >> 24;
                if (a == 255) {
                    *dst = p & 0xFFFFFF;
                } else if (a) {
                    uint32_t d = *dst, k = 255 - a;
                    uint32_t r = ((p >> 16) & 0xFF) + ((d >> 16) & 0xFF) * k / 255;
                    uint32_t g = ((p >> 8) & 0xFF) + ((d >> 8) & 0xFF) * k / 255;
                    uint32_t b = (p & 0xFF) + (d & 0xFF) * k / 255;
                    *dst = (std::min(r, 255u) << 16) | (std::min(g, 255u) << 8) | std::min(b, 255u);
                }
            }
        }
    }
    void drawTree(std::vector<uint32_t>& out, Surface* s, int ox, int oy) {
        for (Subsurface* b : s->below) {
            if (b->surface && b->surface->mapped) drawTree(out, b->surface, ox + b->x, oy + b->y);
        }
        if (s->mapped) draw(out, s, ox, oy);
        for (Subsurface* a : s->above) {
            if (a->surface && a->surface->mapped) drawTree(out, a->surface, ox + a->x, oy + a->y);
        }
    }

    // ---- commits
    void commit(Surface* s) {
        if (s->attached) {
            s->attached = false;
            if (s->buffer) {
                if (wl_shm_buffer* shm = wl_shm_buffer_get(s->buffer)) {
                    uint32_t fmt = wl_shm_buffer_get_format(shm);
                    int w = wl_shm_buffer_get_width(shm), h = wl_shm_buffer_get_height(shm);
                    int stride = wl_shm_buffer_get_stride(shm);
                    s->px.resize(static_cast<size_t>(w) * h);
                    wl_shm_buffer_begin_access(shm);
                    auto* data = static_cast<const uint8_t*>(wl_shm_buffer_get_data(shm));
                    for (int y = 0; y < h; ++y) {
                        std::memcpy(&s->px[static_cast<size_t>(y) * w], data + static_cast<size_t>(y) * stride, w * 4u);
                    }
                    wl_shm_buffer_end_access(shm);
                    s->w = w;
                    s->h = h;
                    s->opaque = fmt == WL_SHM_FORMAT_XRGB8888;
                    s->mapped = true;
                }
                wl_buffer_send_release(s->buffer);
                wl_list_remove(&s->bufferGone.l.link);
                s->buffer = nullptr;
            } else {
                s->mapped = false;
                s->w = s->h = 0;
                s->px.clear();
            }
            if (s == cursor) {
                hotX -= s->dx;
                hotY -= s->dy;
            }
        }
        s->dx = s->dy = 0;
        if (s->inputSet) {
            s->input = s->pendingInput;
            s->inputSet = false;
        }
        s->frames.insert(s->frames.end(), s->pendingFrames.begin(), s->pendingFrames.end());
        s->pendingFrames.clear();
        damage = true;

        if (XdgSurface* xs = s->xdg) {
            if (!xs->configured) {
                // The initial commit: tell it its size (and where a popup goes).
                if (xs->top) configure(xs->top);
                if (xs->popup) configure(xs->popup);
            } else if (xs->top) {
                Toplevel* t = xs->top;
                if (s->mapped && !t->placed) {
                    mapToplevel(t);
                } else if (!s->mapped && t->placed) {
                    t->placed = false;  // unmapped: configure again on its next map
                    xs->configured = false;
                    if (toplevelOf(kfocus) == t) refocus = true;
                }
            }
        }
    }

    void doRefocus() {
        refocus = false;
        if (Toplevel* t = topWindow()) {
            focusKeyboard(t->xs->surface);
        } else {
            focusKeyboard(nullptr);
        }
        updatePointer();
    }
};

// ---------------------------------------------------------------- requests

namespace {

using Impl = Compositor::Impl;

void destroyResource(wl_client*, wl_resource* r) { wl_resource_destroy(r); }

// ---- wl_region
void regionAdd(wl_client*, wl_resource* r, int32_t x, int32_t y, int32_t w, int32_t h) {
    self<Region>(r)->ops.push_back({{x, y, w, h}, true});
}
void regionSubtract(wl_client*, wl_resource* r, int32_t x, int32_t y, int32_t w, int32_t h) {
    self<Region>(r)->ops.push_back({{x, y, w, h}, false});
}
const struct wl_region_interface regionImpl = {destroyResource, regionAdd, regionSubtract};
void regionGone(wl_resource* r) { delete self<Region>(r); }

// ---- wl_callback (frame)
void callbackGone(wl_resource* r) {
    if (Surface* s = self<Surface>(r)) {
        erase(s->frames, r);
        erase(s->pendingFrames, r);
    }
}

// ---- wl_surface
void bufferDestroyed(wl_listener* l, void*) {
    auto* bl = reinterpret_cast<BufferListener*>(l);
    wl_list_remove(&bl->l.link);
    bl->surface->buffer = nullptr;
}
void surfaceAttach(wl_client*, wl_resource* r, wl_resource* buffer, int32_t x, int32_t y) {
    Surface* s = self<Surface>(r);
    if (s->buffer) {
        wl_list_remove(&s->bufferGone.l.link);
    }
    s->buffer = buffer;
    s->attached = true;
    s->dx = x;
    s->dy = y;
    if (buffer) {
        s->bufferGone.surface = s;
        s->bufferGone.l.notify = bufferDestroyed;
        wl_resource_add_destroy_listener(buffer, &s->bufferGone.l);
    }
}
void surfaceDamage(wl_client*, wl_resource*, int32_t, int32_t, int32_t, int32_t) {}
void surfaceFrame(wl_client* client, wl_resource* r, uint32_t id) {
    Surface* s = self<Surface>(r);
    wl_resource* cb = wl_resource_create(client, &wl_callback_interface, 1, id);
    if (!cb) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(cb, nullptr, s, callbackGone);
    s->pendingFrames.push_back(cb);
}
void surfaceOpaque(wl_client*, wl_resource*, wl_resource*) {}
void surfaceInput(wl_client*, wl_resource* r, wl_resource* region) {
    Surface* s = self<Surface>(r);
    s->inputSet = true;
    s->pendingInput = region ? std::optional<Region>(*self<Region>(region)) : std::nullopt;
}
void surfaceCommit(wl_client*, wl_resource* r) {
    Surface* s = self<Surface>(r);
    s->c->commit(s);
}
void surfaceTransform(wl_client*, wl_resource*, int32_t) {}
void surfaceScale(wl_client*, wl_resource*, int32_t) {}
void surfaceOffset(wl_client*, wl_resource* r, int32_t x, int32_t y) {
    Surface* s = self<Surface>(r);
    s->dx = x;
    s->dy = y;
}
const struct wl_surface_interface surfaceImpl = {destroyResource, surfaceAttach,    surfaceDamage,
                                                 surfaceFrame,    surfaceOpaque,    surfaceInput,
                                                 surfaceCommit,   surfaceTransform, surfaceScale,
                                                 surfaceDamage,   surfaceOffset};

void surfaceGone(wl_resource* r) {
    Surface* s = self<Surface>(r);
    Impl* c = s->c;
    erase(c->surfaces, s);
    if (s->xdg) s->xdg->surface = nullptr;
    if (s->sub) {
        if (s->sub->parent) {
            erase(s->sub->parent->above, s->sub);
            erase(s->sub->parent->below, s->sub);
        }
        s->sub->surface = nullptr;
    }
    for (Subsurface* k : s->above) k->parent = nullptr;
    for (Subsurface* k : s->below) k->parent = nullptr;
    if (c->pfocus == s || c->cursor == s) {
        // Its client's cursor goes with it: the arrow, until a client sets one.
        c->cursor = nullptr;
        c->cursorSet = false;
    }
    if (c->pfocus == s) {
        c->pfocus = nullptr;
        c->refocus = true;  // (updatePointer then enters what is under the pointer)
    }
    if (c->kfocus == s) {
        c->kfocus = nullptr;
        c->refocus = true;
    }
    if (s->buffer) wl_list_remove(&s->bufferGone.l.link);
    std::vector<wl_resource*> cbs = s->frames;
    cbs.insert(cbs.end(), s->pendingFrames.begin(), s->pendingFrames.end());
    s->frames.clear();
    s->pendingFrames.clear();
    for (wl_resource* cb : cbs) {
        wl_resource_set_user_data(cb, nullptr);
        wl_resource_destroy(cb);
    }
    c->damage = true;
    delete s;
}

// ---- wl_compositor
void compositorSurface(wl_client* client, wl_resource* r, uint32_t id) {
    Impl* c = self<Impl>(r);
    wl_resource* res = wl_resource_create(client, &wl_surface_interface, wl_resource_get_version(r), id);
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }
    auto* s = new Surface{};
    s->c = c;
    s->res = res;
    wl_resource_set_implementation(res, &surfaceImpl, s, surfaceGone);
    c->surfaces.push_back(s);
}
void compositorRegion(wl_client* client, wl_resource*, uint32_t id) {
    wl_resource* res = wl_resource_create(client, &wl_region_interface, 1, id);
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(res, &regionImpl, new Region, regionGone);
}
const struct wl_compositor_interface compositorImpl = {compositorSurface, compositorRegion};
void bindCompositor(wl_client* client, void* data, uint32_t version, uint32_t id) {
    wl_resource* r = wl_resource_create(client, &wl_compositor_interface, std::min(version, 5u), id);
    wl_resource_set_implementation(r, &compositorImpl, data, nullptr);
}

// ---- wl_subcompositor
void subPosition(wl_client*, wl_resource* r, int32_t x, int32_t y) {
    Subsurface* k = self<Subsurface>(r);
    k->x = x;
    k->y = y;
    if (k->surface) k->surface->c->damage = true;
}
void subPlace(wl_resource* r, wl_resource* siblingRes, bool above) {
    Subsurface* k = self<Subsurface>(r);
    Surface* p = k->parent;
    if (!p) return;
    Surface* sib = self<Surface>(siblingRes);
    erase(p->above, k);
    erase(p->below, k);
    if (sib == p) {
        if (above) p->above.insert(p->above.begin(), k);
        else p->below.push_back(k);
        return;
    }
    for (auto* list : {&p->above, &p->below}) {
        for (size_t i = 0; i < list->size(); ++i) {
            if ((*list)[i]->surface == sib) {
                list->insert(list->begin() + i + (above ? 1 : 0), k);
                return;
            }
        }
    }
    p->above.push_back(k);
}
void subAbove(wl_client*, wl_resource* r, wl_resource* sib) { subPlace(r, sib, true); }
void subBelow(wl_client*, wl_resource* r, wl_resource* sib) { subPlace(r, sib, false); }
void subSync(wl_client*, wl_resource*) {}
const struct wl_subsurface_interface subsurfaceImpl = {destroyResource, subPosition, subAbove,
                                                       subBelow,        subSync,     subSync};
void subsurfaceGone(wl_resource* r) {
    Subsurface* k = self<Subsurface>(r);
    if (k->parent) {
        erase(k->parent->above, k);
        erase(k->parent->below, k);
        k->parent->c->damage = true;
    }
    if (k->surface) k->surface->sub = nullptr;
    delete k;
}
void getSubsurface(wl_client* client, wl_resource*, uint32_t id, wl_resource* surfaceRes, wl_resource* parentRes) {
    wl_resource* res = wl_resource_create(client, &wl_subsurface_interface, 1, id);
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }
    auto* k = new Subsurface;
    k->res = res;
    k->surface = self<Surface>(surfaceRes);
    k->parent = self<Surface>(parentRes);
    k->surface->sub = k;
    k->parent->above.push_back(k);
    wl_resource_set_implementation(res, &subsurfaceImpl, k, subsurfaceGone);
}
const struct wl_subcompositor_interface subcompositorImpl = {destroyResource, getSubsurface};
void bindSubcompositor(wl_client* client, void* data, uint32_t, uint32_t id) {
    wl_resource* r = wl_resource_create(client, &wl_subcompositor_interface, 1, id);
    wl_resource_set_implementation(r, &subcompositorImpl, data, nullptr);
}

// ---- wl_seat
void pointerCursor(wl_client* client, wl_resource* r, uint32_t, wl_resource* surfaceRes, int32_t hx, int32_t hy) {
    Impl* c = self<Impl>(r);
    if (!c->pfocus || wl_resource_get_client(c->pfocus->res) != client) return;
    c->cursor = surfaceRes ? self<Surface>(surfaceRes) : nullptr;
    c->cursorSet = true;
    c->hotX = hx;
    c->hotY = hy;
    c->damage = true;
}
const struct wl_pointer_interface pointerImpl = {pointerCursor, destroyResource};
void pointerGone(wl_resource* r) { erase(self<Impl>(r)->pointers, r); }
const struct wl_keyboard_interface keyboardImpl = {destroyResource};
void keyboardGone(wl_resource* r) { erase(self<Impl>(r)->keyboards, r); }
const struct wl_touch_interface touchImpl = {destroyResource};

void seatPointer(wl_client* client, wl_resource* r, uint32_t id) {
    Impl* c = self<Impl>(r);
    wl_resource* p = wl_resource_create(client, &wl_pointer_interface, wl_resource_get_version(r), id);
    wl_resource_set_implementation(p, &pointerImpl, c, pointerGone);
    c->pointers.push_back(p);
    if (c->pfocus && wl_resource_get_client(c->pfocus->res) == client) {
        c->pfocus = nullptr;  // enter again, with this pointer too
        c->updatePointer();
    }
}
void seatKeyboard(wl_client* client, wl_resource* r, uint32_t id) {
    Impl* c = self<Impl>(r);
    wl_resource* k = wl_resource_create(client, &wl_keyboard_interface, wl_resource_get_version(r), id);
    wl_resource_set_implementation(k, &keyboardImpl, c, keyboardGone);
    c->keyboards.push_back(k);
    int fd = memfd_create("m65xdisplay-keymap", MFD_CLOEXEC);
    if (fd >= 0) {
        size_t size = c->keymapText.size() + 1;
        if (::write(fd, c->keymapText.c_str(), size) == static_cast<ssize_t>(size)) {
            wl_keyboard_send_keymap(k, WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1, fd, static_cast<uint32_t>(size));
        }
        ::close(fd);
    }
    if (wl_resource_get_version(k) >= WL_KEYBOARD_REPEAT_INFO_SINCE_VERSION) {
        wl_keyboard_send_repeat_info(k, 0, 0);  // the MEGA65 repeats keys itself
    }
    if (c->kfocus && wl_resource_get_client(c->kfocus->res) == client) {
        wl_array keys;
        wl_array_init(&keys);
        wl_keyboard_send_enter(k, c->serial(), c->kfocus->res, &keys);
        wl_array_release(&keys);
    }
}
void seatTouch(wl_client* client, wl_resource* r, uint32_t id) {
    wl_resource* t = wl_resource_create(client, &wl_touch_interface, wl_resource_get_version(r), id);
    wl_resource_set_implementation(t, &touchImpl, nullptr, nullptr);
}
const struct wl_seat_interface seatImpl = {seatPointer, seatKeyboard, seatTouch, destroyResource};
void bindSeat(wl_client* client, void* data, uint32_t version, uint32_t id) {
    wl_resource* r = wl_resource_create(client, &wl_seat_interface, std::min(version, 7u), id);
    wl_resource_set_implementation(r, &seatImpl, data, nullptr);
    wl_seat_send_capabilities(r, WL_SEAT_CAPABILITY_POINTER | WL_SEAT_CAPABILITY_KEYBOARD);
    if (wl_resource_get_version(r) >= WL_SEAT_NAME_SINCE_VERSION) wl_seat_send_name(r, "MEGA65");
}

// ---- wl_output
const struct wl_output_interface outputImpl = {destroyResource};
void bindOutput(wl_client* client, void* data, uint32_t version, uint32_t id) {
    Impl* c = static_cast<Impl*>(data);
    wl_resource* r = wl_resource_create(client, &wl_output_interface, std::min(version, 4u), id);
    wl_resource_set_implementation(r, &outputImpl, data, nullptr);
    wl_output_send_geometry(r, 0, 0, 163, 102, WL_OUTPUT_SUBPIXEL_UNKNOWN, "MEGA65", "m65xdisplay",
                            WL_OUTPUT_TRANSFORM_NORMAL);
    wl_output_send_mode(r, WL_OUTPUT_MODE_CURRENT | WL_OUTPUT_MODE_PREFERRED, c->W, c->H, 60000);
    int v = wl_resource_get_version(r);
    if (v >= WL_OUTPUT_SCALE_SINCE_VERSION) wl_output_send_scale(r, 1);
    if (v >= WL_OUTPUT_NAME_SINCE_VERSION) {
        wl_output_send_name(r, "MEGA65-1");
        wl_output_send_description(r, "MEGA65 over Ethernet, 640x400");
    }
    if (v >= WL_OUTPUT_DONE_SINCE_VERSION) wl_output_send_done(r);
}

// ---- wl_data_device_manager (no clipboard: the requests do nothing)
void sourceOffer(wl_client*, wl_resource*, const char*) {}
void sourceActions(wl_client*, wl_resource*, uint32_t) {}
const struct wl_data_source_interface sourceImpl = {sourceOffer, destroyResource, sourceActions};
void deviceDrag(wl_client*, wl_resource*, wl_resource*, wl_resource*, wl_resource*, uint32_t) {}
void deviceSelection(wl_client*, wl_resource*, wl_resource*, uint32_t) {}
const struct wl_data_device_interface deviceImpl = {deviceDrag, deviceSelection, destroyResource};
void createSource(wl_client* client, wl_resource* r, uint32_t id) {
    wl_resource* s = wl_resource_create(client, &wl_data_source_interface, wl_resource_get_version(r), id);
    wl_resource_set_implementation(s, &sourceImpl, nullptr, nullptr);
}
void getDevice(wl_client* client, wl_resource* r, uint32_t id, wl_resource*) {
    wl_resource* d = wl_resource_create(client, &wl_data_device_interface, wl_resource_get_version(r), id);
    wl_resource_set_implementation(d, &deviceImpl, nullptr, nullptr);
}
const struct wl_data_device_manager_interface dataImpl = {createSource, getDevice};
void bindData(wl_client* client, void*, uint32_t version, uint32_t id) {
    wl_resource* r = wl_resource_create(client, &wl_data_device_manager_interface, std::min(version, 3u), id);
    wl_resource_set_implementation(r, &dataImpl, nullptr, nullptr);
}

// ---- xdg_positioner
void posSize(wl_client*, wl_resource* r, int32_t w, int32_t h) {
    self<Positioner>(r)->w = w;
    self<Positioner>(r)->h = h;
}
void posAnchorRect(wl_client*, wl_resource* r, int32_t x, int32_t y, int32_t w, int32_t h) {
    self<Positioner>(r)->anchor = {x, y, w, h};
}
void posAnchor(wl_client*, wl_resource* r, uint32_t a) { self<Positioner>(r)->anchorEdge = a; }
void posGravity(wl_client*, wl_resource* r, uint32_t g) { self<Positioner>(r)->gravity = g; }
void posAdjust(wl_client*, wl_resource*, uint32_t) {}
void posOffset(wl_client*, wl_resource* r, int32_t x, int32_t y) {
    self<Positioner>(r)->ox = x;
    self<Positioner>(r)->oy = y;
}
void posReactive(wl_client*, wl_resource*) {}
void posParentSize(wl_client*, wl_resource*, int32_t, int32_t) {}
void posParentConfigure(wl_client*, wl_resource*, uint32_t) {}
const struct xdg_positioner_interface positionerImpl = {destroyResource, posSize,     posAnchorRect, posAnchor,
                                                        posGravity,      posAdjust,   posOffset,     posReactive,
                                                        posParentSize,   posParentConfigure};
void positionerGone(wl_resource* r) { delete self<Positioner>(r); }

// ---- xdg_toplevel
void topParent(wl_client*, wl_resource*, wl_resource*) {}
void topTitle(wl_client*, wl_resource*, const char*) {}
void topAppId(wl_client*, wl_resource*, const char*) {}
void topMenu(wl_client*, wl_resource*, wl_resource*, uint32_t, int32_t, int32_t) {}
void topMove(wl_client*, wl_resource* r, wl_resource*, uint32_t) {
    Toplevel* t = self<Toplevel>(r);
    if (!t->xs) return;
    Impl* c = t->xs->c;
    if (c->leftDown && !t->maximized) {
        c->moving = t;
        c->grabDx = c->px - t->x;
        c->grabDy = c->py - t->y;
        // The grab is ours now: the client sees the pointer leave (so it
        // forgets the button it saw pressed, whose release it won't get),
        // and enter again when the button is released.
        uint32_t ser = c->serial();
        c->forClient(c->pointers, c->pfocus, [&](wl_resource* p) {
            wl_pointer_send_leave(p, ser, c->pfocus->res);
            if (wl_resource_get_version(p) >= WL_POINTER_FRAME_SINCE_VERSION) wl_pointer_send_frame(p);
        });
        c->pfocus = nullptr;
        c->cursor = nullptr;
        c->cursorSet = false;
    }
}
void topResize(wl_client*, wl_resource*, wl_resource*, uint32_t, uint32_t) {}
void topSize(wl_client*, wl_resource*, int32_t, int32_t) {}
void topMaximize(wl_client*, wl_resource* r) {
    Toplevel* t = self<Toplevel>(r);
    if (!t->xs || t->maximized) return;
    t->savedX = t->x;
    t->savedY = t->y;
    t->maximized = true;
    t->x = t->y = 0;
    t->cw = t->xs->c->W;
    t->ch = t->xs->c->H;
    t->xs->c->configure(t);
}
void topUnmaximize(wl_client*, wl_resource* r) {
    Toplevel* t = self<Toplevel>(r);
    if (!t->xs || !t->maximized) return;
    t->maximized = false;
    t->x = t->savedX;
    t->y = t->savedY;
    t->cw = t->ch = 0;
    t->xs->c->configure(t);
}
void topFullscreen(wl_client* cl, wl_resource* r, wl_resource*) { topMaximize(cl, r); }
void topMinimize(wl_client*, wl_resource*) {}
const struct xdg_toplevel_interface toplevelImpl = {destroyResource, topParent,     topTitle,      topAppId,
                                                    topMenu,         topMove,       topResize,     topSize,
                                                    topSize,         topMaximize,   topUnmaximize, topFullscreen,
                                                    topUnmaximize,   topMinimize};
void toplevelGone(wl_resource* r) {
    Toplevel* t = self<Toplevel>(r);
    if (t->xs) {
        Impl* c = t->xs->c;
        erase(c->windows, t);
        if (c->moving == t) c->moving = nullptr;
        if (c->toplevelOf(c->kfocus) == t) {
            c->refocus = true;
        }
        c->damage = true;
        t->xs->top = nullptr;
    }
    delete t;
}

// ---- xdg_popup
void popupGrab(wl_client*, wl_resource* r, wl_resource*, uint32_t) {
    Popup* p = self<Popup>(r);
    if (p->xs && p->xs->surface) p->xs->c->focusKeyboard(p->xs->surface);
}
void popupReposition(wl_client*, wl_resource* r, wl_resource* posRes, uint32_t token) {
    Popup* p = self<Popup>(r);
    p->pos = *self<Positioner>(posRes);
    if (!p->xs) return;
    p->xs->c->placePopup(p);
    xdg_popup_send_repositioned(r, token);
    p->xs->c->configure(p);
}
const struct xdg_popup_interface popupImpl = {destroyResource, popupGrab, popupReposition};
void popupGone(wl_resource* r) {
    Popup* p = self<Popup>(r);
    if (p->xs) {
        Impl* c = p->xs->c;
        erase(c->popups, p);
        for (Popup* o : c->popups) {
            if (o->parent == p->xs) o->parent = nullptr;
        }
        if (c->kfocus && c->root(c->kfocus) == p->xs->surface) {
            c->refocus = true;
        }
        c->damage = true;
        p->xs->popup = nullptr;
    }
    delete p;
}

// ---- xdg_surface
void xsToplevel(wl_client* client, wl_resource* r, uint32_t id) {
    XdgSurface* xs = self<XdgSurface>(r);
    wl_resource* res = wl_resource_create(client, &xdg_toplevel_interface, wl_resource_get_version(r), id);
    auto* t = new Toplevel;
    t->res = res;
    t->xs = xs;
    xs->top = t;
    wl_resource_set_implementation(res, &toplevelImpl, t, toplevelGone);
    xs->c->windows.push_back(t);
}
void xsPopup(wl_client* client, wl_resource* r, uint32_t id, wl_resource* parentRes, wl_resource* posRes) {
    XdgSurface* xs = self<XdgSurface>(r);
    wl_resource* res = wl_resource_create(client, &xdg_popup_interface, wl_resource_get_version(r), id);
    auto* p = new Popup;
    p->res = res;
    p->xs = xs;
    p->parent = parentRes ? self<XdgSurface>(parentRes) : nullptr;
    p->pos = *self<Positioner>(posRes);
    xs->popup = p;
    wl_resource_set_implementation(res, &popupImpl, p, popupGone);
    xs->c->placePopup(p);
    xs->c->popups.push_back(p);
}
void xsGeometry(wl_client*, wl_resource* r, int32_t x, int32_t y, int32_t w, int32_t h) {
    XdgSurface* xs = self<XdgSurface>(r);
    xs->geomSet = true;
    xs->geom = {x, y, w, h};
    xs->c->damage = true;
}
void xsAck(wl_client*, wl_resource*, uint32_t) {}
const struct xdg_surface_interface xdgSurfaceImpl = {destroyResource, xsToplevel, xsPopup, xsGeometry, xsAck};
void xdgSurfaceGone(wl_resource* r) {
    XdgSurface* xs = self<XdgSurface>(r);
    if (xs->surface) xs->surface->xdg = nullptr;
    if (xs->top) {
        erase(xs->c->windows, xs->top);
        if (xs->c->moving == xs->top) xs->c->moving = nullptr;
        xs->top->xs = nullptr;
    }
    if (xs->popup) {
        erase(xs->c->popups, xs->popup);
        xs->popup->xs = nullptr;
    }
    for (Popup* o : xs->c->popups) {
        if (o->parent == xs) o->parent = nullptr;
    }
    xs->c->refocus = true;
    xs->c->damage = true;
    delete xs;
}

// ---- xdg_wm_base
void wmPositioner(wl_client* client, wl_resource* r, uint32_t id) {
    wl_resource* res = wl_resource_create(client, &xdg_positioner_interface, wl_resource_get_version(r), id);
    wl_resource_set_implementation(res, &positionerImpl, new Positioner, positionerGone);
}
void wmXdgSurface(wl_client* client, wl_resource* r, uint32_t id, wl_resource* surfaceRes) {
    Impl* c = self<Impl>(r);
    wl_resource* res = wl_resource_create(client, &xdg_surface_interface, wl_resource_get_version(r), id);
    auto* xs = new XdgSurface;
    xs->c = c;
    xs->res = res;
    xs->surface = self<Surface>(surfaceRes);
    xs->surface->xdg = xs;
    wl_resource_set_implementation(res, &xdgSurfaceImpl, xs, xdgSurfaceGone);
}
void wmPong(wl_client*, wl_resource*, uint32_t) {}
const struct xdg_wm_base_interface wmImpl = {destroyResource, wmPositioner, wmXdgSurface, wmPong};
void bindWm(wl_client* client, void* data, uint32_t version, uint32_t id) {
    wl_resource* r = wl_resource_create(client, &xdg_wm_base_interface, std::min(version, 5u), id);
    wl_resource_set_implementation(r, &wmImpl, data, nullptr);
}

} // namespace

// ---------------------------------------------------------------- Compositor

Compositor::Compositor(int width, int height) : impl_(std::make_unique<Impl>()) {
    Impl& c = *impl_;
    c.W = width;
    c.H = height;
    c.px = width / 2;
    c.py = height / 2;

    c.xkb = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    xkb_rule_names names{"evdev", "pc105", "us", "", ""};
    c.keymap = c.xkb ? xkb_keymap_new_from_names(c.xkb, &names, XKB_KEYMAP_COMPILE_NO_FLAGS) : nullptr;
    if (!c.keymap) {
        throw std::runtime_error("cannot make a US keymap (xkbcommon)");
    }
    char* text = xkb_keymap_get_as_string(c.keymap, XKB_KEYMAP_FORMAT_TEXT_V1);
    c.keymapText = text;
    std::free(text);
    c.shiftMask = 1u << xkb_keymap_mod_get_index(c.keymap, XKB_MOD_NAME_SHIFT);
    c.ctrlMask = 1u << xkb_keymap_mod_get_index(c.keymap, XKB_MOD_NAME_CTRL);
    for (int level = 0; level < 2; ++level) {  // unshifted first
        for (xkb_keycode_t kc = xkb_keymap_min_keycode(c.keymap); kc <= xkb_keymap_max_keycode(c.keymap); ++kc) {
            const xkb_keysym_t* syms;
            int n = xkb_keymap_key_get_syms_by_level(c.keymap, kc, 0, level, &syms);
            for (int i = 0; i < n; ++i) c.keyOf.emplace(syms[i], std::make_pair(kc, level));
        }
    }

    c.dpy = wl_display_create();
    if (!c.dpy) {
        throw std::runtime_error("wl_display_create failed");
    }
    for (int n = 0; n < 32 && c.socket.empty(); ++n) {
        std::string name = "m65-" + std::to_string(n);
        if (wl_display_add_socket(c.dpy, name.c_str()) == 0) {
            c.socket = name;
        }
    }
    if (c.socket.empty()) {
        throw std::runtime_error("no free Wayland socket (is XDG_RUNTIME_DIR set?)");
    }
    c.loop = wl_display_get_event_loop(c.dpy);
    wl_display_init_shm(c.dpy);
    wl_global_create(c.dpy, &wl_compositor_interface, 5, &c, bindCompositor);
    wl_global_create(c.dpy, &wl_subcompositor_interface, 1, &c, bindSubcompositor);
    wl_global_create(c.dpy, &wl_seat_interface, 7, &c, bindSeat);
    wl_global_create(c.dpy, &wl_output_interface, 4, &c, bindOutput);
    wl_global_create(c.dpy, &wl_data_device_manager_interface, 3, &c, bindData);
    wl_global_create(c.dpy, &xdg_wm_base_interface, 5, &c, bindWm);
}

Compositor::~Compositor() {
    Impl& c = *impl_;
    if (c.dpy) {
        wl_display_destroy_clients(c.dpy);
        wl_display_destroy(c.dpy);
    }
    if (c.keymap) xkb_keymap_unref(c.keymap);
    if (c.xkb) xkb_context_unref(c.xkb);
}

const std::string& Compositor::socketName() const { return impl_->socket; }

void Compositor::dispatch(int timeoutMs) {
    Impl& c = *impl_;
    wl_event_loop_dispatch(c.loop, timeoutMs);
    if (c.refocus) {
        c.doRefocus();
    }
    wl_display_flush_clients(c.dpy);
}

bool Compositor::damaged() const { return impl_->damage; }

bool Compositor::wantsFrame() const {
    for (Surface* s : impl_->surfaces) {
        if (!s->frames.empty()) return true;
    }
    return false;
}

void Compositor::render(std::vector<uint32_t>& out, bool clearDamage) {
    Impl& c = *impl_;
    out.assign(static_cast<size_t>(c.W) * c.H, 0x2D3A4A);  // the desktop
    for (Toplevel* t : c.windows) {
        int ox, oy;
        if (c.showing(t) && c.origin(t->xs, ox, oy)) c.drawTree(out, t->xs->surface, ox, oy);
    }
    for (Popup* p : c.popups) {
        int ox, oy;
        if (p->xs && p->xs->surface && p->xs->surface->mapped && c.origin(p->xs, ox, oy)) {
            c.drawTree(out, p->xs->surface, ox, oy);
        }
    }
    // The pointer: the client's cursor, or an arrow.
    if (c.cursorSet) {
        if (c.cursor && c.cursor->mapped) c.drawTree(out, c.cursor, c.px - c.hotX, c.py - c.hotY);
    } else {
        for (int y = 0; y < 19; ++y) {
            for (int x = 0; ARROW[y][x]; ++x) {
                int X = c.px + x, Y = c.py + y;
                if (X >= c.W || Y >= c.H || ARROW[y][x] == ' ') continue;
                out[static_cast<size_t>(Y) * c.W + X] = ARROW[y][x] == 'X' ? 0x000000 : 0xFFFFFF;
            }
        }
    }
    if (clearDamage) c.damage = false;
}

void Compositor::frameDone() {
    Impl& c = *impl_;
    uint32_t t = c.now();
    for (Surface* s : c.surfaces) {
        std::vector<wl_resource*> cbs;
        cbs.swap(s->frames);
        for (wl_resource* cb : cbs) {
            wl_resource_set_user_data(cb, nullptr);
            wl_callback_send_done(cb, t);
            wl_resource_destroy(cb);
        }
    }
    wl_display_flush_clients(c.dpy);
}

size_t Compositor::windows() const {
    size_t n = 0;
    for (Toplevel* t : impl_->windows) n += impl_->showing(t);
    return n;
}

void Compositor::key(uint32_t keysym, bool ctrl) {
    Impl& c = *impl_;
    auto it = c.keyOf.find(keysym);
    if (it == c.keyOf.end() || !c.kfocus) {
        return;
    }
    uint32_t kc = it->second.first, mods = (it->second.second ? c.shiftMask : 0) | (ctrl ? c.ctrlMask : 0);
    uint32_t t = c.now();
    c.forClient(c.keyboards, c.kfocus, [&](wl_resource* k) {
        if (mods) wl_keyboard_send_modifiers(k, c.serial(), mods, 0, 0, 0);
        wl_keyboard_send_key(k, c.serial(), t, kc - 8, WL_KEYBOARD_KEY_STATE_PRESSED);
        wl_keyboard_send_key(k, c.serial(), t, kc - 8, WL_KEYBOARD_KEY_STATE_RELEASED);
        if (mods) wl_keyboard_send_modifiers(k, c.serial(), 0, 0, 0, 0);
    });
    wl_display_flush_clients(c.dpy);
}

void Compositor::pointer(int x, int y) {
    Impl& c = *impl_;
    c.px = std::clamp(x, 0, c.W - 1);
    c.py = std::clamp(y, 0, c.H - 1);
    c.updatePointer();
    wl_display_flush_clients(c.dpy);
}

void Compositor::button(uint32_t code, bool down) {
    Impl& c = *impl_;
    if (code == BTN_LEFT_CODE) c.leftDown = down;
    if (c.moving) {
        if (!down && code == BTN_LEFT_CODE) {
            c.moving = nullptr;
            c.updatePointer();
            wl_display_flush_clients(c.dpy);
        }
        return;
    }
    if (down) {
        int sx, sy;
        Surface* s = c.surfaceAt(c.px, c.py, sx, sy);
        if (!c.popups.empty() && !c.inPopup(s)) {
            c.dismissPopups();
        }
        if (s && !c.inPopup(s)) {
            if (Toplevel* t = c.toplevelOf(s)) {
                c.raise(t);
                c.focusKeyboard(t->xs->surface);
            }
        }
    }
    uint32_t ser = c.serial(), t = c.now();
    c.forClient(c.pointers, c.pfocus, [&](wl_resource* p) {
        wl_pointer_send_button(p, ser, t, code, down ? WL_POINTER_BUTTON_STATE_PRESSED : WL_POINTER_BUTTON_STATE_RELEASED);
        if (wl_resource_get_version(p) >= WL_POINTER_FRAME_SINCE_VERSION) wl_pointer_send_frame(p);
    });
    wl_display_flush_clients(c.dpy);
}

} // namespace m65display::x
