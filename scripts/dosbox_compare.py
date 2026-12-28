#!/usr/bin/env python3
"""dosbox_compare.py -- the same steps in DosAT and in DOSBox-X, and what they
answered differently.

A title that fails is a slow way to find what we do wrong. This asks the machine
directly: video modes and the card's registers, the planar write modes at random,
text, palette, keyboard, mouse, interrupt controller, DMA, Sound Blaster, DOS files
and memory, EMS and XMS. tests/guest/compare.asm runs the list and writes every
answer to a file; it does so once in DOSBox-X and once in DosAT (gwemu, the folder
core), and the two files are read here side by side.

    python3 scripts/dosbox_compare.py --dosbox DIR/usr/bin/dosbox-x \\
        [--only video,dos] [--core dosat.bin --elf dos_core.elf] [--all] [--keep-temp]

A DIFFERENCE IS A QUESTION, NOT A FAULT: DOSBox-X is a program with quirks of its
own, and some answers may differ on two real PCs. Settle each one against the
hardware's documentation. The ones looked at and left are listed in tests/compare/known.txt
(`--known`), with OUR answer: a third answer is a new difference. tests/test_compare.py runs that.
`--save FILE` keeps DOSBox-X's answers and `--ref FILE` uses them again without it.

Nothing here measures speed.
"""
import argparse
import atexit
import os
import random
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, ROOT)

BUF = 0x7000
OWN = 0xFFFF
REGS = ("ax", "bx", "cx", "dx", "si", "di", "bp", "fl", "es")
CF, ZF = 1, 0x40

# (group, step's text) -> why the difference is accepted
# (group, step, our answer), from --known: a difference looked at and left as it is.
KNOWN = set()


class Steps:
    """The list for the guest, and beside it what each answer means."""

    def __init__(self):
        self.code = bytearray()
        self.log = []                       # (group, text, kind, size, detail)
        self.group = "?"
        self._asm = []

    def _add(self, text, kind, size, detail=None):
        self.log.append((self.group, text, kind, size, detail))

    def begin(self, group):
        self.code.append(10)
        self.group = group

    def int(self, n, ax=0, bx=0, cx=0, dx=0, si=0, di=0, bp=0, see="ax", text=None, fl=0):
        """`see`: the registers worth comparing ('ax bx', 'al'); fl: the flags."""
        self.code += struct.pack("<BB7H", 1, n, ax, bx, cx, dx, si, di, bp)
        t = text or f"INT {n:02X} AX={ax:04X} BX={bx:04X} CX={cx:04X} DX={dx:04X}"
        self._add(t, "int", 18, (see.split(), fl))

    def dos(self, ax, see="ax", fl=CF, **k):
        self.int(0x21, ax, see=see, fl=fl, **k)

    def out(self, port, val):
        self.code += struct.pack("<BHB", 2, port, val)

    def outw(self, port, val):
        self.code += struct.pack("<BHH", 3, port, val)

    def inb(self, port, text=None, mask=0xFF):
        self.code += struct.pack("<BH", 4, port)
        self._add(text or f"IN {port:03X}", "bytes", 1, mask)

    def peek(self, seg, off, n, text=None, skip=()):
        self.code += struct.pack("<BHHH", 5, seg, off, n)
        self._add(text or f"{seg:04X}:{off:04X}", "mem", n, (off, set(skip)))

    def poke(self, seg, off, data):
        self.code += struct.pack("<BHHH", 6, seg, off, len(data)) + bytes(data)

    def text(self, s, off=BUF):
        self.poke(OWN, off, s.encode("latin1") + b"\0")

    def fill(self, seg, off, n, v):
        self.code += struct.pack("<BHHHB", 7, seg, off, n, v)

    def sum(self, seg, off, n, text):
        self.code += struct.pack("<BHHH", 8, seg, off, n)
        self._add(text, "sum", 4)

    def copy(self, s, so, d, do, n):
        self.code += struct.pack("<BHHHHH", 9, s, so, d, do, n)

    def retrace(self):
        self.code.append(11)

    def run(self, asm, *answers):
        """A routine in nasm's words, its answers written with ES:DI. `answers`: (text, bytes[, skip])."""
        self._asm.append((len(self.code), asm))
        self.code += b"\x0c\0\0"
        for t, n, *skip in answers:
            self._add(t, "mem", n, (0, set(*skip)))

    def link(self):
        """Assemble the routines, all in one go, and put them in their places."""
        if not self._asm:
            return
        with tempfile.TemporaryDirectory(dir=os.path.join(ROOT, "build", "run")) as d:
            src = "bits 16\ncpu 386\norg 0\n"
            for i, (_, a) in enumerate(self._asm):
                src += f"dw e{i}-b{i}\nb{i}:\n{a}\nret\ne{i}:\n"
            with open(os.path.join(d, "a.asm"), "w") as f:
                f.write(src)
            subprocess.run(["nasm", "-f", "bin", "-o", os.path.join(d, "a"), os.path.join(d, "a.asm")], check=True)
            raw = open(os.path.join(d, "a"), "rb").read()
        out, at, i = bytearray(), 0, 0
        for pos, _ in self._asm:
            n = 2 + struct.unpack_from("<H", raw, i)[0]
            out += self.code[at:pos + 1] + raw[i:i + n]
            at, i = pos + 3, i + n
        self.code = out + self.code[at:]


# --- the steps, a function a group ------------------------------------------------

MODES = (0, 1, 2, 3, 4, 5, 6, 7, 0x0D, 0x0E, 0x0F, 0x10, 0x11, 0x12, 0x13)


def attr_reset(s, crtc=0x3D4):
    """3DAh read (its value moves): the attribute controller waits for an index."""
    s.code += struct.pack("<BH", 4, crtc + 6)
    s._add("retrace port", "bytes", 1, 0)


def video(s):
    """INT 10h AH=00 in every mode: the BIOS data and every register after it."""
    for m in MODES:
        s.begin("video")
        n = f"mode {m:02X}h"
        crtc = 0x3B4 if m in (7, 0x0F) else 0x3D4
        s.int(0x10, m, see="", text=f"{n}: set")
        s.int(0x10, 0x0F00, see="ax bh", text=f"{n}: AH=0F")
        s.peek(0x40, 0x49, 0x1E, f"{n}: BIOS data", skip=range(0x65, 0x67))
        s.peek(0x40, 0x84, 7, f"{n}: BIOS data")
        s.inb(0x3CC, f"{n}: misc output")
        for i in range(5):
            s.out(0x3C4, i)
            s.inb(0x3C5, f"{n}: sequencer {i}")
        for i in range(9):
            s.out(0x3CE, i)
            s.inb(0x3CF, f"{n}: graphics {i}")
        for i in range(0x19):
            s.out(crtc, i)
            s.inb(crtc + 1, f"{n}: CRTC {i:02X}h")
        for i in range(0x15):
            attr_reset(s, crtc)
            s.out(0x3C0, i)
            s.inb(0x3C1, f"{n}: attribute {i:02X}h")
        attr_reset(s, crtc)
        s.out(0x3C0, 0x20)
        s.out(0x3C7, 0)
        for i in range(64):
            for c in "rgb":
                s.inb(0x3C9, f"{n}: colour {i} {c}")


def planar(s, seed=1, cases=40, modes=(0x0D, 0x12)):
    """The write modes, latches, masks and rotates of EGA/VGA memory, at random."""
    r = random.Random(seed)
    for m in modes:
        s.begin("planar")
        s.int(0x10, m, see="", text=f"mode {m:02X}h")
        if m == 0x13:
            s.outw(0x3C4, 0x0604)               # Mode X
            s.outw(0x3D4, 0x0014)
            s.outw(0x3D4, 0xE317)
        s.poke(OWN, BUF, r.randbytes(256))
        for k in range(cases):                  # each from the same memory: a fault shows once
            for i, v in ((0, 0), (1, 0), (3, 0), (5, 0x40 if m == 0x13 else 0), (8, 0xFF)):
                s.outw(0x3CE, i | v << 8)
            for p in range(4):
                s.outw(0x3C4, 0x0002 | 0x100 << p)
                s.copy(OWN, BUF + 64 * p, 0xA000, 0, 64)
            wm = r.randrange(4)
            regs = {0: r.randrange(16), 1: r.randrange(16), 2: r.randrange(16),
                    3: r.randrange(4) << 3 | (r.randrange(8) if r.random() < .4 else 0),
                    4: r.randrange(4), 5: wm | (8 if r.random() < .3 else 0) | (0x40 if m == 0x13 else 0),
                    7: r.randrange(16), 8: r.choice((0xFF, 0xFF, r.randrange(256)))}
            mask = r.randrange(16)
            s.outw(0x3C4, 2 | mask << 8)
            for i, v in regs.items():
                s.outw(0x3CE, i | v << 8)
            t = f"mode {m:02X}h case {k}: write {wm} map {mask:X} " + " ".join(f"{i}={v:02X}" for i, v in regs.items())
            a, b, n = r.randrange(64), r.randrange(64), 1 + r.randrange(16)
            what = r.randrange(3)
            if what == 0:
                s.peek(0xA000, a, 1, t + " latch")
                s.poke(0xA000, b, r.randbytes(n))
            elif what == 1:
                s.copy(0xA000, a, 0xA000, b, n)
            else:
                s.fill(0xA000, b, n, r.randrange(256))
            s.peek(0xA000, 0, 16, t + " read back")
            s.outw(0x3CE, 0x0005 | (0x4000 if m == 0x13 else 0))
            for p in range(4):
                s.outw(0x3CE, 4 | p << 8)
                s.sum(0xA000, 0, 64, t + f" plane {p}")
            if k % 10 == 9:
                s.begin("planar")


def modex(s):
    """The same in Mode X, by a title that asks for the card (CFG): without `vga_pages` a
    read of an unchained 13h is the wrong plane by design (x86_video_planar.c)."""
    planar(s, seed=2, modes=(0x13,))


def leave12(s):
    """Out of 640x480 into 13h, cleared and not (AL bit 7): what the title finds there.
    in_dosat fails the run if 13h then has more of the guest's frames than it had before."""
    s.begin("leave12")
    s.int(0x10, 0x13, see="", text="mode 13h")
    for _ in range(200):                        # time for in_dosat to look
        s.retrace()
    for m in (0x13, 0x93):
        s.begin("leave12")
        s.int(0x10, 0x12, see="", text="mode 12h")
        s.poke(OWN, BUF, bytes(range(1, 65)))
        for p in range(4):
            s.outw(0x3C4, 0x0002 | 0x100 << p)
            for at in (0, 0x4000, 0x8000):
                s.copy(OWN, BUF + 8 * p, 0xA000, at, 32)
        s.int(0x10, m, see="", text=f"mode {m:02X}h")
        s.int(0x10, 0x0F00, see="al", text=f"{m:02X}h after 12h: mode")
        for at in (0, 64, 0x4000, 0x8000):
            s.peek(0xA000, at, 16, f"{m:02X}h after 12h: {at:04X}")
    for _ in range(200):
        s.retrace()


def text(s):
    """The BIOS text calls in the text modes, and what is on the page after them."""
    for m in (1, 3, 7):
        s.begin("text")
        seg = 0xB000 if m == 7 else 0xB800
        cols = 40 if m == 1 else 80
        size = cols * 25 * 2
        n = f"mode {m}"
        s.int(0x10, m, see="", text=f"{n}: set")

        def look(t):
            s.int(0x10, 0x0300, see="cx dx", text=f"{n}: {t}: cursor")
            s.sum(seg, 0, size, f"{n}: {t}: page")
        look("clear")
        s.int(0x10, 0x0200, dx=0x0503, see="")
        s.int(0x10, 0x0941, bx=0x1F, cx=5, see="")
        look("AH=09")
        s.int(0x10, 0x0A42, bx=0x4F, cx=3, see="")
        look("AH=0A")
        s.int(0x10, 0x0800, see="ax", text=f"{n}: AH=08")
        for c in b"DosAT\r\n\x08x\x07y":
            s.int(0x10, 0x0E00 | c, bx=7, see="")
        look("AH=0E")
        s.int(0x10, 0x0200, dx=0x1800 | cols - 2, see="")
        for c in b"abcd":
            s.int(0x10, 0x0E00 | c, bx=7, see="")
        look("AH=0E past the end")
        s.int(0x10, 0x0602, bx=0x2E00, cx=0x0202, dx=0x0A14, see="")
        look("AH=06 window")
        s.int(0x10, 0x0701, bx=0x3000, cx=0, dx=0x1800 | cols - 1, see="")
        look("AH=07 page")
        s.int(0x10, 0x0600, bx=0x0700, cx=0x0101, dx=0x0505, see="")
        look("AH=06 AL=0")
        s.text("Hello\r\nworld")
        s.int(0x10, 0x1301, bx=0x1E, cx=12, dx=0x0A0A, bp=BUF, see="")
        look("AH=13 AL=1")
        s.poke(OWN, BUF, b"A\x1fB\x2fC\x3f")
        s.int(0x10, 0x1302, bx=0, cx=3, dx=0x0C0A, bp=BUF, see="")
        look("AH=13 AL=2")
        s.int(0x10, 0x0200, dx=0x1700, see="")
        s.int(0x10, 0x0958, bx=0x17, cx=cols + 9, see="")
        look("AH=09 over the row's end")
        s.int(0x10, 0x0200, bx=0x0100, dx=0x0203, see="")
        s.int(0x10, 0x0951, bx=0x0170, cx=2, see="")
        s.int(0x10, 0x0800, bx=0x0100, see="ax", text=f"{n}: AH=08 of page 1")
        s.sum(seg, 0x1000 if cols == 80 else 0x800, size, f"{n}: page 1")
        s.int(0x10, 0x0100, cx=0x0607, see="")
        s.int(0x10, 0x0300, see="cx dx", text=f"{n}: AH=01 0607: cursor")
        s.int(0x10, 0x0100, cx=0x2000, see="")
        s.int(0x10, 0x0300, see="cx dx", text=f"{n}: AH=01 2000: cursor")
        s.int(0x10, 0x0501, see="", text=f"{n}: AH=05 page 1")
        s.peek(0x40, 0x4E, 2, f"{n}: page 1 start")
        s.peek(0x40, 0x62, 1, f"{n}: page 1 number")
        s.int(0x10, 0x0201, bx=0x100, dx=0x0101, see="")
        s.peek(0x40, 0x50, 16, f"{n}: cursors")
    s.begin("text")
    s.int(0x10, 3, see="")
    s.int(0x10, 0x1112, see="", text="8x8 font")
    s.peek(0x40, 0x84, 3, "8x8 font: rows, height")
    s.int(0x10, 0x1130, bx=0x0100, see="cx dl", text="AX=1130 BH=1")
    s.int(0x10, 0x1111, see="")
    s.peek(0x40, 0x84, 3, "8x14 font: rows, height")
    for bl in (0x10,):
        s.int(0x10, 0x1200, bx=bl, see="bx cx", text="AH=12 BL=10")
    s.int(0x10, 0x1A00, see="ax bx", text="AX=1A00")
    s.int(0x10, 0x1201, bx=0x30, see="al", text="AH=12 BL=30")
    s.int(0x10, 0x1202, bx=0x30, see="al", text="AH=12 BL=30 400")


def pixels(s):
    """AH=0C/0D/09/0E in the graphics modes."""
    for m in (4, 6, 0x0D, 0x0E, 0x10, 0x12, 0x13):
        s.begin("pixels")
        n = f"mode {m:02X}h"
        s.int(0x10, m, see="")
        for x, y, c in ((0, 0, 1), (5, 3, 2), (319, 199, 3), (100, 50, 0x0F), (100, 50, 0x81), (7, 100, 0x82)):
            s.int(0x10, 0x0C00 | c, cx=x, dx=y, see="")
            s.int(0x10, 0x0D00, cx=x, dx=y, see="al", text=f"{n}: pixel {x},{y} colour {c:02X}")
        s.int(0x10, 0x0200, dx=0x0203, see="")
        s.int(0x10, 0x0941, bx=3, cx=2, see="")
        s.int(0x10, 0x0E42, bx=2, see="")
        s.int(0x10, 0x0300, see="dx", text=f"{n}: cursor after AH=0E")
        if m in (4, 6):
            s.sum(0xB800, 0, 0x4000, f"{n}: memory after text")
        elif m == 0x13:
            s.sum(0xA000, 0, 0xFA00, f"{n}: memory after text")
        else:
            for p in range(4):
                s.outw(0x3CE, 4 | p << 8)
                s.sum(0xA000, 0, 0x8000, f"{n}: plane {p} after text")
        s.int(0x10, 0x0601, bx=0x0000, cx=0x0101, dx=0x0808, see="")
        s.int(0x10, 0x0800, see="ax", text=f"{n}: AH=08")
        s.int(0x10, m | 0x80, see="", text=f"{n}: set without clearing")
        s.int(0x10, 0x0D00, cx=100, dx=50, see="al", text=f"{n}: pixel kept by mode+80h")


def palette(s):
    s.begin("palette")
    for m in (0x0D, 0x13):
        n = f"mode {m:02X}h"
        s.int(0x10, m, see="")
        s.int(0x10, 0x1000, bx=0x3A05, see="")
        s.int(0x10, 0x1007, bx=0x0005, see="bh", text=f"{n}: AX=1007")
        s.int(0x10, 0x1001, bx=0x0900, see="")
        s.int(0x10, 0x1008, see="bh", text=f"{n}: AX=1008")
        s.poke(OWN, BUF, bytes(range(0x10, 0x21)))
        s.int(0x10, 0x1002, dx=BUF, see="")
        s.fill(OWN, BUF, 32, 0xEE)
        s.int(0x10, 0x1009, dx=BUF, see="", text=f"{n}: AX=1009")
        s.peek(OWN, BUF, 18, f"{n}: AX=1009 palette")
        s.int(0x10, 0x1010, bx=20, cx=0x1122, dx=0x3300, see="")
        s.int(0x10, 0x1015, bx=20, see="cx dh", text=f"{n}: AX=1015")
        s.poke(OWN, BUF, bytes((i * 5) & 63 for i in range(30)))
        s.int(0x10, 0x1012, bx=40, cx=10, dx=BUF, see="")
        s.fill(OWN, BUF, 32, 0xEE)
        s.int(0x10, 0x1017, bx=40, cx=10, dx=BUF, see="", text=f"{n}: AX=1017")
        s.peek(OWN, BUF, 32, f"{n}: AX=1017 colours")
        s.int(0x10, 0x101B, bx=40, cx=4, see="")
        s.int(0x10, 0x1015, bx=41, see="cx dh", text=f"{n}: AX=101B grey")
        s.int(0x10, 0x1013, bx=0x0100, see="")
        s.int(0x10, 0x101A, see="bx", text=f"{n}: AX=101A")
        s.int(0x10, 0x1013, bx=0x0201, see="")
        s.int(0x10, 0x101A, see="bx", text=f"{n}: AX=101A page 2")
        s.int(0x10, 0x1018, bx=0x3F, see="")
        s.int(0x10, 0x1019, see="bl", text=f"{n}: AX=1019")
    s.out(0x3C6, 0xFF)
    s.out(0x3C8, 7)
    s.out(0x3C9, 1)
    s.inb(0x3C8, "3C8 after one byte")
    s.out(0x3C9, 2)
    s.out(0x3C9, 3)
    s.inb(0x3C8, "3C8 after three bytes")
    s.inb(0x3C7, "3C7 after a write", 3)
    s.out(0x3C7, 7)
    s.inb(0x3C7, "3C7 after a read index", 3)
    for c in "rgb":
        s.inb(0x3C9, f"colour 7 {c}")
    s.inb(0x3C8, "3C8 after reading three")
    s.int(0x10, 4, see="")
    s.int(0x10, 0x0B00, bx=0x0014, see="")
    s.peek(0x40, 0x65, 2, "AH=0B border: BIOS data")
    s.int(0x10, 0x0B00, bx=0x0100, see="")
    s.peek(0x40, 0x65, 2, "AH=0B palette: BIOS data")


def keyboard(s):
    s.begin("keyboard")
    s.peek(0x40, 0x17, 2, "shift flags")
    s.peek(0x40, 0x80, 4, "buffer limits")
    s.peek(0x40, 0x96, 1, "enhanced flags")
    s.int(0x16, 0x0100, see="", fl=ZF, text="AH=01 empty")
    s.int(0x16, 0x0500, cx=0x1E61, see="al", text="AH=05 put a")
    s.int(0x16, 0x0500, cx=0x48E0, see="al", text="AH=05 put grey up")
    s.int(0x16, 0x0500, cx=0x8500, see="al", text="AH=05 put F11")
    s.int(0x16, 0x0500, cx=0x011B, see="al", text="AH=05 put Esc")
    s.peek(0x40, 0x1A, 14, "ring")
    s.int(0x16, 0x0100, see="ax", fl=ZF, text="AH=01 a")
    s.int(0x16, 0x0000, see="ax", text="AH=00 a")
    s.int(0x16, 0x0100, see="ax", fl=ZF, text="AH=01 grey up")
    s.int(0x16, 0x0000, see="ax", text="AH=00 grey up")
    s.int(0x16, 0x1100, see="ax", fl=ZF, text="AH=11 F11")
    s.int(0x16, 0x0100, see="ax", fl=ZF, text="AH=01 drops F11")
    s.int(0x16, 0x1000, see="ax", text="AH=10 Esc")
    s.int(0x16, 0x0100, see="", fl=ZF, text="AH=01 empty again")
    for i in range(17):
        s.int(0x16, 0x0500, cx=0x1E61 + i, see="al", text=f"AH=05 filling {i}")
    s.dos(0x0B00, see="al", fl=0, text="AH=0B with keys")
    s.int(0x21, 0x0600, dx=0xFF, see="al", fl=ZF, text="AH=06 DL=FF")
    s.dos(0x0700, see="al", fl=0, text="AH=07")
    s.dos(0x0800, see="al", fl=0, text="AH=08")
    s.dos(0x0C06, dx=0xFF, see="al", fl=ZF, text="AX=0C06 flushes")
    s.dos(0x0B00, see="al", fl=0, text="AH=0B empty")
    s.int(0x16, 0x0200, see="al", text="AH=02")
    s.int(0x16, 0x1200, see="ax", text="AH=12")
    s.int(0x16, 0x0305, bx=0x0101, see="", text="AH=03")
    s.int(0x16, 0x0900, see="ax", text="AH=09")
    s.inb(0x64, "keyboard status", 0x05)


def mouse(s):
    for m in (3, 0x0D, 0x13, 0x12):
        s.begin("mouse")
        n = f"mode {m:02X}h"
        s.int(0x10, m, see="")
        s.int(0x33, 0, see="ax bx", text=f"{n}: reset")
        s.int(0x33, 3, see="bx cx dx", text=f"{n}: where after reset")
        for x, y in ((100, 50), (639, 199), (2000, 2000), (0xFFF0, 5)):
            s.int(0x33, 4, cx=x, dx=y, see="")
            s.int(0x33, 3, see="bx cx dx", text=f"{n}: put at {x},{y}")
        s.int(0x33, 7, cx=50, dx=150, see="")
        s.int(0x33, 8, cx=20, dx=90, see="")
        s.int(0x33, 3, see="cx dx", text=f"{n}: after the limits")
        s.int(0x33, 7, cx=300, dx=200, see="")
        s.int(0x33, 3, see="cx dx", text=f"{n}: limits the wrong way round")
        s.int(0x33, 0x0B, see="cx dx", text=f"{n}: motion")
        s.int(0x33, 5, bx=0, see="ax bx", text=f"{n}: presses")
        s.int(0x33, 6, bx=1, see="ax bx", text=f"{n}: releases")
        s.int(0x33, 0x0F, cx=8, dx=16, see="")
        s.int(0x33, 0x1A, bx=60, cx=70, dx=80, see="")
        s.int(0x33, 0x1B, see="bx cx dx", text=f"{n}: speed")
        s.int(0x33, 0x15, see="", text=f"{n}: state size")
        s.int(0x33, 0x1D, bx=1, see="")
        s.int(0x33, 0x1E, see="bx", text=f"{n}: page")
        s.int(0x33, 0x21, see="ax bx", text=f"{n}: soft reset")
        s.int(0x33, 0x31, see="ax bx cx dx", text=f"{n}: AX=31 limits")
        s.int(0x33, 0x26, see="bx cx dx", text=f"{n}: AX=26 largest")
    s.int(0x33, 0x24, see="cx", text="AX=24 type")
    s.int(0x10, 3, see="")
    s.int(0x33, 0, see="")
    s.int(0x33, 0x0A, bx=0, cx=0xFFFF, dx=0x7700, see="")
    s.int(0x33, 4, cx=80, dx=40, see="")
    s.int(0x33, 1, see="")
    s.peek(0xB800, 5 * 160 + 20, 2, "text cursor drawn")
    s.int(0x33, 2, see="")
    s.peek(0xB800, 5 * 160 + 20, 2, "text cursor taken away")


def chips(s):
    """Interrupt controller, DMA, timer, joystick, clock memory."""
    s.begin("chips")
    s.inb(0x21, "interrupts masked", 0xBB)
    s.inb(0xA1, "interrupts masked, second", 0x00)
    s.out(0x20, 0x0B)
    s.inb(0x20, "in service")
    s.out(0x0A, 5)
    s.out(0x0B, 0x49)
    for v in (0x34, 0x12):
        s.out(0x0C, 0) if v == 0x34 else None
        s.out(0x02, v)
    s.out(0x0C, 0)
    s.out(0x03, 0xFF)
    s.out(0x03, 0x01)
    s.out(0x0C, 0)
    for t in ("address low", "address high"):
        s.inb(0x02, f"DMA 1 {t}")
    for t in ("count low", "count high"):
        s.inb(0x03, f"DMA 1 {t}")
    s.out(0x83, 0x0A)
    s.inb(0x83, "DMA 1 page")
    for cmd, t in ((0xB6, "mode 3"), (0xB0, "mode 0"), (0xB4, "mode 2")):
        s.out(0x43, cmd)
        s.out(0x42, 0x10)
        s.out(0x42, 0x20)
        s.out(0x43, 0xE8)
        s.inb(0x42, f"timer 2 status, {t}", 0x3F)
    s.out(0x61, 0)
    s.inb(0x61, "port 61h", 0x03)
    s.out(0x61, 3)
    s.inb(0x61, "port 61h speaker on", 0x03)
    s.out(0x61, 0)
    s.inb(0x201, "joystick port", 0xF0)
    s.int(0x15, 0x8400, dx=0, see="al", fl=CF, text="AH=84 DX=0")
    for r_, t in ((0x10, "drives"), (0x14, "equipment"), (0x0B, "status B"), (0x0D, "status D"), (0x15, "base low"), (0x16, "base high")):
        s.out(0x70, r_)
        s.inb(0x71, f"clock memory: {t}")
    s.int(0x11, see="ax", text="INT 11h equipment")
    s.int(0x12, see="ax", text="INT 12h memory")
    s.int(0x1A, 0x0200, see="", fl=CF, text="INT 1Ah AH=02")
    s.int(0x1A, 0x0400, see="cx", fl=CF, text="INT 1Ah AH=04")
    s.int(0x15, 0xC000, see="ax", fl=CF, text="INT 15h AH=C0")
    s.int(0x15, 0x8800, see="", fl=CF, text="INT 15h AH=88")
    s.int(0x15, 0x4F1E, see="al", fl=CF, text="INT 15h AH=4F")
    s.int(0x15, 0x2400, see="ax", fl=CF, text="INT 15h AX=2400")
    s.int(0x15, 0x2402, see="ax", fl=CF, text="INT 15h AX=2402")
    s.int(0x13, 0x0800, dx=0x80, see="ax cx dx", fl=CF, text="INT 13h AH=08 80h")
    s.int(0x13, 0x1500, dx=0x80, see="ah", fl=CF, text="INT 13h AH=15 80h")
    s.int(0x13, 0x0000, dx=0, see="ah", fl=CF, text="INT 13h AH=00")
    s.int(0x2F, 0x1600, see="ax", text="INT 2Fh AX=1600")
    s.int(0x2F, 0x1500, see="bx", text="INT 2Fh AX=1500")
    s.int(0x2F, 0x4300, see="al", text="INT 2Fh AX=4300")
    s.int(0x2F, 0x1687, see="ax", text="INT 2Fh AX=1687")
    s.int(0x2F, 0x4A01, see="bx", text="INT 2Fh AX=4A01")


def sound(s):
    s.begin("sound")
    P = 0x220
    delay = lambda: [s.code.extend(struct.pack("<BH", 4, 0x388)) or s._add("pause", "bytes", 1, 0) for _ in range(40)]
    s.out(P + 6, 1)
    delay()
    s.out(P + 6, 0)
    delay()
    s.inb(P + 0xE, "data ready after the reset", 0x80)
    s.inb(P + 0xA, "AA after the reset")
    s.inb(P + 0xE, "nothing ready", 0x80)
    s.inb(P + 0xC, "ready for a command", 0x80)
    def ask(cmds, n, t, mask=0xFF):
        for c in cmds:
            s.out(P + 0xC, c)
            delay()
        for i in range(n):
            s.inb(P + 0xE, f"{t}: ready {i}", 0x80)
            s.inb(P + 0xA, f"{t}: byte {i}", mask)
    ask((0xE1,), 2, "DSP version")
    ask((0xE0, 0x5A), 1, "DSP identify")
    ask((0xE4, 0x77), 0, "DSP write test")
    ask((0xE8,), 1, "DSP read test")
    ask((0xD1,), 0, "speaker on")
    ask((0xD8,), 1, "speaker state")
    ask((0xD3,), 0, "speaker off")
    ask((0xD8,), 1, "speaker state")
    s.out(P + 4, 0)
    s.out(P + 5, 0)
    for r_ in (0x04, 0x0A, 0x0C, 0x0E, 0x22, 0x26, 0x28, 0x2E, 0x80, 0x81, 0x82):
        s.out(P + 4, r_)
        s.inb(P + 5, f"mixer {r_:02X}h after a reset")
    for r_ in (0x04, 0x0A, 0x0E, 0x22, 0x26, 0x28, 0x2E):
        s.out(P + 4, r_)
        s.out(P + 5, 0x5A)
        s.inb(P + 5, f"mixer {r_:02X}h after 5Ah")
    s.out(P + 4, 0)
    s.out(P + 5, 0)
    for r_, v in ((4, 0x60), (4, 0x80)):
        s.out(0x388, r_)
        s.out(0x389, v)
    s.inb(0x388, "FM status, idle")
    s.out(0x388, 2)
    s.out(0x389, 0xFF)
    s.out(0x388, 4)
    s.out(0x389, 0x21)
    for _ in range(30):
        delay()
    s.inb(0x388, "FM status, timer 1 done", 0xE0)
    s.out(0x388, 4)
    s.out(0x389, 0x60)
    s.out(0x388, 4)
    s.out(0x389, 0x80)
    s.inb(0x388, "FM status, cleared", 0xE0)


def dos(s):
    s.begin("dos")
    F, D = BUF, BUF + 0x200
    H = 6                                       # 5 is OUT.BIN
    s.dos(0x3000, see="ax bh", fl=0)
    s.dos(0x1900, see="al", fl=0)
    s.dos(0x0E02, dx=2, see="al", fl=0)
    s.dos(0x5400, see="al", fl=0)
    s.dos(0x3300, see="dl", fl=0)
    s.dos(0x3305, see="dl", fl=0)
    s.dos(0x3306, see="bx dh", fl=0)
    s.dos(0x3700, see="al dl", fl=0)
    s.dos(0x5800, see="ax")
    s.dos(0x5802, see="al")
    s.dos(0x6601, see="bx dx")
    s.text("", F)
    s.dos(0x4700, si=F, dx=0, see="ax")
    s.peek(OWN, F, 16, "AH=47 root")
    s.dos(0x3800, dx=F, see="bx")
    s.peek(OWN, F, 24, "AH=38 country", skip=range(F + 18, F + 22))

    def path(name, ax, t, see="ax", **k):
        s.text(name, F)
        s.dos(ax, dx=F, see=see, text=f"{t} {name!r}", **k)
    path("NOFILE.XXX", 0x3D00, "open")
    path("NODIR\\A.TXT", 0x3D00, "open")
    path("SUB", 0x3D00, "open a directory")
    path("Q:\\A.TXT", 0x3D00, "open on no drive")
    path("", 0x3D00, "open nothing")
    path("TEST.TXT", 0x3D00, "open")
    s.dos(0x3F00, bx=H, cx=10, dx=D, see="ax")
    s.peek(OWN, D, 10, "read 10")
    s.dos(0x4201, bx=H, cx=0, dx=0, see="ax dx", text="where")
    s.dos(0x4202, bx=H, cx=0xFFFF, dx=0xFFFC, see="ax dx", text="4 from the end")
    s.dos(0x3F00, bx=H, cx=10, dx=D, see="ax", text="read past the end")
    s.dos(0x3F00, bx=H, cx=10, dx=D, see="ax", text="read at the end")
    s.dos(0x4200, bx=H, cx=0, dx=1000, see="ax dx", text="seek beyond")
    s.dos(0x3F00, bx=H, cx=10, dx=D, see="ax", text="read beyond")
    s.dos(0x4200, bx=H, cx=0xFFFF, dx=0xFFF0, see="ax dx", text="seek before the start")
    s.dos(0x4203, bx=H, see="ax", text="seek from nowhere")
    s.dos(0x4000, bx=H, cx=1, dx=D, see="ax", text="write to a file opened to read")
    s.dos(0x5700, bx=H, see="", text="file's date")
    for f in (0x00, 0x06, 0x07, 0x08, 0x09, 0x0A):
        s.dos(0x4400 | f, bx=H if f not in (8, 9) else 0, see="ax dl" if f == 0 else "al", text=f"AX=44{f:02X} file")
    for h in range(5):
        s.dos(0x4400, bx=h, see="dl", text=f"AX=4400 handle {h}")
    s.dos(0x4500, bx=H, see="ax", text="dup")
    s.dos(0x3F00, bx=H + 1, cx=1, dx=D, see="ax", text="read by the dup")
    s.dos(0x4600, bx=H, cx=9, see="ax", text="dup2 onto 9")
    s.dos(0x3E00, bx=9, see="", text="close 9")
    s.dos(0x3E00, bx=9, see="ax", text="close 9 again")
    s.dos(0x3E00, bx=H + 1, see="", text="close the dup")
    s.dos(0x3E00, bx=H, see="", text="close")
    s.dos(0x3F00, bx=H, cx=1, dx=D, see="ax", text="read a closed file")
    s.dos(0x4400, bx=77, see="ax", text="AX=4400 handle 77")
    path("TEST.TXT", 0x4300, "attributes", see="ax cx")
    path("SUB", 0x4300, "attributes", see="cx")
    path("NOFILE.XXX", 0x4300, "attributes")
    path("TEST.TXT", 0x3900, "mkdir over a file")
    path("NEWD", 0x3900, "mkdir", see="")
    path("NEWD", 0x3900, "mkdir twice")
    path("NEWD", 0x3B00, "chdir", see="")
    s.dos(0x4700, si=F, dx=0, see="")
    s.peek(OWN, F, 8, "AH=47 in NEWD")
    path("X.TMP", 0x3C00, "create", cx=0)
    s.text("0123456789", D)
    s.dos(0x4000, bx=H, cx=10, dx=D, see="ax", text="write 10")
    s.dos(0x4200, bx=H, cx=0, dx=4, see="ax", text="seek 4")
    s.dos(0x4000, bx=H, cx=0, dx=D, see="ax", text="write 0: cut the file")
    s.dos(0x4202, bx=H, see="ax dx", text="size after the cut")
    s.dos(0x4200, bx=H, cx=0, dx=20, see="ax", text="seek 20")
    s.dos(0x4000, bx=H, cx=2, dx=D, see="ax", text="write past the end")
    s.dos(0x4202, bx=H, see="ax dx", text="size after it")
    s.dos(0x3E00, bx=H, see="")
    path("X.TMP", 0x5B00, "create new over it", cx=0)
    path("X.TMP", 0x4100, "unlink", see="")
    path("X.TMP", 0x4100, "unlink twice")
    path("..", 0x3B00, "chdir", see="")
    path("NODIR", 0x3B00, "chdir")
    path("TEST.TXT", 0x3B00, "chdir to a file")
    path("NEWD", 0x4100, "unlink a directory")
    path("NEWD", 0x3A00, "rmdir", see="")
    path("NEWD", 0x3A00, "rmdir twice")
    path("SUB", 0x3A00, "rmdir with files in it")
    s.dos(0x5900, bx=0, see="ax bx ch", fl=0, text="AH=59")
    s.dos(0x1A00, dx=D, see="", fl=0)
    for pat, attr in (("*.TXT", 0), ("*.*", 0x10), ("T???.*", 0), ("NONE.*", 0), ("SUB\\*.*", 0x10), ("*.TXT", 8), ("NODIR\\*.*", 0), ("SUB", 0x10)):
        path(pat, 0x4E00, f"find attr {attr:02X}", cx=attr)
        s.peek(OWN, D + 0x15, 1, f"find {pat!r}: attributes")
        s.peek(OWN, D + 0x1A, 17, f"find {pat!r}: size, name")
        s.fill(OWN, D, 0x2B, 0)
    path("TEST.TXT", 0x4E00, "find", cx=0)
    s.dos(0x4F00, see="ax", text="find next: no more")
    s.text("  a:test.txt/x", F)
    s.dos(0x2901, si=F, di=D, see="al si", fl=0, text="AH=29")
    s.peek(OWN, D, 16, "AH=29 FCB")
    s.text("C:*.C?M", F)
    s.dos(0x2900, si=F, di=D, see="al si", fl=0, text="AH=29 wildcards")
    s.peek(OWN, D, 16, "AH=29 wildcards FCB")
    for p_ in ("test.txt", "SUB\\..\\x.y", "C:\\SUB\\", "\\a\\b.c", "SUB\\*.*"):
        s.text(p_, F)
        s.fill(OWN, D, 32, 0)
        s.dos(0x6000, si=F, di=D, see="", text=f"AH=60 {p_!r}")
        s.peek(OWN, D, 24, f"AH=60 {p_!r} answer")
    s.dos(0x4800, bx=0xFFFF, see="ax", text="AH=48 too much")
    s.dos(0x4900, see="", text="AH=49 our own ES")
    s.dos(0x2500 | 0x60, dx=0x1234, see="", fl=0)
    s.dos(0x3500 | 0x60, see="bx es", fl=0, text="AH=35 after AH=25")
    s.dos(0x6700, bx=30, see="ax", text="AH=67")
    s.dos(0x5D06, see="", text="AX=5D06")
    s.dos(0x5E00, dx=F, see="ax", text="AX=5E00")
    s.dos(0x6300, see="al", text="AX=6300")
    s.dos(0x6501, bx=0xFFFF, cx=0x29, dx=0xFFFF, di=D, see="cx", text="AX=6501")
    s.dos(0x6520, dx=0x61, see="dl", text="AX=6520")
    s.dos(0x7100, see="ax", text="AX=7100")
    s.dos(0xFF00, see="al", text="AH=FF")
    s.dos(0x5200, see="", text="AH=52")
    s.dos(0x3200, dx=0, see="al", fl=0, text="AH=32")
    s.dos(0x1C00, dx=3, see="al", fl=0, text="AH=1C sectors")
    s.dos(0x2B00, cx=1995, dx=0x0D01, see="al", fl=0, text="AH=2B bad month")
    s.dos(0x2D00, cx=0x1900, see="al", fl=0, text="AH=2D bad hour")
    s.int(0x2A, 0, see="ah", text="INT 2Ah")


def memory(s):
    s.begin("ems")
    s.int(0x67, 0x4000, see="ah", text="EMS status")
    s.int(0x67, 0x4600, see="ax", text="EMS version")
    s.int(0x67, 0x4100, see="ah", text="EMS frame")
    s.int(0x67, 0x4300, bx=0, see="ah", text="EMS allocate 0")
    s.int(0x67, 0x4300, bx=0x7FFF, see="ah", text="EMS allocate too much")
    s.int(0x67, 0x4300, bx=4, see="ax dx", text="EMS allocate 4")
    s.int(0x67, 0x4400, bx=0, dx=1, see="ah", text="EMS map 0")
    s.int(0x67, 0x4400, bx=4, dx=1, see="ah", text="EMS map a page it has not")
    s.int(0x67, 0x4404, bx=0, dx=1, see="ah", text="EMS map to a window that is not")
    s.int(0x67, 0x4400, bx=0, dx=99, see="ah", text="EMS map for nobody")
    s.int(0x67, 0x4400, bx=0xFFFF, dx=1, see="ah", text="EMS unmap")
    s.int(0x67, 0x4B00, see="ax bx", text="EMS handles")
    s.int(0x67, 0x4C00, dx=1, see="ax bx", text="EMS pages of 1")
    s.int(0x67, 0x4C00, dx=99, see="ah", text="EMS pages of nobody")
    s.int(0x67, 0x4700, dx=1, see="ah", text="EMS save map")
    s.int(0x67, 0x4700, dx=1, see="ah", text="EMS save map twice")
    s.int(0x67, 0x4800, dx=1, see="ah", text="EMS restore map")
    s.int(0x67, 0x4800, dx=1, see="ah", text="EMS restore map twice")
    s.int(0x67, 0x5100, bx=8, dx=1, see="ax bx", text="EMS grow")
    s.int(0x67, 0x5801, see="ax cx", text="EMS windows")
    s.int(0x67, 0x5901, see="ah", text="EMS raw pages")
    s.poke(OWN, BUF, b"DOSATEMS")
    s.int(0x67, 0x5301, dx=1, si=BUF, see="ah", text="EMS name")
    s.int(0x67, 0x5401, si=BUF, see="ah dx", text="EMS find by name")
    s.int(0x67, 0x4500, dx=1, see="ah", text="EMS free")
    s.int(0x67, 0x4500, dx=1, see="ah", text="EMS free twice")
    s.int(0x67, 0x9900, see="ah", text="EMS no such call")


CHILD = 121                             # bytes compchil.asm writes


def program(s):
    """What a program is given when it starts, how it starts others, and how it finds
    out what machine this is."""
    s.begin("program")
    # The PSP of a .COM of ours and what DOS says of it.
    s.peek(OWN, 0, 2, "PSP: INT 20h")
    s.peek(OWN, 0x50, 3, "PSP: INT 21h, RETF")
    s.peek(OWN, 0x32, 2, "PSP: how many handles")
    s.peek(OWN, 0x18, 5, "PSP: the five handles")
    s.run("push ds\n mov ah,62h\n int 21h\n mov ax,cs\n sub ax,bx\n stosw\n"
          "mov ah,51h\n int 21h\n mov ax,cs\n sub ax,bx\n stosw\n pop ds", ("AH=62 and 51", 4))
    # Every block from the first to the last.
    s.run("""push ds
 push es
 mov ah,52h
 int 21h
 mov ax,[es:bx-2]
 pop es
 xor cx,cx
.l: mov ds,ax
 inc cx
 cmp cx,60
 ja .bad
 mov dl,[0]
 cmp dl,'Z'
 je .z
 cmp dl,'M'
 jne .bad
 add ax,[3]
 inc ax
 jmp .l
.z: add ax,[3]
 inc ax
 jmp .o
.bad: xor ax,ax
.o: stosw
 pop ds""", ("memory chain: where it ends", 2))
    s.begin("program")
    # Interrupt vectors a program may call or chain without looking.
    for n in (*range(0, 0x20), *range(0x20, 0x30), 0x33, 0x67, *range(0x70, 0x78)):
        s.run(f"push ds\n xor ax,ax\n mov ds,ax\n lds si,[{4 * n}]\n mov ax,ds\n or ax,si\n setnz al\n stosb\n pop ds",
              (f"vector {n:02X}h is there", 1))
    s.begin("program")
    # What processor.
    s.run("pushf\n pop ax\n push ax\n and ax,0FFFh\n push ax\n popf\n pushf\n pop ax\n and ax,0F000h\n stosw\n"
          "mov ax,0F000h\n push ax\n popf\n pushf\n pop ax\n and ax,0F000h\n stosw\n popf",
          ("flags 12-15 cleared, then set", 4))
    s.run("mov ax,sp\n push sp\n pop bx\n sub ax,bx\n stosw", ("PUSH SP", 2))
    s.run("mov dx,sp\n and sp,0FFFCh\n pushfd\n pop eax\n mov ecx,eax\n xor eax,240000h\n push eax\n popfd\n pushfd\n pop eax\n"
          "push ecx\n popfd\n xor eax,ecx\n shr eax,16\n mov sp,dx\n stosw", ("AC and ID can change", 2))
    s.run("smsw ax\n and ax,0Fh\n stosw", ("SMSW", 2))
    s.run("mov cl,33\n mov ax,1\n shl ax,cl\n stosw", ("shift by 33", 2))
    s.run("mov ax,1234h\n mov bx,0\n bsf bx,ax\n xchg ax,bx\n stosw", ("BSF", 2))
    s.run("mov ax,5A5Ah\n mov cx,5A5Ah\n fninit\n mov [cs:7000h],ax\n fnstsw [cs:7000h]\n mov ax,[cs:7000h]\n stosw\n"
          "fnstcw [cs:7000h]\n mov ax,[cs:7000h]\n stosw", ("FPU: status and control after FNINIT", 4))
    s.run("fninit\n fld1\n fldz\n fdivp st1,st0\n fld st0\n fchs\n fcompp\n fnstsw [cs:7000h]\n mov ax,[cs:7000h]\n and ax,4500h\n stosw\n fninit",
          ("FPU: -infinity against infinity (287 or 387)", 2))
    s.begin("program")
    # The exceptions a program hooks to find out.
    trap = """push ds
 xor ax,ax
 mov ds,ax
 push dword [{v}*4]
 mov ax,cs
 shl eax,16
 call .here
.here: pop ax
 add ax,.h-.here
 mov [{v}*4],eax
 mov bp,sp
 xor bx,bx
 {code}
.back: xor ax,ax
 mov ds,ax
 pop dword [{v}*4]
 pop ds
 mov al,{k}
 stosb
 mov ax,bx
 stosw
 jmp .end
.h: inc bx
 {inh}
.end:"""
    leave = "mov sp,bp\n sti\n jmp .back"
    for k, (v, code, inh, t) in enumerate(((0, "xor dx,dx\n mov ax,1\n div dx", leave, "DIV by 0 calls INT 0"),
                            (0, "mov ax,8000h\n mov dl,1\n idiv dl", leave, "IDIV overflow calls INT 0"),
                            (0, "db 0D4h,0", leave, "AAM 0 calls INT 0"),
                            (6, "db 0Fh,0FFh", leave, "an invalid opcode calls INT 6"),
                            (6, "db 0F0h,90h", leave, "LOCK NOP calls INT 6"),
                            (4, "mov al,7Fh\n inc al\n into", "iret", "INTO"),
                            (3, "int3", "iret", "INT 3"),
                            (5, "mov word [cs:7000h],1\n mov word [cs:7002h],5\n mov ax,9\n bound ax,[cs:7000h]", leave, "BOUND calls INT 5"),
                            (1, "pushf\n pop ax\n or ah,1\n push ax\n popf\n nop\n nop\n nop\n pushf\n pop ax\n and ah,0FEh\n push ax\n popf\n nop",
                             "push bp\n mov bp,sp\n pop bp\n iret", "single step: how many"))):
        s.begin("program")
        s.run(trap.format(v=v, k=k, code=code, inh=inh), (t, 3))
    s.run("xor ax,ax\n db 0D6h\n stosb\n stc\n db 0D6h\n stosb\n mov ax,0203h\n db 0D5h,7\n stosw\n mov ax,0063h\n db 0D4h,16\n stosw",
          ("SALC, AAD 7, AAM 16", 6))
    s.begin("program")
    # Interrupts: the tick, the hook, and HLT.
    s.run("push ds\n mov ax,40h\n mov ds,ax\n sti\n mov bx,[6Ch]\n mov cx,4\n.h: hlt\n loop .h\n mov ax,[6Ch]\n cmp ax,bx\n setne al\n stosb\n pop ds",
          ("HLT wakes, the clock runs", 1))
    s.begin("program")
    # Memory: blocks, their neighbours, what a program shrinks and grows.
    s.run("mov bx,1000h\n mov ah,4Ah\n int 21h\n sbb ax,ax\n stosw", ("AH=4A: we keep 64 KB", 2))
    s.run("""mov bx,10h
 mov ah,48h
 int 21h
 mov si,ax
 mov ah,48h
 int 21h
 mov bp,ax
 sub ax,si
 stosw
 mov ah,48h
 int 21h
 mov dx,ax
 sub ax,bp
 stosw
 push es
 mov es,bp
 mov ah,49h
 int 21h
 mov bx,8
 mov ah,48h
 int 21h
 mov cx,ax
 sub ax,bp
 pop es
 stosw
 push es
 mov es,si
 mov bx,0FFFFh
 mov ah,4Ah
 int 21h
 pop es
 stosw
 mov ax,bx
 cmp ax,10h
 sete al
 stosb
 push es
 mov es,cx
 mov ah,49h
 int 21h
 mov es,si
 mov bx,20h
 mov ah,4Ah
 int 21h
 pop es
 stosw
 push es
 mov es,dx
 mov ah,49h
 int 21h
 mov es,si
 mov ah,49h
 int 21h
 mov ax,1234h
 mov es,ax
 mov ah,49h
 int 21h
 pop es
 stosw
 mov ax,5801h
 mov bx,2
 int 21h
 mov ah,48h
 mov bx,10h
 int 21h
 mov si,ax
 add ax,10h
 stosw
 push es
 mov es,si
 mov ah,49h
 int 21h
 pop es
 mov ax,5801h
 xor bx,bx
 int 21h""", ("three blocks, a hole, first fit", 6), ("grow into a neighbour: error, what there was", 3),
          ("grow over a freed one", 2, (0, 1)), ("AH=49 of no block", 2), ("last fit: where it ends", 2))
    s.begin("program")
    # Children.
    exe = """push di
 mov cx,CHILD
 mov al,0EEh
 rep stosb
 pop di
 push ds
 push es
 xor ax,ax
 mov ds,ax
 mov word [180h],di
 mov ax,cs
 mov [182h],ax
 mov ds,ax
 mov es,ax
 mov word [7100h],0
 mov word [7102h],7000h
 mov [7104h],ax
 mov word [7106h],5Ch
 mov [7108h],ax
 mov word [710Ah],6Ch
 mov [710Ch],ax
 mov dx,7040h
 mov bx,7100h
 push di
 mov [cs:70F0h],sp
 mov ax,4B00h
 int 21h
 cli
 mov bx,cs
 mov ss,bx
 mov sp,[cs:70F0h]
 sti
 pop di
 pop es
 pop ds
 add di,CHILD
 pushf
 stosw
 pop ax
 and ax,1
 stosw
 mov ah,4Dh
 int 21h
 stosw
 mov ah,4Dh
 int 21h
 stosw"""
    for prog in ("CHILD.COM", "CHILD.EXE", "CHILDL.EXE"):
        for how in "QRIT":
            if how in "RI" and prog != "CHILD.COM":
                continue
            s.text(prog, 0x7040)
            s.poke(OWN, 0x7000, b"\x06 " + how.encode() + b" X.Y\r")
            n = f"{prog} {how}"
            s.run(exe.replace("CHILD", str(CHILD)),
                  (f"{n}: AX BX CX DX SI DI BP FL", 14, (6, 7, 13)), (f"{n}: DS ES CS SS against the PSP", 8), (f"{n}: SP", 2),
                  (f"{n}: the word a RET takes", 2), (f"{n}: PSP 0", 2), (f"{n}: PSP top against its block", 2),
                  (f"{n}: block: M/Z, owner", 3), (f"{n}: block: name", 8), (f"{n}: PSP 5", 1),
                  (f"{n}: handles, where", 6), (f"{n}: handles", 8, (5,)), (f"{n}: PSP 50", 3), (f"{n}: FCB 1", 12), (f"{n}: FCB 2", 12),
                  (f"{n}: command line", 10), (f"{n}: vectors 22h 23h", 2), (f"{n}: environment: count, path", 26, range(15, 26)),
                  (f"{n}: EXEC: AX", 2, (0, 1)), (f"{n}: EXEC: CF", 2), (f"{n}: AH=4D", 2), (f"{n}: AH=4D again", 2))
            s.begin("program")
    for prog, t in (("NOFILE.EXE", "no file"), ("TEST.TXT", "not a program")):
        s.text(prog, 0x7040)
        if prog == "NOFILE.EXE":
            s.run("push es\n mov ax,cs\n mov es,ax\n mov dx,7040h\n mov bx,7100h\n mov ax,4B00h\n int 21h\n pop es\n stosw\n sbb ax,ax\n stosw", (f"EXEC: {t}", 4))


GROUPS = {"video": video, "planar": planar, "modex": modex, "leave12": leave12, "text": text, "pixels": pixels, "palette": palette,
          "keyboard": keyboard, "mouse": mouse, "chips": chips, "sound": sound, "dos": dos, "memory": memory, "program": program}


CFG = {"modex": "[video]\nvga_pages = 3\n"}      # a group's settings in its .dos


# --- the two machines -------------------------------------------------------------

def lay(d, steps):
    os.makedirs(os.path.join(d, "SUB"))
    subprocess.run(["nasm", "-f", "bin", "-o", os.path.join(d, "COMPARE.COM"),
                    os.path.join(ROOT, "tests", "guest", "compare.asm")], check=True)
    for n, flags in (("CHILD.COM", ()), ("CHILD.EXE", ("-DEXE", "-DMAXA=0FFFFh")), ("CHILDL.EXE", ("-DEXE", "-DMAXA=40h"))):
        subprocess.run(["nasm", "-f", "bin", *flags, "-o", os.path.join(d, n),
                        os.path.join(ROOT, "tests", "guest", "compchil.asm")], check=True)
    for n, data in (("STEPS.BIN", steps), ("TEST.TXT", b"DosAT compare test file\r\n"), ("SUB/IN.TXT", b"in\r\n")):
        with open(os.path.join(d, n), "wb") as f:
            f.write(data)


def in_dosbox(exe, tmp, name, steps):
    d = os.path.join(tmp, "dbx-" + name)
    lay(os.path.join(d, "c"), steps)
    with open(os.path.join(d, "c.conf"), "w") as f:
        f.write("[dosbox]\nmachine=vgaonly\nmemsize=8\nstartbanner=false\nquit warning=false\n"
                "[cpu]\ncputype=386\ncore=normal\ncycles=fixed 20000\n[sblaster]\nsbtype=sb16\n"
                "[dos]\nver=5.0\n[log]\nlogfile=/dev/null\n"
                f"[autoexec]\nmount c {d}/c\nc:\nCOMPARE.COM\nexit\n")
    env = dict(os.environ, SDL_VIDEODRIVER="dummy", SDL_AUDIODRIVER="dummy")
    top = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(exe))))
    for r, _, _ in os.walk(top):                # an unpacked package brings its libraries
        if r.endswith("x86_64-linux-gnu"):
            env["LD_LIBRARY_PATH"] = r
            break
    subprocess.run([exe, "-conf", "c.conf", "-nogui", "-nomenu", "-time-limit", "40"], cwd=d, env=env,
                   stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=60)
    with open(os.path.join(d, "c", "OUT.BIN"), "rb") as f:
        return f.read()


def in_dosat(args, tmp, name, steps):
    from scripts.common import tier2_media
    from scripts.common.elf import get_symbols
    from scripts.common.target import Image, open_target
    fw = tier2_media.firmware_dir(args.firmware_dir)
    work = os.path.join(tmp, "at-" + name)
    content = os.path.join(work, "content")
    shutil.copytree(os.path.join(os.path.dirname(os.path.abspath(fw)), "sd_content"), content)
    lay(os.path.join(content, "dos", "COMPARE"), steps)
    rom = os.path.join(work, "COMPARE.dos")
    with open(rom, "w") as f:
        f.write("[gamepad]\nmouse = on\n" + CFG.get(name, "") + "[autoexec]\nCOMPARE.COM P\n")
    sd = os.path.join(work, "sd.img")
    subprocess.run([sys.executable, "scripts/sdcard.py", "--image", sd, "--core", args.core, "--rom", rom,
                    "--content", content], check=True, stdout=subprocess.DEVNULL, cwd=ROOT)
    syms = get_symbols(args.elf)
    runner = open_target(args, Image(bank1=os.path.join(fw, "qemu_bank1.bin"), bank2=os.path.join(fw, "qemu_bank2.bin"),
                                     extflash=os.path.join(fw, "extflash.bin"), sdcard=sd, elf=args.elf, intflash_bank=1))
    try:
        runner.start()
        b, ax, end, lent = runner.backend, 0, time.time() + 55, []
        while time.time() < end and ax != 0xC0DE:
            time.sleep(0.5)
            try:
                if b.read_uint32(syms["core_magic"]) == 0x54494E59 and b.read_uint32(syms["core_ready"]):
                    st = b.read_uint32(syms["cpu_state_ptr"])
                    ax = b.read_uint32(st) & 0xFFFF if st else 0
                    if name == "leave12" and b.read_memory(syms["x86_video_mode_byte"], 1)[0] == 0x13:
                        lent.append(b.read_uint32(syms["x86_pg_donated"]))
            except Exception:           # the timeline's end stops the emulator
                break
        if ax != 0xC0DE:
            print(f"  {name}: DosAT did not reach the end (AX {ax:04X})")
        elif name == "leave12":
            print(f"  {name}: of the guest's frames, still lent in 13h: {lent}")
            if not lent or lent[-1] > lent[0]:
                return b""
        time.sleep(1)
        out = os.path.join(work, "OUT.BIN")     # the emulator runs on its own copy of the card
        subprocess.run(["mcopy", "-o", "-i", runner.sdcard.spec, "::/dos/COMPARE/OUT.BIN", out], check=False)
    finally:
        runner.stop()
    os.remove(sd)
    return open(out, "rb").read() if os.path.exists(out) else b""


# --- reading the answers ------------------------------------------------------------

def show(kind, raw, detail):
    if kind == "int":
        v = dict(zip(REGS, struct.unpack("<9H", raw)))
        see, fl = detail
        o = []
        for r in see:
            if r[1] in "lh":
                o.append(f"{r}={(v[r[0] + 'x'] >> (8 if r[1] == 'h' else 0)) & 255:02X}")
            else:
                o.append(f"{r}={v[r]:04X}")
        if fl & CF:
            o.append(f"CF={v['fl'] & 1}")
        if fl & ZF:
            o.append(f"ZF={v['fl'] >> 6 & 1}")
        return " ".join(o)
    if kind == "bytes":
        return f"{raw[0] & detail:02X}"
    if kind == "mem":
        off, skip = detail
        return " ".join("--" if off + i in skip else f"{b:02X}" for i, b in enumerate(raw))
    return raw.hex()


def compare(s, dbx, at, everything):
    at_ = dict.fromkeys(("steps", "same", "known"), 0)
    diffs, i = [], 0
    for group, t, kind, size, detail in s.log:
        a, b = dbx[i:i + size], at[i:i + size]
        i += size
        if len(a) < size:
            diffs.append((group, t, "-", "DOSBox-X never got here"))
            break
        if len(b) < size:
            diffs.append((group, t, show(kind, a, detail), "DosAT never got here"))
            break
        at_["steps"] += 1
        x, y = show(kind, a, detail), show(kind, b, detail)
        if x == y:
            at_["same"] += 1
            if everything:
                print(f"    = {group:8} {t}: {x}")
        elif (group, t, y) in KNOWN:
            at_["known"] += 1
        else:
            diffs.append((group, t, x, y))
    return at_, diffs


def main():
    from scripts.common.target import add_target_args
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    add_target_args(p)
    p.add_argument("--dosbox", help="the dosbox-x program")
    p.add_argument("--only", help="groups, by commas: " + ", ".join(GROUPS))
    p.add_argument("--core", default="build/dosat.bin", help="the packed core, its modules beside it in dosat/")
    p.add_argument("--elf", default="build/core/dos_core.elf")
    p.add_argument("--save", help="keep DOSBox-X's answers in this folder")
    p.add_argument("--ref", help="answers kept by --save, in place of DOSBox-X")
    p.add_argument("--known", help="the differences already looked at (tests/compare/known.txt): not reported")
    p.add_argument("--write-known", help="write every difference of this run to that file")
    p.add_argument("--all", action="store_true", help="print the answers that agree too")
    p.add_argument("--dosbox-only", action="store_true", help="run DOSBox-X alone (to look at its answers)")
    p.add_argument("--firmware-dir", default="references/game-and-watch-retro-go-sd/build")
    args = p.parse_args()
    if not args.dosbox and not args.ref:
        p.error("--dosbox PROGRAM or --ref FOLDER")
    if args.timeline is None:
        args.timeline = "timelines/start-preselected-game.tl"
    os.makedirs(os.path.join(ROOT, "build", "run"), exist_ok=True)
    tmp = tempfile.mkdtemp(prefix="compare-", dir=os.path.join(ROOT, "build", "run"))

    def clean():
        if not args.keep_temp:
            shutil.rmtree(tmp, ignore_errors=True)
    atexit.register(clean)
    total, found = 0, []
    if args.known:
        with open(args.known, encoding="utf-8") as f:
            KNOWN.update(tuple(x.rstrip("\n").split("\t")) for x in f if x.strip() and x[0] != "#")
    for name in args.only.split(",") if args.only else GROUPS:
        s = Steps()
        GROUPS[name](s)
        s.code.append(0)
        s.link()
        if len(s.code) > BUF - 0x500:
            sys.exit(f"{name}: {len(s.code)} bytes of steps, {BUF - 0x500} fit")
        keep = os.path.join(args.ref or args.save or tmp, name + ".bin")
        if args.ref:
            dbx = open(keep, "rb").read()
        else:
            dbx = in_dosbox(args.dosbox, tmp, name, s.code)
            if args.save:
                os.makedirs(args.save, exist_ok=True)
                open(keep, "wb").write(dbx)
        at = dbx if args.dosbox_only else in_dosat(args, tmp, name, s.code)
        n, diffs = compare(s, dbx, at, args.all)
        total += len(diffs)
        found += [(g, t, y) for g, t, x, y in diffs]
        print(f"== {name}: {n['steps']} answers, {n['same']} the same, {n['known']} known, {len(diffs)} different", flush=True)
        for g, t, x, y in diffs:
            print(f"   {t}\n      DOSBox-X {x}\n      DosAT    {y}")
    if args.write_known:
        with open(args.write_known, "w", encoding="utf-8") as f:
            f.write("# dosbox_compare.py: group, step, DosAT's answer where it is not DOSBox-X's\n")
            f.writelines("\t".join(x) + "\n" for x in found)
    return total


if __name__ == "__main__":
    sys.exit(1 if main() else 0)
