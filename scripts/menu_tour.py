#!/usr/bin/env python3
"""The RETRO-GO menu over a running title, by itself: save, play on, reload, quit.

    menu_tour.py DOOM --core build/rel --gwemu --card /run/media/me/SD     # tier 2, first
    menu_tour.py DOOM --core build/rel [--heap 0x30004538,0x30007508]      # the console

tests/test_folder_retrogo.py saves and loads through the core's own hook. This is
the road a player takes: PAUSE/SET, the firmware's menu, its list of slots, and the
save from inside that call. That road needs memory the hook does not: the list of
saves is 2.1 KB of the firmware's AHB heap, taken without a check, and each file
1 KB, where our sound buffers and open files live too (docs/12, "The flash tier").

The steps, each with a picture under build/run/menu_tour/ and each a condition:
the title plays -> the volume bar and the brightness bar, by the keys, and four more
presses of each with PAUSE/SET down, the picture alive at every one -> it is as it was ->
PAUSE stops it -> saved in the first slot -> it plays on ->
PAUSE, Reload -> it plays on, and THE PICTURE IS THE ONE OF THE SAVE (look: the
counters are part of the saved state, so they cannot tell) -> PAUSE, Quit -> the
launcher. With `--continue`, gwemu only, on to Continue -> it plays on -> Quit: the
launcher does not come back on the title but where /CONFIG says, and on the console that
was the owner's own place in another system: A, A opened a saved game of theirs
(2026-12-24). A step that fails ends the tour, never the putting back.

THE NINE COLOURS (docs/08): the firmware draws in entries 64..72 with colours of its
own, so a pixel of the title left in them is a green or yellow dot on the panel -- the
owner's photo of Doom, 2026-12-25. Under each bar, and under our own box of the flash if
one comes up, none may be left outside it. Under the menu there may: the firmware darkens
the title by the nearest colour there is, and for a grey that can be one of its own nine.
There it is asked that the title's nine are away, and the picture is for looking. The
table that goes with a picture can be read under gwemu only (tests/test_hud_retrogo.py).

It is demo_ab.py's console() that keeps and gives back the card (core, modules,
/CONFIG, the title's .dos, a Power off's state) and refuses a busy probe or a
console outside its launcher. A title that already has slots is refused (but with
--no-save): this saves in the first one, and removes at the end what it made. Volume and backlight
at 0. POWER is not here: only the button wakes the console again.
"""
import argparse
import os
import signal
import sys
import time

from PIL import Image

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path[:0] = [ROOT, os.path.join(ROOT, "scripts")]
import demo_ab as d                                             # noqa: E402
from console_play import _grab, release, sd                     # noqa: E402

RUN = os.path.join(ROOT, "build/run/menu_tour")
L1PFCR = 0x50001094                     # & 7: 5 = a game's palette, 2 = the launcher's RGB565
L1CFBAR = 0x500010AC                    # the buffer on the panel
AUDIO = 0x3001E000                      # the firmware's .audio: the last 8 KB of AHB SRAM, not cached
BAR = (265, 10, 304, 138)               # the firmware's volume and brightness panel: INGAME_OVERLAY_*, its common.c
BOX = (56, 101, 264, 139)               # ours, of a copy to the flash: x86_osk_progress()
say = d.say


def nine(pix, box=(0, 0, 0, 0)):
    """Pixels in the firmware's nine entries: (in the box, outside it)."""
    x0, y0, x1, y1 = box
    at = [i for i, v in enumerate(pix) if 64 <= v <= 72]
    n = sum(x0 <= i % 320 < x1 and y0 <= i // 320 < y1 for i in at)
    return n, len(at) - n


def slots(g, title):
    """The title's saves on the card. By the whole name: DOOM is not DOOM2."""
    return sorted(n for n in (x.strip().rstrip("/") for x in g.sd_list_dir("/data/dos").splitlines())
                  if n.lower().startswith(title.lower() + ".dos"))


def thumb(raw, title):
    """The picture beside the save, as the launcher draws it: 32 colours, their 60 % twins, and black."""
    if raw and len(raw) == 153600:          # as the core leaves it: RGB565, for the list inside the game too
        v = [int.from_bytes(raw[i:i + 2], "little") for i in range(0, 153600, 2)]
        im = Image.new("RGB", (320, 240))
        im.putdata([((q >> 11) * 255 // 31, (q >> 5 & 63) * 255 // 63, (q & 31) * 255 // 31) for q in v])
        im.save(f"{RUN}/{title.replace(' ', '')}-thumb.png")
        return say(f"  the picture of the save: all its colours, {sum(q == 0 for q in v)} pixels black")
    if not raw or len(raw) != 76800 + 64:
        return say(f"  the picture of the save: {len(raw or b'')} bytes")
    c = [int.from_bytes(raw[76800 + 2 * i:76802 + 2 * i], "little") for i in range(32)]
    rgb = [((v >> 11) * 255 // 31, (v >> 5 & 63) * 255 // 63, (v & 31) * 255 // 31) for v in c]
    rgb += [tuple(q * 60 // 100 for q in v) for v in rgb]
    im = Image.frombytes("P", (320, 240), raw[:76800])
    im.putpalette([q for v in rgb + [(0, 0, 0)] * 192 for q in v])
    im.convert("RGB").save(f"{RUN}/{title.replace(' ', '')}-thumb.png")
    say(f"  the picture of the save: {sum(v >= 64 for v in raw[:76800])} pixels black for want of a colour")


def tour(b, core, a, label, png, pokes):
    S, bad, n = core.S, [], [0]
    rd = lambda k: b.read_uint32(S[k])                          # noqa: E731
    rd8 = lambda k: b.read_memory(S[k], 1)[0]                   # noqa: E731

    def press(k, times=1, hold=.15):
        for _ in range(times):
            b.write_uint32(d.KEYS, d.BIT[k]); time.sleep(hold)
            b.write_uint32(d.KEYS, 0); time.sleep(.6)

    def keys(names):
        for k in names.split(",") if names else []:
            press(k); time.sleep(1.5)

    def until(what, test, limit, last=True):
        t = time.time()
        while time.time() - t < limit:
            if test():
                say(f"  {what}: yes, {time.time() - t:.0f} s")
                return True
            time.sleep(.3)
        say(f"  {what}: NO, {limit} s")
        if last:
            bad.append(what)
        return False

    def frames():
        f = []
        for _ in range(3):
            f.append(rd("frames_rendered")); time.sleep(.8)
        return f

    def plays():                        # twice up: a load sets the counter to the image's
        f = frames()
        return rd("core_ready") == 1 and f[0] < f[1] < f[2]

    def panel():
        b.halt()
        try:
            return bytes(b.read_memory(b.read_uint32(L1CFBAR), 76800))
        finally:
            b.resume()

    def menu_up():
        """The title stands and the menu is DRAWN (gwemu takes 10 s to): its box is 28,500 pixels of
        entries 64..72. A 256-colour title uses those too, so the wait after this is not for show."""
        return len(set(frames())) == 1 and not launcher() and sum(64 <= v <= 72 for v in panel()) > 18000

    def launcher():
        return b.read_uint32(L1PFCR) & 7 != 5

    def look(name, menu=False):
        n[0] += 1
        im, about = _grab(b, S, menu)
        im.save(f"{RUN}/{a.title.replace(' ', '')}-{n[0]:02d}-{name}.png")

    def dots(what, pix, box):
        """What is left of the title in the nine, under something of the firmware's."""
        left = nine(pix, box)[1]
        say(f"  {what}: {left} pixels of the title in the firmware's colours" + (" -- DOTS" if left else ""))
        if left:
            bad.append(f"{left} dots, {what}")

    def bars():
        """At volume and backlight 0 the two keys change nothing, but the bar comes up. The title has
        no warning: the bar is there before it has moved its colours (hud_slots_step(), src/main.c)."""
        own = nine(panel())[1]
        say(f"  {own} pixels of this picture are in the firmware's nine" + ("" if own else ": it cannot show the fault"))
        def icon(p):                    # the speaker or the sun, at the foot of the panel
            return [v if 64 <= v <= 72 else 0 for y in range(BAR[3] - 32, BAR[3]) for v in p[320 * y + BAR[0]:320 * y + BAR[2]]]

        def is_up(p):                   # not a picture between a paint and its bar, nor the bar before this one
            return nine(p, BAR)[0] > 1500 and sum(x != y for x, y in zip(icon(p), last)) > 40

        WATCH = [w for w in ("frames_rendered", "guest_insns_total", "x86_modey_presents", "x86_vga_modey_flips") if w in S]
        FLAGS = [w for w in ("fb_single", "slow_paint_skipping", "paint_defer_ms", "x86_hud_drawn", "fb_single_hold") if w in S]

        def game():
            """The title's own pixels on the panel, a few rows, and the core NOT halted: a halt of the
            whole picture's length leaves a slow title no time to draw another."""
            base = b.read_uint32(L1CFBAR)
            return b"".join(bytes(b.read_memory(base + 320 * y + 32, 288)) for y in range(30, 130, 10))

        def pictures(what, secs):
            """How many times the picture was another one in SECS, and what the core was at."""
            t, was, seen, longest, last_t = time.time(), game(), 0, 0., time.time()
            c0, flags = [rd(w) for w in WATCH], d.Counter()
            while time.time() - t < secs:
                now = game()
                flags[tuple(rd8(w) for w in FLAGS)] += 1
                if now != was:
                    seen += 1; longest = max(longest, time.time() - last_t); was, last_t = now, time.time()
            longest = max(longest, time.time() - last_t); took = time.time() - t
            print(f"    {what}: {seen} pictures in {took:.1f} s, the longest without one {longest:.1f} s; "
                  + " ".join(f"{w}+{(rd(w) - c & 0xffffffff) / took:.0f}/s" for w, c in zip(WATCH, c0))
                  + f"; {'/'.join(FLAGS)} {dict(flags.most_common(4))}", flush=True)
            return seen

        span = 4 if a.gwemu else 2
        moves = pictures("no key", span)
        last = [0] * 39 * 32
        for name, k in ("volume", "left"), ("brightness", "down"):
            for _ in range(4):          # a copy to the flash reads no buttons for 2-3 s
                b.write_uint32(d.KEYS, d.BIT["pause"] | d.BIT[k]); time.sleep(.5)
                pix = [p for p in (panel() for _ in range(5)) if is_up(p)]
                if pix:
                    break
                b.write_uint32(d.KEYS, 0); time.sleep(1.2)
            else:
                say(f"  the {name} bar: NO"); bad.append(name + " bar"); look("no-" + name)
                continue
            dots(f"the {name} bar", max(pix, key=lambda p: nine(p, BAR)[1]), BAR)
            look(name); last = icon(pix[-1])
            still = []         # PAUSE/SET stays down and the key goes on: Doom stood still (docs/08)
            other = {"left": "right", "down": "up"}[k]
            for i in range(4):          # a title that stands still leaves the bar, which moves under gwemu only: both ends are 0 here
                k = other if a.gwemu and not i & 1 else {"right": "left", "up": "down"}.get(k, k)
                b.write_uint32(d.KEYS, d.BIT["pause"]); time.sleep(.2)
                b.write_uint32(d.KEYS, d.BIT["pause"] | d.BIT[k])
                if not pictures(f"press {i + 2} of {name}", span):
                    still.append(i + 1)
            say(f"  four more presses of {name}, the game's picture stood still at: {still or 'none'}"
                if moves or a.gwemu else "  the picture does not move by itself: nothing to say of the presses")
            if still and (moves or a.gwemu):
                bad.append(f"frozen under the {name} bar")
            b.write_uint32(d.KEYS, 0)
            until("it is gone", lambda: not (rd8("x86_hud_drawn") if "x86_hud_drawn" in S else nine(panel(), BAR)[0] > 1500), 40 if a.gwemu else 12)
        look("no-bar")

    def moves(when, secs=6):
        """How many different pictures the title draws by itself, or to --move held half of the time. The
        frame counter is no witness: after the save that broke Prince of Persia (docs/08) the core went
        on painting, one still picture, and this tour said that it played on."""
        seen, t = set(), time.time()
        secs *= 3 if a.gwemu else 1
        while time.time() - t < secs:
            b.write_uint32(d.KEYS, d.BIT[a.move] if a.move and int((time.time() - t) * 2) & 1 else 0)
            base = b.read_uint32(L1CFBAR)
            seen.add(hash(b"".join(bytes(b.read_memory(base + 320 * y, 320)) for y in range(4, 236, 8))))
            if len(seen) > 12:
                break
        b.write_uint32(d.KEYS, 0)
        say(f"  {when}: {len(seen)}{'+' if len(seen) > 12 else ''} different pictures")
        return len(seen)

    def alive(when):
        if before > 3 and moves(when) < 3:
            bad.append("stands still " + when); look("still"); d.health(b, S)

    def settle(secs):
        """Wait, and for the end of a copy to the flash too: a first launch has one of half a minute, and
        no button is read in it. Its box is looked at once."""
        t, seen = time.time(), False
        copying = lambda: "ft_index" in S and not rd("ft_index")        # noqa: E731
        while time.time() - t < secs or copying() and time.time() - t < secs + 120:
            time.sleep(.3)
            if not seen and copying():
                pix = panel()
                seen = len(set(pix[320 * BOX[1] + BOX[0]:320 * BOX[1] + BOX[2]])) == 1
                if seen:
                    away = "x86_hud_drawn" in S and rd8("x86_hud_drawn") == 3
                    say(f"  a copy to the flash, and its box; the title's nine colours are {'away' if away else 'in their place'}")
                    if away:
                        dots("the box of a copy to the flash", pix, BOX)
                    look("flash")
        if time.time() - t > secs + 1:
            say(f"  the copy to the flash took it to {time.time() - t:.0f} s"); time.sleep(3)

    def well(lent):
        h = d.health(b, S)
        if "ft_index" not in S:
            return
        t = time.time()                 # a flash capture has it for its 2-3 s
        while bool(h["ft_index"]) == lent and time.time() - t < 8:
            time.sleep(1); h["ft_index"] = rd("ft_index")
        if bool(h["ft_index"]) == lent:
            say(f"  the flash index's reserve should {'be lent now' if lent else 'be held again'}")
            bad.append("reserve")

    def menu(downs, name):
        # The title may be in a flash capture (2-3 s) or in a burst of page faults, where
        # nobody reads the buttons: Doom's first minute on the console. Under gwemu one turn
        # of its loop can take longer than a press; and the firmware reads every letter of
        # its menu off the card, which there is a second or fifteen: while the title stands,
        # another press would only close what is on its way.
        for left in (2, 1, 0):
            press("pause", hold=1 if a.gwemu else .15)
            if until("PAUSE stops it, and its menu is up", menu_up, 40 if a.gwemu else 10, False):
                break
            if len(set(frames())) == 1 and until("the title stands, and the menu comes", menu_up, 60, False):
                break
            if not left:                    # the last of them
                bad.append("the menu")
            look("no-menu-yet", True); d.health(b, S)       # what it was at: the next press may bring it
            at = []
            for _ in range(20):
                b.halt(); at.append(core.where(b.read_register("pc") & ~1, (0, 0))); b.resume(); time.sleep(.05)
            say(f"  pictures {frames()}, launcher {launcher()}, the panel's nine {sum(64 <= v <= 72 for v in panel())}, "
                f"at {d.Counter(at).most_common(6)}")
        else:
            look("no-menu", True)
            return False
        time.sleep(1)
        press("up" if downs < 0 else "down", abs(downs))
        time.sleep(1); look(name, True)
        open(f"{RUN}/{a.title.replace(' ', '')}-{n[0]:02d}-{name}.pix", "wb").write(panel())    # its entries, as they are
        if "x86_hud_drawn" in S and rd8("x86_hud_drawn") != 3:
            say("  the menu is up, and the title's nine colours are not away"); bad.append("nine colours")
        return True

    def choose():
        """A, and wait for what it opens."""
        was = panel()
        press("a")
        until("another picture", lambda: panel() != was, 25)
        time.sleep(1)

    def single(what, count, gap):
        """Presses of TIME one by one, never twice: which ones the core saw, and the guest read."""
        seen, read = [], []
        for _ in range(count):
            s0, r0 = rd("input_scancodes"), rd("x86_kbd_port60_reads")
            press("time"); time.sleep(gap)
            seen.append(rd("input_scancodes") - s0); read.append(rd("x86_kbd_port60_reads") - r0)
        say(f"  {what}: {count} single presses, {sum(v > 0 for v in seen)} seen by the core, "
            f"{sum(v > 0 for v in read)} read by the title; scancodes {seen}, reads {read}")

    def copy_sound():
        """A copy to the flash asked for by hand, and what the audio DMA has to play all along: its buffer
        is outside the cache, so it is read as it is, the core not halted. A mark is left in it as the copy is asked for. At volume 0, the console's,
        all of it is zeros: there the halves written say when nobody fed it. --volume is gwemu's."""
        dma = lambda: b.read_memory(AUDIO, 4096)                # noqa: E731
        t0, log, c0, asked = time.time(), [], rd("x86_ft_captures"), 0
        key, s0 = 0, 0
        while time.time() - t0 < (40 if a.gwemu else 9):
            t = time.time() - t0
            if t > 1.5 and not asked:
                if a.gwemu:             # no title reads XMS enough there: 64 pages of it, called hot
                    b.write_memory(S["ft_hot"], bytes(max(v, 2) for v in b.read_memory(S["ft_hot"], 64)))
                b.write_memory(AUDIO, b"\x01\x00" * 2048)       # one step of the loudness: nobody hears it, and it shows here
                b.write_uint32(S["x86_ft_capture_req"], 1); asked = t
            raw = dma()
            v = [int.from_bytes(raw[i:i + 2], "little", signed=True) for i in range(0, len(raw), 2)]
            log.append((t, not rd("ft_index"), max(map(abs, v)), hash(bytes(raw)), rd("x86_audio_submits")))
            if key in (0, 1) and log[-1][1]:                    # a press of TIME that begins and ends inside the copy
                b.write_uint32(d.KEYS, 0 if key else d.BIT["time"]); key += 1; s0 = s0 if key == 2 else rd("input_scancodes")
            if asked and rd("x86_ft_captures") != c0 and t > asked + 4 and not log[-1][1]:
                break
        say(f"  volume {rd('x86_audio_volume')}, the loudest of the launch {rd('x86_audio_peak_max')}; a copy asked for: {rd('x86_ft_captures') - c0} made, result {rd('x86_ft_result'):#x}, {rd('x86_ft_capture_ms')} ms")
        b.write_uint32(d.KEYS, 0)
        if key == 2:
            say(f"  a press of TIME inside it: {rd('input_scancodes') - s0} scancodes of 2")
        was = None
        for t, copying, peak, h, sub in log:                    # one line a stretch of the same
            now = (copying, peak > 0, was and h == was[3])
            if was is None or now != was[:3]:
                print(f"    {t - asked:6.2f} s  {'COPYING' if copying else 'playing'}  loudest {peak:5d}  "
                      f"{'the same buffer again' if now[2] else 'a new one'}  halves {sub}", flush=True)
            was = (*now[:2], now[2], h)

    if a.presses:
        until("the core runs", lambda: rd("core_ready") == 1, a.limit)
        single("from the first moment", a.presses, .4)
    if not until("the title plays", plays, a.limit):
        look("no-start"); d.health(b, S)
        return dict(arm=label, bad=bad)
    if a.flips and not until(f"{a.flips} pictures drawn", lambda: a.flips <= rd("x86_vga_modey_flips") < 1 << 30, a.limit):
        look("no-picture"); d.health(b, S)
        return dict(arm=label, bad=bad)
    keys(a.press)
    settle(a.settle); look("before"); well(False)
    if a.presses:
        single("in play", a.presses, .4)
    if a.copy_sound:
        copy_sound()
    if not a.no_bars:
        bars()
    before = 0 if a.no_save else moves("before the save")
    if before <= 3 and not a.no_save:
        say("  the picture does not move by itself: this says nothing of a title that stands (--press, --move)")
    was, e0 = rd("x86_ss_saves"), rd("x86_ss_errors")   # a boot with nothing to resume counts one
    if a.no_save:
        if menu(-1, "menu"):
            press("a"); until("the launcher", launcher, 60)
    elif menu(0, "menu"):
        well(True)
        choose(); look("slots", True); d.health(b, S)
        for _ in range(4 if a.gwemu else 1):    # a slow PC: the list may not see a short press, and then nothing moves
            list_ = panel()
            press("a", hold=.6 if a.gwemu else .15)
            if until("the list answers", lambda: panel() != list_ or rd("x86_ss_saves") != was, 15, False):
                break
        if until("saved", lambda: rd("x86_ss_saves") != was, a.limit) and until("it plays on", plays, 60):
            look("saved"); well(False); alive("after the save")
            keys(a.then)
            time.sleep(a.play); look("later")
            if a.two and menu(0, "menu-2"):         # with one save Reload loads it and asks nothing
                choose(); c1 = rd("x86_ss_saves")
                press("down", hold=.6 if a.gwemu else .15); time.sleep(2); look("slots-2", True)
                press("a", hold=.6 if a.gwemu else .15)
                until("saved in the second slot", lambda: rd("x86_ss_saves") != c1, a.limit)
                if until("it plays on", plays, 60):
                    alive("after the second save")
                if "x86_thumbs_ms" in S:        # a load brings the image's own counters
                    say(f"  pictures made over: {rd('x86_thumbs_made')}, the last in {rd('x86_thumbs_ms')} ms")
                keys(a.then); time.sleep(a.play)
            if menu(2, "reload"):
                press("a")
                if a.two:
                    # THE LIST READS NO BUTTON WHILE IT DRAWS A PICTURE, and that time is the player's wait. It is
                    # taken without a halt: the list swaps buffers at every turn, so the panel's address stands
                    # still for as long as a picture takes. (Reading the panel in a loop left the CPU a tenth of
                    # the time and said 12 s on the console, 2026-12-26.)
                    def held(k, secs):
                        """k down until the list turned; the longest it stood still in SECS."""
                        t = last_ = time.time(); was, longest = b.read_uint32(L1CFBAR), 0.
                        b.write_uint32(d.KEYS, d.BIT[k])
                        while time.time() - t < secs:
                            if longest > .15 or time.time() - t > (4 if a.gwemu else .3):
                                b.write_uint32(d.KEYS, 0)
                            now = b.read_uint32(L1CFBAR)
                            if now != was:
                                longest = max(longest, time.time() - last_); was, last_ = now, time.time()
                        b.write_uint32(d.KEYS, 0)
                        return max(longest, time.time() - last_)
                    time.sleep(12 if a.gwemu else 4); look("list-in-game", True)
                    for i, k in enumerate(("up", "down", "up")):
                        say(f"  the list, {k}: it stood still for {held(k, 20 if a.gwemu else 5):.2f} s"); look(f"list-in-game-{i}-{k}", True)
                    l0, t = rd("frames_rendered"), time.time()
                    b.write_uint32(d.KEYS, d.BIT["a"])
                    while rd("frames_rendered") == l0 and time.time() - t < 40:
                        time.sleep(.05)
                    b.write_uint32(d.KEYS, 0)
                if not until("it plays on after the reload", plays, a.limit):
                    look("no-reload", True); d.health(b, S)
                else:
                    look("reloaded"); alive("after the reload"); time.sleep(a.play); look("goes-on"); well(False)
                    say("  " + "  ".join(f"{k.removeprefix('x86_')} {rd(k)}" for k in (
                        "x86_ss_saves", "x86_ss_loads", "x86_ss_refused", "x86_ss_errors", "x86_ss_nobig", "x86_thumbs_made", "x86_thumbs_ms") if k in S))
                    for i, what in enumerate(("save", "load") if "x86_ss_ms" in S else ()):
                        ms = [b.read_uint32(S["x86_ss_ms"] + 16 * i + 4 * k) for k in range(4)]
                        say(f"  the last {what}, ms: regions {ms[0]}, pagefile {ms[1]}, XMS {ms[2]}, rest {ms[3]}")
                    if rd("x86_ss_refused") or rd("x86_ss_errors") != e0:
                        bad.append("refused, or an error")
                    if menu(-1, "quit"):
                        press("a")
                        if until("the launcher", launcher, 60) and a.resume:
                            for k in ("core_ready", "frames_rendered", "x86_ss_loads"):
                                b.write_uint32(S[k], 0)
                            time.sleep(6)
                            if a.title.lower() > os.path.basename(a.any_rom).lower():
                                press("right"); time.sleep(3)       # the other title of this card comes first
                            def opens(k):       # the launcher may not see a short press either
                                for _ in range(4):
                                    p0 = panel(); press(k, hold=.4)
                                    if until(f"{k}: another picture", lambda: panel() != p0, 8, False):
                                        break
                                time.sleep(3)
                            look("list"); opens("a"); look("continue")
                            # One save goes straight on; "Delete save" lists it, with its picture. B leaves.
                            opens("down"); opens("down"); opens("a"); time.sleep(3); look("picture"); opens("b")
                            look("back")
                            opens("a")
                            look("again"); press("a", hold=.4)
                            if until("Continue plays on", lambda: plays() and rd("x86_ss_loads"), a.limit):
                                look("continued"); time.sleep(3); look("continued-on"); well(False)
                                if menu(-1, "quit"):
                                    press("a"); until("the launcher", launcher, 60)
    say("  THE TOUR", "FAILED: " + ", ".join(bad) if bad else "is right: now look at the pictures")
    return dict(arm=label, bad=bad)


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("title", help="NAME of /roms/dos/NAME.dos")
    p.add_argument("--core", required=True, help="dosat.bin and dosat/ in DIR or DIR/core, dos_core.elf in DIR")
    p.add_argument("--set", action="append", default=[], metavar="SECTION.KEY=VALUE", help="a line of its .dos")
    p.add_argument("--press", default="", help='"start,a": keys once it plays, before the wait')
    p.add_argument("--then", default="", help="keys after the save, for a picture that would not change by itself")
    p.add_argument("--flips", type=int, default=0,
                   help="first wait for N pictures of a Mode Y title: Doom's DOS screens are not it playing")
    p.add_argument("--settle", type=float, default=10, help="seconds of play before the save")
    p.add_argument("--play", type=float, default=8, help="seconds of play after the save, and after the reload")
    p.add_argument("--limit", type=float, default=180, help="longest wait for a start, a save or a load")
    p.add_argument("--continue", dest="resume", action="store_true",
                   help="gwemu: then A, A in the launcher. The title must be the first of its list")
    p.add_argument("--move", metavar="KEY", help="held now and then while it looks whether the title moves: before the save, after it, after the reload")
    p.add_argument("--two", action="store_true", help="save in two slots: Reload then shows its list, with the pictures")
    p.add_argument("--no-bars", action="store_true", help="straight to the menu")
    p.add_argument("--presses", type=int, default=0, metavar="N",
                   help="N single presses of TIME as the core starts and N more in play: how many arrive")
    p.add_argument("--volume", type=int, default=0, help="under gwemu; the console is always at 0")
    p.add_argument("--copy-sound", action="store_true", help="what the audio DMA plays while a copy to the flash is made")
    p.add_argument("--no-save", action="store_true", help="the bars and the menu, then Quit: for a title with slots of its owner's")
    p.add_argument("--leave-copies", action="store_true", help="see demo_ab.py")
    p.add_argument("--heap", help="see demo_ab.py")
    p.add_argument("--gwemu", action="store_true")
    p.add_argument("--card", help="gwemu: a card's files, with the title (read only)")
    fw = "references/game-and-watch-retro-go-sd/"
    p.add_argument("--firmware-dir", default=fw + "build", help="gwemu")
    p.add_argument("--content", default=fw + "sd_content", help="gwemu")
    p.add_argument("--any-rom", default=fw + "roms/test-card/roms/dos/ALLEYCAT.dos", help="gwemu")
    p.add_argument("--gw-file", type=lambda s: int(s, 0), default=0, metavar="OFFSET", help="gwemu: see demo_ab.py")
    a = p.parse_args()
    a.cmd = ""
    if a.heap:
        d.HEAP = tuple(int(x, 0) for x in a.heap.split(","))
    signal.signal(signal.SIGTERM, lambda *_: sys.exit("terminated"))
    os.makedirs(RUN, exist_ok=True); os.makedirs(d.RUN, exist_ok=True)
    for f in os.listdir(RUN):
        if f.startswith(a.title.replace(" ", "") + "-"):
            os.remove(os.path.join(RUN, f))
    arms, half = [("the menu's tour of " + a.title, d.Core(a.core), a.set, ())], False
    if a.gwemu:
        out = d.gwemu(a, arms, tour)
    else:
        if d.subprocess.run(["pgrep", "-a", "openocd"], capture_output=True, text=True).stdout.strip():
            sys.exit("the probe is in use: nothing done")
        if a.resume:
            sys.exit("--continue presses A on whatever the launcher stands on: not on the console")
        ok, pcs = d.in_menu()
        if not ok:
            sys.exit(f"the console is not in its launcher ({pcs}): nothing done")
        b, g = sd()
        try:
            had = slots(g, a.title)
        finally:
            release(b)
        if had and not a.no_save:
            sys.exit(f"{a.title} has saves ({had}): this would write over the first slot")
        time.sleep(8)
        try:
            out = d.console(a, arms, tour)
        finally:
            if not a.no_save:
                b, g = sd()
                try:
                    for n in slots(g, a.title):
                        if n.lower().endswith(".raw"):
                            thumb(d.card_read(g, "/data/dos/" + n), a.title)
                        g.sd_unlink("/data/dos/" + n)
                        if n.endswith("~"):     # what a save is called while it is being written
                            half = True; say(f"half a save was left: {n}")
                    say("its slots removed; left:", slots(g, a.title) or "none")
                finally:
                    release(b)
                time.sleep(8)
            say("in the launcher:", *d.in_menu())
    sys.exit(1 if not out or half or any(r["bad"] for r in out) else 0)


if __name__ == "__main__":
    main()
