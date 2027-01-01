#!/usr/bin/env python3
"""
Tier-1 checks for EMS -- the LIM expanded-memory interface, driven by GUEST
CODE doing the real sequence a title does.

Open EMMXXXX0 with INT 21h AH=3Dh -> INT 67h AH=41h for the page frame ->
AH=43h allocate -> AH=44h map a logical page into a window -> WRITE 16 KB
THROUGH THAT WINDOW WITH ORDINARY STOSW -> remap the window to another logical
page -> write it too -> map the first one back -> READ IT BACK WITH ORDINARY
MOV AX,ES:[SI]. Nothing here pokes x86_ems_int67() directly.

WHY THAT MATTERS AND WHY IT IS DIFFERENT FROM test_xms.py. XMS is a COPY
interface: no guest instruction ever dereferences an XMS byte, so its memory is
never in the fold table. EMS is the opposite -- the page frame IS mapped, and
the only witness that the four windows really resolve to resident AXI is a
guest executing plain stores and loads against E000:0000. Each logical page is
16 KB, i.e. FOUR 4 KB granules, so every pass crosses three granule seams in
each direction.

THE PINNING PROPERTY, AND ITS CONTROL. The harness gives the pager TWELVE
frames for TWENTY-FOUR backing pages, so pressure must evict. Logical page 0 is
MAPPED, so its four granules are pinned and must survive untouched; logical
page 1 is allocated but UNMAPPED, so it is an ordinary pager page and the same
pressure must take it. If the pin were a no-op the two would behave identically
-- which is what makes "an UNPINNED EMS page WAS evicted" a control and not a
restatement.

THE TWO NEGATIVE CONTROLS, both of which must be SEEN to fail if the thing they
guard is vacuous:
  * "control: corruption through the window IS detected" -- one byte of the
    mapped page is flipped and the same verify loop re-run. If the guest's
    accumulator were vacuous this would come back clean.
  * "control: an UNPINNED EMS page WAS evicted" -- above.
plus the guest's own refusals: a physical page out of range, a logical page out
of range, an unissued handle and an unimplemented function each have to come
back with the documented AH code.

ONE PAGE IN TWO WINDOWS (phase F). AH=44h may show one logical page in two
windows, and a window sliding one page at a time (0-3, then 1-4) does it on
every step. The pin is ONE BIT per backing page, so the unmap of either window
used to clear the pin the other still relied on, and the next squeeze could
hand that frame to another page under the window. Phase F maps 0 and 1, moves
window 0 onto page 1, moves window 1 on to page 2, and asserts page 1 is still
pinned, page 0 (shown nowhere now) is not -- the control that an unmap still
unpins -- and that window 0 still resolves to page 1's frames after two
squeezes. Phases F2/F3 show a SECOND handle's page 1 in window 2 and unmap it:
the key is the global page, so it must be unpinned while window 0 shows the
first handle's page 1. Phase G frees both handles and asserts no backing page
is left pinned, which x86_ems_pinned_pages (mapped window granules) cannot
see. --negative builds -DX86_EMS_PIN_SHARED=0, the unconditional unpin, and
expects the pin to be gone and window 0 on other frames.

The store is a plain RAM buffer standing in for the pagefile, exactly as the
pager and XMS arms' do, so the whole interface is proved with no card, no FatFs
and no firmware.
"""
import os
import subprocess
import sys
import time

sys.path.insert(0, ".")
from scripts.common.runner import add_runner_args, build_and_create_runner
from scripts.common.elf import get_symbols

PAGES = 6           # what the harness advertises
ALLOC = 4           # what the guest allocates
FRAME = 0xE000      # the page frame segment
DEV_HANDLE = 5       # the lowest free one, as in DOS
HANDLES = 40        # x86_ems.h X86_EMS_HANDLES


def run_arm(b, syms, flag, result, count):
    b.write_uint32(syms[flag], 1)
    for _ in range(600):
        if b.read_uint32(syms[flag]) == 0:
            break
        time.sleep(0.05)
    else:
        return None
    return [b.read_uint32(syms[result] + 4 * i) for i in range(count)]


def main(args):
    runner = build_and_create_runner(args)
    try:
        runner.start()
        b = runner.backend
        syms = get_symbols(getattr(args, "elf", None) or "test_core.elf")
        for n in ("run_ems_flag", "ems_r"):
            if n not in syms:
                print(f"missing symbol {n}")
                return False

        time.sleep(0.5)
        r = run_arm(b, syms, "run_ems_flag", "ems_r", 83)
        neg = getattr(args, "negative", False)
        if r is None:
            print("FAIL: target never ran the EMS test")
            return False

        checks = [
            # ---- the interface came up at all, and it CHECKED the frame
            ("EMS claimed the page frame",             r[34], 1),
            ("  ... and did not have to refuse it",    r[35], 0),

            # ---- detection, both routes a title uses
            ("INT 21h AH=3Dh opened EMMXXXX0",         r[0], DEV_HANDLE),
            ("  ... with CF clear",                    r[1], 0),
            ("the INT 67h device header says EMMXXXX0", r[36], 1),

            # ---- the interface answers
            ("AH=40h manager status",                  r[2], 0x00),
            ("AH=41h page frame segment",              r[3], FRAME),
            ("  ... status",                           r[4], 0x00),
            ("AH=42h pages free, before",              r[5], PAGES),
            ("AH=42h pages total",                     r[6], PAGES),
            ("AH=43h allocated 4 pages",               r[7], 0x00),
            ("  ... handle 1",                         r[8], 1),
            ("AH=46h version is 3.2",                  r[19], 0x0032),

            # ---- THE POINT OF THE ARM
            ("the granules really are shuffled",       r[28], 1),
            ("AH=44h mapped page 0 into window 0",     r[9], 0x00),
            ("AH=44h remapped window 0 to page 1",     r[10], 0x00),
            ("AH=44h mapped page 0 back",              r[11], 0x00),
            ("16 KB WRITTEN AND READ THROUGH THE FRAME"
             " -- byte exact across 3 seams",          r[12], 0),
            # three in phase A, plus phase C's remap of the evicted page
            ("four mappings were made",                r[37], 4),

            # ---- the residency rule, asserted directly
            ("all four granules of a mapped page are pinned", r[26], 1),
            ("  ... and that is 4 pages, not 1",       r[27], 4),
            ("a straddle across two window granules is SERVED"
             " (backing frame's slack)",               r[40], 1),
            ("the squeeze really evicted something",   r[29], 1),
            ("x86_pg_exhausted stayed 0",              r[30], 1),
            ("A MAPPED PAGE WAS NEVER A VICTIM",       r[31], 1),
            ("  ... and still reads back byte exact",  r[13], 0),

            # ---- the negative controls
            ("control: an UNPINNED EMS page WAS evicted", r[32], 1),
            ("control: corruption through the window IS detected", r[33], 1),

            # ---- the evicted page comes BACK from the store
            ("AH=44h mapped page 1 into window 1",     r[14], 0x00),
            ("the EVICTED page round-tripped through the store", r[15], 0),

            # ---- a window in lent frames, and their owner takes them back
            ("the page came back into the lent frames",  r[56], 4),
            ("taken back: the window shows the pool's",  r[57], 4),
            ("  ... both windows still pinned",          r[58], 8),
            ("  ... and every byte is the same",         r[59], 0),

            # ---- the refusals, each with its documented code
            ("a physical page out of range is refused", r[16], 0x8B),
            ("a logical page out of range is refused",  r[17], 0x8A),
            ("an unissued handle is refused",           r[18], 0x83),
            ("an unimplemented function is LOUD",       r[25], 0x84),

            # ---- accounting, and the memory coming back
            ("AH=4Bh handle count (incl. the driver's)", r[20], 2),
            ("AH=4Ch pages owned",                     r[21], ALLOC),
            ("AH=42h pages free while held",           r[22], PAGES - ALLOC),
            ("AH=45h deallocated",                     r[23], 0x00),
            ("AH=42h pages free after",                r[24], PAGES),
            ("deallocate released EVERY pin",          r[38], 0),
            ("no store I/O errors",                    r[39], 0),

            # ---- phase E: EMS 4.0, the EMS40 module's calls
            ("4.0: AH=43h allocated 2 pages",          r[42] >> 8, 0x00),
            ("4.0: AX=5301h named the handle",         r[43] >> 8, 0x00),
            ("4.0: AX=5401h found it by name",         r[44], r[41]),
            ("  ... status",                           r[45] >> 8, 0x00),
            ("4.0: AX=5402h total handles",            r[46], HANDLES),
            ("4.0: AX=5801h four mappable windows",    r[47], 4),
            ("4.0: AX=5901h raw pages free",           r[48], PAGES - 2),
            ("  ... total",                            r[49], PAGES),
            ("4.0: AX=5100h shrank the handle",        r[50] >> 8, 0x00),
            ("  ... to BX=1 page",                     r[51], 1),
            ("4.0: AX=5200h attribute: volatile",      r[52], 0x0000),
            ("4.0: AH=45h freed it",                   r[53] >> 8, 0x00),
            ("moving: three blocks, filled",           r[60], 0),
            ("AX=5100h with a neighbour in the way",   r[61], 0x00),
            ("  ... every byte and both windows",      r[62], 0),
            ("  ... past the last free page: 88h",     r[63], 0x88),
            ("AH=43h with the free pages in pieces",   r[64], 0x00),
            ("  ... every byte and the window",        r[65], 0),
            ("  ... all three freed",                  r[66], 0),
            ("  ... six pages free",                   r[67], 6),
            ("  ... nothing left pinned",              r[68], 0),
            ("IOCTL 4402h EMMXXXX0: 6 bytes read",     r[54], 6),
            ("  ... the EMM's ID word 0023h",          r[55], 0x0023),

            # ---- phase F: one page in two windows, then the window slides on
            ("F: allocate 3 and four AH=44h maps, every AH", r[72], 0x00),
            ("F: THE PAGE WINDOW 1 LEFT, STILL SHOWN IN WINDOW 0,"
             " IS STILL PINNED",                       r[73], 0 if neg else 1),
            ("  ... control: the page NO window shows was unpinned", r[74], 1),
            ("  ... window 0 still shows that page's frames"
             " after two squeezes",                    r[75], 0 if neg else 1),
            ("  ... the squeezes really evicted",      r[76], 1),
            ("  ... x86_pg_exhausted did not move",    r[77], 1),
            ("F2/F3: a second handle, AH=43h and AH=44h map/unmap,"
             " every AH",                              r[79], 0x00),
            ("  ... ITS page 1, pinned while shown, UNPINNED once shown"
             " nowhere (window 0 shows the first handle's page 1)",
                                                       r[80], 1),
            ("G: AH=45h freed phase F's handle",       r[78] >> 8, 0x00),
            ("  ... and the second one",               r[81] >> 8, 0x00),
            ("  ... and NO backing page is left pinned", r[82], 1),
        ]

        bad = 0
        for name, got, want in checks:
            ok = got == want
            bad += not ok
            print(f"  {'PASS' if ok else 'FAIL'}: {name}: {got}"
                  + ("" if ok else f" (expected {want})"))

        if bad:
            print(f"FAIL: {bad} of {len(checks)} checks")
            return False
        print(f"PASS: {len(checks)} checks")
        return True
    finally:
        runner.stop()


if __name__ == "__main__":
    import argparse
    p = argparse.ArgumentParser(description=__doc__)
    add_runner_args(p)
    p.add_argument("--negative", action="store_true",
                   help="expect the SHARED-PAGE defect: builds with "
                        "-DX86_EMS_PIN_SHARED=0, the unmap that unpins a page "
                        "another window still shows (--clean is forced)")
    args = p.parse_args()
    if args.negative:
        # The control has to be a different BUILD, and a stale object file
        # would silently make it the same one.
        os.environ["X86_EMS_PIN_SHARED"] = "0"
        args.clean = True
    ok = False
    try:
        ok = main(args)
    finally:
        if args.negative:
            # make does not see -D flags either: leave no negative objects
            # behind for the next default build to link.
            subprocess.run(["make", "clean"], stdout=subprocess.DEVNULL,
                           stderr=subprocess.DEVNULL)
    sys.exit(0 if ok else 1)
