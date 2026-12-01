#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 The RadioFoundry Authors
"""pinprobe: measure a radio's pin map with the pin probe image (docs/spec/pin-probe.md, stub/pinprobe).

    pinprobe.py install --port P --model M --app-base A IMAGE    write the probe in the vendor update mode
    pinprobe.py update-id --port P                                in the update mode: the radio's model, write nothing
    pinprobe.py restore-stock --port P FILE.CDD                   write the stock firmware back (its .CDI, .spi beside it)
    pinprobe.py info --port P                                     MCU ID code, flash size, UID, deny and allow lists
    pinprobe.py watch --port P [--pull PIN,...] [--deny PIN,...]  print every input change (keys, PTT, knob)
    pinprobe.py spi-id --port P --cs PIN --clk PIN --mosi PIN --miso PIN --deny PIN,...
    pinprobe.py wire3-read --port P --sel PIN --clk PIN --sdio PIN --reg N --deny PIN,...
    pinprobe.py matrix --port P --rows PIN,... --sense PIN,... --deny PIN,...   a key matrix: rows pulled low in turn
    pinprobe.py row-scan --port P --row PIN --deny PIN,...        pull one row low (open drain): which pins follow it
    pinprobe.py drive --port P --pin PIN --level 0|1 --seconds N --deny PIN,...   hold one output (a light, an LED)
    pinprobe.py lcd-fill --port P --data PE7 --dc PIN --cs PIN --wr PIN --rd PIN --rst PIN [--light PIN] --color RGB565
                                                                  a display controller on an 8-bit 8080 bus: datasheet
                                                                  init (ST7735S command set), then one color
    pinprobe.py sct-boot --port P --stock FILE.CDD --deny PIN,...  an SCT3258 on a host port (defaults: the pins its
                                                                  hardware page gives): reset, the
                                                                  boot block from the user's own stock file (by its
                                                                  hash, never shown or kept), then the chip's answer
    pinprobe.py i2c-scan --port P --scl PIN --sda PIN --deny PIN,...        which 7-bit addresses ACK (address only)
    pinprobe.py i2c-read --port P --scl PIN --sda PIN --addr A --reg R [--count N] --deny PIN,...
    pinprobe.py hxtal --port P                                    the MCU crystal's frequency, measured (probe v2)
    pinprobe.py reset --port P                                    restart the probe
    pinprobe.py --self-test

Every command needs --port: the tool never picks a port itself. Pins are named like PB8. --deny pins are refused by
the probe for the rest of its run (until it restarts), whatever is asked later; a command that drives pins needs them.
Pins a command drives are released to floating input when it ends.

The install and restore commands use the AnyTone update protocol (tools/rfoundry/rfoundry/anytone.py): the radio must
be in its update mode, and its model answer must be the one given with --model, or nothing is written.
"""
import argparse
import hashlib
import os
import struct
import sys
import time

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "rfoundry"))

PORTS = "ABCDE"
OP_INFO, OP_SNAP, OP_DENY, OP_ALLOW, OP_BATCH, OP_RESET, OP_HXTAL = 1, 2, 3, 4, 5, 6, 7
STATUS = {0: "ok", 1: "malformed", 2: "refused (pin not allowed, or denied)", 3: "unknown op", 4: "reply full"}
M_FLOAT, M_PULLDOWN, M_PULLUP, M_OUT_PP, M_OUT_OD = 0, 1, 2, 3, 4
RESET_MAGIC = 0x52534554


class ProbeError(Exception):
    pass


def pin(name):
    """'PB8' -> (1, 8)"""
    n = name.strip().upper()
    if len(n) < 3 or n[0] != "P" or n[1] not in PORTS or not n[2:].isdigit() or int(n[2:]) > 15:
        raise ProbeError("not a pin name: %r (PA0..PE15)" % name)
    return PORTS.index(n[1]), int(n[2:])


def pin_name(p, b):
    return "P%s%d" % (PORTS[p], b)


def pins(text):
    return [pin(t) for t in text.split(",") if t.strip()] if text else []


def masks(pl):
    m = [0] * len(PORTS)
    for p, b in pl:
        m[p] |= 1 << b
    return m


def pack_masks(m):
    return struct.pack("<%dH" % len(PORTS), *m)


def request(op, payload=b""):
    return b"P" + struct.pack("<H", 1 + len(payload)) + bytes([op]) + payload


class Batch:
    """Pin operations run in one request (pinprobe_main.c, batch())"""

    def __init__(self):
        self.b = bytearray()
        self.reads = 0

    def mode(self, pn, mode):
        self.b += bytes([ord("M"), pn[0], pn[1], mode])
        return self

    def level(self, pn, high):
        self.b += bytes([ord("H" if high else "L"), pn[0]]) + struct.pack("<H", 1 << pn[1])
        return self

    def read(self, port):
        self.b += bytes([ord("R"), port])
        self.reads += 1
        return self

    def delay(self, us):
        self.b += bytes([ord("D")]) + struct.pack("<H", us)
        return self


class Probe:
    def __init__(self, port):
        self.port = port

    def call(self, op, payload=b""):
        self.port.reset_input_buffer()
        self.port.write(request(op, payload))
        head = self._read(4)
        if len(head) != 4 or head[0:1] != b"p":
            raise ProbeError("no answer from the probe (%s): is it running, on this port?" % (head.hex() or "nothing"))
        n = struct.unpack_from("<H", head, 1)[0] - 1
        body = self._read(n)
        if len(body) != n:
            raise ProbeError("the probe's answer stopped short")
        if head[3] != 0:
            raise ProbeError("the probe answered: %s" % STATUS.get(head[3], head[3]))
        return body

    def _read(self, n, timeout=2.0):
        out = b""
        end = time.monotonic() + timeout
        while len(out) < n and time.monotonic() < end:
            out += self.port.read(n - len(out))
        return out

    def info(self):
        r = self.call(OP_INFO)
        if r[0:2] != b"PP":
            raise ProbeError("not the pin probe: %s" % r.hex())
        ver, nports = r[2], r[3]
        idcode, flash_kb = struct.unpack_from("<IH", r, 4)
        uid = r[10:22]
        hz = struct.unpack_from("<I", r, 22)[0]
        deny = struct.unpack_from("<%dH" % nports, r, 26)
        allow = struct.unpack_from("<%dH" % nports, r, 26 + 2 * nports)
        return {"version": ver, "idcode": idcode, "flash_kb": flash_kb, "uid": uid.hex(), "core_hz": hz,
                "deny": deny, "allow": allow}

    def snap(self):
        r = self.call(OP_SNAP)
        return [struct.unpack_from("<HHII", r, 12 * p) for p in range(len(PORTS))]

    def deny(self, pl):
        self.call(OP_DENY, pack_masks(masks(pl)))

    def allow(self, pl):
        self.call(OP_ALLOW, pack_masks(masks(pl)))

    def run(self, batch):
        r = self.call(OP_BATCH, bytes(batch.b))
        return list(struct.unpack("<%dH" % (len(r) // 2), r))

    def hxtal_hz(self):
        """The crystal's frequency against the host's USB frames (probe v2); 0 if it didn't start"""
        return struct.unpack("<I", self.call(OP_HXTAL))[0]

    def reset(self):
        self.call(OP_RESET, struct.pack("<I", RESET_MAGIC))


# ---------------------------------------------------------------------------------------------------------------
# experiments

def shift_out(bt, clk, data, byte, lsb_first=False):
    for i in range(8):
        bit = (byte >> i) & 1 if lsb_first else (byte >> (7 - i)) & 1
        bt.level(data, bit).delay(1).level(clk, 1).delay(1).level(clk, 0)


def shift_in(bt, clk, data, nbits):
    for _ in range(nbits):
        bt.level(clk, 1).delay(1).read(data[0]).level(clk, 0).delay(1)


def bits_from(reads, data, nbits):
    v = 0
    for w in reads[:nbits]:
        v = (v << 1) | ((w >> data[1]) & 1)
    return v


def spi_id(pr, cs, clk, mosi, miso, nbytes=4):
    """SPI mode 0 read ID: 9F, then nbytes. SPI NAND parts send a dummy byte first, NOR parts don't: both shown"""
    pr.allow([cs, clk, mosi])
    try:
        bt = Batch()
        bt.level(cs, 1).level(clk, 0).mode(cs, M_OUT_PP).mode(clk, M_OUT_PP).mode(mosi, M_OUT_PP).delay(10)
        bt.level(cs, 0).delay(2)
        shift_out(bt, clk, mosi, 0x9F)
        pr.run(bt)
        out = []
        for _ in range(nbytes):
            bt = Batch()
            shift_in(bt, clk, miso, 8)
            out.append(bits_from(pr.run(bt), miso, 8))
        pr.run(Batch().level(cs, 1))
        return bytes(out)
    finally:
        pr.allow([])


def wire3_read(pr, sel, clk, sdio, reg):
    """A 3-wire register read: select low, 8 address bits with bit 7 set (read), then 16 data bits, MSB first"""
    pr.allow([sel, clk, sdio])
    try:
        bt = Batch()
        bt.level(sel, 1).level(clk, 0).mode(sel, M_OUT_PP).mode(clk, M_OUT_PP).mode(sdio, M_OUT_PP).delay(10)
        bt.level(sel, 0).delay(2)
        shift_out(bt, clk, sdio, 0x80 | (reg & 0x7F))
        bt.mode(sdio, M_FLOAT).delay(2)
        shift_in(bt, clk, sdio, 16)
        bt.level(sel, 1)
        return bits_from(pr.run(bt), sdio, 16)
    finally:
        pr.allow([])


def watch(pr, pull, seconds, out=print):
    pr.allow(pull)
    try:
        if pull:
            bt = Batch()
            for pn in pull:
                bt.mode(pn, M_PULLUP)
            pr.run(bt)
        last = [s[0] for s in pr.snap()]
        out("watching %d s; press each key in turn (Ctrl-C to stop)" % seconds)
        end = time.monotonic() + seconds
        while time.monotonic() < end:
            now = [s[0] for s in pr.snap()]
            for p in range(len(PORTS)):
                diff = now[p] ^ last[p]
                for b in range(16):
                    if diff >> b & 1:
                        out("%8.2f  %-5s %d -> %d" % (seconds - (end - time.monotonic()), pin_name(p, b),
                                                     last[p] >> b & 1, now[p] >> b & 1))
            last = now
            time.sleep(0.01)
    finally:
        pr.allow([])


def matrix_scan(pr, rows, sense):
    """One pass: each row pulled low in turn (open drain: the probe never drives a row high), the sense ports read.
    Returns the set of (row, sense) pairs that read low"""
    ports = sorted({p for p, _ in sense})
    bt = Batch()
    for r in rows:
        bt.level(r, 0).mode(r, M_OUT_OD).delay(30)
        for p in ports:
            bt.read(p)
        bt.mode(r, M_FLOAT).delay(30)
    words = pr.run(bt)
    hits = set()
    for i, r in enumerate(rows):
        got = dict(zip(ports, words[i * len(ports):(i + 1) * len(ports)]))
        for sp in sense:
            if not got[sp[0]] >> sp[1] & 1:
                hits.add((r, sp))
    return hits


def matrix(pr, rows, sense, seconds, out=print):
    """Report every row and sense pair that closes or opens. A sense line low with no row pulled (a key to ground, or
    a line held low) shows in every row: those pairs are reported once as 'ground'"""
    pr.allow(rows + sense)
    try:
        bt = Batch()
        for sp in sense:
            bt.mode(sp, M_PULLUP)
        pr.run(bt)
        last = set()
        out("scanning %d s: rows %s, sense %s" % (seconds, ",".join(pin_name(*r) for r in rows),
                                                 ",".join(pin_name(*x) for x in sense)))
        end = time.monotonic() + seconds
        while time.monotonic() < end:
            now = matrix_scan(pr, rows, sense)
            t = seconds - (end - time.monotonic())
            for pair in sorted(now - last):
                out("%8.2f  closed  row %-5s sense %s" % (t, pin_name(*pair[0]), pin_name(*pair[1])))
            for pair in sorted(last - now):
                out("%8.2f  opened  row %-5s sense %s" % (t, pin_name(*pair[0]), pin_name(*pair[1])))
            last = now
            time.sleep(0.01)
    finally:
        pr.allow([])


def row_scan(pr, row, seconds, out=print):
    """Pull one row low (open drain) and back, over and over, and report each pin on any port that reads low only while
    the row is low: a key held between that row and a line the board holds high"""
    pr.allow([row])
    seen = set()
    try:
        out("scanning row %s for %d s: hold the key" % (pin_name(*row), seconds))
        end = time.monotonic() + seconds
        while time.monotonic() < end:
            bt = Batch()
            for p in range(len(PORTS)):
                bt.read(p)
            bt.level(row, 0).mode(row, M_OUT_OD).delay(50)
            for p in range(len(PORTS)):
                bt.read(p)
            bt.mode(row, M_FLOAT).delay(50)
            w = pr.run(bt)
            for p in range(len(PORTS)):
                drop = w[p] & ~w[len(PORTS) + p] & 0xFFFF
                for b in range(16):
                    if drop >> b & 1 and (p, b) != row and (p, b) not in seen:
                        seen.add((p, b))
                        out("%8.2f  %s low while %s is low" % (seconds - (end - time.monotonic()), pin_name(p, b),
                                                              pin_name(*row)))
            time.sleep(0.02)
    finally:
        pr.allow([])
    return seen


def drive(pr, pn, level, seconds, out=print):
    pr.allow([pn])
    try:
        pr.run(Batch().level(pn, level).mode(pn, M_OUT_PP))
        out("%s held %s for %d s" % (pin_name(*pn), "high" if level else "low", seconds))
        time.sleep(seconds)
    finally:
        pr.allow([])


class Bus8080:
    """An 8-bit 8080 write-only bus on the probe: 8 data pins in a row on one port from `data` (bit 0 there), a
    data/command select (low = command), chip select and write strobe (active low), read strobe held high"""

    def __init__(self, pr, data, dc, cs, wr, rd):
        self.pr, self.data, self.dc, self.cs, self.wr, self.rd = pr, data, dc, cs, wr, rd
        self.port, self.shift = data
        if self.shift > 8:
            raise ProbeError("the data bus needs 8 pins in a row from %s" % pin_name(*data))
        self.pins = [(self.port, self.shift + i) for i in range(8)] + [dc, cs, wr, rd]

    def start(self):
        bt = Batch()
        for pn in (self.cs, self.wr, self.rd):
            bt.level(pn, 1)
        for pn in self.pins:
            bt.mode(pn, M_OUT_PP)
        self.pr.run(bt)

    def _byte(self, bt, v):
        hi, lo = (v & 0xFF) << self.shift, (~v & 0xFF) << self.shift
        bt.b += bytes([ord("H"), self.port]) + struct.pack("<H", hi) if hi else b""
        bt.b += bytes([ord("L"), self.port]) + struct.pack("<H", lo) if lo else b""
        bt.level(self.wr, 0).level(self.wr, 1)

    def write(self, cmd, params=b""):
        bt = Batch().level(self.cs, 0).level(self.dc, 0)
        self._byte(bt, cmd)
        bt.level(self.dc, 1)
        for v in params:
            self._byte(bt, v)
        bt.level(self.cs, 1)
        self.pr.run(bt)

    def data_repeat(self, pattern, count, chunk=60):
        """`pattern` bytes written `count` times as data, in batches that fit the probe's request"""
        per = max(1, chunk // len(pattern))
        left = count
        while left > 0:
            n = min(per, left)
            bt = Batch().level(self.cs, 0).level(self.dc, 1)
            for _ in range(n):
                for v in pattern:
                    self._byte(bt, v)
            bt.level(self.cs, 1)
            self.pr.run(bt)
            left -= n


def lcd_fill(pr, bus, rst, light, color, width, height, hold, out=print):
    """ST7735S datasheet sequence: hardware reset, SWRESET, SLPOUT, COLMOD 16 bit, DISPON, then the whole window in
    one RGB565 color. Holds the result (and the light) for `hold` seconds"""
    pr.allow(bus.pins + [rst] + ([light] if light else []))
    try:
        bus.start()
        pr.run(Batch().level(rst, 1).mode(rst, M_OUT_PP).delay(1000).level(rst, 0).delay(20000).level(rst, 1))
        time.sleep(0.15)
        if light:
            pr.run(Batch().level(light, 1).mode(light, M_OUT_PP))
        bus.write(0x01)				# SWRESET
        time.sleep(0.15)
        bus.write(0x11)				# SLPOUT
        time.sleep(0.15)
        bus.write(0x3A, b"\x05")			# COLMOD: 16 bits per pixel
        bus.write(0x29)				# DISPON
        bus.write(0x2A, struct.pack(">HH", 0, width - 1))	# CASET
        bus.write(0x2B, struct.pack(">HH", 0, height - 1))	# RASET
        bus.write(0x2C)				# RAMWR
        t0 = time.monotonic()
        bus.data_repeat(struct.pack(">H", color), width * height)
        out("filled %dx%d with 0x%04X in %.1f s; holding %d s" % (width, height, color, time.monotonic() - t0, hold))
        time.sleep(hold)
    finally:
        pr.allow([])


class I2C:
    """A bit-banged I2C master on two open-drain pins: the probe only ever pulls a line low or lets it go"""

    def __init__(self, pr, scl, sda, us=5):
        self.pr, self.scl, self.sda, self.us = pr, scl, sda, us

    def start_bus(self):
        self.pr.allow([self.scl, self.sda])
        self.pr.run(Batch().level(self.scl, 1).level(self.sda, 1).mode(self.scl, M_OUT_OD).mode(self.sda, M_OUT_OD)
                    .delay(50))

    def idle(self):
        w = self.pr.run(Batch().read(self.scl[0]).read(self.sda[0]))
        return w[0] >> self.scl[1] & 1, w[1] >> self.sda[1] & 1

    def _start(self, bt):
        bt.level(self.sda, 1).level(self.scl, 1).delay(self.us).level(self.sda, 0).delay(self.us).level(self.scl, 0)

    def _stop(self, bt):
        bt.level(self.sda, 0).delay(self.us).level(self.scl, 1).delay(self.us).level(self.sda, 1).delay(self.us)

    def _write(self, bt, v):
        for i in range(8):
            bt.level(self.sda, v >> (7 - i) & 1).delay(self.us).level(self.scl, 1).delay(self.us).level(self.scl, 0)
        bt.level(self.sda, 1).delay(self.us).level(self.scl, 1).delay(self.us).read(self.sda[0]).level(self.scl, 0)

    def _read(self, bt, ack):
        bt.level(self.sda, 1)
        for _ in range(8):
            bt.delay(self.us).level(self.scl, 1).delay(self.us).read(self.sda[0]).level(self.scl, 0)
        bt.level(self.sda, 0 if ack else 1).delay(self.us).level(self.scl, 1).delay(self.us).level(self.scl, 0)
        bt.level(self.sda, 1)

    def _bit(self, w):
        return w >> self.sda[1] & 1

    def probe(self, addr):
        bt = Batch()
        self._start(bt)
        self._write(bt, addr << 1)
        self._stop(bt)
        return self._bit(self.pr.run(bt)[0]) == 0

    def read_regs(self, addr, reg, count):
        """Write the register number, repeated START, read `count` bytes. None if the address or register isn't ACKed"""
        bt = Batch()
        self._start(bt)
        self._write(bt, addr << 1)
        self._write(bt, reg)
        self._start(bt)
        self._write(bt, addr << 1 | 1)
        for i in range(count):
            self._read(bt, i < count - 1)
        self._stop(bt)
        w = self.pr.run(bt)
        if any(self._bit(x) for x in w[:3]):
            return None
        data = w[3:]
        return bytes(sum(self._bit(data[8 * k + i]) << (7 - i) for i in range(8)) for k in range(count))


class HostPort:
    """An SCT3258 host port (docs/spec/modem-sct.md 8), Intel mode, bit-banged: data on 8 pins in a row from `data`,
    chip select, write and read strobes (active low) and HOBIB (low: a word waits)"""

    def __init__(self, pr, data, cs, wr, rd, hobib):
        self.pr, self.cs, self.wr, self.rd, self.hobib = pr, cs, wr, rd, hobib
        self.port, self.shift = data
        self.data = [(self.port, self.shift + i) for i in range(8)]

    def data_dir(self, bt, out):
        for pn in self.data:
            bt.mode(pn, M_OUT_PP if out else M_PULLUP)

    def write(self, buf, chunk=40):
        """CS low for the whole transfer; per byte WR low, the data, WR high (docs/spec/modem-sct.md 8)"""
        bt = Batch()
        self.data_dir(bt, True)
        bt.level(self.cs, 0)
        self.pr.run(bt)
        for i in range(0, len(buf), chunk):
            bt = Batch()
            for v in buf[i:i + chunk]:
                bt.level(self.wr, 0).delay(1)
                hi, lo = v << self.shift, (~v & 0xFF) << self.shift
                if hi:
                    bt.b += bytes([ord("H"), self.port]) + struct.pack("<H", hi)
                if lo:
                    bt.b += bytes([ord("L"), self.port]) + struct.pack("<H", lo)
                bt.delay(1).level(self.wr, 1).delay(1)
            self.pr.run(bt)
        bt = Batch().level(self.cs, 1)
        self.data_dir(bt, False)
        self.pr.run(bt)

    def waiting(self):
        return not self.pr.run(Batch().read(self.hobib[0]))[0] >> self.hobib[1] & 1

    def read_word(self):
        bt = Batch()
        for _ in range(2):
            bt.level(self.cs, 0).level(self.rd, 0).delay(1).read(self.port).level(self.rd, 1).level(self.cs, 1).delay(1)
        return bytes(w >> self.shift & 0xFF for w in self.pr.run(bt))


def runs(b, word=2):
    """Bytes as hex words, a word repeated more than 3 times shown once with its count"""
    w = [b[i:i + word] for i in range(0, len(b), word)]
    out, i = [], 0
    while i < len(w):
        j = i
        while j < len(w) and w[j] == w[i]:
            j += 1
        out.append(w[i].hex(" ") + (" (x%d)" % (j - i) if j - i > 3 else ""))
        if j - i <= 3:
            out += [w[i].hex(" ")] * (j - i - 1)
        i = j
    return " | ".join(out)


def sct_boot(pr, hp, supply, pc6, strap, rstn, low_pins, block, wait_s=5.0, out=print):
    """The power-up the SCT board glue uses (docs/spec/modem-sct.md 8: supply on, strobes idle, the strap low through
    RSTN's rise), the boot block, then every
    word the chip offers until it goes quiet. Returns the bytes read"""
    ctl = [supply, pc6, strap, rstn, hp.cs, hp.wr, hp.rd] + list(low_pins)
    pr.allow(ctl + hp.data + [hp.hobib])
    try:
        bt = Batch()
        for pn in ctl:
            bt.level(pn, 0).mode(pn, M_OUT_PP)
        hp.data_dir(bt, True)
        for pn in hp.data:
            bt.level(pn, 0)
        pr.run(bt)
        time.sleep(0.3)				# supply and lines low: the chip starts from cold
        bt = Batch()
        hp.data_dir(bt, False)
        for pn in (supply, hp.cs, hp.wr, hp.rd, pc6):
            bt.level(pn, 1)
        bt.mode(hp.hobib, M_PULLUP)
        pr.run(bt)
        time.sleep(0.1)
        pr.run(Batch().level(rstn, 1))
        time.sleep(0.1)
        pr.run(Batch().level(rstn, 0))
        time.sleep(0.5)
        pr.run(Batch().level(rstn, 1).mode(strap, M_PULLDOWN))	# the chip latched the strap low: Intel bus
        time.sleep(0.1)
        out("reset done; HOBIB %s before the block" % ("low (a word waits)" if hp.waiting() else "high (idle)"))
        t0 = time.monotonic()
        hp.write(block)
        out("boot block sent (%d bytes, SHA-256 %s...) in %.1f s" % (len(block), hashlib.sha256(block).hexdigest()[:8],
                                                                   time.monotonic() - t0))
        got = b""
        end = time.monotonic() + wait_s
        while time.monotonic() < end:
            if hp.waiting():
                got += hp.read_word()
                end = max(end, time.monotonic() + 0.3)
            else:
                time.sleep(0.005)
        out("the chip answered %d bytes after %.2f s: %s" % (len(got), time.monotonic() - t0, runs(got) or "nothing"))
        return got
    finally:
        pr.allow([])


# ---------------------------------------------------------------------------------------------------------------
# install and restore, through the vendor update mode

def check_image(data, app_base):
    if len(data) < 8:
        raise ProbeError("the image is too short")
    sp, reset = struct.unpack_from("<II", data, 0)
    if not 0x20000000 < sp <= 0x20018000 or not app_base < (reset & ~1) < app_base + len(data) or not reset & 1:
        raise ProbeError("the image doesn't start with a vector table for 0x%08X (SP 0x%08X, reset 0x%08X)"
                         % (app_base, sp, reset))


def update_session(port, model_ok, log):
    from rfoundry import anytone as at
    radio = at.Radio(port, log=log)
    radio.hello()
    model, hw, ver = radio.identify()
    log("radio    model %s, hardware %d, bootloader %s" % (model, hw, ver))
    if not model_ok(model):
        raise ProbeError("the radio answers model %r: refusing, nothing written" % model)
    return radio


def confirm(what, yes):
    if yes:
        return
    if input("write %s? type yes: " % what).strip() != "yes":
        raise ProbeError("not confirmed: nothing written")


# ---------------------------------------------------------------------------------------------------------------

def open_port(path):
    import serial
    return serial.Serial(path, 921600, timeout=0.05, exclusive=True)	# one program per port


def self_test():
    assert pin("PB8") == (1, 8) and pin("pe15") == (4, 15) and pin_name(3, 2) == "PD2"
    for bad in ("PF1", "PA16", "B8", "P", "PAx"):
        try:
            pin(bad)
        except ProbeError:
            pass
        else:
            raise AssertionError(bad)
    assert masks([(0, 4), (0, 5), (4, 15)]) == [0x30, 0, 0, 0, 0x8000]
    assert request(OP_INFO) == b"P\x01\x00\x01"
    bt = Batch().mode((1, 8), M_OUT_PP).level((1, 8), 0).read(2).delay(5)
    assert bytes(bt.b) == b"M\x01\x08\x03L\x01\x00\x01R\x02D\x05\x00" and bt.reads == 1
    assert bits_from([0x0100, 0, 0x0100, 0x0100], (0, 8), 4) == 0b1011
    class Rec:
        def __init__(self):
            self.sent = []

        def run(self, b):
            self.sent.append(bytes(b.b))
            return []
    rec = Rec()
    bus = Bus8080(rec, (4, 7), (1, 10), (1, 12), (1, 13), (4, 15))
    bus.write(0x2C)
    assert rec.sent[0] == (b"L\x01\x00\x10" + b"L\x01\x00\x04" + b"H\x04" + struct.pack("<H", 0x2C << 7) +
                           b"L\x04" + struct.pack("<H", (~0x2C & 0xFF) << 7) + b"L\x01\x00\x20" +
                           b"H\x01\x00\x20" + b"H\x01\x00\x04" + b"H\x01\x00\x10"), rec.sent[0]
    img = struct.pack("<II", 0x20008000, 0x080041B1) + b"\0" * 0x400
    check_image(img, 0x08004000)
    try:
        check_image(img, 0x08006000)
    except ProbeError:
        pass
    else:
        raise AssertionError("an image for another base")
    assert runs(bytes.fromhex("0066" * 5 + "0084a961")) == "00 66 (x5) | 00 84 | a9 61", runs(bytes.fromhex("0066" * 5 + "0084a961"))
    print("pinprobe self-test passed")


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--self-test", action="store_true")
    sub = ap.add_subparsers(dest="cmd")

    def cmd(name, **kw):
        s = sub.add_parser(name, **kw)
        s.add_argument("--port", required=True, help="the probe's (or the radio's) USB serial port")
        return s

    s = cmd("install")
    s.add_argument("image")
    s.add_argument("--model", required=True, help="the model the radio must answer in update mode")
    s.add_argument("--app-base", required=True, type=lambda v: int(v, 0))
    s.add_argument("--stock", help="the radio's stock .CDD (its .CDI beside it): refuse unless --app-base is its address")
    s.add_argument("--yes", action="store_true")
    cmd("update-id")
    s = cmd("restore-stock")
    s.add_argument("cdd")
    s.add_argument("--yes", action="store_true")
    cmd("info")
    cmd("reset")
    cmd("hxtal")
    s = cmd("watch")
    s.add_argument("--pull", default="", help="pins to give pull-ups while watching")
    s.add_argument("--deny", default="")
    s.add_argument("--seconds", type=int, default=60)
    s = cmd("matrix")
    s.add_argument("--rows", required=True)
    s.add_argument("--sense", required=True)
    s.add_argument("--deny", required=True)
    s.add_argument("--seconds", type=int, default=600)
    s = cmd("row-scan")
    s.add_argument("--row", required=True)
    s.add_argument("--seconds", type=int, default=300)
    s.add_argument("--deny", required=True)
    s = cmd("sct-boot")
    s.add_argument("--stock", required=True, help="the radio's own stock .CDD: the boot block is found in it by hash")
    s.add_argument("--data", default="PD8")
    s.add_argument("--cs", default="PD2")
    s.add_argument("--wr", default="PD3")
    s.add_argument("--rd", default="PD4")
    s.add_argument("--hobib", default="PD5")
    s.add_argument("--rstn", default="PD6")
    s.add_argument("--supply", default="PA8")
    s.add_argument("--pc6", default="PC6", help="the line the reset sequence holds high")
    s.add_argument("--strap", default="PC12")
    s.add_argument("--low", default="PD1,PD7,PC7", help="lines the reset sequence holds low")
    s.add_argument("--deny", required=True)
    for name in ("i2c-scan", "i2c-read"):
        s = cmd(name)
        s.add_argument("--scl", required=True)
        s.add_argument("--sda", required=True)
        s.add_argument("--deny", required=True)
        if name == "i2c-read":
            s.add_argument("--addr", type=lambda v: int(v, 0), required=True)
            s.add_argument("--reg", type=lambda v: int(v, 0), default=0)
            s.add_argument("--count", type=int, default=2)
    s = cmd("drive")
    s.add_argument("--pin", required=True)
    s.add_argument("--level", type=int, choices=(0, 1), required=True)
    s.add_argument("--seconds", type=int, default=10)
    s.add_argument("--deny", required=True)
    s = cmd("lcd-fill")
    for k in ("data", "dc", "cs", "wr", "rd", "rst"):
        s.add_argument("--" + k, required=True)
    s.add_argument("--light")
    s.add_argument("--color", type=lambda v: int(v, 0), default=0xF800)
    s.add_argument("--width", type=int, default=128)
    s.add_argument("--height", type=int, default=160)
    s.add_argument("--hold", type=int, default=20)
    s.add_argument("--deny", required=True)
    s = cmd("spi-id")
    for k in ("cs", "clk", "mosi", "miso"):
        s.add_argument("--" + k, required=True)
    s.add_argument("--deny", required=True)
    s = cmd("wire3-read")
    for k in ("sel", "clk", "sdio"):
        s.add_argument("--" + k, required=True)
    s.add_argument("--reg", type=lambda v: int(v, 0), default=0)
    s.add_argument("--deny", required=True)
    a = ap.parse_args(argv)
    if a.self_test:
        self_test()
        return 0
    if not a.cmd:
        ap.error("give a command")
    try:
        port = open_port(a.port)
        if a.cmd == "install":
            with open(a.image, "rb") as f:
                data = f.read()
            check_image(data, a.app_base)
            if a.stock:
                from rfoundry import anytone as at
                addr = at.read_stock(a.stock)[0]
                if addr != a.app_base:
                    raise ProbeError("the stock firmware loads at 0x%08X, not --app-base 0x%08X: nothing written"
                                     % (addr, a.app_base))
            radio = update_session(port, lambda m: m == a.model, print)
            confirm("the pin probe (%d bytes at 0x%08X)" % (len(data), a.app_base), a.yes)
            radio.write(a.app_base, data)
            print("done: the radio restarts into the probe")
            return 0
        if a.cmd == "update-id":
            update_session(port, lambda m: True, print)
            return 0
        if a.cmd == "restore-stock":
            from rfoundry import anytone as at
            addr, data, models = at.read_stock(a.cdd)
            radio = update_session(port, lambda m: m in models, print)
            confirm("the stock firmware for %s (%d bytes at 0x%08X)" % ("/".join(sorted(models)), len(data), addr),
                    a.yes)
            radio.write(addr, data)
            print("done: the radio restarts into its stock firmware")
            return 0
        pr = Probe(port)
        if a.cmd == "info":
            i = pr.info()
            print("probe v%d  ID code 0x%08X  flash %d KB  UID %s  core %d MHz"
                  % (i["version"], i["idcode"], i["flash_kb"], i["uid"], i["core_hz"] // 1000000))
            for what in ("deny", "allow"):
                print("%-6s %s" % (what, " ".join(pin_name(p, b) for p in range(len(PORTS)) for b in range(16)
                                               if i[what][p] >> b & 1) or "-"))
            return 0
        if a.cmd == "hxtal":
            hz = pr.hxtal_hz()
            print("crystal: %s" % ("didn't start" if not hz else "%d Hz (%.3f MHz)" % (hz, hz / 1e6)))
            return 0
        if a.cmd == "reset":
            pr.reset()
            return 0
        pr.deny(pins(a.deny))
        if a.cmd == "watch":
            watch(pr, pins(a.pull), a.seconds)
        elif a.cmd == "matrix":
            matrix(pr, pins(a.rows), pins(a.sense), a.seconds)
        elif a.cmd == "row-scan":
            row_scan(pr, pin(a.row), a.seconds)
        elif a.cmd == "sct-boot":
            from rfoundry import modemboot
            with open(a.stock, "rb") as f:
                block = modemboot.find(f.read())
            hp = HostPort(pr, pin(a.data), pin(a.cs), pin(a.wr), pin(a.rd), pin(a.hobib))
            sct_boot(pr, hp, pin(a.supply), pin(a.pc6), pin(a.strap), pin(a.rstn), pins(a.low), block)
        elif a.cmd in ("i2c-scan", "i2c-read"):
            bus = I2C(pr, pin(a.scl), pin(a.sda))
            try:
                bus.start_bus()
                scl_lvl, sda_lvl = bus.idle()
                print("idle, released: SCL %d, SDA %d%s" % (scl_lvl, sda_lvl, "" if scl_lvl and sda_lvl else
                      "  (a line not high: no pull-up, or held low; nothing more sent)"))
                if scl_lvl and sda_lvl:
                    if a.cmd == "i2c-scan":
                        found = [x for x in range(0x08, 0x78) if bus.probe(x)]
                        print("ACK at:", " ".join("0x%02X" % x for x in found) or "none")
                    else:
                        r = bus.read_regs(a.addr, a.reg, a.count)
                        print("0x%02X reg 0x%02X ->" % (a.addr, a.reg), r.hex(" ") if r is not None else "no ACK")
            finally:
                pr.allow([])
        elif a.cmd == "drive":
            drive(pr, pin(a.pin), a.level, a.seconds)
        elif a.cmd == "lcd-fill":
            bus = Bus8080(pr, pin(a.data), pin(a.dc), pin(a.cs), pin(a.wr), pin(a.rd))
            lcd_fill(pr, bus, pin(a.rst), pin(a.light) if a.light else None, a.color, a.width, a.height, a.hold)
        elif a.cmd == "spi-id":
            print("9F ->", spi_id(pr, pin(a.cs), pin(a.clk), pin(a.mosi), pin(a.miso)).hex(" "))
        elif a.cmd == "wire3-read":
            print("reg 0x%02X -> 0x%04X" % (a.reg, wire3_read(pr, pin(a.sel), pin(a.clk), pin(a.sdio), a.reg)))
        return 0
    except Exception as e:		# ProbeError, OSError, the update protocol's UpdateError
        if isinstance(e, (KeyboardInterrupt, SystemExit)):
            raise
        print("pinprobe: %s" % e, file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
