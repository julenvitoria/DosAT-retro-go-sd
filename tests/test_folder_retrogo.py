#!/usr/bin/env python3
r"""
Tier-2 check of the FOLDER core (X86_FOLDER=1, x86_hostfs.c), the dosat.bin a
release ships since 2026-12-14: the real core under retro-go, launched from
/roms/dos/FOLDT.dos with C: = /dos/FOLDT/ on the gwemu SD card.

Every other tier-2 test boots the .dsk build, so this one builds its own folder
core first, into build/run/ (its own BUILD_DIR, so the .dsk build the other
tests use is not touched), and lays out a card by hand: the firmware's
sd_content, then /dos/FOLDT/ holding the guest (tests/guest/foldt.asm) and
READ.TXT, and the .dos launcher whose [autoexec] runs it.

The guest does what a game does with its folder -- open and read a file,
create and write one, read it back, find *.TXT, MD a subdirectory and write a
file inside it, ask the free space, read a file off D: -- the CD image kept IN
the title's folder (C:\CD\FOLDT.ISO) and mounted by the launcher's DOSBox
line `imgmount d C:\CD\FOLDT.ISO -t iso` -- and parks with AX=C0DEh, or AX=BADxh
naming the step (see foldt.asm). x86_hostfs_opens must have moved: the file
calls went to the card, not to a FatFs image.

The free-space step only checks that clusters stay at 32 KB or under: the
gwemu card is 128 MB, so the 32 GB overflow Master of Orion hit (c752134)
cannot happen here, and undoing that fix still passes. The negative control
that was run: READ.TXT with one byte changed stops the guest at BAD2; the core
from before the image was looked for in the folder (8a3b6dc) fails with
x86_cd_mount_rc -4 and BAD8.

    python3 tests/test_folder_retrogo.py [--keep-temp]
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
from scripts.common.iso9660 import build_iso                          # noqa: E402

CORE_MAGIC = 0x54494E59
STEP = {0xBAD1: "open READ.TXT", 0xBAD2: "read READ.TXT",
        0xBAD3: "create/write OUT.TXT", 0xBAD4: "read OUT.TXT back",
        0xBAD5: "find first *.TXT", 0xBAD6: "MD SUB / write SUB\\X.TXT",
        0xBAD7: "free space (AH=36h)",
        0xBAD8: "read D:\\README.TXT off the CD image in the folder"}
CD_TEXT = b"DosAT CD test\r\n"


def build_folder_core(tmp, quiet=True):
    core_dir = os.path.join(tmp, "core")
    packed = os.path.join(tmp, "dosat.bin")
    r = subprocess.run(["make", "-f", "Makefile.core", "-j8", "pack",
                        "X86_FOLDER=1", f"BUILD_DIR={core_dir}",
                        f"PACKED_BIN={packed}"],
                       stdout=subprocess.DEVNULL if quiet else None,
                       stderr=subprocess.PIPE, text=True)
    if r.returncode != 0:
        print(r.stderr[-3000:])
        return None, None
    return packed, os.path.join(core_dir, "dos_core.elf")


def main():
    p = argparse.ArgumentParser(description=__doc__,
                                formatter_class=argparse.RawDescriptionHelpFormatter)
    add_target_args(p)
    p.add_argument("--firmware-dir",
                   default="references/game-and-watch-retro-go-sd/build")
    args = p.parse_args()
    fw = tier2_media.firmware_dir(args.firmware_dir)
    fw_root = os.path.dirname(os.path.abspath(fw))
    if args.timeline is None:
        args.timeline = "timelines/start-preselected-game.tl"

    os.makedirs(os.path.join("build", "run"), exist_ok=True)
    tmp = tempfile.mkdtemp(prefix="foldt-", dir=os.path.join("build", "run"))

    def clean():
        if not args.keep_temp:
            shutil.rmtree(tmp, ignore_errors=True)
    atexit.register(clean)

    try:
        core, elf = build_folder_core(tmp)
        if not core:
            print("FAIL: the folder core did not build")
            return False
        syms = get_symbols(elf)
        for n in ("core_magic", "core_ready", "cpu_state_ptr", "x86_hostfs_opens",
                  "x86_cd_mount_rc"):
            if n not in syms:
                print(f"FAIL: symbol {n} not in {elf} -- not a folder build?")
                return False

        # The card's root: sd_content, then the title's folder beside it.
        content = os.path.join(tmp, "content")
        shutil.copytree(os.path.join(fw_root, "sd_content"), content)
        title = os.path.join(content, "dos", "FOLDT")
        os.makedirs(title)
        subprocess.run(["nasm", "-f", "bin", "-o", os.path.join(title, "FOLDT.COM"),
                        os.path.join("tests", "guest", "foldt.asm")], check=True)
        with open(os.path.join(title, "READ.TXT"), "wb") as f:
            f.write(b"DosAT folder test\r\n")
        # The CD image lives IN the title's folder (C:\CD\FOLDT.ISO) and the
        # launcher mounts it with DOSBox's own line (cd_mount_image, x86_cfg.c).
        os.makedirs(os.path.join(title, "CD"))
        with open(os.path.join(title, "CD", "FOLDT.ISO"), "wb") as f:
            f.write(build_iso({"README.TXT": CD_TEXT}))
        launcher = os.path.join(tmp, "FOLDT.dos")
        with open(launcher, "w") as f:
            f.write("[autoexec]\nimgmount d C:\\CD\\FOLDT.ISO -t iso\nFOLDT.COM\n")

        sd = os.path.join(tmp, "sd.img")
        subprocess.run([sys.executable, "scripts/sdcard.py", "--image", sd,
                        "--core", core, "--rom", launcher,
                        "--content", content],
                       check=True, stdout=subprocess.DEVNULL)
        image = Image(bank1=os.path.join(fw, "qemu_bank1.bin"),
                      bank2=os.path.join(fw, "qemu_bank2.bin"),
                      extflash=os.path.join(fw, "extflash.bin"),
                      sdcard=sd, elf=elf, intflash_bank=1)
        runner = open_target(args, image)
        try:
            runner.start()
            b = runner.backend
            deadline = time.time() + 25
            while time.time() < deadline and b.read_uint32(syms["core_magic"]) != CORE_MAGIC:
                time.sleep(0.25)
            if b.read_uint32(syms["core_magic"]) != CORE_MAGIC:
                print("FAIL: the core never ran")
                dump_log(b, os.path.join(fw, "gw_retro_go.elf"), tail=30)
                return False
            eax = 0
            deadline = time.time() + 30
            while time.time() < deadline:
                if b.read_uint32(syms["core_ready"]):
                    st = b.read_uint32(syms["cpu_state_ptr"])
                    if st:
                        eax = b.read_uint32(st + 0) & 0xFFFF
                        if eax == 0xC0DE or (eax & 0xFFF0) == 0xBAD0:
                            break
                time.sleep(0.5)
            opens = b.read_uint32(syms["x86_hostfs_opens"])
            cd_rc = b.read_uint32(syms["x86_cd_mount_rc"])
            cd_rc = cd_rc - (1 << 32) if cd_rc & 0x80000000 else cd_rc
        finally:
            runner.stop()

        print(f"guest AX 0x{eax:04x}; x86_hostfs_opens {opens}; "
              f"x86_cd_mount_rc {cd_rc}")
        ok = True
        if eax != 0xC0DE:
            print(f"FAIL: the guest stopped at "
                  f"{STEP.get(eax, 'no answer (never parked)')}")
            ok = False
        if cd_rc != 0:
            print(f"FAIL: x86_cd_mount_rc {cd_rc} -- the image in the folder "
                  f"was not mounted")
            ok = False
        if opens == 0:
            print("FAIL: x86_hostfs_opens is 0 -- the files did not come off the card")
            ok = False
        print("\nPASS" if ok else "\nFAIL")
        return ok
    finally:
        clean()


if __name__ == "__main__":
    sys.exit(0 if main() else 1)
