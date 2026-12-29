#!/usr/bin/env python3
"""
Tier-2 check that a ONE-SHOT timer interrupt is never lost to a key: the real
core under retro-go in gwemu, a guest whose INT 08h loads the next mode 0 count
(tests/guest/oneshot.asm), and the host typing into it all along.

One slot holds the interrupt on its way to the guest. A key in it when the count
ran out made src/main.c refuse the timer's and forget it. A periodic tick is made
up by the next one; a chain of one-shots stops for good: Pinball Fantasies with
START pressed while it loads stayed on its first logo, or fell out of its intro
to "Table1.Prg not loaded!" (2026-12-29).

The guest parks with AX=C0DEh after 24 keys, or AX=BAD1h when the chain stopped.

    python3 tests/test_oneshot_retrogo.py [--keep-temp]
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
KEYS = "a" * 24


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
    tmp = tempfile.mkdtemp(prefix="oneshot-", dir=os.path.join("build", "run"))

    def clean():
        if not args.keep_temp:
            shutil.rmtree(tmp, ignore_errors=True)
    atexit.register(clean)

    runner = None
    try:
        com = os.path.join(tmp, "ONESHOT.COM")
        subprocess.run(["nasm", "-f", "bin", "-o", com,
                        os.path.join("tests", "guest", "oneshot.asm")], check=True)
        with open(com, "rb") as f:
            com_bytes = f.read()
        dsk = os.path.join(tmp, "ONESHOT.dsk")
        with open(dsk, "wb") as f:
            f.write(build_image([("ONESHOT.COM", com_bytes)]))
        with open(os.path.join(tmp, "ONESHOT.cfg"), "w") as f:
            f.write("[cpu]\ncycles = 2000\n[autoexec]\nONESHOT.COM\n")
        sd = os.path.join(tmp, "sd.img")
        subprocess.run([sys.executable, "scripts/sdcard.py", "--image", sd,
                        "--core", "dosat.bin", "--rom", dsk,
                        "--content", os.path.join(fw_root, "sd_content")],
                       check=True, stdout=subprocess.DEVNULL)

        syms = get_symbols(args.elf)
        for n in ("core_magic", "core_ready", "cpu_state_ptr", "x86_io",
                  "IO_KBD_QUEUE", "IO_KBD_HEAD", "IO_KBD_TAIL",
                  "guest_tick_irq_lost"):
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
        time.sleep(2.0)                 # ONESHOT.COM up

        try:
            n = type_text(b, syms, KEYS)
        except TimeoutError:            # the guest has parked, interrupts off
            n = "fewer"
        eax = ebx = ecx = 0
        deadline = time.time() + 25
        while time.time() < deadline:
            st = b.read_uint32(syms["cpu_state_ptr"])
            if st:
                eax, ecx, _, ebx = (b.read_uint32(st + 4 * i) & 0xFFFF for i in range(4))
                if eax in (0xC0DE, 0xBAD1):
                    break
            time.sleep(0.25)
        lost = b.read_uint32(syms["guest_tick_irq_lost"])
        print(f"typed            {n} keys, {ebx} read")
        print(f"timer interrupts {ecx}, {lost} found the slot taken")
        if eax == 0xC0DE and lost:
            print("PASS")
            return True
        if eax == 0xC0DE:
            print("FAIL: no interrupt ever met a key, so nothing was tested")
        elif eax == 0xBAD1:
            print("FAIL: the chain of one-shots stopped")
        else:
            print(f"FAIL: the guest never finished (AX=0x{eax:04x})")
        return False
    finally:
        if runner:
            runner.stop()
        clean()


if __name__ == "__main__":
    sys.exit(0 if main() else 1)
