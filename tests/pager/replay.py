#!/usr/bin/env python3
"""The pager's own code (x86_pager.c) on the PC, fed with minutes of a title's
page accesses, at what the console charges for a copy from the flash, a card
read and a card write (PRICES in replay.c).

  replay.py RECORDING... [--frames 132 145] [--rule 0 1] [--flash 1 0]
            [--cycles 62] [--share 0] [--window 40] [--cflags=-DX86_PG_LOOK_MS=30]
            [--runs 30 7.5]

One line for each combination: cycles per guest instruction in all, the pager's
part, and for every 1,000 instructions the pages copied from the flash, read
from the card and written to it. `sweep`: the frames that x86_pager.c went
through for each page it threw out, of those a whole sweep would have, and in how
many of 1,000 the whole one finds another page: one that could not go a moment
before, the code's (with --share: its page is not seen to be used). RECORDING is
OUT of `tests/record/record.py --pages`.

Frames are those left for EXTENDED memory: 132 in v0.3.9's Doom, 144 less the
dozen our DOS keeps below 1 MB (replay.c, LOW).

--runs: the sound gets its turn between two runs of the guest, of so many thousand
instructions (AUDIO_CHUNK_DIV in src/main.c; 30 is Doom's with 4 of them a slice),
and the page faults of a run are inside it: the halves the DMA then played twice.

A SIMULATION, to choose between rules before the console says: it has no sound,
no video card, no drawing, and every page the title never changes is in the
flash (--flash 1) or none is (--flash 0, the first minutes of the first game).
In the one stretch counted in the core itself it moves two to four times the
pages the core does (docs/12 section 9k).
"""
import argparse
import itertools
import os
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tests/record"))
from record import folder                                       # noqa: E402
WORK = ROOT / "build/run/pager"


def build(cflags):
    WORK.mkdir(parents=True, exist_ok=True)
    exe = WORK / f"replay-{os.getpid()}"
    r = subprocess.run(["cc", "-O3", "-w", "-no-pie", "-fno-pic", f"-I{ROOT}", "-DCONFIG_X86EMU", "-DIS_LITTLE_ENDIAN",
                        "-DX86_PG_SWEEP_CHECK=1", *cflags.split(), "-o", exe, Path(__file__).with_name("replay.c"), ROOT / "x86_pager.c",
                        "-lm"],
                       capture_output=True, text=True)
    if r.returncode:
        sys.exit(r.stderr[-3000:])
    return exe


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("recording", nargs="+")
    p.add_argument("--frames", nargs="+", type=int, default=[132, 145], help="page frames for extended memory (v0.3.9: 132 in Doom)")
    p.add_argument("--rule", nargs="+", type=int, default=[0, 1], help="x86_pg_rule")
    p.add_argument("--flash", nargs="+", type=int, default=[1], help="1: unchanged pages have their copy; 0: none yet")
    p.add_argument("--cycles", type=float, default=62, help="of an instruction with nothing to page")
    p.add_argument("--share", type=float, default=0, help="of the code that runs translated (0..1)")
    p.add_argument("--window", type=float, default=0, metavar="M", help="also every so many million instructions")
    p.add_argument("--runs", nargs="+", type=float, default=[], metavar="K", help="the sound's turns, every so many thousand instructions")
    p.add_argument("--cflags", default="")
    a = p.parse_args()
    exe = build(a.cflags)
    try:
        print("recording    frames rule flash |   cycles   pager | copied   read    written  in place | looks | sweep")
        for r, fl, n, rule in itertools.product(a.recording, a.flash, a.frames, a.rule):
            f = Path(r) if r.endswith(".pag") else folder() / f"{r}.pag"
            q = subprocess.run([exe, f, str(n), str(rule), str(a.share), str(a.cycles), str(fl)]
                               + ([str(a.window)] if a.window or a.runs else []) + [str(k) for k in a.runs],
                               capture_output=True, text=True)
            if q.returncode:
                sys.exit(f"{f.name}: {q.stderr.strip() or q.returncode}")
            *win, last = q.stdout.splitlines()
            print("\n".join(win), end="\n" if win else "")
            v = last.split()
            print(f"{f.stem:12s} {n:6d} {rule:4d} {fl:5d} | {v[0]:>8s} {v[1]:>7s} | {v[2]:>6s} {v[3]:>6s} {v[4]:>10s} {v[5]:>9s} | {v[7]:>5s} | {v[9]} of {v[10]}, {v[11]}"
                  + (f"  ERRORS {v[8]}" if v[8] != "0" else ""))
    finally:
        exe.unlink(missing_ok=True)


if __name__ == "__main__":
    main()
