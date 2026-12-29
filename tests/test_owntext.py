#!/usr/bin/env python3
"""
Tier-1 check of a text screen in the program's own characters (INT 10h AH=11h).

The case is the screen a crack put in front of Prehistorik 2 (owner's photo,
2026-12-17): a logo cut into 240 characters of a second set, sliding text, a
split, colours of its own. The renderer drew the code page in rows.

The guest here does what that one does: mode 3; AX=1100h for set 0 (144
characters from 20h) and for set 1 (240 from 0); the identity attribute palette
and Mode Control 24h; CRTC Offset 29h (82 cells a row), a split at scan line 81h,
a display start, a preset row scan; Sequencer 3 = 04h, which makes attribute
bit 3 pick set 1; sixteen DAC colours. The expected picture is made here, from
the registers and nothing else: 640x400 as a VGA shows it, then halved, a pixel
lit when two of its four are. The characters are random bits, so a row, a set or
a line taken from the wrong place cannot pass.

Then, without the guest: a pel pan (it must stop at the split, attribute 10h bit
5), bit 5 off, blinking on (bit 7 leaves the background), the sets swapped. And
last what must NOT change. Characters nobody loaded are drawn as in any text
screen. An alphabet (Frotz loads one) is drawn with our letters, which are made
for half the size, also when the same set carries a drawing above it. AX=1104h
brings our letters back, a mode set the sixteen colours too; the BIOS's table
loaded by hand is ours; and 40 columns take no set.
"""
import argparse
import random
import struct
import sys
import time

sys.path.insert(0, ".")
from scripts.common import textmode
from scripts.common.elf import get_symbols
from scripts.common.runner import add_runner_args, build_and_create_runner

CODE, F0, F1, CELLS = 0x3000, 0x4000, 0x5000, 0x7000     # in guest RAM
SEG = 0x0310                            # ES of the characters: not 0, not CS
N0, N1 = 144, 240
PITCH, START = 82, 0x07B0
rnd = random.Random(1217)


def blob():
    return (bytes(rnd.getrandbits(8) for _ in range(N0 * 16)),
            bytes(rnd.getrandbits(8) for _ in range(N1 * 16)),
            [tuple(rnd.randrange(64) for _ in range(3)) for _ in range(16)])


def out(port, *vals):
    """mov dx,port, then mov al,v / out dx,al for each."""
    b = bytes([0xBA, port & 0xFF, port >> 8])
    for v in vals:
        b += bytes([0xB0, v, 0xEE])
    return b


def crtc(idx, v):
    return out(0x3D4, idx) + out(0x3D5, v)


def load(ax, bx, cx, dx, at):
    bp = at - SEG * 16
    b = b"".join(bytes([op, v & 0xFF, v >> 8])
                 for op, v in ((0xB8, ax), (0xBB, bx), (0xB9, cx), (0xBA, dx),
                               (0xBD, bp)))
    return b + bytes([0x68, SEG & 0xFF, SEG >> 8, 0x07, 0xCD, 0x10])   # ES, int 10h


TWO = load(0x1100, 0x1000, N0, 0x20, F0) + load(0x1100, 0x1001, N1, 0, F1)
ALL = load(0x1110, 0x1000, 256, 0, F0)  # one set of 256; the rows follow it


def guest(dac, extra=b"", mode=3, card=True, loads=TWO):
    c = bytes([0x31, 0xC0, 0x8E, 0xD8, 0xB8, mode, 0x00, 0xCD, 0x10]) + loads
    if card:
        c += bytes([0xBA, 0xDA, 0x03, 0xEC])        # the index flip-flop
        c += out(0x3C0, *(v for i in range(16) for v in (i, i)))
        c += out(0x3C0, 0x30, 0x24, 0x33, 0x00)
        c += crtc(0x13, PITCH // 2) + crtc(0x18, 0x81) + crtc(0x07, 0x0F)
        c += crtc(0x09, 0x0F) + crtc(0x08, 4)
        c += crtc(0x0C, START >> 8) + crtc(0x0D, START & 0xFF)
        c += out(0x3C4, 3) + out(0x3C5, 0x04)
        c += out(0x3C8, 0) + out(0x3C9, *(v for e in dac for v in e))
    # The cells, from 0:CELLS to B800:0 -- 4,096 bytes at 0, and at START when
    # the screen starts there (it overlaps the end of the first page).
    for di, si in ((0, CELLS), (2 * START, CELLS + 0x1000))[:2 if card else 1]:
        c += bytes([0xB8, 0x00, 0xB8, 0x8E, 0xC0, 0xBE, si & 0xFF, si >> 8,
                    0xBF, di & 0xFF, di >> 8, 0xB9, 0x00, 0x08, 0xFC, 0xF3, 0xA5])
    return c + extra + b"\xF4"


def picture(vram, sets, *, start, pitch, pre, split, pan, stop, blink, s3):
    """(panel indices) of the 640x400 picture, halved."""
    a_set = (s3 >> 2 & 3) | (s3 >> 3 & 4)
    b_set = (s3 & 3) | (s3 >> 2 & 4)
    full = []
    for y in range(400):
        if y <= split:
            yy, base, p = y + pre, start, pan
        else:
            yy, base, p = y - split - 1, 0, 0 if stop else pan
        a, g = base + yy // 16 * pitch, yy % 16
        row = []
        for x in range(81):
            o = 2 * (a + x) & 0x7FFF
            ch, at = vram[o], vram[o + 1]
            bits = sets[a_set if at & 8 else b_set][ch * 32 + g]
            fg, bg = at & 15, at >> 4 & (7 if blink else 15)
            row += [(bits >> (7 - k) & 1, fg, bg) for k in range(8)]
        full.append(row[p & ~1:][:640])
    img = bytearray()
    for y in range(200):
        r0, r1 = full[2 * y], full[2 * y + 1]
        for x in range(320):
            lit = r0[2 * x][0] + r0[2 * x + 1][0] + r1[2 * x][0] + r1[2 * x + 1][0]
            img.append(r0[2 * x][1] if lit >= 2 else r0[2 * x][2])
    return bytes(img)


def main(args):
    runner = build_and_create_runner(args)
    try:
        runner.start()
        b = runner.backend
        syms = get_symbols("test_core.elf")
        for n in ("run_owntext_flag", "owntext_r", "test_ram", "cga_test_vram",
                  "cga_test_out", "cga_test_palette", "vga_regs", "x86_text_aa"):
            if n not in syms:
                print(f"missing symbol {n} -- rebuild tests/main.c")
                return False
        time.sleep(0.5)
        ram, ok = syms["test_ram"], True
        b.write_uint32(syms["x86_text_aa"], 0)      # the shipped core's letters

        def go(flag, code=None):
            if code:
                assert len(code) < F0 - CODE
                b.write_memory(ram + CODE, code)
            b.write_uint32(syms["run_owntext_flag"], flag)
            for _ in range(200):
                if b.read_uint32(syms["run_owntext_flag"]) == 0:
                    return (bytes(b.read_memory(syms["cga_test_out"], 76800)),
                            bytes(b.read_memory(syms["cga_test_vram"], 32768)),
                            b.read_uint32(syms["owntext_r"]))
                time.sleep(0.05)
            raise RuntimeError("the arm never completed")

        def clut():
            return [b.read_uint32(syms["cga_test_palette"] + 4 * i) & 0xFFFFFF
                    for i in range(32)]

        ours = [v & 0xFFFFFF for v in textmode.CGA_ARGB]

        def check(label, got, want):
            nonlocal ok
            bands = got[:6400] + got[-6400:]
            bad = sum(x != y for x, y in zip(got[6400:70400], want))
            if bad or any(v != 16 for v in bands):
                print(f"FAIL [{label}]: {bad} of 64000 pixels differ, "
                      f"{sum(v != 16 for v in bands)} of the bands not black")
                ok = False
            else:
                print(f"PASS [{label}]")

        f0, f1, dac = blob()
        b.write_memory(ram + F0, f0)
        b.write_memory(ram + F1, f1)
        # Every character both sets have, every attribute.
        cells = bytes(v for i in range(4096)
                      for v in (0x20 + i * 7 % N0, (i * 13 + i // 80) & 0xFF))
        b.write_memory(ram + CELLS, cells)
        sets = [bytearray(8192), bytearray(8192)] + [bytearray(8192)] * 6
        for c in range(N0):
            sets[0][(0x20 + c) * 32:(0x20 + c) * 32 + 16] = f0[c * 16:c * 16 + 16]
        for c in range(N1):
            sets[1][c * 32:c * 32 + 16] = f1[c * 16:c * 16 + 16]
        geo = dict(start=START, pitch=PITCH, pre=4, split=0x81, pan=0, stop=True,
                   blink=False, s3=0x04)

        got, vram, why = go(1, guest(dac))
        if why != 6:
            print(f"FAIL: the guest stopped with exit reason {why}, not HLT")
            return False
        check("two sets, split, start, row scan", got, picture(vram, sets, **geo))
        mine = [sum((v << 2 | v >> 4) << s for v, s in zip(e, (16, 8, 0)))
                for e in dac]
        if clut() != mine + ours:
            print("FAIL: the palette is not the guest's sixteen and our sixteen")
            ok = False

        regs = syms["vga_regs"]             # crtc[32], idx, seq[8], idx, gc[16], idx, attr
        ATTR, SEQ3 = regs + 32 + 1 + 8 + 1 + 16 + 1, regs + 33 + 3
        poke = lambda a, v: b.write_memory(a, bytes([v]))
        poke(ATTR + 0x13, 6)
        check("pel pan 6, none under the split", go(2)[0],
              picture(vram, sets, **{**geo, "pan": 6}))
        poke(ATTR + 0x10, 0x04)
        check("pel pan 6, both halves", go(2)[0],
              picture(vram, sets, **{**geo, "pan": 6, "stop": False}))
        poke(ATTR + 0x10, 0x2C)
        poke(ATTR + 0x13, 0)
        check("bit 7 blinks", go(2)[0],
              picture(vram, sets, **{**geo, "blink": True}))
        poke(ATTR + 0x10, 0x24)
        poke(SEQ3, 0x01)
        check("the sets the other way round", go(2)[0],
              picture(vram, sets, **{**geo, "s3": 0x01}))

        # ---- what must not change ----
        font4 = textmode.load_font()
        # An ordinary 8x16 alphabet: the BIOS's 8x8 one with every row twice.
        text8 = [int(f"{v:08b}"[::-1], 2)
                 for g in textmode.load_font("font8x8.h") for v in g for _ in (0, 1)]
        page = bytearray(cells[:4000])
        page[0::2] = bytes(i * 5 % 32 for i in range(2000))  # 00-1F: not loaded
        b.write_memory(ram + CELLS, bytes(page) + bytes(0x2000 - 4000))
        plain = textmode.render(bytes(page), font4, 0)

        # The same page with the sets loaded and no register touched: set 0 for
        # both values of bit 3, bit 7 blinks, and characters 00-1F nobody loaded.
        got, vram, _ = go(1, guest(dac, card=False))
        if got[6400:70400] != plain[6400:70400] or clut()[:16] != ours:
            bad = sum(x != y for x, y in zip(got[6400:70400], plain[6400:70400]))
            print(f"FAIL [not loaded = ours]: {bad} pixels differ, colours "
                  f"{'ours' if clut()[:16] == ours else 'NOT ours'}")
            ok = False
        else:
            print("PASS [not loaded = ours]")

        # Letters, and a drawing above them in one set of 256, as many intros do:
        # the letters are ours, the drawing is the program's.
        art = [rnd.getrandbits(8) for _ in range(128 * 16)]
        b.write_memory(ram + F0, bytes(text8[:128 * 16] + art))
        page[0::2] = bytes(i * 5 % 224 + 32 for i in range(2000))
        b.write_memory(ram + CELLS, bytes(page) + bytes(0x2000 - 4000))
        both = bytearray(8192)
        for c in range(128):
            for r in range(16):
                both[c * 32 + r] = sum(3 << (6 - 2 * k) for k in range(4)
                                       if font4[c][r // 2] >> k & 1)
        for c in range(128, 256):
            both[c * 32:c * 32 + 16] = bytes(art[(c - 128) * 16:(c - 127) * 16])
        got, vram, _ = go(1, guest(dac, card=False, loads=ALL))
        check("letters ours, drawing the program's", got,
              picture(vram, [both] * 8, start=0, pitch=80, pre=0, split=1023,
                      pan=0, stop=False, blink=True, s3=0))

        ROM = bytes([0xB8, 0x04, 0x11, 0xBB, 0x00, 0x00, 0xCD, 0x10])
        page[0::2] = bytes(i * 5 % 256 for i in range(2000))
        b.write_memory(ram + CELLS, bytes(page) + bytes(0x2000 - 4000))
        plain = textmode.render(bytes(page), font4, 0)
        SET3 = bytes([0xB8, 0x83, 0x00, 0xCD, 0x10])        # 83h: keeps the cells
        colours = out(0x3C8, 0) + out(0x3C9, *(v for e in dac for v in e))
        # AX=1130h BH=06 points ES:BP at "the 8x16 font"; ours is 8x8, and the
        # program loads it back as if it were 16 bytes a character.
        HAND = bytes([0xB8, 0x30, 0x11, 0xBB, 0x00, 0x06, 0xCD, 0x10,
                      0xB8, 0x00, 0x11, 0xBB, 0x00, 0x10, 0xB9, 0x00, 0x01,
                      0x31, 0xD2, 0xCD, 0x10])
        b.write_memory(ram + F0, bytes(text8))
        for label, loads, extra, rows, want in (
                ("AX=1104h: our letters, its colours", TWO, colours + ROM,
                 # It leaves the attribute palette alone: 6 and 8-15 are entries
                 # 14h and 38h-3Fh, which it did not write.
                 slice(6400, 70400), mine[:6] + ours[6:7] + mine[7:8] + ours[8:]),
                ("a mode set: our letters and colours", TWO, colours + SET3,
                 slice(0, 76800), ours),
                ("an alphabet is drawn with ours", ALL, b"", slice(0, 76800), ours),
                ("the BIOS's table loaded by hand", HAND, b"", slice(0, 76800),
                 ours)):
            got, _, _ = go(1, guest(dac, extra=extra, card=False, loads=loads))
            if got[rows] != plain[rows] or clut()[:16] != want:
                bad = sum(x != y for x, y in zip(got[rows], plain[rows]))
                print(f"FAIL [{label}]: {bad} pixels differ, colours "
                      f"{'right' if clut()[:16] == want else 'WRONG'}")
                ok = False
            else:
                print(f"PASS [{label}]")

        wide, _, _ = go(1, guest(dac, mode=1, card=False))
        ref = bytes([0x31, 0xC0, 0x8E, 0xD8, 0xB8, 0x01, 0x00, 0xCD, 0x10])
        none = guest(dac, mode=1, card=False, loads=b"")
        assert none.startswith(ref)
        if go(1, none)[0] != wide:
            print("FAIL [40 columns]: a loaded set changed the picture")
            ok = False
        else:
            print("PASS [40 columns take no set]")
        print("\nPASS" if ok else "\nFAIL")
        return ok
    finally:
        runner.stop()


if __name__ == "__main__":
    p = argparse.ArgumentParser(description=__doc__)
    add_runner_args(p)
    sys.exit(0 if main(p.parse_args()) else 1)
