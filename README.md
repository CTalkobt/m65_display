# m65xdisplay — a MEGA65 as an X display, over Ethernet

The project is built on `innards`, a C++17 library (no dependencies) that
talks directly to a MEGA65's hardware over Ethernet. It can read and write any
28-bit address, call routines, jump, reset, and type on the keyboard. Two
programs are built on it:

- **`m65xdisplay`** — the MEGA65 as an X display: X clients on your PC draw on
  the MEGA65's screen (640x400, 256 colours). The MEGA65's keyboard and 1351
  mouse drive them.
- **`innards-gui`** — a memory browser and program runner (wxWidgets).

There is also `m65i`, a command-line tool for the library.

The on-MEGA65 code ("ethlets") is 45GS02 assembly, assembled with the cc45
suite's `ca45`.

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
make            # libinnards.a, m65i, m65xdisplay, innards-gui, into build/
make test       # host-side tests (no MEGA65 needed)
make ethlets    # reassemble the ethlets (needs ca45)
```

- `m65xdisplay` needs the X11, Xext, Xdamage, Xfixes and Xtst development
  libraries, and an X server binary to run: `Xvfb` (or `Xephyr`).
- `innards-gui` needs wxWidgets 3.x (`wx-config`).

The generated headers (`include/innards/ethlets_gen.hpp`,
`x/xdisplay_gen.hpp`) are kept in the tree, so `ca45` is only needed when an
ethlet changes. With `ca45` on the PATH, `make` remakes them by itself.

## m65i

```sh
export M65_TARGET='fe80::54bc:3eff:fe93:784f%eth0'   # or -t ...; else discovered
m65i discover
m65i peek '$FFD3000' 64          # VIC-IV registers
m65i poke '$0800' 1 2 3
m65i run examples/hello.prg      # load, reset to BASIC 65, type SYS 8205
m65i attach && m65i peek '$FD' 2 # cc45's exit status: 2A 00 = 42
m65i call '$C000' 0 1 2 3        # JSR in remote mode; prints the registers
m65i type 'LIST\r'
m65i bench 128                   # with -w 32: ~2.2 MB/s write, ~670 KB/s read over Wi-Fi
```

## m65xdisplay

```sh
m65xdisplay -- xclock -update 1     # starts Xvfb on a free :N and mirrors it
DISPLAY=:N xeyes                   # or DISPLAY=localhost:N (TCP 6000+N)
m65xdisplay --pattern               # no X: a test pattern
```

Options:

| Option | Meaning |
| --- | --- |
| `-d N` | Display number |
| `--server xvfb\|xephyr\|none` | `none` mirrors a server already on `:N` |
| `--mouse-port 1\|2` | Where the 1351 mouse is |
| `--dither` | Ordered dithering |
| `--fps N` | Frames per second |
| `-v` | Log statistics |

`m65xdisplay` refuses to start a server on a display number that is in use.

How it works:

- DAMAGE says when the screen changed. It is then read through MIT-SHM (the
  pointer is drawn in from XFIXES) and mapped to a fixed palette: a 6x6x6
  colour cube and 23 greys, in colours 16-254.
- The screen is cut into 8x8 tiles. Identical tiles share one slot of the
  VIC-IV's full-colour character memory (3904 slots in bank 0, bank 1 and
  banks 4-5; the ROM banks are left alone). A frame costs the new tiles plus
  2 bytes for each changed cell.
- The tiles are sent first, then the screen map, so a cell never shows a slot
  before its pixels arrive.

The MEGA65 side is `x/resident.s45`, loaded at `$C000` once: its `init` sets
up the mode, and `x/xdisplay.s45`, the per-packet ethlet, calls its command
loop (COPY/FILL by DMA). Every reply carries up to four keys from `$D610`,
the modifiers, the mouse pots and the joystick lines. They become XTEST key,
motion and button events.

## innards-gui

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

Up to `Options::window` packets (default 16) are in flight; each is resent
until its sequence number comes back. `call` is never resent once it has
started.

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
