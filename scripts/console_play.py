#!/usr/bin/env python3
"""Play a title on the REAL console from the PC, one step at a time, and look.

Tier 3 only -- this drives the device over the ST-Link and has no gwemu arm.
It exists because two things cannot be judged from counters: whether the
PICTURE is right, and what a title does once somebody actually plays it. A
draft of the lazy 0Dh read shadow passed tests/test_video.py and drew Keen 4's
masked tiles black; Dark Forces "loading for three minutes" was sitting at
"press any key"; Pinball Dreams 2 "at 55 fps" was the probe's own sampling.

    console_play.py save-config            # FIRST: keep the owner's /CONFIG
    console_play.py launch KEEN4.dos       # preselect, reset, wait for launch
    console_play.py step ELF out.png "1 press start; 4 hold left 2; 5 press a"
    console_play.py film ELF pre "0 hold up 3" --at 1,2,3  # capture DURING it
    console_play.py shot ELF out.png       # capture the panel, nothing else
    console_play.py type ELF "r" [out.png] # TYPE keys: "aZ1!{F1}{UP}{ENTER}"
    console_play.py watch ELF [-n 12] [-i 10]   # speed / pager / SD, sparsely
    console_play.py death ELF              # a stopped guest: CS:EIP, SS:SP, bytes
    console_play.py measure ELF TL out.png # counters across a played timeline
    console_play.py sweep ELF A.dsk B.dsk  # launch each, rate it, capture it
    console_play.py panel ELF out.png      # what the panel scans, game OR menu
    console_play.py status                 # /CONFIG vs the saved original, off.sav
    console_play.py boot ROM ELF [--follow N]  # time the launch, then the guest's start
    console_play.py offsav                 # copy /data/off.sav here, then remove it
    console_play.py restore-config         # LAST: put the owner's /CONFIG back

`measure` is the honest way to say "it plays at N fps": counters before and
after a timeline the tool itself plays (a .tl file, or `step`'s inline
events), so the rate is over input the title actually took -- a still table
measured "70 fps, no paging" while the ball was not moving. `sweep` is the
boot check across a library: it says a title REACHES its first screens, not
that it plays.

`panel` reads LTDC L1CFBAR and decodes what the panel is really scanning: an
L8 frame through the core's own palette (the 256-entry VGA one when a 256-colour
mode is up), or RGB565 when the CLUT is off, which is retro-go's launcher.
screenshot.py waits for the core to draw and cannot show the launcher; this
needs neither, never resets, and is how the single-framebuffer work found the
panel on the wrong buffer. The PALETTE is the core's, not the LTDC's (the CLUT
RAM cannot be read back), so a frame whose colours are wrong only on the panel
looks right here: judge colours by eye.

`offsav` exists because POWER pressed inside a game makes the firmware write
/data/off.sav, and every later launch then RESUMES it instead of starting the
title. It copies the file to build/run/console_play/off.sav.<timestamp> (never
overwriting an earlier copy -- the first version of this did, once) and removes
it only after the copy reads back identical. `status` and `offsav` start the
gnwmanager stub, which RESETS the console: run them from the launcher, not
under a game somebody is playing.

`step` attaches, replays the events (times in seconds from the attach; the
verbs are the timeline's own: press / hold KEY SECONDS), then captures what the
LTDC is scanning out with scripts/screenshot.py. Timeline `screenshot` events
do nothing on hardware, which is why the capture is a separate step. The
palette read is 256 entries: the default makes a 256-colour title look dark
grey.

WHY save-config / restore-config. `deploy_device.py --preselect` rewrites
/CONFIG and keeps ONE backup, which a second --preselect overwrites with a
preselecting copy. The owner's /CONFIG also changes whenever he plays. So the
session's first act is to save what is on the card NOW
(build/CONFIG.device-original, the previous one kept with a date), `launch`
re-points the tool's backup at it every time, and restore-config writes it
back and verifies it byte for byte.

`type` puts keys straight into the core's emulated keyboard queue
(scripts/common/keyboard.py), for what the buttons cannot press: Dark Forces'
iMUSE setup asks R/P and S/N, a game asks a name. {NAME} is a named key
(ENTER ESC TAB BKSP SPACE F1-F12 UP DOWN LEFT RIGHT HOME END PGUP PGDN INS
DEL); upper case and shifted symbols get Shift. It never resets; with out.png
it captures afterwards like `shot`. tests/test_keyboard_retrogo.py is its
gwemu proof.

`watch` samples few and far apart on purpose: every sample halts the CPU.
"""
import argparse
import datetime
import math
import os
import re
import shutil
import subprocess
import sys
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, ROOT)
from scripts.common.panel import reset_and_halt, restart         # noqa: E402

ORIG = os.path.join(ROOT, "build", "CONFIG.device-original")
BACKUP = os.path.join(ROOT, "build", "CONFIG.device-backup")
RUN = os.path.join(ROOT, "build", "run", "console_play")
FW = []     # ["--firmware-dir", DIR] when the checkout has no references/ build

WATCH = ("guest_uptime_ms,frames_rendered,guest_insns_total,io_block_us,"
         "x86_pg_evictions,x86_pg_fill_file,x86_pg_drop_same,x86_pg_frames_total,"
         "guest_ticks,guest_ticks_dropped,guest_tick_divisor,max_slice,"
         "x86_vga_planar_stores,x86_audio_blocks_missed,x86_video_mode_byte,"
         "guest_halted,x86_seam_overflow,x86_pg_io_errors,pgf_errors")


def py(*args, **kw):
    return subprocess.run([sys.executable, *args], cwd=ROOT, text=True, **kw)


def release(b, last=restart):
    """Leave the console running and the PROBE FREE: `last(b)` -- by default
    a reset and run, None for nothing -- then close the backend WHATEVER
    `last` did. gnwmanager's OpenOCDBackend.open() starts an openocd of its
    own and only close() stops it; skip it and the process outlives the
    script, holding the ST-Link. The next open() kills every openocd it finds
    (another session's too: never two probe users at once), which hid the
    leak in mid-session. It shows after a session's LAST command, and that
    is restore-config: it left one behind on 2026-12-18."""
    try:
        if last is not None:
            last(b)
    finally:
        b.close()


def sd():
    from gnwmanager.gnw import GnW
    from gnwmanager.ocdbackend.openocd_backend import OpenOCDBackend
    b = OpenOCDBackend()
    b.open()
    try:
        g = GnW(b)
        g.start_gnwmanager()
    except BaseException:
        release(b)
        raise
    return b, g


def reset():
    from gnwmanager.ocdbackend.openocd_backend import OpenOCDBackend
    b = OpenOCDBackend()
    b.open()
    release(b)


def cmd_save_config(_):
    b, g = sd()
    try:
        cur = g.sd_read_file("/CONFIG")
    finally:
        release(b)
    if os.path.exists(ORIG) and open(ORIG, "rb").read() != cur:
        stamp = datetime.datetime.now().strftime("%Y%m%d-%H%M%S")
        shutil.copy(ORIG, f"{ORIG}.bak-{stamp}")
    open(ORIG, "wb").write(cur)
    print(f"saved /CONFIG ({len(cur)} B) to {os.path.relpath(ORIG, ROOT)}")


def cmd_restore_config(_):
    if not os.path.exists(ORIG):
        sys.exit("no saved /CONFIG: run save-config at the start of the session")
    shutil.copy(ORIG, BACKUP)
    r = py("scripts/deploy_device.py", "--no-firmware", "--no-core",
           "--restore-config", capture_output=True)
    b, g = sd()
    try:
        ok = g.sd_read_file("/CONFIG") == open(ORIG, "rb").read()
    finally:
        release(b)
    print("restored and verified" if ok else "RESTORE FAILED:\n" + r.stdout[-400:])
    sys.exit(0 if ok else 1)


def cmd_launch(a):
    if not os.path.exists(ORIG):
        sys.exit("no saved /CONFIG: run save-config first")
    if not os.path.splitext(a.rom)[1]:
        # /CONFIG names the FILE: "PINFANT" preselected nothing, the launcher
        # stayed on whatever tab it was on, and the run silently measured the
        # menu. Seen 2026-11-30.
        # .dos: the folder core is what the console runs (a .dsk name on
        # that card preselects nothing; deploy_device.py now refuses it).
        a.rom += ".dos"
        print(f"no extension given: launching {a.rom}")
    r = py("scripts/deploy_device.py", "--no-firmware", "--no-core",
           "--preselect", a.rom,
           *(["--oc-level", str(a.oc)] if a.oc is not None else []),
           "--volume", str(a.volume),
           "--backlight", str(getattr(a, "backlight", 0)), capture_output=True)
    print("\n".join(l for l in r.stdout.splitlines()
                    if "preselect" in l or "rror" in l))
    # deploy_device.py just saved the card's /CONFIG -- as it was BEFORE this
    # preselect -- to BACKUP. If it differs from the saved original, KEEP IT,
    # timestamped, and say so; never decide whose it is. Guessing went wrong
    # both ways on 2026-12-01: overwriting lost the owner's newer /CONFIG (a
    # session that skipped save-config), and "adopt it when it names no ROM"
    # then adopted the /CONFIG retro-go itself rewrites after launching a game
    # (volume 7, the test's). With every pre-launch /CONFIG on disk, either
    # case is one copy away from being undone.
    if os.path.exists(BACKUP):
        cur = open(BACKUP, "rb").read()
        if cur != open(ORIG, "rb").read():
            stamp = datetime.datetime.now().strftime("%Y%m%d-%H%M%S")
            keep = f"{ORIG}.card-{stamp}"
            open(keep, "wb").write(cur)
            print(f"the card's /CONFIG differed from the saved original: kept "
                  f"it as {os.path.basename(keep)} (run save-config at the "
                  f"start of a session so the original is the owner's)")
    shutil.copy(ORIG, BACKUP)       # --restore-config must give back the owner's
    if getattr(a, "boot_elf", None):
        return
    reset()
    import time
    time.sleep(a.wait)


def cmd_boot(a):
    """Launch like `launch`, but time the boot from the reset: when the core
    says core_ready and when the guest runs its first instruction. Polls
    memory with the target RUNNING (no halts), except with --pc, which halts
    once per sample to name where the time goes."""
    import time
    a.boot_elf = a.elf
    if not os.path.exists(a.elf):
        sys.exit(f"{a.elf}: no such ELF")
    cmd_launch(a)
    nm = subprocess.run(["arm-none-eabi-nm", a.elf], capture_output=True,
                        text=True).stdout.split()
    addr = {nm[i + 2]: int(nm[i], 16) for i in range(0, len(nm) - 2)
            if nm[i + 2] in ("core_ready", "guest_insns_total",
                             "x86_dos_file_calls", "frames_rendered",
                             *[w for w in a.show.split(",") if w])}
    if "core_ready" not in addr or "guest_insns_total" not in addr:
        sys.exit(f"{a.elf}: no core_ready/guest_insns_total symbols")
    from gnwmanager.ocdbackend.openocd_backend import OpenOCDBackend
    b = OpenOCDBackend()
    b.open()
    try:
        reset_and_halt(b)
        for v in addr.values():      # RAM survives a reset: last run's values
            b.write_uint32(v, 0)
        b.resume()
        t0 = time.monotonic()
        ready = None
        last_pc = 0.0
        while time.monotonic() - t0 < a.timeout:
            t = time.monotonic() - t0
            r = b.read_uint32(addr["core_ready"])
            n = b.read_uint32(addr["guest_insns_total"])
            if r and ready is None:
                ready = t
                print(f"core_ready    at {t:5.2f} s")
            if n:
                print(f"first guest insns at {t:5.2f} s ({n})")
                break
            if a.pc and t - last_pc >= a.pc:
                last_pc = t
                b.halt()
                pc = b.read_register("pc")
                lr = b.read_register("lr")
                b.resume()
                print(f"  t {t:5.2f} s  pc {pc:#010x}  lr {lr:#010x}")
            time.sleep(0.05)
        else:
            print(f"no guest instruction in {a.timeout} s (core_ready {ready})")
        # --follow: the guest's own start (its file loading), sampled with
        # the target running: millions of instructions and INT 21h file calls.
        t_end = time.monotonic() + a.follow
        while time.monotonic() < t_end:
            time.sleep(0.5)
            t = time.monotonic() - t0
            v = {k: b.read_uint32(addr[k]) for k in addr if k != "core_ready"}
            where = ""
            if a.pc:
                b.halt()
                where = f"  pc {b.read_register('pc'):#010x} lr {b.read_register('lr'):#010x}"
                b.resume()
            print(f"  t {t:5.1f} s  insns {v['guest_insns_total'] / 1e6:7.1f}M"
                  f"  file calls {v.get('x86_dos_file_calls', 0):6d}"
                  f"  frames {v.get('frames_rendered', 0):5d}{where}"
                  + "".join(f"  {w} {v[w]}" for w in a.show.split(",") if w in v))
    finally:
        b.close()


def shot(elf, out):
    r = py("scripts/screenshot.py", "--target", "hardware", "--no-flash",
           "--core-elf", elf, "--wait", "0", "--clut-entries", "256",
           "--out", out, *FW, capture_output=True)
    if r.returncode:
        print("screenshot FAILED", (r.stdout + r.stderr)[-300:])


def cmd_shot(a):
    shot(a.elf, a.out)


def cmd_step(a):
    lines = [e.strip() for e in a.events.split(";") if e.strip()]
    end = 0.0
    for l in lines:
        p = l.split()
        end = max(end, float(p[0]) + (float(p[3]) if p[1] == "hold" else 0.3))
    os.makedirs(RUN, exist_ok=True)
    tl = os.path.join(RUN, f"step-{os.getpid()}.tl")
    try:
        with open(tl, "w") as fh:
            fh.write("\n".join(lines) + f"\n{end + 0.5:.1f} quit\n")
        r = py("scripts/probe.py", "--retrogo", "--target", "hardware",
               "--no-flash", "--elf", a.elf, *FW, "--timeline", tl,
               "--interval", "1", "--samples", str(int(math.ceil(end)) + 2),
               "--watch", "guest_halted,x86_seam_overflow,x86_pg_io_errors,"
                          "pgf_errors,x86_pg_evictions",
               capture_output=True)
        last = [l for l in r.stdout.splitlines() if "t+" in l][-1:]
        print(re.sub(r"PC=\S+ \S+ \S+\s+", "", last[0]).strip()
              if last else "NO SAMPLES " + (r.stdout + r.stderr)[-300:])
    finally:
        if os.path.exists(tl):
            os.remove(tl)
    shot(a.elf, a.out)


def cmd_watch(a):
    nm = subprocess.run(["arm-none-eabi-nm", a.elf], capture_output=True,
                        text=True).stdout.split()
    watch = ",".join(w for w in WATCH.split(",") if w in nm)
    r = py("scripts/probe.py", "--retrogo", "--target", "hardware", "--no-flash",
           "--elf", a.elf, *FW, "--interval", str(a.interval),
           "--samples", str(a.samples), "--watch", watch, capture_output=True)
    prev = None
    for l in r.stdout.splitlines():
        if not re.match(r"\s*t\+", l):
            continue
        d = {k: int(v) for k, v in re.findall(r"(\w+)=(-?\d+)", l)}
        if prev:
            s = (d["guest_uptime_ms"] - prev["guest_uptime_ms"]) / 1000 or 1

            def f(k):
                return (d.get(k, 0) - prev.get(k, 0)) / s
            print(f"t {d['guest_uptime_ms'] // 1000:4d}s  fps {f('frames_rendered'):4.1f}"
                  f"  insns/s {f('guest_insns_total') / 1e6:5.2f}M"
                  f"  SD {f('io_block_us') / 10000:4.1f}%"
                  f"  evict/s {f('x86_pg_evictions'):5.1f}"
                  f" (unwritten {f('x86_pg_drop_same'):5.1f})"
                  f"  ticks/s {f('guest_ticks'):5.0f} dropped {f('guest_ticks_dropped'):5.0f}"
                  f"  stores/s {f('x86_vga_planar_stores'):7.0f}"
                  f"  slice {d.get('max_slice', 0):6d}"
                  f"  mode {d.get('x86_video_mode_byte', 0):#x}"
                  f"  halted {d.get('guest_halted', 0)}")
        prev = d
    if prev is None:
        print("NO SAMPLES", (r.stdout + r.stderr)[-300:])


def cmd_type(a):
    from common.elf import get_symbols
    from common.keyboard import type_text
    from gnwmanager.ocdbackend.openocd_backend import OpenOCDBackend
    syms = get_symbols(a.elf)
    b = OpenOCDBackend()
    b.open()
    try:
        n = type_text(b, syms, a.text, gap=a.gap, hold=a.hold)
    finally:
        b.close()
    print(f"typed {n} key(s)")
    if a.out:
        time.sleep(a.settle)
        shot(a.elf, a.out)


def cmd_death(a):
    """Where a stopped guest stopped: the CPU's own CS:EIP / SS:SP (the cpu_*
    rows of probe_report.py) and the bytes there. R10 is stale once the
    interpreter has left, so `probe.py --reg r10` cannot answer this."""
    sys.path.insert(0, os.path.join(ROOT, "scripts"))
    import probe_report
    from common.elf import get_symbols
    from gnwmanager.ocdbackend.openocd_backend import OpenOCDBackend
    syms = get_symbols(a.elf)
    b = OpenOCDBackend()
    b.open()
    ctx = {}
    try:
        b.halt()
        for k in ("guest_exit_reason", "guest_halted"):
            ctx[k] = b.read_uint32(syms[k])
        probe_report._read_death_site(b, syms, ctx)
    finally:
        release(b, lambda b: b.resume())
    print("  ".join(f"{k}={v:#x}" for k, v in ctx.items()))
    lin = ctx.get("cpu_lin_eip")
    if lin is not None:
        r = py("scripts/probe.py", "--retrogo", "--target", "hardware",
               "--no-flash", "--elf", a.elf, *FW, "--interval", "1",
               "--samples", "1", "--guest", f"{max(lin - 32, 0):#x}:96=CSIP-32",
               capture_output=True)
        print("\n".join(l for l in r.stdout.splitlines() if "+00" in l or "CSIP" in l))

MEASURE = ("guest_uptime_ms,frames_rendered,guest_insns_total,x86_pg_evictions,"
           "guest_halted,x86_seam_overflow,x86_pg_io_errors,x86_video_mode_byte,"
           # the card and the pager, for a title that does not fit in RAM (Doom,
           # Dark Forces): printed as a second line when the build has them
           "io_block_us,x86_pg_frames_total,x86_pg_drop_same,x86_pg_wb_file,"
           "x86_pg_clean_pick,xms_bytes_read,xms_bytes_written,xms_us_read,"
           "xms_us_write,xms_us_seek")


def _sample(elf, watch):
    """One probe sample of `watch` (attach only, no reset) -> {name: int}."""
    # Only what this ELF has: one unknown name and probe.py prints no sample,
    # which is how an older build would measure as "NO SAMPLES".
    sys.path.insert(0, os.path.join(ROOT, "scripts"))
    from common.elf import get_symbols
    have = get_symbols(elf)
    if have:                # no nm on PATH: ask for everything, as before
        watch = ",".join(n for n in watch.split(",") if n in have)
    r = py("scripts/probe.py", "--retrogo", "--target", "hardware", "--no-flash",
           "--elf", elf, *FW, "--interval", "1", "--samples", "1",
           "--watch", watch, capture_output=True)
    rows = [l for l in r.stdout.splitlines() if re.match(r"\s*t\+", l)]
    return {k: int(v) for k, v in re.findall(r"(\w+)=(-?\d+)", rows[-1])} if rows else {}


def _rates(a, b):
    def d(k):
        return b.get(k, 0) - a.get(k, 0)
    dt = d("guest_uptime_ms") / 1000 or 1
    return (f"{dt:3.0f} s: {d('frames_rendered') / dt:5.1f} fps,"
            f" {d('guest_insns_total') / dt / 1e6:5.2f} M insns/s,"
            f" evictions {d('x86_pg_evictions')},"
            f" mode {b.get('x86_video_mode_byte', 0):#x}, halted {b.get('guest_halted', 0)},"
            f" seam refusals +{d('x86_seam_overflow')},"
            f" io errors {b.get('x86_pg_io_errors', 0)}"
            + _card_line(a, b, dt))


def _card_line(a, b, dt):
    """The second line of a measurement: where the card time went."""
    if "io_block_us" not in b:
        return ""
    def d(k):
        return b.get(k, 0) - a.get(k, 0)
    def per_kb(us, nbytes):
        return d(us) / 1000 / (d(nbytes) / 1024) if d(nbytes) else 0.0
    return (f"\n       card {d('io_block_us') / dt / 1e4:3.0f}% of the wall,"
            f" {b.get('x86_pg_frames_total', 0)} frames,"
            f" evictions/s {d('x86_pg_evictions') / dt:.0f}"
            f" (unchanged {d('x86_pg_drop_same') / dt:.0f},"
            f" written {d('x86_pg_wb_file') / dt:.0f},"
            f" clean-first {d('x86_pg_clean_pick') / dt:.0f}),"
            f" XMS read {d('xms_bytes_read') / dt / 1024:.0f} KB/s"
            f" at {per_kb('xms_us_read', 'xms_bytes_read'):.2f} ms/KB,"
            f" written {d('xms_bytes_written') / dt / 1024:.0f} KB/s"
            f" at {per_kb('xms_us_write', 'xms_bytes_written'):.2f} ms/KB,"
            f" seek {d('xms_us_seek') / dt / 1000:.0f} ms/s")


def _play_and_rate(elf, timeline):
    """Counters before and after the tool PLAYS `timeline` (a .tl file, or
    step's inline events) -> the rate line, or None when a sample failed."""
    if os.path.exists(timeline):
        tl, temp = timeline, None
        events = [l.split() for l in open(tl) if l.strip() and l[0] != "#"]
    else:                                   # step's inline form
        lines = [e.strip() for e in timeline.split(";") if e.strip()]
        events = [l.split() for l in lines]
        os.makedirs(RUN, exist_ok=True)
        temp = tl = os.path.join(RUN, f"measure-{os.getpid()}.tl")
    end = max(float(e[0]) + (float(e[3]) if e[1] == "hold" else 0.3)
              for e in events if e[1] != "quit")
    try:
        if temp:
            with open(temp, "w") as fh:
                fh.write("\n".join(" ".join(e) for e in events)
                         + f"\n{end + 0.5:.1f} quit\n")
        before = _sample(elf, MEASURE)
        py("scripts/probe.py", "--retrogo", "--target", "hardware", "--no-flash",
           "--elf", elf, *FW, "--timeline", tl, "--interval",
           str(int(math.ceil(end)) + 1), "--samples", "1",
           "--watch", "frames_rendered", capture_output=True)
        after = _sample(elf, MEASURE)
    finally:
        if temp and os.path.exists(temp):
            os.remove(temp)
    return _rates(before, after) if before and after else None


def cmd_measure(a):
    print(_play_and_rate(a.elf, a.timeline) or "NO SAMPLES")
    shot(a.elf, a.out)


def cmd_sweep(a):
    os.makedirs(a.outdir, exist_ok=True)
    for rom in a.roms:
        cmd_launch(argparse.Namespace(rom=rom, wait=a.wait, oc=0, volume=0))
        name = os.path.splitext(os.path.basename(rom))[0]
        if a.keys:
            # A title parked at "Press a key" (WOLF3D's memory screen) measures
            # as that screen: 60 fps and no paging, twice mistaken for the game
            # (2026-12-02/03). So the rate is taken over input the tool plays.
            line = _play_and_rate(a.elf, a.keys)
        else:
            first = _sample(a.elf, MEASURE)
            import time
            time.sleep(a.gap)
            second = _sample(a.elf, MEASURE)
            line = _rates(first, second) if first and second else None
        print(f"== {name:10s} " + (line or "NO SAMPLES (core not running?)"))
        shot(a.elf, os.path.join(a.outdir, name + ".png"))


# Entries 64..72 under the firmware's bars and menu: its first theme on a Zelda console, as gui.c packs them --
# ground, bands, text, rules, white, the panel's grey, an empty box, the battery's green, and one not seen in use.
# Under the menu the firmware darkens the title with the nearest colour of ALL the table: Doom's skin is the rules'
# brown there. With invented colours here, that was a face with green dots (2026-12-25).
MENU = (0x000000, 0x006100, 0xD68A29, 0x5A4110, 0xFFFFFF, 0x404040, 0x202020, 0x00FA00, 0xA000A0)


def _grab(b, syms, menu=False):
    """What the LTDC is scanning now -> (PIL image, one line about it). Halts
    the CPU for the read and lets it go again. The firmware's bars and menu are
    drawn in entries 64..72, whose colours cannot be read back: MENU's here, if
    `menu` says it is up or if the core has moved its own nine out of there
    (x86_hud_drawn). A pixel of the game left behind then shows as on the panel."""
    import struct
    from PIL import Image as PILImage
    L1CR, L1CFBAR, L1PFCR = 0x50001084, 0x500010AC, 0x50001094
    b.halt()
    try:
        cr, cfbar = b.read_uint32(L1CR), b.read_uint32(L1CFBAR)
        clut_on = b.read_uint32(L1PFCR) & 7 == 5    # L8. Not L1CR's CLUT bit: gwemu leaves it on in the launcher
        pal, src = None, "RGB565 (CLUT off: retro-go's launcher or menu)"
        if clut_on:
            # vga_clut256 is allocated once and STAYS allocated: in a mode that
            # is not 256-colour it is a stale (often all-zero) table the panel
            # does not scan, and using it painted Dark Forces' DOS/4GW text
            # screen solid black. Same rule as screenshot.py: only 12h/13h.
            p = b.read_uint32(syms["vga_clut256"]) if "vga_clut256" in syms else 0
            mode = (b.read_uint32(syms["x86_video_mode_byte"]) & 0xFF
                    if "x86_video_mode_byte" in syms else 0x13)
            if p and mode in (0x12, 0x13):
                pal, src = b.read_memory(p, 1024), f"core vga_clut256 (mode {mode:02X}h)"
            else:
                # The 32 entries the core hands lcd_set_clut(), and the
                # firmware's twins at 32+i (60%), which the overlay dims with.
                base = struct.unpack("<32I", bytes(b.read_memory(syms["core_clut"], 128)))
                dark = [(((c >> 16) & 255) * 60 // 100) << 16 | (((c >> 8) & 255) * 60 // 100) << 8
                        | ((c & 255) * 60 // 100) for c in base]
                pal = struct.pack("<64I", *base, *dark)
                src = f"core core_clut + darkened twins (mode {mode:02X}h)"
            if menu or ("x86_hud_drawn" in syms and b.read_memory(syms["x86_hud_drawn"], 1)[0] == 3):
                pal = bytes(pal[:256]) + struct.pack("<9I", *MENU) + bytes(pal[292:])
        pix = bytes(b.read_memory(cfbar, 320 * 240 * (1 if clut_on else 2)))
    finally:
        b.resume()
    img = PILImage.new("RGB", (320, 240))
    if clut_on:
        n = len(pal) // 4
        cl = struct.unpack(f"<{n}I", bytes(pal))
        img.putdata([((c >> 16) & 255, (c >> 8) & 255, c & 255)
                     for c in (cl[i] if i < n else 0 for i in pix)])
    else:
        px = struct.unpack("<76800H", pix)
        img.putdata([((v >> 11) << 3, ((v >> 5) & 63) << 2, (v & 31) << 3) for v in px])
    return img, f"L1CFBAR {cfbar:#010x}  L1CR {cr:#x}  palette: {src}"


def cmd_panel(a):
    sys.path.insert(0, os.path.join(ROOT, "scripts"))
    from common.elf import get_symbols
    from gnwmanager.ocdbackend.openocd_backend import OpenOCDBackend
    syms = get_symbols(a.elf)
    b = OpenOCDBackend()
    b.open()
    try:
        img, about = _grab(b, syms)
    finally:
        b.close()
    img.save(a.out)
    print(f"{about}  -> {a.out}")


def cmd_film(a):
    """Captures taken WHILE the events play: `step` looks only after the last
    release, and a craft that has to be held in the air has crashed by then.
    A capture stops the guest for 0.8 s, so every time here -- the events' and
    --at's -- is time the guest RAN: the clock stops with it. (Thirteen
    captures on the wall clock left a game one second of play in eleven.)"""
    sys.path.insert(0, os.path.join(ROOT, "scripts"))
    from common.elf import get_symbols
    from common.timeline import ShadowWordPlayer, mask_str, parse_text
    from gnwmanager.ocdbackend.openocd_backend import OpenOCDBackend
    events = parse_text("\n".join(e.strip() for e in a.events.split(";")))
    syms = get_symbols(a.elf)
    b = OpenOCDBackend()
    pad = ShadowWordPlayer(b, events, verbose=False)     # no I/O: b unopened
    todo = sorted([(t, 0, mask) for t, mask in pad.states]
                  + [(float(t), 1, None) for t in a.at.split(",")],
                  key=lambda e: e[:2])
    b.open()                    # after --at parsed: a bad one opens nothing
    try:
        pad._install_guard()            # a killed run must not leave one held
        held, n, t0 = 0, 0, time.time()
        for t, look, mask in todo:
            time.sleep(max(0.0, t0 + t - time.time()))
            if not look:
                pad._write(mask)
                held = mask
                continue
            n += 1
            began = time.time()
            img, _ = _grab(b, syms)
            img.save(f"{a.outprefix}_{n}.png")
            print(f"{n}: t {began - t0:.2f}s, held {mask_str(held)}")
            t0 += time.time() - began
    finally:
        release(b, lambda b: pad.stop())


def _card():
    b, g = sd()
    return b, g


def cmd_status(_):
    b, g = _card()
    try:
        cur = g.sd_read_file("/CONFIG")
        try:
            off = len(g.sd_read_file("/data/off.sav"))
        except Exception:
            off = None
    finally:
        release(b)
    pre = re.findall(rb"/roms/[\x20-\x7e]{3,}", cur)
    orig = open(ORIG, "rb").read() if os.path.exists(ORIG) else None
    print("/CONFIG", "== saved original" if cur == orig else
          ("DIFFERS from the saved original" if orig else "(no saved original)"),
          f"; preselects {pre[0].decode()}" if pre else "; preselects nothing")
    print("/data/off.sav", f"PRESENT ({off} B): the next launch RESUMES it"
          if off is not None else "absent")


def cmd_offsav(_):
    stamp = datetime.datetime.now().strftime("%Y%m%d-%H%M%S")
    os.makedirs(RUN, exist_ok=True)
    dest = os.path.join(RUN, f"off.sav.{stamp}")
    b, g = _card()
    try:
        try:
            data = g.sd_read_file("/data/off.sav")
        except Exception:
            print("/data/off.sav is absent: nothing to do")
            return
        with open(dest, "xb") as fh:            # "x": never overwrite a copy
            fh.write(data)
        if open(dest, "rb").read() != data:
            sys.exit(f"copy {dest} does not read back identical: NOT removing")
        g.sd_unlink("/data/off.sav")
    finally:
        release(b)
    print(f"copied {len(data)} B to {os.path.relpath(dest, ROOT)} and removed "
          f"/data/off.sav")


def cmd_savestate(a):
    """Time a save and a load of the running game's state ON THE CONSOLE,
    through the core's probe hook x86_ss_request (3 = save to
    /roms/dos/dosat_ss_test.sav, then load it 120 frames on): the same
    ss_save/ss_load as POWER's off.sav, with no sleep and no button to wake.
    Wall time from the PC, read every --interval s (each read is a short
    halt). The test file is removed afterwards."""
    from common.elf import get_symbols
    from gnwmanager.ocdbackend.openocd_backend import OpenOCDBackend
    syms = get_symbols(a.elf)
    names = ["x86_ss_saves", "x86_ss_loads", "x86_ss_errors", "frames_rendered"]
    b = OpenOCDBackend()
    b.open()
    try:
        def rd():
            return {n: b.read_uint32(syms[n]) for n in names}
        d0 = rd()
        b.write_uint32(syms["x86_ss_request"], 3)
        t0 = time.time()
        ts = tl = None
        while time.time() - t0 < a.timeout:
            time.sleep(a.interval)
            d = rd()
            if d["x86_ss_errors"] != d0["x86_ss_errors"]:
                print(f"ERROR: x86_ss_errors {d0['x86_ss_errors']} -> {d['x86_ss_errors']}")
                break
            if ts is None and d["x86_ss_saves"] != d0["x86_ss_saves"]:
                ts = time.time() - t0
                f_save = d["frames_rendered"]
                print(f"saved   after {ts:6.1f} s")
            if ts is not None and d["x86_ss_loads"] != d0["x86_ss_loads"]:
                tl = time.time() - t0 - ts
                print(f"loaded  {tl:6.1f} s after the save (120 frames of play"
                      f" between them, frame {f_save} -> {d['frames_rendered']})")
                break
        else:
            print(f"TIMEOUT after {a.timeout} s: {rd()}")
        time.sleep(3)
        f1 = rd()["frames_rendered"]
        time.sleep(3)
        print(f"frames after the load: {f1} -> {rd()['frames_rendered']} in 3 s")
        if "x86_ss_ms" in syms:          # the core's own split, ms
            for i, what in enumerate(("save", "load")):
                ms = [b.read_uint32(syms["x86_ss_ms"] + 16 * i + 4 * k)
                      for k in range(4)]
                print(f"{what}: regions {ms[0]} ms, pagefile {ms[1]} ms, "
                      f"XMS {ms[2]} ms, rest {ms[3]} ms (sum {sum(ms)} ms)")
            if "x86_ss_nobig" in syms:
                print(f"saves/loads without the 32 KB heap buffer: "
                      f"{b.read_uint32(syms['x86_ss_nobig'])}")
    finally:
        release(b, None)
    if a.shot:
        shot(a.elf, a.shot)              # the loaded game, before the card access below
    if not a.keep:
        # (reaching the card runs gnwmanager on the console: it RESTARTS after
        # this, and the preselected game launches afresh)
        b, g = _card()
        try:
            try:
                n = len(g.sd_read_file("/roms/dos/dosat_ss_test.sav"))
                g.sd_unlink("/roms/dos/dosat_ss_test.sav")
                print(f"test file ({n} B) removed")
            except Exception as e:
                print(f"test file not removed: {e}")
        finally:
            release(b)


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--firmware-dir", help="retro-go build directory, for a "
                    "checkout (a git worktree) that has no references/ of its own")
    sub = ap.add_subparsers(dest="cmd", required=True)
    sub.add_parser("save-config").set_defaults(fn=cmd_save_config)
    sub.add_parser("restore-config").set_defaults(fn=cmd_restore_config)
    p = sub.add_parser("launch")
    p.add_argument("rom")
    p.add_argument("--wait", type=float, default=16.0)
    p.add_argument("--oc", type=int, default=None,
                   help="overclock level; omitted, the owner's stays")
    p.add_argument("--volume", type=int, default=0,
                   help="launcher volume while testing, 0-9 (default 0: "
                        "silent -- the console sits on someone's desk and the "
                        "core mixes the same at any volume)")
    p.add_argument("--backlight", type=int, default=0,
                   help="launcher backlight while testing, 0-9 (default 0: "
                        "dimmest -- same reason as --volume; captures read "
                        "the core's frame, not the panel)")
    p.set_defaults(fn=cmd_launch)
    p = sub.add_parser("boot")
    p.add_argument("rom")
    p.add_argument("elf", help="the core's ELF, for core_ready/guest_insns_total")
    p.add_argument("--timeout", type=float, default=60)
    p.add_argument("--follow", type=float, default=0,
                   help="keep sampling the guest N s after it starts")
    p.add_argument("--show", default="",
                   help="more core counters to print while following, a,b,c")
    p.add_argument("--pc", type=float, default=0,
                   help="also halt every N s and print PC/LR (perturbs a little)")
    p.add_argument("--oc", type=int, default=None,
                   help="overclock level; omitted, the owner's stays")
    p.add_argument("--volume", type=int, default=0)
    p.add_argument("--backlight", type=int, default=0)
    p.set_defaults(fn=cmd_boot)
    p = sub.add_parser("shot")
    p.add_argument("elf")
    p.add_argument("out")
    p.set_defaults(fn=cmd_shot)
    p = sub.add_parser("step")
    p.add_argument("elf")
    p.add_argument("out")
    p.add_argument("events")
    p.set_defaults(fn=cmd_step)
    p = sub.add_parser("film")
    p.add_argument("elf")
    p.add_argument("outprefix", help="captures are OUTPREFIX_1.png, _2.png ...")
    p.add_argument("events", help="step's inline events")
    p.add_argument("--at", required=True,
                   help="seconds from the attach to capture at: 0.5,1,2")
    p.set_defaults(fn=cmd_film)
    p = sub.add_parser("type")
    p.add_argument("elf")
    p.add_argument("text", help='keys: "r", "PRUEBA{ENTER}", "{F1}{DOWN}"')
    p.add_argument("out", nargs="?", help="capture the panel afterwards")
    p.add_argument("--gap", type=float, default=0.15,
                   help="seconds between keys (default 0.15)")
    p.add_argument("--hold", type=float, default=0.3,
                   help="seconds each key is held down (default 0.3)")
    p.add_argument("--settle", type=float, default=1.0,
                   help="seconds before the capture (default 1)")
    p.set_defaults(fn=cmd_type)
    p = sub.add_parser("death")
    p.add_argument("elf")
    p.set_defaults(fn=cmd_death)
    p = sub.add_parser("measure")
    p.add_argument("elf")
    p.add_argument("timeline", help="a .tl file, or step's inline events")
    p.add_argument("out")
    p.set_defaults(fn=cmd_measure)
    p = sub.add_parser("sweep")
    p.add_argument("elf")
    p.add_argument("roms", nargs="+")
    p.add_argument("--wait", type=float, default=40.0,
                   help="seconds from launch to the first sample")
    p.add_argument("--gap", type=float, default=6.0,
                   help="seconds between the two samples a rate is taken over")
    p.add_argument("--outdir", default=os.path.join(RUN, "sweep"))
    p.add_argument("--keys", default="",
                   help="step's inline events, played after --wait on every "
                        "title; the rate is then taken over them instead of "
                        "over --gap (gets past \"press a key\" screens)")
    p.set_defaults(fn=cmd_sweep)
    p = sub.add_parser("panel")
    p.add_argument("elf")
    p.add_argument("out")
    p.set_defaults(fn=cmd_panel)
    sub.add_parser("status").set_defaults(fn=cmd_status)
    sub.add_parser("offsav").set_defaults(fn=cmd_offsav)
    p = sub.add_parser("savestate")
    p.add_argument("elf")
    p.add_argument("--interval", type=float, default=1.0)
    p.add_argument("--timeout", type=float, default=300)
    p.add_argument("--keep", action="store_true",
                   help="leave /roms/dos/dosat_ss_test.sav (and the console as it is)")
    p.add_argument("--shot", metavar="PNG", help="capture the game after the load")
    p.set_defaults(fn=cmd_savestate)
    p = sub.add_parser("watch")
    p.add_argument("elf")
    p.add_argument("-n", "--samples", type=int, default=7)
    p.add_argument("-i", "--interval", type=float, default=10.0)
    p.set_defaults(fn=cmd_watch)
    a = ap.parse_args()
    if a.firmware_dir:
        FW.extend(["--firmware-dir", os.path.abspath(a.firmware_dir)])
    a.fn(a)


if __name__ == "__main__":
    main()
