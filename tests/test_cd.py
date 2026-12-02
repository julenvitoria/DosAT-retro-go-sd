#!/usr/bin/env python3
"""
Tier-1 check of the CD-ROM drive (x86_cd.c): drive D: and MSCDEX, from GUEST
code, against an image the test builds.

The image is ISO 9660 written by scripts/common/iso9660.py, so every byte the
guest reads back is the test's own. It is served three ways -- a .iso
(2,048-byte sectors), a raw MODE1 .bin and a raw MODE2/XA .bin (2,352-byte
sectors, user data 16 and 24 bytes in) -- and the same guest program must see
the same drive through each. A fourth run hands the drive an image with no
volume descriptor: the mount must refuse it and MSCDEX must then be ABSENT
(BX=0 after AX=1500h), which is the negative control for the whole arm.

The guest is tests/guest/cdtest.asm, assembled here with nasm and loaded at
0000:3000. It appends its results at 0000:6000; RESULTS below names them in
order. A FAT12 floppy is mounted underneath, so a C: request and a D: request
in the same program can be told apart -- the CD must take its own letter and
leave every other one to the hard-disk path.
"""
import argparse
import os
import subprocess
import sys
import tempfile
import time

sys.path.insert(0, ".")
from scripts.common.runner import add_runner_args, build_and_create_runner
from scripts.common.elf import get_symbols
from scripts.common.fat12 import build_image
from scripts.common.iso9660 import build_iso, to_raw

CF = 0x0001
RES = 0x6000
BUF = 0x7000
IMG_OFF = 0x80000          # tests/main.c CDT_IMG_OFF

README = b"Hola desde el CD.\r\n" * 3
LEVEL1 = bytes(((i * 13 + 5) & 0xFF) for i in range(5000))
TEST_INI = b"[c]\r\nsoy el disco duro\r\n"

RESULTS = [
    "1500 drives", "1500 letter", "150B ax", "150B bx", "150C version",
    "150D list",
    "open handle", "open fl", "read n", "read fl", "seek pos", "seek fl",
    "read4 n", "read4 fl", "seek end", "seek end fl", "close ax", "close fl",
    "open level", "open level fl", "read3000 n", "read3000 fl",
    "nope ax", "nope fl", "rw ax", "rw fl", "create ax", "create fl",
    "find1 ax", "find1 fl", "find2 ax", "find2 fl", "find3 ax", "find3 fl",
    "finddat ax", "finddat fl", "dat attr", "dat size",
    "lastdrive", "curdrive D", "chdir ax", "chdir fl", "getcwd ax", "getcwd fl",
    "rel open", "rel open fl", "c open", "c open fl", "chdir up ax",
    "chdir up fl", "cwd root", "curdrive after", "readme on C ax",
    "readme on C fl",
    "1508 ax", "1508 fl", "1510 status", "1510 volsize", "36 spc", "36 free",
    "36 bps", "4409 dx",
]


def assemble():
    src = os.path.join("tests", "guest", "cdtest.asm")
    os.makedirs(os.path.join("build", "run"), exist_ok=True)
    with tempfile.TemporaryDirectory(dir=os.path.join("build", "run")) as d:
        out = os.path.join(d, "cdtest.bin")
        subprocess.run(["nasm", "-f", "bin", "-o", out, src], check=True)
        with open(out, "rb") as f:
            return f.read()


def run_once(b, syms, img, code):
    ram = syms["test_ram"]
    assert len(img) <= 0x10000, "the harness holds 64 KB of image"
    b.write_memory(ram + IMG_OFF, img)
    b.write_uint32(syms["cdtest_img_len"], len(img))
    b.write_memory(ram + 0x3000, code)
    b.write_memory(ram + RES, bytes(2 * len(RESULTS)))
    b.write_memory(ram + BUF, bytes(0x2800))
    b.write_uint32(syms["run_cdtest_flag"], 1)
    for _ in range(400):
        if b.read_uint32(syms["run_cdtest_flag"]) == 0:
            break
        time.sleep(0.05)
    else:
        return None
    r = [b.read_uint32(syms["cdtest_r"] + 4 * i) for i in range(4)]
    raw = bytes(b.read_memory(ram + RES, 2 * len(RESULTS)))
    w = {n: raw[2 * i] | (raw[2 * i + 1] << 8) for i, n in enumerate(RESULTS)}
    buf = bytes(b.read_memory(ram + BUF, 0x2800))
    return r, w, buf


def check(label, r, w, buf, iso):
    ok = True

    def fail(msg):
        nonlocal ok
        print(f"FAIL [{label}]: {msg}")
        ok = False

    def name(off):
        return buf[off:off + 13].split(b"\0")[0].decode("ascii", "replace")

    mount, fmount, exit_reason, reads = r[1], r[0], r[2], r[3]
    print(f"\n[{label}] f_mount {fmount}, x86_cd_mount {mount if mount < 0x80000000 else mount - (1 << 32)}, "
          f"exit {exit_reason}, sectors read {reads}")
    for n in RESULTS:
        print(f"  {n:<16} 0x{w[n]:04x}")
    if fmount != 0:
        fail("the floppy underneath did not mount")
    if mount != 0:
        fail("the image did not mount")
        return False

    exp = {
        "1500 drives": 1, "1500 letter": 3, "150B bx": 0xADAD,
        "150C version": 0x0215, "150D list": 3,
        "read n": len(README), "seek pos": 5, "read4 n": 4,
        "seek end": len(README), "read3000 n": 3000,
        "nope ax": 2, "rw ax": 5, "create ax": 5, "find3 ax": 0x12,
        "dat attr": 0x01, "dat size": len(LEVEL1) & 0xFFFF,
        "lastdrive": 5, "curdrive D": 3, "1510 status": 0x0100,
        "1510 volsize": (len(iso) // 2048) & 0xFFFF, "36 free": 0,
        "36 bps": 2048, "4409 dx": 0x1000, "readme on C ax": 2, "cwd root": 0,
    }
    for k, v in exp.items():
        if w[k] != v:
            fail(f"{k} = 0x{w[k]:04x}, expected 0x{v:04x}")
    for k in ("open", "read", "seek", "read4", "seek end", "close",
              "open level", "read3000", "find1", "find2", "finddat",
              "chdir", "getcwd", "rel open", "c open", "chdir up", "1508"):
        key = k + (" fl" if k + " fl" in w else "")
        if w[key] & CF:
            fail(f"{k} set CF")
    for k in ("nope", "rw", "create", "find3", "readme on C"):
        if not w[k + " fl"] & CF:
            fail(f"{k} did not set CF")
    if w["150B ax"] == 0:
        fail("AX=150Bh says D: is not a CD")
    if w["open handle"] < 5 or w["rel open"] < 5:
        fail("a CD handle is below 5")
    if w["curdrive after"] == 3:
        fail("selecting C: left the CD current")
    if buf[:len(README)] != README:
        fail("README.TXT read back wrong")
    if buf[0x400:0x404] != README[5:9]:
        fail("the 4 bytes after the seek are wrong")
    if buf[0x1000:0x1000 + 3000] != LEVEL1[:3000]:
        first = next(i for i in range(3000) if buf[0x1000 + i] != LEVEL1[i])
        fail(f"LEVEL1.DAT differs at {first} (a read across a sector)")
    found = sorted([name(0x900), name(0x910)])
    if found != ["DATA", "README.TXT"]:
        fail(f"FindFirst/Next on D:\\*.* gave {found}")
    if name(0x920) != "LEVEL1.DAT":
        fail(f"D:\\DATA\\*.DAT gave {name(0x920)!r}")
    if name(0x940) != "DATA":
        fail(f"AH=47h after CD DATA gave {name(0x940)!r}")
    if buf[0x2001:0x2006] != b"CD001":
        fail("AX=1508h did not read the volume descriptor")
    return ok


def main(args):
    code = assemble()
    files = {"README.TXT": README, "DATA/LEVEL1.DAT": LEVEL1}
    iso = build_iso(files, volume_id="TESTCD")
    floppy = build_image([("TEST.INI", TEST_INI)])
    runner = build_and_create_runner(args)
    try:
        runner.start()
        b = runner.backend
        syms = get_symbols("test_core.elf")
        for n in ("run_cdtest_flag", "cdtest_r", "cdtest_img_len",
                  "dosfile_img", "test_ram"):
            if n not in syms:
                print(f"missing symbol {n} -- rebuild tests/main.c")
                return False
        time.sleep(0.5)
        b.write_memory(syms["dosfile_img"], floppy)
        ok = True
        for label, img in (("iso", iso), ("bin mode1", to_raw(iso, 1)),
                           ("bin mode2", to_raw(iso, 2))):
            got = run_once(b, syms, img, code)
            if got is None:
                print(f"FAIL [{label}]: the arm never completed")
                return False
            if not check(label, *got, iso):
                ok = False

        # Negative control: no volume descriptor, so no drive and no MSCDEX.
        got = run_once(b, syms, bytes(len(iso)), code)
        if got is None:
            print("FAIL [blank]: the arm never completed")
            return False
        r, w, _ = got
        print(f"\n[blank] x86_cd_mount {r[1] - (1 << 32) if r[1] >= 0x80000000 else r[1]}, "
              f"1500 drives {w['1500 drives']}, open D: 0x{w['open handle']:04x}")
        if r[1] == 0:
            print("FAIL [blank]: an image with no volume descriptor mounted")
            ok = False
        if w["1500 drives"] != 0:
            print("FAIL [blank]: MSCDEX answered with no CD mounted")
            ok = False
        if not w["open fl"] & CF:
            print("FAIL [blank]: D:\\README.TXT opened with no CD mounted")
            ok = False
        print("\nPASS" if ok else "\nFAIL")
        return ok
    finally:
        runner.stop()


if __name__ == "__main__":
    p = argparse.ArgumentParser(description=__doc__)
    add_runner_args(p)
    sys.exit(0 if main(p.parse_args()) else 1)
