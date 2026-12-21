#!/usr/bin/env python3
"""What the `audio` zone is made of, on hardware.

An X86_ZONES=1 core accumulates the cycles of each audio source in
x86_audio_cyc[4] (src/main.c, audio_pump): PC speaker, FM (x86_opl_render_mix),
the high-pass, Sound Blaster. This reads them and DWT_CYCCNT twice, N seconds
apart, and prints each source's share of the wall. Reading memory over the
probe does not halt the core, so the window is undisturbed. Keep N under ~15 s:
CYCCNT wraps at 32 bits (15.3 s at 280 MHz).

    python3 scripts/audio_split.py --elf build/X/dos_core.elf [--seconds 10]

Run on a title already in the scene to measure (console_play.py launch/step).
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
    a = ap.parse_args()
    nm = subprocess.run(["arm-none-eabi-nm", a.elf], capture_output=True,
                        text=True).stdout.split("\n")
    addr = [int(l.split()[0], 16) for l in nm if l.endswith(" x86_audio_cyc")]
    if not addr:
        sys.exit("x86_audio_cyc is not in the ELF: build with X86_ZONES=1 (clean)")
    A = addr[0]
    snap = lambda b: [b.read_uint32(A + 4 * i) for i in range(4)] + [b.read_uint32(CYCCNT)]
    b = OpenOCDBackend()
    b.open()
    try:
        s0 = snap(b); t0 = time.time()
        time.sleep(a.seconds)
        s1 = snap(b); t1 = time.time()
    finally:
        cp.release(b, None)
    d = [(s1[i] - s0[i]) & 0xFFFFFFFF for i in range(5)]
    wall = d[4] or 1
    print("window %.1f s, %d cycles (%.0f MHz)" % (t1 - t0, d[4], d[4] / (t1 - t0) / 1e6))
    for n, v in zip(NAMES, d[:4]):
        print("  %-26s %6.2f %% of wall" % (n, 100.0 * v / wall))


if __name__ == "__main__":
    main()
