#!/usr/bin/env python3
"""
Compose the SD card the firmware boots from — image, mounted card, or device.

Same content, three destinations:

    # gwemu: build a fresh partitioned image
    python3 scripts/sdcard.py --image sdcard_retrogo.img

    # a card in a reader (bulk, e.g. repackaging DOS ROMs)
    python3 scripts/sdcard.py --mount /media/doug/RETROGO

    # the device's own card over the debug probe (incremental)
    python3 scripts/sdcard.py --probe

Builds `/CONFIG` automatically so the ROM is preselected and idle standby is
off — that is what removes launcher navigation from automated testing.

This replaces the mtools-in-Makefile recipe: make compiles, Python composes and
deploys. The Makefile's SD target now calls this.

The core is the FOLDER core: a title is /dos/<NAME>/ plus its launcher
/roms/dos/<NAME>.dos. A guest .dsk passed as --rom (the test guests are built
as floppies) is unpacked into that layout here, with scripts/dsk2dir.py, in a
scratch folder under build/run/ that is deleted on the way out; its .cfg
becomes the launcher's text and a CD image (.iso/.cue/.bin) travels beside it.
"""

import argparse
import os
import sys

sys.path.append(os.path.abspath(os.path.join(os.path.dirname(__file__), "..")))
from scripts.common.retrogo_config import build as build_config, rom_path  # noqa: E402
from scripts.common.sdcard import (                                        # noqa: E402
    HardwarePhysicalSDCardManager, HardwareProbeSDCardManager,
    QemuSDCardManager, compose, create_image, push_tree,
)

DEFAULT_CONTENT = "references/game-and-watch-retro-go-sd/sd_content"
DEFAULT_ROM = "references/game-and-watch-retro-go-sd/roms/test-card/roms/dos/ALLEYCAT.dos"


def folder_of(launcher):
    """The C: folder of a title's .dos on a card-shaped tree
    (X/roms/dos/NAME.dos -> X/dos/NAME), or None."""
    top = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(launcher))))
    d = os.path.join(top, "dos", os.path.splitext(os.path.basename(launcher))[0])
    return d if launcher.lower().endswith(".dos") and os.path.isdir(d) else None


def folders_from_dsk(roms, work):
    """Each .dsk in `roms` unpacked into `work` (dos/<NAME>/ and
    roms/dos/<NAME>.dos); returns the list with the launchers in their place."""
    import shutil
    from scripts.dsk2dir import convert
    out = []
    for r in roms:
        if not r.lower().endswith(".dsk"):
            out.append(r)
            continue
        name = convert(r, work, cfg_dir=os.path.dirname(os.path.abspath(r)))
        launcher = os.path.join(work, "roms", "dos", name + ".dos")
        base = os.path.splitext(r)[0]
        for ext in (".dosmeta", ".jpg", ".iso", ".cue", ".bin"):
            if os.path.exists(base + ext):
                shutil.copy(base + ext, os.path.join(work, "roms", "dos", name + ext))
        out.append(launcher)
    return out


def main():
    p = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    dest = p.add_mutually_exclusive_group(required=True)
    dest.add_argument("--image", metavar="PATH",
                      help="create/populate an SD image for gwemu")
    dest.add_argument("--mount", metavar="DIR",
                      help="write to a mounted card")
    dest.add_argument("--probe", action="store_true",
                      help="write to the device over the debug probe")

    p.add_argument("--size-mb", type=int, default=128,
                   help="image size when creating one (default: 128)")
    p.add_argument("--keep", action="store_true",
                   help="populate an existing image instead of recreating it")
    p.add_argument("--core", default="dosat.bin", help="packed core .bin")
    p.add_argument("--core-name", default="dosat", help="-> /cores/<name>.bin")
    p.add_argument("--rom", action="append", default=None,
                   help="a title's launcher <NAME>.dos on a card-shaped tree "
                        "(its folder goes too), or a guest .dsk that is "
                        "unpacked to /dos/<NAME>/ + /roms/dos/<NAME>.dos. "
                        "Repeatable: pass it once "
                        "per title to build a card with the whole library "
                        "(what an INTERACTIVE session wants). Defaults to one "
                        "title so an automated capture stays deterministic")
    p.add_argument("--all-roms", metavar="DIR",
                   help="add every .dos and .dsk in DIR (with .cfg/.dosmeta/.jpg "
                        "sidecars). Implies no single preselected title, so "
                        "use with --no-config")
    p.add_argument("--rom-dir", default="dos", help="-> /roms/<dir>/")
    p.add_argument("--content", default=DEFAULT_CONTENT,
                   help="firmware sd_content tree (fonts/lang/bios)")
    p.add_argument("--config-out", default="build/CONFIG")
    p.add_argument("--oc-level", type=int, default=0, choices=[0, 1, 2, 3],
                   help="retro-go CPU overclock level baked into /CONFIG: "
                        "0=280MHz stock, 1=312, 2=340 (launcher max), "
                        "3=353 (not offered in the menu; unstable under "
                        "sustained load on some cores). NOTE /CONFIG is "
                        "rewritten on every push, so omitting this RESETS a "
                        "level set through the launcher UI")
    p.add_argument("--menu-timeout", type=int, default=0,
                   help="idle standby seconds; 0 disables (default)")
    p.add_argument("--preselect", metavar="NAME.dsk",
                   help="with several --rom, write a /CONFIG that preselects "
                        "this one (its basename) anyway -- a card that "
                        "auto-launches one title but carries others, which is "
                        "what testing the OSK's disk menu needs")
    p.add_argument("--no-config", action="store_true",
                   help="do not write /CONFIG (leaves the launcher showing)")
    args = p.parse_args()

    if args.all_roms:
        import glob
        found = sorted(glob.glob(os.path.join(args.all_roms, "*.dos")) +
                       glob.glob(os.path.join(args.all_roms, "*.dsk")))
        if not found:
            sys.exit(f"no .dos or .dsk files in {args.all_roms}")
        args.rom = (args.rom or []) + found
    if not args.rom:
        args.rom = [DEFAULT_ROM]

    for path in [args.core] + list(args.rom):
        if path and not os.path.exists(path):
            sys.exit(f"missing {path} -- build it first "
                     f"(make -f Makefile.core pack)")

    import atexit
    import shutil
    work = os.path.join("build", "run", f"sdcard-dsk-{os.getpid()}")
    atexit.register(shutil.rmtree, work, True)
    for d in filter(None, map(folder_of, args.rom)):
        shutil.copytree(d, os.path.join(work, "dos", os.path.basename(d)))
    if any(r.lower().endswith(".dsk") for r in args.rom):
        os.makedirs(work, exist_ok=True)
        args.rom = folders_from_dsk(args.rom, work)

    config = None
    if not args.no_config:
        names = [os.path.basename(r) for r in args.rom]
        if args.preselect:
            if os.path.basename(args.preselect) not in names:
                sys.exit(f"--preselect {args.preselect} is not one of the --rom files")
            pick = os.path.basename(args.preselect)
        elif len(args.rom) != 1:
            sys.exit("--no-config (or --preselect) is required when more than "
                     "one ROM is on the card: /CONFIG preselects exactly one title")
        else:
            pick = names[0]
        startup = rom_path(args.rom_dir, pick)
        os.makedirs(os.path.dirname(args.config_out) or ".", exist_ok=True)
        with open(args.config_out, "wb") as fh:
            fh.write(build_config(startup_file=startup,
                                  menu_timeout_s=args.menu_timeout,
                                  cpu_oc_level=args.oc_level))
        oc = {0: "280MHz stock", 1: "312MHz", 2: "340MHz", 3: "353MHz"}
        print(f"/CONFIG preselects {startup}"
              f"{'  (standby off)' if args.menu_timeout == 0 else ''}"
              f"  [cpu {oc[args.oc_level]}]")
        config = args.config_out

    backend = None
    try:
        if args.image:
            if not args.keep or not os.path.exists(args.image):
                create_image(args.image, size_mb=args.size_mb)
            manager = QemuSDCardManager(args.image)
        elif args.mount:
            manager = HardwarePhysicalSDCardManager(args.mount)
        else:
            from gnwmanager.gnw import GnW
            from gnwmanager.ocdbackend.openocd_backend import OpenOCDBackend
            probe = OpenOCDBackend()
            probe.open()
            backend = probe     # only once OPEN: closing a failed open() raises
            gnw = GnW(backend)  # an AssertionError that hides why it failed
            gnw.start_gnwmanager()
            manager = HardwareProbeSDCardManager(gnw)

        compose(manager, core_bin=args.core, core_name=args.core_name,
                rom=args.rom, rom_dir=args.rom_dir, config=config,
                content_dir=args.content)
        if os.path.isdir(os.path.join(work, "dos")):
            push_tree(manager, work)
    finally:
        shutil.rmtree(work, ignore_errors=True)
        # Only close() stops the openocd that open() started
        # (console_play.release).
        if backend is not None:
            backend.close()

    if args.image:
        print(manager.listing("/"))
    return 0


if __name__ == "__main__":
    sys.exit(main())
