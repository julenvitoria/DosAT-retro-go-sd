#!/usr/bin/env python3
"""Host test: the FM render (lib/emu8950) is bit-exact with the vendored one.

Builds ``tests/host_opl.c`` together with ``lib/emu8950/emu8950.c`` NATIVELY,
with the exact ``EMU8950_DEFS`` of ``Makefile.core`` and the core's ``-Os``,
renders ~2.6 M samples of pseudo-random OPL2 register traffic at both render
rates (``emu8950_decim_shift`` 0 = ``oplrate`` full, 1 = half, the default) and
compares one hash of every output sample with the values recorded below.

Why: the FM render is the largest piece of the audio cost (Doom: 9.8% of wall
on the console, 2026-12-21) and the place speed work on audio goes. A change
there that is meant to be a pure speed-up must not change one sample, and no
ear, screenshot or gwemu run can tell a near miss. The recorded hashes are of
the render as it was before that work (main 5a17e64, v0.3.4).

``--negative`` adds one register write to the traffic and must FAIL: it proves
the hash covers the output. (A one-off render-code fault -- +1 on one vibrato
step -- was also checked by hand on 2026-12-21 and changed both hashes.)

The ns/sample it prints is a HOST number: it only says which way a change
went. The console decides how much (``scripts/audio_split.py``).
Build scratch goes under ``build/run/`` and is removed unless --keep-temp.
"""

import argparse
import os
import re
import shutil
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SRC = [os.path.join(ROOT, "tests", "host_opl.c"),
       os.path.join(ROOT, "lib", "emu8950", "emu8950.c")]
OUTDIR = os.path.join(ROOT, "build", "run", "host_opl")
CHUNKS = 20000
EXPECTED = {0: "e1633175", 1: "a8994592"}


def emu8950_defs() -> list:
    """The -D/-f flags of EMU8950_DEFS in Makefile.core, one per line there."""
    text = open(os.path.join(ROOT, "Makefile.core")).read()
    m = re.search(r"^EMU8950_DEFS := (.*?)\n\n", text, re.S | re.M)
    if not m:
        raise SystemExit("EMU8950_DEFS not found in Makefile.core")
    return re.findall(r"(?m)^\s*(-[A-Za-z_][^\s\\]*)", "\n" + m.group(1))


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--cc", default=os.environ.get("CC", "cc"))
    ap.add_argument("--negative", action="store_true",
                    help="perturb the register traffic; the test must fail")
    ap.add_argument("--keep-temp", action="store_true")
    ap.add_argument("--target", default="host")   # accepted, ignored
    args, _unknown = ap.parse_known_args()

    os.makedirs(OUTDIR, exist_ok=True)
    exe = os.path.join(OUTDIR, "host_opl")
    try:
        cmd = [args.cc, "-Os", "-std=gnu11", "-Wall", *emu8950_defs(),
               "-I", os.path.join(ROOT, "lib", "emu8950"), "-o", exe, *SRC, "-lm"]
        if args.negative:
            cmd.insert(1, "-DHOST_OPL_NEGATIVE=1")
        print("$ " + " ".join(cmd))
        subprocess.run(cmd, check=True)
        out = subprocess.run([exe, str(CHUNKS)], capture_output=True,
                             text=True, check=True).stdout
    except subprocess.CalledProcessError as e:
        print(f"build/run failed: {e}")
        return 1
    finally:
        if not args.keep_temp:
            shutil.rmtree(OUTDIR, ignore_errors=True)

    print(out, end="")
    bad = 0
    for dsh, want in EXPECTED.items():
        m = re.search(rf"decim_shift={dsh} hash=([0-9a-f]+)", out)
        got = m.group(1) if m else None
        ok = got == want
        bad += not ok
        print(f"{'ok:  ' if ok else 'FAIL:'} decim_shift={dsh} hash {got} (want {want})")
    if "WARNING" in out:
        bad += 1
    if args.negative:
        print("negative run: " + ("FAILED as it must" if bad else "PASSED -- the hash is blind"))
        return 0 if bad else 1
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
