#!/usr/bin/env python3
"""Update the real device: firmware to internal flash, core to the SD card.

Why this is not `sdcard.py --probe` plus a manual flash:

  * `sdcard.py` composes a WHOLE card -- sd_content, a ROM, and `/CONFIG`.
    On the device that is wrong twice over. The ROM library is already there
    and pushing it over the probe would take hours, and `/CONFIG` carries the
    owner's own settings (preselected title, overclock level, standby): a
    compose REWRITES it, silently resetting a level set through the launcher.
  * `HardwareTarget` flashes as a side effect of starting a MEASUREMENT run,
    so using it to deploy means also booting a timeline you did not want.

So this does the two things a core change actually needs, and nothing else:
flash internal flash, then push `/cores/<name>.bin`. It never touches
`/CONFIG`, `/roms`, or `sd_content`.

    # both halves (the usual case after a firmware ABI change)
    python3 scripts/deploy_device.py

    # only the core -- the common inner-loop case, seconds not minutes
    python3 scripts/deploy_device.py --no-firmware

Verify afterwards WITHOUT disturbing what is running:

    python3 scripts/probe.py --retrogo --target hardware --no-flash \\
        --watch core_ready,guest_insns_total,x86_vga13_ok
"""
import argparse
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))

FW_DIR = "references/game-and-watch-retro-go-sd/build"


def main():
    p = argparse.ArgumentParser(
        description=__doc__,
        formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("--firmware-dir", default=FW_DIR)
    p.add_argument("--core", default="dosat.bin", help="packed core .bin")
    # "dosat", as sdcard.py: the firmware registers EVERY /cores/*.bin and two
    # files claiming the DOS system means the card runs whichever it sorts
    # first. The old default "dos" planted a second core, /cores/dos.bin, that
    # silently took over from the owner's dosat.bin (2026-12-01).
    p.add_argument("--core-name", default="dosat", help="-> /cores/<name>.bin")
    p.add_argument("--bank", type=int, default=1, choices=[1, 2],
                   help="internal flash bank the firmware was LINKED for")
    p.add_argument("--no-firmware", action="store_true",
                   help="push only the core; leave internal flash alone")
    p.add_argument("--no-core", action="store_true",
                   help="flash only the firmware; leave the SD card alone")
    p.add_argument("--allow-dsk-core", action="store_true",
                   help="push a .dsk build (X86_FOLDER=0) anyway. The console "
                        "runs the FOLDER core; refused by default")
    p.add_argument("--preselect", metavar="ROM.dsk",
                   help="TEMPORARILY point /CONFIG at this ROM so a timeline "
                        "can be replayed from reset. The existing /CONFIG is "
                        "saved to build/CONFIG.device-backup FIRST; put it "
                        "back with --restore-config. Implies --no-firmware "
                        "and --no-core unless those are given.")
    p.add_argument("--restore-config", action="store_true",
                   help="write build/CONFIG.device-backup back to /CONFIG")
    p.add_argument("--oc-level", type=int, default=None, choices=[0, 1, 2, 3],
                   help="overclock level for --preselect. Omit to reuse the "
                        "level already in the device's /CONFIG, which is the "
                        "point of the backup -- a compose otherwise RESETS a "
                        "level set through the launcher UI")
    p.add_argument("--volume", type=int, default=4, choices=range(0, 10),
                   metavar="0-9",
                   help="launcher volume for --preselect (default 4, what a "
                        "compose always wrote). 0 is silent: the core mixes "
                        "exactly the same and only the amplitude is zero, so "
                        "it changes no measurement. --restore-config puts "
                        "the owner's own volume back")
    p.add_argument("--backlight", type=int, default=6, choices=range(0, 10),
                   metavar="0-9",
                   help="launcher backlight level for --preselect (default 6, "
                        "what a compose always wrote). 0 is the dimmest: a "
                        "console left running tests on a desk need not light "
                        "the room, and captures read the frame from the core, "
                        "not the panel. --restore-config puts the owner's own "
                        "level back")
    args = p.parse_args()

    if args.preselect or args.restore_config:
        # Config surgery only; do not also reflash unless explicitly asked.
        # Decided BEFORE the file checks below, which it exempts: a preselect
        # from a checkout with no firmware build used to die on the missing
        # gw_retro_go_intflash.bin it was never going to flash.
        if not any([args.no_firmware, args.no_core]):
            args.no_firmware = args.no_core = True

    intflash = os.path.join(args.firmware_dir, "gw_retro_go_intflash.bin")
    if not args.no_firmware and not os.path.exists(intflash):
        sys.exit(f"missing {intflash} -- python3 scripts/build_retrogo.py")
    if not args.no_core and not os.path.exists(args.core):
        sys.exit(f"missing {args.core} -- make")
    # THE CONSOLE RUNS THE FOLDER CORE. `make -f Makefile.core pack` builds
    # the .dsk core by default (the test tiers boot .dsk titles), and that
    # build registers as "DosAT dsk" and opens only .dsk files: deployed by
    # mistake on 2026-12-14, it made every /roms/dos/*.dos preselect fail, the
    # launcher stayed on another core's tab, and the timeline's A presses
    # started a GameMaker title that blue-screened. The system name packed
    # into the header says which build this is.
    if not args.no_core and not args.allow_dsk_core:
        with open(args.core, "rb") as fh:
            if b"DosAT dsk\0" in fh.read(4096):
                sys.exit(f"{args.core} is the .dsk build -- the console runs "
                         f"the folder core: make -f Makefile.core pack "
                         f"X86_FOLDER=1 (or --allow-dsk-core)")

    from gnwmanager.gnw import GnW
    from gnwmanager.ocdbackend.openocd_backend import OpenOCDBackend
    from scripts.common.sdcard import HardwareProbeSDCardManager, push_modules

    backend = OpenOCDBackend()
    backend.open()
    # Closed on EVERY way out, the sys.exit()s below included: only
    # close() stops the openocd that open() started (console_play.release).
    try:
        gnw = GnW(backend)
        gnw.start_gnwmanager()

        if not args.no_firmware:
            with open(intflash, "rb") as fh:
                data = fh.read()
            # Do NOT call gnw.erase() first. `flash()` -> `program(erase=True)`
            # already erases each sector before writing it, which is what keeps
            # the ECC story right: on STM32H7 the flash is ECC-protected in
            # 128-bit words, and programming a word that was not erased leaves an
            # UNCORRECTABLE error whose READ raises an imprecise bus fault -- one
            # that survives reflashing, because the bad word is just reprogrammed
            # over again. A separate erase of the whole bank up front is redundant
            # AND fails here: the on-target helper returns BAD_SEGFAULT.
            print(f"Flashing {intflash} -> bank {args.bank} "
                  f"({len(data)} bytes, erase included)...", flush=True)
            gnw.flash(args.bank, 0, data)

        if not args.no_core:
            mgr = HardwareProbeSDCardManager(gnw)
            mgr.push_file(args.core, f"cores/{args.core_name}.bin")
            # The loadable modules built with this core (x86_mod.h): a core
            # refuses modules from any other build, so they always go together.
            push_modules(mgr, args.core, args.core_name)

        BACKUP = "build/CONFIG.device-backup"

        if args.preselect:
            from scripts.common.retrogo_config import (build as build_config,
                                                       patch as patch_config, rom_path)
            # BACK UP FIRST, ALWAYS. /CONFIG carries the owner's preselected title
            # and overclock level; regenerating it without a copy silently discards
            # settings made through the launcher UI and there is no way back.
            try:
                existing = gnw.sd_read_file("/CONFIG")
            except Exception as e:
                sys.exit(f"could not read /CONFIG to back it up ({e}) -- refusing "
                         f"to overwrite it blind")
            os.makedirs("build", exist_ok=True)
            with open(BACKUP, "wb") as fh:
                fh.write(existing)
            print(f"saved existing /CONFIG ({len(existing)} B) -> {BACKUP}")

            startup = rom_path("dos", os.path.basename(args.preselect))
            # A /CONFIG naming a file that is not on the card preselects NOTHING:
            # retro-go stays on whatever tab it last showed -- the owner's other
            # cores included -- and a timeline's presses then act on THAT. Check
            # before writing (2026-12-14: "CALIFORNIA GAMES.dsk" on a card that
            # has only the .dos).
            name = os.path.basename(args.preselect)
            listing = gnw.sd_list_dir("/roms/dos")
            if not any(l.strip().endswith(name) for l in listing.splitlines()):
                sys.exit(f"/roms/dos/{name} is not on the card -- /CONFIG left "
                         f"as it was (the folder core's titles are NAME.dos)")
            # PATCH the owner's /CONFIG, do not rebuild it: a blob from defaults
            # switched his launcher to English, theme 2 and no standby until the
            # restore ran -- and a session that skipped the restore left it so
            # (owner, 2026-12-14). Only the title, volume, backlight and (when
            # asked) the overclock change; a /CONFIG this layout cannot parse
            # falls back to the old build from defaults.
            changes = dict(startup_file=startup, volume=args.volume,
                           backlight=args.backlight)
            if args.oc_level is not None:
                changes["cpu_oc_level"] = args.oc_level
            blob = patch_config(existing, **changes)
            if blob is None:
                oc = args.oc_level if args.oc_level is not None else 0
                print("NOTE: the card's /CONFIG did not parse; built one from "
                      "defaults (--restore-config puts the original back)")
                blob = build_config(startup_file=startup, menu_timeout_s=0,
                                    volume=args.volume, backlight=args.backlight,
                                    cpu_oc_level=oc)
            gnw.sd_write_file("/CONFIG", blob)
            print(f"/CONFIG now preselects {startup}")

        if args.restore_config:
            if not os.path.exists(BACKUP):
                sys.exit(f"no {BACKUP} to restore")
            with open(BACKUP, "rb") as fh:
                data = fh.read()
            gnw.sd_write_file("/CONFIG", data)
            print(f"restored /CONFIG from {BACKUP} ({len(data)} B)")

        print("done. /roms and sd_content were NOT touched.")
        print("Power-cycle or reset the device to boot the new firmware.")
        return 0
    finally:
        backend.close()


if __name__ == "__main__":
    sys.exit(main())
