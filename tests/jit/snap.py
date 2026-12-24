#!/usr/bin/env python3
"""snap.py -- a memory image and the registers of a DOS title in the middle of
play, for `bench.py frame`.

  snap.py IMG NAME [--at 200] [--mem 9] [--keys "up 4000"]
          [--steps "run 170; key ret 200; run 90"]      menus first (record.py's
                       steps: million instructions, key and milliseconds), then --at

Runs IMG (a raw disk image that starts the title by itself, such as
build/run/jit/qemu/demo1.img) under qemu-system-i386 for --at million guest
instructions (counted by tests/record/blocks.c, as record.py does), stops
it where EIP is in flat 32-bit code above 1 MB, and writes NAME.snap: zlib of
the RAM, after a JSON line with the registers. Needs no display and no network;
the disk image is opened with snapshot=on and never written.
"""
import argparse, json, mmap, os, re, socket, struct, subprocess, sys, time, zlib
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "record"))
import record


def snap(img, out, at=200.0, mem=9, keys=(), steps="", wall=170.0, log=print):
    img = Path(img).resolve(); out = Path(out).resolve()
    ctlf, sock, ram = (Path(f"{out}.{x}") for x in ("ctl", "mon", "ram"))
    ctlf.write_bytes(b"\0" * 4096); fd = os.open(ctlf, os.O_RDWR); ctl = mmap.mmap(fd, 4096); os.close(fd)
    if sock.exists(): sock.unlink()
    p = subprocess.Popen(["qemu-system-i386", "-accel", "tcg", "-m", str(mem), "-icount", "shift=8,sleep=off", "-display", "none", "-vga", "std",
        "-serial", "none", "-parallel", "none", "-net", "none", "-audiodev", "none,id=a0", "-device", "sb16,audiodev=a0", "-device", "adlib,audiodev=a0",
        "-drive", f"file={img},format=raw,if=ide,snapshot=on", "-monitor", f"unix:{sock},server,nowait",
        "-plugin", f"{record.plugin('blocks')},ctl={ctlf},out={out}", "-no-reboot", "-S"], cwd=str(out.parent), stderr=subprocess.DEVNULL)
    t0 = time.time(); insns = lambda: struct.unpack_from("<Q", ctl, 0)[0]
    try:
        s = socket.socket(socket.AF_UNIX)
        for _ in range(100):
            try: s.connect(str(sock)); break
            except OSError: time.sleep(0.05)
        s.settimeout(30)

        def rd():
            b = b""
            while not b.endswith(b"(qemu) "): b += s.recv(65536)
            return b.decode(errors="replace")

        def hmp(c): s.sendall((c + "\n").encode()); return rd()
        rd(); pend = []

        def go(m):
            end = insns() + int(m * 1e6); hmp("cont")
            while pend: hmp("sendkey " + pend.pop(0))
            while insns() < end:
                if p.poll() is not None or time.time() - t0 > wall: raise RuntimeError("QEMU did not get there")
                time.sleep(0.0005)
            hmp("stop")
        for x in (x.split() for x in steps.split(";") if x.strip()):
            if x[0] == "run": go(float(x[1]))
            elif x[0] == "key": pend.append(" ".join(x[1:]))
            else: raise SystemExit("steps: run N, or key K MS")
        pend += keys; go(at)
        for _ in range(400):
            t = hmp("info registers"); g = lambda n: int(re.search(rf"\b{n}\s*=\s*([0-9a-fA-F]+)", t).group(1), 16)
            cs = re.search(r"CS =(\w+) (\w+) (\w+) (\w+)", t).groups(); eip = g("EIP")
            if eip > 0x100000 and int(cs[1], 16) == 0 and int(cs[3], 16) & 0x400000: break
            go(0.01)
        else: raise RuntimeError("no flat 32-bit code seen")
        regs = {n.lower(): g(n) for n in ("EAX", "EBX", "ECX", "EDX", "ESI", "EDI", "EBP", "ESP", "EIP", "EFL")}
        segs = {n: re.search(rf"{n} =(\w+) (\w+) (\w+) (\w+)", t).groups() for n in ("ES", "CS", "SS", "DS", "FS", "GS")}
        r = hmp(f"pmemsave 0 {mem << 20:#x} \"{ram}\"")
        if not ram.exists(): raise RuntimeError("pmemsave: " + r)
        d = ram.read_bytes()
        tab = {n: re.search(rf"{n}=\s*(\w+) (\w+)", t).groups() for n in ("GDT", "IDT")}
        head = {"img": img.name, "insns": insns(), "mem": mem, "regs": regs, "segs": segs, "tables": tab, "cr0": g("CR0"), "cr3": g("CR3")}
        Path(f"{out}.snap").write_bytes(json.dumps(head).encode() + b"\n" + zlib.compress(d, 6))
        log(f"{out}.snap: {insns() / 1e6:.1f} M instructions, eip={regs['eip']:08x} efl={regs['efl']:x} ss={segs['SS'][:2]} ds={segs['DS'][:2]} cr0={head['cr0']:x}")
        s.sendall(b"quit\n")
        try: p.wait(10)
        except subprocess.TimeoutExpired: p.kill()
    finally:
        if p.poll() is None: p.kill(); p.wait()
        for f in (ctlf, sock, ram, Path(f"{out}.trz"), Path(f"{out}.bbs")):
            if f.exists(): f.unlink()


def load(path):
    d = Path(path).read_bytes(); n = d.index(b"\n"); return json.loads(d[:n]), zlib.decompress(d[n + 1:])


def data_file(img):
    """(name, bytes) of the biggest .WAD on the image (or the biggest file of all): what a game reads in play."""
    if not Path(img).exists():                          # deleted since: the file itself, IMG.wad (a link to the game's folder will do)
        w = Path(f"{img}.wad").resolve(); return w.name, w.read_bytes()
    f = open(img, "rb"); m = mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ); base = struct.unpack_from("<I", m, 0x1C6)[0] * 512
    bps, spc, res, nf, nroot, _, _, spf = struct.unpack_from("<HBHBHHBH", m, base + 11); fat = base + res * bps; root = fat + nf * spf * bps; data = root + nroot * 32; cl = spc * bps

    n16, n32 = struct.unpack_from("<H", m, base + 19)[0], struct.unpack_from("<I", m, base + 32)[0]
    fat12 = ((n16 or n32) * bps - (data - base)) // cl < 4085

    def after(c):
        if not fat12: return struct.unpack_from("<H", m, fat + 2 * c)[0]
        w = struct.unpack_from("<H", m, fat + c * 3 // 2)[0]; w = w >> 4 if c & 1 else w & 0xFFF; return w | 0xF000 if w >= 0xFF0 else w

    def chain(c):
        while 2 <= c < 0xFFF0: yield data + (c - 2) * cl; c = after(c)

    def files(d, path):
        for i in range(0, len(d), 32):
            e = d[i:i + 32]
            if len(e) < 32 or not e[0]: return
            if e[0] in (0xE5, 0x2E) or e[11] & 8: continue
            n = path + (e[:8].rstrip() + b"." + e[8:11].rstrip()).decode("cp437").rstrip("."); c, size = struct.unpack_from("<HI", e, 26)
            if e[11] & 16: yield from files(b"".join(m[o:o + cl] for o in chain(c)), n + "/")
            else: yield n, c, size
    al = list(files(m[root:data], "")); n, c, size = max(al, key=lambda x: (x[0].endswith(".WAD"), x[2]))
    return n, b"".join(m[o:o + cl] for o in chain(c))[:size]


def playpal(wad):
    """The 768 bytes of a WAD's first palette, or None."""
    if wad[1:4] != b"WAD": return None
    n, at = struct.unpack_from("<II", wad, 4)
    for i in range(n):
        o, s, name = struct.unpack_from("<II8s", wad, at + 16 * i)
        if name.rstrip(b"\0") == b"PLAYPAL": return wad[o:o + 768]


if __name__ == "__main__":
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("img"); ap.add_argument("name"); ap.add_argument("--at", type=float, default=200); ap.add_argument("--mem", type=int, default=9)
    ap.add_argument("--keys", action="append", default=[]); ap.add_argument("--steps", default=""); ap.add_argument("--wall", type=float, default=170)
    a = ap.parse_args(); snap(a.img, a.name, a.at, a.mem, a.keys, a.steps, a.wall)
