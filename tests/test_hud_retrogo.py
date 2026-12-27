#!/usr/bin/env python3
"""
Tier-2 check that RETRO-GO's bars and menu leave a 256-colour picture alone.

While they are up the firmware stamps its theme over entries 64..72 of the
table, and a title that uses those colours had them turned into dots of the
theme's: Doom's skin and browns (the owner, 25 December 2026; x86_video.c, at
hud_pick()). tests/test_video.py proves the core's half in tier 1; this one
looks at the PANEL, with the real firmware doing the stamping.

The guest is tests/guest/hudcol.asm: all 256 colours in cells of 8x8, through
every path the core paints such a picture by, one screen after another:

    1 mode 13h   2 the same, panned   3 Mode Y   4 Mode Y, flipping two pages
    5 Mode X, 240 rows   6 mode 12h with its sixteen colours at 64..79

Two boots, because a title may have both panel buffers or lend one
(`vsync_lock = 2`, which is how Doom runs): 1-6 with two, 1, 3 and 4 with one.
On each screen, against the picture as it was before:

    press    PAUSE/SET goes down         every panel frame from then on is that
    volume   and RIGHT: the bar          picture, but for the bar's corner (and
    bright   and UP: the other bar       the brightness itself)
    gone     released, a second later
    menu     PAUSE/SET let go: the menu  each colour is drawn as dark as the
                                         palette allows, 64..72 too
    closed   B                           the picture again

After each bar, `again`: three more presses with PAUSE/SET still down, and the bar
follows each (Doom's stood still, and the game under it: the owner, 25 December
2026). No look is black, and `wiped` looks at the bar's corner too.

Each boot ends with `save`, the menu's first line into its first slot, and `thumb`,
the picture beside it, read off the card as the launcher draws it: 32 colours,
their darkened twins, and black for any other index (which is what all of a
256-colour picture used to come out as).

Each boot starts with `own`: a picture of the old kind waits in the last slot, all
of one mark, and the core makes it over a frame after the title starts. The mark
may be nowhere in the AHB block, which is the guest's by then: the first version
worked in it and left 6 KB there, and Prince of Persia stood still after every
save (the owner, 26 December 2026).

The palette has exact twins, so nothing at all may change; and the nine have
their darkened colours in it, so under the menu they are known exactly.
Two others go before it on every screen, so that it is one the core sends without
the firmware's darken map (clut_push256(), src/main.c), and `tables` says it was.

ONE BUFFER NEEDS ASKING. gwemu composes the panel when the firmware asks for a
reload, and a core that lends its second buffer hardly ever does; the panel of
the console scans on regardless. So with one buffer each look asks for a reload
itself, which snapshots what the panel shows at that instant -- and then hands
the firmware the reload interrupt it flushes a waiting palette in. That would
hide a palette nobody ever flushes, so there each screen has a second round,
`quiet`, that looks once at the end of each step.

    test_hud_retrogo.py                          # the build in this tree
    test_hud_retrogo.py --core DIR               # another: dosat.bin (or core/), dos_core.elf
    test_hud_retrogo.py --boots 1 --screens 3    # one of them
    test_hud_retrogo.py --shots build/run/x      # and leave its pictures there
"""
import argparse
import atexit
import os
import random
import shutil
import subprocess
import sys
import tempfile
import time

import numpy as np
from PIL import Image as Pil

sys.path.append(os.path.abspath(os.path.join(os.path.dirname(__file__), "..")))
from scripts.common import tier2_media                                # noqa: E402
from scripts.common.elf import get_symbols                            # noqa: E402
from scripts.common.fat12 import build_image                          # noqa: E402
from scripts.common.probe import guest_read                           # noqa: E402
from scripts.common.sdcard import QemuSDCardManager                  # noqa: E402
from scripts.common.target import GwemuTarget, Image                  # noqa: E402

KEYS = 0x30001FF4                       # the firmware's remote input word
LTDC_SRCR, VBR = 0x50001024, 2          # "reload the layer at the next blanking"
UP, DOWN, LEFT, RIGHT, A, B, PAUSE = 1, 2, 4, 8, 16, 32, 256
NAMES = ["13h", "13h panned", "Mode Y", "Mode Y flipping", "Mode X 240", "12h"]
SLOT0, SLOTS = 64, 9
BAR = (260, 142)                        # the bars live right of x, above y
CFG = """[autoexec]
HUDCOL {screen}
[cpu]
cycles = max
[video]
vga_pages = 2
vga_stride = 16384
{lock}
[gamepad]
a = space
"""


MARK = 0xB5A7                            # a colour and, its low five bits, an index: nothing else in memory is a run of it


def eight(v):
    return np.array(v) << 2 | np.array(v) >> 4


def palette():
    """768 bytes: nine strong colours at 64..72, their darkened ones after them, twins from 200 on."""
    nine = [(63, 10, 0), (0, 60, 8), (10, 10, 63), (63, 60, 0), (63, 0, 55),
            (0, 55, 60), (63, 36, 10), (36, 0, 60), (30, 63, 30)]
    dark = [tuple(int(round(int(c) * 60 // 100 * 63 / 255)) for c in eight(n)) for n in nine]
    rnd, out = random.Random(64), {0: (0, 0, 0)}
    out.update({SLOT0 + i: c for i, c in enumerate(nine)})
    out.update({SLOT0 + SLOTS + i: c for i, c in enumerate(dark)})
    for i in range(1, 200):
        while i not in out:
            c = tuple(rnd.randrange(64) for _ in range(3))
            if all(sum((p - q) ** 2 for p, q in zip(c, o)) > 60 for o in out.values()):
                out[i] = c
    for i in range(200, 256):
        out[i] = out[i - 199]
    return np.array([out[i] for i in range(256)], dtype=np.uint8)


class Run:
    def __init__(self, target, syms, tmp, pal, shots, tag):
        self.t, self.b, self.S, self.tmp = target, target.backend, syms, tmp
        self.pal = eight(pal.astype(int))
        self.shots, self.tag, self.bad = shots, tag, []
        self.ask = False                # one buffer: see the top of the file
        self.at = 0

    def keys(self, v):
        self.b.write_uint32(KEYS, v)

    def panel(self, name=None):
        """The panel, 320x240, as the LCD controller would scan it now."""
        f = os.path.join(self.tmp, "panel.ppm")
        if self.ask:
            # A register, which gdb's plain write does not reach; and the
            # command for that stops the CPU, as every one but a memory access.
            self.b._send_command(b"Qqemu.PhyMemMode:1")
            self.b.write_uint32(LTDC_SRCR, VBR)
            self.b._send_command(b"Qqemu.PhyMemMode:0")
            self.b.resume()
            time.sleep(.04)
        self.t.qmp.screendump(f)
        im = Pil.open(f).convert("RGB")
        if self.shots and name:
            im.save(os.path.join(self.shots, f"{self.tag}-{name.replace(' ', '_')}.png"))
        p = np.asarray(im.resize((320, 240), Pil.NEAREST)).astype(int)
        return p

    def screen(self):
        return guest_read(self.b, self.S, 0x4F0, 1)[0]

    def wait(self, test, limit):
        end = time.time() + limit
        while time.time() < end:
            if test():
                return True
            time.sleep(.2)
        return False

    def go(self, screen):
        """SPACE until the guest says it is on that screen; after the last comes the first."""
        if not self.wait(lambda: 1 <= self.screen() <= len(NAMES), 25):
            return False
        for _ in range(3 * len(NAMES)):
            was = self.screen()
            if was == screen:
                return True
            self.keys(A)
            time.sleep(.15)
            self.keys(0)
            self.wait(lambda: self.screen() not in (was, 0xFF), 5)
        return False

    def settled(self, limit=12):
        """Two equal looks at it, the second a moment later."""
        end, was = time.time() + limit, self.panel()
        while time.time() < end:
            time.sleep(.25)
            now = self.panel()
            if (now == was).all() and now.any():
                return now
            was = now
        return None

    def film(self, secs, ref, what, bar=False, black=True):
        """Every look at the panel for `secs`: what differs outside the bar's corner."""
        end, n, worst, seen = time.time() + secs, 0, 0, False
        out = np.ones((240, 320), bool)
        out[:BAR[1], BAR[0]:] = False
        dark = 0
        # A bar that has not come yet is waited for: a busy PC gives two looks in a second.
        while not n or time.time() < end or bar and not seen and time.time() < end + 15:
            p = self.panel(what if bar and not seen else None)
            diff = (p != ref).any(axis=2)
            if black:
                diff &= p.any(axis=2)
            n += 1
            if (p.any(axis=2) | ~ref.any(axis=2)).mean() < .5:
                dark += 1
                self.panel(f"{what} BLACK")
            bad = int((diff & out).sum())
            if bad > worst:
                worst = bad
                self.panel(f"{what} WRONG")
            seen |= int((diff & ~out).sum()) > 400
        ok = worst == 0 and (seen or not bar) and (black or not dark)
        self.say(ok, what, f"{n} looks, {worst} pixels wrong" + (f", {dark} BLACK" if dark else "")
                 + ("" if seen or not bar else "; THE BAR NEVER SHOWED"))

    def again(self, what, one, other):
        """PAUSE/SET still down, `one` just pressed: other, one, other. The bar follows each."""
        stuck = []
        for i, k in enumerate((other, one, other)):
            self.keys(PAUSE)
            time.sleep(.3)
            was = self.panel()[:BAR[1], BAR[0]:]
            self.keys(PAUSE | k)
            if not self.wait(lambda: (self.panel()[:BAR[1], BAR[0]:] != was).any(), 4):
                stuck.append(i + 1)
                self.panel(f"{what} STUCK")
        self.say(not stuck, what, f"three more presses, the bar did not move at: {stuck or 'none'}")

    def wiped(self, ref):
        """Nothing of the bar is left, its corner included."""
        ok = self.wait(lambda: (self.panel() == ref).all(), 6)
        self.say(ok, "wiped", "the whole picture again" if ok else "something of the bar is left")

    def say(self, ok, what, detail):
        print(f"    {what:<9} {detail}" + ("" if ok else "   <-- FAIL"), flush=True)
        if not ok:
            self.bad.append(f"{self.tag} {what}")

    def been(self):
        """Sound buffers handed over, pictures drawn, and the processor's own clock."""
        return [self.b.read_uint32(self.S[k]) for k in ("x86_audio_submits", "frames_rendered")] + [
            self.b.read_uint32(0xE0001004), time.time()]

    def doing(self, was):
        """What it has done since: a machine that the PC gives no time looks like a core that hangs."""
        now, at = self.been(), {}
        for _ in range(12):
            self.b.halt()
            pc = f"{self.b.read_register('pc'):08x}"
            self.b.resume()
            at[pc] = at.get(pc, 0) + 1
            time.sleep(.1)
        return (f"in {now[3] - was[3]:.1f} s {now[0] - was[0]} sound buffers, {now[1] - was[1]} pictures, "
                f"{((now[2] - was[2]) & 0xFFFFFFFF) / 1e6:.0f} M cycles; at {at}; load {os.getloadavg()[0]:.1f}")

    def menu(self, ref, cells):
        """Each colour under the menu: at least as near to 60 % of itself as the palette comes."""
        was = self.been()
        self.keys(0)
        # The firmware reads every letter of its menu off the card, a sector at a time
        # (rg_i18n.c, get_font_data()): under gwemu that is a second, or fifteen.
        if not self.wait(lambda: (self.panel() != ref).any(axis=2).mean() > .5, 60):
            self.say(False, "menu", f"it did not open; {self.doing(was)}")
            self.panel("menu WRONG")
            return False
        time.sleep(.6)
        p = self.panel("menu")
        self.at = self.b.read_uint32(self.S["frames_rendered"])     # the loop stands still
        want = self.pal * 60 // 100
        best = ((want[:, None, :] - self.pal[None, :, :]) ** 2).sum(axis=2).min(axis=1)
        flat = lost = 0
        wrong = {}
        for (y, x), c in cells.items():
            q = p[y:y + 8, x:x + 8].reshape(-1, 3)
            if (q != q[0]).any():       # the dialog, the bars of text
                continue
            flat += 1
            if ((q[0] - want[c]) ** 2).sum() > best[c] + 6:
                wrong[c] = tuple(int(v) for v in q[0])
                lost += 1
        # The dialog is a flat colour in places: a colour is right if most of its cells are.
        per = {}
        for (y, x), c in cells.items():
            q = p[y:y + 8, x:x + 8].reshape(-1, 3)
            good = (q == q[0]).all() and ((q[0] - want[c]) ** 2).sum() <= best[c] + 6
            per.setdefault(c, []).append(good)
        bad = sorted(c for c, g in per.items() if not any(g))
        self.say(flat > 200 and not bad, "menu",
                 f"{flat} cells to look at, colours never right: {bad or 'none'}")
        return True

    def own(self):
        """The old picture of the last slot has been made over: was it in memory of the guest's?"""
        if not self.wait(lambda: self.b.read_uint32(self.S["x86_thumbs_made"]), 40):
            return self.say(False, "own", "the old picture was not made over")
        at, n = (self.b.read_uint32(self.S[k]) for k in ("disk_cache_mem", "disk_cache_got"))
        m = bytes(self.b.read_memory(at, n)) if at else b""
        left = 16 * sum(m.count(k) for k in (bytes([MARK & 31]) * 16, MARK.to_bytes(2, "little") * 8))
        self.say(bool(m) and not left, "own", f"{left} bytes of the picture in the {n} of the guest's")

    def thumb(self):
        """Save & Continue into the first slot, and the picture of it that the launcher shows."""
        ref, was = self.settled(), self.b.read_uint32(self.S["x86_ss_saves"])
        made = self.b.read_uint32(self.S["x86_thumbs_made"])
        ask, self.ask = self.ask, False
        if ref is None:
            return self.say(False, "save", "the picture never settled")
        self.keys(PAUSE)
        time.sleep(.5)
        self.keys(0)
        if not self.wait(lambda: (self.panel() != ref).any(axis=2).mean() > .5, 60):
            return self.say(False, "save", "the menu did not open")
        time.sleep(1)
        done = False
        for _ in range(8):                  # its line, then its slot; a press may fall where nobody looks
            self.keys(A)
            time.sleep(.3)
            self.keys(0)
            done = self.wait(lambda: self.b.read_uint32(self.S["x86_ss_saves"]) != was, 12)
            if done:
                break
        if not done:
            return self.say(False, "save", "nothing was saved")
        at = self.b.read_uint32(self.S["frames_rendered"])
        self.wait(lambda: self.b.read_uint32(self.S["frames_rendered"]) > at + 2, 40)
        self.wait(lambda: self.b.read_uint32(self.S["x86_thumbs_made"]) > made, 40)
        self.ask = ask
        self.once(3.0, ref, "save")
        out = os.path.join(self.tmp, "thumb.raw")
        spec = os.path.join(self.t.tmpdir, "sdcard.img") + "@@1M"
        ls = subprocess.run(["mdir", "-/", "-b", "-i", spec, "::/data"], capture_output=True, text=True).stdout
        raw = [n for n in ls.split("\n") if n.lower().endswith("-0.raw")]
        if not raw:
            return self.say(False, "thumb", "no picture on the card")
        subprocess.run(["mcopy", "-o", "-n", "-i", spec, raw[0], out], check=True)
        d = np.fromfile(out, np.uint8)      # RGB565: the one size both lists of saves draw (docs/08)
        if len(d) != 153600:
            return self.say(False, "thumb", f"{len(d)} bytes")
        c = d.view("<u2").astype(int).reshape(240, 320)
        p = np.stack([(c >> 11) * 255 // 31, (c >> 5 & 63) * 255 // 63, (c & 31) * 255 // 31], axis=2)
        if self.shots:
            Pil.fromarray(np.hstack([ref, p]).astype(np.uint8)).save(os.path.join(self.shots, f"{self.tag}-thumb.png"))
        far, black = np.abs(p - ref).mean(), int(((p.sum(axis=2) == 0) & (ref.sum(axis=2) > 96)).sum())
        self.say(far < 16 and not black, "thumb", f"{far:.1f} of 255 away from the picture, {black} pixels black for want of a colour; "
                 f"made over in {self.b.read_uint32(self.S['x86_thumbs_ms'])} ms")

    def once(self, secs, ref, what, bar=False):
        """One look, at the end of `secs` in which nobody looked."""
        time.sleep(secs)
        self.film(0, ref, what, bar=bar)

    def one(self, num):
        """The whole round on the screen that is up."""
        if "x86_hud_state" in self.S and not self.wait(
                lambda: not self.b.read_memory(self.S["x86_hud_state"], 1)[0], 4):
            print("    (this firmware reads an empty battery: the nine are away all the time,"
                  " and the way there and back is not on show)", flush=True)
        ref = self.settled()
        if ref is None:
            self.say(False, "before", "the picture never settled")
            return
        self.panel("before")
        cells = {}
        rows, y0 = (30, 0) if num == 5 else (25, 20)
        if num <= 5:
            for r in range(rows):
                for c in range(40):
                    cells[(y0 + 8 * r, 8 * c)] = (r * 40 + c) & 255
        if num in (1, 3, 4, 5):         # the picture is the one the guest drew
            off = [c for (y, x), c in cells.items()
                   if (ref[y + 3, x + 3] != self.pal[c]).any()]
            if off:
                self.say(False, "before", f"{len(off)} cells are not their colour: {sorted(set(off))[:12]}")
                return
        self.keys(PAUSE)
        self.film(.7, ref, "press", black=False)
        # The nine leave a rung at a time, each on top of a paint. A bar that finds them on
        # the way moves them in one go, and gwemu's snapshot is then the new picture with
        # the old table (the panel's own is right from its next refresh on).
        if "x86_hud_drawn" in self.S:
            self.wait(lambda: self.b.read_memory(self.S["x86_hud_drawn"], 1)[0] == 3, 10)
        self.keys(PAUSE | RIGHT)
        self.film(.8, ref, "volume", bar=True)
        self.again("vol again", RIGHT, LEFT)
        self.keys(PAUSE)
        time.sleep(.2)
        self.keys(PAUSE | UP)
        self.film(.8, ref, "bright", bar=True)
        self.again("bri again", UP, DOWN)
        self.keys(0)
        self.film(3.0, ref, "gone", black=False)
        self.wiped(ref)
        if self.ask:
            time.sleep(1.5)
            self.keys(PAUSE)
            time.sleep(.3)
            self.keys(PAUSE | RIGHT)
            self.once(.6, ref, "quiet vol", bar=True)
            self.keys(0)
            self.once(3.5, ref, "quiet end")
        if num in (1, 3, 4, 5):
            self.keys(PAUSE)
            time.sleep(.5)
            if not self.menu(ref, cells):
                return
            self.ask, ask, was, bad = False, self.ask, self.been(), len(self.bad)
            for n in range(12):         # a press can fall where nobody reads the buttons
                self.keys(B)
                time.sleep(.3)
                self.keys(0)
                if self.wait(lambda: self.b.read_uint32(self.S["frames_rendered"]) != self.at, 3):
                    break
            self.ask = ask
            if ask:
                self.once(2.0, ref, "closed")
            else:
                self.film(2.0, ref, "closed")
            if len(self.bad) > bad:
                print(f"              after {n + 1} presses of B; {self.doing(was)}", flush=True)


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("--core", help="DIR with dosat.bin and dosat/ (or core/dosat.bin...) and dos_core.elf; default: this tree's")
    p.add_argument("--firmware-dir", default=tier2_media.DEFAULT_FIRMWARE)
    p.add_argument("--boots", default="2,1", help="buffers: 2, 1 or both")
    p.add_argument("--screens", help="only these, e.g. 1,3")
    p.add_argument("--shots", help="a folder for the pictures")
    p.add_argument("--keep-temp", action="store_true")
    a = p.parse_args()

    core, elf = "dosat.bin", "build/core/dos_core.elf"
    if a.core:
        core = next((q for q in (os.path.join(a.core, "dosat.bin"), os.path.join(a.core, "core", "dosat.bin"))
                     if os.path.exists(q)), a.core)
        elf = os.path.join(a.core, "dos_core.elf")
    fw = tier2_media.firmware_dir(a.firmware_dir)
    content = os.path.join(fw, "sd")
    if not os.path.isdir(content):
        content = os.path.join(os.path.dirname(os.path.abspath(fw)), "sd_content")
    for need in (core, elf, os.path.join(fw, "qemu_bank1.bin"), content):
        if not os.path.exists(need):
            sys.exit(f"missing {need}")
    syms = get_symbols(elf)
    if a.shots:
        os.makedirs(a.shots, exist_ok=True)

    os.makedirs(os.path.join("build", "run"), exist_ok=True)
    tmp = tempfile.mkdtemp(prefix="hudt-", dir=os.path.join("build", "run"))

    def clean():
        if not a.keep_temp:
            shutil.rmtree(tmp, ignore_errors=True)
    atexit.register(clean)
    bad = []
    try:
        pal = palette()
        pal.tofile(os.path.join(tmp, "pal.bin"))
        com = os.path.join(tmp, "HUDCOL.COM")
        subprocess.run(["nasm", "-f", "bin", "-i", tmp + "/", "-o", com, "tests/guest/hudcol.asm"], check=True)
        dsk = os.path.join(tmp, "HUDCOL.dsk")
        with open(com, "rb") as f, open(dsk, "wb") as g:
            g.write(build_image([("HUDCOL.COM", f.read())]))
        for boot in (int(b) for b in a.boots.split(",")):
            todo = [1, 2, 3, 4, 5, 6] if boot == 2 else [1, 3, 4]
            if a.screens:
                todo = [s for s in todo if str(s) in a.screens.split(",")]
            if not todo:
                continue
            with open(os.path.join(tmp, "HUDCOL.cfg"), "w") as f:
                f.write(CFG.format(screen=todo[0], lock="vsync_lock = 2" if boot == 1 else ""))
            sd = os.path.join(tmp, "sd.img")
            subprocess.run([sys.executable, "scripts/sdcard.py", "--image", sd, "--size-mb", "64", "--core", core,
                            "--rom", dsk, "--content", content], check=True, stdout=subprocess.DEVNULL)
            old = os.path.join(tmp, "old.raw")          # 76,800 indices and 32 colours, as the firmware writes one
            with open(old, "wb") as f:
                f.write(bytes([MARK & 31]) * 76800 + MARK.to_bytes(2, "little") * 32)
            m = QemuSDCardManager(sd)
            m.mkdir("data")
            m.mkdir("data/dos")
            m.push_file(old, "data/dos/HUDCOL.dos-3.raw")
            t = GwemuTarget(Image(bank1=os.path.join(fw, "qemu_bank1.bin"), bank2=os.path.join(fw, "qemu_bank2.bin"),
                                  extflash=os.path.join(fw, "extflash.bin"), sdcard=sd, elf=elf, intflash_bank=1))
            try:
                t.start()
                r = Run(t, syms, tmp, pal, a.shots, f"{boot}buf")
                print(f"\n[{'two buffers' if boot == 2 else 'one buffer'}] {os.path.relpath(core)}", flush=True)
                if not r.wait(lambda: r.b.read_uint32(syms["core_ready"]) == 1, 40):
                    print("  FAIL: the core never ran")
                    bad.append(f"boot {boot}")
                    continue
                r.own()
                for s in todo:
                    if not r.go(s):
                        print(f"  FAIL: screen {s} never came up (it says {r.screen()})")
                        r.panel(f"screen-{s}-never")
                        bad.append(f"boot {boot} screen {s}")
                        break
                    r.tag = f"{boot}buf-{s}"
                    print(f"  {s} {NAMES[s - 1]}", flush=True)
                    time.sleep(1)
                    if boot == 1 and "fb_single" in syms:
                        if not r.wait(lambda: r.b.read_memory(syms["fb_single"], 1)[0] == 1, 10):
                            r.say(False, "before", "the second buffer was never lent")
                    r.ask = boot == 1
                    r.one(s)
                    r.ask = False
                if "x86_clut_short" in syms:    # (with the bars about it sends them all the long way)
                    short, long = (r.b.read_uint32(syms[n]) for n in ("x86_clut_short", "x86_clut_long"))
                    r.say(short >= len(todo) - 1, "tables", f"{short} sent without the darken map, {long} with it")
                r.ask = boot == 1
                r.thumb()
                bad += r.bad
            finally:
                t.stop()
    finally:
        clean()
    print("\nFAIL: " + "; ".join(bad) if bad else "\nPASS")
    return not bad


if __name__ == "__main__":
    sys.exit(0 if main() else 1)
