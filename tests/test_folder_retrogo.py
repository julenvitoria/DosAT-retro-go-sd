#!/usr/bin/env python3
r"""
Tier-2 check of the FOLDER core (x86_hostfs.c), the dosat.bin a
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

A second scenario, "installer", is what installing ON the console takes:
SETUP.COM (tests/guest/instt.asm) and CHILD.COM on a CD image in the title's
folder, the launcher `mount a DISCOS\DISCO1` + `imgmount d ...` + `d:` +
`SETUP`. The guest checks it started on D:, that its environment names
D:\SETUP.COM, EXECs CHILD.COM off the CD, reads A:\DISK.ID from the floppy
folder, selects A: and C:, copies to C:\GAME and finds A:\*.ID. With the core
of 5203728 (no A:, no programs off D:) it never starts: FAIL. The OSK's disk
key (moving A: to DISCOS\DISCO2) is not driven here.

A third scenario, "sleep", is POWER in a game: the console sleeps (STOP) and
the firmware closes every file before it powers the card down, then reopens
none (src/main.c, x86_sleep_flush/x86_sleep_wake). SLEEPT.COM
(tests/guest/sleept.asm) holds READ.TXT, OUT.TXT and D:\README.TXT open and
loops reading and writing them; its own timeline holds POWER 0.6 s at 20 s
(a tap is missed while the guest keeps the core in HLE). gwemu does not
sleep: the firmware's STOP returns at the next SysTick, so the console is
back as soon as the state is saved, at a time no two runs share, and then
holds the game in the pause overlay until a key other than POWER is pressed
and released. So the test presses B from the moment the loop count (BP)
freezes until it moves on, which it must do with no step failed;
x86_sleep_flushes and x86_sleep_wakes must be 1. Its .dos asks for the
console's faster clock too (`[cpu] overclock = 2`), which must be there before
the sleep and after the wake, where the firmware leaves its own menu's
(control: without overclock_wake() PLL1's N is 140 after it). A real sleep is
proven on the console only. The negative control that was run: the core of 3bd80d6 (no
callbacks) parks at BAD4 on the first loop after waking (2 runs of 2 with
this method, 2026-12-23; BAD4 or BAD5 with the old fixed timeline).

A fourth, "savestate", is the launcher's resume of a POWER save in another
session: the first boot runs SLEEPT.COM's loop with its three handles open
and saves (x86_ss_request = 1); a second boot on that card finds MARK.TXT,
holds four OTHER handles open and parks at 5A5Ah, and the state is loaded
there (x86_ss_request = 2). The loop must go on from where it was saved: the
folder's open-file table is in the state (ss_save appends hf[]). The core of
c6c29a1, which did not save it, fails it (see TOOLING.md).
Before saving, the first boot writes its XMS block to the flash tier; the
second boot runs on the flash the first left with one of those pages changed
in it, and after the load the tier must be that boot's: its own blobs, every
page valid but the changed one. The core of 30bb8b3 restored the first boot's
tier with the image and kept the changed page valid (FAIL). The second boot
cannot start on a fresh extflash.bin instead: the card's flash-cache index
then names a blob that is not there, and a capture in that boot never
returns (the firmware sits in HAL_GPIO_ReadPin).

Then a third boot on that card with the state cut short and the card full:
the load must be refused with nothing touched (x86_ss_refused), a save must fail
and leave the file it was to replace as it was and no half of its own, both must
be told on the screen (x86_ss_said), and the guest go on parked after both. The
core of 00cc549 loads what there is (FAIL); c5f91de's loses the old file (FAIL).
That boot also finds the whole state as POWER's file, which is one for every title,
with another title's mark in it: refused without a word, the title starts afresh.

The free-space step only checks that clusters stay at 32 KB or under: the
gwemu card is 128 MB, so the 32 GB overflow Master of Orion hit (c752134)
cannot happen here, and undoing that fix still passes. The negative control
that was run: READ.TXT with one byte changed stops the guest at BAD2; the core
from before the image was looked for in the folder (8a3b6dc) fails with
x86_cd_mount_rc -4 and BAD8.

    python3 tests/test_folder_retrogo.py [--only sleep|savestate] [--keep-temp]
                                         [--core dosat.bin --elf dos_core.elf]
"""
import argparse
import struct
import atexit
import copy
import filecmp
import os
import re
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
from scripts.common.sdcard import QemuSDCardManager                   # noqa: E402

CORE_MAGIC = 0x54494E59
STEP = {0xBAD1: "open READ.TXT", 0xBAD2: "read READ.TXT",
        0xBAD3: "create/write OUT.TXT", 0xBAD4: "read OUT.TXT back",
        0xBAD5: "find first *.TXT", 0xBAD6: "MD SUB / write SUB\\X.TXT",
        0xBAD7: "free space (AH=36h)",
        0xBAD8: "read D:\\README.TXT off the CD image in the folder"}
CD_TEXT = b"DosAT CD test\r\n"
INST_STEP = {0xBAD1: "AH=19h is not D: -- the launch did not start on the CD",
             0xBAD2: "the environment's program path is not D:\\SETUP.COM",
             0xBAD3: "EXEC CHILD.COM off the CD / its exit code",
             0xBAD4: "read A:\\DISK.ID (A: = DISCOS\\DISCO1)",
             0xBAD5: "select A:, DISK.ID relative, AH=47h on A:, back to C:",
             0xBAD6: "MD C:\\GAME and write/read C:\\GAME\\DISK.ID",
             0xBAD7: "find first A:\\*.ID",
             0xBAD8: "AH=43h on C:\\GAME\\ (trailing separator) is not a directory",
             0xBAD9: "EXEC COMMAND.COM /C D:\\CHILD (or a bare COMMAND.COM) failed",
             0xBADA: "find first C:\\GAME\\*.* (directories too) did not return \".\""}


def nasm(src, dst):
    subprocess.run(["nasm", "-f", "bin", "-o", dst, src], check=True)


def lay_basic(content, tmp):
    """The game's folder: files, a subfolder, a CD image inside it."""
    title = os.path.join(content, "dos", "FOLDT")
    os.makedirs(title)
    nasm(os.path.join("tests", "guest", "foldt.asm"), os.path.join(title, "FOLDT.COM"))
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
    return launcher


def lay_install(content, tmp):
    """An installer: SETUP.COM and CHILD.COM on a CD image, started from D:,
    with A: the folder DISCOS\\DISCO1 (its sibling DISCO2 is the next disk)."""
    title = os.path.join(content, "dos", "INSTT")
    for d in ("DISCO1", "DISCO2"):
        os.makedirs(os.path.join(title, "DISCOS", d))
        with open(os.path.join(title, "DISCOS", d, "DISK.ID"), "wb") as f:
            f.write(d.encode())
    setup = os.path.join(tmp, "SETUP.COM")
    child = os.path.join(tmp, "CHILD.COM")
    nasm(os.path.join("tests", "guest", "instt.asm"), setup)
    nasm(os.path.join("tests", "guest", "childt.asm"), child)
    os.makedirs(os.path.join(title, "CD"))
    with open(os.path.join(title, "CD", "INSTT.ISO"), "wb") as f:
        f.write(build_iso({"SETUP.COM": open(setup, "rb").read(),
                           "CHILD.COM": open(child, "rb").read()}))
    launcher = os.path.join(tmp, "INSTT.dos")
    with open(launcher, "w") as f:
        f.write("[autoexec]\nmount a DISCOS\\DISCO1\n"
                "imgmount d C:\\CD\\INSTT.ISO -t iso\nd:\nSETUP\n")
    return launcher


SLEEP_STEP = {0xBAD1: "open READ.TXT", 0xBAD2: "create OUT.TXT",
              0xBAD3: "open D:\\README.TXT",
              0xBAD4: "read READ.TXT through the held handle",
              0xBAD5: "write/read back OUT.TXT through the held handle",
              0xBAD6: "read D:\\README.TXT through the held handle",
              0xBAD7: "XMS detect / allocate / move", 0xBAD8: "memory, XMS or EMS differs",
              0xBAD9: "EMS frame / allocate / map", 0xBADA: "the x87 is not as it was left"}
SLEEP_TL = """\
4.0  press a
5.0  press a
"""


CLOCK = "overclock = 2"     # the sleep scenario's [cpu] line; --flash-fast changes it


def lay_sleep(content, tmp, mem=False):
    """Three handles held open across a POWER sleep (sleept.asm); with `mem`,
    its memory, XMS and EMS patterns as well (the command tail "M")."""
    title = os.path.join(content, "dos", "SLEEPT")
    os.makedirs(os.path.join(title, "CD"))
    nasm(os.path.join("tests", "guest", "sleept.asm"),
         os.path.join(title, "SLEEPT.COM"))
    with open(os.path.join(title, "READ.TXT"), "wb") as f:
        f.write(b"DosAT folder test\r\n")
    with open(os.path.join(title, "CD", "SLEEPT.ISO"), "wb") as f:
        f.write(build_iso({"README.TXT": CD_TEXT}))
    launcher = os.path.join(tmp, "SLEEPT.dos")
    with open(launcher, "w") as f:
        # The clock too: the firmware wakes at its own menu's (sleep_wait).
        f.write(("" if mem else f"[cpu]\n{CLOCK}\n")
                + "[autoexec]\nimgmount d C:\\CD\\SLEEPT.ISO -t iso\nSLEEPT.COM"
                + (" M" if mem else "") + "\n")
    return launcher


SCENARIOS = (("folder", lay_basic, STEP), ("installer", lay_install, INST_STEP),
             ("sleep", lay_sleep, SLEEP_STEP), ("savestate", lay_sleep, SLEEP_STEP))


def build_folder_core(tmp, quiet=True):
    core_dir = os.path.join(tmp, "core")
    packed = os.path.join(tmp, "dosat.bin")
    r = subprocess.run(["make", "-f", "Makefile.core", "-j8", "pack",
                        f"BUILD_DIR={core_dir}",
                        f"PACKED_BIN={packed}"],
                       stdout=subprocess.DEVNULL if quiet else None,
                       stderr=subprocess.PIPE, text=True)
    if r.returncode != 0:
        print(r.stderr[-3000:])
        return None, None
    return packed, os.path.join(core_dir, "dos_core.elf")


def guest_regs(b, syms):
    """AX and BP of the guest (sleept.asm keeps its loop count in BP)."""
    st = b.read_uint32(syms["cpu_state_ptr"])
    if not st:
        return 0, 0
    return b.read_uint32(st + 0) & 0xFFFF, b.read_uint32(st + 20) & 0xFFFF


def ft_state(b, syms):
    """The flash tier's blob pointers and page count (main.c, statics)."""
    return ([b.read_uint32(syms["ft_blob"] + 4 * g) for g in range(16)],
            b.read_uint32(syms["x86_ft_pages"]))


def ft_valid_pages(b, syms):
    return sum(bin(x).count("1") for x in
               (b.read_uint32(syms["ft_valid"] + 4 * i) for i in range(64)))


def wait_for(cond, seconds, step=0.5):
    deadline = time.time() + seconds
    while time.time() < deadline:
        if cond():
            return True
        time.sleep(step)
    return cond()


def run_savestate(args, fw, fw_root, tmp, core, elf, syms, steps):
    """Save with the folder's files open, boot again on that card with a
    different set open, load: the guest's handles must still be its own."""
    work = os.path.join(tmp, "savestate")
    os.makedirs(work)
    content = os.path.join(work, "content")
    shutil.copytree(os.path.join(fw_root, "sd_content"), content)
    launcher = lay_sleep(content, work, mem=True)
    sd1, sd2 = os.path.join(work, "sd1.img"), os.path.join(work, "sd2.img")
    subprocess.run([sys.executable, "scripts/sdcard.py", "--image", sd1,
                    "--core", core, "--rom", launcher, "--content", content],
                   check=True, stdout=subprocess.DEVNULL)

    # Its own timeline, with no quit: the default quits at 35 s, and a state
    # (1.5 MB) takes gwemu's SPI card well over a minute to write or read.
    # The test stops gwemu itself.
    tl = os.path.join(work, "boot.tl")
    with open(tl, "w") as f:
        f.write("4.0  press a\n5.0  press a\n")
    args = copy.copy(args)
    args.timeline = tl

    def boot(sd, flash=None):
        return open_target(args, Image(
            bank1=os.path.join(fw, "qemu_bank1.bin"),
            bank2=os.path.join(fw, "qemu_bank2.bin"),
            extflash=flash or os.path.join(fw, "extflash.bin"),
            sdcard=sd, elf=elf, intflash_bank=1))

    def bad(ax):
        return (ax & 0xFFF0) == 0xBAD0

    # First boot: the loop runs with three handles open; save.
    flash1 = os.path.join(work, "flash1.bin")
    runner = boot(sd1)
    runner.card_out = sd2
    runner.flash_out = flash1
    try:
        runner.start()
        b = runner.backend
        if not wait_for(lambda: b.read_uint32(syms["core_ready"]) and
                        guest_regs(b, syms)[1] > 0, 240, 2.0):
            ax, _ = guest_regs(b, syms)
            print(f"FAIL: first boot: the guest never looped (AX 0x{ax:04x}"
                  f"{', ' + steps.get(ax, '') if bad(ax) else ''})")
            return False
        wait_for(lambda: b.read_uint32(syms["frames_rendered"]) >= 5, 30)
        # THE FLASH TIER INTO THE STATE: two whole checks read the XMS block
        # from the card (in 1 KB pieces: XMS_IO_PIECE) with no store between,
        # which makes its pages worth a blob; write one. The second boot runs
        # on the flash this one leaves, with ONE of those pages changed in it
        # below: the state says that page is in flash, the flash says
        # otherwise. (The flash serves only whole aligned pages -- the
        # pager's, which DOS/4GW titles like Doom read -- so this guest's 1 KB
        # moves never read from it: the check is on the tier's state.)
        ft = "x86_ft_capture_req" in syms and "ft_blob" in syms
        if ft:
            n0 = guest_regs(b, syms)[1]
            wait_for(lambda: bad(guest_regs(b, syms)[0]) or
                     guest_regs(b, syms)[1] >= (n0 + 130) & 0xFFFF, 240, 2.0)
            b.write_uint32(syms["x86_ft_capture_req"], 1)
            wait_for(lambda: b.read_uint32(syms["x86_ft_result"]), 120, 1.0)
            res = b.read_uint32(syms["x86_ft_result"])
            caps = (b.read_uint32(syms["x86_ft_captures"])
                    if "x86_ft_captures" in syms else 0)
            print(f"first boot: flash capture result 0x{res:x}, "
                  f"{caps} capture(s), "
                  f"{b.read_uint32(syms['x86_ft_pages'])} pages in flash, "
                  f"{ft_valid_pages(b, syms)} valid, blob 0 at "
                  f"0x{b.read_uint32(syms['ft_blob']):08x}")
            # THE TIER CAN BEAT THE REQUEST. Its own rule (ft_poll) writes a
            # blob once FT_NEW_MIN pages are hot, and the block is 32 pages,
            # exactly FT_NEW_MIN. Then the request finds nothing new (result
            # 2: fewer than FT_HEAT_PAGES) with the block already in flash.
            # A battery under host load did that, 2026-12-23.
            took = res >= 0x10000 or (res == 2 and caps >= 1)
            if not took or not ft_valid_pages(b, syms):
                print("FAIL: the XMS block never reached the flash tier, so "
                      "the load below proves nothing about it")
                return False
            blob0 = b.read_uint32(syms["ft_blob"])
        f0 = b.read_uint32(syms["frames_rendered"])
        e0 = b.read_uint32(syms["x86_ss_errors"])   # a boot resume that found no file
        b.write_uint32(syms["x86_ss_request"], 1)
        t_save = time.time()
        wait_for(lambda: b.read_uint32(syms["x86_ss_saves"]) or
                 b.read_uint32(syms["x86_ss_errors"]) > e0 or
                 b.read_uint32(syms["x86_ss_refused"]), 300, 2.0)
        t_save = time.time() - t_save
        saves = b.read_uint32(syms["x86_ss_saves"])
        why = (f"errors {b.read_uint32(syms['x86_ss_errors'])}, refused "
               f"{b.read_uint32(syms['x86_ss_refused'])}, request "
               f"{b.read_uint32(syms['x86_ss_request'])}, frames "
               f"{f0} -> {b.read_uint32(syms['frames_rendered'])}")
        ax1, n1 = guest_regs(b, syms)
        pgw = b.read_uint32(syms["pgf_writes"])
        xmw = b.read_uint32(syms["xms_bytes_written"])
    finally:
        runner.stop()
    print(f"first boot: saved {saves} in {t_save:.0f} s ({why}; loop {n1}, "
          f"AX 0x{ax1:04x}; pagefile slots written {pgw}, XMS bytes {xmw})")
    if saves != 1 or not os.path.exists(sd2):
        print("FAIL: the state was not saved")
        return False
    if ft:
        # One page of the blob, changed in the flash the second boot gets
        # (as another title's write over the cache would): the first page
        # its map names.
        if not os.path.exists(flash1):
            print("FAIL: gwemu left no external flash to boot on again")
            return False
        with open(flash1, "r+b") as fl:
            fl.seek(blob0 - 0x90000000)
            m = struct.unpack("<2048H", fl.read(4096))
            ft_pg = next(i for i, x in enumerate(m) if x)
            fl.seek(blob0 - 0x90000000 + m[ft_pg] * 4096 + 100)
            x = fl.read(4)
            fl.seek(-4, 1)
            fl.write(bytes(c ^ 0xFF for c in x))
        print(f"flash for the second boot: XMS page {ft_pg} changed in blob 0")
    # The state must carry pagefile records and the XMS store, or the
    # memory check after the load proves nothing about those two paths.
    if not pgw or not xmw:
        print("FAIL: the guest's memory never reached the pagefile or XMS")
        return False

    # Second boot on what the first left: MARK.TXT is there, so the guest
    # holds four other handles and parks at 5A5Ah; then load.
    runner = boot(sd2, flash1 if ft else None)
    try:
        runner.start()
        b = runner.backend
        if not wait_for(lambda: b.read_uint32(syms["core_ready"]) and
                        guest_regs(b, syms)[0] == 0x5A5A, 40):
            print(f"FAIL: second boot: the guest never parked at 5A5Ah "
                  f"(AX 0x{guest_regs(b, syms)[0]:04x})")
            return False
        # The boot's own resume attempt (no off.sav here: one error) comes
        # at the first rendered frame, which may be after the guest parks;
        # counted after it, so it is not read as the load failing.
        wait_for(lambda: b.read_uint32(syms["frames_rendered"]) >= 5, 30)
        e0 = b.read_uint32(syms["x86_ss_errors"])
        ft_before = ft_state(b, syms) if ft else None
        b.write_uint32(syms["x86_ss_request"], 2)
        t_load = time.time()
        wait_for(lambda: b.read_uint32(syms["x86_ss_loads"]) or
                 b.read_uint32(syms["x86_ss_errors"]) > e0 or
                 b.read_uint32(syms["x86_ss_refused"]), 300, 2.0)
        t_load = time.time() - t_load
        loads = b.read_uint32(syms["x86_ss_loads"])
        refused = b.read_uint32(syms["x86_ss_refused"])
        if ft:
            ft_after, ft_valid_after = ft_state(b, syms), ft_valid_pages(b, syms)
            ft_pg_valid = (b.read_uint32(syms["ft_valid"] + 4 * (ft_pg >> 5))
                           >> (ft_pg & 31)) & 1
        time.sleep(4.0)
        ax2, n2 = guest_regs(b, syms)
        # sleept.asm compares all its memory and its XMS block every 64
        # loops and parks on a mismatch: 128 loops on, one whole check passed.
        # The first check after a load pages ~320 pages back in from gwemu's
        # SPI card: 90 s was too short for it once (old core, 2026-12-18).
        wait_for(lambda: bad(guest_regs(b, syms)[0]) or
                 guest_regs(b, syms)[1] >= (n2 + 128) & 0xFFFF, 240, 2.0)
        ax3, n3 = guest_regs(b, syms)
        if bad(ax3) or n3 < (n2 + 128) & 0xFFFF:     # where it is, for the log
            pcs = []
            for _ in range(6):
                try:
                    pc = b.read_register("pc")
                except Exception:
                    break
                pcs.append(next((f"{n}+{pc - a:#x}" for n, a in sorted(
                    syms.items(), key=lambda kv: -kv[1]) if a <= pc and pc - a < 0x1000),
                    hex(pc)))
                time.sleep(1.0)
            print("second boot: PC samples " + ", ".join(pcs))
        diag = ", ".join(f"{k} {b.read_uint32(syms[k])}" for k in
                         ("guest_insns_total", "guest_halted", "frames_rendered",
                          "pgf_errors", "xms_file_errors", "x86_ss_errors",
                          "x86_ft_pages", "x86_ft_reads", "x86_ft_captures",
                          "x86_ft_result", "x86_ft_matched", "x86_ft_card_ms",
                          "x86_ft_refused", "x86_ft_capture_ms",
                          "x86_ft_ss_pages", "x86_ft_ss_proved", "x86_ss_nobig")
                         if k in syms)
        if "x86_ss_ms" in syms:          # filled in (gwemu's ms mean nothing)
            diag += ", x86_ss_ms " + str([b.read_uint32(syms["x86_ss_ms"] + 4 * k)
                                          for k in range(8)])
    finally:
        runner.stop()
    print(f"second boot: {diag}")
    print(f"second boot: loaded {loads} in {t_load:.0f} s (refused {refused}); loop {n2} "
          f"(AX 0x{ax2:04x}), then {n3} (AX 0x{ax3:04x})")
    ok = True
    if loads != 1:
        print("FAIL: the state was not loaded")
        ok = False
    if ft:
        # After the load the tier must be THIS boot's: its own blobs, and as
        # valid exactly the pages whose restored bytes the flash still holds
        # -- all but the changed one. A core that takes the image's statics
        # keeps the first boot's view and calls the changed page valid too:
        # a pager page there would be read in place from bytes that are not
        # the guest's.
        print(f"second boot: flash tier before the load {ft_before[1]} pages, "
              f"blob 0 0x{ft_before[0][0]:08x}; after {ft_after[1]} pages, "
              f"blob 0 0x{ft_after[0][0]:08x}, {ft_valid_after} valid, the "
              f"changed page {'VALID' if ft_pg_valid else 'not valid'}")
        if ft_after != ft_before or ft_pg_valid or ft_valid_after != ft_before[1] - 1:
            print("FAIL: after the load the flash tier is not this boot's")
            ok = False
    for ax in (ax2, ax3):
        if bad(ax):
            print(f"FAIL: after the load the guest stopped at {steps.get(ax, hex(ax))}")
            ok = False
            break
    if ok and not (n3 >= n2 + 128 and n2 >= n1):
        print("FAIL: after the load the loop did not go on from where it was saved"
              " through a whole memory check")
        ok = False
    return ok and run_cut(boot, sd2, work, syms)


SAV = "::/roms/dos/dosat_ss_test.sav"       # ss_test_path in src/main.c, "~" while it is being written


def run_cut(boot, sd2, work, syms):
    """Third boot, on the first one's card with its state cut to 64 KB and the
    card filled up: loading that must be refused with nothing touched, and a save
    with no room for it must fail with the file that was there intact, leaving
    none of its own and not hurting the game."""
    sd3, sd4 = os.path.join(work, "sd3.img"), os.path.join(work, "sd4.img")
    os.rename(sd2, sd3)
    spec = QemuSDCardManager(sd3).spec
    sav, fill = os.path.join(work, "cut.sav"), os.path.join(work, "fill.bin")

    def mtool(*a, check=True):
        return subprocess.run(a, check=check, capture_output=True, text=True)

    def is_there(spec, name):
        return mtool("mdir", "-i", spec, name, check=False).returncode == 0
    if is_there(spec, SAV + "~"):
        print("FAIL: the first boot's save left its working file on the card")
        return False
    mtool("mcopy", "-n", "-i", spec, SAV, sav)
    size = os.path.getsize(sav)
    with open(sav, "r+b") as f:             # ss_hdr_t.title
        f.seek(68)
        mark = f.read(4)
        f.seek(68)
        f.write(bytes(c ^ 0xFF for c in mark))
    mtool("mmd", "-D", "s", "-i", spec, "::/data", check=False)
    mtool("mcopy", "-o", "-i", spec, sav, "::/data/off.sav")
    os.truncate(sav, 65536)
    mtool("mcopy", "-o", "-i", spec, sav, SAV)
    free = int("".join(re.search(r"([\d ]+) bytes free", mtool(
        "mdir", "-i", spec, "::/").stdout).group(1).split()))
    with open(fill, "wb") as f:
        f.truncate(free - 128 * 1024)
    mtool("mcopy", "-i", spec, fill, "::/FILL.BIN")
    os.remove(fill)

    runner = boot(sd3)
    runner.card_out = sd4
    try:
        runner.start()
        b = runner.backend
        if not wait_for(lambda: b.read_uint32(syms["core_ready"]) and
                        guest_regs(b, syms)[0] == 0x5A5A, 60):
            print(f"FAIL: third boot: the guest never parked at 5A5Ah "
                  f"(AX 0x{guest_regs(b, syms)[0]:04x})")
            return False
        wait_for(lambda: b.read_uint32(syms["frames_rendered"]) >= 5, 30)

        def now():
            return [b.read_uint32(syms["x86_ss_" + n])
                    for n in ("loads", "saves", "refused", "errors", "said")]

        def ask(what):
            n0 = now()
            b.write_uint32(syms["x86_ss_request"], what)
            wait_for(lambda: now()[4] != n0[4] or now()[:2] != n0[:2], 200, 1.0)
            d = [y - x for x, y in zip(n0, now())]
            f0, i0 = b.read_uint32(syms["frames_rendered"]), b.read_uint32(syms["guest_insns_total"])
            alive = wait_for(lambda: b.read_uint32(syms["frames_rendered"]) > f0 + 5 and
                             b.read_uint32(syms["guest_insns_total"]) != i0, 40)
            return d, alive and guest_regs(b, syms)[0] == 0x5A5A
        start = now()
        cut, cut_ok = ask(2)
        full, full_ok = ask(1)
    finally:
        runner.stop()
    spec = QemuSDCardManager(sd4).spec
    left = is_there(spec, SAV + "~")
    old = os.path.join(work, "old.sav")
    mtool("mcopy", "-n", "-i", spec, SAV, old, check=False)
    kept = os.path.exists(old) and filecmp.cmp(old, sav, shallow=False)
    print(f"third boot: another title's POWER file: {start}")
    print(f"third boot: a state of {size} bytes cut to 65536: loads, saves, refused, "
          f"errors, said {cut}, the game goes on: {bool(cut_ok)}; a save on a full card: "
          f"{full}, goes on: {bool(full_ok)}, the file before it intact: {kept}, "
          f"half a file left: {left}")
    ok = True
    if start != [0, 0, 1, 0, 0]:
        print("FAIL: another title's POWER file was not refused, or was told")
        ok = False
    if cut != [0, 0, 1, 0, 1] or not cut_ok:
        print("FAIL: a state cut short was not refused untouched, and told")
        ok = False
    if full != [0, 0, 0, 1, 1] or not full_ok or left or not kept:
        print("FAIL: a save on a full card did not fail cleanly")
        ok = False
    return ok


def run_scenario(args, fw, fw_root, tmp, core, elf, syms, name, lay, steps):
    if name == "savestate":
        return run_savestate(args, fw, fw_root, tmp, core, elf, syms, steps)
    work = os.path.join(tmp, name)
    os.makedirs(work)
    # The card's root: sd_content, then the title's folder beside it.
    content = os.path.join(work, "content")
    shutil.copytree(os.path.join(fw_root, "sd_content"), content)
    launcher = lay(content, work)
    sd = os.path.join(work, "sd.img")
    subprocess.run([sys.executable, "scripts/sdcard.py", "--image", sd,
                    "--core", core, "--rom", launcher, "--content", content],
                   check=True, stdout=subprocess.DEVNULL)
    image = Image(bank1=os.path.join(fw, "qemu_bank1.bin"),
                  bank2=os.path.join(fw, "qemu_bank2.bin"),
                  extflash=os.path.join(fw, "extflash.bin"),
                  sdcard=sd, elf=elf, intflash_bank=1)
    if name == "sleep":
        tl = os.path.join(work, "sleep.tl")
        with open(tl, "w") as f:
            f.write(SLEEP_TL)
        args = copy.copy(args)
        args.timeline = tl
    runner = open_target(args, image)
    try:
        runner.start()
        t0 = time.time()
        b = runner.backend
        deadline = time.time() + 25
        while time.time() < deadline and b.read_uint32(syms["core_magic"]) != CORE_MAGIC:
            time.sleep(0.25)
        if b.read_uint32(syms["core_magic"]) != CORE_MAGIC:
            print("FAIL: the core never ran")
            dump_log(b, os.path.join(fw, "gw_retro_go.elf"), tail=30)
            return False
        if name == "sleep":
            return sleep_wait(runner, b, syms, t0, steps, work)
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
        frames = (b.read_uint32(syms["x86_pg_frames_total"])
                  if "x86_pg_frames_total" in syms else -1)
        diag = ""
        if eax != 0xC0DE:           # what DOS was last asked, to name the cause
            for n in ("x86_dos_last_path", "x86_dos_exec_last_err",
                      "x86_dos_last_error"):
                if n not in syms:
                    continue
                if n == "x86_dos_last_path":
                    raw = bytes(b.read_memory(syms[n], 48)).split(b"\0")[0]
                    diag += f" {n}={raw.decode(errors='replace')!r}"
                else:
                    diag += f" {n}=0x{b.read_uint32(syms[n]):x}"
    finally:
        runner.stop()

    print(f"guest AX 0x{eax:04x}; x86_hostfs_opens {opens}; "
          f"x86_cd_mount_rc {cd_rc}; x86_pg_frames_total {frames}")
    ok = True
    if eax != 0xC0DE:
        print(f"FAIL: the guest stopped at "
              f"{steps.get(eax, 'no answer (never parked)')}")
        print(f"  DOS:{diag}")
        ok = False
    if cd_rc != 0:
        print(f"FAIL: x86_cd_mount_rc {cd_rc} -- the image in the folder "
              f"was not mounted")
        ok = False
    if opens == 0:
        print("FAIL: x86_hostfs_opens is 0 -- the files did not come off the card")
        ok = False
    return ok


def sleep_wait(runner, b, syms, t0, steps, work):
    """The sleep scenario's verdict: BP (loops done) before POWER, when the
    console is back, and once the pause overlay is closed. Times are from
    gwemu's start, as the timeline's are.

    THE WAKE IS WAITED FOR, NOT TIMED. gwemu's STOP returns at the next
    SysTick, so the console is back as soon as the firmware has saved the
    state -- anywhere from before 27 s to after 42 s in the runs of
    2026-12-18..22 -- and the pause overlay then holds the game until a key
    other than POWER is pressed and released. The fixed timeline this had
    (POWER again at 27 s, B at 31 s) met that overlay before it opened, after,
    or slept a second time: 12 FAIL in 17 runs, none at a failed step. So B
    is pressed from the moment the loop freezes until it moves on.

    NOR IS POWER. At a fixed 20 s, with everything to be over at 55 s, a slow PC
    had the guest still starting, or the console still saving: on 2026-12-25 the
    core before and the core after a change both failed one run in four, and
    every other wake came 15 to 33 s after POWER. So POWER is pressed once the
    guest has gone round 20 times, and the wake has a minute: this fails when
    the console does not wake, and says how long it took."""
    def regs():
        st = b.read_uint32(syms["cpu_state_ptr"])
        if not st:
            return 0, 0
        return b.read_uint32(st + 0) & 0xFFFF, b.read_uint32(st + 20) & 0xFFFF

    def rd(name):
        return b.read_uint32(syms[name]) if name in syms else -1

    def at(t):
        time.sleep(max(0.0, t0 + t - time.time()))

    def bad(ax):
        return (ax & 0xFFF0) == 0xBAD0

    def clocks():
        """PLL1's N (140 is 280 MHz, 170 level 2's 340) and Q, whether the flash
        is on it or on the HSI (RCC_PLL1DIVR, RCC_CDCCIPR), and the divider of
        the flash's controller (OCTOSPI1_DCR2)."""
        divr = b.read_uint32(0x58024430)
        return ((divr & 0x1FF) + 1, (divr >> 16 & 0x7F) + 1,
                "PLL1Q" if b.read_uint32(0x5802444C) >> 4 & 3 == 1 else "HSI",
                (b.read_uint32(0x5200500C) & 0xFF) + 1)

    if getattr(runner, "qmp", None) is None:
        print("FAIL: the sleep scenario presses B over QMP, which a "
              "--stdio-gdb run does not have")
        return False
    while regs()[1] < 20 and time.time() < t0 + 50.0:   # running
        time.sleep(0.25)
    ax0, n0 = regs()
    held = rd("ft_index")
    clock = clocks()
    t_pwr = time.time() - t0
    runner.qmp.send_key("POWER", hold_ms=600)
    # The loop count stops at POWER and moves again only once the console is
    # back AND the overlay closed. Asleep = no loop for 2 s after the press.
    at(t_pwr + 1.0)
    last, t_last = regs()[1], time.time()
    while time.time() < t0 + t_pwr + 30.0 and time.time() - t_last < 2.0:
        n = regs()[1]
        if n != last:
            last, t_last = n, time.time()
        time.sleep(0.25)
    t_frozen = time.time() - t0
    ax1, n1 = regs()            # the count it slept with
    lent = rd("ft_index")       # the flash index's heap: the firmware's meanwhile
    # B from then on, not from x86_sleep_wakes: a core without the callbacks
    # has no such counter, and it is the one this must catch (BAD4/BAD5 on
    # the first loop after the wake). A press while the firmware saves or
    # sleeps is lost, one held across the overlay's opening is ignored by its
    # debounce, and the next one closes it.
    presses, t_wake = 0, None
    ax2, n2 = ax1, n1
    while time.time() < t0 + t_pwr + 60.0:
        if t_wake is None and rd("x86_sleep_wakes") >= 1:
            t_wake = time.time() - t0
        ax2, n2 = regs()
        if bad(ax2) or n2 >= n1 + 2:    # one whole loop of file work after it
            break
        runner.press("b", delay=1.0)    # 0.6 s held, then released
        presses += 1
    time.sleep(1.0)
    ax3, n3 = regs()
    wakes, flushes, dropped = (rd("x86_sleep_wakes"), rd("x86_sleep_flushes"),
                               rd("x86_sleep_dropped"))
    back = rd("ft_index")
    clock = (clock, clocks())
    print(f"loops: {n0} at POWER ({t_pwr:.1f} s, AX 0x{ax0:04x}), {n1} frozen at "
          f"{t_frozen:.1f} s, {n3} after {presses} B (AX 0x{ax3:04x}, "
          f"{time.time() - t0:.1f} s; wake seen at "
          f"{'%.1f s, %.1f after POWER' % (t_wake, t_wake - t_pwr) if t_wake is not None else 'none'}); "
          f"x86_sleep_flushes {flushes}, x86_sleep_wakes {wakes}, "
          f"x86_sleep_dropped {dropped}; the flash index's heap {held:#x} in play, "
          f"{lent:#x} asleep, {back:#x} after; PLL1 N, Q, the flash's clock and "
          f"divider {clock[0]} before the sleep, {clock[1]} after")
    ok = True
    want = {"overclock = 2": (170, 7, "PLL1Q", 1),
            "flash_fast = 1": (140, 7, "PLL1Q", 1),
            "flash_fast = 2": (140, 2, "PLL1Q", 3)}[CLOCK]
    if "x86_" + CLOCK.split()[0] in syms and clock != (want, want):
        print(f"FAIL: `[cpu] {CLOCK}` is {want}, in play and after the wake, "
              f"where the firmware leaves its own menu's clocks")
        ok = False
    if "ft_index" in syms and (not held or lent or not back):
        print("FAIL: the flash index's heap is held in play and lent to the "
              "firmware while it saves the state")
        ok = False
    for ax in (ax0, ax1, ax2, ax3):
        if bad(ax):
            print(f"FAIL: the guest stopped at {steps.get(ax, hex(ax))}")
            ok = False
            break
    if n1 == 0:                 # the count it slept with (n0 may be 0: a slow start)
        print("FAIL: the guest was not looping before the sleep")
        ok = False
    if "x86_sleep_flushes" in syms and flushes != 1:
        print(f"FAIL: x86_sleep_flushes {flushes} -- the files were not "
              f"flushed once before the sleep")
        ok = False
    if "x86_sleep_wakes" in syms and wakes != 1:
        print(f"FAIL: x86_sleep_wakes {wakes} -- the console did not sleep "
              f"and wake once")
        ok = False
    if ok and n3 < n1 + 2:
        print("FAIL: the loop did not move on after the wake")
        ok = False
    if not ok:                  # the overlay still up, or the guest stopped?
        try:
            r = runner.qmp.screendump(os.path.join(work, "sleep-end.ppm"))
            if isinstance(r, dict) and "error" in r:
                print(f"no screen: {r['error']}")
            else:
                print(f"screen at the end: {os.path.join(work, 'sleep-end.ppm')} "
                      f"(kept with --keep-temp)")
        except Exception as exc:
            print(f"no screen: {exc}")
        pcs = []
        for _ in range(4):
            try:
                pc = b.read_register("pc")
            except Exception:
                break
            pcs.append(next((f"{n}+{pc - a:#x}" for n, a in sorted(
                syms.items(), key=lambda kv: -kv[1]) if a <= pc and pc - a < 0x1000),
                hex(pc)))
            time.sleep(0.5)
        print("PC samples " + ", ".join(pcs))
    return ok


def main():
    p = argparse.ArgumentParser(description=__doc__,
                                formatter_class=argparse.RawDescriptionHelpFormatter)
    add_target_args(p)
    p.add_argument("--only", choices=[n for n, _, _ in SCENARIOS],
                   help="run one scenario")
    p.add_argument("--core", help="a packed folder core to test instead of "
                   "building one (with --elf); e.g. an older one, as a "
                   "negative control")
    p.add_argument("--elf", help="the --core's dos_core.elf")
    p.add_argument("--flash-fast", type=int, choices=(1, 2),
                   help="the sleep scenario with `[cpu] flash_fast` in place of "
                   "`overclock`; the --core must be built with "
                   "EXTRA_CFLAGS=-DX86_FLASH_FAST=2, or it sees no SPI1 card in "
                   "gwemu and leaves the flash alone")
    p.add_argument("--firmware-dir",
                   default="references/game-and-watch-retro-go-sd/build")
    args = p.parse_args()
    if args.flash_fast:
        if not args.core:
            p.error("--flash-fast needs a --core built with -DX86_FLASH_FAST=2")
        global CLOCK
        CLOCK, args.only = f"flash_fast = {args.flash_fast}", "sleep"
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
        if args.core:
            core, elf = args.core, args.elf
        else:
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

        ok = True
        for name, lay, steps in SCENARIOS:
            if args.only and name != args.only:
                continue
            print(f"-- {name}")
            if not run_scenario(args, fw, fw_root, tmp, core, elf, syms,
                                name, lay, steps):
                ok = False
        print("\nPASS" if ok else "\nFAIL")
        return ok
    finally:
        clean()


if __name__ == "__main__":
    sys.exit(0 if main() else 1)
