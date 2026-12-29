"""
Tier-2 media for the tests that boot retro-go under gwemu: the firmware build
and the SD image, found or made instead of assumed.

test_core_retrogo, test_screen and test_timeline all default to
`references/game-and-watch-retro-go-sd/build` and `sdcard_retrogo.img`, both
relative to the checkout. In a git WORKTREE neither exists -- references/ is
not tracked and the image is a build product -- so every one of them stopped at
"missing ... qemu_bank1.bin" and read as broken for weeks. And an image that
DOES exist can carry an older dosat.bin than the one just built, which is the
stale-SD-card trap docs/04 warns about.

    firmware_dir(path)   the path if it holds qemu_bank1.bin, else the same
                         relative path under the MAIN worktree of this repo
    ensure_sdcard(...)   (re)builds the image with scripts/sdcard.py when it is
                         missing or older than the core it must carry
"""

import os
import subprocess
import sys

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
DEFAULT_FIRMWARE = "references/game-and-watch-retro-go-sd/build"


def _main_worktree():
    """The repository's main checkout, or None outside git."""
    try:
        common = subprocess.run(
            ["git", "rev-parse", "--path-format=absolute", "--git-common-dir"],
            cwd=ROOT, capture_output=True, text=True, check=True).stdout.strip()
    except (OSError, subprocess.CalledProcessError):
        return None
    return os.path.dirname(common) if common.endswith(".git") else None


def firmware_dir(path=DEFAULT_FIRMWARE):
    """A firmware build directory that actually holds the gwemu banks."""
    if os.path.exists(os.path.join(path, "qemu_bank1.bin")):
        return path
    if not os.path.isabs(path):
        main = _main_worktree()
        if main:
            alt = os.path.join(main, path)
            if os.path.exists(os.path.join(alt, "qemu_bank1.bin")):
                print(f"firmware: {alt} (not in this checkout; using the main "
                      f"worktree's)")
                return alt
    return path            # let the caller report it missing, as before


def ensure_sdcard(sd, fw_dir, core_bin="dosat.bin", rom=None):
    """Make `sd` exist and carry the CURRENT core; returns its path.

    rom defaults to $GUEST_ROM, then the test card's ALLEYCAT.dos beside the firmware build --
    the title the tier-2 tests' expectations are written against."""
    if not os.path.exists(core_bin):
        sys.exit(f"missing {core_bin} -- build the core first (make -f Makefile.core pack)")
    if os.path.exists(sd) and os.path.getmtime(sd) >= os.path.getmtime(core_bin):
        return sd
    fw_root = os.path.dirname(os.path.abspath(fw_dir))
    rom = rom or os.environ.get("GUEST_ROM") or os.path.join(
        fw_root, "roms", "test-card", "roms", "dos", "ALLEYCAT.dos")
    content = os.path.join(fw_root, "sd_content")
    for need in (rom, content):
        if not os.path.exists(need):
            sys.exit(f"cannot build {sd}: missing {need}")
    why = "missing" if not os.path.exists(sd) else "older than " + core_bin
    print(f"sdcard: building {sd} ({why}) with {os.path.basename(rom)}")
    subprocess.run([sys.executable, os.path.join(ROOT, "scripts", "sdcard.py"),
                    "--image", sd, "--core", core_bin, "--rom", rom,
                    "--content", content],
                   check=True, stdout=subprocess.DEVNULL)
    return sd
