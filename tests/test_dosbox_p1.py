#!/usr/bin/env python3
"""
Tier-1 check of the DOS and video BIOS calls brought in from the DOSBox-X
coverage audit (docs/auditoria-dosbox.md, priority 1).

The guest is tests/guest/dosbox1.asm, assembled here with nasm and run by the
CD arm's harness (tests/main.c cdtest_run: code at 0000:3000, a FAT12 floppy
the test builds, INT 10h/21h on the HLE path). The CD image handed to it is
blank, so the drive does not mount and only the floppy answers; the
floppy takes writes (cdtest_writable), as the FCB arm's does.

Each call is checked for what a program reads back -- CF, AX and the register
the call fills -- and the two refusals that matter most to a game's own logic
are checked as refusals: create-new on an existing name (50h) and a second
rmdir (03h), with AH=59h then reporting that last error.

NOT covered here: AH=0Ah (buffered input) blocks for keys, and XMS 3.0 / EMS
4.0 are driven by tests/test_xms.py and tests/test_ems.py.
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

CF = 0x0001
RES = 0x6000
BUF = 0x7000
IMG_OFF = 0x80000          # tests/main.c CDT_IMG_OFF

RESULTS = [
    "mkdir ax", "mkdir fl", "mkdir2 ax", "mkdir2 fl",
    "5B ax", "5B fl", "57 date", "57 fl", "68 ax", "68 fl",
    "5B again ax", "5B again fl",
    "6C open ax", "6C open fl", "6C open cx",
    "6C make ax", "6C make fl", "6C make cx",
    "6C none ax", "6C none fl",
    "5A ax", "5A fl",
    "rmdir ax", "rmdir fl", "rmdir2 ax", "rmdir2 fl",
    "59 ax", "59 bx",
    "1C ax", "1C cx", "1C media", "32 ax", "32 bps",
    "37 dx", "65 upper dx", "65 yes ax", "66 bx", "60 ax", "60 fl",
    "4408 ax", "4408 fl", "54 ax",
    "1130 cx", "1130 es", "1236 ax",
    "0D ax", "101B dx", "101B cx",
    "33 reset", "31 ax", "31 bx", "31 cx", "31 dx", "26 bx", "26 cx", "1E bx",
    "17 cx", "17 dx", "2A ax", "14 cx", "14 dx", "14 es",
    "4A01 bx", "4A01 di", "4A01 es", "1680 ax",
    "11 ax", "11 cx", "1B def", "1B bx", "1B cx", "1B dx", "23 bx",
    "1584 ax", "1584 fl", "1584 dx", "158A ax", "158A fl", "158A dx",
    "154F ax", "154F fl",
    "1D ax", "1D fl", "69 ax", "69 fl", "69 serial", "69 label", "69 fat",
    "440D ax", "440D fl", "440D type", "440D bps",
    "4411y ax", "4411y fl", "4411n ax", "4411n fl", "440DA ax", "440DA fl",
    "4402 ax", "4402 fl",
    "21h05 ax", "21h05 fl", "psp ax", "psp fl", "psp int20", "psp int21",
    "psp files", "psp parent", "62 bx", "fcbren ax", "fcbren fl",
    "fcbren open ax", "fcbren open fl", "fcbren2 ax", "fcbren2 fl",
    "vs size ax", "vs size fl", "vs size bx", "vs save ax", "vs save fl",
    "vs rest ax", "vs rest fl", "vs bda", "vs saved", "vs back",
]


def assemble():
    src = os.path.join("tests", "guest", "dosbox1.asm")
    os.makedirs(os.path.join("build", "run"), exist_ok=True)
    with tempfile.TemporaryDirectory(dir=os.path.join("build", "run")) as d:
        out = os.path.join(d, "dosbox1.bin")
        subprocess.run(["nasm", "-f", "bin", "-o", out, src], check=True)
        with open(out, "rb") as f:
            return f.read()


def main(args):
    code = assemble()
    floppy = build_image([("TEST.INI", b"[t]\r\n")])
    runner = build_and_create_runner(args)
    try:
        runner.start()
        b = runner.backend
        syms = get_symbols("test_core.elf")
        for n in ("run_cdtest_flag", "cdtest_r", "cdtest_img_len",
                  "cdtest_writable", "dosfile_img", "test_ram"):
            if n not in syms:
                print(f"missing symbol {n} -- rebuild tests/main.c")
                return False
        time.sleep(0.5)
        ram = syms["test_ram"]
        b.write_memory(syms["dosfile_img"], floppy)
        blank = bytes(2048 * 20)
        b.write_memory(ram + IMG_OFF, blank)
        b.write_uint32(syms["cdtest_img_len"], len(blank))
        b.write_uint32(syms["cdtest_writable"], 1)
        b.write_memory(ram + 0x3000, code)
        b.write_memory(ram + RES, bytes(2 * len(RESULTS)))
        b.write_memory(ram + BUF, bytes(64))
        b.write_uint32(syms["run_cdtest_flag"], 1)
        for _ in range(400):
            if b.read_uint32(syms["run_cdtest_flag"]) == 0:
                break
            time.sleep(0.05)
        else:
            print("FAIL: the arm never completed")
            return False
        r = [b.read_uint32(syms["cdtest_r"] + 4 * i) for i in range(3)]
        raw = bytes(b.read_memory(ram + RES, 2 * len(RESULTS)))
        w = {n: raw[2 * i] | (raw[2 * i + 1] << 8) for i, n in enumerate(RESULTS)}
        canon = bytes(b.read_memory(ram + BUF, 16)).split(b"\0")[0]
    finally:
        runner.stop()

    print(f"f_mount {r[0]}, exit {r[2]}")
    for n in RESULTS:
        print(f"  {n:<14} 0x{w[n]:04x}")
    print(f"  60h name       {canon!r}")
    ok = True

    def fail(msg):
        nonlocal ok
        print("FAIL: " + msg)
        ok = False

    if r[0] != 0:
        fail("the floppy did not mount")
        return False
    for k in ("mkdir", "5B", "57", "68", "6C open", "6C make", "5A",
              "rmdir", "60", "4408"):
        if w[k + " fl"] & CF:
            fail(f"{k} set CF (AX=0x{w[k + ' ax'] if k + ' ax' in w else 0:04x})")
    for k, err in (("mkdir2", 0x05), ("5B again", 0x50), ("6C none", 0x02),
                   ("rmdir2", 0x03)):
        if not w[k + " fl"] & CF:
            fail(f"{k} succeeded; it must fail with 0x{err:02x}")
        elif w[k + " ax"] != err:
            fail(f"{k} failed with 0x{w[k + ' ax']:02x}, expected 0x{err:02x}")
    exp = {
        "5B ax": None, "6C open cx": 1, "6C make cx": 2, "59 ax": 0x03,
        "1C cx": 512, "32 bps": 512, "1130 cx": 8, "1130 es": 0xF000,
    }
    for k, v in exp.items():
        if v is not None and w[k] != v:
            fail(f"{k} = 0x{w[k]:04x}, expected 0x{v:04x}")
    if w["5B ax"] < 5 or w["5A ax"] < 5:
        fail("a new file's handle is below 5")
    if (w["59 bx"] >> 8) != 0x08:
        fail("AH=59h after a path error must give class 08h (not found)")
    if (w["1C ax"] & 0xFF) in (0, 0xFF):
        fail("AH=1Ch gave no sectors per cluster")
    if (w["1C media"] & 0xFF) not in (0xF0, 0xF8):
        fail(f"AH=1Ch media byte 0x{w['1C media']:02x}")
    if w["32 ax"] & 0xFF:
        fail("AH=32h refused the drive")
    if (w["37 dx"] & 0xFF) != ord("/"):
        fail("AH=37h switch character is not '/'")
    if (w["65 upper dx"] & 0xFF) != ord("A"):
        fail("AH=65h AL=20h did not uppercase 'a'")
    if w["65 yes ax"] != 1:
        fail("AH=65h AL=23h did not read 'y' as yes")
    if w["66 bx"] != 437:
        fail("AH=66h code page is not 437")
    if canon != b"A:\\TEST.INI" and canon != b"C:\\TEST.INI":
        fail(f"AH=60h made {canon!r} of 'test.ini'")
    if w["4408 ax"] != 0:
        fail("IOCTL 4408h: A: must be removable (AX=0)")
    if (w["54 ax"] & 0xFF) != 1:
        fail("AH=54h did not return the verify flag AH=2Eh set")
    if (w["1236 ax"] & 0xFF) != 0x12:
        fail("INT 10h AH=12h BL=36h did not answer AL=12h")
    # The VBIOS module (mods/vbios.c). Red 63 summed to grey is
    # (30*63 + 50) / 100 = 19 in all three guns.
    if (w["0D ax"] & 0xFF) != 0x2A:
        fail(f"INT 10h AH=0Dh read 0x{w['0D ax'] & 0xFF:02x} in mode 13h, expected 0x2a")
    if (w["101B dx"] >> 8) != 19 or w["101B cx"] != 0x1313:
        fail(f"AX=101Bh: DAC 1 reads DH={w['101B dx'] >> 8} CX=0x{w['101B cx']:04x},"
             f" expected 19 and 0x1313")
    # The mouse: MOUSE2 (mods/mouse2.c) and AX=0014h (x86_hle.c).
    for k, v in (("33 reset", 0xFFFF), ("31 ax", 10), ("31 bx", 20), ("31 cx", 300),
                 ("31 dx", 150), ("26 bx", 0), ("26 cx", 300), ("1E bx", 3),
                 ("17 cx", 300), ("17 dx", 100), ("14 cx", 0x1F), ("14 dx", 0x5678),
                 ("14 es", 0x1234), ("4A01 bx", 0), ("4A01 di", 0xFFFF),
                 ("4A01 es", 0xFFFF)):
        if w[k] != v:
            fail(f"{k} = 0x{w[k]:04x}, expected 0x{v:04x}")
    if (w["2A ax"] & 0xFF) != 1:
        fail(f"INT 33h AX=002Ah hide count {w['2A ax'] & 0xFF}, expected 1")
    if w["1680 ax"] & 0xFF:
        fail("INT 2Fh AX=1680h must answer AL=00h")
    if w["57 date"] == 0:
        fail("AH=57h returned a zero date for a file just written")
    # ---- priority 2b (docs/auditoria-dosbox.md): MOUSE2, SYS15, DOS21 ----
    for k, v in (("11 ax", 0x574D), ("11 cx", 1), ("1B def", 50), ("1B bx", 30),
                 ("1B cx", 40), ("1B dx", 60), ("23 bx", 6),
                 ("1584 ax", 0x00F0), ("1584 dx", 0x0201), ("158A ax", 64),
                 ("158A dx", 0), ("154F ax", 0x4F1E), ("1D ax", 0x1D00),
                 # "FAT32": C: is a folder, and x86_hostfs.c shows it as a
                 # FAT32 volume of 32 KB clusters, as on the console.
                 ("69 serial", 0x1234), ("69 label", 0x4F4E), ("69 fat", 0x3233),
                 ("440D type", 0x0105), ("440D bps", 512), ("4411n ax", 1),
                 ("440DA ax", 5), ("4402 ax", 1)):
        if w[k] != v:
            fail(f"{k} = 0x{w[k]:04x}, expected 0x{v:04x}")
    for k, cf in (("1584", 1), ("158A", 0), ("154F", 1), ("1D", 0), ("69", 0),
                  ("440D", 0), ("4411y", 0), ("4411n", 1), ("440DA", 1), ("4402", 1)):
        if (w[k + " fl"] & CF) != cf:
            fail(f"{k}: CF={w[k + ' fl'] & CF}, expected {cf}")
    # ---- the small batch: 03h-05h, 26h (DOS21), 17h (FCB), 1Ch (VBIOS) ----
    for k, v in (("21h05 ax", 0x0577), ("psp int20", 0x20CD), ("psp int21", 0x21CD),
                 ("psp files", 20), ("psp parent", w["62 bx"]),
                 ("vs size bx", 15)):
        if w[k] != v:
            fail(f"{k} = 0x{w[k]:04x}, expected 0x{v:04x}")
    for k, al in (("psp ax", 0xF0), ("fcbren ax", 0), ("fcbren2 ax", 0xFF),
                  ("vs size ax", 0x1C), ("vs save ax", 0x1C), ("vs rest ax", 0x1C)):
        if (w[k] & 0xFF) != al:
            fail(f"{k}: AL=0x{w[k] & 0xFF:02x}, expected 0x{al:02x}")
    if w["fcbren open fl"] & CF:
        fail("AH=17h: REN.INI does not open after renaming TES?.INI to REN.*")
    if (w["vs bda"] & 0xFF) != (w["vs bda"] >> 8):
        fail(f"AH=1Ch saved video mode 0x{w['vs bda'] & 0xFF:02x}, live 0x{w['vs bda'] >> 8:02x}")
    if w["vs saved"] == 0x2211 or w["vs back"] != w["vs saved"]:
        fail(f"AH=1Ch: DAC 1 saved 0x{w['vs saved']:04x}, after restore 0x{w['vs back']:04x}")
    print("\nPASS" if ok else "\nFAIL")
    return ok


if __name__ == "__main__":
    p = argparse.ArgumentParser(description=__doc__)
    add_runner_args(p)
    sys.exit(0 if main(p.parse_args()) else 1)
