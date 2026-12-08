// m65xdisplay — a MEGA65 as an X display.
//
// Runs an X server on :N (Xvfb, or Xephyr when there is no Xvfb), listening
// on TCP port 6000+N too, and mirrors its screen to the MEGA65 through the
// m65display library: DAMAGE says when something changed, the screen is read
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
#include <xkbcommon/xkbcommon.h>
#include <signal.h>
#include <sys/ipc.h>
#include <sys/shm.h>
#include <sys/wait.h>
#include <unistd.h>

#include <chrono>
#include <cmath>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <memory>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "display.hpp"
#include "input.hpp"
#include "wayland.hpp"

using namespace m65display;
using m65display::x::InputReport;
using M65Display = m65display::x::Display;

namespace {

volatile sig_atomic_t stopping = 0;
void onSignal(int) { stopping = 1; }

struct Config {
    std::string target;
    int display = -1;  // -1: the first free one
    std::string server = "auto";  // auto, xvfb, xephyr, none
    int mousePort = 1;
    bool dither = false;
    int fps = 60;
    int window = 32;
    bool pattern = false;
    bool selfTest = false;
    m65display::x::TileMode tiles = m65display::x::TileMode::Auto;
    double linkRate = 2;
    std::string bench;  // scroll, drag, video, all
    int benchFrames = 60;
    bool verify = false;
    bool wayland = false;
    bool headless = false;
    bool privateBus = true;
    std::string script;
    std::string dump;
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
        "  --fps N          most frames a second (default 60)\n"
        "  -w N             packets in flight (default 32)\n"
        "  --pattern        no X: show a test pattern and print the input\n"
        "  --selftest       no X: check the MEGA65's tile unpacking, then exit\n"
        "  --tiles M        auto, packed or raw: how tiles of 2-4 colours are sent\n"
        "                   (default auto: packed only on a slow link)\n"
        "  --link MB        the link's speed in MB/s, for --tiles auto (default 2)\n"
        "  --bench S [N]    no X: time N frames (default 60) of a busy scene, as fast\n"
        "                   as they go: scroll, drag, video or all\n"
        "  --verify         after --bench or --wayland: read the screen back and compare\n"
        "  --wayland        be a Wayland compositor instead of mirroring an X server:\n"
        "                   clients use WAYLAND_DISPLAY=m65-N (shown at start)\n"
        "  --shared-bus     start the Wayland client on your D-Bus session (default: a\n"
        "                   private one that starts no services, so that single-instance\n"
        "                   apps open here and the desktop's portals are left alone)\n"
        "  --headless       with --wayland: no MEGA65 (for --script and --dump)\n"
        "  --script FILE    with --wayland: scripted input (wait MS, move X Y, click,\n"
        "                   press, release, key [ctrl+]NAME, type TEXT, dump F.ppm, quit)\n"
        "  --dump F.ppm     write the last screen there at the end\n"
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

/** MEGA65 input into an X server, by XTEST. */
class XTestSink : public m65display::x::InputSink {
public:
    explicit XTestSink(::Display* dpy) : dpy_(dpy) {}

    void key(uint32_t ks, bool ctrl) override {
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
    void pointer(int x, int y) override {
        XTestFakeMotionEvent(dpy_, -1, x, y, 0);
        XFlush(dpy_);
    }
    void button(uint32_t code, bool down) override {
        XTestFakeButtonEvent(dpy_, code == m65display::x::BTN_RIGHT_CODE ? 3 : 1, down, 0);
        XFlush(dpy_);
    }

private:
    ::Display* dpy_;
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

// ---------------------------------------------------------------- bench

/** A page of dark "text" on white: 8x15 character cells, glyphs from a hash. */
uint32_t textPixel(int x, int y) {
    int line = y / 15, row = y % 15, col = x / 8, bit = x % 8;
    if (row < 2 || row > 12 || bit == 7) {
        return 0xFFFFFF;
    }
    uint32_t h = static_cast<uint32_t>(line) * 2654435761u ^ static_cast<uint32_t>(col) * 40503u;
    h ^= h >> 13;
    h *= 0x5bd1e995;
    h ^= h >> 15;
    if ((h & 7) == 0 || (col + line * 7) % 23 > 18) {
        return 0xFFFFFF;  // spaces and line ends
    }
    uint32_t glyph = (h >> 8) % 61;  // which glyph
    uint32_t g = glyph * 0x9E3779B9u + static_cast<uint32_t>(row) * 0x85EBCA6Bu;
    g ^= g >> 16;
    return (g >> bit) & 1 ? 0x101828 : 0xFFFFFF;
}

std::vector<uint32_t> benchFrame(const std::string& scene, int t) {
    const int W = M65Display::WIDTH, H = M65Display::HEIGHT;
    std::vector<uint32_t> p(W * H, 0x3A6EA5);  // a desktop blue
    if (scene == "scroll") {
        // A terminal: a full-screen page scrolling a line per frame.
        for (int y = 0; y < H; ++y) {
            for (int x = 0; x < W; ++x) {
                p[y * W + x] = textPixel(x, y + t * 15);
            }
        }
    } else if (scene == "drag") {
        // A 320x240 window with a title bar and text, moved 5 pixels a frame.
        int wx = 20 + (t * 5) % 280, wy = 20 + (t * 3) % 140;
        for (int y = 0; y < 240; ++y) {
            for (int x = 0; x < 320; ++x) {
                uint32_t c = y < 20 ? (0x204080 + ((x * 0x60 / 320) << 16)) : textPixel(x, y);
                p[(wy + y) * W + wx + x] = c;
            }
        }
    } else {
        // Video: a 320x200 plasma, every pixel changes every frame.
        for (int y = 0; y < 200; ++y) {
            for (int x = 0; x < 320; ++x) {
                double v = std::sin(x * 0.031 + t * 0.21) + std::sin(y * 0.043 - t * 0.17) +
                           std::sin((x + y) * 0.023 + t * 0.11);
                int r = static_cast<int>(127 + 127 * std::sin(v * 1.7));
                int g = static_cast<int>(127 + 127 * std::sin(v * 1.7 + 2.1));
                int b = static_cast<int>(127 + 127 * std::sin(v * 1.7 + 4.2));
                p[(100 + y) * W + 160 + x] = (r << 16) | (g << 8) | b;
            }
        }
    }
    return p;
}

void runBench(Mega65& m65, M65Display& display, const std::string& scene, int frames, bool dither) {
    // Settle: the first frame draws the whole scene.
    auto first = benchFrame(scene, 0);
    display.present(first.data(), M65Display::WIDTH, dither);
    m65display::x::DisplayStats before = display.stats();
    Mega65::Counters net0 = m65.counters();
    auto start = std::chrono::steady_clock::now();
    for (int t = 1; t <= frames && !stopping; ++t) {
        auto pixels = benchFrame(scene, t);
        display.present(pixels.data(), M65Display::WIDTH, dither);
    }
    double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    const auto& s = display.stats();
    double n = static_cast<double>(s.frames - before.frames);
    std::printf("%-6s %5.1f fps | per frame: %5.0f tiles (1/2/4/256 colours %.0f/%.0f/%.0f/%.0f) %5.0f cells "
                "%4.0f packets %5.1f KB | ms: host %4.1f send %5.1f | resent %zu of %zu, stray %zu, stale cells %zu\n",
                scene.c_str(), n / secs, (s.tilesSent - before.tilesSent) / n,
                (s.tilesByColours[0] - before.tilesByColours[0]) / n, (s.tilesByColours[1] - before.tilesByColours[1]) / n,
                (s.tilesByColours[2] - before.tilesByColours[2]) / n, (s.tilesByColours[3] - before.tilesByColours[3]) / n,
                (s.cellsSent - before.cellsSent) / n, (s.packets - before.packets) / n, (s.bytes - before.bytes) / n / 1024,
                (s.hostMs - before.hostMs) / n, (s.sendMs - before.sendMs) / n, m65.counters().resent - net0.resent,
                m65.counters().sent - net0.sent, m65.counters().stray - net0.stray, s.droppedCells - before.droppedCells);
    std::fflush(stdout);
}

// ---------------------------------------------------------------- wayland

/**
 * Start a Wayland client on our socket: its own process group (stopped as
 * one at the end), no DISPLAY (so it cannot reach an X server), toolkits
 * told to use Wayland and to draw without the GPU, settings kept in memory,
 * and (privateBus) its own D-Bus session, so that a single-instance app
 * opens here instead of handing over to a copy on the desktop.
 */
/**
 * A D-Bus session config with no service directories: the client's bus
 * starts nothing on demand, so a call to a desktop portal or a keyring
 * fails at once (instead of waking the desktop's helpers, or hanging).
 */
std::string privateBusConfig() {
    const char* run = std::getenv("XDG_RUNTIME_DIR");
    std::string path = std::string(run ? run : "/tmp") + "/m65xdisplay-bus-" + std::to_string(::getpid()) + ".conf";
    std::ofstream f(path);
    f << "<!DOCTYPE busconfig PUBLIC \"-//freedesktop//DTD D-Bus Bus Configuration 1.0//EN\"\n"
         " \"http://www.freedesktop.org/standards/dbus/1.0/busconfig.dtd\">\n"
         "<busconfig>\n"
         "  <type>session</type>\n"
         "  <listen>unix:tmpdir=/tmp</listen>\n"
         "  <auth>EXTERNAL</auth>\n"
         "  <policy context=\"default\">\n"
         "    <allow send_destination=\"*\" eavesdrop=\"true\"/>\n"
         "    <allow eavesdrop=\"true\"/>\n"
         "    <allow own=\"*\"/>\n"
         "  </policy>\n"
         "</busconfig>\n";
    if (!f) {
        throw Error("cannot write " + path);
    }
    return path;
}

/**
 * Start a Wayland client on our socket: its own process group (stopped as
 * one at the end), no DISPLAY (so it cannot reach an X server), toolkits
 * told to use Wayland and to draw without the GPU, settings kept in memory,
 * and (busConfig) its own D-Bus session, so that a single-instance app opens
 * here instead of handing over to a copy on the desktop.
 */
pid_t spawnWayland(const std::vector<std::string>& argv, const std::string& socket, const std::string& busConfig) {
    std::vector<std::string> cmd = argv;
    std::string bus = findProgram("dbus-run-session");
    bool ownBus = !busConfig.empty() && !bus.empty();
    if (ownBus) {
        cmd.insert(cmd.begin(), {bus, "--config-file=" + busConfig, "--"});
    } else if (!busConfig.empty()) {
        std::cerr << "dbus-run-session not found: the client shares your D-Bus session\n";
    }
    pid_t pid = ::fork();
    if (pid == 0) {
        ::setpgid(0, 0);
        ::setenv("WAYLAND_DISPLAY", socket.c_str(), 1);
        ::unsetenv("DISPLAY");
        if (ownBus) ::unsetenv("DBUS_SESSION_BUS_ADDRESS");
        const char* env[][2] = {
            {"XDG_SESSION_TYPE", "wayland"}, {"GDK_BACKEND", "wayland"},   {"QT_QPA_PLATFORM", "wayland"},
            {"SDL_VIDEODRIVER", "wayland"},  {"CLUTTER_BACKEND", "wayland"}, {"MOZ_ENABLE_WAYLAND", "1"},
            {"GSK_RENDERER", "cairo"},       {"GDK_DISABLE", "gl,vulkan"},  {"GDK_DEBUG", "gl-disable,no-portals"},
            {"LIBGL_ALWAYS_SOFTWARE", "1"},  {"QT_QUICK_BACKEND", "software"}, {"GDK_SCALE", "1"},
            {"NO_AT_BRIDGE", "1"},           {"GTK_A11Y", "none"},          {"GTK_USE_PORTAL", "0"},
            {"GSETTINGS_BACKEND", "memory"}, {"ADW_DISABLE_PORTAL", "1"},
        };
        for (auto& kv : env) ::setenv(kv[0], kv[1], 1);
        std::vector<char*> args;
        for (auto& a : cmd) args.push_back(const_cast<char*>(a.c_str()));
        args.push_back(nullptr);
        ::execvp(args[0], args.data());
        std::perror(args[0]);
        ::_exit(127);
    }
    return pid;
}

void writePpm(const std::string& path, const std::vector<uint32_t>& px) {
    FILE* f = std::fopen(path.c_str(), "wb");
    if (!f) {
        throw Error("cannot write " + path);
    }
    std::fprintf(f, "P6\n%d %d\n255\n", M65Display::WIDTH, M65Display::HEIGHT);
    for (uint32_t p : px) {
        uint8_t rgb[3] = {static_cast<uint8_t>(p >> 16), static_cast<uint8_t>(p >> 8), static_cast<uint8_t>(p)};
        std::fwrite(rgb, 1, 3, f);
    }
    std::fclose(f);
}

/** --script: input for the compositor, by the clock. */
class Script {
public:
    explicit Script(const std::string& path) {
        if (path.empty()) {
            return;
        }
        std::ifstream in(path);
        if (!in) {
            throw Error("cannot read " + path);
        }
        for (std::string line; std::getline(in, line);) {
            size_t a = line.find_first_not_of(" \t");
            if (a == std::string::npos || line[a] == '#') continue;
            lines_.push_back(line.substr(a));
        }
        due_ = std::chrono::steady_clock::now();
    }

    /** Run the lines that are due; false once it says quit. */
    bool step(m65display::x::Compositor& comp) {
        while (next_ < lines_.size() && std::chrono::steady_clock::now() >= due_) {
            std::istringstream line(lines_[next_++]);
            std::string cmd;
            line >> cmd;
            if (cmd == "wait") {
                int ms = 0;
                line >> ms;
                due_ = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
            } else if (cmd == "move") {
                int x = 0, y = 0;
                line >> x >> y;
                comp.pointer(x, y);
            } else if (cmd == "click" || cmd == "press" || cmd == "release") {
                std::string which;
                line >> which;
                uint32_t b = which == "right" ? m65display::x::BTN_RIGHT_CODE : m65display::x::BTN_LEFT_CODE;
                if (cmd != "release") comp.button(b, true);
                if (cmd != "press") comp.button(b, false);
            } else if (cmd == "key") {
                std::string name;
                line >> name;
                bool ctrl = name.rfind("ctrl+", 0) == 0;
                if (ctrl) name = name.substr(5);
                xkb_keysym_t ks = xkb_keysym_from_name(name.c_str(), XKB_KEYSYM_NO_FLAGS);
                if (ks == XKB_KEY_NoSymbol) throw Error("--script: no key " + name);
                comp.key(ks, ctrl);
            } else if (cmd == "type") {
                std::string text;
                std::getline(line, text);
                for (size_t i = text.empty() ? 0 : 1; i < text.size(); ++i) {
                    comp.key(static_cast<unsigned char>(text[i]), false);
                }
            } else if (cmd == "dump") {
                std::string path;
                line >> path;
                std::vector<uint32_t> px;
                comp.render(px, false);
                writePpm(path, px);
                std::cerr << "wrote " << path << "\n";
            } else if (cmd == "quit") {
                return false;
            } else {
                throw Error("--script: what is '" + cmd + "'?");
            }
        }
        return true;
    }

private:
    std::vector<std::string> lines_;
    size_t next_ = 0;
    std::chrono::steady_clock::time_point due_;
};

int runWayland(const Config& cfg, M65Display* display, std::chrono::milliseconds frameTime) {
    m65display::x::Compositor comp(M65Display::WIDTH, M65Display::HEIGHT);
    m65display::x::InputBridge input(comp, cfg.mousePort);
    Script script(cfg.script);
    std::cerr << "Wayland display " << comp.socketName() << (display ? " is on the MEGA65" : " (headless)")
              << ": WAYLAND_DISPLAY=" << comp.socketName() << " app. Ctrl+C to stop.\n";
    std::string busConfig = cfg.privateBus && !cfg.client.empty() ? privateBusConfig() : "";
    pid_t client = cfg.client.empty() ? 0 : spawnWayland(cfg.client, comp.socketName(), busConfig);

    std::vector<uint32_t> frame(M65Display::WIDTH * M65Display::HEIGHT, 0);
    auto lastFrame = std::chrono::steady_clock::now() - frameTime;
    auto lastPoll = lastFrame;
    int status = 0;
    while (!stopping) {
        comp.dispatch(comp.damaged() ? 1 : 4);
        auto now = std::chrono::steady_clock::now();
        std::vector<InputReport> reports;
        if ((comp.damaged() || comp.wantsFrame()) && now - lastFrame >= frameTime) {
            lastFrame = now;
            if (comp.damaged()) {
                comp.render(frame);
                if (display) {
                    reports = display->present(frame.data(), M65Display::WIDTH, cfg.dither);
                    lastPoll = std::chrono::steady_clock::now();
                    if (cfg.verbose) {
                        auto& s = display->stats();
                        std::fprintf(stderr, "\rframe %zu: %zu windows, %zu tiles, %zu cells, %zu packets   ",
                                     s.frames, comp.windows(), s.tilesSent, s.cellsSent, s.packets);
                    }
                }
            }
            comp.frameDone();
        } else if (display && now - lastPoll >= std::chrono::milliseconds(10)) {
            reports = display->poll();
            lastPoll = std::chrono::steady_clock::now();
        }
        for (auto& r : reports) {
            input.handle(r);
        }
        if (!script.step(comp)) {
            break;
        }
        if (client && ::waitpid(client, &status, WNOHANG) == client) {
            std::cerr << "\nthe client has ended\n";
            client = 0;
        }
    }
    if (display && cfg.verify) {
        int bad = display->verify();
        std::cerr << "\nverify: " << bad << " of " << M65Display::COLS * M65Display::ROWS
                  << " cells differ from the last frame\n";
    }
    if (!cfg.dump.empty()) {
        comp.render(frame, false);
        writePpm(cfg.dump, frame);
        std::cerr << "wrote " << cfg.dump << "\n";
    }
    if (client) {
        ::kill(-client, SIGTERM);  // the group: dbus-run-session, the app, its helpers
        for (int i = 0; i < 20 && ::waitpid(client, &status, WNOHANG) == 0; ++i) {
            comp.dispatch(50);
        }
        ::kill(-client, SIGKILL);
        ::waitpid(client, &status, 0);
    }
    if (!busConfig.empty()) {
        ::unlink(busConfig.c_str());
    }
    std::cerr << "\n";
    return 0;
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
        } else if (a == "-w") {
            cfg.window = std::max(1, std::atoi(next().c_str()));
        } else if (a == "--fps") {
            cfg.fps = std::max(1, std::atoi(next().c_str()));
        } else if (a == "--pattern") {
            cfg.pattern = true;
        } else if (a == "--wayland") {
            cfg.wayland = true;
        } else if (a == "--headless") {
            cfg.headless = true;
        } else if (a == "--shared-bus") {
            cfg.privateBus = false;
        } else if (a == "--script") {
            cfg.script = next();
        } else if (a == "--dump") {
            cfg.dump = next();
        } else if (a == "--verify") {
            cfg.verify = true;
        } else if (a == "--selftest") {
            cfg.selfTest = true;
        } else if (a == "--tiles") {
            std::string m = next();
            if (m == "auto") cfg.tiles = m65display::x::TileMode::Auto;
            else if (m == "packed") cfg.tiles = m65display::x::TileMode::Packed;
            else if (m == "raw") cfg.tiles = m65display::x::TileMode::Raw;
            else {
                usage();
                return 2;
            }
        } else if (a == "--link") {
            cfg.linkRate = std::max(0.05, std::atof(next().c_str()));
        } else if (a == "--bench") {
            cfg.bench = next();
            if (i + 1 < args.size() && std::isdigit(static_cast<unsigned char>(args[i + 1][0]))) {
                cfg.benchFrames = std::max(1, std::atoi(next().c_str()));
            }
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
        std::unique_ptr<Mega65> m65p;
        std::unique_ptr<M65Display> displayp;
        std::string targetName = "nowhere";
        if (cfg.headless) {
            if (!cfg.wayland) {
                throw Error("--headless works with --wayland");
            }
        } else {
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
            targetName = target.toString();
            std::cerr << "MEGA65 at " << targetName << "\n";

            Options opt;
            opt.window = cfg.window;
            if (cfg.verbose) {
                opt.log = [](LogLevel l, const std::string& m) {
                    if (l != LogLevel::Debug) std::cerr << "[m65display] " << m << "\n";
                };
            }
            m65p = std::make_unique<Mega65>(target, opt);
            displayp = std::make_unique<M65Display>(*m65p, cfg.mousePort);
            displayp->setTileMode(cfg.tiles);
            displayp->setLinkRate(cfg.linkRate);
            displayp->init();
            std::cerr << "MEGA65 display ready: 640x400, " << displayp->stats().slotsTotal << " tile slots\n";
        }

        auto frameTime = std::chrono::milliseconds(1000 / cfg.fps);

        if (cfg.wayland) {
            status = runWayland(cfg, displayp.get(), frameTime);
            return status;
        }
        Mega65& m65 = *m65p;
        M65Display& display = *displayp;

        if (cfg.selfTest) {
            auto bad = display.selfTest();
            for (auto& line : bad) std::cout << line << "\n";
            std::cout << (bad.empty() ? "selftest: 40 tiles of 1-9 colours unpacked right\n" : "selftest: FAILED\n");
            return bad.empty() ? 0 : 1;
        }

        if (!cfg.bench.empty()) {
            std::vector<std::string> scenes;
            if (cfg.bench == "all") {
                scenes = {"scroll", "drag", "video"};
            } else if (cfg.bench == "scroll" || cfg.bench == "drag" || cfg.bench == "video") {
                scenes = {cfg.bench};
            } else {
                throw Error("--bench: scroll, drag, video or all");
            }
            for (auto& scene : scenes) {
                runBench(m65, display, scene, cfg.benchFrames, cfg.dither);
                if (cfg.verify) {
                    int bad = display.verify();
                    std::printf("       verify: %d of %d cells differ from the last frame\n", bad,
                                M65Display::COLS * M65Display::ROWS);
                }
            }
            return 0;
        }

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
                       "-title", "m65xdisplay: MEGA65 at " + targetName};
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
            XTestSink sink(dpy);
            m65display::x::InputBridge input(sink, cfg.mousePort);
            std::cerr << "X display " << name << " (TCP port " << 6000 + cfg.display
                      << ") is on the MEGA65. Ctrl+C to stop.\n";

            if (!cfg.client.empty()) {
                clientPid = spawn(cfg.client, name);
            }

            auto lastFrame = std::chrono::steady_clock::now() - frameTime;
            bool dirty = true;
            std::vector<uint32_t> shown;  // the last frame sent (for --dump: the server may be gone by then)
            while (!stopping) {
                dirty = screen.events() || dirty;
                auto now = std::chrono::steady_clock::now();
                std::vector<InputReport> reports;
                if (dirty && now - lastFrame >= frameTime) {
                    lastFrame = now;
                    dirty = false;
                    const uint32_t* px = screen.grab();
                    if (!cfg.dump.empty()) {
                        shown.assign(px, px + M65Display::WIDTH * M65Display::HEIGHT);
                    }
                    reports = display.present(px, M65Display::WIDTH, cfg.dither);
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
            if (cfg.verify) {
                int bad = display.verify();
                std::cerr << "verify: " << bad << " of " << M65Display::COLS * M65Display::ROWS
                          << " cells differ from the last frame\n";
            }
            if (!cfg.dump.empty() && !shown.empty()) {
                writePpm(cfg.dump, shown);
                std::cerr << "wrote " << cfg.dump << "\n";
            }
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
