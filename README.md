# m65xdisplay

### Your PC's desktop, on an 8-bit computer, over Wi-Fi. For some reason.

`m65xdisplay` turns a [MEGA65](https://mega65.org/) into a display for your
Linux PC. Not a terminal or a dashboard: an actual display. X programs and
Wayland programs run on your PC and draw their windows on the MEGA65's
screen. You drive them with the MEGA65's keyboard and a Commodore 1351
mouse, like it's 1987 and someone has made a terrible mistake.

It works. That's the most surprising thing about it, and also the problem.

## Why does this exist?

Honestly, I'm not sure. Somebody looked at a computer with a 40 MHz 8-bit
CPU, 256 colours and an Ethernet port, then at a modern Linux desktop, and
asked "what if those two were the same thing?" Nobody was there to stop
them.

The real answer is "to see if it could be done." It could. And now that it
has been, I sort of regret it. Not enough to delete it, but enough to write
this README in an apologetic tone.

Look at this list of things now possible, which nobody asked for:

- Running **gnome-calculator** on a Commodore-styled keyboard computer and
  working out 7 × 6 by typing on its keyboard. (It's 42. We checked, on
  real hardware, and by doing it long-form, by hand.)
- Dragging a GTK window around a 640x400 screen with a mouse from the
  Reagan administration.
- Watching `xclock` tick with all the smoothness of a home network.
- Telling people at parties. (Results may vary. Mostly downward.)

### A brief history of regret

1. "I wonder if a MEGA65 could be an X display."
2. "Huh, it shows xclock. In black and white, but still."
3. "Right, colours. And 256 of them, with a palette."
4. "It should be faster." *(It got faster: about twice as fast.)*
5. "It should do Wayland too." *(It does. I wrote a Wayland compositor. For
   a Commodore-styled computer.)*
6. "...why did I do this?"

We're at step 6. We've been at step 6 for a while. I've thought checking to 
see if Steam will run on it but am afraid to find out that it might. 

## Should you use it?

No. Absolutely not. It makes no sense. 

Look at it, admire it, maybe show a friend who'll understand. But consider:

- **It's 640x400.** Most modern apps look at that screen and need a moment.
  Some windows don't fit, and the compositor asks them politely to shrink.
- **It's 256 colours.** Your desktop's lovely gradients get mapped to a
  6x6x6 colour cube and 23 greys. It's honest and it's fine, but it's not
  your OLED.
- **It runs over Ethernet, or Wi-Fi via your router.** A scrolling page of
  text manages 65-70 frames a second. Dragging a window gets about 31, and
  video about 25. A screen where every 8x8 tile is new drops to about 8. Your
  MEGA65 is doing its best.
- **The MEGA65 sits in a debug mode the whole time.** Whatever it was doing
  stops. It is no longer a MEGA65 running MEGA65 things. It's a very
  devoted expensive monitor.
- **There's no clipboard, no window resizing and no key repeat.** Hold down a
  key and you get one letter. Think of it as mindfulness.
- **There's no GPU.** Apps are told to draw in software, which they put up
  with, doing as they're told.

If you need a second monitor, buy a second monitor. They're cheap, and they
won't make you explain yourself - or write README's like this.

## But if you insist

You'll need a MEGA65, a Linux PC on the same network (it talks over IPv6
link-local, so a plain home LAN or Wi-Fi works), and a moment to reflect on
your choices.

```sh
make
# On the MEGA65: DIP switch 2 on, then SHIFT+POUND. The power LED blinks.
build/m65xdisplay -- xclock -update 1            # an X display
build/m65xdisplay --wayland -- gnome-calculator  # or a Wayland one
```

Then look at your MEGA65. Your PC is on it now. You did this. Welcome to
step 6.

## What's in the box

All of it sits on `m65display`, a small C++17 library that talks to the MEGA65's
hardware over Ethernet. It can read and write any of the 28-bit address
space, call routines, reset the machine and type on its keyboard. So, in
fairness, part of this project is actually useful.

- **`m65xdisplay`**: the star of the show and the source of the regret. It
  mirrors an X server, or is a tiny Wayland compositor itself, and streams
  the screen to the MEGA65 as 8x8 tiles.
- **`m65display-gui`**: a memory browser and program runner (wxWidgets). The
  sensible sibling.
- **`m65d`**: a command-line tool for the library. Peek, poke, run
  programs, type. Also sensible.

The code that runs on the MEGA65 (the "ethlets", and the tile unpacker that
does its sums 32 bits at a time on an 8-bit CPU) is 45GS02 assembly, built
with the cc45 suite's `ca45`.

## Questions nobody asked

**Does it really work?** Yes. After a test, it reads the MEGA65's screen back
over the network and compares it with what it meant to send. In every test
so far, 0 of 4000 cells differed. It's unreasonably correct.

**Can I run a web browser on it?** Probably. Should you? Read "Should you
use it?" again.

**Is it fast?** For a computer whose ancestors loaded games from cassette
tape, yes. For anything else, the word is "charming."

**Why Wayland as well as X?** Once X worked, it seemed rude not to.

**Do you regret it?** A bit. OK, a lot. Mostly the part where it worked, 
because now I can't say it couldn't be done.

**Will you make it do sound too?** Please don't encourage me.

---

*The rest of this file is the boring, accurate part: how it works, what the
options do, and where the bodies are buried.*

## The MEGA65 side

Put the MEGA65 in Ethernet remote mode: **DIP switch 2 on**, then
**SHIFT+POUND** arms it (the power LED blinks). The PC and the MEGA65 need to
share a link with IPv6 link-local addresses. The MEGA65 then announces itself
("mega65" to `ff02::1`, UDP 4510) and accepts:

- **A trap frame** (`65GSKEYCODE`, key `$8000`). The hypervisor stops the
  running program and starts `ETHLOAD.M65` from the SD card. The program's
  memory stays as it was; its CPU registers are lost.
- **Ethlets.** ETHLOAD runs any UDP payload that starts with `LDA #` as code,
  at `$6840`, with the Ethernet buffers mapped at `$6000-$7FFF`.
- **Key frames** (the same magic, any other key code). The core types them on
  the keyboard, whether or not ETHLOAD runs.

## Building

```sh
make            # libm65display.a, m65d, m65xdisplay, m65display-gui, into build/
make test       # host-side tests (no MEGA65 needed)
make check-wayland  # the Wayland compositor, scripted (no MEGA65; needs GTK 4 for Python)
make ethlets    # reassemble the ethlets (needs ca45)
```

- `m65xdisplay` needs the X11, Xext, Xdamage, Xfixes and Xtst development
  libraries, an X server binary to run (`Xvfb` or `Xephyr`), and for Wayland
  the wayland-server, xkbcommon and wayland-protocols development packages
  and `wayland-scanner`.
- `m65display-gui` needs wxWidgets 3.x (`wx-config`).

The generated headers (`include/m65display/ethlets_gen.hpp`,
`x/xdisplay_gen.hpp`) are kept in the tree, so `ca45` is only needed when an
ethlet changes. With `ca45` on the PATH, `make` remakes them by itself.

## m65d

```sh
export M65_TARGET='fe80::54bc:3eff:fe93:784f%eth0'   # or -t ...; else discovered
m65d discover
m65d peek '$FFD3000' 64          # VIC-IV registers
m65d poke '$0800' 1 2 3
m65d run examples/hello.prg      # load, reset to BASIC 65, type SYS 8205
m65d attach && m65d peek '$FD' 2 # cc45's exit status: 2A 00 = 42
m65d call '$C000' 0 1 2 3        # JSR in remote mode; prints the registers
m65d type 'LIST\r'
m65d bench 128                   # with -w 32: ~2.2 MB/s write, ~670 KB/s read over Wi-Fi
```

## m65xdisplay

```sh
m65xdisplay -- xclock -update 1     # starts Xvfb on a free :N and mirrors it
DISPLAY=:N xeyes                   # or DISPLAY=localhost:N (TCP 6000+N)
m65xdisplay --pattern               # no X: a test pattern
m65xdisplay --wayland -- gnome-calculator   # the MEGA65 as a Wayland compositor
```

Options:

| Option | Meaning |
| --- | --- |
| `-d N` | Display number |
| `--server xvfb\|xephyr\|none` | `none` mirrors a server already on `:N` |
| `--mouse-port 1\|2` | Where the 1351 mouse is |
| `--dither` | Ordered dithering |
| `--fps N` | Most frames per second (default 60) |
| `-w N` | Packets in flight (default 32) |
| `--tiles auto\|packed\|raw` | How tiles of 2-4 colours are sent (below) |
| `--link MB` | The link's speed for `--tiles auto` (default 2 MB/s) |
| `-v` | Log statistics |
| `--pattern` | A test pattern, no X |
| `--bench scroll\|drag\|video\|all [N]` | Time N busy frames, no X |
| `--verify` | After `--bench`: read the screen back and compare |
| `--selftest` | Check the MEGA65's tile unpacking |
| `--wayland` | Be a Wayland compositor (below) instead of mirroring X |
| `--shared-bus` | With `--wayland`: run the client on your own D-Bus session |
| `--headless` | With `--wayland`: no MEGA65 (for `--script` and `--dump`) |
| `--script FILE` | With `--wayland`: scripted input (below) |
| `--dump F.ppm` | Write the last screen to a PPM file at the end |

`m65xdisplay` refuses to start a server on a display number that is in use.

How it works:

- DAMAGE says when the screen changed. It is then read through MIT-SHM (the
  pointer is drawn in from XFIXES) and mapped to a fixed palette: a 6x6x6
  colour cube and 23 greys, in colours 16-254.
- The screen is cut into 8x8 tiles. Identical tiles share one slot of the
  VIC-IV's full-colour character memory (3883 slots in bank 0, bank 1 and
  banks 4-5; the ROM banks are left alone). A frame costs the new tiles plus
  2 bytes for each changed cell.
- A frame is one stream of packets. Each cell's screen-map entry goes in the
  packet that carries its tile or a later one, so a cell never shows a slot
  before its pixels arrive. A slot freed in a frame is reused in that frame
  only when nothing else is free.

The MEGA65 side is `x/resident.s45`, loaded at `$C000` once. Its `init` sets
up the mode (and the CPU at 40 MHz). `x/xdisplay.s45`, the per-packet
ethlet, calls its command loop:

| Command | Bytes | What it does |
| --- | --- | --- |
| `TILE1` | 4 | One-colour tile: DMA fill |
| `TILE2` | 13 | Two colours, 1 bit a pixel |
| `TILE4` | 23 | Up to four colours, two bit-planes |
| `TILE8` | 67 | Any tile: DMA copy |
| `MAP` | 4 + 2n | n screen-map entries |
| `COPY`/`FILL` | | Anywhere (init) |

`TILE2` and `TILE4` are unpacked with the 45GS02's 32-bit instructions,
4 pixels at a time. Every reply carries up to four keys from `$D610`, the
modifiers, the mouse pots and the joystick lines. They become XTEST key,
motion and button events.

### Speed

The reply to a display packet is short: only its first 384 bytes (code and
header) come back. The request ends with a word that keeps the shorter
reply's UDP checksum right (`Packet::shorten`), and it sends only the bytes
it uses.

What a tile costs (measured, MEGA65 at 40 MHz):

| Command | MEGA65 time |
| --- | --- |
| `TILE1` | about 10 µs |
| `TILE2` | about 44 µs |
| `TILE4` | about 95 µs |
| `TILE8` | about 8 µs (DMA) |
| `MAP` | about 5 µs a command |

While it works, the MEGA65 holds only a few incoming frames, so its time and
the link's add up. On a link faster than about 1.5 MB/s a raw `TILE8` is the
cheaper choice, and `--tiles auto` picks it. Packed tiles pay on slow links.

`--bench all --verify` over Wi-Fi (about 2.3 MB/s, window 32):

| Scene | Frames/s |
| --- | --- |
| A full screen of text scrolling a line a frame | 65-70 |
| A 320x240 window dragged | about 31 |
| 320x200 video | about 25 |

In every scene, the screen read back afterwards matched the last frame.

### Wayland

With `--wayland`, `m65xdisplay` is itself a small Wayland compositor, on the
socket `m65-N` in `$XDG_RUNTIME_DIR`:

```sh
m65xdisplay --wayland -- gnome-calculator
WAYLAND_DISPLAY=m65-0 some-app      # more clients, from another shell
```

- It offers `wl_compositor`, `wl_subcompositor`, `wl_shm`, `wl_seat`,
  `wl_output` (640x400), a stub `wl_data_device_manager` and `xdg_wm_base`
  (toplevels and popups). Clients draw into shared memory: there is no GPU
  path, so the client is started with GTK, Qt, SDL and Mesa told to render in
  software.
- Window management is simple. A new window is centred and focused, and a
  click raises and focuses it. A client's own title bar can move, maximize
  and close its window. Popups are placed as the client asks, kept on the
  screen, and dismissed by a click outside.
- The MEGA65's keys arrive through a US keymap. Key repeat is off.
- The client gets no `DISPLAY`, so it cannot fall back to X, and by default
  its own D-Bus session, which starts no services. A single-instance app then
  opens here rather than handing over to a copy on your desktop, and desktop
  portals and keyrings are left alone. `--shared-bus` turns this off.

A script for `--script` has one command per line (`#` starts a comment):

| Command | What it does |
| --- | --- |
| `wait MS` | Wait before the next line |
| `move X Y` | Move the pointer |
| `click`, `press`, `release` [`right`] | Mouse button |
| `key [ctrl+]NAME` | A key by its xkb name (`Return`, `Tab`, `a`) |
| `type TEXT` | Type the rest of the line |
| `dump F.ppm` | Write the screen to a PPM file |
| `quit` | Stop |

With `--headless` no MEGA65 is needed, so the compositor and a client can be
checked by script and dumps alone:

```sh
m65xdisplay --wayland --headless --script calc.txt -- gnome-calculator
```

`make check-wayland` does this with a test client of its own
(`tests/wayland/client.py`, GTK 4), which logs what it receives. The check
covers clicks, a right click, typing with Shift and Ctrl, a popup dismissed
and then used, a drag by the window's handle and a click where it went,
maximize, restore and close. The log has to match, and the screen has to be
empty again at the end. It takes about 15 seconds and is skipped if Python
has no GTK 4.

Tested with gnome-calculator (GTK 4), m65display-gui (GTK 3) and xcalc (under
X). With a MEGA65, `--verify` checks the screen at the end in both modes.

## m65display-gui

| Tab | What it does |
| --- | --- |
| **Memory** | Any 28-bit address, with bookmarks for the screen, colour RAM, VIC-IV, SID and CIA. Paging. Editing a byte writes it. |
| **Programs** | Load a `.prg`; *Load & Run* (reset + typed `SYS`); *Load & Jump*. **Call** a routine with A/X/Y/Z and see the registers it returns. **Results:** the cc45 exit status at `$FD/$FE`, and the screen as text. |
| **Keyboard** | Type on the MEGA65. |

## The protocol

Every packet is 1408 bytes of UDP payload (layout: `ethlets/layout.s45`):

| Offset | Contents |
| --- | --- |
| `$000` | Code |
| `$140` | Header: seq, op, flags, address, length, arguments, results |
| `$180` | 1024 bytes of data |

The reply is the packet turned around (MACs, IPs and ports swapped) by
`reply_prep` in `ethlets/common.s45`, with some fields changed. The MEGA65
does not recompute the UDP checksum, so each ethlet keeps it valid:

- **write** — the reply is unchanged.
- **read** — the request's data area is an identity table. The copy loop adds
  each byte with `ADC table,X`, so no scratch RAM is needed, and it sums what
  it copies into a compensation word.
- **call** — every result byte is written next to its complement (each pair
  adds `$FFFF`, nothing).

| Ethlet | What it does |
| --- | --- |
| `ping` | Echo |
| `read` | Up to 1024 bytes from any 28-bit address (CPU, 32-bit pointers) |
| `write` | DMA from the packet to any address (optionally into the ROM area) |
| `call` | JSR with A/X/Y/Z; two replies: "started", then the registers |
| `jump` | Clear MAP, JMP (leaves remote mode) |
| `reset` | Restore the VIC state, `JMP ($FFFC)` with the C64 map, as the hypervisor does |

Up to `Options::window` packets (default 16; `m65xdisplay` uses 32) are in
flight. Each is resent until its sequence number comes back. `call` is never
resent once it has started.

## Limits

- `call` runs under ETHLOAD's memory map. The routine must leave `$6000-$9FFF`
  mapped and return with RTS.
- `run` relies on the ROM's reset keeping the program's memory (it does, apart
  from what BASIC's NEW touches). The default 3.5 s wait for READY can be
  changed. A BASIC program (no `SYS` line) needs its first two bytes intact
  for `RUN`.
- Attaching (remote mode) stops the running program; its memory can then be
  read, but it cannot be resumed.
- The X display is a mirror of a real X server, so it shows what that server
  draws, at the palette's precision.
- The Wayland compositor has no GPU buffers (dmabuf, EGL), no clipboard
  between clients, no window resizing by dragging edges and no key repeat.
