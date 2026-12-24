#!/usr/bin/env python3
"""Runs a DOS title under QEMU at the console's speed (icount), drives it by
guest instruction count and records what it does.

  record.py IMG OUT --steps "run 60; shot a; key up 8000; rec 12 30; shot b; quit"
                                       every block run and every access (blocks.c):
                                       OUT.trz, OUT.bbs -- 7 MB for a million
  record.py IMG OUT --pages --steps "run 150; rec 300 1000; quit"
                                       only the 4 KB pages touched (pages.c), for
                                       tests/pager/replay.py: OUT.pag, 130 KB

IMG is a raw disk image that starts the title by itself; it is opened with
snapshot=on and never written. Recordings hold the title's code or its memory:
they stay under build/run/jit/qemu, where IMG and OUT are looked for, and
NEVER go into git.

steps (times in MILLIONS of guest instructions):
  run N        let N million instructions go by
  key K MS     press key K for MS milliseconds of guest time (HMP sendkey)
  rec M N      record up to N million records during M million instructions
  shot NAME    screen capture to OUT-NAME.png
--steps - takes them from stdin, one a line, as they come (a FIFO: look at a
shot, then decide; the machine is stopped in between). Give it a long --wall.
"""
import argparse, mmap, os, socket, struct, subprocess, sys, time
from pathlib import Path

HERE = Path(__file__).resolve().parent


def folder():
    """Where disk images and recordings live: build/run/jit/qemu of the main
    checkout, also from a worktree under build/run/ ($JIT_QEMU_DIR overrides)."""
    if os.environ.get("JIT_QEMU_DIR"):
        return Path(os.environ["JIT_QEMU_DIR"])
    return next((p / "jit" / "qemu" for p in HERE.parents if p.name == "run" and p.parent.name == "build"),
                HERE.parents[1] / "build/run/jit/qemu")


def plugin(name):
    """tests/record/NAME.c as a QEMU plugin, built if it has to be. -> its path"""
    src, so = HERE / f"{name}.c", folder() / f"{name}.so"
    if not so.exists() or so.stat().st_mtime < max(src.stat().st_mtime, (HERE / "qplug.h").stat().st_mtime):
        so.parent.mkdir(parents=True, exist_ok=True)
        subprocess.run(["cc", "-O2", "-shared", "-fPIC", "-o", so, src], check=True)
    return so


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("img"); ap.add_argument("out"); ap.add_argument("--mem", default="9")
    ap.add_argument("--shift", default="8"); ap.add_argument("--steps", required=True)
    ap.add_argument("--pages", action="store_true"); ap.add_argument("--wall", type=float, default=170.0)
    a = ap.parse_args()
    a.img, a.out = (str(folder() / x) for x in (a.img, a.out))
    ctlf = Path(a.out + ".ctl"); ctlf.write_bytes(b"\0" * 4096)
    ctl = mmap.mmap(os.open(ctlf, os.O_RDWR), 4096)
    sock = a.out + ".mon"
    if os.path.exists(sock): os.unlink(sock)
    cmd = ["qemu-system-i386", "-accel", "tcg", "-m", a.mem, "-icount", f"shift={a.shift},sleep=off",
           "-display", "none", "-vga", "std", "-serial", "none", "-parallel", "none", "-net", "none",
           "-audiodev", "none,id=a0", "-device", "sb16,audiodev=a0", "-device", "adlib,audiodev=a0",
           "-drive", f"file={a.img},format=raw,if=ide,snapshot=on", "-monitor", f"unix:{sock},server,nowait",
           "-plugin", f"{plugin('pages' if a.pages else 'blocks')},ctl={ctlf},out={a.out}", "-no-reboot", "-S"]
    p = subprocess.Popen(cmd, cwd=str(Path(a.out).resolve().parent))
    t0 = time.time()
    def insns(): return struct.unpack_from("<Q", ctl, 0)[0]
    s = socket.socket(socket.AF_UNIX)
    for _ in range(100):
        try: s.connect(sock); break
        except OSError: time.sleep(0.05)
    def hmp(c):
        s.sendall((c + "\n").encode()); buf = b""; s.settimeout(20)
        while not buf.endswith(b"(qemu) "): buf += s.recv(65536)
        return buf.decode(errors="replace")
    buf = b""; s.settimeout(20)
    while not buf.endswith(b"(qemu) "): buf += s.recv(65536)
    def shot(n):
        ppm = f"{a.out}-{n}.ppm"; hmp(f"screendump {ppm}"); time.sleep(0.1)
        d = open(ppm, "rb").read(); os.unlink(ppm)
        import zlib
        _, wh, _, px = d.split(b"\n", 3); w, h = map(int, wh.split())
        raw = b"".join(b"\0" + px[y * w * 3:(y + 1) * w * 3] for y in range(h))
        ch = lambda t, b: struct.pack(">I", len(b)) + t + b + struct.pack(">I", zlib.crc32(t + b))
        open(f"{a.out}-{n}.png", "wb").write(b"\x89PNG\r\n\x1a\n" + ch(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0))
            + ch(b"IDAT", zlib.compress(raw)) + ch(b"IEND", b""))
    pend = []          # QEMU drops key events while the machine is stopped: send them after "cont"
    def go(m):
        end = insns() + int(m * 1e6); hmp("cont")
        while pend: hmp(pend.pop(0))
        while insns() < end and p.poll() is None and time.time() - t0 < a.wall: time.sleep(0.002)
        hmp("stop")
    try:
        for st in (x.split() for x in (sys.stdin if a.steps == "-" else a.steps.split(";")) if x.strip()):
            if st[0] == "run": go(float(st[1]))
            elif st[0] == "key": pend.append(f"sendkey {st[1]} {st[2]}")
            elif st[0] == "shot": shot(st[1])
            elif st[0] == "rec":
                struct.pack_into("<II", ctl, 8, 1, int(st[2])); i0 = insns(); go(float(st[1])); struct.pack_into("<I", ctl, 8, 0)
                print(f"rec: {(insns() - i0) / 1e6:.1f} M insns, {struct.unpack_from('<I', ctl, 16)[0]} k records")
            elif st[0] == "quit": break
            print(f"{time.time() - t0:6.1f}s {insns() / 1e6:8.1f} M  {' '.join(st)}", flush=True)
    finally:
        try: s.sendall(b"quit\n")
        except OSError: pass
        try: p.wait(15)
        except subprocess.TimeoutExpired: p.kill()
        for f in (ctlf, sock):
            try: os.unlink(f)
            except OSError: pass


if __name__ == "__main__":
    main()
