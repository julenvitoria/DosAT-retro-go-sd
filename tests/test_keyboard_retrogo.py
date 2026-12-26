#!/usr/bin/env python3
"""
Tier-2 check of scripts/common/keyboard.py, the host's way to TYPE into the
core (console_play.py `type` uses the same module on silicon): the real core
under retro-go in gwemu, a guest that reads seven keys through INT 16h, and
the host typing them into x86_io.kbd_queue over the GDB backend.

What it builds, in build/run/ (deleted afterwards unless --keep-temp):
  KBDT.dsk  a floppy with KBDT.COM (tests/guest/kbdt.asm)
  KBDT.cfg  `[autoexec] KBDT.COM`
and a card carrying them.

The keys are "aZk!x{F1}{UP}{ENTER}" -- a letter, Shift + letter, a digit,
Shift + symbol, a function key, an E0-prefixed arrow and Enter -- so every
shape of code keyboard.py writes reaches the guest's BIOS once. The guest
skips what comes before the "a" and every space (the launch timeline's A presses
arrive as one, late when the host is busy) and parks with AX=C0DEh, or AX=BADn and BX = what key n came back as.

The same guest then hooks INT 16h with its own key queue and reads it through
INT 21h AH=0Bh/08h/01h (BAD8..BADE): a DOS asks INT 16h for those, so a
program that serves keys from its own INT 16h (California Games reads its
ENTER NAME with getch()) is answered from that hook, not from the BIOS ring.

And INT 15h is hooked from the start: INT 09h asks its AH=4Fh about every byte
(Grand Prix drives by it). A "k" typed for the "1" comes back as one, an "x"
more never arrives, and AX and the stack are as they were (BADF).

    python3 tests/test_keyboard_retrogo.py [--keep-temp]
"""
import argparse
import atexit
import os
import shutil
import subprocess
import sys
import tempfile
import time

sys.path.append(os.path.abspath(os.path.join(os.path.dirname(__file__), "..")))
from scripts.common.target import Image, add_target_args, open_target  # noqa: E402
from scripts.common.elf import get_symbols                            # noqa: E402
from scripts.common.rglog import dump_log                             # noqa: E402
from scripts.common import tier2_media                                # noqa: E402
from scripts.common.fat12 import build_image                          # noqa: E402
from scripts.common.keyboard import type_text                         # noqa: E402

CORE_MAGIC = 0x54494E59
KEYS = "aZk!x{F1}{UP}{ENTER}"             # the guest's INT 15h hook makes the k a 1 and keeps the x


def main():
    p = argparse.ArgumentParser(description=__doc__,
                                formatter_class=argparse.RawDescriptionHelpFormatter)
    add_target_args(p)
    p.add_argument("--firmware-dir",
                   default="references/game-and-watch-retro-go-sd/build")
    p.add_argument("--elf", default="build/core/dos_core.elf")
    args = p.parse_args()
    fw = tier2_media.firmware_dir(args.firmware_dir)
    fw_root = os.path.dirname(os.path.abspath(fw))
    if args.timeline is None:
        args.timeline = "timelines/start-preselected-game.tl"
    for need in ("dosat.bin", args.elf, os.path.join(fw, "qemu_bank1.bin")):
        if not os.path.exists(need):
            sys.exit(f"missing {need} -- make -f Makefile.core pack")

    os.makedirs(os.path.join("build", "run"), exist_ok=True)
    tmp = tempfile.mkdtemp(prefix="kbdt-", dir=os.path.join("build", "run"))

    def clean():
        if not args.keep_temp:
            shutil.rmtree(tmp, ignore_errors=True)
    atexit.register(clean)

    runner = None
    try:
        com = os.path.join(tmp, "KBDT.COM")
        subprocess.run(["nasm", "-f", "bin", "-o", com,
                        os.path.join("tests", "guest", "kbdt.asm")], check=True)
        with open(com, "rb") as f:
            com_bytes = f.read()
        dsk = os.path.join(tmp, "KBDT.dsk")
        with open(dsk, "wb") as f:
            f.write(build_image([("KBDT.COM", com_bytes)]))
        with open(os.path.join(tmp, "KBDT.cfg"), "w") as f:
            f.write("[autoexec]\nKBDT.COM\n")
        sd = os.path.join(tmp, "sd.img")
        subprocess.run([sys.executable, "scripts/sdcard.py", "--image", sd,
                        "--core", "dosat.bin", "--rom", dsk,
                        "--content", os.path.join(fw_root, "sd_content")],
                       check=True, stdout=subprocess.DEVNULL)

        syms = get_symbols(args.elf)
        for n in ("core_magic", "core_ready", "cpu_state_ptr", "x86_io",
                  "IO_KBD_QUEUE", "IO_KBD_HEAD", "IO_KBD_TAIL"):
            if n not in syms:
                sys.exit(f"symbol {n} not in {args.elf}")

        image = Image(bank1=os.path.join(fw, "qemu_bank1.bin"),
                      bank2=os.path.join(fw, "qemu_bank2.bin"),
                      extflash=os.path.join(fw, "extflash.bin"),
                      sdcard=sd, elf=args.elf, intflash_bank=1)
        runner = open_target(args, image)
        runner.start()
        b = runner.backend
        deadline = time.time() + 25
        while time.time() < deadline and b.read_uint32(syms["core_magic"]) != CORE_MAGIC:
            time.sleep(0.25)
        if b.read_uint32(syms["core_magic"]) != CORE_MAGIC:
            print("FAIL: the core never ran")
            dump_log(b, os.path.join(fw, "gw_retro_go.elf"), tail=30)
            return False
        deadline = time.time() + 15
        while time.time() < deadline and not b.read_uint32(syms["core_ready"]):
            time.sleep(0.25)
        time.sleep(2.0)                 # KBDT.COM up and waiting in INT 16h

        n = type_text(b, syms, KEYS)
        eax = ebx = 0
        deadline = time.time() + 10
        while time.time() < deadline:
            st = b.read_uint32(syms["cpu_state_ptr"])
            if st:
                eax = b.read_uint32(st + 0) & 0xFFFF
                ebx = b.read_uint32(st + 12) & 0xFFFF
                if eax == 0xC0DE or (eax & 0xFFF0) == 0xBAD0:
                    break
            time.sleep(0.25)
        print(f"typed            {KEYS!r} ({n} keys)")
        print(f"guest AX         0x{eax:04x}  BX 0x{ebx:04x}")
        if eax == 0xC0DE:
            print("PASS")
            return True
        if (eax & 0xFFF0) == 0xBAD0:
            if (eax & 0xF) >= 8:
                print(f"FAIL: INT 21h through the hooked INT 16h, step "
                      f"{eax & 0xF:X}: AX=0x{ebx:04x}")
            else:
                print(f"FAIL: key {eax & 0xF} came back as AX=0x{ebx:04x}")
        else:
            print("FAIL: the guest never finished reading the keys")
        return False
    finally:
        if runner:
            runner.stop()
        clean()


if __name__ == "__main__":
    sys.exit(0 if main() else 1)
