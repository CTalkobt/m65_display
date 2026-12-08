#!/usr/bin/env python3
"""The test client for `make check-wayland` (GTK 4, through PyGObject).

An undecorated 320x200 window with its widgets at fixed places, so that a
script can click them by screen position: the compositor centres a first
window, at (160, 100) on the 640x400 screen. Everything it receives goes,
one line an event, to the file named on the command line:

    mapped                 the window is shown
    pad N                  mouse button N pressed on the pad
    entry: TEXT            Return pressed in the text entry
    clicked                the Click button
    item                   the popover's item chosen
    menu closed            the popover went away
    maximized/unmaximized  the window's state changed
    closed                 the window was closed

The bar at the top is a GtkWindowHandle, what GTK 4 title bars are made of:
dragging it moves the window (xdg_toplevel.move). Max toggles
set_maximized; Close closes. The popover is an xdg_popup.
"""
import sys

import gi

gi.require_version("Gtk", "4.0")
gi.require_version("Gdk", "4.0")
from gi.repository import GLib, Gtk  # noqa: E402

log = open(sys.argv[1], "w", buffering=1)


def say(line):
    log.write(line + "\n")


app_loop = GLib.MainLoop()
win = Gtk.Window(title="m65xdisplay check")
win.set_decorated(False)
win.set_default_size(320, 200)
fixed = Gtk.Fixed()
fixed.set_size_request(320, 200)
win.set_child(fixed)


def place(widget, x, y, w, h):
    widget.set_size_request(w, h)
    fixed.put(widget, x, y)
    return widget


bar = place(Gtk.WindowHandle(), 0, 0, 320, 30)
bar.set_child(Gtk.Label(label="drag here"))

entry = place(Gtk.Entry(), 10, 40, 200, 30)
entry.connect("activate", lambda e: say("entry: " + e.get_text()))

place(Gtk.Button(label="Click"), 220, 40, 90, 30).connect("clicked", lambda b: say("clicked"))

popover = Gtk.Popover()
popover.set_has_arrow(False)
item = Gtk.Button(label="Item")
item.set_size_request(200, 40)
popover.set_child(item)


def choose(button):
    say("item")
    popover.popdown()


item.connect("clicked", choose)
popover.connect("closed", lambda p: say("menu closed"))
menubutton = place(Gtk.MenuButton(label="Menu"), 10, 80, 90, 30)
menubutton.set_popover(popover)


def toggle_max(button):
    if win.is_maximized():
        win.unmaximize()
    else:
        win.maximize()


place(Gtk.Button(label="Max"), 110, 80, 90, 30).connect("clicked", toggle_max)
place(Gtk.Button(label="Close"), 210, 80, 100, 30).connect("clicked", lambda b: win.close())

pad = place(Gtk.Label(label="pad"), 10, 120, 300, 70)
gesture = Gtk.GestureClick()
gesture.set_button(0)  # any button
gesture.connect("pressed", lambda g, n, x, y: say("pad %d" % g.get_current_button()))
pad.add_controller(gesture)

maximized = False


def on_maximized(w, pspec):
    global maximized
    if w.is_maximized() != maximized:
        maximized = w.is_maximized()
        say("maximized" if maximized else "unmaximized")


def on_close(w):
    say("closed")
    app_loop.quit()
    return False


win.connect("notify::maximized", on_maximized)
win.connect("map", lambda w: say("mapped"))
win.connect("close-request", on_close)
win.present()
entry.grab_focus()
app_loop.run()
