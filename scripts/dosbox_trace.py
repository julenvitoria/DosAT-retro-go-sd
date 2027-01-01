#!/usr/bin/env python3
"""dosbox_trace.py -- one title in DOSBox-X and in DosAT, every DOS/BIOS call it makes
written down in both, and the first place where the two runs part.

dosbox_compare.py asks what we thought of asking. A title asks what titles ask: this
puts tests/guest/calltrace.asm (resident, the same program on both sides) in front of
it and reads the two logs together.

    python3 scripts/dosbox_trace.py CARD/roms/dos/TITLE.dos --dosbox DIR/usr/bin/dosbox-x \\
        [--core dosat.bin --elf dos_core.elf] [--keys 12:start,18:a] [--cmd "game /x"] \\
        [--secs 40] [--machine svga_s3] [--save FILE | --ref FILE]

The title's folder is CARD/dos/TITLE; nothing there is written, both sides run on a
copy. --keys are the console's buttons, in seconds from the title's start; for DOSBox-X
they become the keys the .dos gives those buttons.

What it prints: (1) calls that match and were ANSWERED differently, (2) the first
places where one side made calls the other did not, (3) how each run ended. The two
machines never run at the same speed, so calls that come from the clock or the keyboard
part without anybody being wrong: read (1) first. EMS (INT 67h) is not logged. Nothing
here measures speed. A packed title that quits in DOSBox-X after three calls wants --loadfix.
"""
import argparse
import atexit
import collections
import difflib
import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, ROOT)

NAMES = {0x09: "print", 0x0E: "drive", 0x19: "get drive", 0x1A: "DTA", 0x25: "set vector", 0x30: "version",
         0x31: "stay resident", 0x35: "get vector", 0x3B: "chdir", 0x3C: "create", 0x3D: "open", 0x3E: "close",
         0x3F: "read", 0x40: "write", 0x41: "delete", 0x42: "seek", 0x43: "attributes", 0x44: "ioctl",
         0x47: "cwd", 0x48: "alloc", 0x49: "free", 0x4A: "resize", 0x4B: "exec", 0x4C: "exit", 0x4D: "exit code",
         0x4E: "find", 0x4F: "find next", 0x57: "file time"}
# what an INT 21h function answers in, beside CF from 38h on. Not listed: nothing to compare.
# Where AH=48h puts a block is the machine's business; how much is left when it fails is not.
SEE = {0x19: "l", 0x30: "a", 0x35: "be", 0x3C: "a", 0x3D: "a", 0x3F: "ah", 0x40: "a", 0x42: "ad", 0x43: "c",
       0x48: "", 0x4A: "", 0x4D: "a", 0x51: "b", 0x57: "cd", 0x58: "a", 0x5A: "a", 0x5B: "a", 0x62: "b", 0x6C: "a"}
FIELDS = ("ax", "bx", "cx", "dx", "si", "di", "ds", "es", "fl", "cs", "ip")
DOSKEY = {"intro": "enter", "return": "enter", "espacio": "space", "ctrl": "lctrl", "shift": "lshift",
          "alt": "lalt", "izquierda": "left", "derecha": "right", "arriba": "up", "abajo": "down"}


class Call:
    def __init__(self, vec, regs, base, sums):
        self.vec, self.r, self.base, self.sums, self.text, self.ans, self.asums = vec, regs, base, sums, "", None, None

    @property
    def fn(self):
        return self.r["ax"] >> 8

    def key(self):
        a = self.r["ax"]
        if self.vec != 0x21:
            return self.vec, a, ""
        if self.fn in (0x3D, 0x42, 0x44, 0x58, 0x4B, 0x43, 0x25, 0x35):
            return self.vec, a, self.text.upper() or (self.r["cx"], self.r["dx"]) * (self.fn == 0x42)
        if self.fn in (0x3F, 0x40):
            return self.vec, a >> 8, self.r["cx"]
        return self.vec, a >> 8, self.text.upper()

    def show(self):
        r = self.r
        o = f"{self.vec:02X} {r['ax']:04X}"
        if self.vec == 0x21 and self.fn in NAMES:
            o += " " + NAMES[self.fn]
        if self.text:
            o += f" '{self.text}'"
        return o + f" bx={r['bx']:04X} cx={r['cx']:04X} dx={r['dx']:04X}  from {r['cs'] - self.base & 0xFFFF:04X}:{r['ip']:04X}"

    def answer(self):
        """[(name, value, value less our segment)], what this call answered."""
        if not self.ans:
            return []
        r, o = self.ans, []
        if self.vec == 0x21:
            see = SEE.get(self.fn, "")
            if self.fn >= 0x38 and self.fn not in (0x50, 0x51, 0x62):
                o.append(("CF", r["fl"] & 1))
                if r["fl"] & 1:
                    see = "ab" if self.fn == 0x48 else "a"
        else:
            see = "abcd" + ("e" if self.r["ax"] == 0x4310 else "")
        for c in see:
            if c == "h":
                o += [("length", self.asums[2]), ("data", self.asums[0] << 16 | self.asums[1])]
            elif c == "l":
                o.append(("al", r["ax"] & 255))
            else:
                k = {"e": "es"}.get(c, c + "x")
                if self.vec == 0x21 or r[k] != self.r[k]:
                    o.append((k, r[k]))
        return o


def read_log(raw):
    calls, by, base = [], {}, 0
    for i in range(0, len(raw) - 31, 32):
        q = raw[i:i + 32]
        vec, phase, seq = struct.unpack_from("<BBH", q)
        if phase == 3:
            base = struct.unpack_from("<H", q, 4)[0]
            continue
        if phase == 2:
            if seq in by:
                by[seq].text = q[4:].split(b"\0")[0].decode("cp437")
            continue
        r = dict(zip(FIELDS, struct.unpack_from("<11H", q, 4)))
        sums = struct.unpack_from("<3H", q, 26)
        if phase == 0:
            by[seq] = Call(vec, r, base, sums)
            calls.append(by[seq])
        elif seq in by:
            by[seq].ans, by[seq].asums = r, sums
    # DOSBox-X's shell runs a program through INT 21h, ours does not
    return [c for c in calls if not (c.fn == 0x4B and c.vec == 0x21 and c.r["cs"] >= 0xC000)]


def same(x, y, bx, by):
    """A segment is the same if it is as far from our own program, or the caller, on both sides."""
    return x == y or (x - bx) & 0xFFFF == (y - by) & 0xFFFF


def report(d, a, most):
    sm = difflib.SequenceMatcher(None, [c.key() for c in d], [c.key() for c in a], autojunk=False)
    print(f"DOSBox-X {len(d)} calls, DosAT {len(a)}")
    print("\n(1) The same call, another answer")
    seen, n = collections.Counter(), 0
    for i, j, k in sm.get_matching_blocks():
        for x, y in zip(d[i:i + k], a[j:j + k]):
            p, q = x.answer(), y.answer()
            bad = [(m, v, w) for (m, v), (_, w) in zip(p, q) if not same(v, w, x.base, y.base) and not same(v, w, x.r["cs"], y.r["cs"])]
            if x.vec != 0x21:                   # a byte left alone on both sides is no answer
                bad = [(m, v, w) for m, v, w in bad if m not in x.r or any(
                    ((v ^ w) >> b & 255) and not ((v ^ x.r[m]) >> b & 255 == 0 == (w ^ y.r[m]) >> b & 255) for b in (0, 8))]
            if bad and x.vec == 0x21:
                if x.fn == 0x35 and all(0 < c.ans["es"] < 0x100 or c.ans["es"] >= 0xC000 for c in (x, y)):
                    bad = []                    # each machine's own BIOS or DOS
                elif x.fn == 0x48 and len(bad) == 1 and bad[0][2] >= bad[0][1]:
                    bad = []                    # we have more memory left
            if len(p) != len(q) and p and q and not bad:
                bad = [("answers in", len(p), len(q))]
            if not bad:
                continue
            tag = (x.key()[:2], tuple(m for m, _, _ in bad))
            seen[tag] += 1
            if seen[tag] > 2:
                continue
            n += 1
            if n <= most:
                print(f"  {x.show()}\n      " + "  ".join(f"{m}: DOSBox-X {v:X}, DosAT {w:X}" for m, v, w in bad))
    for tag, c in seen.items():
        if c > 2:
            print(f"  ... {tag[0][0]:02X} {tag[0][1]:X} {'/'.join(tag[1])}: {c} times in all")
    if not seen:
        print("  none")
    print("\n(2) Where the calls part")
    parts = [o for o in sm.get_opcodes() if o[0] != "equal"]
    for _, i1, i2, j1, j2 in parts[:most // 2]:
        if i1:
            print(f"  after call {i1}/{j1}: {d[i1 - 1].show()}")
        for who, c in (("DOSBox-X", d[i1:i2]), ("DosAT   ", a[j1:j2])):
            for x in c[:4]:
                print(f"      {who} {x.show()}")
            if len(c) > 4:
                print(f"      {who} ... {len(c)} calls")
    print(f"  {len(parts)} places")
    print("\n(3) The last calls")
    for who, c in (("DOSBox-X", d), ("DosAT   ", a)):
        for x in c[-4:]:
            print(f"      {who} {x.show()}")


def read_dos(path):
    """(the .dos without its autoexec, the autoexec's lines, button -> key)"""
    keep, auto, pad, sec = [], [], {}, ""
    for line in open(path, encoding="utf-8", errors="replace"):
        m = re.match(r"\s*\[(\w+)\]", line)
        sec = m.group(1).lower() if m else sec
        if sec == "autoexec":
            if not m and line.strip():
                auto.append(line.strip())
            continue
        keep.append(line)
        m = re.match(r"\s*(\w+)\s*=\s*([^;\s]+)", line)
        if m and sec == "gamepad":
            pad[m.group(1).lower()] = m.group(2).lower()
    return "".join(keep), auto, pad


def in_dosbox(args, tmp, src, auto, keys, pad):
    c = os.path.join(tmp, "c")
    shutil.copytree(src, c)
    shutil.copy(os.path.join(tmp, "CALLTRC.COM"), c)
    typed, t = [], 1
    for at, b in keys:
        at = max(int(round(at)), t)
        k = pad.get(b, b)
        typed += [","] * (at - t) + [DOSKEY.get(k, k)]
        t = at + 1
    lines = [f"mount c {c}", "c:"] + (["autotype -w 1 -p 1 " + " ".join(typed)] if typed else [])
    with open(os.path.join(tmp, "c.conf"), "w") as f:
        f.write(f"[dosbox]\nmachine={args.machine}\nmemsize=8\nstartbanner=false\nquit warning=false\n"
                f"[cpu]\ncputype=386\ncore=normal\ncycles=fixed {args.cycles}\n[sblaster]\nsbtype=sb16\n"
                "[dos]\nver=5.0\n[log]\nlogfile=/dev/null\n[autoexec]\n"
                + "\n".join(lines + ["\\CALLTRC.COM"] + (["loadfix"] if args.loadfix else []) + auto + ["exit"]) + "\n")
    env = dict(os.environ, SDL_VIDEODRIVER="dummy", SDL_AUDIODRIVER="dummy")
    top = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(args.dosbox))))
    for r, _, _ in os.walk(top):
        if r.endswith("x86_64-linux-gnu"):
            env["LD_LIBRARY_PATH"] = r
            break
    try:                    # some titles outlive -time-limit: what they logged until then is good
        subprocess.run([args.dosbox, "-conf", "c.conf", "-nogui", "-nomenu", "-time-limit", str(args.secs)], cwd=tmp,
                       env=env, stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                       timeout=args.secs + 10)
    except subprocess.TimeoutExpired:
        print("DOSBox-X was stopped by us")
    with open(os.path.join(c, "CALLS.LOG"), "rb") as f:
        return f.read()


def in_dosat(args, tmp, src, name, rest, auto, keys):
    from scripts.common import tier2_media
    from scripts.common.elf import get_symbols
    from scripts.common.target import Image, open_target
    fw = tier2_media.firmware_dir(args.firmware_dir)
    content = os.path.join(tmp, "content")
    shutil.copytree(os.path.join(os.path.dirname(os.path.abspath(fw)), "sd_content"), content)
    d = os.path.join(content, "dos", name)
    shutil.copytree(src, d)
    shutil.copy(os.path.join(tmp, "CALLTRC.COM"), d)
    rom = os.path.join(tmp, name + ".dos")
    with open(rom, "w") as f:
        f.write(rest.rstrip() + "\n[autoexec]\n\\CALLTRC.COM\n" + "\n".join(auto) + "\n")
    start = 6.0                                 # the launcher's two presses, and the core
    args.timeline = os.path.join(tmp, "keys.tl")
    with open(args.timeline, "w") as f:
        f.write("4.0 press a\n5.0 press a\n")
        f.writelines(f"{start + t:.1f} press {b}\n" for t, b in keys)
        f.write(f"{start + args.secs - 2:.1f} screenshot end.png\n{start + args.secs:.1f} quit\n")
    sd = os.path.join(tmp, "sd.img")
    subprocess.run([sys.executable, "scripts/sdcard.py", "--image", sd, "--core", args.core, "--rom", rom,
                    "--content", content], check=True, stdout=subprocess.DEVNULL, cwd=ROOT)
    runner = open_target(args, Image(bank1=os.path.join(fw, "qemu_bank1.bin"), bank2=os.path.join(fw, "qemu_bank2.bin"),
                                     extflash=os.path.join(fw, "extflash.bin"), sdcard=sd, elf=args.elf, intflash_bank=1))
    out = os.path.join(tmp, "CALLS.LOG")
    magic = get_symbols(args.elf)["core_magic"]
    ran = False
    try:
        runner.start()
        end = time.time() + start + args.secs - 1
        while time.time() < end:
            time.sleep(1)
            try:
                ran = ran or runner.backend.read_uint32(magic) == 0x54494E59
            except Exception:
                break
            if ran:
                time.sleep(max(0, end - time.time()))
        if not ran:
            print("DosAT: the core never ran")
        subprocess.run(["mcopy", "-o", "-i", runner.sdcard.spec, f"::/dos/{name}/CALLS.LOG", out], check=False)
    finally:
        runner.stop()
    return open(out, "rb").read() if os.path.exists(out) else b""


def main():
    from scripts.common.target import add_target_args
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    add_target_args(p)
    p.add_argument("title", help="the title's .dos on a card (its folder is ../../dos/TITLE)")
    p.add_argument("--dosbox", help="the dosbox-x program")
    p.add_argument("--save", help="run DOSBox-X alone and keep its log in this file")
    p.add_argument("--ref", help="a log kept by --save, in place of DOSBox-X; DosAT's goes beside it (.at)")
    p.add_argument("--keys", default="", help="SECONDS:button,...")
    p.add_argument("--loadfix", action="store_true",
                   help="DOSBox-X loads the title above 64 KB ('Packed file is corrupt': a log of 7 records)")
    p.add_argument("--cmd", help="what to run, in place of the title's autoexec")
    p.add_argument("--secs", type=int, default=30, help="seconds of the title, up to 50")
    p.add_argument("--cycles", type=int, default=20000, help="DOSBox-X's speed")
    p.add_argument("--machine", default="vgaonly", help="DOSBox-X's card")
    p.add_argument("--most", type=int, default=24, help="differences printed")
    p.add_argument("--core", default="build/dosat.bin", help="the packed core, its modules beside it in dosat/")
    p.add_argument("--elf", default="build/core/dos_core.elf")
    p.add_argument("--firmware-dir", default="references/game-and-watch-retro-go-sd/build")
    args = p.parse_args()
    if not args.dosbox and not args.ref:
        p.error("--dosbox PROGRAM or --ref FILE")
    args.secs = min(args.secs, 50)
    name = os.path.splitext(os.path.basename(args.title))[0]
    src = os.path.join(os.path.dirname(os.path.abspath(args.title)), "..", "..", "dos", name)
    rest, auto, pad = read_dos(args.title)
    if args.cmd:
        auto = args.cmd.split(";")
    elif not auto:
        bat = [f for f in os.listdir(src) if f.upper() == "AUTOEXEC.BAT"]
        if not bat:
            p.error("no [autoexec] and no AUTOEXEC.BAT: say --cmd")
        auto = [x.strip() for x in open(os.path.join(src, bat[0]), encoding="cp437") if x.strip()]
    keys = sorted((float(t), b.strip().lower()) for t, b in (k.split(":") for k in args.keys.split(",") if k))
    os.makedirs(os.path.join(ROOT, "build", "run"), exist_ok=True)
    tmp = tempfile.mkdtemp(prefix="trace-", dir=os.path.join(ROOT, "build", "run"))

    def clean():
        if not args.keep_temp:
            shutil.rmtree(tmp, ignore_errors=True)
    atexit.register(clean)
    subprocess.run(["nasm", "-f", "bin", "-o", os.path.join(tmp, "CALLTRC.COM"),
                    os.path.join(ROOT, "tests", "guest", "calltrace.asm")], check=True)
    pad = {"start": "enter", "select": "space", "time": "esc", **pad}
    raw = open(args.ref, "rb").read() if args.ref else in_dosbox(args, tmp, src, auto, keys, pad)
    if args.save:
        open(args.save, "wb").write(raw)
        return
    d = read_log(raw)
    at = in_dosat(args, tmp, src, name, rest, auto, keys)
    if args.ref:
        open(os.path.splitext(args.ref)[0] + ".at", "wb").write(at)
    a = read_log(at)
    report(d, a, args.most)


if __name__ == "__main__":
    main()
