#!/usr/bin/env python3
"""
Tier-2 check of the loadable modules (x86_mod.h): the REAL core under
retro-go, the module file read off the SD card through the firmware's stdio,
into the slot at the top of RAM_EMU that the firmware's allocator handed over
-- everything tests/test_mod.py stubs out.

The guest is tests/guest/modcall.asm: INT 21h AH=67h and AH=37h (module
DOS21), an FCB open (FCB), the size of INT 10h's saved state (VBIOS), then AH=37h again.
It parks with AX=C0DEh and BX='/', or AX=BADxh naming the failed call.

Two cards, both built in build/run/ (deleted unless --keep-temp):
  with     dosat.bin and its dosat/ folder -> /cores/dosat/*.BIN. The calls
           must be answered by THREE loads, one per module, all resident
           together (the last DOS21 call reloads nothing); the first takes the
           slot back from the pager (x86_pg_lent: the AHB block's alone);
  without  the same core with no module folder -- the negative control. The
           load must be refused (x86_mod_refused = 2, read), the guest must
           stop at BAD1 exactly as before modules existed, and the slot must
           still be LENT (x86_pg_lent two more): the guest keeps the two frames
           the slot costs whenever no module is loaded. The pager's own counter
           of frames is the same on both cards.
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

CORE_MAGIC = 0x54494E59
FRAME_STRIDE = 4096 + 8       # x86_pager.h, X86_PG_STRIDE
ERR = {0: "none", 1: "no slot", 2: "read", 3: "magic", 4: "build id",
       5: "address", 6: "size"}


def run_card(args, fw, fw_root, tmp, core, label, syms):
    sd = os.path.join(tmp, f"sd-{label}.img")
    subprocess.run([sys.executable, "scripts/sdcard.py", "--image", sd,
                    "--core", core, "--rom", os.path.join(tmp, "MODCALL.dsk"),
                    "--content", os.path.join(fw_root, "sd_content")],
                   check=True, stdout=subprocess.DEVNULL)
    image = Image(bank1=os.path.join(fw, "qemu_bank1.bin"),
                  bank2=os.path.join(fw, "qemu_bank2.bin"),
                  extflash=os.path.join(fw, "extflash.bin"),
                  sdcard=sd, elf=args.elf, intflash_bank=1)
    runner = open_target(args, image)
    try:
        runner.start()
        b = runner.backend
        deadline = time.time() + 25
        while time.time() < deadline and b.read_uint32(syms["core_magic"]) != CORE_MAGIC:
            time.sleep(0.25)
        if b.read_uint32(syms["core_magic"]) != CORE_MAGIC:
            print(f"FAIL [{label}]: the core never ran")
            dump_log(b, os.path.join(fw, "gw_retro_go.elf"), tail=30)
            return None
        eax = ebx = 0
        lent_before = None
        deadline = time.time() + 20
        while time.time() < deadline:
            if b.read_uint32(syms["core_ready"]):
                if lent_before is None:
                    lent_before = b.read_uint32(syms["x86_pg_lent"])
                st = b.read_uint32(syms["cpu_state_ptr"])
                if st:
                    eax = b.read_uint32(st + 0) & 0xFFFF
                    ebx = b.read_uint32(st + 12) & 0xFFFF
                    if eax == 0xC0DE or (eax & 0xFFF0) == 0xBAD0:
                        break
            time.sleep(0.5)
        # The start looks for a savestate to resume, and has the AHB block back
        # while it does (src/main.c, ss_load): under a third of a second in
        # which nothing of it is lent, and the guest may have parked by then.
        deadline = time.time() + 5
        while time.time() < deadline and not b.read_uint32(syms["x86_pg_lent"]):
            time.sleep(0.2)
        r = {n: b.read_uint32(syms[n]) for n in
             ("x86_mod_loads", "x86_mod_calls", "x86_mod_refused",
              "x86_mod_resident", "x86_pg_lent", "guest_ram_pages")}
        # The AHB block is lent as well (src/main.c, ahb_lend); no module takes
        # that one back.
        r["ahb"] = b.read_uint32(syms["disk_cache_got"]) // FRAME_STRIDE
        res = r["x86_mod_resident"]
        print(f"\n[{label}] guest AX 0x{eax:04x} BX 0x{ebx:04x}; loads "
              f"{r['x86_mod_loads']}, calls {r['x86_mod_calls']}, refused "
              f"{ERR.get(r['x86_mod_refused'], r['x86_mod_refused'])}, resident "
              f"0x{res:x}; lent frames "
              f"{lent_before} at start -> {r['x86_pg_lent']} (the AHB block: "
              f"{r['ahb']}); pool "
              f"{r['guest_ram_pages']} frames")
        return eax, ebx, r, lent_before
    finally:
        runner.stop()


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
    for need in ("dosat.bin", "dosat/DOS21.BIN", args.elf,
                 os.path.join(fw, "qemu_bank1.bin")):
        if not os.path.exists(need):
            sys.exit(f"missing {need} -- make -f Makefile.core pack")
    syms = get_symbols(args.elf)
    for n in ("core_magic", "core_ready", "cpu_state_ptr", "x86_mod_loads",
              "x86_mod_calls", "x86_mod_refused", "x86_mod_resident",
              "x86_pg_lent", "guest_ram_pages", "disk_cache_got"):
        if n not in syms:
            sys.exit(f"symbol {n} not in {args.elf}")

    os.makedirs(os.path.join("build", "run"), exist_ok=True)
    tmp = tempfile.mkdtemp(prefix="modt-", dir=os.path.join("build", "run"))

    def clean():
        if not args.keep_temp:
            shutil.rmtree(tmp, ignore_errors=True)
    atexit.register(clean)

    try:
        com = os.path.join(tmp, "MODCALL.COM")
        subprocess.run(["nasm", "-f", "bin", "-o", com,
                        os.path.join("tests", "guest", "modcall.asm")], check=True)
        with open(com, "rb") as f:
            com_bytes = f.read()
        with open(os.path.join(tmp, "MODCALL.dsk"), "wb") as f:
            f.write(build_image([("MODCALL.COM", com_bytes)]))
        with open(os.path.join(tmp, "MODCALL.cfg"), "w") as f:
            f.write("[autoexec]\nMODCALL.COM\n")
        bare = os.path.join(tmp, "bare")
        os.makedirs(bare)
        shutil.copy("dosat.bin", os.path.join(bare, "dosat.bin"))

        ok = True
        got = run_card(args, fw, fw_root, tmp, "dosat.bin", "with", syms)
        if got is None:
            return False
        eax, ebx, r, lent = got
        if (eax, ebx) != (0xC0DE, ord("/")):
            print(f"FAIL [with]: the guest stopped at 0x{eax:04x}")
            ok = False
        if r["x86_mod_loads"] != 3 or r["x86_mod_calls"] != 5:
            print("FAIL [with]: expected three loads (DOS21, FCB, VBIOS) and five "
                  "module calls -- the last DOS21 call must not reload it")
            ok = False
        if r["x86_pg_lent"] != r["ahb"]:
            print("FAIL [with]: loading did not take the slot's frames back")
            ok = False
        # Module i is bit i, in the table's order: mods/*.c sorted by name.
        order = sorted(os.path.splitext(f)[0].upper() for f in os.listdir("mods")
                       if f.endswith(".c"))
        want = sum(1 << order.index(n) for n in ("DOS21", "FCB", "VBIOS"))
        if r["x86_mod_resident"] != want:
            print(f"FAIL [with]: resident 0x{r['x86_mod_resident']:x}, expected "
                  f"0x{want:x}: DOS21, FCB and VBIOS loaded side by side")
            ok = False

        got = run_card(args, fw, fw_root, tmp, os.path.join(bare, "dosat.bin"),
                       "without", syms)
        if got is None:
            return False
        eax, ebx, r, _ = got
        if eax != 0xBAD1:
            print(f"FAIL [without]: guest AX 0x{eax:04x}, expected BAD1 "
                  f"(no module on the card)")
            ok = False
        if r["x86_mod_refused"] != 2 or r["x86_mod_loads"] != 0:
            print("FAIL [without]: a missing module must be refused as a read error")
            ok = False
        if r["x86_pg_lent"] != r["ahb"] + 2:
            print(f"FAIL [without]: {r['x86_pg_lent']} frames lent; the unused "
                  f"slot must be two guest frames on top of the AHB block's "
                  f"{r['ahb']}")
            ok = False
        print("\nPASS" if ok else "\nFAIL")
        return ok
    finally:
        clean()


if __name__ == "__main__":
    sys.exit(0 if main() else 1)
