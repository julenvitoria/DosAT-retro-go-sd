#!/usr/bin/env python3
"""
Tier-2 check of who gets the whole video card BY ITSELF (src/main.c, pages_learn()).

A title whose settings name no `vga_pages` and draws past the memory it was given
gets the whole card from then on, saved in its .dosset. That card is 50 of the
guest's page frames, so a 32-bit title must not: Dark Forces learnt it, went from
147 frames to 97, and from 5.0 pictures a second to 1.45 (console, 2026-12-29).

Two boots of tests/guest/pageslrn.asm, which draws there for ever:

    real    from real mode: the card, the notice, and the .dosset on the SD card
    flat    from 32-bit code: none of the three, though the stores were counted

    test_pages_learn.py [--core DIR]        # DIR: dosat.bin (or core/), dos_core.elf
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
from scripts.common import tier2_media                                # noqa: E402
from scripts.common.elf import get_symbols                            # noqa: E402
from scripts.common.fat12 import build_image                          # noqa: E402
from scripts.common.probe import guest_read                           # noqa: E402
from scripts.common.target import GwemuTarget, Image                  # noqa: E402

LEARN = 1024                            # PAGES_LEARN, src/main.c


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("--core", help="DIR with dosat.bin (or core/dosat.bin) and dos_core.elf; default: this tree's")
    p.add_argument("--firmware-dir", default=tier2_media.DEFAULT_FIRMWARE)
    a = p.parse_args()
    core, elf = "dosat.bin", "build/core/dos_core.elf"
    if a.core:
        core = next((q for q in (os.path.join(a.core, "dosat.bin"), os.path.join(a.core, "core", "dosat.bin"))
                     if os.path.exists(q)), a.core)
        elf = os.path.join(a.core, "dos_core.elf")
    fw = tier2_media.firmware_dir(a.firmware_dir)
    content = os.path.join(fw, "sd")
    if not os.path.isdir(content):
        content = os.path.join(os.path.dirname(os.path.abspath(fw)), "sd_content")
    S = get_symbols(elf)
    os.makedirs(os.path.join("build", "run"), exist_ok=True)
    tmp = tempfile.mkdtemp(prefix="plrn-", dir=os.path.join("build", "run"))
    atexit.register(shutil.rmtree, tmp, ignore_errors=True)
    bad = []
    try:
        com = os.path.join(tmp, "PAGESLRN.COM")
        subprocess.run(["nasm", "-f", "bin", "-o", com, "tests/guest/pageslrn.asm"], check=True)
        dsk = os.path.join(tmp, "PAGESLRN.dsk")
        with open(com, "rb") as f, open(dsk, "wb") as g:
            g.write(build_image([("PAGESLRN.COM", f.read())]))
        for name, arg, says in (("real", "", 1), ("flat", " 32", 2)):
            with open(os.path.join(tmp, "PAGESLRN.cfg"), "w") as f:
                f.write(f"[autoexec]\nPAGESLRN{arg}\n[cpu]\ncycles = max\n")
            sd = os.path.join(tmp, "sd.img")
            subprocess.run([sys.executable, "scripts/sdcard.py", "--image", sd, "--size-mb", "64", "--core", core,
                            "--rom", dsk, "--content", content], check=True, stdout=subprocess.DEVNULL)
            t = GwemuTarget(Image(bank1=os.path.join(fw, "qemu_bank1.bin"), bank2=os.path.join(fw, "qemu_bank2.bin"),
                                  extflash=os.path.join(fw, "extflash.bin"), sdcard=sd, elf=elf, intflash_bank=1))
            try:
                t.start()
                b = t.backend

                def rd(n):
                    return b.read_uint32(S[n])

                def wait(test, limit):
                    end = time.time() + limit
                    while time.time() < end:
                        if test():
                            return True
                        time.sleep(.25)
                    return False
                drew = wait(lambda: rd("core_ready") == 1, 40) and wait(
                    lambda: guest_read(b, S, 0x4F0, 1)[0] == says and rd("x86_vga_modey_lost_drawn") >= LEARN, 30)
                lost = rd("x86_vga_modey_lost_drawn")
                # The lesson waits PAGES_WAIT (360) pictures for a mode set before it speaks, and the
                # new start takes some more. PICTURES are what is waited for: a busy PC draws 8 a second
                # and 45 seconds ran out at the 361st (2026-12-30). The seconds only end a dead core.
                at = rd("frames_rendered")
                want = 900 if says == 1 else 420
                wait(lambda: rd("frames_rendered") - at > want
                     or (says == 1 and rd("x86_vga_modey_flat") != 0), 150)
                flat, said, n = rd("x86_vga_modey_flat"), rd("x86_pages_said"), rd("frames_rendered") - at
                kept = t.sdcard.listing("data/dos/dosat").upper().count("PAGESLRN.DOSSET")
            finally:
                t.stop()
            ok = drew and ((flat and said and kept) if says == 1
                           else n > want and not (flat or said or kept))
            print(f"  {name}  drew {lost} bytes off its pages; {n} pictures later: whole card {flat}, "
                  f"notices {said}, settings kept {kept}" + ("" if ok else "   <-- FAIL"), flush=True)
            if not ok:
                bad.append(name)
    finally:
        shutil.rmtree(tmp, ignore_errors=True)
    print("FAIL: " + ", ".join(bad) if bad else "PASS")
    return not bad


if __name__ == "__main__":
    sys.exit(0 if main() else 1)
