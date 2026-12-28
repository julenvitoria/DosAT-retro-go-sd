#!/usr/bin/env python3
"""Tier-1 (and below) test for the PC-speaker wave generator.

This one does not need a target at all: ``x86_audio_wave.h`` depends on nothing
but ``<stdint.h>``, which is the entire reason it is a separate header. So the
divisor -> frequency arithmetic -- the part of the audio path most likely to be
silently wrong, and the part no screenshot and no gwemu run can judge -- is
compiled and run NATIVELY here, in under a second, with no emulator in the way.

Everything the C file asserts is in ``tests/host_audio.c``; this is the runner.

``tests/host_sb.c`` does the same for the Sound Blaster's samples made a run at a
time (sb_make_run() in x86_io.c) against one by one: 3,000 random transfers, bit
for bit. cut_sb() takes that part out of the real x86_io.c. ``tests/host_sb_late.c``
serves a guest that is not run while the picture is painted (Doom's DMX), and counts
the blocks played before they were filled again and the samples with nothing to play.

Build scratch goes under ``build/run/`` like every other test, never /tmp.
"""

import argparse
import os
import shutil
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SRC = os.path.join(ROOT, "tests", "host_audio.c")
OUTDIR = os.path.join(ROOT, "build", "run", "host_audio")


def cut_sb(last="/* A single-cycle block LONGER"):
    """x86_io.c's DMA channel, DSP state and sample maker -> sb_cut.h, up to `last`."""
    with open(os.path.join(ROOT, "x86_io.c")) as f:
        s = f.read()

    def cut(a, b, end=""):
        i = s.index(a)
        return s[i:s.index(b, i)] + end

    out = "\n".join((
        cut("typedef struct {\n    uint16_t base_addr", "} dma_chan_t;",
            "} dma_chan_t;\nstatic dma_chan_t dma_ch[8];"),
        cut("static struct {\n    uint8_t  active, autoinit", "} sbp =", "} sbp;"),
        cut("static const uint8_t *sb_win_p;", "/* " + "-" * 75 + "\n * DIRECT DAC"),
        cut("#define SB_RING 2048u", last)))
    call = "const unsigned run = sb_make_run("
    assert out.count(call) == 1
    with open(os.path.join(OUTDIR, "sb_cut.h"), "w") as f:
        f.write(out.replace(call, "const unsigned run = host_norun ? 0 : sb_make_run("))


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--cc", default=os.environ.get("CC", "cc"),
                    help="host compiler (default: $CC or cc)")
    ap.add_argument("--keep-temp", action="store_true",
                    help="keep the build directory for analysis")
    # Accepted and ignored, so this can be run alongside the target-driven
    # tests with the same flags rather than being a special case in scripts.
    ap.add_argument("--target", default="host")
    args, _unknown = ap.parse_known_args()

    os.makedirs(OUTDIR, exist_ok=True)
    exe = os.path.join(OUTDIR, "host_audio")
    try:
        cmd = [args.cc, "-O2", "-Wall", "-Wextra", "-Werror",
               "-I", ROOT, "-o", exe, SRC, "-lm"]
        print("$ " + " ".join(cmd))
        subprocess.run(cmd, check=True)
        rc = subprocess.run([exe]).returncode
        cut_sb()
        exe = os.path.join(OUTDIR, "host_sb")
        subprocess.run([args.cc, "-O2", "-Wall", "-Wno-unused-function", "-std=gnu11",
                        "-I", OUTDIR, "-o", exe, os.path.join(ROOT, "tests", "host_sb.c")], check=True)
        rc = subprocess.run([exe]).returncode or rc
        cut_sb("X86_SB_TEXT(x86_sb_playing)")
        exe = os.path.join(OUTDIR, "host_sb_late")
        subprocess.run([args.cc, "-O2", "-Wall", "-Wno-unused-function", "-std=gnu11",
                        "-I", OUTDIR, "-o", exe, os.path.join(ROOT, "tests", "host_sb_late.c")], check=True)
        rc = subprocess.run([exe]).returncode or rc
    except subprocess.CalledProcessError as e:
        print(f"build failed: {e}")
        return 1
    finally:
        if not args.keep_temp:
            shutil.rmtree(OUTDIR, ignore_errors=True)
    return rc


if __name__ == "__main__":
    sys.exit(main())
