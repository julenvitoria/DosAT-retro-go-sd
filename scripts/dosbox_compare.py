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

Nothing here measures speed. `trace`, `times` and `blaster` measure TIME: how long the
retrace, the timers, the waits and the Sound Blaster take, in counts of the interval
timer read by the guest itself, so that gwemu's own pace does not enter.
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
STEPS = 0x1000
OWN = 0xFFFF
EXIT_INFO, CODE_K = 2200, 2248            # X86CPUState.exit_info, code_k (offset.c)
REGS = ("ax", "bx", "cx", "dx", "si", "di", "bp", "fl", "es")
CF, ZF = 1, 0x40

# (group, step's text) -> why the difference is accepted
# (group, step, our answer), from --known: a difference looked at and left as it is.
KNOWN = set()
TABLE = []            # the times: group, step, DOSBox-X, DosAT, near enough
SLOW = {"trace": 200, "times": 300, "blaster": 300}      # seconds a group may need in gwemu


class Steps:
    """The list for the guest, and beside it what each answer means."""

    def __init__(self):
        self.code = bytearray()
        self.ends = []                     # where in the list each one ends
        self.log = []                       # (group, text, kind, size, detail)
        self.group = "?"
        self._asm = []

    def _add(self, text, kind, size, detail=None):
        self.log.append((self.group, text, kind, size, detail))
        self.ends.append(len(self.code))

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

    def fuzz(self, asm, keep=0x8D5, n=64, opt=0, seed=1):
        """`asm` from n random states (compare.asm, op_fuzz); `keep`: the flags the processor defines."""
        self._asm.append((len(self.code), asm))
        self.code += b"\x0d\0\0" + struct.pack("<IHHI", keep, n, opt, seed)
        t = asm.strip().replace("\n", ";")
        if opt & 0x80:
            for i in range(n):
                self._add(f"{t} #{i}", "case", 104, keep)
        else:
            self._add(t, "mem", 4, (0, set()))
            self._add(t + " (all flags)", "mem", 4, (0, set()))

    def link(self):
        """Assemble the routines, all in one go, and put them in their places."""
        if not self._asm:
            return
        with tempfile.TemporaryDirectory(dir=os.path.join(ROOT, "build", "run")) as d:
            src = "bits 16\ncpu 586\norg 0\n"
            for i, (_, a) in enumerate(self._asm):
                end = "" if self.code[self._asm[i][0]] == 13 else "\nret"
                src += f"dw e{i}-b{i}\nb{i}:\n{a}{end}\ne{i}:\n"
            with open(os.path.join(d, "a.asm"), "w") as f:
                f.write(src)
            subprocess.run(["nasm", "-f", "bin", "-o", os.path.join(d, "a"), os.path.join(d, "a.asm")], check=True)
            raw = open(os.path.join(d, "a"), "rb").read()
        out, at, i, grown = bytearray(), 0, 0, []
        for pos, _ in self._asm:
            n = 2 + struct.unpack_from("<H", raw, i)[0]
            grown.append((pos, n - 2))
            out += self.code[at:pos + 1] + raw[i:i + n]
            at, i = pos + 3, i + n
        self.code = out + self.code[at:]
        self.ends = [e + sum(n for p, n in grown if p < e) for e in self.ends]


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


def console(s):
    """What DOS's console makes of tabs and of ESC [ sequences (ANSI.SYS)."""
    s.begin("console")
    s.int(0x10, 3, see="")
    s.int(0x2F, 0x1A00, see="al", text="ANSI.SYS")
    for n, t in (("a tab", "ab\tc\td\r\n"), ("colours", "\x1b[1;33;44mYellow\x1b[0m plain\x1b[5;31mred"),
                 ("place", "\x1b[10;20Hhere\x1b[3Aup\x1b[2Bdown\x1b[10Cright\x1b[30Dleft"), ("place f", "\x1b[;5fF\x1b[99;99Hend"),
                 ("save and restore", "\x1b[5;5H\x1b[ssaved\x1b[20;1Haway\x1b[uback"), ("clear to the end", "\x1b[10;22H\x1b[42m\x1b[K"),
                 ("reverse", "\x1b[7mR\x1b[0;36mC"), ("unknown", "\x1b[7hx\x1b[1qy\x1bZz"), ("a colour past the edge", "\x1b[12;78H\x1b[35mabcdef"),
                 ("clear", "\x1b[2Jtop"), ("a long one", "\x1b[0;1;5;33;44;31;42mlong")):
        s.text(t + "$")
        s.int(0x21, 0x0900, dx=BUF, see="", text=f"{n}")
        s.int(0x10, 0x0300, see="dx", text=f"{n}: cursor")
        s.sum(0xB800, 0, 4000, f"{n}: page")
    s.int(0x21, 0x0200, dx=9, see="")
    s.int(0x10, 0x0300, see="dx", text="AH=02 tab: cursor")
    s.text("\x1b[4;7H\x1b[6n$")
    s.int(0x21, 0x0900, dx=BUF, see="")
    for i in range(6):
        s.int(0x21, 0x0800, see="al", text=f"report of the cursor, {i}")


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
        s.int(0x10, 0x0200, dx=0x1803, see="")
        s.int(0x10, 0x0920, bx=0x5E, cx=4, see="")
        s.int(0x10, 0x0E0A, bx=7, see="")
        look("AH=0E new line in colour")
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
    # E2h: a byte worked out from the argument, written to memory by DMA (CT-VOICE's lock).
    s.fill(0x8000, 0, 8, 0x11)
    for port, v in ((0x0A, 5), (0x0B, 0x45), (0x0C, 0), (2, 0), (2, 0), (3, 5), (3, 0), (0x83, 8), (0x0A, 1)):
        s.out(port, v)
    for v in (0x00, 0x5A, 0xFF, 0x01, 0x80, 0x37):
        ask((0xE2, v), 0, "DSP E2h")
    s.out(0x0A, 5)
    s.peek(0x8000, 0, 8, "DSP E2h: the bytes it left in memory")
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


# --- the hardware behind the BIOS: what a program that talks to the chips finds -----

# [cs:7000h] counts the interrupts of vector {v} while {code} runs and {ticks} ticks go by.
IRQ = """push ds
 xor ax,ax
 mov ds,ax
 cli
 push dword [{v}*4]
 mov ax,cs
 shl eax,16
 call .here
.here: pop ax
 add ax,.h-.here
 mov [{v}*4],eax
 mov word [cs:7000h],0
 in al,21h
 push ax
 in al,0A1h
 push ax
 {code}
 sti
 mov ax,40h
 mov ds,ax
 mov bx,[6Ch]
 mov ecx,{spin}
.w: mov ax,[6Ch]
 sub ax,bx
 cmp ax,{ticks}
 jae .out
 a32 loop .w
.out: cli
 {undo}
 pop ax
 out 0A1h,al
 pop ax
 out 21h,al
 xor ax,ax
 mov ds,ax
 pop dword [{v}*4]
 pop ds
 sti
 mov ax,[cs:7000h]
 jmp .end
.h: inc word [cs:7000h]
 push ax
 push dx
 {inh}
 mov al,20h
 {slave}
 out 20h,al
 pop dx
 pop ax
 iret
.end: {answer}
"""


def irq(s, t, v, code, undo="nop", inh="nop", slave="nop", ticks=6, answer="", size=1, spin=3000000):
    """How many interrupts `v` calls: none, one, or more (the count itself moves)."""
    a = answer or "cmp ax,3\n jb .n\n mov al,3\n.n: stosb"
    s.run(IRQ.format(v=v, code=code, undo=undo, inh=inh, slave=slave, ticks=ticks, answer=a, spin=spin), (t, size))


def hard(s):
    s.begin("hard")
    # The keyboard and its controller, by hand: what comes back on 60h (count, bytes).
    for t, seq in (("LEDs", "60:ED 60:02"), ("echo", "60:EE"), ("identify", "60:F2"), ("rate", "60:F3 60:20"),
                   ("enable", "60:F4"), ("defaults", "60:F6"), ("which scan codes", "60:F0 60:00"),
                   ("command byte", "64:20"), ("command byte written", "64:60 60:45 64:20"), ("self test", "64:AA"),
                   ("interface test", "64:AB"), ("keyboard on", "64:AE"), ("mouse port test", "64:A9"),
                   ("output port", "64:D0"), ("a byte put back", "64:D2 60:5A"), ("reset", "60:FF"), ("on again", "64:AE 60:F4")):
        asm = "cli\n in al,21h\n push ax\n or al,2\n out 21h,al\n xor bx,bx\n mov [cs:7000h],bx\n mov [cs:7002h],bx\n"
        for i, w in enumerate(seq.split()):
            port, v = w.split(":")
            asm += f"""mov cx,4000
.a{i}: in al,64h
 test al,2
 loopnz .a{i}
 mov al,0{v}h
 out {port}h,al
 mov dx,60
.b{i}: mov cx,200
.c{i}: in al,64h
 test al,1
 jnz .d{i}
 loop .c{i}
 dec dx
 jnz .b{i}
 jmp .e{i}
.d{i}: in al,60h
 cmp bx,3
 jae .b{i}
 mov [cs:bx+7000h],al
 inc bx
 jmp .b{i}
.e{i}:
"""
        s.run(asm + "pop ax\n out 21h,al\n sti\n mov al,bl\n stosb\n mov ax,[cs:7000h]\n stosw\n mov al,[cs:7002h]\n stosb", (f"keyboard: {t}", 4))
    s.begin("hard")
    # The clock chip.
    for r_ in (0x01, 0x03, 0x05, 0x40, 0x33):
        s.out(0x70, r_)
        s.out(0x71, 0x12)
        s.out(0x70, r_)
        s.inb(0x71, f"clock: {r_:02X}h keeps 12h")
    slave = "out 0A0h,al"
    s.begin("hard")
    irq(s, "clock: periodic interrupt", 0x70, "in al,0A1h\n and al,0FEh\n out 0A1h,al\n in al,21h\n and al,0FBh\n out 21h,al\n"
        "mov al,0Bh\n out 70h,al\n mov al,42h\n out 71h,al\n mov al,0Ch\n out 70h,al\n in al,71h",
        "mov al,0Bh\n out 70h,al\n mov al,2\n out 71h,al", "mov al,0Ch\n out 70h,al\n in al,71h", slave)
    irq(s, "clock: update interrupt", 0x70, "in al,0A1h\n and al,0FEh\n out 0A1h,al\n in al,21h\n and al,0FBh\n out 21h,al\n"
        "mov al,0Bh\n out 70h,al\n mov al,12h\n out 71h,al\n mov al,0Ch\n out 70h,al\n in al,71h",
        "mov al,0Bh\n out 70h,al\n mov al,2\n out 71h,al", "mov al,0Ch\n out 70h,al\n in al,71h", slave, ticks=24, spin=12000000,
        answer="cmp ax,1\n cmc\n setc al\n stosb")
    s.run("mov cx,0\n mov dx,8000\n mov ah,86h\n int 15h\n setc al\n stosb", ("INT 15h AH=86 waits", 1))
    s.run("push es\n mov byte [cs:7000h],0\n push cs\n pop es\n mov bx,7000h\n mov cx,0\n mov dx,8000\n mov ax,8300h\n int 15h\n setc al\n pop es\n stosb\n"
          "push ds\n mov ax,40h\n mov ds,ax\n sti\n mov bx,[6Ch]\n.w: mov ax,[6Ch]\n sub ax,bx\n cmp ax,4\n jb .w\n pop ds\n mov al,[cs:7000h]\n stosb",
          ("INT 15h AH=83: flag after the wait", 2))
    # The timer.
    s.begin("hard")
    for m in range(6):
        s.run(f"mov al,{0xB0 | m << 1}\n out 43h,al\n in al,61h\n and al,0FCh\n out 61h,al\n or al,1\n out 61h,al\n mov al,0\n out 42h,al\n mov al,80h\n out 42h,al\n"
              "mov cx,300\n.l: loop .l\n mov al,80h\n out 43h,al\n in al,42h\n mov bl,al\n in al,42h\n mov bh,al\n cmp bx,8000h\n setb al\n stosb\n"
              "mov al,0E8h\n out 43h,al\n in al,42h\n and al,3Fh\n stosb\n in al,61h\n and al,0FCh\n out 61h,al", (f"timer 2, mode {m}: it counts; its status", 2))
    s.run("mov al,0C2h\n out 43h,al\n in al,40h\n mov bl,al\n in al,40h\n mov bh,al\n mov al,0E2h\n out 43h,al\n in al,40h\n and al,3Fh\n stosb", ("timer 0 status by read-back", 1))
    s.run("mov al,40h\n out 43h,al\n in al,41h\n mov ah,al\n mov cx,50\n.l: loop .l\n mov al,40h\n out 43h,al\n in al,41h\n cmp al,ah\n setne al\n stosb",
          ("timer 1 (memory refresh) counts", 1))
    s.run("mov al,0B1h\n out 43h,al\n mov al,0\n out 42h,al\n mov al,10h\n out 42h,al\n in al,61h\n or al,1\n out 61h,al\n mov cx,60\n.l: loop .l\n mov al,80h\n out 43h,al\n"
          "in al,42h\n mov ah,al\n and al,0Fh\n cmp al,0Ah\n setb al\n mov bl,al\n mov al,ah\n shr al,4\n cmp al,0Ah\n setb al\n and al,bl\n stosb\n in al,42h\n in al,61h\n and al,0FCh\n out 61h,al",
          ("timer 2 in decimal", 1))
    irq(s, "timer 0, mode 0: one interrupt", 8, "mov al,30h\n out 43h,al\n mov al,0\n out 40h,al\n mov al,10h\n out 40h,al",
        "mov al,36h\n out 43h,al\n mov al,0\n out 40h,al\n out 40h,al", ticks=6, spin=400000)
    irq(s, "timer 0 four times faster", 8, "mov al,36h\n out 43h,al\n mov al,0\n out 40h,al\n mov al,40h\n out 40h,al",
        "mov al,36h\n out 43h,al\n mov al,0\n out 40h,al\n out 40h,al", ticks=6, spin=1500000)
    # The interrupt controllers.
    s.begin("hard")
    irq(s, "timer: in service inside its interrupt", 8, "mov byte [cs:7002h],0", "mov al,0Ah\n out 20h,al", "mov al,0Bh\n out 20h,al\n in al,20h\n mov [cs:7002h],al",
        ticks=6, spin=1500000, answer="mov al,[cs:7002h]\n and al,1\n stosb")
    s.run("cli\n in al,21h\n push ax\n or al,1\n out 21h,al\n mov al,0Ah\n out 20h,al\n mov ecx,300000\n.l: in al,20h\n test al,1\n jnz .g\n a32 loop .l\n.g: and al,1\n stosb\n pop ax\n out 21h,al\n sti",
          ("timer requested while masked", 1))
    irq(s, "timer moved to vector 50h (ICW2)", 0x50, "mov al,11h\n out 20h,al\n mov al,50h\n out 21h,al\n mov al,4\n out 21h,al\n mov al,1\n out 21h,al\n mov al,0FEh\n out 21h,al",
        "mov al,11h\n out 20h,al\n mov al,8\n out 21h,al\n mov al,4\n out 21h,al\n mov al,1\n out 21h,al", spin=900000)
    irq(s, "INT 0Ah stands for IRQ 9 (INT 71h)", 0x0A, "int 71h")
    s.run("in al,0A1h\n push ax\n mov al,0A5h\n out 0A1h,al\n in al,0A1h\n stosb\n pop ax\n out 0A1h,al", ("second controller keeps its mask", 1))
    # Sound Blaster commands: each one, then E1h. A command whose arguments we miscount shifts the answer.
    s.begin("hard")
    P = 0x220
    put = "\n".join(f"""mov cx,400
.p{{i}}: mov dx,{P + 0xC}
 in al,dx
 test al,80h
 loopnz .p{{i}}
 mov al,{{v}}
 out dx,al""".split("\n"))
    def dsp(seq, tail):
        a = f"mov dx,{P + 6}\n mov al,1\n out dx,al\n mov cx,200\n.r1: in al,dx\n loop .r1\n xor al,al\n out dx,al\n mov cx,2000\n.r2: mov dx,{P + 0xE}\n in al,dx\n test al,80h\n loopz .r2\n mov dx,{P + 0xA}\n in al,dx\n"
        for i, v in enumerate(seq):
            a += put.format(i=i, v=v) + "\n"
        return a + tail
    get2 = "\n".join(f"mov cx,3000\n.g{i}: mov dx,{P + 0xE}\n in al,dx\n test al,80h\n loopz .g{i}\n mov dx,{P + 0xA}\n in al,dx\n stosb" for i in range(2))
    for t, seq in (("80h silence", (0x80, 0x03, 0x00)), ("38h MIDI byte", (0x38, 0xE1)), ("45h", (0x45,)), ("47h", (0x47,)),
                   ("04h", (0x04, 0xE1)), ("05h", (0x05, 0xE1, 0xE1)), ("0Eh", (0x0E, 0xE1, 0xE1)), ("F9h", (0xF9, 0xE1)), ("FAh", (0xFA, 0xE1, 0xE1)),
                   ("41h rate", (0x41, 0x2B, 0x11)), ("42h rate", (0x42, 0x2B, 0x11)), ("48h", (0x48, 0xFF, 0)), ("D9h", (0xD9,)), ("A0h", (0xA0,)), ("A8h", (0xA8,)), ("30h", (0x30,)), ("34h, then reset", (0x34,))):
        s.run(dsp((*seq, 0xE1), get2), (f"DSP {t}, then its version", 2))
    s.run(dsp((0x20,), get2), ("DSP 20h: one sample in", 2))
    s.run(dsp((0xF8,), get2), ("DSP F8h", 2))
    s.run(dsp((0x08, 0x03), get2), ("DSP 08h 03h: advanced chip", 2))
    for t, seq in (("F2h", (0xF2,)), ("80h: a silence of 100 samples", (0x40, 0xA6, 0x80, 99, 0)), ("14h: 100 bytes", (0x40, 0xA6, 0x14, 99, 0)),
                   ("1Ch: blocks of 100", (0x40, 0xA6, 0x48, 99, 0, 0x1C)), ("24h: 100 bytes in", (0x40, 0xA6, 0x24, 99, 0)),
                   ("C0h: 100 bytes", (0x41, 0x2B, 0x11, 0xC0, 0, 99, 0)), ("B0h: 100 words", (0x41, 0x2B, 0x11, 0xB0, 0x10, 99, 0))):
        s.begin("hard")
        s.fill(0x8000, 0, 0x400, 0x80)
        dma = "mov al,5\n out 0Ah,al\n mov al,%d\n out 0Bh,al\n xor al,al\n out 0Ch,al\n out 2,al\n out 2,al\n out 3,al\n mov al,2\n out 3,al\n mov al,8\n out 83h,al\n mov al,1\n out 0Ah,al\n" % (0x45 if "in" in t.split()[-1] else 0x59)
        dma += "mov al,5\n out 0D4h,al\n mov al,59h\n out 0D6h,al\n xor al,al\n out 0D8h,al\n out 0C4h,al\n out 0C4h,al\n out 0C6h,al\n mov al,1\n out 0C6h,al\n mov al,8\n out 8Bh,al\n mov al,1\n out 0D4h,al\n"
        irq(s, f"Sound Blaster interrupts, {t}", 0x0D, "in al,21h\n and al,0DFh\n out 21h,al\n sti\n" + dma + dsp(seq, "nop"),
            f"mov dx,{P + 6}\n mov al,1\n out dx,al\n mov cx,200\n.z: in al,dx\n loop .z\n xor al,al\n out dx,al",
            f"mov dx,{P + 0xE}\n in al,dx\n mov dx,{P + 0xF}\n in al,dx", ticks=12, spin=6000000)
    s.begin("hard")
    for r_, v in [(x, 0xFF) for x in (0x30, 0x32, 0x34, 0x36, 0x38, 0x3A, 0x3B, 0x3C, 0x3D, 0x3E, 0x3F, 0x41, 0x43, 0x44, 0x46)]:
        s.out(P + 4, r_)
        s.inb(P + 5, f"mixer {r_:02X}h")
        s.out(P + 5, v)
        s.inb(P + 5, f"mixer {r_:02X}h after FFh")
    s.out(P + 4, 0)
    s.out(P + 5, 0)
    for p_ in (0x388, 0x38A, 0x222):
        s.inb(p_, f"FM status on {p_:03X}h", 0x06)
    # Other cards and ports a program looks for.
    s.begin("hard")
    s.run("mov dx,331h\n mov cx,2000\n.a: in al,dx\n test al,40h\n loopnz .a\n mov al,0FFh\n out dx,al\n mov cx,4000\n.b: in al,dx\n test al,80h\n loopnz .b\n and al,80h\n stosb\n dec dx\n in al,dx\n stosb",
          ("MPU-401 answers FEh to a reset", 2))
    for p_, m, t in ((0x331, 0xC0, "MPU-401 status"), (0x378, 0xFF, "printer data"), (0x379, 0xFF, "printer status"), (0x37A, 0xFF, "printer control"), (0x3FD, 0xFF, "serial 1 line"), (0x3FE, 0xF0, "serial 1 modem"),
                     (0x3FA, 0xFF, "serial 1 interrupts"), (0x2FD, 0xFF, "serial 2 line"), (0x3F4, 0xFF, "floppy status"), (0x1F7, 0xFF, "hard disk status"), (0x240, 0xFF, "240h (GUS)"), (0x530, 0xFF, "530h (WSS)"),
                     (0x210, 0xFF, "210h"), (0x41, 0, "timer 1"), (0x80, 0, "80h"), (0x3CA, 0xFF, "feature control"), (0x3C3, 0xFF, "VGA enable"), (0x3BC, 0xFF, "printer at 3BCh")):
        s.inb(p_, t, m)
    s.out(0x201, 0)
    s.inb(0x201, "joystick just after its trigger")
    # Video registers the modes do not show.
    s.begin("hard")
    s.int(0x10, 0x13, see="", text="mode 13h")
    for r_ in (0x22, 0x24, 0x26, 0x19, 0x1E, 0x40):
        s.out(0x3D4, r_)
        s.inb(0x3D5, f"CRTC {r_:02X}h")
    for r_ in (5, 6, 7, 8):
        s.out(0x3C4, r_)
        s.inb(0x3C5, f"sequencer {r_:02X}h")
    for r_ in (9, 0x0A, 0x0F):
        s.out(0x3CE, r_)
        s.inb(0x3CF, f"graphics {r_:02X}h")
    s.out(0x3C7, 5)
    s.inb(0x3C7, "DAC state, reading", 3)
    s.out(0x3C8, 5)
    s.inb(0x3C7, "DAC state, writing", 3)
    for v in (0x00, 0x3F):
        s.out(0x3C8, 0)
        for _ in range(3):
            s.out(0x3C9, v)
        s.retrace()
        s.inb(0x3C2, f"monitor sense, colour 0 at {v:02X}h", 0x10)
    s.out(0x3D4, 0x11)
    s.out(0x3D5, 0x8E)
    s.out(0x3D4, 0)
    s.out(0x3D5, 0x77)
    s.inb(0x3D5, "CRTC 0 written while locked")
    s.out(0x3D4, 7)
    s.out(0x3D5, 0xFF)
    s.inb(0x3D5, "CRTC 7 written while locked")
    s.run("mov dx,3DAh\n cli\n.a: in al,dx\n test al,8\n jz .a\n.b: in al,dx\n test al,8\n jnz .b\n xor bx,bx\n xor cx,cx\n.c: in al,dx\n test al,8\n jnz .d\n and al,1\n cmp al,ah\n je .c\n mov ah,al\n inc bx\n jmp .c\n.d: sti\n cmp bx,600\n setae al\n stosb",
          ("lines counted between two retraces", 1))
    s.int(0x10, 3, see="", text="mode 03h")
    # Services that say what machine this is.
    s.begin("hard")
    s.int(0x10, 0x4F00, di=BUF, see="ax", text="VESA")
    s.int(0x10, 0x4F03, see="ax", text="VESA mode")
    s.int(0x67, 0xDE00, see="ah", text="VCPI")
    s.int(0x2F, 0x1687, see="ax", text="DPMI")
    s.int(0x15, 0xC201, see="ah", fl=CF, text="PS/2 mouse")
    s.int(0x15, 0x5300, see="ah", fl=CF, text="power management")
    s.int(0x15, 0xC100, see="", fl=CF, text="extended BIOS data")
    s.int(0x1A, 0xB101, see="ah", fl=CF, text="PCI")
    s.int(0x1A, 0x0600, cx=0x2359, dx=0x5900, see="", fl=CF, text="alarm set")
    s.int(0x1A, 0x0700, see="", fl=CF, text="alarm off")
    s.int(0x1A, 0x0300, cx=0x1200, see="", fl=CF, text="clock set")
    s.int(0x14, 0x0300, see="ah", text="serial status")
    s.int(0x17, 0x0200, see="ah", text="printer status")
    s.int(0x13, 0x0100, dx=0x80, see="ah", fl=CF, text="disk status")
    s.int(0x13, 0x0201, bx=BUF, cx=1, dx=0x80, see="ah", fl=CF, text="disk sector read")
    s.int(0x13, 0x0201, bx=BUF, cx=1, dx=0, see="ah", fl=CF, text="floppy sector read")
    s.int(0x16, 0x0300 | 6, see="ah", text="AH=03 AL=06")
    s.int(0x2F, 0x1200, see="al", text="DOS internals")
    s.int(0x2F, 0x122E, see="", text="error tables")
    s.int(0x2F, 0x1600, see="al", text="Windows")
    s.int(0x2F, 0xB700, see="al", text="APPEND")
    s.int(0x2F, 0x1000, see="al", text="SHARE")
    s.int(0x2F, 0x0100, see="al", text="PRINT")
    s.int(0x2F, 0x1A00, see="al", text="ANSI")
    s.int(0x2F, 0x4800, see="al", text="DOSKEY")
    s.int(0x2F, 0x4680, see="ax", text="4680h")
    s.dos(0x5800, text="memory strategy")
    s.dos(0x5802, see="al", text="upper memory linked")
    s.dos(0x5803, bx=1, see="", text="link upper memory")
    s.dos(0x5800, text="memory strategy")
    s.dos(0x5803, bx=0, see="", text="unlink")


# --- how long things take ------------------------------------------------------------
# Every time is in counts of the interval timer (1,193,182 a second), read inside the
# guest: gwemu does not model how fast the CPU runs, and this does not ask. It asks
# whether the chips agree with EACH OTHER: retrace, FM timers, Sound Blaster, clock
# chip, BIOS waits, all against the timer. Each one is taken three times; the middle one counts.

# The clock is timer 2, free running, its turns counted by whoever waits (`call .tick`
# at least every 54 ms). NOT the BIOS tick with timer 0's count under it: DosAT keeps the
# two from different clocks, and a time taken across them is off by a whole turn at random.
def _now(ch, high):
    return f"""jmp .go
.now: push cx
 mov al,{ch << 6}
 out 43h,al
 in al,{0x40 + ch}
 mov cl,al
 in al,{0x40 + ch}
 mov ch,al
 neg cx
 movzx eax,cx
""" + (""" cmp cx,[cs:701Ch]
 jae .now1
 inc word [cs:701Eh]
.now1: mov [cs:701Ch],cx
 mov ax,[cs:701Eh]
 shl eax,16
 mov ax,cx
""" if high else "") + """ pop cx
 ret
.tick: push eax
 call .now
 pop eax
 ret
"""


NOW = _now(2, 1)
NOW0 = _now(0, 0)                         # when timer 2 is what is measured: under 54 ms
NOW2 = _now(2, 0)                         # when timer 0 is
FREE = "in al,61h\n and al,0FCh\n or al,1\n out 61h,al\n mov al,0B4h\n out 43h,al\n xor al,al\n out 42h,al\n out 42h,al\n"
WAIT_IRQ = "sti\n mov ecx,%d\n.wi: call .tick\n cmp word [cs:7010h],%d\n jae .wo\n a32 loop .wi\n.wo:"


def took(s, t, action, before="", after="", tol=3, slack=60, clock=NOW, wrap=0xFFFFFFFF):
    """How long `action` takes; `before` and `after` are not counted. Off by more than `tol` % and `slack` counts: different."""
    s.run(clock + f""".go: mov bp,3
.again: push bp
 push di
 push es
 {FREE if clock is NOW else ""}
 {before}
 call .now
 mov [cs:7000h],eax
 {action}
 call .now
 sub eax,[cs:7000h]
 and eax,{wrap}
 mov [cs:7004h],eax
 {after}
 pop es
 pop di
 mov eax,[cs:7004h]
 cld
 stosd
 pop bp
 dec bp
 jnz .again""", )
    s._add(t, "time", 12, (tol, slack))


def hook(v, inh, slave="nop"):
    """Vector `v` to a routine that counts in [cs:7010h]; undone by UNHOOK."""
    return f"""xor ax,ax
 mov fs,ax
 cli
 mov eax,[fs:{v}*4]
 mov [cs:7014h],eax
 mov ax,cs
 shl eax,16
 call .here
.here: pop ax
 add ax,.h-.here
 mov [fs:{v}*4],eax
 mov word [cs:7010h],0
 in al,21h
 mov [cs:7018h],al
 in al,0A1h
 mov [cs:7019h],al
 jmp .hooked
.h: push ax
 push dx
 inc word [cs:7010h]
 {inh}
 mov al,20h
 {slave}
 out 20h,al
 pop dx
 pop ax
 iret
.hooked:
"""


def unhook(v):
    return f"cli\n mov al,[cs:7018h]\n out 21h,al\n mov al,[cs:7019h]\n out 0A1h,al\n xor ax,ax\n mov fs,ax\n mov eax,[cs:7014h]\n mov [fs:{v}*4],eax\n sti\n"


def timer0(mode, count):
    return f"mov al,{0x30 | mode << 1}\n out 43h,al\n mov al,{count & 255}\n out 40h,al\n mov al,{count >> 8 & 255}\n out 40h,al\n"


MODE2 = timer0(2, 0)                      # one count at a time: mode 3 goes down two by two


def trace(s):
    """The picture's timing: port 3DAh against the timer."""
    s.begin("trace")
    s.run(MODE2 + "nop")
    edge = lambda n, bit, first, then, l: f"mov cx,{n}\n mov dx,3DAh\n.{l}: in al,dx\n test al,{bit}\n {first} .{l}\n.{l}b: in al,dx\n test al,{bit}\n {then} .{l}b\n loop .{l}\n"
    x240 = "mov dx,3C2h\n mov al,0E3h\n out dx,al\n mov dx,3D4h\n" + "".join(f" mov ax,{v}\n out dx,ax\n" for v in
            (0x2C11, 0x0D06, 0x3E07, 0x4109, 0xEA10, 0xAC11, 0xDF12, 0xE715, 0x0616))
    x400 = "mov dx,3D4h\n mov ax,4009h\n out dx,ax\n"
    for name, m, more in (("03h", 3, ""), ("04h", 4, ""), ("06h", 6, ""), ("07h", 7, ""), ("0Dh", 0x0D, ""), ("0Eh", 0x0E, ""), ("10h", 0x10, ""), ("12h", 0x12, ""), ("13h", 0x13, ""),
                          ("13h, 240 lines", 0x13, x240), ("13h, 400 lines", 0x13, x400)):
        s.begin("trace")
        s.int(0x10, m, see="", text=f"mode {name}")
        if more:
            s.run(more)
        port = "3BAh" if m == 7 else "3DAh"
        e = lambda *a: edge(*a).replace("3DAh", port)
        took(s, f"mode {name}: 3 pictures", e(3, 8, "jnz", "jz", "b"), e(1, 8, "jnz", "jz", "a"), clock=NOW0, wrap=0xFFFF)
        took(s, f"mode {name}: the retrace itself", e(1, 8, "jz", "jnz", "b"), e(1, 8, "jnz", "jz", "a"), tol=30, slack=40, clock=NOW0, wrap=0xFFFF)
        took(s, f"mode {name}: retrace to the first line", f"mov dx,{port}\n.z: in al,dx\n test al,1\n jnz .z\n", e(1, 8, "jnz", "jz", "a"), tol=15, slack=80, clock=NOW0, wrap=0xFFFF)
        took(s, f"mode {name}: 100 lines", e(100, 1, "jnz", "jz", "b"), e(1, 8, "jnz", "jz", "a") + e(1, 8, "jz", "jnz", "c") + e(20, 1, "jnz", "jz", "d"), clock=NOW0, wrap=0xFFFF)
    s.int(0x10, 3, see="", text="mode 03h")
    s.run(timer0(3, 0))


def times(s):
    """FM timers, clock chip, BIOS waits, timer 2, keyboard: against timer 2."""
    s.begin("times")
    s.run(MODE2 + "nop")
    fm = lambda r, v: f"mov dx,388h\n mov al,{r}\n out dx,al\n times 6 in al,dx\n inc dx\n mov al,{v}\n out dx,al\n dec dx\n times 30 in al,dx\n"
    until = lambda bit, l: f"mov dx,388h\n mov ecx,2000000\n.{l}: call .tick\n in al,dx\n test al,{bit}\n jnz .{l}o\n a32 loop .{l}\n.{l}o:\n"
    for t, r, v, on, bit in (("1 at FFh", 2, 0xFF, 0x21, 0x40), ("1 at F0h", 2, 0xF0, 0x21, 0x40), ("1 at 00h", 2, 0, 0x21, 0x40), ("2 at FFh", 3, 0xFF, 0x42, 0x20), ("2 at 00h", 3, 0, 0x42, 0x20)):
        took(s, f"FM timer {t}", fm(4, on) + until(bit, "u"), fm(4, 0x60) + fm(4, 0x80) + fm(r, v), fm(4, 0x60) + fm(4, 0x80), slack=120)
    took(s, "FM timer 1 at C0h, ten times over", "mov bx,10\n.t:" + until(0x40, "u") + fm(4, 0x80) + "dec bx\n jnz .t\n", fm(4, 0x60) + fm(4, 0x80) + fm(2, 0xC0) + fm(4, 0x21), fm(4, 0x60) + fm(4, 0x80), slack=200)
    s.begin("times")
    for us in (1000, 10000, 50000):
        took(s, f"INT 15h AH=86, {us} us", f"mov cx,{us >> 16}\n mov dx,{us & 0xFFFF}\n mov ah,86h\n int 15h", slack=1200)
    took(s, "INT 15h AH=83, 50000 us", "push cs\n pop es\n mov bx,7020h\n mov byte [cs:7020h],0\n xor cx,cx\n mov dx,50000\n mov ax,8300h\n int 15h\n mov ecx,3000000\n.f: call .tick\n test byte [cs:7020h],80h\n jnz .g\n a32 loop .f\n.g:", slack=1200)
    took(s, "BIOS ticks: ten", "push ds\n mov ax,40h\n mov ds,ax\n mov bx,[6Ch]\n.t: call .tick\n mov ax,[6Ch]\n sub ax,bx\n cmp ax,10\n jb .t\n pop ds",
         "push ds\n mov ax,40h\n mov ds,ax\n mov bx,[6Ch]\n.s: cmp bx,[6Ch]\n je .s\n pop ds", slack=500)
    sec = lambda l: f"mov al,0\n out 70h,al\n in al,71h\n mov ah,al\n.{l}: call .tick\n mov al,0\n out 70h,al\n in al,71h\n cmp al,ah\n je .{l}\n"
    took(s, "clock chip: one second", sec("b"), sec("a"))
    sec = lambda l: f"mov ah,2Ch\n int 21h\n mov bh,dh\n.{l}: call .tick\n mov ah,2Ch\n int 21h\n cmp dh,bh\n je .{l}\n"
    took(s, "DOS clock: one second", sec("b"), sec("a"), slack=66000)
    sec = lambda l: f"mov ah,2Ch\n int 21h\n mov bl,dl\n.{l}: call .tick\n mov ah,2Ch\n int 21h\n cmp dl,bl\n je .{l}\n"
    took(s, "DOS clock: its step", sec("b"), sec("a"), slack=1500)
    s.begin("times")
    rtc = lambda a: hook(0x70, "mov al,0Ch\n out 70h,al\n in al,71h", "out 0A0h,al") + f"mov al,0Ah\n out 70h,al\n mov al,{a}\n out 71h,al\n in al,0A1h\n and al,0FEh\n out 0A1h,al\n in al,21h\n and al,0FBh\n out 21h,al\n mov al,0Bh\n out 70h,al\n mov al,42h\n out 71h,al\n mov al,0Ch\n out 70h,al\n in al,71h\n" + WAIT_IRQ.replace(".w", ".v") % (4000000, 1) + "\nmov word [cs:7010h],0"
    off = "mov al,0Bh\n out 70h,al\n mov al,2\n out 71h,al\n mov al,0Ah\n out 70h,al\n mov al,26h\n out 71h,al\n" + unhook(0x70)
    for a, hz, n in ((0x26, 1024, 100), (0x2A, 64, 8), (0x23, 8192, 200)):
        took(s, f"clock chip at {hz} Hz: {n} interrupts", WAIT_IRQ % (4000000, n), rtc(a), off, slack=300)
    s.begin("times")
    t2 = lambda m, n: f"in al,61h\n and al,0FCh\n or al,1\n out 61h,al\n mov al,{0xB0 | m << 1}\n out 43h,al\n mov al,{n & 255}\n out 42h,al\n mov al,{n >> 8}\n out 42h,al\n"
    flip = lambda bit, n, l: f"mov cx,{n}\n.{l}: in al,61h\n test al,{bit}\n jnz .{l}\n.{l}b: in al,61h\n test al,{bit}\n jz .{l}b\n loop .{l}\n"
    took(s, "port 61h: memory refresh, 100 turns", flip(0x10, 100, "b"), flip(0x10, 1, "a"), slack=100)
    took(s, "timer 2 mode 3 at 2000: 20 turns", flip(0x20, 20, "b"), t2(3, 2000) + flip(0x20, 1, "a"), slack=150, clock=NOW0, wrap=0xFFFF)
    took(s, "timer 2 mode 0 at 20000: its end", "mov ecx,400000\n.z: in al,61h\n test al,20h\n jnz .y\n a32 loop .z\n.y:", t2(0, 20000), slack=150, clock=NOW0, wrap=0xFFFF)
    took(s, "timer 2 mode 2: counts in 10 ms", "mov cx,0\n mov dx,10000\n mov ah,86h\n int 15h", t2(2, 0) + "", slack=1200, clock=NOW0, wrap=0xFFFF)
    s.begin("times")
    key = lambda v, l: f"mov al,{v}\n out 60h,al\n mov ecx,300000\n.{l}: call .tick\n in al,64h\n test al,1\n jnz .{l}o\n a32 loop .{l}\n.{l}o:\n"
    quiet = "in al,21h\n mov [cs:7018h],al\n or al,2\n out 21h,al\n times 3 in al,60h\n"
    loud = "in al,60h\n mov cx,2000\n.q: in al,64h\n loop .q\n in al,60h\n mov al,[cs:7018h]\n out 21h,al\n"
    took(s, "keyboard: echo", key(0xEE, "b"), quiet, loud, tol=40, slack=1500)
    took(s, "keyboard: reset, first answer", key(0xFF, "b"), quiet, loud, tol=40, slack=1500)
    took(s, "keyboard: reset, AAh after it", "mov ecx,900000\n.r: call .tick\n in al,64h\n test al,1\n jnz .ro\n a32 loop .r\n.ro:", quiet + key(0xFF, "b") + "in al,60h\n", loud, tol=40, slack=1500)
    took(s, "keyboard: a byte put back", "mov al,0D2h\n out 64h,al\n mov al,1Eh\n out 60h,al\n mov ecx,300000\n.r: call .tick\n in al,64h\n test al,1\n jnz .ro\n a32 loop .r\n.ro:", quiet, loud, tol=40, slack=1500)
    # Timer 0 itself, against timer 2.
    s.begin("times")
    for m, n, k in ((3, 4096, 8), (2, 4096, 8), (3, 1193, 30), (2, 298, 100), (3, 149, 200), (2, 100, 300)):
        took(s, f"timer 0 mode {m} at {n}: {k} interrupts", WAIT_IRQ % (900000, k), t2(2, 0) + hook(8, "nop") + timer0(m, n) + WAIT_IRQ.replace(".w", ".v") % (900000, 1) + "\nmov word [cs:7010h],0",
             unhook(8) + MODE2, clock=NOW2, wrap=0xFFFF, slack=150)
    took(s, "timer 0 mode 0 at 5000: its interrupt", WAIT_IRQ % (900000, 1), t2(2, 0) + hook(8, "nop") + timer0(0, 5000), unhook(8) + MODE2, clock=NOW2, wrap=0xFFFF, slack=150)
    took(s, "timer 0 rewritten while it counts", WAIT_IRQ % (900000, 1), t2(2, 0) + hook(8, "nop") + timer0(2, 20000) + "mov cx,2000\n.k: loop .k\n mov al,34h\n out 43h,al\n mov al,88h\n out 40h,al\n mov al,13h\n out 40h,al\n", unhook(8) + MODE2, clock=NOW2, wrap=0xFFFF, slack=150)
    s.run(timer0(3, 0))


def blaster(s):
    """How long the Sound Blaster plays: its interrupts against timer 2."""
    s.begin("blaster")
    s.run(MODE2 + "nop")
    P = 0x220
    s.fill(0x8000, 0, 0x4000, 0x80)
    def put(seq, l):
        return "".join(f"mov dx,{P + 0xC}\n mov cx,3000\n.{l}{i}: in al,dx\n test al,80h\n loopnz .{l}{i}\n mov al,{v}\n out dx,al\n" for i, v in enumerate(seq))
    reset = lambda l: f"mov dx,{P + 6}\n mov al,1\n out dx,al\n mov cx,200\n.{l}1: in al,dx\n loop .{l}1\n xor al,al\n out dx,al\n mov ecx,60000\n.{l}2: mov dx,{P + 0xE}\n in al,dx\n test al,80h\n jnz .{l}3\n a32 loop .{l}2\n.{l}3: mov dx,{P + 0xA}\n in al,dx\n"
    def dma(n, auto=0, rec=0):
        m = (0x45 if rec else 0x49) | auto << 4
        return (f"mov al,5\n out 0Ah,al\n mov al,{m}\n out 0Bh,al\n xor al,al\n out 0Ch,al\n out 2,al\n out 2,al\n mov al,{n - 1 & 255}\n out 3,al\n mov al,{n - 1 >> 8}\n out 3,al\n mov al,8\n out 83h,al\n mov al,1\n out 0Ah,al\n"
                f"mov al,5\n out 0D4h,al\n mov al,{m}\n out 0D6h,al\n xor al,al\n out 0D8h,al\n out 0C4h,al\n out 0C4h,al\n mov al,{n - 1 & 255}\n out 0C6h,al\n mov al,{n - 1 >> 8}\n out 0C6h,al\n mov al,8\n out 8Bh,al\n mov al,1\n out 0D4h,al\n")
    ack = f"mov dx,{P + 0xE}\n in al,dx\n mov dx,{P + 0xF}\n in al,dx"
    took(s, "reset: until AAh", f"mov dx,{P + 6}\n mov al,1\n out dx,al\n times 10 in al,dx\n xor al,al\n out dx,al\n mov ecx,60000\n.r: mov dx,{P + 0xE}\n in al,dx\n test al,80h\n jnz .q\n a32 loop .r\n.q: mov dx,{P + 0xA}\n in al,dx", tol=50, slack=300)
    took(s, "10h: 200 samples by hand", "mov bx,200\n.n: call .tick\n" + put((0x10, 0x80), "p") + "dec bx\n jnz .n", reset("z") + put((0xD1,), "s"), reset("y"), tol=60, slack=3000)
    for t, n, auto, seq, k in (
            ("14h, 1000 bytes at 11111 Hz", 1000, 0, (0x40, 0xA6, 0x14, 0xE7, 3), 1), ("14h, 2000 bytes at 22222 Hz", 2000, 0, (0x40, 0xD3, 0x14, 0xCF, 7), 1),
            ("14h, 500 bytes at 4000 Hz", 500, 0, (0x40, 0x06, 0x14, 0xF3, 1), 1), ("14h, 10 bytes at 11111 Hz", 10, 0, (0x40, 0xA6, 0x14, 9, 0), 1),
            ("1Ch, four blocks of 500 at 11111 Hz", 1000, 1, (0x40, 0xA6, 0x48, 0xF3, 1, 0x1C), 4), ("91h, 4000 bytes at 43478 Hz", 4000, 0, (0x40, 0xE9, 0x48, 0x9F, 0x0F, 0x91), 1),
            ("90h, three blocks of 1000 at 43478 Hz", 2000, 1, (0x40, 0xE9, 0x48, 0xE7, 3, 0x90), 3),
            ("80h, 1000 of silence at 11111 Hz", 1000, 0, (0x40, 0xA6, 0x80, 0xE7, 3), 1), ("74h, 500 bytes of 4-bit ADPCM at 8000 Hz", 500, 0, (0x40, 0x83, 0x74, 0xF3, 1), 1),
            ("76h, 400 bytes of 2.6-bit ADPCM", 400, 0, (0x40, 0x83, 0x76, 0x8F, 1), 1), ("16h, 300 bytes of 2-bit ADPCM", 300, 0, (0x40, 0x83, 0x16, 0x2B, 1), 1),
            ("C0h, 1000 bytes at 11025 Hz", 1000, 0, (0x41, 0x2B, 0x11, 0xC0, 0, 0xE7, 3), 1), ("C0h stereo, 1000 bytes at 11025 Hz", 1000, 0, (0x41, 0x2B, 0x11, 0xC0, 0x20, 0xE7, 3), 1),
            ("C6h, four blocks of 500 at 22050 Hz", 1000, 1, (0x41, 0x56, 0x22, 0xC6, 0, 0xF3, 1), 4),
            ("B0h, 1000 words at 11025 Hz", 1000, 0, (0x41, 0x2B, 0x11, 0xB0, 0x10, 0xE7, 3), 1), ("B0h stereo, 2000 words at 22050 Hz", 2000, 0, (0x41, 0x56, 0x22, 0xB0, 0x30, 0xCF, 7), 1),
            ("24h, 500 bytes in at 11111 Hz", 500, 0, (0x40, 0xA6, 0x24, 0xF3, 1), 1)):
        s.begin("blaster")
        took(s, t, put(seq, "p") + WAIT_IRQ % (2500000, k), reset("z") + hook(0x0D, ack) + "in al,21h\n and al,0DFh\n out 21h,al\n sti\n" + dma(n, auto, "in at" in t) + put((0xD1,), "s"), reset("y") + unhook(0x0D), slack=250)
    s.begin("blaster")
    count = "out 0Ch,al\n in al,3\n mov bl,al\n in al,3\n mov bh,al\n"
    took(s, "14h: until 500 bytes have gone", put((0x40, 0xA6, 0x14, 0xE7, 3), "p") + "mov ecx,900000\n.g: call .tick\n" + count + "cmp bx,499\n jbe .o\n a32 loop .g\n.o:", reset("z") + dma(1000), reset("y"), slack=900, tol=5)
    took(s, "D0h, 30 ms, D4h: 1000 bytes at 11111 Hz", put((0x40, 0xA6, 0x14, 0xE7, 3), "p") + "xor cx,cx\n mov dx,20000\n mov ah,86h\n int 15h\n call .tick\n" + put((0xD0,), "q") + "xor cx,cx\n mov dx,30000\n mov ah,86h\n int 15h\n call .tick\n" + put((0xD4,), "r") + WAIT_IRQ % (2500000, 1),
         reset("z") + hook(0x0D, ack) + "in al,21h\n and al,0DFh\n out 21h,al\n sti\n" + dma(1000), reset("y") + unhook(0x0D), slack=2500)
    s.run(timer0(3, 0))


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


UMB = """
    jmp near go
cf: setc al
    stosb
    ret
lk: pushf                       ; 5802h after the call before: its CF, then AL
    mov ax,5802h
    int 21h
    popf
    push ax
    call cf
    pop ax
    stosb
    ret
hi: mov ah,48h                  ; allocate BX: CF, then whether it is above A000h
    int 21h
    mov cx,ax
    setc al
    stosb
    cmp cx,0A000h
    setae al
    stosb
    ret
st: mov ax,5801h
    int 21h
    ret
sh: push es                     ; free CX
    mov es,cx
    mov ah,49h
    int 21h
    pop es
    ret
go: mov ax,5803h
    mov bx,1
    int 21h
    call lk
    mov bx,40h
    call st
    mov bx,100h
    call hi
    mov si,cx
    push ds
    mov ds,si
    mov word [0],1234h
    mov word [0FFEh],5678h
    mov ax,[0]
    add ax,[0FFEh]
    pop ds
    stosw
    push es
    mov es,si
    mov bx,180h
    mov ah,4Ah
    int 21h
    mov dx,[es:0FFEh]
    pop es
    call cf
    mov al,dl
    stosb
    mov bx,80h
    call hi
    dec di
    cmp cx,si
    seta al
    stosb
    push es
    mov es,si
    mov bx,0F000h
    mov ah,4Ah
    int 21h
    pop es
    mov dx,ax
    call cf
    mov al,dl
    stosb
    call sh
    call cf
    mov cx,si
    call sh
    call cf
    mov bx,42h
    call st
    mov bx,20h
    call hi
    call sh
    mov bx,40h
    call st
    mov bx,0F000h
    mov ah,48h
    int 21h
    mov dx,ax
    call cf
    mov al,dl
    stosb
    mov ax,5803h
    xor bx,bx
    int 21h
    call lk
    mov bx,10h
    call hi
    call sh
    mov bx,80h
    call st
    mov bx,0F000h
    call hi
    mov ax,5803h
    mov bx,1
    int 21h
    call lk
    mov ax,5803h
    xor bx,bx
    int 21h
    mov ax,5803h
    xor bx,bx
    int 21h
    call lk
    mov ax,5803h
    mov bx,2
    int 21h
    call cf
    mov ax,5800h
    int 21h
    stosw
    xor bx,bx
    call st
"""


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
    # Upper memory linked into DOS's chain (mods/umb.c). Where the blocks are and
    # how many there are differ; what the calls do does not.
    s.begin("umb")
    s.run(UMB, ("link: CF, linked", 2), ("high only: CF, above A000h", 2), ("it keeps what is written", 2),
          ("grown: CF, kept", 2), ("a second one: CF, above the first", 2), ("over the first: CF, error", 2),
          ("freed, freed twice", 2), ("last fit high: CF, above A000h", 2), ("too much, high only: CF, error", 2),
          ("unlink: CF, linked", 2), ("high only, not linked: CF, above A000h", 2),
          ("high then low, not linked: CF, above A000h", 2), ("linked again: CF, linked", 2),
          ("unlinked twice: CF, linked", 2), ("5803h BX=2: CF", 1), ("strategy as left", 2))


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


# The flags each family leaves defined: CF 1, PF 4, AF 10h, ZF 40h, SF 80h, OF 800h.
ALLF, LOGF, MULF, NOF = 0x8D5, 0x8C5, 0x801, 0


def cpu_list():
    """(instructions, flags defined, options): each family in every width, registers and memory."""
    L = []

    def a(t, f=ALLF, o=1):
        if "and " in t[:-1].rpartition("\n")[0]:
            f &= ~0x10                  # AF after a logical instruction is nobody's
        L.append((t, f, o))
    acc = {"byte": "al", "word": "ax", "dword": "eax"}
    rr = {"byte": ("cl", "dh"), "word": ("cx", "di"), "dword": ("ecx", "edi")}
    imm = {"byte": "0x9C", "word": "0x8A5C", "dword": "0x8001F05C"}
    for w in ("byte", "word", "dword"):
        r, q = rr[w]
        for op in ("add", "or", "adc", "sbb", "and", "sub", "xor", "cmp"):
            f = LOGF if op in ("or", "and", "xor") else ALLF
            a(f"{op} {r},{q}", f)
            a(f"{op} {w} [bx+4],{q}", f)
            a(f"{op} {q},{w} [si]", f)
            a(f"{op} {acc[w]},{imm[w]}", f)
            a(f"{op} {w} [di+3],{imm[w]}", f)
            if w != "byte":
                a(f"{op} {r},byte -3", f)
                a(f"{op} {w} [bx],byte 0x7F", f)
        for op in ("inc", "dec", "neg", "not"):
            a(f"{op} {r}")
            a(f"{op} {w} [bx+5]")
        a(f"test {r},{q}", LOGF)
        a(f"test {w} [bx],{q}", LOGF)
        a(f"test {acc[w]},{imm[w]}", LOGF)
        a(f"test {w} [si+1],{imm[w]}", LOGF)
        for op in ("rol", "ror", "rcl", "rcr", "shl", "shr", "sar"):
            rot = op[0] == "r"
            a(f"{op} {r},1", ALLF if rot else LOGF)
            a(f"{op} {w} [bx+2],1", ALLF if rot else LOGF)
            for k in (3, 9, 17, 31):
                a(f"{op} {q},{k}", 0x0D5 if rot else 0x0C5)
            a(f"{op} {q},cl" if q != "dh" else f"{op} ah,cl", 0x0D5 if rot else 0x0C5)
            a(f"{op} {w} [bx+6],cl", 0x0D5 if rot else 0x0C5)
        a(f"mul {q}", MULF)
        a(f"mul {w} [bx]", MULF)
        a(f"imul {q}", MULF)
        a(f"imul {w} [si]", MULF)
        a(f"div {'cl' if w == 'byte' else 'bx' if w == 'word' else 'ebx'}", NOF, 0)
        a(f"div {w} [bx+3]", NOF, 5)
        a(f"idiv {'cl' if w == 'byte' else 'bx' if w == 'word' else 'ebx'}", NOF, 8)
        a(f"idiv {w} [bx+3]", NOF, 9)
        if w != "byte":
            a(f"imul {r},{q}", MULF)
            a(f"imul {r},{w} [bx+1]", MULF)
            a(f"imul {r},{q},byte -7", MULF)
            a(f"imul {q},{w} [bx],{imm[w]}", MULF)
            for op in ("shld", "shrd"):
                for k in (1, 5, 15):
                    a(f"{op} {q},{r},{k}", 0x0C5)
                a(f"{op} {w} [bx+2],{q},7", 0x0C5)
                a(f"{op} {q},{acc[w]},cl", 0x0C5 if w == "dword" else NOF)
                a(f"{op} {w} [bx+2],{acc[w]},cl", 0x0C5 if w == "dword" else NOF)
            for op in ("bt", "bts", "btr", "btc"):
                a(f"{op} {q},{r}", 1)
                a(f"{op} {q},{13 if w == 'word' else 29}", 1)
                a(f"{op} {w} [bx+4],{13 if w == 'word' else 29}", 1)
                a(f"and {r},0x1F\n{op} {w} [bx],{r}", 1)
                a(f"movsx {r},{acc['byte']}\nsar {r},4\n{op} {w} [bx+8],{r}", 1)
            for op in ("bsf", "bsr"):
                a(f"{op} {q},{r}", 0x40)
                a(f"{op} {q},{w} [bx]", 0x40)
            a(f"movzx {r},bl")
            a(f"movsx {r},bl")
            a(f"movzx {r},byte [bx+3]")
            a(f"movsx {r},byte [bx+3]")
            a(f"push {q}\npop {w} [bx+1]")
            a(f"push {w} [bx+2]\npop {r}")
            a(f"push {w} -5")
            a("pusha" if w == "word" else "pushad\nadd esp,16", ALLF, 1)
            a("popa" if w == "word" else "sub esp,16\npopad", ALLF, 1)
            a(f"enter 8,0\nleave" if w == "word" else "o32 enter 8,0\no32 leave", ALLF, 0)
            a(f"enter 4,2" if w == "word" else "o32 enter 4,1", ALLF, 1)
            a(f"les {r},[bx]\nmov ax,es" if w == "word" else "o32 les ecx,[bx]\nmov ax,es")
            a(f"xchg {acc[w]},{q}")
            a(f"bound {r},[bx]" if w == "word" else "bound ecx,[ebx]")
        a(f"xchg {r},{q}")
        a(f"xchg {q},{w} [bx+7]")
        a(f"mov {w} [bx+3],{imm[w]}")
        z = {"byte": "b", "word": "w", "dword": "d"}[w]
        for d in ("cld", "std"):
            for op in ("movs", "stos", "lods", "scas", "cmps"):
                a(f"{d}\nadd si,8\nadd di,8\n{op}{z}")
                rep = ("repe", "repne") if op in ("scas", "cmps") else ("rep",)
                for x in rep:
                    a(f"{d}\nadd si,8\nadd di,8\nand cx,3\n{x} {op}{z}", ALLF, 0x21)
        a(f"{'lodsb' if w == 'byte' else 'lodsw' if w == 'word' else 'lodsd'}")
        a(f"and ecx,3\na32 rep movs{z}", ALLF, 0x21)
    for op, f in (("daa", 0x0D5), ("das", 0x0D5), ("aaa", 0x011), ("aas", 0x011), ("aam", 0x0C4), ("aad", 0x0C4), ("aam 16", 0x0C4),
                  ("aad 16", 0x0C4), ("aam 0", NOF), ("cbw", ALLF), ("cwd", ALLF), ("cwde", ALLF), ("cdq", ALLF), ("cmc", ALLF),
                  ("clc", ALLF), ("stc", ALLF), ("lahf", ALLF), ("sahf", ALLF), ("salc", ALLF), ("and al,15\nxlatb", LOGF), ("into", ALLF),
                  ("int3", ALLF), ("db 0xF1", ALLF), ("pushf\npop ax\nand ax,0x0ED7", LOGF), ("pushfd\npop eax\nand eax,0x30ED7", LOGF),
                  ("push ax\nand word [esp],0x8D5\npopf", ALLF), ("nop", ALLF)):
        a(op, f)
    for i, cc in enumerate("o no c nc z nz na a s ns pe po l nl ng g".split()):
        a(f"set{cc} dl\nset{cc} byte [bx+{i & 7}]")
        a(f"j{cc} $+3\ninc ax")
        a(f"j{cc} strict near $+5\ninc cx")
    for x in ("loop", "loope", "loopne", "jcxz", "jecxz"):
        a(f"and ecx,3\n{x} $+3\ninc ax")
    a("and cx,7\n.l: inc ax\nloop .l")
    for t in ("[bx+si]", "[bx+di-5]", "[bp+si+0x1234]", "[bp+di]", "[si-1]", "[di+0x8000]", "[bp-7]", "[bx+0x7F]", "[0x1234]"):
        a(f"lea ax,{t}\nlea edx,{t}", ALLF, 0)
    for t in ("[eax]", "[ecx+edx]", "[ebp+0]", "[ebp+eax*2-9]", "[esp+4]", "[edi*8+0x12345678]", "[esi+ebx*4+0x7F]", "[edx*2+ebp+0x80000001]"):
        a(f"lea cx,{t}\nlea edx,{t}", ALLF, 0)
    a("mov eax,[ebx+ecx*2]\nmov [ebx+ecx],dl", ALLF, 0x21)
    a("mov ax,[esp+2]\nmov [esp+4],ecx")
    a("push esp\npop eax\npush sp\npop cx")
    a("pop word [esp]")
    a("pop dword [esp+4]")
    a("call $+4\nnop\npop ax")
    a("push es\npush ds\npop es\npop ds\nmov ax,ds\nmov cx,es\nsub ax,cx\nmov cx,0\npush cx\npush cx\npop cx\npop cx")
    a("mov ax,cs\nmov fs,ax\nmov gs,ax\nmov al,[fs:bx]\nadd [gs:bx+1],al\nmov ah,0")
    a("es mov al,[bx]\nss mov ah,[bx+1]\ncs mov cl,[bx+2]")
    # What the assembler does not write: aliases, prefixes piled up, opcodes no 386 has.
    for t, f in (("db 0x82,0xC1,0x9C", ALLF), ("db 0xD0,0xF1", LOGF), ("db 0xD3,0xF7", 0x0C5), ("db 0xF6,0xC9,0x55", LOGF), ("db 0xF7,0xCF,0x55,0x81", LOGF),
                 ("db 0x66,0x66,0x03,0xC1", ALLF), ("db 0xF3,0x03,0xC1", ALLF), ("and cx,3\ndb 0xF2,0xA4", ALLF), ("db 0x66,0x98", ALLF), ("db 0x67,0x8D,0x04,0x20", ALLF),
                 ("db 0x67,0x66,0x8D,0x44,0x8B,0x10", ALLF), ("db 0xC0,0xF0,0x03", 0x0C5), ("db 0x8D,0xC0", ALLF), ("db 0xFE,0xF8", ALLF), ("db 0xFF,0xFF", ALLF),
                 ("db 0x0F,0x0B", ALLF), ("db 0x0F,0xFF", ALLF), ("db 0x0F,0x04", ALLF), ("db 0x0F,0xB9,0xC0", ALLF),
                 ("db 0xF0,0x03,0xC1", ALLF), ("db 0xF0,0x01,0x07", ALLF), ("db 0xF0,0x90", ALLF), ("db 0x63,0xC1", ALLF), ("db 0x0F,0x00,0xC0", ALLF),
                 ("db 0x0F,0x02,0xC1", ALLF), ("db 0xC4,0xC1", ALLF), ("db 0x8C,0xF0", ALLF), ("db 0x8E,0xC8", ALLF), ("db 0xC6,0xC8,0x11", ALLF), ("db 0x8F,0xC8", ALLF)):
        a(t, f)
    a("smsw ax\nand ax,0xF", LOGF)
    a("mov eax,cr0\nand eax,0xF", LOGF)
    a("mov eax,dr7", ALLF)
    return L


def fpu_list():
    """The x87, from integers and small fractions: what is exact in a double, or stored as a single."""
    L = []
    SW = "\nfnstsw ax\nand ax,0x7D00"            # C0 C2 C3 and the top of the stack; C1 is the rounding's

    def a(t, sw=SW, o=1):
        if sw == SW and not re.search("com|tst|xam|prem|db 0x", t):
            sw = SW.replace("0x7D00", "0x3800")     # C0, C2 and C3 are left undefined by the rest
        L.append(("fninit\n" + t + sw, LOGF, o))
    two = "fild dword [bx]\nfild word [bx+4]\n"
    frac = "fild word [bx+2]\nfild word [bx+4]\nmov word [bx+6],256\nfidiv word [bx+6]\n"
    out, outs = "\nfstp qword [bx+8]", "\nfstp dword [bx+8]"
    for op in ("fadd", "fsub", "fsubr", "fmul", "fdiv", "fdivr"):
        o = outs if "div" in op else out
        a(f"{two}{op}p st1{o}")
        a(f"{two}{op} st0,st1{o}{o}")
        a(f"{two}{op} st1,st0{o}{o}")
        a(f"{two}fstp dword [bx+12]\n{op} dword [bx+12]{o}")
        a(f"{two}fstp qword [bx+8]\n{op} qword [bx+8]{o}")
        a(f"fild word [bx]\nfi{op[1:]} word [bx+4]{o}")
        a(f"fild word [bx]\nfi{op[1:]} dword [bx+4]{o}")
    for t in ("fcom st1", "fcomp st1", "fcompp", "fucom st1", "fucomp st1", "fucompp", "ftst", "fxam", "fchs", "fabs", "fxch st1", "fnop",
              "ficom word [bx+6]", "ficomp dword [bx+6]", "fld st0", "fld st1", "fst st1", "fstp st1", "ffree st1", "fdecstp", "fincstp"):
        a(two + t)
        if t[:5] in ("fchs", "fabs", "fxch ", "fld s", "fst s", "fstp "):
            a(two + t + out)
    for v in ("fldz", "fld1", "fldpi", "fldl2e", "fldl2t", "fldlg2", "fldln2"):
        a(v + out)
        a(f"{v}\nfchs\nfxam\nfst qword [bx+8]")
    a("fldz\nfldz\nfdivp st1\nfxam")
    a("fld1\nfldz\nfdivp st1\nfxam" + out)
    a("fld1\nfchs\nfsqrt\nfxam")
    a("fxam")
    a("fldz\nfldz\nfdivp st1\nfld1\nfucompp")
    for rc in range(4):
        for t in ("fistp word [bx+8]", "fistp dword [bx+8]", "fistp qword [bx+8]", "frndint" + out, "fstp dword [bx+8]"):
            a(f"{frac}mov word [bp+20],0x37F|{rc << 10}\nfldcw [bp+20]\n{t}")
    a("fild dword [bx]\nfimul dword [bx+4]\nfist word [bx+8]\nfistp dword [bx+12]")
    a("fild qword [bx]\nfistp qword [bx+8]")
    a("fild qword [bx]\nfrndint\nfabs" + outs)
    a("fild dword [bx]\nfbstp [bx+8]")
    a("fild dword [bx]\nfbstp [bx+8]\nfbld [bx+8]" + out)
    a("fild dword [bx]\nfstp tword [bx+8]\nfld tword [bx+8]\nfchs" + out)
    a("fild dword [bx]\nfstp tword [bx+8]")
    for t in ("fsqrt", "fsin", "fcos", "fptan\nfstp st0", "fsincos\nfstp st0", "fsincos\nfxch\nfstp st0"):
        a(f"{frac}fabs\n{t}{outs}")
    a(f"{frac}fpatan{outs}")
    a(f"{frac}fabs\nfild word [bx]\nfxch\nfyl2x{outs}")
    a(f"fild word [bx]\nfild word [bx+4]\nmov dword [bx+6],0x40000\nfidiv dword [bx+6]\nfyl2xp1{outs}")
    a(f"fild word [bx]\nmov dword [bx+6],0x8000\nfidiv dword [bx+6]\nf2xm1{outs}")
    a("and word [bx+4],0x8007\nfild word [bx+4]\nfild word [bx]\nfscale" + out)
    a("fild dword [bx]\nfxtract" + out + "\nfistp word [bx+4]")
    a("fild word [bx]\nfild dword [bx+4]\nfprem" + out)
    a("fild word [bx]\nfild dword [bx+4]\nfprem1" + out)
    a("fild word [bx]\nfild dword [bx+4]\nfprem\nfnstsw ax\nand ax,0x4700", "")
    a("fnstcw [bx]\nfnstsw [bx+2]")
    a("fldz\nfld1\nfld1\nfnstenv [bx+4]\nand dword [bx+4],0xFFFF\nmov ax,[bx+8]\nmov dword [bx+8],0\nmov dword [bx+12],0\nmov dword [bx+16],0")
    a("fld1\nfldpi\nsub sp,12\nfnstenv [bx+4]\nfninit\nfldenv [bx+4]\nmov dword [bx+4],0\nmov dword [bx+8],0\nmov dword [bx+12],0\nmov dword [bx+16],0")
    a("fldz\nfstp qword [bx]\nfnclex\nfstp st0", "\nfnstsw ax\nand ax,0x3841")
    a("fldz\nfstp st0\nfld st3\nfxam")
    a("fld1\nfld1\nfld1\nfld1\nfld1\nfld1\nfld1\nfld1\nfldz\nfxam", "\nfnstsw ax\nand ax,0x3841")
    a("fldz\nfld1\nfdivrp st1\nfnstsw ax\nand ax,0x383F\nmov cx,ax", "")
    a("fldz\nfldz\nfdivrp st1\nfnstsw ax\nand ax,0x383F\nmov cx,ax", "")
    a("fild dword [bx]\nfistp word [bx+8]\nfnstsw ax\nand ax,0x3801\nmov cx,ax", "")
    for t in ("db 0xDC,0xD1", "db 0xDC,0xD9", "db 0xDE,0xD1", "db 0xDD,0xC9", "db 0xDF,0xC1", "db 0xDF,0xD1", "db 0xD9,0xD9", "fdisi", "feni", "db 0xDB,0xE4",
              "fwait", "fnstsw [bx+8]"):
        a(two + t)
    return L


def fpu(s):
    """The coprocessor."""
    for i, (t, f, o) in enumerate(CPU_PART or fpu_list()):
        if i % 20 == 0:
            s.code.append(10)
        s.fuzz(t, f, CPU_N, o | CPU_WHOLE, CPU_SEED)


def cpu(s):
    """The integer instructions; `cpu` stops at 586 only so that the assembler takes everything."""
    for i, (t, f, o) in enumerate(CPU_PART or cpu_list()):
        if i % 20 == 0:
            s.code.append(10)               # what is done, on disk: a hang is then easy to place
        s.fuzz(t, f, CPU_N, o | CPU_WHOLE, CPU_SEED)


def cpu32_list():
    """cpu_list() for a 32-bit segment: the counts and the jumps that were written for 16 bits, and without
    the bytes given by hand whose length is another there."""
    L = []
    for t, f, o in cpu_list():
        if any(x in t for x in ("0xF7,0xCF", "0x67,", "call $+4", "mov ax,cs", "push ss")):
            continue
        t = re.sub(r"and cx,(?=\d)", "and ecx,", t).replace("ecx,7\n.l:", "ecx,7\ninc ecx\n.l:").replace("strict near $+5", "strict near $+7")
        L.append((f"bits 32\n{t}\nbits 16", f, o | 0x100))
    return L


def seg_list(bits):
    """Descriptors: loaded, asked about, their limits and rights, gates, and what is refused.
    The selectors are compare.asm's pdef."""
    L = []

    def a(t, f=ALLF, o=1):
        L.append((f"bits {bits}\n{t}\nbits 16", f, o | (0x100 if bits == 32 else 0x200)))
    sels = [*range(0, 0xA9, 8), 0x04, 0x0C, 0x14, 0x33, 0x83, 0x8B, 0x3, 0xFFF8]
    for x in sels:
        a(f"mov ax,{x}\nmov es,ax")
        a(f"mov ax,{x}\nlar ecx,eax\nlar dx,ax")
        a(f"mov ax,{x}\nlsl ecx,eax\nlsl dx,ax")
        a(f"mov ax,{x}\nverr ax")
        a(f"mov ax,{x}\nverw ax")
        if x in (0x30, 0x38, 0x40, 0xA0):       # the 32 bytes; the rest start with this program
            a(f"mov ax,{x}\nmov es,ax\nmov ecx,[es:4]\nmov edx,[es:9]")
        elif x not in (0, 3, 0x28, 0x04):       # through a null one DOSBox-X reads, and so do we
            a(f"mov ax,{x}\nmov es,ax\nmov ecx,[es:ebx]\nmov edx,[es:ebx+4]")
        if x not in (0x28, 0x04):
            a(f"mov ax,{x}\nmov es,ax\nmov [es:4],dl" if x in (0, 0x30, 0x38, 0x40, 0x48, 0xA0) else "nop")
        if x not in (0x10, 0x18, 0x28, 0x30, 0x04, 0x80, 0x83, 0x58, 0xA0, 0x90):
            a(f"mov ax,{x}\nmov ss,ax\nnop")
        if x in (0, 3, 0x14, 0x98, 0xFFF8):   # DOSBox-X stops itself at a jump to data
            a(f"jmp {x}:0")
            a(f"call {x}:0")
            a(f"push dword {x}\npush dword 0\no32 retf")
            a(f"pushfd\npush dword {x}\npush dword 0\niretd")
        a(f"mov ax,{x}\nlldt ax\nsldt cx")
        a(f"mov ax,{x}\nltr ax\nstr cx\nlar edx,ecx")
        a(f"push word {x}\npop fs" if bits == 16 else f"push dword {x}\npop fs")
        a(f"mov dword [bx],0x12345678\nmov word [bx+4],{x}\nlgs ecx,[bx]")
    # Limits: the last byte that fits and the first that does not, in each width and way.
    for w, r in (("byte", "al"), ("word", "ax"), ("dword", "eax")):
        for off in (0, 0x1C, 0x1D, 0x1E, 0x1F, 0x20, 0xFFFF):
            a(f"mov dx,0x30\nmov es,dx\nmov {r},[es:{off}]", ALLF)
            a(f"mov dx,0x30\nmov es,dx\nmov [es:{off}],{r}", ALLF)
        for off in ("ebx-8", "ebx+7", "ebx+8", "0xFFFC", "0xFFFD", "0xFFFF"):       # ebx = fbuf + 8, the limit fbuf + 15
            a(f"mov dx,0x58\nmov es,dx\nmov {r},[es:{off}]")
        a(f"mov {r},[0x10000]" if bits == 32 else f"mov {r},[dword 0x10000]")
        a(f"mov {r},[ss:dword 0x10000]")
        a(f"mov [cs:ebx],{r}")
        a(f"mov {r},[cs:ebx]")
        a(f"mov dx,0xA0\nmov es,dx\nmov {r},[es:0x10]\nmov {r},[es:0xFFF]")
    a("mov dx,0x30\nmov es,dx\nmov edi,0x1E\nmov ecx,3\ncld\na32 rep stosb")
    a("mov dx,0x30\nmov es,dx\nmov edi,0x1A\nmov ecx,4\ncld\na32 rep movsw")
    a("mov dx,0x30\nmov ds,dx\nmov esi,0x1D\ncld\na32 lodsd")
    a("mov dx,0x30\nmov es,dx\nmov ecx,0x21\nxor edi,edi\ncld\nmov al,0\na32 repne scasb", ALLF)
    # Gates, far transfers that work, and the software interrupts.
    here = "call $+5\npop ecx\n" if bits == 32 else "call $+3\npop cx\nmovzx ecx,cx\n"
    n = 5 if bits == 32 else 3
    a("call 0x70:0\nmov dword [esp-4],0\nmov dword [esp-8],0")
    a("call 0x78:0")
    a("call 0x70:0x1234\nmov dword [esp-4],0\nmov dword [esp-8],0")
    for k in (0, 1, 3, 4, 5, 31, 32, 0x40, 0xFF):
        a(f"int {k}" if k != 3 else "db 0xCD,3")
    own = 0x20 if bits == 32 else 0x08
    z = "dword" if bits == 32 else "word"
    r = "ecx" if bits == 32 else "cx"
    a(f"{here}add ecx,.x-.b+{n - n}\n.b: push {z} {own}\npush {r}\nretf\nmov ax,1\n.x: inc edx".replace(f"+{n - n}", "+.b-.a").replace(here, here.replace("pop", ".a: pop", 1)))
    a(f"{here}add ecx,.x-.a\n{'pushfd' if bits == 32 else 'pushf'}\npush {z} {own}\npush {r}\n{'iretd' if bits == 32 else 'iretw'}\nmov ax,1\n.x: inc edx".replace(here, here.replace("pop", ".a: pop", 1)))
    if bits == 32:                  # 50 is a 32-bit one
        a(f"{here}add ecx,.x-.a\npush {z} 0x50\npush {r}\nretf\nmov ax,1\n.x: mov ax,cs".replace(here, here.replace("pop", ".a: pop", 1)))
    # The registers of the system.
    a("sldt ax\nsldt [bx]\nstr cx\nstr [bx+2]")
    a("sgdt [bx]\nmov dword [bx+2],0")
    a("sidt [bx]\nmov dword [bx+2],0")
    a("smsw ax\nand ax,0xF", LOGF)
    a("mov eax,cr0\nand eax,0xF", LOGF)
    a("mov ax,8\nlmsw ax\nmov eax,cr0\nand eax,0xF\nclts\nmov ecx,cr0\nand ecx,0xF", LOGF)
    a("mov eax,cr0\nor al,8\nmov cr0,eax\nfnop\nclts", LOGF)
    a("mov eax,cr0\nor al,4\nmov cr0,eax\nfnop", LOGF)
    a("mov eax,cr3\nand eax,0", LOGF)
    a("mov eax,0x12345000\nmov cr2,eax\nmov ecx,cr2")
    for t in ("ax,cx", "[bx],cx", "cx,dx"):
        a(f"arpl {t}")
    a("and ax,3\nor ax,0x30\nand cx,3\narpl ax,cx", LOGF)
    a("pushfd\nor word [esp],0x3000\npopfd\npushfd\npop eax\nand eax,0x30ED7", LOGF)
    a("pushfd\nor word [esp],0x4000\npopfd\npushfd\npop eax\nand eax,0x34ED7\ncmp al,al\npushfd\nand word [esp],0xBFFF\npopfd", LOGF)
    a("push es\npush fs\npop es\npop fs")
    a("mov ax,0x60\nlldt ax\nmov cx,4\nmov es,cx\nlar edx,ecx")
    a("mov ax,0x60\nlldt ax\nmov cx,0xC\nmov es,cx")
    a("mov ax,0x60\nlldt ax\nmov cx,0x14\nmov es,cx")
    a("mov ax,0x30\nmov es,ax\nmov es,[bx+100]")
    a("enter 8,1\nleave" if bits == 16 else "enter 8,1\nleave", ALLF)
    a("bound ecx,[ebx]")
    a("xor ecx,ecx\ndiv ecx", LOGF)
    a("db 0x0F,0xFF")
    a("db 0x0F,0x0B")
    return L


def fuzz_group(make):
    def run(s):
        for i, (t, f, o) in enumerate(CPU_PART or make()):
            if i % FLUSH == 0:
                s.code.append(10)
            s.fuzz(t, f, CPU_N, o | CPU_WHOLE, CPU_SEED)
    return run


CPU_PART, CPU_N, CPU_WHOLE, CPU_SEED = None, 24, 0, 1
FLUSH = int(os.environ.get("FLUSH", "20"))     # 1: a machine that stops says exactly where
DOSBOX_SECS = int(os.environ.get("DOSBOX_SECS", "80"))
FUZZ = {"cpu": cpu_list, "fpu": fpu_list, "cpu32": cpu32_list, "seg16": lambda: seg_list(16), "seg32": lambda: seg_list(32)}

GROUPS = {"cpu": cpu, "fpu": fpu, "cpu32": fuzz_group(cpu32_list), "seg16": fuzz_group(FUZZ["seg16"]), "seg32": fuzz_group(FUZZ["seg32"]),
          "video": video, "planar": planar, "modex": modex, "leave12": leave12, "text": text, "pixels": pixels, "palette": palette,
          "keyboard": keyboard, "mouse": mouse, "chips": chips, "hard": hard, "sound": sound, "dos": dos, "memory": memory, "program": program, "console": console,
          "trace": trace, "times": times, "blaster": blaster}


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
                "[cpu]\ncputype=386\ncore=normal\ncycles=fixed " + ("300000" if name in FUZZ else "20000") + "\n[sblaster]\nsbtype=sb16\nirq=5\n"
                "[dos]\nver=5.0\n[log]\nlogfile=/dev/null\n"
                f"[autoexec]\nmount c {d}/c\nc:\nCOMPARE.COM\nexit\n")
    env = dict(os.environ, SDL_VIDEODRIVER="dummy", SDL_AUDIODRIVER="dummy")
    top = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(exe))))
    for r, _, _ in os.walk(top):                # an unpacked package brings its libraries
        if r.endswith("x86_64-linux-gnu"):
            env["LD_LIBRARY_PATH"] = r
            break
    try:
        subprocess.run([exe, "-conf", "c.conf", "-nogui", "-nomenu", "-time-limit", str(DOSBOX_SECS)], cwd=d, env=env,
                       stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=DOSBOX_SECS + 20, check=False)
    except subprocess.TimeoutExpired:
        pass                                    # it hangs: what it had answered is on disk
    with open(os.path.join(d, "c", "OUT.BIN"), "rb") as f:
        return f.read()


START = "timelines/start-preselected-game.tl"


def in_dosat(args, tmp, name, steps, log=()):
    from scripts.common import tier2_media
    from scripts.common.elf import get_symbols
    from scripts.common.probe import guest_read
    from scripts.common.target import Image, open_target
    fw = tier2_media.firmware_dir(args.firmware_dir)
    work = os.path.join(tmp, "at-" + name)
    content = os.path.join(work, "content")
    shutil.copytree(os.path.join(os.path.dirname(os.path.abspath(fw)), "sd_content"), content)
    lay(os.path.join(content, "dos", "COMPARE"), steps)
    rom = os.path.join(work, "COMPARE.dos")
    with open(rom, "w") as f:
        # A opens the program and may still be down when it starts: not a mouse button here.
        f.write("[gamepad]\nmouse = on\n" + ("a = none\n" if name == "mouse" else "") + CFG.get(name, "") + "[autoexec]\nCOMPARE.COM P\n")
    sd = os.path.join(work, "sd.img")
    subprocess.run([sys.executable, "scripts/sdcard.py", "--image", sd, "--core", args.core, "--rom", rom,
                    "--content", content], check=True, stdout=subprocess.DEVNULL, cwd=ROOT)
    syms = get_symbols(args.elf)
    if name in SLOW and args.timeline == START:         # its `quit` stops the emulator at 35 s
        args = argparse.Namespace(**vars(args))
        args.timeline = os.path.join(work, "start.tl")
        with open(os.path.join(ROOT, START)) as f, open(args.timeline, "w") as g:
            g.writelines(x for x in f if "quit" not in x)
    runner = open_target(args, Image(bank1=os.path.join(fw, "qemu_bank1.bin"), bank2=os.path.join(fw, "qemu_bank2.bin"),
                                     extflash=os.path.join(fw, "extflash.bin"), sdcard=sd, elf=args.elf, intflash_bank=1))
    try:
        runner.start()
        why = []
        b, ax, end, lent = runner.backend, 0, time.time() + SLOW.get(name, 25 if CPU_PART else 55), []
        while time.time() < end and ax != 0xC0DE:
            time.sleep(0.5)
            try:
                if b.read_uint32(syms["core_magic"]) == 0x54494E59 and b.read_uint32(syms["core_ready"]):
                    st = b.read_uint32(syms["cpu_state_ptr"])
                    ax = b.read_uint32(st) & 0xFFFF if st else 0
                    if st:
                        why = [b.read_uint32(syms[n]) for n in ("guest_halted", "guest_exit_reason")]
                        why += [b.read_uint32(st + EXIT_INFO), b.read_uint32(st + 32)]
                        if why[0]:
                            at = why[3] + b.read_uint32(st + 64) + b.read_uint32(st + CODE_K) & 0xFFFFFFFF
                            done = guest_read(b, syms, 0x4F0, 2)
                            done = int.from_bytes(done, "little") - STEPS
                            print("  stopped at:", next((x[1] for x, e in log if e > done), "?"))
                            print("  stopped, 4 bytes before EIP and 20 after:", b.read_memory(at - 4, 24).hex())
                            break
                    if name == "leave12" and b.read_memory(syms["x86_video_mode_byte"], 1)[0] == 0x13:
                        lent.append(b.read_uint32(syms["x86_pg_donated"]))
            except Exception:           # the timeline's end stops the emulator
                break
        if ax != 0xC0DE:
            print(f"  {name}: DosAT did not reach the end (AX {ax:04X}); halted, reason, opcode, EIP: "
                  + " ".join(f"{x:X}" for x in why))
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
    if kind == "case":
        w = struct.unpack("<HHI8I", raw[:40])
        o = [] if w[0] == 0xFFFF else [f"EXC({w[0]:X})@{w[1]:X}"]
        o += [f"{n}={v:08X}" for n, v in zip(("eax", "ecx", "edx", "ebx", "esp", "ebp", "esi", "edi"), w[3:])]
        o.append("fl=" + "".join(c if w[2] & b else "." for c, b in zip("CPAZSO", (1, 4, 16, 64, 128, 2048)) if detail & b))
        return " ".join(o) + " " + raw[40:].hex()
    if kind == "time":
        return str(sorted(struct.unpack("<3I", raw))[1])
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
        if t.endswith("(all flags)") and not everything:
            at_["steps"] -= 1               # what the processor leaves undefined: --all shows it
            continue
        if kind == "time":
            near = abs(int(x) - int(y)) <= max(detail[1], int(x) * detail[0] / 100)
            TABLE.append((group, t, int(x), int(y), near))
            y = x if near else y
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
    p.add_argument("--all", action="store_true", help="print the answers that agree too, and the flags the processor leaves undefined")
    p.add_argument("--dosbox-only", action="store_true", help="run DOSBox-X alone (to look at its answers)")
    p.add_argument("--firmware-dir", default="references/game-and-watch-retro-go-sd/build")
    p.add_argument("--one", help="cpu, fpu: only the lines with this text, every case whole (needs --dosbox)")
    p.add_argument("--cases", type=int, default=24, help="cpu, fpu: how many states for each line")
    p.add_argument("--seed", type=int, default=1, help="cpu, fpu: which states")
    args = p.parse_args()
    global CPU_PART, CPU_N, CPU_WHOLE, CPU_SEED
    CPU_N, CPU_SEED = args.cases, args.seed
    if args.one:
        CPU_PART = [x for x in FUZZ[args.only]() if args.one.replace(";", "\n") in x[0]]
        CPU_WHOLE = 0x80
        if len(CPU_PART) * CPU_N * 104 > 0x6000:
            CPU_PART = CPU_PART[:max(1, 0x6000 // (CPU_N * 104))]
    if not args.dosbox and not args.ref:
        p.error("--dosbox PROGRAM or --ref FOLDER")
    if args.timeline is None:
        args.timeline = START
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
        if len(s.code) > BUF - STEPS:
            sys.exit(f"{name}: {len(s.code)} bytes of steps, {BUF - STEPS} fit")
        keep = os.path.join(args.ref or args.save or tmp, name + ".bin")
        if args.ref:
            dbx = open(keep, "rb").read()
        else:
            dbx = in_dosbox(args.dosbox, tmp, name, s.code)
            if args.save:
                os.makedirs(args.save, exist_ok=True)
                open(keep, "wb").write(dbx)
        at = dbx if args.dosbox_only else in_dosat(args, tmp, name, s.code, list(zip(s.log, s.ends)))
        n, diffs = compare(s, dbx, at, args.all)
        total += len(diffs)
        found += [(g, t, y) for g, t, x, y in diffs]
        print(f"== {name}: {n['steps']} answers, {n['same']} the same, {n['known']} known, {len(diffs)} different", flush=True)
        for g, t, x, y in diffs:
            if any(g == r[0] and t == r[1] for r in TABLE):
                continue                        # in the table of times, at the end
            print(f"   {t}\n      DOSBox-X {x}\n      DosAT    {y}")
    if TABLE:
        print(f"== times, in counts of the timer: {len(TABLE)}, {sum(not r[4] for r in TABLE)} apart\n   {'DOSBox-X':>9} {'DosAT':>9}   DosAT/DOSBox-X")
        for g, t, x, y, near in TABLE:
            if not near or args.all:
                print(f"   {x:9} {y:9}   {y / x if x else 0:6.3f} {' ' if near else '*'} {g}: {t}")
    if args.write_known:
        with open(args.write_known, "w", encoding="utf-8") as f:
            f.write("# dosbox_compare.py: group, step, DosAT's answer where it is not DOSBox-X's\n")
            f.writelines("\t".join(x) + "\n" for x in found)
    return total


if __name__ == "__main__":
    sys.exit(1 if main() else 0)
