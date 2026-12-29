#!/usr/bin/env python3
"""Do a title's saves survive a change of RETRO-GO? gwemu only, two boots on one card.

    firmware_cross.py ALLEYCAT --other WOLF3D --core build/rel --card /run/media/me/SD \\
        --fw build/run/fw-old --new build/run/fw-new        # saved under one, opened under the other
    ...  --fw build/run/fw-new --new build/run/fw-new       # the new one by itself

A state holds addresses of the firmware's heap, and the owner installs a new
retro-go every few weeks: his slots and the game he left suspended have to open
in it. menu_tour.py is one firmware and one boot; this is the update.

Boot 1 (--fw): TITLE plays -> the menu opens, and B closes it -> saved in slot 0
-> plays on -> Reload -> plays on -> "Power off", and gwemu is stopped once
/data/off.sav is whole. Boot 2 (--new): that card and that flash, with the new
firmware's own fonts/ and lang/ on the card, as its update puts them -> the title
goes on where it was turned off -> Reload: where the slot was saved -> "Quit to
menu" -> the launcher -> the OTHER title starts and its menu opens (take one of 256
colours: the menu borrows entries 64..72 of its palette).

What says that it is the same game is the guest's own clock (BIOS tick, 0040:006C,
which is part of the state): after the power off it must be a little later than at
the power off, after the reload a little later than at the save and EARLIER than at
the power off. And the pictures (build/run/firmware_cross/, the panel's own
colours): look at them. Alley Cat leaves its title for "Do you want to use a
joystick" by itself, 45-50 s in (tick 833-931): that is not a key. A firmware folder is qemu_bank1.bin, qemu_bank2.bin,
extflash.bin and sd/ (fonts, lang), booted as bank 1.
"""
import argparse
import os
import shutil
import signal
import subprocess
import sys
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path[:0] = [ROOT, os.path.join(ROOT, "scripts")]
import demo_ab as d                                             # noqa: E402
from common.probe import guest_read                             # noqa: E402
from common.retrogo_config import build, rom_path               # noqa: E402
from common.sdcard import QemuSDCardManager                     # noqa: E402
from common.target import GwemuTarget, Image                    # noqa: E402

RUN = os.path.join(ROOT, "build/run/firmware_cross")
L1PFCR, L1CFBAR = 0x50001094, 0x500010AC
say = d.say


def mtools(*q):
    return subprocess.run(q, capture_output=True, text=True, env=dict(os.environ, MTOOLS_SKIP_CHECK="1"))


def card(a, img, fw):
    """A card with the core, its modules, the two titles and nothing else to list."""
    size = sum(os.path.getsize(os.path.join(q, f)) for t in (a.title, a.other) if t
               for q, _, fs in os.walk(f"{a.card}/dos/{t}") for f in fs) >> 20
    mb = 1 << (max(64, size * 5 // 4 + 40) - 1).bit_length()
    r = subprocess.run([sys.executable, "scripts/sdcard.py", "--image", img, "--size-mb", str(mb), "--core", a.core.bin,
                        "--rom", a.any_rom, "--content", fw + "/sd"], capture_output=True, text=True)
    if r.returncode:
        sys.exit(r.stdout[-400:] + r.stderr[-400:])
    m = QemuSDCardManager(img)
    mtools("mdel", "-i", m.spec, "::/roms/dos/" + os.path.basename(a.any_rom))
    for t in (a.title, a.other):
        if t:
            subprocess.run(["mcopy", "-s", "-o", "-i", m.spec, f"{a.card}/dos/{t}", "::/dos/"], check=True)
            text = open(f"{a.card}/roms/dos/{t}.dos", encoding="latin-1").read()
            open(img + ".t", "w", encoding="latin-1").write(d.entry(text, a.set if t == a.title else [], ""))
            m.push_file(img + ".t", f"roms/dos/{t}.dos")
    open(img + ".t", "wb").write(build(startup_file=rom_path("dos", a.title + ".dos"), volume=0))
    m.push_file(img + ".t", "CONFIG")
    os.remove(img + ".t")


class Boot:
    def __init__(self, a, fw, img, flash, tag):
        self.a, self.S, self.tag, self.n, self.bad = a, a.core.S, tag, 0, []
        self.t = GwemuTarget(Image(bank1=fw + "/qemu_bank1.bin", bank2=fw + "/qemu_bank2.bin", extflash=flash, sdcard=img,
                                   elf=a.core.dir + "/dos_core.elf", intflash_bank=1))

    def __enter__(self):
        self.t.start(); self.b = self.t.backend
        return self

    def __exit__(self, *e):
        self.t.stop()

    def rd(self, k):
        return self.b.read_uint32(self.S[k])

    def tick(self):
        """The guest's own clock, 18.2 a second."""
        return int.from_bytes(guest_read(self.b, self.S, 0x46C, 4), "little")

    def press(self, k, times=1, gap=.8):
        for _ in range(times):
            self.b.write_uint32(d.KEYS, d.BIT[k]); time.sleep(.25)
            self.b.write_uint32(d.KEYS, 0); time.sleep(gap)

    def panel(self):
        from PIL import Image as Pil
        f = f"{RUN}/{self.a.tag}.ppm"
        self.t.qmp.screendump(f)
        try:
            return Pil.open(f).convert("RGB")
        finally:
            os.remove(f)

    def press_on(self, k, tries=4):
        """Press `k` until what is under the panel's top bar changes: a press can fall where nobody reads the buttons."""
        was = self.panel().crop((0, 80, 640, 380)).tobytes()
        for _ in range(tries):
            self.press(k, gap=4)
            if self.panel().crop((0, 80, 640, 380)).tobytes() != was:
                return True
        return False

    def look(self, name):
        self.n += 1
        self.panel().save(f"{RUN}/{self.a.tag}-{self.tag}{self.n:02d}-{name}.png")

    def until(self, what, test, limit, quiet=False):
        t = time.time()
        while time.time() - t < limit:
            if test():
                if not quiet:
                    say(f"  {what}: yes, {time.time() - t:.0f} s")
                return True
            time.sleep(.5)
        if not quiet:
            say(f"  {what}: NO, {limit} s"); self.bad.append(what)
        return False

    def frames(self):
        f = []
        for _ in range(3):
            f.append(self.rd("frames_rendered")); time.sleep(.8)
        return f

    def plays(self):
        f = self.frames()
        return self.rd("core_ready") == 1 and f[0] < f[1] < f[2] < f[0] + 5000

    def title(self):
        """NAME of the title the core has open."""
        path = bytes(self.b.read_memory(self.S["dsk_path"], 128)).split(b"\0")[0].decode("latin-1")
        return path.rsplit("/", 1)[-1].rsplit(".", 1)[0]

    def launcher(self):
        return self.b.read_uint32(L1PFCR) & 7 != 5

    def listed(self):
        """The launcher's list, not the logo it starts with, where a key is lost: that one lights 1 % of the panel, the list 30 %."""
        h = self.panel().convert("L").histogram()
        return self.launcher() and sum(h[:16]) < .92 * sum(h)

    def menu_up(self):
        if len(set(self.frames())) != 1 or self.launcher():
            return False
        self.b.halt()
        try:
            p = bytes(self.b.read_memory(self.b.read_uint32(L1CFBAR), 76800))
        finally:
            self.b.resume()
        return sum(64 <= v <= 72 for v in p) > 18000

    def menu(self, downs, name):
        """PAUSE, and `downs` items down (-1: the last). A press can fall where nobody reads the buttons."""
        for left in (2, 1, 0):
            self.press("pause")
            if self.until("the menu is up", self.menu_up, 25, quiet=left > 0):
                break
        else:
            self.look("no-menu")
            return False
        time.sleep(1); self.press("up" if downs < 0 else "down", abs(downs)); time.sleep(1); self.look(name)
        return True

    def back(self, what, lo, hi, limit=150):
        """It plays, and its clock is where the state was made: from `lo`, before `hi`."""
        ok = self.until(what, self.plays, limit)
        t = self.tick()
        say(f"    the guest's clock: {t}, wanted {lo} to {hi}")
        if ok and not lo <= t <= hi:
            self.bad.append(what + ": another moment of the game")
        return ok

    def off_size(self):
        """Bytes of /data/off.sav on the card."""
        o = mtools("mdir", "-a", "-i", QemuSDCardManager(os.path.join(self.t.tmpdir, "sdcard.img")).spec, "::/data/").stdout
        for q in (x.split() for x in o.splitlines()):
            if [w.lower() for w in q[:2]] == ["off", "sav"]:
                return int(q[2]) if q[2].isdigit() else 0
        return 0


def first(q, a):
    if not q.until("the title plays", q.plays, a.limit):
        q.look("no-start"); return None
    for k in a.press.split(",") if a.press else []:
        q.press(k, gap=1.5)
    time.sleep(a.settle); q.look("plays")
    if not q.menu(0, "menu"):
        return None
    q.press("b"); q.until("B closes it, and it plays on", q.plays, 40); q.look("closed")
    if not q.menu(0, "menu-again"):
        return None
    was, slot = q.rd("x86_ss_saves"), q.tick()
    q.press("a", gap=6); q.look("slots"); q.press("a")
    if not (q.until("saved in slot 0", lambda: q.rd("x86_ss_saves") != was, a.limit) and q.until("it plays on", q.plays, 60)):
        q.look("not-saved"); return None
    q.look("saved"); time.sleep(a.play)
    if q.menu(2, "reload"):
        q.press("a"); q.back("Reload brings the slot back", slot, slot + 400, a.limit); q.look("reloaded")
    time.sleep(a.play * 2); q.look("before-off")
    if not q.menu(5, "power-off"):
        return None
    off = q.tick(); q.press("a")
    size = [0, 0, 0]

    def whole():
        size.append(q.off_size()); time.sleep(3)
        return size[-1] > 0 and size[-1] == size[-2] == size[-3]
    if not q.until("off.sav is on the card", whole, a.limit):
        return None
    say(f"    off.sav {size[-1]} B; the clock at the slot {slot}, at the power off {off}")
    return slot, off


def second(q, a, slot, off):
    def awake():
        return q.rd("core_ready") == 1 and q.rd("x86_ss_loads") >= 1
    if not q.until("the title is resumed", awake, a.limit):
        q.look("no-resume"); return
    if q.until("retro-go's menu comes with it", q.menu_up, 12, quiet=True):
        q.look("menu-by-itself"); q.press("b")
    q.back("it goes on where it was turned off", off, off + 900, 60); q.look("resumed")
    if q.menu(2, "reload"):
        q.press("a"); q.back("the slot of the other boot", slot, slot + 400, a.limit); q.look("slot")
    if not q.menu(-1, "quit"):
        return
    q.press("a")
    if not q.until("the launcher's list", q.listed, 90):
        q.look("no-list"); return
    time.sleep(2); q.look("launcher")
    if a.other:
        q.b.write_uint32(q.S["core_ready"], 0); q.b.write_uint32(q.S["frames_rendered"], 0)
        q.press_on("right"); q.look("launcher-other"); q.press_on("a"); q.look("dialog"); q.press_on("a")
        if q.until(f"{a.other} starts", q.plays, a.limit):
            if q.title() != a.other:
                say(f"    it is {q.title()}"); q.bad.append(f"{a.other} from the launcher")
            time.sleep(a.settle * 2); q.look("other")
            if q.menu(0, "other-menu"):
                q.press("b"); q.until("B closes it, and it plays on", q.plays, 40); q.look("other-closed")


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("title", help="NAME of /roms/dos/NAME.dos, the first of the two in the launcher's list")
    p.add_argument("--other", help="another title, opened from the launcher at the end")
    p.add_argument("--core", required=True, help="dosat.bin and dosat/ in DIR or DIR/core, dos_core.elf in DIR")
    p.add_argument("--fw", required=True, help="the firmware that saves")
    p.add_argument("--new", required=True, help="the firmware that opens what it saved")
    p.add_argument("--card", required=True, help="a card's files, with the titles (read only)")
    p.add_argument("--set", action="append", default=[], metavar="SECTION.KEY=VALUE", help="a line of the title's .dos")
    p.add_argument("--press", default="", help='"start,a": keys once it plays')
    p.add_argument("--settle", type=float, default=8, help="seconds of play before the save")
    p.add_argument("--play", type=float, default=8, help="seconds of play after it, and twice that before the power off")
    p.add_argument("--limit", type=float, default=240, help="longest wait for a start, a save or a load")
    p.add_argument("--tag", default="cross", help="how its pictures' names start")
    p.add_argument("--any-rom", default="references/game-and-watch-retro-go-sd/roms/test-card/roms/dos/ALLEYCAT.dos", help="for sdcard.py; taken off the card")
    a = p.parse_args()
    a.core, a.fw, a.new = d.Core(a.core), os.path.realpath(a.fw), os.path.realpath(a.new)
    signal.signal(signal.SIGTERM, lambda *_: sys.exit("terminated"))
    os.makedirs(RUN, exist_ok=True)
    for f in os.listdir(RUN):
        if f.startswith(a.tag + "-"):
            os.remove(os.path.join(RUN, f))
    img, fl = f"{RUN}/{a.tag}.img", f"{RUN}/{a.tag}.flash"
    bad = []
    try:
        card(a, img, a.fw)
        for mod, path in a.core.files().items():        # sdcard.py takes the modules beside the core; be sure of them
            if mtools("mdir", "-i", QemuSDCardManager(img).spec, "::" + mod).returncode:
                QemuSDCardManager(img).push_file(path, mod[1:])
        say(f"{a.title}, saved under {os.path.basename(a.fw)}")
        with Boot(a, a.fw, img, a.fw + "/extflash.bin", "1-") as q:
            q.t.card_out, q.t.flash_out = img + ".out", fl
            r = first(q, a); bad += q.bad
            if r:
                d.health(q.b, q.S)
        if r:
            os.replace(img + ".out", img)
            for sub in ("fonts", "lang"):
                src = f"{a.new}/sd/{sub}"
                mtools("mcopy", "-o", "-i", QemuSDCardManager(img).spec, *(os.path.join(src, f) for f in sorted(os.listdir(src))), f"::/{sub}/")
            say(f"{a.title}, opened under {os.path.basename(a.new)}")
            with Boot(a, a.new, img, fl, "2-") as q:
                second(q, a, *r); bad += q.bad
                d.health(q.b, q.S)
        else:
            bad = bad or ["the first boot"]
    finally:
        for f in (img, img + ".out", img + ".t", fl):
            if os.path.exists(f):
                os.remove(f)
    say("FAILED: " + "; ".join(bad) if bad else "PASS: now look at the pictures", f"({RUN}/{a.tag}-*.png)")
    sys.exit(1 if bad else 0)


if __name__ == "__main__":
    main()
