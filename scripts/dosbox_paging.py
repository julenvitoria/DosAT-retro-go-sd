#!/usr/bin/env python3
"""dosbox_paging.py -- which LINEAR memory a title uses with 386 paging on, seen in DOSBox-X.

docs/17 §5 step 1. Our fold table holds 16 MB and has no tag: a title that maps memory
above that cannot be served, so this has to be known per extender before any code.

    python3 scripts/dosbox_paging.py CARD/roms/dos/TITLE.dos [MORE.dos ...] --dosbox DIR/usr/bin/dosbox-x
        [--mode vcpi|xms|raw] [--keys 12:start,18:a] [--cmd "game /x"] [--secs 40]

--mode is what the machine offers: EMS with VCPI, XMS alone, or neither. Titles run one
after the other, each on a copy of its folder; nothing in CARD is written.

How: DOSBox-X is our child, so its memory can be read (/proc/PID/mem). The guest's RAM is
found by its BIOS date, and CR3 by the shape DOSBox-X keeps it in (cr3, then cr3 >> 12 and
cr3 again within a few words). Five times a second the guest's own page tables are walked
and every page marked present AND accessed is added up. A map used for less than one
sample can be missed; CR2 other than 0 means the title took page faults.
"""
import argparse
import atexit
import os
import re
import shutil
import subprocess
import sys
import tempfile
import time

import numpy as np

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, ROOT)
from scripts.dosbox_trace import DOSKEY, read_dos  # noqa: E402

RAM_MB = 8
MODES = {"vcpi": "xms=true\nems=true\n", "xms": "xms=true\nems=false\n", "raw": "xms=false\nems=false\n"}


class Guest:
    def __init__(self, pid):
        self.pid, self.f = pid, open(f"/proc/{pid}/mem", "rb", buffering=0)
        self.ram = self.cr3_at = None

    def read(self, at, n):
        """n bytes; a page that cannot be read (a block's guard) comes back as zeros."""
        out = bytearray()
        while len(out) < n:
            try:
                self.f.seek(at + len(out))
                part = self.f.read(min(n - len(out), 1 << 20))
            except OSError:
                part = b""
            if not part:
                try:
                    self.f.seek(at + len(out))
                    part = self.f.read(min(n - len(out), 4096 - (at + len(out)) % 4096))
                except OSError:
                    part = bytes(min(n - len(out), 4096 - (at + len(out)) % 4096))
            out += part or bytes(4096)
        return bytes(out[:n])

    def maps(self):
        for line in open(f"/proc/{self.pid}/maps"):
            m = re.match(r"(\w+)-(\w+) (\S+) \S+ \S+ \S+\s*(.*)", line)
            yield int(m[1], 16), int(m[2], 16), m[3], m[4]

    def find_ram(self):
        for a, b, perm, name in self.maps():
            if "rw" not in perm or b - a < RAM_MB << 20 or name.startswith(("/", "[")):
                continue
            head = self.read(a, min(b - a, 4 << 20))
            for m in re.finditer(rb"\d\d/\d\d/\d\d", head):
                base = m.start() - 0xFFFF5
                if base >= 0 and head[base + 0xFE00E:base + 0xFE00E + 10] == b"IBM COMPAT":
                    self.ram = a + base
                    return True
        return False

    def find_cr3(self):
        """The program's own data: rw, small, and next to its file."""
        near = [(a, b) for a, b, p, n in self.maps() if n.endswith("dosbox-x")]
        end = max(b for a, b in near)
        for a, b, perm, name in self.maps():
            if "rw" not in perm or not (name.endswith("dosbox-x") or a == end):
                continue
            w = np.frombuffer(self.read(a, b - a)[:(b - a) // 4 * 4], "<u4")
            for k in range(1, 9):
                i = np.nonzero((w[:-k - 1] != 0) & (w[:-k - 1] & 0xFFF == 0) & (w[:-k - 1] < RAM_MB << 20)
                               & (w[k:-1] == w[:-k - 1] >> 12) & (w[k + 1:] == w[:-k - 1]))[0]
                for j in i:
                    if self.walk(int(w[j])):
                        self.cr3_at = a + int(j) * 4
                        return True
        return False

    def page(self, at):
        return np.frombuffer(self.read(self.ram + at, 4096), "<u4") if at + 4096 <= RAM_MB << 20 else np.zeros(1024, "<u4")

    def walk(self, cr3):
        """{linear page: physical page} of what is present and has been accessed."""
        out = {}
        for d, pde in enumerate(self.page(cr3 & ~0xFFF)):
            if not pde & 1:
                continue
            pt = self.page(int(pde) & ~0xFFF)
            for t in np.nonzero((pt & 0x21) == 0x21)[0]:
                out[d << 10 | int(t)] = int(pt[t]) >> 12
        return out


def runs(pages):
    out = []
    for p in sorted(pages):
        if out and out[-1][1] == p - 1:
            out[-1][1] = p
        else:
            out.append([p, p])
    return out


def one(args, title):
    name = os.path.splitext(os.path.basename(title))[0]
    src = os.path.join(os.path.dirname(os.path.abspath(title)), "..", "..", "dos", name)
    _, auto, pad = read_dos(title)
    pad = {"start": "enter", "select": "space", "time": "esc", **pad}
    if args.cmd:
        auto = args.cmd.split(";")
    elif not auto:
        bat = [f for f in os.listdir(src) if f.upper() == "AUTOEXEC.BAT"]
        auto = [x.strip() for x in open(os.path.join(src, bat[0]), encoding="cp437") if x.strip()] if bat else []
    os.makedirs(os.path.join(ROOT, "build", "run"), exist_ok=True)
    tmp = tempfile.mkdtemp(prefix="paging-", dir=os.path.join(ROOT, "build", "run"))
    atexit.register(shutil.rmtree, tmp, True)
    c = os.path.join(tmp, "c")
    shutil.copytree(src, c)
    typed, t = [], 1
    for at, b in sorted((float(x), y) for x, y in (k.split(":") for k in args.keys.split(",") if k)):
        at, k = max(int(round(at)), t), pad.get(b, b)
        typed += [","] * (at - t) + [DOSKEY.get(k, k)]
        t = at + 1
    lines = [f"mount c {c}", "c:"] + (["autotype -w 1 -p 1 " + " ".join(typed)] if typed else [])
    with open(os.path.join(tmp, "c.conf"), "w") as f:
        f.write(f"[dosbox]\nmachine={args.machine}\nmemsize={RAM_MB}\nstartbanner=false\nquit warning=false\n"
                f"[cpu]\ncputype=386\ncore=normal\ncycles=fixed {args.cycles}\n[sblaster]\nsbtype=sb16\n"
                f"[dos]\nver=5.0\n{MODES[args.mode]}[log]\nlogfile=/dev/null\n[autoexec]\n"
                + "\n".join(lines + auto + ["exit"]) + "\n")
    env = dict(os.environ, SDL_VIDEODRIVER="dummy", SDL_AUDIODRIVER="dummy")
    top = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(args.dosbox))))
    for r, _, _ in os.walk(top):
        if r.endswith("x86_64-linux-gnu"):
            env["LD_LIBRARY_PATH"] = r
            break
    p = subprocess.Popen([args.dosbox, "-conf", "c.conf", "-nogui", "-nomenu", "-time-limit", str(args.secs)],
                         cwd=tmp, env=env, stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    used, dirs, faults, first, n = {}, set(), set(), None, 0
    begin = time.time()
    try:
        g = Guest(p.pid)
        while p.poll() is None and time.time() - begin < args.secs + 15:
            time.sleep(0.2)
            try:
                if g.ram is None and not g.find_ram():
                    continue
                if g.cr3_at is None:
                    if not g.find_cr3():
                        time.sleep(0.5)
                        continue
                    first = time.time() - begin
                cr3, cr2 = np.frombuffer(g.read(g.cr3_at, 8), "<u4")
                if cr3:
                    dirs.add(int(cr3))
                    for lin, phys in g.walk(int(cr3)).items():
                        used.setdefault(lin, set()).add(phys)
                    n += 1
                if cr2:
                    faults.add(int(cr2))
            except (OSError, ValueError):
                break
    finally:
        if p.poll() is None:
            p.kill()
        p.wait()
        if args.show and os.path.exists(os.path.join(c, args.show)):
            raw = open(os.path.join(c, args.show), "rb").read()
            text = all(x in b"\t\r\n\x1a" or x >= 32 for x in raw)
            print(f"{args.show}: " + (raw.decode("cp437") if text else raw[:64].hex(" ")))
        shutil.rmtree(tmp, ignore_errors=True)
    if g.ram is None:
        print(f"{name} [{args.mode}]: the guest's RAM was not found")
        return
    if not used:
        print(f"{name} [{args.mode}]: no paging in {time.time() - begin:.0f} s")
        return
    same = sum(1 for lin, ph in used.items() if ph == {lin})
    print(f"{name} [{args.mode}]: PAGING from {first:.0f} s, {n} samples, {len(dirs)} directories, "
          f"{len(used)} pages used, {same} mapped to themselves, CR2 values {len(faults)}"
          + (f" ({', '.join(f'{x:x}h' for x in sorted(faults)[:6])})" if faults else ""))
    top = (max(used) + 1) << 12
    print(f"  highest linear address {top:x}h = {top / 1048576:.1f} MB: {'ABOVE' if top > 16 << 20 else 'below'} 16 MB")
    for a, b in runs(used)[:args.most]:
        s = sum(1 for x in range(a, b + 1) if used[x] == {x})
        print(f"    {a << 12:8x}h-{((b + 1) << 12) - 1:8x}h {(b - a + 1) * 4:6} KB, {s * 4} KB to themselves")


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("title", nargs="+", help="a title's .dos on a card (its folder is ../../dos/TITLE)")
    p.add_argument("--dosbox", required=True, help="the dosbox-x program")
    p.add_argument("--mode", choices=sorted(MODES), default="vcpi")
    p.add_argument("--keys", default="", help="SECONDS:button,...")
    p.add_argument("--cmd", help="what to run, in place of the title's autoexec")
    p.add_argument("--secs", type=int, default=30)
    p.add_argument("--cycles", type=int, default=30000)
    p.add_argument("--machine", default="vgaonly")
    p.add_argument("--most", type=int, default=16, help="ranges printed")
    p.add_argument("--show", help="print this file of the title's folder at the end, in hex")
    args = p.parse_args()
    for t in args.title:
        one(args, t)


if __name__ == "__main__":
    main()
