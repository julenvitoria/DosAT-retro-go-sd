#!/usr/bin/env python3
"""What the `audio` zone is made of, on hardware.

An X86_ZONES=1 core accumulates the cycles of each audio source in
x86_audio_cyc[4] (src/main.c, audio_pump): PC speaker, FM (x86_opl_render_mix),
the high-pass, Sound Blaster. This reads them and DWT_CYCCNT twice, N seconds
apart, and prints each source's share of the wall. Reading memory over the
probe does not halt the core, so the window is undisturbed. Keep N under ~15 s:
CYCCNT wraps at 32 bits (15.3 s at 280 MHz).

It also prints FM CYCLES PER OPERATOR UPDATE (x86_opl_slots_run, counted in
chip steps): the FM share of the wall moves with how many notes the title is
playing -- WOLF3D read 3.0% and 9.8% of wall in two gameplay windows on the same
core -- so that share cannot compare two renderers. Cycles per update can.

    python3 scripts/audio_split.py --elf build/X/dos_core.elf [--seconds 10]

Run on a title already in the scene to measure (console_play.py launch/step).

--timeline: any build. Polls the frame loop's own counters every --interval
for --seconds WITHOUT halting the core and prints one line per interval: DMA
halves the refill missed (x86_audio_blocks_missed -- a half played twice, the
'echo' of a stale buffer), frames, DOS file calls, XMS moves, pager evictions,
time blocked on the card, OPL key-ons and the longest guest slice. It answers
"what was the title doing when the sound broke", e.g. Dune II's Westwood logo:

    python3 scripts/audio_split.py --elf E --timeline --seconds 40 --interval 0.25
"""
import argparse, os, subprocess, sys, time
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import console_play as cp
from gnwmanager.ocdbackend.openocd_backend import OpenOCDBackend

NAMES = ["speaker", "FM (x86_opl_render_mix)", "high-pass", "Sound Blaster"]
CYCCNT = 0xE0001004


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--elf", required=True)
    ap.add_argument("--seconds", type=float, default=10.0)
    ap.add_argument("--timeline", action="store_true")
    ap.add_argument("--interval", type=float, default=0.25)
    a = ap.parse_args()
    if a.timeline:
        return timeline(a)
    nm = subprocess.run(["arm-none-eabi-nm", a.elf], capture_output=True,
                        text=True).stdout.split("\n")
    addr = [int(l.split()[0], 16) for l in nm if l.endswith(" x86_audio_cyc")]
    if not addr:
        sys.exit("x86_audio_cyc is not in the ELF: build with X86_ZONES=1 (clean)")
    A = addr[0]
    sr = [int(l.split()[0], 16) for l in nm if l.endswith(" x86_opl_slots_run")]
    S = sr[0] if sr else None
    snap = lambda b: ([b.read_uint32(A + 4 * i) for i in range(4)] + [b.read_uint32(CYCCNT)]
                      + [b.read_uint32(S) if S else 0])
    b = OpenOCDBackend()
    b.open()
    try:
        s0 = snap(b); t0 = time.time()
        time.sleep(a.seconds)
        s1 = snap(b); t1 = time.time()
    finally:
        cp.release(b, None)
    d = [(s1[i] - s0[i]) & 0xFFFFFFFF for i in range(6)]
    wall = d[4] or 1
    print("window %.1f s, %d cycles (%.0f MHz)" % (t1 - t0, d[4], d[4] / (t1 - t0) / 1e6))
    for n, v in zip(NAMES, d[:4]):
        print("  %-26s %6.2f %% of wall" % (n, 100.0 * v / wall))
    if S and d[5]:
        print("  FM operator updates %d (%.2f per output sample at 48 kHz): "
              "%.1f cycles per update" % (d[5], d[5] / (t1 - t0) / 48000.0, d[1] / d[5]))


TL = ["guest_uptime_ms", "x86_audio_blocks_missed", "frames_rendered",
      "x86_dos_file_calls", "x86_xms_moves", "x86_pg_evictions", "io_block_us",
      "x86_opl_keyons", "x86_sb_blocks", "guest_ticks", "guest_ticks_dropped",
      "x86_opl_writes", "max_slice"]
TL_HEAD = ["missed", "frames", "dosfile", "xms", "evict", "SDms", "keyon", "sbblk",
           "ticks", "tdrop", "oplwr"]


def timeline(a):
    nm = subprocess.run(["arm-none-eabi-nm", a.elf], capture_output=True,
                        text=True).stdout.split("\n")
    sym = {l.split()[2]: int(l.split()[0], 16) for l in nm if len(l.split()) == 3}
    names = [n for n in TL if n in sym]
    b = OpenOCDBackend()
    b.open()
    rows = []
    try:
        t_end = time.time() + a.seconds
        while time.time() < t_end:
            rows.append((time.time(), [b.read_uint32(sym[n]) for n in names]))
            time.sleep(a.interval)
    finally:
        cp.release(b, None)
    ix = {n: i for i, n in enumerate(names)}
    print("%8s %8s " % ("t_host", "uptime") + " ".join("%7s" % h for h in TL_HEAD) + "  slice")
    for (t0, r0), (t1, r1) in zip(rows, rows[1:]):
        d = lambda n: ((r1[ix[n]] - r0[ix[n]]) & 0xFFFFFFFF) if n in ix else 0
        vals = [d("x86_audio_blocks_missed"), d("frames_rendered"), d("x86_dos_file_calls"),
                d("x86_xms_moves"), d("x86_pg_evictions"), d("io_block_us") // 1000,
                d("x86_opl_keyons"), d("x86_sb_blocks"), d("guest_ticks"),
                d("guest_ticks_dropped"), d("x86_opl_writes")]
        print("%8.2f %8.2f " % (t1 - rows[0][0], r1[ix["guest_uptime_ms"]] / 1000.0)
              + " ".join("%7d" % v for v in vals)
              + "  %d" % (r1[ix["max_slice"]] if "max_slice" in ix else 0))


if __name__ == "__main__":
    main()
