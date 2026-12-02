<!-- SPDX-License-Identifier: MIT -->
<!-- Copyright (c) 2026 The RadioFoundry Authors -->

# Pin probe: a board's pin map from the hardware

How the clean side establishes a radio's pin map when no spec writer has recorded it. It uses no vendor firmware:
every pin assignment is accepted only when a chip on the board answers through that pin, or when a pin's level
follows a key the person at the radio presses. The result is a fact about the hardware, measured on the radio, and is
recorded with its evidence on the radio's bring-up page.

Status (2026-12-01): built for GD32F30x (`stub/pinprobe`, `tools/pinprobe.py`), host self-test only. Not yet run on a
radio.

| Part | Where |
|---|---|
| The image | `stub/pinprobe/` (`make -C stub/pinprobe APP_BASE=<the bootloader's end>`), sharing the flash stub's USB driver (`stub/gd32f30x/gd32stub_usb.c`) |
| The host tool | `tools/pinprobe.py`: install and restore through the vendor update mode, `info`, `watch`, `spi-id`, `wire3-read` |

## 1. Clean-room position

[CLEANROOM.md](../CLEANROOM.md) lets implementers work from `docs/`, datasheets, manuals and public standards. This
method adds one more input, measurement of the radio itself, and keeps out everything else:

| Input | Used | Why it is clean |
|---|---|---|
| A hypothesis: a related radio's pin map in `docs/spec/hardware-*.md` | yes | Prose written by the spec side for implementers; it only says where to look first. A hypothesis is never recorded as a fact until the hardware confirms it |
| MCU, flash, display, RF and codec datasheets | yes | Public datasheets: the commands each chip answers (a flash JEDEC ID, an RF chip's ID register, a display's init) |
| The person at the radio pressing keys | yes | Observation of the hardware |
| What the probe reads back from the pins | yes | Observation of the hardware |
| The vendor firmware image | **no** | Never opened, searched, disassembled or run under a debugger. When a stock image must be written back to restore the radio, the update tool handles it as an opaque file |
| Another aftermarket or GPL firmware's source | **no** | CLEANROOM.md |
| Register snapshots of the vendor firmware while it runs (SWD) | **no** | The pin configuration the vendor code chose is a product of that code; reading it is reading the firmware's work. The probe measures the board, not the firmware |

## 2. What the probe is

A small MCU image, installed in the vendor update mode in place of the application, that speaks to a host over the
MCU's USB device. It holds no board knowledge. The host script sends the experiments; the image runs them and
returns what it measured.

| Part | Behavior |
|---|---|
| USB pull-up | The GD32F30x USB core has no D+ pull-up of its own. A board that switches its pull-up with a GPIO shows the host nothing until that pin is driven, so the one board fact the image takes is that pin and its level, at build time (`USB_PULLUP=PE2:1`). It is driven from the start and denied to every operation. A wrong guess only means the host sees nothing; the vendor update mode is still there |
| Start | Every peripheral is reset (a DAC drives its pin whatever the GPIO mode), the core runs from the internal oscillator (60 MHz, no crystal assumed) and USB from IRC48M. Every GPIO is set to floating input, the state the MCU is in at every reset, except the USB data pins and the SWD pins (kept for recovery; JTAG is turned off, which frees its three other pins). No timer, DAC or ADC output is enabled |
| Commands | Info (MCU ID code, flash size, unique ID); snapshot (every port's input levels); watch (report each input change); a batch of pin operations run in one request: set mode, drive high or low, read a port, wait microseconds |
| Refusals | The image refuses to make a pin an output unless the host named it in the session's allow list first, and it refuses the pins on its deny list in every case (the transmit path, below) |
| Never | It has no code that erases or programs internal flash, the option bytes or an external flash chip. It sends only read commands to a flash chip (JEDEC ID, read) |

## 3. Order and evidence

Each step is accepted only on the evidence in the last column. A step without its evidence leaves the pins unknown.

| Step | Pins driven | Evidence accepted |
|---|---|---|
| 1. Inputs | none | A pin whose level changes when, and only when, the person presses or releases one named key (or PTT, or turns the knob). Repeated at least twice per key |
| 2. External flash | the hypothesized chip select, clock and data out | The JEDEC ID read (0x9F) returns a manufacturer and device the flash datasheet lists; the same bytes on three reads; nothing on other candidate pins |
| 3. RF chip | the hypothesized 3-wire select, clock and data | The chip's ID register reads its datasheet value |
| 4. Display | the hypothesized bus, data/command, chip select, write strobe and reset | The panel visibly changes on the display controller's datasheet commands (sleep out, display on, a fill); the person at the radio confirms it |
| 5. DMR baseband | the hypothesized host port strobes and data | The baseband's datasheet status answer after reset |
| 6. Others | one output at a time, only if its role can be checked | An effect the person can see or measure (backlight, LED), and only for pins not on the deny list |

## 4. Safety

| Rule | Why |
|---|---|
| The transmit path stays off: the hypothesized PA enables, APC DAC and the pins next to them are on the deny list and stay inputs | No step needs RF output; a wrong guess must not key a transmitter |
| A dummy load on the antenna connector for every session | A second guard on the same risk |
| Only pins the host allowed for this step may become outputs; all return to input at the step's end | Two outputs driving one line damages neither MCU nor chip for long only if the contention is brief |
| Flash: read commands only | The radio's calibration and codeplug live there |
| The person at the radio starts each session; the radio is restored to its stock firmware with the vendor update mode | No hardware without the owner (AGENTS.md rule 8) |

## 5. Records

The bring-up page of the radio keeps, for each pin: its role, the step, the date, and the evidence (the bytes read,
or the key and the level change). It also keeps the session log: which inputs were used, and the statement that no
vendor firmware was opened.

## 6. Lines found by their effect, under the port's own firmware

Some lines can't be found by the probe's steps: they only matter once the radio runs (a receiver's front end, an
audio switch). They are found from RadioFoundry's own bench builds and the debug link, by the same rule as section 3:
a line is accepted only on an effect measured or heard, one change at a time, and every change put back after. As with
the probe, nothing here reads, runs or takes apart the vendor firmware; the stock firmware is only run as a radio, to
compare its behavior.

| Method | How | Evidence accepted |
|---|---|---|
| Stock comparison | Put the stock firmware back and use the radio as a user would, in the same place and on the same signal | A difference in what the radio does (a signal shown at full strength under stock, at the noise floor under the port) puts the fault in the port's setup rather than the board |
| Register or pin search against a live signal | A host script flips one bit of a chip register (or one line's state) and alternates it with the old value several times (A B A B), scoring the difference of the received level; a flip is kept only if it wins twice. A steady signal on the channel (a busy hotspot) is the yardstick. A chip that stops answering, or whose level falls, is restarted and the bit put on a list not to try again | The level rises on the signal's own frequency and not on an empty channel nearby (an empty channel shows that a rise isn't noise or a spur) |
| Ear tests | One setting changed through the debug link, then the person listens | What the person hears changes with that setting and only with it (a whistle stops when a microphone is covered: acoustic feedback) |
| Self-stepping hunt | When the USB plug cuts the speaker, nothing can be changed while someone listens. A bench build steps through the candidate settings by itself, one at a time, and draws the step's number large on the screen; each step holds until a call has played for a set time. The person notes the numbers where something is heard | Heard at that step and not at the steps around it; then the setting confirmed alone |

The transmit path's lines and the chip's transmit bit stay out of every search, which checks the transmit bit on every
sample and stops if it is ever set.
