#!/usr/bin/env python3
"""THE ANSWERS A PC GIVES (tier 2): DosAT's against DOSBox-X's, kept in tests/compare/.

    make -f Makefile.core pack && python3 tests/test_compare.py [--only dos,text]

About 1,900 calls and port accesses, and 860 instructions from 24 states each, of scripts/dosbox_compare.py, group by group. What
differs and was looked at is in tests/compare/known.txt with OUR answer; anything else
that differs fails: a changed answer, or a step the guest never reached. DOSBox-X is not
needed. After a change of the steps, or of an answer on purpose:

    python3 scripts/dosbox_compare.py --dosbox dosbox-x --only GROUPS \\
        --save tests/compare --write-known tests/compare/known.txt

The `video` group is not here: it reads back every register and colour of every mode,
and ours are chosen for the renderer (x86_vga_crtc_preset).
"""
import os
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
GROUPS = "planar,modex,leave12,text,console,pixels,palette,keyboard,mouse,chips,hard,sound,dos,memory,program,cpu,fpu,cpu32,seg32,seg16"

if __name__ == "__main__":
    only = [] if "--only" in sys.argv else ["--only", GROUPS]
    for need in ("dosat.bin", "build/core/dos_core.elf"):
        if not os.path.exists(os.path.join(ROOT, need)):
            sys.exit(f"missing {need} -- make -f Makefile.core pack")
    r = subprocess.run([sys.executable, "scripts/dosbox_compare.py", "--ref", "tests/compare",
                        "--known", "tests/compare/known.txt", "--core", "dosat.bin", *only, *sys.argv[1:]], cwd=ROOT)
    print("PASS" if r.returncode == 0 else "FAIL")
    sys.exit(r.returncode)
