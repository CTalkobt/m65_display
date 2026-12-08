#!/usr/bin/env python3
"""make check-wayland: the Wayland compositor, checked without a MEGA65.

Runs `m65xdisplay --wayland --headless` with tests/wayland/client.py (GTK 4)
as its client and a script of input: clicks, a right click, typing with
Shift and Ctrl, a popup menu dismissed and then used, a window drag, maximize,
restore and close. The client logs what it receives; that log has to match
EXPECTED, and the screen has to be empty again at the end.

    check.py M65XDISPLAY [--keep DIR]
"""
import os
import shutil
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
BACKGROUND = (0x2D, 0x3A, 0x4A)

# The client's 320x200 window, centred on the 640x400 screen.
X0, Y0 = 160, 100
DRAG = (40, 30)  # how far the window is dragged
ITEM_Y = 135     # the popover's item, under the Menu button (which ends at 110)


def at(x, y, moved=False, origin=None):
    """Screen position of a point in the client's window."""
    ox, oy = origin or ((X0 + DRAG[0], Y0 + DRAG[1]) if moved else (X0, Y0))
    return "move %d %d" % (ox + x, oy + y)


def script(tmp):
    return "\n".join([
        "wait 4000",                       # Python and GTK start
        at(160, 155), "click", "click right", "wait 300",
        at(110, 55), "click", "wait 200",  # the entry
        "type Hello, World! 42", "key BackSpace", "key Return", "wait 300",
        "key ctrl+a", "type ok", "key Return", "wait 300",
        at(265, 55), "click", "wait 300",  # Click
        at(55, 95), "click", "wait 800",   # Menu opens...
        "move 600 380", "click", "wait 500",  # ...and a click outside closes it
        at(55, 95), "click", "wait 800",   # Menu again
        "dump %s/popover.ppm" % tmp,
        at(55, ITEM_Y), "click", "wait 500",  # its item (200x40, under the button)
        # Drag the window by its bar, slowly, then click Click where it went.
        at(100, 15), "press", "wait 100",
        "move %d %d" % (X0 + 100 + DRAG[0] // 3, Y0 + 15 + DRAG[1] // 3), "wait 100",
        "move %d %d" % (X0 + 100 + 2 * DRAG[0] // 3, Y0 + 15 + 2 * DRAG[1] // 3), "wait 100",
        "move %d %d" % (X0 + 100 + DRAG[0], Y0 + 15 + DRAG[1]), "wait 100",
        "release", "wait 500",
        at(265, 55, moved=True), "click", "wait 300",
        at(155, 95, moved=True), "click", "wait 1000",       # Max
        "dump %s/maximized.ppm" % tmp,
        at(155, 95, origin=(0, 0)), "click", "wait 1000",    # Max again: restore
        at(260, 95, moved=True), "click", "wait 1500",       # Close
        "dump %s/end.ppm" % tmp,
        "quit",
    ]) + "\n"


EXPECTED = [
    "mapped",
    "pad 1",
    "pad 3",
    "entry: Hello, World! 4",
    "entry: ok",
    "clicked",
    "menu closed",  # (by the click outside)
    "item",         # opened again, and its item chosen...
    "menu closed",  # ...which closes it
    "clicked",      # after the drag, where the window went
    "maximized",
    "unmaximized",
    "closed",
]


def read_ppm(path):
    with open(path, "rb") as f:
        data = f.read()
    parts = data.split(maxsplit=4)
    w, h = int(parts[1]), int(parts[2])
    px = parts[4]
    return w, h, [tuple(px[i:i + 3]) for i in range(0, w * h * 3, 3)]


def main():
    if len(sys.argv) < 2:
        sys.exit(__doc__)
    exe = os.path.abspath(sys.argv[1])
    keep = sys.argv[3] if len(sys.argv) > 3 and sys.argv[2] == "--keep" else None
    try:
        import gi
        gi.require_version("Gtk", "4.0")
        from gi.repository import Gtk  # noqa: F401
    except (ImportError, ValueError) as e:
        print("check-wayland: SKIPPED, no GTK 4 for Python (python3-gi, gir1.2-gtk-4.0): %s" % e)
        return 0

    tmp = keep or tempfile.mkdtemp(prefix="check-wayland-")
    os.makedirs(tmp, exist_ok=True)
    log = os.path.join(tmp, "client.log")
    with open(os.path.join(tmp, "script.txt"), "w") as f:
        f.write(script(tmp))
    cmd = [exe, "--wayland", "--headless", "--script", os.path.join(tmp, "script.txt"),
           "--", sys.executable, os.path.join(HERE, "client.py"), log]
    run = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, timeout=120)

    failures = []
    if run.returncode != 0:
        failures.append("m65xdisplay exited with %d" % run.returncode)
    got = open(log).read().splitlines() if os.path.exists(log) else []
    events = got
    if events != EXPECTED:
        failures.append("the client's log differs from the expected one")
        width = max(len(x) for x in EXPECTED + events + [""])
        failures.append("  %-*s  %s" % (width, "expected", "got"))
        for i in range(max(len(EXPECTED), len(events))):
            e = EXPECTED[i] if i < len(EXPECTED) else ""
            g = events[i] if i < len(events) else ""
            failures.append("  %-*s  %s%s" % (width, e, g, "" if e == g else "   <--"))
    for name, test, what in [
        ("maximized.ppm", lambda n: n < 100, "the maximized window should cover the screen"),
        ("end.ppm", lambda n: n > 640 * 400 - 400, "only the background and the pointer should be left"),
    ]:
        path = os.path.join(tmp, name)
        if not os.path.exists(path):
            failures.append("no %s" % name)
            continue
        w, h, px = read_ppm(path)
        bg = sum(p == BACKGROUND for p in px)
        if (w, h) != (640, 400) or not test(bg):
            failures.append("%s: %s (%d background pixels)" % (name, what, bg))

    if failures:
        print("check-wayland: FAILED")
        for line in failures:
            print("  " + line)
        print("  m65xdisplay said:")
        for line in run.stdout.splitlines()[-15:]:
            print("    " + line)
        print("  files kept in %s" % tmp)
        return 1
    print("check-wayland: passed (%d events: clicks, right click, typing with Shift and Ctrl, "
          "popup dismissed and used, drag, maximize, restore, close)" % len(got))
    if not keep:
        shutil.rmtree(tmp)
    return 0


if __name__ == "__main__":
    sys.exit(main())
