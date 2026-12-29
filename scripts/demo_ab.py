#!/usr/bin/env python3
"""Time the same stretch of a title's own recorded demo under several settings.

Doom, Doom II, Heretic and Hexen replay a demo with `-timedemo NAME`: every tic
drawn, no waiting for the clock, the same frames on every run. So the time
between frame A and frame B of it is the speed of the whole machine at real play
(monsters, effects, music), and the guest instructions per frame say whether two
runs did the same work. A walk with timed presses cannot give that: the faster
arm walks further.

    demo_ab.py DOOM --arm "core=build/rel" --arm "core=build/x cpu.jit=on" \\
        --arm "core=build/x cpu.jit=on cpu.jit_kb=96" --first 100 --last 500
    demo_ab.py DOOM2 --cmd "DOOM2 -timedemo demo1" --arm ...
    demo_ab.py DOOM --press "t:key[:hold],..." --secs 60 --cmd "" --arm ...
                                    # no demo: the title as its .dos starts it
    demo_ab.py "GABRIEL KNIGHT" --cmd "" --wiggle --settle 40 --secs 20 \
        --arm core=OLD --arm core=NEW --arm core=NEW
                                    # does it start? An arm is one start and says if
                                    # the guest stopped; --wiggle moves the mouse
    demo_ab.py DOOM --gwemu --card /run/media/me/SD --arm ...
                                    # tier 2: does the tool work. NEVER speed
    demo_ab.py --restore            # a run was cut: put the console back

An arm is `core=DIR` (dosat.bin and dosat/ in DIR or DIR/core, dos_core.elf in
DIR; an arm without one takes the arm's before it), any [section] keys of the
title's .dos, and `x86_NAME=N`: a word of the core, written as soon as it is up
(x86_pg_rule=0, the pager's old rule).

ON THE CONSOLE it refuses to start with the probe in use, or with the console
anywhere but in its launcher. It keeps what it found under build/run/demo_ab/
found (/CONFIG, the title's .dos and .ftd, a Power off's /data/off.sav, the core
and its modules), runs the arms with volume and backlight at 0, reads the counters and DWT_PCSR with the CPU
RUNNING (no halts inside the stretch), captures the picture after it, and
whatever happens puts everything back and reads it again. It writes no firmware
and touches no save of the game's or of retro-go's.

What it prints per arm: how long the title took to get to the stretch (its
start-up, the level's load) and the pages it read for it, frames/s, M guest
instructions/s, instructions per frame, host cycles per instruction outside the card, the card's share, what the
pager moved per 1,000 instructions, the translator's counters, and where the PC
was.
"""
import argparse
import shlex
import bisect
import json
import os
import re
import shutil
import signal
import struct
import subprocess
import sys
import time
from collections import Counter

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path[:0] = [ROOT, os.path.join(ROOT, "scripts")]
os.chdir(ROOT)
from common.elf import get_symbols                              # noqa: E402
from common.retrogo_config import build, patch, rom_path        # noqa: E402

RUN = os.environ.get("DEMO_AB_RUN", os.path.join(ROOT, "build/run/demo_ab"))     # two at a time under gwemu: a folder each
FOUND = os.path.join(RUN, "found")
KEYS = 0x30001FF4                       # the firmware's remote input word
OFF = "/data/off.sav"                   # with it there, a launch RESUMES it: out of the way for the runs
BIT = dict(up=1, down=2, left=4, right=8, a=16, b=32, start=64, select=128,
           pause=256, game=512, time=1024)
PCSR = 0xE000101C
CODE_K = 2248                           # x86_offsets.inc, CPU_CODE_K
ZERO = ("core_ready", "x86_vga_modey_flips", "guest_insns_total", "guest_uptime_ms",
        "frames_rendered", "guest_halted")
CNT = ZERO[1:] + (
    "io_block_us", "xms_us_read", "xms_us_write", "pgf_us_read", "pgf_us_write",
    "ft_us_read", "hostfs_us", "x86_pg_evictions", "x86_pg_faults_r", "x86_pg_frames_total",
    "x86_pg_fill_file", "x86_ft_reads", "x86_pg_wb_file", "x86_pg_direct_reads", "x86_pg_looks",
    "x86_jit_on", "x86_jit_total", "x86_jit_flushes", "x86_jit_drops", "x86_jit_bytes",
    "x86_jit_blocks", "x86_jit_heat", "x86_jit_slow_n", "x86_jit_rolls", "x86_jit_roll_ins", "x86_seam_overflow", "x86_disk_cache_bytes",
    "x86_audio_submits", "x86_audio_blocks_missed", "x86_run_cuts", "x86_ft_captures", "x86_paint_defers", "x86_swap_frees")
STOP = 20           # audio halves missed between two looks: a third of a second, a stop (a flash capture), not a hiccup
# Read once, at the end of an arm or where the guest stopped: is it healthy?
SAYS = ("guest_halted", "x86_mouse_ev_raised", "x86_mouse_ev_done", "x86_ft_captures", "x86_ft_result",
        "x86_ft_pages", "x86_ahb_free", "ft_index", "x86_disk_cache_bytes", "x86_audio_submits",
        "x86_audio_blocks_missed", "x86_seam_overflow", "x86_paint_defers", "x86_swap_frees")


def say(*a):
    print(time.strftime("%H:%M:%S"), *a, flush=True)


class Core:
    def __init__(self, d):
        self.dir = d
        self.bin = next((p for p in (f"{d}/dosat.bin", f"{d}/core/dosat.bin") if os.path.exists(p)), None)
        elf = f"{d}/dos_core.elf"
        if not self.bin or not os.path.exists(elf):
            sys.exit(f"{d}: no dosat.bin, or no dos_core.elf")
        self.mods = os.path.join(os.path.dirname(self.bin), "dosat")
        self.S = get_symbols(elf)
        nm = (q.split() for q in subprocess.run(["arm-none-eabi-nm", elf], capture_output=True, text=True).stdout.splitlines())
        code = {q[2] for q in nm if len(q) == 3 and q[1] in "tTwW"}     # not the structs' offsets: 'a', and as low as the ITCM
        t = sorted((v & ~1, k) for k, v in self.S.items() if k in code and not k.startswith(("$", "__")))
        self.addr, self.name = [x[0] for x in t], [x[1] for x in t]

    def files(self):
        out = {"/cores/dosat.bin": self.bin}
        for m in sorted(os.listdir(self.mods)):
            out["/cores/dosat/" + m] = os.path.join(self.mods, m)
        return out

    def where(self, pc, code):
        if code[0] <= pc < code[0] + code[1]:
            return "translated code"
        if pc >= 0x08000000 and pc < 0x24000000 or pc >= 0x90000000:
            return "firmware"
        i = bisect.bisect_right(self.addr, pc) - 1
        return self.name[i] if i >= 0 else hex(pc)


def entry(text, sets, cmd):
    """The title's .dos with some keys changed, and another command to start."""
    for s in sets:
        k, v = s.split("=", 1)
        sec, key = k.split(".")
        text = re.sub(rf"(?mi)^{re.escape(key)}\s*=.*\n", "", text)
        if re.search(rf"(?mi)^\[{sec}\]", text):
            text = re.sub(rf"(?mi)^\[{sec}\].*\n", lambda m: m.group(0) + f"{key} = {v}\n", text, count=1)
        else:
            text += f"\n[{sec}]\n{key} = {v}\n"
    if cmd:
        text = re.sub(r"(?ms)^\[autoexec\].*", "", text) + "\n[autoexec]\n" + cmd.replace(";", "\n") + "\n"
    return text


def counters(b, S):
    return {k: b.read_uint32(S[k]) for k in CNT if k in S}


HEAP = None     # --heap: (address of the heap's end, of its free list) in the console's firmware


def health(b, S):
    """The words that say whether the core is well, or what it was doing when it stopped."""
    r = {k: b.read_uint32(S[k]) for k in SAYS if k in S}
    say("  health " + "  ".join(f"{k.removeprefix('x86_')} {v if v < 65536 and k != 'ft_index' else hex(v)}"
                                for k, v in r.items()))
    if HEAP:
        b.halt()                        # the firmware's malloc: what is above its end, and the list of freed pieces
        try:
            brk, q, holes = b.read_uint32(HEAP[0]), b.read_uint32(HEAP[1]), []
            while 0x30000000 <= q < 0x3001E000 and len(holes) < 200:
                holes.append(b.read_uint32(q)); q = b.read_uint32(q + 4)
            took = [k for k in ("hf", "pgf_fp", "xms_fp", "cd_fp", "sb_ring", "sb_dac_buf", "spk_lv_buf", "ega_vt_ext")
                    if k in S and b.read_uint32(S[k])]
        finally:
            b.resume()
        r["heap_top"], r["heap_holes"] = 0x3001E000 - brk, sorted(holes, reverse=True)
        say(f"  heap: {r['heap_top']} B at the end, freed pieces {r['heap_holes'][:8]}; taken: {' '.join(took)}")
    return r


def snapshot(b, S):
    """Every resident page of the guest, {page: bytes}, of one moment: the CPU is halted for it."""
    b.halt()
    try:
        fold = struct.unpack("<4096I", bytes(b.read_memory(b.read_uint32(S["guest_page_table_ptr"]), 16384)))
        frame = bytes(b.read_memory(b.read_uint32(S["pg_frame"]), 4096))
        ext = [struct.unpack("<3I", bytes(b.read_memory(S["extents"] + 12 * i, 12)))
               for i in range(b.read_uint32(S["extent_count"]))]
        out = {}
        for pg in range(4096):
            host = (pg * 4096 + fold[pg]) & 0xFFFFFFFF
            if fold[pg] >> 31:          # aged or watched: the frame still has the bytes
                host = next((e + (frame[pg] - f) * 4104 for e, f, n in ext if f <= frame[pg] < f + n), 0)
            if frame[pg] != 0xFF and host:
                out[pg] = bytes(b.read_memory(host, 4096))
        return out
    finally:
        b.resume()


def find_tic(b, S, gap=8.0):
    """The guest's words that go up by the same small step between three looks: a
    title in singletics (-timedemo) has several that count its frames, a timer's go up
    by another. -> [(steps, [(linear address, value)...])], the largest families first."""
    looks = []
    for i in range(3):
        looks.append(snapshot(b, S))
        if i < 2:
            time.sleep(gap)
    fam = {}
    for pg in set(looks[0]) & set(looks[1]) & set(looks[2]):
        for i, (x, y, z) in enumerate(zip(*(struct.unpack("<1024I", q[pg]) for q in looks))):
            if x < y < z < 20000:
                fam.setdefault((y - x, z - y), []).append((pg * 4096 + 4 * i, z))
    best = sorted(fam.items(), key=lambda kv: -len(kv[1]))[:12]
    for d, w in best:
        say(f"  steps {d}: " + "  ".join(f"{a:#x}={v}" for a, v in w[:10]) + (f"  and {len(w) - 10} more" if len(w) > 10 else ""))
    return best


def guest(b, S, lin, n):
    """n bytes of the guest at lin, or 0xFF while the core has not laid its memory out."""
    from common.probe import guest_read
    pt = b.read_uint32(S["guest_page_table_ptr"])
    k = b.read_uint32(pt + 4 * (lin >> 12)) if 0x20000000 <= pt < 0x30000000 else 0
    host = (lin + k) & 0xFFFFFFFF
    if not (k >> 31 or 0x20000000 <= host < 0x30020000):
        return b"\xff" * n
    return bytes(guest_read(b, S, lin, n))


def frame_counter(b, S, a):
    """A function that says how many frames the title has drawn: Mode Y's flips, or with
    --tic the guest's own word. The word is read with the CPU running, so a look can fall
    on a page that is just being changed: it counts once it has gone up three times by
    small steps, and a value that does not follow is left out (eight in a row: start again)."""
    tic, last, ups, bad = getattr(a, "tic", 0), None, 0, 0
    if not tic:
        return lambda: b.read_uint32(S["x86_vga_modey_flips"])

    def look():
        nonlocal last, ups, bad
        v = struct.unpack("<I", guest(b, S, tic, 4))[0]
        if last is not None and last <= v < last + 40:
            ups, bad = ups + (v > last), 0
        elif ups >= 3 and bad < 8:
            bad += 1
            return last
        else:
            ups = bad = 0
        last = v
        return v if ups >= 3 else 0
    return look


def guest_pc(b, S):
    """Where the guest is, linear: R10 is the host pointer of its next byte (cpu_exec.S). The CPU is
    halted for it. None in C that has R10 for something else, or in an interrupt."""
    b.halt()
    try:
        r10, k = b.read_register("r10"), b.read_uint32(b.read_uint32(S["cpu_state_ptr"]) + CODE_K)
    finally:
        b.resume()
    lin = (r10 - k) & 0xFFFFFFFF
    return lin if 0x400 <= lin < 0x1000000 else None


class Trace:
    """--trace: a line a second of the stretch, and where the guest was (a halt every --eips-th of one)."""
    WHAT = ("x86_vga_modey_flips", "frames_rendered", "guest_insns_total", "frame_overruns",
            "guest_slice_overruns", "guest_insn_deficit", "x86_audio_blocks_missed", "guest_uptime_ms")

    def __init__(self, b, S, rate):
        self.b, self.S, self.gap, self.eips, self.next, self.lines = b, S, 1 / rate if rate else 0, Counter(), 0, []
        self.what = [w for w in self.WHAT if w in S]
        self.was, self.t = self.look(), time.monotonic()

    def look(self):
        return [self.b.read_uint32(self.S[w]) for w in self.what]

    def step(self, t):
        now = time.monotonic()
        if self.gap and now >= self.next:
            self.next = now + self.gap
            lin = guest_pc(self.b, self.S)
            if lin:
                self.eips[lin] += 1
        if now - self.t >= 1:
            v = self.look()
            d = dict(zip(self.what, ((x - y) & 0xFFFFFFFF for x, y in zip(v, self.was))))
            s = d.pop("guest_uptime_ms") / 1000 or 1
            self.lines.append((round(t, 1), {k: round(x / s, 1) for k, x in d.items()}))
            self.was, self.t = v, now

    def done(self):
        for t, d in self.lines:
            print(f"     {t:6.1f} s  pictures {d['x86_vga_modey_flips']:5.1f}  turns {d['frames_rendered']:5.1f}  "
                  f"{d['guest_insns_total'] / 1e6:5.2f} M/s  late {d.get('frame_overruns', 0):4.1f}  cut {d.get('guest_slice_overruns', 0):4.1f}  "
                  f"owed {d.get('guest_insn_deficit', 0):8.0f}  sound lost {d.get('x86_audio_blocks_missed', 0):4.1f}", flush=True)
        n, top = sum(self.eips.values()), Counter()
        for lin, c in self.eips.items():
            top[lin & ~63] += c
        code = {}
        for lin, c in top.most_common(12):
            try:
                code[hex(lin)] = guest(self.b, self.S, lin - 64, 192).hex()     # its bytes stay on this PC
            except Exception:           # noqa: BLE001 -- the page has gone
                pass
        say(f"  where the guest was ({n} looks), by 64 bytes: " + "  ".join(f"{a:#x} {100 * c / (n or 1):.0f}%" for a, c in top.most_common(14)))
        return dict(lines=self.lines, eips={hex(k): v for k, v in self.eips.items()}, code=code)


def play(b, core, a, png, pokes=()):
    """The core has just been (re)started, its counters at zero: wait for the
    stretch, sample it, and take its picture. -> (first, last, PCs) or None."""
    S, t0, first, pcs = core.S, time.monotonic(), None, Counter()
    presses = sorted((float(q.split(":")[0]), q.split(":")[1], float(q.split(":")[2]) if q.count(":") > 1 else .3)
                     for q in a.press.split(",") if q)
    side = "right"
    code, flips, missed, jumps = (0, 0), 0, 0, []
    drawn = frame_counter(b, S, a)
    text, _, answer = getattr(a, "at_text", "").rpartition(":")
    # --icount: the seconds are the guest's own (it runs at a speed of its own against ours), the limit stays ours
    clock = (lambda: b.read_uint32(S["guest_uptime_ms"]) / 1000) if a.icount is not None else (lambda: time.monotonic() - t0)
    while True:
        t = clock()
        if pokes and b.read_uint32(S["core_ready"]) == 1:
            for k, v in pokes:
                b.write_uint32(S[k], v)
            pokes = ()
        if time.monotonic() - t0 > a.limit:
            say(f"  TIME OUT: {flips} frames after {t:.0f} s")
            health(b, S); shot(b, S, png)
            return None
        if presses and t >= presses[0][0]:
            _, k, h = presses.pop(0)
            b.write_uint32(KEYS, BIT[k])
            while clock() < t + h:
                time.sleep(.02)
            b.write_uint32(KEYS, 0)
            continue
        up = b.read_uint32(S["core_ready"]) == 1
        if up and b.read_uint32(S["guest_halted"]):
            say(f"  THE GUEST STOPPED after {t:.0f} s")
            health(b, S); shot(b, S, png)
            return None
        if up and a.wiggle:
            b.write_uint32(KEYS, BIT[side]); time.sleep(.4); b.write_uint32(KEYS, 0)
            side = "left" if side == "right" else "right"
        if up and text:
            if text.encode() in guest(b, S, 0xB8000, 4000)[::2]:
                time.sleep(1)
                b.write_uint32(KEYS, BIT[answer]); time.sleep(.3); b.write_uint32(KEYS, 0)
                say(f"  '{text}' answered after {t:.0f} s"); text = ""
        flips = drawn() if up else 0
        by_time = a.secs and t >= a.settle
        if up and getattr(a, "find_tic", False) and t >= a.settle:
            find_tic(b, S); shot(b, S, png)
            return None
        if first is None:
            if flips < 1 << 30 and (by_time if a.secs else flips >= a.first):
                first = counters(b, S); tf = t
                first["x86_vga_modey_flips"] = flips
                missed = first["x86_audio_blocks_missed"]
                if "jit_code" in S:
                    base = b.read_uint32(S["jit_code"])     # 0 = off. Its memory: [cpu] jit_kb, or the AHB block
                    code = (base, base and (b.read_uint32(S["jit_bytes"]) or b.read_uint32(S["x86_disk_cache_bytes"])))
                say(f"  stretch starts after {t:.0f} s")
                tr = Trace(b, S, a.eips) if getattr(a, "trace", False) else None
            else:
                time.sleep(.25)
            continue
        now = b.read_uint32(S["x86_audio_blocks_missed"])
        if now != missed:
            jumps.append(now - missed); missed = now
        if (t >= tf + a.secs) if a.secs else (flips >= a.last):
            last = counters(b, S)
            last["x86_vga_modey_flips"] = flips
            break
        if tr:
            tr.step(t)
        for _ in range(a.pcs):
            pc = b.read_uint32(PCSR)
            if pc not in (0, 0xFFFFFFFF):
                pcs[pc & ~1] += 1
        if not a.pcs:
            time.sleep(.1)
    b.write_uint32(KEYS, 0)
    if tr:
        name = re.sub(r"\W+", "_", os.path.splitext(png)[0].rsplit("/", 1)[-1])
        json.dump(tr.done(), open(os.path.join(RUN, name + "-trace.json"), "w"))
    by, fw = Counter(), Counter()
    for pc, n in pcs.items():
        w = core.where(pc, code)
        by[w] += n
        if w == "firmware":
            fw[pc & ~31] += n
    last["fw"] = {hex(k): round(100 * n / sum(pcs.values()), 2) for k, n in fw.most_common(12)}
    last["health"] = health(b, S)
    last["mhz"] = b.read_uint32(S["x86_disk_cycles_per_us"])   # as the core measured it: `cpu.overclock` changes it
    last["jumps"] = jumps
    shot(b, S, png)
    return first, last, by


def shot(b, S, png):
    from console_play import _grab
    try:
        im, about = _grab(b, S)
        im.save(png)
        say("  picture", os.path.relpath(png, ROOT), "|", about)
    except Exception as x:              # noqa: BLE001 -- a picture never costs the restore
        say("  NO PICTURE", type(x).__name__, x)


def report(label, first, last, by):
    well, jumps, fw = last.pop("health"), last.pop("jumps"), last.pop("fw")
    d = {k: (last[k] - first[k]) & 0xFFFFFFFF for k in first}
    w = d["guest_uptime_ms"] / 1000 or 1
    card = sum(d.get(k, 0) for k in ("xms_us_read", "xms_us_write", "pgf_us_read", "pgf_us_write",
                                     "ft_us_read", "hostfs_us")) / 1e6
    f, n = d["x86_vga_modey_flips"] or 1, d["guest_insns_total"] or 1
    r = dict(arm=label, secs=round(w, 1), fps=round(f / w, 2), mips=round(n / w / 1e6, 3),
             mhz=last["mhz"], kinsn_frame=round(n / f / 1000, 1), cyc_insn=round((w - card) * last["mhz"] * 1e6 / n, 1),
             card_pct=round(100 * card / w, 1), evictions_s=round(d.get("x86_pg_evictions", 0) / w),
             start_s=round(first["guest_uptime_ms"] / 1000, 1), start_pages=first.get("x86_pg_fill_file"),
             frames=last.get("x86_pg_frames_total"),
             jit={k[8:]: (last if k[8:] in ("on", "bytes", "blocks", "heat") else d)[k] for k in last if k.startswith("x86_jit_")},
             health=well)
    k = 1000 / n
    r["pages"] = pg = dict(
        flash=round(d.get("x86_ft_reads", 0) * k, 3), in_place=round(d.get("x86_pg_direct_reads", 0) * k, 1),
        card=round((d.get("x86_pg_fill_file", 0) - d.get("x86_ft_reads", 0)) * k, 3),
        written=round(d.get("x86_pg_wb_file", 0) * k, 4))
    say(f"  == {label}\n     the stretch began {r['start_s']} s after the title, {r['start_pages']} pages read by then"
        f"\n     {r['fps']} frames/s   {r['mips']} M insns/s   {r['kinsn_frame']} k insns/frame   "
        f"{r['cyc_insn']} cycles/insn outside the card at {r['mhz']} MHz   card {r['card_pct']} %   evictions/s {r['evictions_s']}   "
        f"{r['frames']} guest pages   ({r['secs']} s)\n     translator {r['jit']}")
    say(f"  pages per 1,000 instructions: copied from the flash {pg['flash']}, read from the card {pg['card']}, "
        f"written to it {pg['written']}; read in place {pg['in_place']}; {d.get('x86_pg_looks', 0)} looks")
    stops = [j for j in jumps if j >= STOP]
    r["sound"] = dict(played=d["x86_audio_submits"], twice=sum(jumps) - sum(stops), stops=stops)
    if "x86_run_cuts" in d:             # page faults that ended a run because the sound was due (docs/09 section 12)
        r["sound"]["cuts"] = d["x86_run_cuts"]
    say(f"  sound: {r['sound']['twice']} halves of {r['sound']['played']} played twice ({r['sound']['twice'] / w:.2f} a second)"
        f", and {len(stops)} stops of {[round(j / 60, 1) for j in stops]} s; {d['x86_ft_captures']} flash captures; "
        f"{r['sound'].get('cuts', 'no')} runs ended for it")
    tot = sum(by.values())
    if tot:
        r["pc"] = {k: round(100 * v / tot, 2) for k, v in by.most_common(60)}
        say(f"  where the PC was ({tot} samples): " + "  ".join(f"{k} {v}" for k, v in list(r["pc"].items())[:24]))
        r["firmware"] = fw          # by 32 bytes: a wait is one or two addresses, the card's driver many
        say("  inside the firmware, % by address: " + "  ".join(f"{k} {v}" for k, v in fw.items())
            + f"   ({d.get('x86_paint_defers', 0) + d.get('x86_swap_frees', 0)} waits for the panel given to the guest)")
    return r


def measure(b, core, a, label, png, pokes):
    r = play(b, core, a, png, pokes)
    return report(label, *r) if r else dict(arm=label, failed=True)


# --- the console -------------------------------------------------------------
def probe():
    from gnwmanager.ocdbackend.openocd_backend import OpenOCDBackend
    b = OpenOCDBackend()
    b.open()
    return b


def in_menu():
    from console_play import release
    b, pcs = probe(), []
    try:
        for _ in range(6):
            b.halt(); pcs.append(b.read_register("pc")); b.resume(); time.sleep(.4)
    finally:
        release(b, None)
    return all(0x08000000 <= p < 0x08200000 for p in pcs), " ".join(map(hex, pcs))


def card_read(g, path):
    try:
        return bytes(g.sd_read_file(path))
    except Exception:                   # noqa: BLE001 -- not there
        for c in g.contexts:            # a failed read leaves its slot taken, and the next write waits 120 s for it
            g.write_uint32(c["ready"], 0)
        return None


def keep(title, leave_copies=False):
    """What is on the card now, into FOUND. Never over an earlier copy. leave_copies: not the title's list
    of flash copies, which then stays as the run leaves it (its owner's next start has no copy to wait for)."""
    from console_play import release, sd
    if os.path.exists(FOUND):
        sys.exit(f"{FOUND} is there: a run was cut. demo_ab.py --restore first")
    b, g = sd()
    try:
        what = ["/CONFIG", f"/roms/dos/{title}.dos", f"/data/dos/dosat/{title}.ftd", OFF, "/cores/dosat.bin"]
        what += ["/cores/dosat/" + n.strip().rstrip("/") for n in g.sd_list_dir("/cores/dosat").splitlines()
                 if n.strip().upper().endswith(".BIN")]
        got = {p: card_read(g, p) for p in what}
    finally:
        release(b)
    if leave_copies:
        got[f"/data/dos/dosat/{title}.ftd"] = None
    if not got["/CONFIG"] or not got[f"/roms/dos/{title}.dos"] or not got["/cores/dosat.bin"]:
        sys.exit("could not read /CONFIG, the title's .dos or the core: nothing changed")
    os.makedirs(FOUND)
    for i, (p, v) in enumerate(got.items()):
        if v is not None:
            open(f"{FOUND}/{i}", "wb").write(v)
    json.dump({p: (i if v is not None else None) for i, (p, v) in enumerate(got.items())},
              open(f"{FOUND}/index.json", "w"))
    say("kept as found:", ", ".join(f"{p} {len(v)}" for p, v in got.items() if v is not None))
    return got


def ids_kept(want, now):
    """The list of flash copies as found, with the next id the runs reached. An id is never to be given
    twice: the firmware's index then holds two copies under one key and answers with the older (Hexen
    started cold launch after launch on the console, 2026-12-28, because this put the old id back)."""
    if not now or len(now) < 8 or len(want) < 8 or now[:4] != want[:4]:
        return want
    return want[:4] + struct.pack("<I", max(struct.unpack_from("<I", want, 4)[0],
                                            struct.unpack_from("<I", now, 4)[0])) + want[8:]


def restore():
    from console_play import release, sd
    idx = json.load(open(f"{FOUND}/index.json"))
    for _ in range(3):                  # a transfer that stalls: a new session goes on from there
        b, g = sd()
        bad = []
        try:
            for p, i in idx.items():
                if i is None:           # it was not there: the .ftd a run made may stay, an empty list
                    continue
                want = open(f"{FOUND}/{i}", "rb").read()
                now = card_read(g, p)
                if p.endswith(".ftd"):
                    want = ids_kept(want, now)
                if now != want:
                    say(f"  back: {p} ({len(want)} B)")
                    g.sd_write_file(p, want)
                    if card_read(g, p) != want:
                        bad.append(p)
        except Exception as e:          # noqa: BLE001 -- the card must go back whatever the probe does
            bad.append(f"{type(e).__name__}: {e}")
        finally:
            release(b)
        if not bad:
            break
        say("putting the card back:", bad)
    if bad:
        say("NOT PUT BACK:", bad, "-- the copies stay in", FOUND)
        return False
    shutil.rmtree(FOUND)
    time.sleep(8)
    b = probe()
    try:
        b.write_uint32(KEYS, 0)
    finally:
        release(b, None)
    say("everything as found; in the launcher:", *in_menu())
    return True


def console(a, arms, run=None):
    """Each arm on the console's card, started, then run(b, core, a, label, png, pokes) (default: measure()),
    and everything back. menu_tour.py is the other user of it."""
    run = run or measure
    if subprocess.run(["pgrep", "-a", "openocd"], capture_output=True, text=True).stdout.strip():
        sys.exit("the probe is in use: nothing done")
    ok, pcs = in_menu()
    if not ok:
        sys.exit(f"the console is not in its launcher ({pcs}): nothing done")
    from common.panel import reset_and_halt
    from console_play import release, sd
    got, out, on_card = keep(a.title, a.leave_copies), [], None
    text = got[f"/roms/dos/{a.title}.dos"].decode("latin-1")
    try:
        for i, (label, core, sets, pokes) in enumerate(arms):
            say(f"{label}  ({core.dir})")
            b, g = sd()
            try:
                if i == 0 and got[OFF] is not None:
                    g.sd_unlink(OFF)
                if on_card is not core:
                    for p, f in core.files().items():
                        want = open(f, "rb").read()
                        if card_read(g, p) != want:
                            g.sd_write_file(p, want)
                            if card_read(g, p) != want:
                                raise RuntimeError(f"{p} did not arrive whole")
                    on_card = core
                g.sd_write_file(f"/roms/dos/{a.title}.dos", entry(text, sets, a.cmd).encode("latin-1"))
                if getattr(a, "fresh", 0):      # no copy listed, and ids that no copy in the flash has
                    g.sd_write_file(f"/data/dos/dosat/{a.title}.ftd",
                                    struct.pack("<II", 0x31445446, a.fresh + 500 * i) + bytes(32))
                g.sd_write_file("/CONFIG", patch(got["/CONFIG"], startup_file=rom_path("dos", a.title + ".dos"),
                                                 volume=0, backlight=0))
            finally:
                release(b)
            b = probe()
            try:
                reset_and_halt(b)
                for k in ZERO:          # RAM survives a reset: the last run's values
                    if k in core.S:
                        b.write_uint32(core.S[k], 0)
                b.resume()
                out.append(run(b, core, a, label, f"{RUN}/{a.title.replace(' ', '')}-{i}.png", pokes))
            finally:
                b.write_uint32(KEYS, 0)
                release(b, None)
    finally:
        restore()
    return out


# --- gwemu: the tool's own test ------------------------------------------------
def gwemu(a, arms, run=None):
    run = run or measure
    from common.sdcard import QemuSDCardManager
    from common.target import GwemuTarget, Image
    out, fw = [], os.path.realpath(a.firmware_dir)
    text = open(f"{a.card}/roms/dos/{a.title}.dos", encoding="latin-1").read()
    folder = f"{a.card}/dos/{a.title}"
    size = sum(os.path.getsize(os.path.join(q, f)) for q, _, fs in os.walk(folder) for f in fs) >> 20
    mb = 1 << (max(64, size * 5 // 4 + 40) - 1).bit_length()
    img, cfg, fl = f"{RUN}/gw.img", f"{RUN}/gw.cfg", f"{RUN}/gw.flash"
    try:
        for i, (label, core, sets, pokes) in enumerate(arms):
            say(f"{label}  ({core.dir})")
            r = subprocess.run([sys.executable, "scripts/sdcard.py", "--image", img, "--size-mb", str(mb), "--core",
                                core.bin, "--rom", a.any_rom, "--content", a.content], capture_output=True, text=True)
            if r.returncode:
                sys.exit(r.stdout[-400:] + r.stderr[-400:])
            subprocess.run(["mcopy", "-s", "-o", "-i", img + "@@1M", folder, "::/dos/"], check=True)
            m = QemuSDCardManager(img)
            open(cfg, "w", encoding="latin-1").write(entry(text, sets, a.cmd))
            m.push_file(cfg, f"roms/dos/{a.title}.dos")
            open(cfg, "wb").write(build(startup_file=rom_path("dos", a.title + ".dos"), volume=getattr(a, "volume", 0)))
            m.push_file(cfg, "CONFIG")
            flash = fw + "/extflash.bin"
            if a.gw_file:               # a core built with X86_GW_FILE reads the title's biggest file from here
                big = max((os.path.join(q, g) for q, _, fs in os.walk(folder) for g in fs), key=os.path.getsize)
                shutil.copy(flash, fl)
                with open(fl, "r+b") as h, open(big, "rb") as f:
                    d = f.read()
                    h.seek(a.gw_file); h.write(len(d).to_bytes(4, "little")); h.seek(a.gw_file + 4096); h.write(d)
                flash = fl
            t = GwemuTarget(Image(bank1=fw + "/qemu_bank1.bin", bank2=fw + "/qemu_bank2.bin", extflash=flash,
                                  sdcard=img, elf=f"{core.dir}/dos_core.elf", intflash_bank=1), icount=getattr(a, "icount", None))
            t.start()
            try:
                out.append(run(t.backend, core, a, label, f"{RUN}/gw-{a.title.replace(' ', '')}-{i}.png", pokes))
            finally:
                t.stop()
    finally:
        for f in (img, cfg, fl):
            if os.path.exists(f):
                os.remove(f)
    return out


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("title", nargs="?", help="NAME of /roms/dos/NAME.dos")
    p.add_argument("--arm", action="append", default=[], help='"core=DIR cpu.jit=on cpu.jit_kb=96"')
    p.add_argument("--cmd", default=None, help="what the title starts with; '' = its own (default: TITLE -timedemo demo3)")
    p.add_argument("--first", type=int, default=100, help="frame the stretch starts at")
    p.add_argument("--last", type=int, default=500)
    p.add_argument("--secs", type=float, default=0, help="a stretch of time instead of frames (no demo)")
    p.add_argument("--settle", type=float, default=30, help="with --secs: where it starts")
    p.add_argument("--tic", type=lambda s: int(s, 0), default=0, metavar="LINEAR",
                   help="count frames by this word of the guest, not by Mode Y's flips (Heretic, Hexen: mode 13h)")
    p.add_argument("--find-tic", action="store_true", help="look for that word at --settle seconds, and end the arm")
    p.add_argument("--at-text", default="", metavar="TEXT:KEY",
                   help="one press when TEXT is on the text screen (Hexen's demo version: \"Press any key:start\")")
    p.add_argument("--press", default="", help='"t:key[:hold],..." seconds from the start')
    p.add_argument("--wiggle", action="store_true",
                   help="right and left by turns all the time: a mouse title gets an event each frame")
    p.add_argument("--limit", type=float, default=300, help="give an arm up after this long")
    p.add_argument("--pcs", type=int, default=20, help="PC samples between two looks at the counters; 0 = none")
    p.add_argument("--trace", action="store_true", help="a line a second of the stretch, and the guest's own addresses")
    p.add_argument("--eips", type=float, default=4, help="with --trace: halts a second to see where the guest is; 0 = none")
    p.add_argument("--fresh", type=int, default=0, metavar="ID",
                   help="every arm a FIRST launch: an empty list of flash copies, its ids from ID on (56000)")
    p.add_argument("--leave-copies", action="store_true", help="the title's list of flash copies stays as the last arm leaves it")
    p.add_argument("--heap", help="END,LIST: the firmware's malloc words, to print the heap (2026-12-22's: 0x30004538,0x30007508)")
    p.add_argument("--restore", action="store_true")
    p.add_argument("--gwemu", action="store_true")
    p.add_argument("--icount", metavar="N", help="gwemu: time counted in instructions, 2^N ns each; 2 is the closest to the console, "
                   "and the seconds of --press/--settle/--secs are then the guest's")
    p.add_argument("--card", help="gwemu: a mounted card with the title (read only)")
    p.add_argument("--firmware-dir", default="references/game-and-watch-retro-go-sd/build", help="gwemu")
    p.add_argument("--content", default="references/game-and-watch-retro-go-sd/sd_content", help="gwemu")
    p.add_argument("--any-rom", default="references/game-and-watch-retro-go-sd/roms/test-card/roms/dos/ALLEYCAT.dos", help="gwemu")
    p.add_argument("--gw-file", type=lambda s: int(s, 0), default=0, metavar="OFFSET",
                   help="gwemu: a core built with X86_GW_FILE=0x90000000+OFFSET")
    a = p.parse_args()
    if a.icount and not a.gwemu:
        p.error("--icount goes with --gwemu")
    if a.heap:
        global HEAP
        HEAP = tuple(int(x, 0) for x in a.heap.split(","))
    signal.signal(signal.SIGTERM, lambda *_: sys.exit("terminated"))    # so that the card is put back
    if a.restore:
        sys.exit(0 if restore() else 1)
    if not a.title or not a.arm:
        p.error("a title and one --arm at least")
    if a.cmd is None:
        a.cmd = f"{a.title.replace(' ', '')} -timedemo demo3"
    os.makedirs(RUN, exist_ok=True)
    arms, core = [], None
    for s in a.arm:
        sets = shlex.split(s)               # a value with spaces goes in quotes
        for q in [q for q in sets if q.startswith("core=")]:
            core = Core(q[5:]); sets.remove(q)
        if core is None:
            p.error("the first arm needs core=DIR")
        pokes = [(k, int(v, 0)) for k, v in (q.split("=", 1) for q in sets if q.startswith("x86_"))]
        for k, _ in pokes:
            if k not in core.S:
                p.error(f"{k}: no such word in this core")
        arms.append((" ".join(sets) or "as it is", core, [q for q in sets if not q.startswith("x86_")], pokes))
    out = (gwemu if a.gwemu else console)(a, arms)
    f = f"{RUN}/{a.title.replace(' ', '')}{'-gw' if a.gwemu else ''}.json"
    json.dump(out, open(f, "w"), indent=1)
    say("kept in", os.path.relpath(f, ROOT))
    base = next((r for r in out if not r.get("failed")), None)
    for r in out:
        say(f"{r['arm']:32s}", "FAILED" if r.get("failed") else
            f"{r['fps']:6.2f} frames/s ({r['fps'] / base['fps']:.2f} x)  {r['mips']:6.2f} M insns/s "
            f"({r['mips'] / base['mips']:.2f} x)  {r['kinsn_frame']:7.1f} k insns/frame  start {r['start_s']} s")


if __name__ == "__main__":
    main()
