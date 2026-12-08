// m65xdisplay — a MEGA65 as an X display.
//
// Runs an X server on :N (Xvfb, or Xephyr when there is no Xvfb), listening
// on TCP port 6000+N too, and mirrors its screen to the MEGA65 through the
// innards library: DAMAGE says when something changed, the screen is read
// with MIT-SHM, quantized to the MEGA65's palette and sent as tiles (see
// display.hpp). The MEGA65's keyboard and mouse come back in every reply and
// go to the X server through XTEST.
//
//   m65xdisplay [options] [-- client args...]
//   DISPLAY=:N xeyes        (or DISPLAY=localhost:N from elsewhere)

#include <X11/Xlib.h>
#include <X11/XKBlib.h>
#include <X11/Xutil.h>
#include <X11/extensions/XShm.h>
#include <X11/extensions/XTest.h>
#include <X11/extensions/Xdamage.h>
#include <X11/extensions/Xfixes.h>
#include <X11/keysym.h>
#include <signal.h>
#include <sys/ipc.h>
#include <sys/shm.h>
#include <sys/wait.h>
#include <unistd.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

#include "display.hpp"

using namespace innards;
using innards::x::InputReport;
using M65Display = innards::x::Display;

namespace {

volatile sig_atomic_t stopping = 0;
void onSignal(int) { stopping = 1; }

struct Config {
    std::string target;
    int display = -1;  // -1: the first free one
    std::string server = "auto";  // auto, xvfb, xephyr, none
    int mousePort = 1;
    bool dither = false;
    int fps = 30;
    bool pattern = false;
    bool verbose = false;
    std::vector<std::string> client;
};

void usage() {
    std::fputs(
        "usage: m65xdisplay [options] [-- client [args...]]\n"
        "  -t addr%if       the MEGA65 (default: $M65_TARGET, else discovered)\n"
        "  -d N             X display number (default: the first free one from 1;\n"
        "                   DISPLAY=:N, TCP port 6000+N)\n"
        "  --server S       auto (Xvfb, else Xephyr), xvfb, xephyr, or none (mirror a\n"
        "                   server already running on :N; needs -d)\n"
        "  --mouse-port P   1 or 2: where a 1351 mouse is (default 1)\n"
        "  --dither         ordered dithering (smoother gradients, more tiles)\n"
        "  --fps N          most frames a second (default 30)\n"
        "  --pattern        no X: show a test pattern and print the input\n"
        "  -v               log what is sent\n"
        "  -- client ...    start this X client on the display\n",
        stderr);
}

std::string findProgram(const std::string& name) {
    const char* path = std::getenv("PATH");
    std::string p = path ? path : "/usr/bin:/bin";
    size_t start = 0;
    while (start <= p.size()) {
        size_t end = p.find(':', start);
        std::string dir = p.substr(start, end == std::string::npos ? std::string::npos : end - start);
        std::string full = dir + "/" + name;
        if (::access(full.c_str(), X_OK) == 0) {
            return full;
        }
        if (end == std::string::npos) {
            break;
        }
        start = end + 1;
    }
    return "";
}

/** True if nothing holds X display n (no socket, no lock file). */
bool displayFree(int n) {
    std::string sock = "/tmp/.X11-unix/X" + std::to_string(n), lock = "/tmp/.X" + std::to_string(n) + "-lock";
    return ::access(sock.c_str(), F_OK) != 0 && ::access(lock.c_str(), F_OK) != 0;
}

pid_t spawn(const std::vector<std::string>& argv, const std::string& display = "") {
    pid_t pid = ::fork();
    if (pid == 0) {
        if (!display.empty()) {
            ::setenv("DISPLAY", display.c_str(), 1);
        }
        std::vector<char*> args;
        for (auto& a : argv) {
            args.push_back(const_cast<char*>(a.c_str()));
        }
        args.push_back(nullptr);
        ::execvp(args[0], args.data());
        std::perror(args[0]);
        ::_exit(127);
    }
    return pid;
}

// ---------------------------------------------------------------- input

/** The X keysym for a MEGA65 $D610 code (0: none). */
KeySym keysymFor(uint8_t code) {
    switch (code) {
    case 0x0D: return XK_Return;
    case 0x14: return XK_BackSpace;
    case 0x1B: return XK_Escape;
    case 0x09: return XK_Tab;
    case 0x1D: return XK_Right;
    case 0x9D: return XK_Left;
    case 0x11: return XK_Down;
    case 0x91: return XK_Up;
    case 0x13: return XK_Home;
    case 0x93: return XK_End;  // CLR
    case 0x94: return XK_Insert;
    case 0x03: return XK_Pause;  // RUN/STOP
    default: break;
    }
    if (code >= 0xF1 && code <= 0xFE) {
        return XK_F1 + (code - 0xF1);
    }
    if (code >= 0x20 && code < 0x7F) {
        return code;  // Latin-1 keysyms are the ASCII codes
    }
    return 0;
}

class InputBridge {
public:
    InputBridge(::Display* dpy, int mousePort) : dpy_(dpy), port_(mousePort) {}

    void handle(const InputReport& in) {
        for (uint8_t k : in.keys) {
            if (k) {
                key(k, in.modifiers);
            }
        }
        mouse(in);
    }

private:
    void key(uint8_t code, uint8_t mods) {
        bool ctrl = mods & 0x04;
        KeySym ks;
        if (code >= 1 && code <= 26 && code != 0x09 && code != 0x0D && code != 0x03 && code != 0x11 &&
            code != 0x13 && code != 0x14 && code != 0x1D) {
            ks = 'a' + code - 1;  // CTRL+letter
            ctrl = true;
        } else {
            ks = keysymFor(code);
        }
        if (!ks) {
            return;
        }
        ::KeyCode kc = XKeysymToKeycode(dpy_, ks);
        if (!kc) {
            return;
        }
        bool shift = XkbKeycodeToKeysym(dpy_, kc, 0, 0) != ks && XkbKeycodeToKeysym(dpy_, kc, 0, 1) == ks;
        ::KeyCode shiftKc = XKeysymToKeycode(dpy_, XK_Shift_L);
        ::KeyCode ctrlKc = XKeysymToKeycode(dpy_, XK_Control_L);
        if (ctrl) XTestFakeKeyEvent(dpy_, ctrlKc, True, 0);
        if (shift) XTestFakeKeyEvent(dpy_, shiftKc, True, 0);
        XTestFakeKeyEvent(dpy_, kc, True, 0);
        XTestFakeKeyEvent(dpy_, kc, False, 0);
        if (shift) XTestFakeKeyEvent(dpy_, shiftKc, False, 0);
        if (ctrl) XTestFakeKeyEvent(dpy_, ctrlKc, False, 0);
        XFlush(dpy_);
    }

    void mouse(const InputReport& in) {
        // A 1351 counts position in pot bits 1-6, wrapping every 64.
        int px = (in.potX >> 1) & 0x3F, py = (in.potY >> 1) & 0x3F;
        if (in.potX == 0xFF && in.potY == 0xFF) {
            return;  // nothing in the port
        }
        if (havePots_) {
            int dx = ((px - lastX_ + 32) & 63) - 32;
            int dy = ((py - lastY_ + 32) & 63) - 32;
            if (dx || dy) {
                x_ = std::clamp(x_ + dx * 2, 0, M65Display::WIDTH - 1);
                y_ = std::clamp(y_ - dy * 2, 0, M65Display::HEIGHT - 1);
                XTestFakeMotionEvent(dpy_, -1, x_, y_, 0);
            }
        }
        havePots_ = true;
        lastX_ = px;
        lastY_ = py;
        uint8_t lines = port_ == 2 ? in.cia1A : in.cia1B;
        bool left = !(lines & 0x10), right = !(lines & 0x01);
        if (left != left_) XTestFakeButtonEvent(dpy_, 1, left, 0);
        if (right != right_) XTestFakeButtonEvent(dpy_, 3, right, 0);
        left_ = left;
        right_ = right;
        XFlush(dpy_);
    }

    ::Display* dpy_;
    int port_;
    bool havePots_ = false;
    int lastX_ = 0, lastY_ = 0;
    int x_ = M65Display::WIDTH / 2, y_ = M65Display::HEIGHT / 2;
    bool left_ = false, right_ = false;
};

// ---------------------------------------------------------------- screen

class ScreenSource {
public:
    explicit ScreenSource(::Display* dpy) : dpy_(dpy) {
        root_ = DefaultRootWindow(dpy);
        int evBase, errBase, major, minor;
        if (!XDamageQueryExtension(dpy, &damageEvent_, &errBase)) {
            throw Error("the X server has no DAMAGE extension");
        }
        if (!XFixesQueryExtension(dpy, &fixesEvent_, &errBase)) {
            throw Error("the X server has no XFIXES extension");
        }
        if (!XTestQueryExtension(dpy, &evBase, &errBase, &major, &minor)) {
            throw Error("the X server has no XTEST extension");
        }
        damage_ = XDamageCreate(dpy, root_, XDamageReportNonEmpty);
        XFixesSelectCursorInput(dpy, root_, XFixesDisplayCursorNotifyMask);
        XWindowAttributes a;
        XGetWindowAttributes(dpy, root_, &a);
        if (a.width < M65Display::WIDTH || a.height < M65Display::HEIGHT) {
            throw Error("the X screen is smaller than 640x400");
        }
        shm_ = XShmQueryExtension(dpy);
        if (shm_) {
            image_ = XShmCreateImage(dpy, DefaultVisual(dpy, 0), DefaultDepth(dpy, 0), ZPixmap, nullptr, &info_,
                                     M65Display::WIDTH, M65Display::HEIGHT);
            info_.shmid = shmget(IPC_PRIVATE, image_->bytes_per_line * image_->height, IPC_CREAT | 0600);
            info_.shmaddr = image_->data = static_cast<char*>(shmat(info_.shmid, nullptr, 0));
            info_.readOnly = False;
            XShmAttach(dpy, &info_);
            XSync(dpy, False);
            shmctl(info_.shmid, IPC_RMID, nullptr);
        }
        pixels_.resize(M65Display::WIDTH * M65Display::HEIGHT);
    }

    ~ScreenSource() {
        if (shm_ && image_) {
            XShmDetach(dpy_, &info_);
            XDestroyImage(image_);
            shmdt(info_.shmaddr);
        }
    }

    /** Take the X events; true if the picture may have changed. */
    bool events() {
        bool changed = false;
        while (XPending(dpy_)) {
            XEvent e;
            XNextEvent(dpy_, &e);
            if (e.type == damageEvent_ + XDamageNotify) {
                changed = true;
            } else if (e.type == fixesEvent_ + XFixesDisplayCursorNotify) {
                changed = true;
            }
        }
        if (changed) {
            XDamageSubtract(dpy_, damage_, None, None);
        }
        // The pointer moves without damage.
        Window r, c;
        int rx, ry, wx, wy;
        unsigned m;
        if (XQueryPointer(dpy_, root_, &r, &c, &rx, &ry, &wx, &wy, &m) && (rx != px_ || ry != py_)) {
            px_ = rx;
            py_ = ry;
            changed = true;
        }
        return changed;
    }

    /** The screen as 0x00RRGGBB, with the pointer drawn in. */
    const uint32_t* grab() {
        const int W = M65Display::WIDTH, H = M65Display::HEIGHT;
        XImage* img = image_;
        if (shm_) {
            XShmGetImage(dpy_, root_, image_, 0, 0, AllPlanes);
        } else {
            img = XGetImage(dpy_, root_, 0, 0, W, H, AllPlanes, ZPixmap);
        }
        for (int y = 0; y < H; ++y) {
            if (img->bits_per_pixel == 32) {
                std::memcpy(&pixels_[y * W], img->data + y * img->bytes_per_line, W * 4);
                for (int x = 0; x < W; ++x) {
                    pixels_[y * W + x] &= 0xFFFFFF;
                }
            } else {
                for (int x = 0; x < W; ++x) {
                    pixels_[y * W + x] = XGetPixel(img, x, y) & 0xFFFFFF;
                }
            }
        }
        if (!shm_) {
            XDestroyImage(img);
        }
        drawCursor();
        return pixels_.data();
    }

private:
    void drawCursor() {
        XFixesCursorImage* c = XFixesGetCursorImage(dpy_);
        if (!c) {
            return;
        }
        const int W = M65Display::WIDTH, H = M65Display::HEIGHT;
        for (int y = 0; y < c->height; ++y) {
            for (int x = 0; x < c->width; ++x) {
                int sx = c->x - c->xhot + x, sy = c->y - c->yhot + y;
                if (sx < 0 || sy < 0 || sx >= W || sy >= H) {
                    continue;
                }
                unsigned long argb = c->pixels[y * c->width + x];
                unsigned a = (argb >> 24) & 0xFF;
                if (a == 0) {
                    continue;
                }
                uint32_t& d = pixels_[sy * W + sx];
                // Cursor pixels are premultiplied: the colour already carries alpha.
                unsigned r = std::min(255u, unsigned((argb >> 16) & 0xFF) + ((d >> 16) & 0xFF) * (255 - a) / 255);
                unsigned g = std::min(255u, unsigned((argb >> 8) & 0xFF) + ((d >> 8) & 0xFF) * (255 - a) / 255);
                unsigned b = std::min(255u, unsigned(argb & 0xFF) + (d & 0xFF) * (255 - a) / 255);
                d = (r << 16) | (g << 8) | b;
            }
        }
        XFree(c);
    }

    ::Display* dpy_;
    Window root_;
    int damageEvent_ = 0, fixesEvent_ = 0;
    Damage damage_;
    bool shm_ = false;
    XImage* image_ = nullptr;
    XShmSegmentInfo info_{};
    std::vector<uint32_t> pixels_;
    int px_ = -1, py_ = -1;
};

// ---------------------------------------------------------------- pattern

std::vector<uint32_t> testPattern(int t) {
    const int W = M65Display::WIDTH, H = M65Display::HEIGHT;
    std::vector<uint32_t> p(W * H);
    for (int y = 0; y < H; ++y) {
        for (int x = 0; x < W; ++x) {
            uint32_t c;
            if (y < 100) {
                c = ((x * 255 / (W - 1)) << 16) | ((y * 255 / 99) << 8) | 0x40;  // red/green ramp
            } else if (y < 200) {
                static const uint32_t bars[8] = {0xFFFFFF, 0xFFFF00, 0x00FFFF, 0x00FF00,
                                                 0xFF00FF, 0xFF0000, 0x0000FF, 0x000000};
                c = bars[x * 8 / W];
            } else if (y < 300) {
                int v = x * 255 / (W - 1);
                c = (v << 16) | (v << 8) | v;  // grey ramp
            } else {
                bool check = ((x / 16) + (y / 16)) % 2;  // checkerboard
                c = check ? 0x203040 : 0xC0C0C0;
            }
            p[y * W + x] = c;
        }
    }
    // A box that moves: a few tiles change per frame.
    int bx = (t * 8) % (W - 64), by = 320;
    for (int y = by; y < by + 64; ++y) {
        for (int x = bx; x < bx + 64; ++x) {
            p[y * W + x] = 0xFF8000;
        }
    }
    return p;
}

} // namespace

int main(int argc, char** argv) {
    Config cfg;
    std::vector<std::string> args(argv + 1, argv + argc);
    for (size_t i = 0; i < args.size(); ++i) {
        const std::string& a = args[i];
        auto next = [&]() -> std::string {
            if (i + 1 >= args.size()) {
                usage();
                std::exit(2);
            }
            return args[++i];
        };
        if (a == "--") {
            cfg.client.assign(args.begin() + i + 1, args.end());
            break;
        } else if (a == "-t") {
            cfg.target = next();
        } else if (a == "-d") {
            cfg.display = std::atoi(next().c_str());
        } else if (a == "--server") {
            cfg.server = next();
        } else if (a == "--mouse-port") {
            cfg.mousePort = std::atoi(next().c_str());
        } else if (a == "--dither") {
            cfg.dither = true;
        } else if (a == "--fps") {
            cfg.fps = std::max(1, std::atoi(next().c_str()));
        } else if (a == "--pattern") {
            cfg.pattern = true;
        } else if (a == "-v") {
            cfg.verbose = true;
        } else {
            usage();
            return 2;
        }
    }

    ::signal(SIGINT, onSignal);
    ::signal(SIGTERM, onSignal);
    ::signal(SIGPIPE, SIG_IGN);

    pid_t serverPid = 0, clientPid = 0;
    int status = 0;
    try {
        if (cfg.target.empty() && std::getenv("M65_TARGET")) {
            cfg.target = std::getenv("M65_TARGET");
        }
        Target target;
        if (cfg.target.empty()) {
            auto found = discover(4000, true);
            if (found.empty()) {
                throw Error("no MEGA65 found (DIP switch 2 on, remote mode armed with SHIFT+POUND?); use -t");
            }
            target = found[0];
        } else {
            target = Target::parse(cfg.target);
        }
        std::cerr << "MEGA65 at " << target.toString() << "\n";

        Options opt;
        opt.window = 16;
        if (cfg.verbose) {
            opt.log = [](LogLevel l, const std::string& m) {
                if (l != LogLevel::Debug) std::cerr << "[innards] " << m << "\n";
            };
        }
        Mega65 m65(target, opt);
        M65Display display(m65, cfg.mousePort);
        display.init();
        std::cerr << "MEGA65 display ready: 640x400, " << display.stats().slotsTotal << " tile slots\n";

        auto frameTime = std::chrono::milliseconds(1000 / cfg.fps);

        if (cfg.pattern) {
            for (int t = 0; !stopping; ++t) {
                auto start = std::chrono::steady_clock::now();
                auto pixels = testPattern(t);
                for (auto& in : display.present(pixels.data(), M65Display::WIDTH, cfg.dither)) {
                    for (uint8_t k : in.keys) {
                        if (k) std::printf("key $%02X (modifiers $%02X)\n", k, in.modifiers);
                    }
                }
                auto& s = display.stats();
                if (s.frames % cfg.fps == 1) {
                    std::fprintf(stderr, "\rframe %zu: %zu tiles, %zu cells, %zu packets, slots %zu/%zu   ",
                                 s.frames, s.tilesSent, s.cellsSent, s.packets, s.slotsUsed, s.slotsTotal);
                }
                std::this_thread::sleep_until(start + frameTime);
            }
            std::cerr << "\n";
            return 0;
        }

        // The X server: our own, on a free display, unless told to mirror one.
        if (cfg.server == "none" && cfg.display < 0) {
            throw Error("--server none mirrors a running X server: say which with -d");
        }
        if (cfg.display < 0) {
            cfg.display = 1;
            while (!displayFree(cfg.display)) {
                ++cfg.display;
            }
        } else if (cfg.server != "none" && !displayFree(cfg.display)) {
            throw Error("X display :" + std::to_string(cfg.display) + " is in use (use another -d, or --server none to mirror it)");
        }
        std::string name = ":" + std::to_string(cfg.display);
        std::string geometry = "640x400";
        if (cfg.server != "none") {
            std::string xvfb = findProgram("Xvfb"), xephyr = findProgram("Xephyr");
            std::vector<std::string> cmd;
            if ((cfg.server == "auto" || cfg.server == "xvfb") && !xvfb.empty()) {
                cmd = {xvfb, name, "-screen", "0", geometry + "x24", "-listen", "tcp", "-ac", "+extension", "DAMAGE"};
            } else if ((cfg.server == "auto" || cfg.server == "xephyr") && !xephyr.empty()) {
                cmd = {xephyr, name, "-screen", geometry + "x24", "-listen", "tcp", "-ac", "-no-host-grab",
                       "-title", "m65xdisplay: MEGA65 at " + target.toString()};
            } else {
                throw Error("no X server to run (install Xvfb: sudo apt install xvfb), or use --server none");
            }
            std::cerr << "starting " << cmd[0] << " on " << name << "\n";
            serverPid = spawn(cmd);
        }

        ::Display* dpy = nullptr;
        for (int tries = 0; tries < 100 && !dpy && !stopping; ++tries) {
            if (serverPid && ::waitpid(serverPid, nullptr, WNOHANG) == serverPid) {
                serverPid = 0;
                throw Error("the X server ended at start");
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            dpy = XOpenDisplay(name.c_str());
        }
        if (!dpy) {
            throw Error("cannot open X display " + name);
        }
        if (serverPid && (DisplayWidth(dpy, 0) != M65Display::WIDTH || DisplayHeight(dpy, 0) != M65Display::HEIGHT)) {
            XCloseDisplay(dpy);
            throw Error("X display " + name + " is not the 640x400 server started for it");
        }
        {  // the screen goes before the display connection
            ScreenSource screen(dpy);
            InputBridge input(dpy, cfg.mousePort);
            std::cerr << "X display " << name << " (TCP port " << 6000 + cfg.display
                      << ") is on the MEGA65. Ctrl+C to stop.\n";

            if (!cfg.client.empty()) {
                clientPid = spawn(cfg.client, name);
            }

            auto lastFrame = std::chrono::steady_clock::now() - frameTime;
            bool dirty = true;
            while (!stopping) {
                dirty = screen.events() || dirty;
                auto now = std::chrono::steady_clock::now();
                std::vector<InputReport> reports;
                if (dirty && now - lastFrame >= frameTime) {
                    lastFrame = now;
                    dirty = false;
                    reports = display.present(screen.grab(), M65Display::WIDTH, cfg.dither);
                    if (cfg.verbose) {
                        auto& s = display.stats();
                        std::fprintf(stderr, "\rframe %zu: %zu tiles, %zu cells, %zu packets, slots %zu/%zu   ",
                                     s.frames, s.tilesSent, s.cellsSent, s.packets, s.slotsUsed, s.slotsTotal);
                    }
                } else {
                    reports = display.poll();  // input, about every 10 ms
                    std::this_thread::sleep_for(std::chrono::milliseconds(8));
                }
                for (auto& r : reports) {
                    input.handle(r);
                }
                if (clientPid && ::waitpid(clientPid, &status, WNOHANG) == clientPid) {
                    std::cerr << "\nthe client has ended\n";
                    clientPid = 0;
                }
            }
            std::cerr << "\n";
        }
        XCloseDisplay(dpy);
    } catch (const std::exception& e) {
        std::cerr << "m65xdisplay: " << e.what() << "\n";
        status = 1;
    }
    if (clientPid) ::kill(clientPid, SIGTERM);
    if (serverPid) {
        ::kill(serverPid, SIGTERM);
        ::waitpid(serverPid, nullptr, 0);
    }
    return status ? 1 : 0;
}
