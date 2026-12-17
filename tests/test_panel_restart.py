#!/usr/bin/env python3
"""Tier-2 check of scripts/common/panel.py: retro-go is up, the panel's supplies
are cut, the target is restarted, and retro-go comes up again and powers them.

gwemu has no panel to leave white: this proves the registers and that the
firmware boots afterwards, not the cure. The negative control is the plain
reset_and_halt() + resume(), which must NOT show the supplies off.

    python3 tests/test_panel_restart.py [--keep-temp]
"""
import argparse
import os
import sys
import time

sys.path.append(os.path.abspath(os.path.join(os.path.dirname(__file__), "..")))
from scripts.common import panel, tier2_media                         # noqa: E402
from scripts.common.target import Image, add_target_args, open_target  # noqa: E402

LTDC_GCR = 0x50001018


def rails(b):
    """(1.8 V on, 3.3 V on), as the pins say: outputs, PD1 low, PD4 high."""
    mode, odr = b.read_uint32(panel.MODER), b.read_uint32(panel.ODR)
    out = [(mode >> (2 * p)) & 3 == 1 for p in (panel.PIN_1V8, panel.PIN_3V3)]
    return (out[0] and not odr >> panel.PIN_1V8 & 1,
            out[1] and bool(odr >> panel.PIN_3V3 & 1))


def wait_up(b, secs=20):
    """The firmware has powered the panel and switched the LTDC on."""
    end = time.time() + secs
    while time.time() < end:
        if rails(b) == (True, True) and b.read_uint32(LTDC_GCR) & 1:
            return True
        time.sleep(0.2)
    return False


def main():
    p = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    add_target_args(p)
    args = p.parse_args()
    fw = tier2_media.firmware_dir()
    sd = tier2_media.ensure_sdcard("sdcard_retrogo.img", fw)
    runner = open_target(args, Image(
        bank1=os.path.join(fw, "qemu_bank1.bin"),
        bank2=os.path.join(fw, "qemu_bank2.bin"),
        extflash=os.path.join(fw, "extflash.bin"),
        sdcard=sd or "sdcard_retrogo.img", intflash_bank=1))
    bad = []

    def check(what, ok):
        print(("ok    " if ok else "FAIL  ") + what)
        if not ok:
            bad.append(what)

    try:
        runner.start()
        b = runner.backend
        check("retro-go powers the panel", wait_up(b))
        panel.panel_off(b)
        check("panel_off() cuts both supplies", rails(b) == (False, False))
        panel.restart(b)
        check("retro-go comes up again and powers it", wait_up(b))
        off = []
        # What the supplies were at the moment of the reset, with and without.
        real = b.reset_and_halt
        b.reset_and_halt = lambda: (off.append(rails(b)), real())
        panel.restart(b)
        check("restart() resets with the supplies off", off == [(False, False)])
        check("and retro-go is up once more", wait_up(b))
        b.reset_and_halt()
        b.resume()
        check("negative control: a plain reset finds them on", off[-1] == (True, True))
    finally:
        runner.stop()
    print("PASS" if not bad else f"FAIL: {len(bad)}")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
