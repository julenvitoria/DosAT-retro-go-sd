#!/usr/bin/env python3
"""Run every tests/test_*.py, one at a time, and say which passed.

    python3 scripts/run_tests.py                  # all of them
    python3 scripts/run_tests.py seam paging      # names containing these
    python3 scripts/run_tests.py --timeout 600

Each test's full output goes to build/run/tests/<timestamp>/<name>.txt and the
summary prints its exit status, wall time and last line. Exit status is 1 if
any test failed.

The point is the ENVIRONMENT, set once here instead of by hand per test:
  * GUEST_ROM defaults to the test card's ALLEYCAT.dos beside the firmware build (the tier-1
    harness bakes it into extflash; several tests stop at make without it);
  * gwemu and mtools are put on PATH from their usual places when present
    (~/gwemu/build, ~/.local/opt/mtools/usr/bin) -- mformat missing is what
    makes scripts/sdcard.py fail;
  * the tier-2 tests find the firmware and build their SD image themselves
    (scripts/common/tier2_media.py), so none of them needs an argument.

Tests run SEQUENTIALLY: they share build/ and gwemu ports, and CLAUDE.md
forbids concurrent builds in one folder. gwemu does not model timing, so a
test's wall time here says nothing about the device.
"""
import argparse
import datetime
import glob
import os
import subprocess
import sys
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, ROOT)
from scripts.common import tier2_media  # noqa: E402


def environment():
    env = dict(os.environ)
    home = os.path.expanduser("~")
    extra = [p for p in (os.path.join(home, "gwemu", "build"),
                         os.path.join(home, ".local", "opt", "mtools", "usr", "bin"))
             if os.path.isdir(p)]
    env["PATH"] = os.pathsep.join(extra + [env.get("PATH", "")])
    if not env.get("GUEST_ROM"):
        fw = os.path.abspath(os.path.join(ROOT, tier2_media.firmware_dir()))
        rom = os.path.join(os.path.dirname(fw), "roms", "test-card", "roms", "dos", "ALLEYCAT.dos")
        if os.path.exists(rom):
            env["GUEST_ROM"] = rom
    return env


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("only", nargs="*", help="run only tests whose name contains one of these")
    ap.add_argument("--timeout", type=int, default=900, help="seconds per test (default 900)")
    a = ap.parse_args()

    tests = sorted(glob.glob(os.path.join(ROOT, "tests", "test_*.py")))
    if a.only:
        tests = [t for t in tests if any(o in os.path.basename(t) for o in a.only)]
    if not tests:
        sys.exit("no test matches")
    out = os.path.join(ROOT, "build", "run", "tests",
                       datetime.datetime.now().strftime("%Y%m%d-%H%M%S"))
    os.makedirs(out, exist_ok=True)
    env = environment()
    print(f"GUEST_ROM={env.get('GUEST_ROM', '(unset)')}\nlogs -> {os.path.relpath(out, ROOT)}\n")

    failed = []
    for t in tests:
        name = os.path.splitext(os.path.basename(t))[0]
        log = os.path.join(out, name + ".txt")
        t0 = time.time()
        with open(log, "w") as fh:
            try:
                rc = subprocess.run([sys.executable, t], cwd=ROOT, env=env, stdout=fh,
                                    stderr=subprocess.STDOUT, timeout=a.timeout).returncode
            except subprocess.TimeoutExpired:
                rc = "TIMEOUT"
        last = [l.strip() for l in open(log, errors="replace") if l.strip()]
        ok = rc == 0
        if not ok:
            failed.append(name)
        print(f"{'PASS' if ok else 'FAIL'}  {name:22s} rc={rc!s:7s} {time.time() - t0:5.0f}s  "
              f"{(last[-1] if last else '')[:90]}")

    print(f"\n{len(tests) - len(failed)}/{len(tests)} passed"
          + (f"; failed: {', '.join(failed)}" if failed else ""))
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
