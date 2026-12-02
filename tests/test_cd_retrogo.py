#!/usr/bin/env python3
"""
Tier-2 check of the CD-ROM drive: the REAL core under retro-go, a title whose
.cfg says `[cd] image = ...`, and the image read off the SD card through the
firmware's stdio -- everything tests/test_cd.py stubs out.

What it builds, in build/run/ (deleted afterwards unless --keep-temp):
  CDCOPY.dsk  a floppy with CDCOPY.COM (tests/guest/cdcopy.asm)
  CDCOPY.cfg  `[cd] image = ...` and `[autoexec] CDCOPY.COM`
  the image   CDCOPY.ISO, or CDCOPY.CUE + CDCOPY.BIN (raw MODE1) with --cue
and a card carrying them (scripts/sdcard.py pushes the image as a sidecar).

The guest asks MSCDEX for the letter, opens D:\\DATA\\LEVEL1.DAT, reads 3,000
bytes across a sector boundary, makes D: current, CDs into \\DATA and opens a
relative name, then parks with AX=C0DEh and BX = the byte sum of what it read
(or AX=BADxh naming the failed step). The host reads both off the core's CPU
state and checks the sum against the bytes it put on the disc.

Also reported: x86_cd_mount_rc (0 = mounted), the module's request and sector
counts, and the image reader's seeks -- which say on the console (tier 3,
same build) what a CD read costs.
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
from scripts.common.iso9660 import build_iso, to_raw                  # noqa: E402

CORE_MAGIC = 0x54494E59
LEVEL1 = bytes(((i * 13 + 5) & 0xFF) for i in range(5000))
README = b"Hola desde el CD.\r\n" * 3


def u32(b, sym):
    return b.read_uint32(sym)


def main():
    p = argparse.ArgumentParser(description=__doc__,
                                formatter_class=argparse.RawDescriptionHelpFormatter)
    add_target_args(p)
    p.add_argument("--firmware-dir",
                   default="references/game-and-watch-retro-go-sd/build")
    p.add_argument("--elf", default="build/core/dos_core.elf")
    p.add_argument("--cue", action="store_true",
                   help="serve the disc as CDCOPY.CUE + a raw MODE1 .BIN")
    args = p.parse_args()
    fw = tier2_media.firmware_dir(args.firmware_dir)
    fw_root = os.path.dirname(os.path.abspath(fw))
    if args.timeline is None:
        args.timeline = "timelines/start-preselected-game.tl"
    for need in ("dosat.bin", args.elf, os.path.join(fw, "qemu_bank1.bin")):
        if not os.path.exists(need):
            sys.exit(f"missing {need} -- make -f Makefile.core pack")

    os.makedirs(os.path.join("build", "run"), exist_ok=True)
    tmp = tempfile.mkdtemp(prefix="cdt-", dir=os.path.join("build", "run"))

    def clean():
        if not args.keep_temp:
            shutil.rmtree(tmp, ignore_errors=True)
    atexit.register(clean)

    runner = None
    try:
        com = os.path.join(tmp, "CDCOPY.COM")
        subprocess.run(["nasm", "-f", "bin", "-o", com,
                        os.path.join("tests", "guest", "cdcopy.asm")], check=True)
        with open(com, "rb") as f:
            com_bytes = f.read()
        dsk = os.path.join(tmp, "CDCOPY.dsk")
        with open(dsk, "wb") as f:
            f.write(build_image([("CDCOPY.COM", com_bytes)]))
        iso = build_iso({"README.TXT": README, "DATA/LEVEL1.DAT": LEVEL1},
                        volume_id="CDCOPY")
        if args.cue:
            with open(os.path.join(tmp, "CDCOPY.bin"), "wb") as f:
                f.write(to_raw(iso, 1))
            with open(os.path.join(tmp, "CDCOPY.cue"), "w") as f:
                f.write('FILE "CDCOPY.bin" BINARY\r\n  TRACK 01 MODE1/2352\r\n'
                        '    INDEX 01 00:00:00\r\n')
            image_name = "CDCOPY.cue"
        else:
            with open(os.path.join(tmp, "CDCOPY.iso"), "wb") as f:
                f.write(iso)
            image_name = "CDCOPY.iso"
        with open(os.path.join(tmp, "CDCOPY.cfg"), "w") as f:
            f.write(f"[cd]\nimage = {image_name}\n\n[autoexec]\nCDCOPY.COM\n")

        sd = os.path.join(tmp, "sd.img")
        subprocess.run([sys.executable, "scripts/sdcard.py", "--image", sd,
                        "--core", "dosat.bin", "--rom", dsk,
                        "--content", os.path.join(fw_root, "sd_content")],
                       check=True, stdout=subprocess.DEVNULL)

        syms = get_symbols(args.elf)
        need = ("core_magic", "core_ready", "cpu_state_ptr", "x86_cd_mount_rc",
                "x86_cd_calls", "x86_cd_reads", "x86_cd_last_func", "cd_seeks",
                "x86_mod_cd")
        for n in need:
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
        while time.time() < deadline and u32(b, syms["core_magic"]) != CORE_MAGIC:
            time.sleep(0.25)
        if u32(b, syms["core_magic"]) != CORE_MAGIC:
            print("FAIL: the core never ran")
            dump_log(b, os.path.join(fw, "gw_retro_go.elf"), tail=30)
            return False
        eax = ebx = 0
        deadline = time.time() + 20
        while time.time() < deadline:
            if u32(b, syms["core_ready"]):
                st = u32(b, syms["cpu_state_ptr"])
                if st:
                    eax = u32(b, st + 8) & 0xFFFF
                    ebx = u32(b, st + 20) & 0xFFFF
                    if eax == 0xC0DE or (eax & 0xFFF0) == 0xBAD0:
                        break
            time.sleep(0.5)

        rc = u32(b, syms["x86_cd_mount_rc"])
        rc = rc - (1 << 32) if rc >= 0x80000000 else rc
        print(f"image            {image_name}")
        print(f"x86_mod_cd       {u32(b, syms['x86_mod_cd']) & 0xFF}")
        print(f"x86_cd_mount_rc  {rc} (0 = mounted)")
        print(f"x86_cd_calls     {u32(b, syms['x86_cd_calls'])}")
        print(f"x86_cd_reads     {u32(b, syms['x86_cd_reads'])} sectors")
        print(f"x86_cd_last_func 0x{u32(b, syms['x86_cd_last_func']):04x}")
        print(f"cd_seeks         {u32(b, syms['cd_seeks'])}")
        print(f"guest AX         0x{eax:04x}  BX 0x{ebx:04x}")
        want = sum(LEVEL1[:3000]) & 0xFFFF
        ok = True
        if (u32(b, syms["x86_mod_cd"]) & 0xFF) != 1:
            print("FAIL: the CD module was dropped although the .cfg names an image")
            ok = False
        if rc != 0:
            print("FAIL: the image did not mount")
            ok = False
        if eax != 0xC0DE:
            print(f"FAIL: the guest stopped at step 0x{eax:04x}")
            ok = False
        elif ebx != want:
            print(f"FAIL: byte sum 0x{ebx:04x}, the disc holds 0x{want:04x}")
            ok = False
        print("PASS" if ok else "FAIL")
        return ok
    finally:
        if runner:
            runner.stop()
        clean()


if __name__ == "__main__":
    sys.exit(0 if main() else 1)
