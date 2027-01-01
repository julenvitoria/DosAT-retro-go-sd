#!/usr/bin/env python3
"""
Tier-1 check of what x86_hostfs.c remembers of the card: the last names asked
for (seen[]) and the last file closed, kept open (the GHOST).

The guest (tests/guest/lookups.asm, run by tests/main.c's CD arm) asks for the
same names over and over and, in between, creates, writes, grows, renames,
truncates and deletes what it asked for: every answer must be the card's own.
Its middle is the loop Duke Nukem 2 loads a level with, and there the COUNT is
what is checked: hostio_card_walks, the card's folders read for a name. Without
the two it is more than 160 for the whole guest (--negative expects that, to
run against a core built without them).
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

RES = 0x6000
IMG_OFF = 0x80000          # tests/main.c CDT_IMG_OFF
AB, INI = 0x4241, 0x745B   # "AB", "[t"
WALKS = 90

RESULTS = [
    ("none attr", 0xFF02), ("none attr again", 0xFF02), ("none open", 0xFF02),
    ("made attr", None), ("made open", 1), ("made reads", AB), ("made size", 2),
    ("20 pictures", 60),
    ("pack rw", 1), ("pack ro", 1), ("pack reads what was written", AB),
    ("pack rw again", 1), ("pack size", 64), ("pack open", 1), ("pack grown", 66),
    ("renamed: the old name", 0xFF02), ("the new name", 1), ("its bytes", AB),
    ("truncated open", 1), ("truncated size", 0),
    ("deleted attr", 0xFF02), ("deleted open", 0xFF02),
    ("no folder", 0xFF02), ("folder", 0x10), ("folder gone", 0xFF02),
    ("first open", 1), ("second open", 1), ("second reads", INI), ("first reads", AB),
    ("third open", 1), ("third reads", INI),
    ("save: open", 1), ("save: attr", None), ("settings: open", 1),
]


def on_card(img, name):
    """The bytes of a root file of the FAT12 image, as its directory entry says."""
    spc, rsv, nfat = img[13], int.from_bytes(img[14:16], "little"), img[16]
    nroot, spf = int.from_bytes(img[17:19], "little"), int.from_bytes(img[22:24], "little")
    fat, root = rsv * 512, (rsv + nfat * spf) * 512
    data = root + nroot * 32
    base, ext = name.split(".")
    want = base.ljust(8).encode() + ext.ljust(3).encode()
    for e in range(root, data, 32):
        if img[e:e + 11] != want:
            continue
        c, size, out = int.from_bytes(img[e + 26:e + 28], "little"), int.from_bytes(img[e + 28:e + 32], "little"), b""
        while len(out) < size and 2 <= c < 0xFF0:
            at = data + (c - 2) * spc * 512
            out += img[at:at + spc * 512]
            v = int.from_bytes(img[fat + c * 3 // 2:fat + c * 3 // 2 + 2], "little")
            c = v >> 4 if c & 1 else v & 0xFFF
        return out[:size]
    return None


def assemble():
    os.makedirs(os.path.join("build", "run"), exist_ok=True)
    with tempfile.TemporaryDirectory(dir=os.path.join("build", "run")) as d:
        out = os.path.join(d, "lookups.bin")
        subprocess.run(["nasm", "-f", "bin", "-o", out, os.path.join("tests", "guest", "lookups.asm")], check=True)
        with open(out, "rb") as f:
            return f.read()


def main(args):
    code = assemble()
    pack = bytes(b for i in range(32) for b in (i, i))
    floppy = build_image([("TEST.INI", b"[t]\r\n"), ("PACK.CMP", pack)])
    runner = build_and_create_runner(args)
    try:
        runner.start()
        b = runner.backend
        syms = get_symbols("test_core.elf")
        time.sleep(0.5)
        ram = syms["test_ram"]
        b.write_memory(syms["dosfile_img"], floppy)
        blank = bytes(2048 * 20)
        b.write_memory(ram + IMG_OFF, blank)
        b.write_uint32(syms["cdtest_img_len"], len(blank))
        b.write_uint32(syms["cdtest_writable"], 1)
        b.write_memory(ram + 0x3000, code)
        b.write_memory(ram + RES, bytes(2 * len(RESULTS) + 2))
        b.write_uint32(syms["run_cdtest_flag"], 1)
        for _ in range(400):
            if b.read_uint32(syms["run_cdtest_flag"]) == 0:
                break
            time.sleep(0.05)
        else:
            print("FAIL: the arm never completed")
            return False
        mounted = b.read_uint32(syms["cdtest_r"])
        raw = bytes(b.read_memory(ram + RES, 2 * len(RESULTS) + 2))
        card = bytes(b.read_memory(syms["dosfile_img"], len(floppy)))
        walks = b.read_uint32(syms["hostio_card_walks"])
        ghosts = b.read_uint32(syms["x86_hostfs_ghosts"]) if "x86_hostfs_ghosts" in syms else 0
    finally:
        runner.stop()

    ok = mounted == 0
    for i, (n, want) in enumerate(RESULTS):
        got = raw[2 * i] | raw[2 * i + 1] << 8
        bad = got >= 0xFF00 if want is None else got != want
        ok &= not bad
        print(f"  {n:<28} 0x{got:04x}" + (f"  FAIL, expected {'an attribute' if want is None else hex(want)}" if bad else ""))
    print(f"  the card's folders read {walks} times; {ghosts} opens found their file still open")
    for n, want in (("NONE.DAT", b"SVSVSV"), ("TEST.INI", b"SV]\r\n"), ("PACK.CMP", None), ("NEW.CMP", None)):
        got = on_card(card, n)
        ok &= got == want
        print(f"  on the card, {n:<9} {got!r}" + ("" if got == want else f"  FAIL, expected {want!r}"))
    if args.negative:
        ok &= walks > 160
    else:
        ok &= walks < WALKS and ghosts >= 19
    print("\nPASS" if ok else "\nFAIL")
    return ok


if __name__ == "__main__":
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--negative", action="store_true", help="the core has neither: the walks must show it")
    add_runner_args(p)
    sys.exit(0 if main(p.parse_args()) else 1)
