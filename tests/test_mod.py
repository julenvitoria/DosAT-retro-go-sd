#!/usr/bin/env python3
"""
Tier-1 check of the module LOADER (x86_mod.c, design in x86_mod.h).

The harness's table has a module TESTMOD claiming INT 21h AH=EEh with no
static entry (scripts/mod_pack.py --extra), so a guest call to it goes
through the loader: header checks, read into the slot, cache sync, call. The
test writes the module FILE itself: the 32-byte header, then six Thumb
instructions that call the core's x86_set_ax(0x1234) and return 1 ("handled")
-- so a pass proves the loaded code really runs and really reaches the core.

The guest calls AH=EEh twice. Expected:
  * a good file: AX=1234h both times, ONE load, two module calls;
  * the same at another place inside the slot (modules are laid end to end
    there, x86_mod.h), loaded and run;
  * five bad files, each refused for its own reason and never run -- another
    build's id, an address below the slot, an image larger than the slot, one
    that runs past its end, a wrong magic. A refused call is answered as if there were no module:
    EEh is past DOS 5's last function, so AL=0 and no error.
The refusals are the negative controls: if the loader skipped a check, the
corresponding run would come back with AX=1234h.
"""
import argparse
import struct
import sys
import time

sys.path.insert(0, ".")
from scripts.common.runner import add_runner_args, build_and_create_runner
from scripts.common.elf import get_symbols

CODE = 0x3000              # tests/main.c CDT_CODE
RES = 0x6000
CF = 0x0001
MAGIC, ABI = 0x444F4D44, 1
SLOT_BYTES = 8208
ERR = {0: "none", 1: "no slot", 2: "read", 3: "magic", 4: "build id",
       5: "address", 6: "size"}

# xor ax,ax / mov ds,ax, then twice: mov ax,EE00h / int 21h / store AX, FLAGS.
GUEST = bytes([0x31, 0xC0, 0x8E, 0xD8,
               0xB8, 0x00, 0xEE, 0xCD, 0x21, 0xA3, 0x00, 0x60,
               0x9C, 0x58, 0xA3, 0x02, 0x60,
               0xB8, 0x00, 0xEE, 0xCD, 0x21, 0xA3, 0x04, 0x60,
               0x9C, 0x58, 0xA3, 0x06, 0x60,
               0xF4])


def image(set_ax):
    """push {r4,lr}; ldr r0,=0x1234; ldr r3,=x86_set_ax; blx r3; movs r0,#1;
    pop {r4,pc} -- with the two literals at +12 and +16."""
    code = struct.pack("<6H", 0xB510, 0x4802, 0x4B02, 0x4798, 0x2001, 0xBD10)
    return code + struct.pack("<II", 0x1234, set_ax | 1)


def module_file(bid, load, img, size=None, magic=MAGIC):
    size = len(img) if size is None else size
    return struct.pack("<8I", magic, ABI, bid, load, size, 0, load | 1, 0) + img


def run(b, syms, data):
    ram = syms["test_ram"]
    b.write_memory(syms["modtest_img"], data)
    b.write_uint32(syms["modtest_img_len"], len(data))
    b.write_memory(ram + CODE, GUEST)
    b.write_memory(ram + RES, bytes(8))
    b.write_uint32(syms["run_modtest_flag"], 1)
    for _ in range(200):
        if b.read_uint32(syms["run_modtest_flag"]) == 0:
            break
        time.sleep(0.05)
    else:
        return None
    r = [b.read_uint32(syms["modtest_r"] + 4 * i) for i in range(7)]
    w = struct.unpack("<4H", bytes(b.read_memory(ram + RES, 8)))
    return r, w


def main(args):
    runner = build_and_create_runner(args)
    try:
        runner.start()
        b = runner.backend
        syms = get_symbols("test_core.elf")
        for n in ("run_modtest_flag", "modtest_r", "modtest_img",
                  "modtest_img_len", "test_ram", "x86_set_ax"):
            if n not in syms:
                print(f"missing symbol {n} -- rebuild tests/main.c")
                return False
        time.sleep(0.5)
        # The slot address and the build id are the harness's own; ask once.
        got = run(b, syms, b"")
        if got is None:
            print("FAIL: the arm never completed")
            return False
        slot, bid = got[0][4], got[0][5]
        img = image(syms["x86_set_ax"])
        cases = [
            ("good", module_file(bid, slot, img), None),
            # Modules are laid end to end in the slot: any place inside it is
            # good, one below it is not, and one that runs past its end is
            # too big for where it sits.
            ("inside slot", module_file(bid, slot + 4096, img), None),
            ("other build", module_file(bid ^ 1, slot, img), 4),
            ("other address", module_file(bid, slot - 16, img), 5),
            ("too big", module_file(bid, slot, img, size=SLOT_BYTES + 1), 6),
            ("past the end", module_file(bid, slot + SLOT_BYTES - 16, img), 6),
            ("bad magic", module_file(bid, slot, img, magic=0x12345678), 3),
        ]
        ok = True
        print(f"slot 0x{slot:08x}, build id 0x{bid:08x}")
        for label, data, err in cases:
            got = run(b, syms, data)
            if got is None:
                print(f"FAIL [{label}]: the arm never completed")
                return False
            r, w = got
            print(f"[{label:13}] AX {w[0]:04x}/{w[2]:04x} flags {w[1]:04x}/{w[3]:04x}"
                  f"  loads {r[1]} calls {r[2]} refused {ERR.get(r[3], r[3])}"
                  f" resident 0x{r[6]:x}")
            if err is None:
                if (w[0], w[2]) != (0x1234, 0x1234):
                    print(f"FAIL [{label}]: the loaded module did not answer")
                    ok = False
                if r[1] != 1 or r[2] != 2:
                    print(f"FAIL [{label}]: expected 1 load and 2 calls")
                    ok = False
            else:
                if r[3] != err:
                    print(f"FAIL [{label}]: refused for {ERR.get(r[3], r[3])}, "
                          f"expected {ERR[err]}")
                    ok = False
                if r[1] != 0 or r[2] != 0:
                    print(f"FAIL [{label}]: a refused module was loaded or run")
                    ok = False
                if w[0] & 0xFF or w[1] & CF:    # EEh: past DOS 5's last function
                    print(f"FAIL [{label}]: a refused call must answer AL=0, CF=0")
                    ok = False
        print("\nPASS" if ok else "\nFAIL")
        return ok
    finally:
        runner.stop()


if __name__ == "__main__":
    p = argparse.ArgumentParser(description=__doc__)
    add_runner_args(p)
    sys.exit(0 if main(p.parse_args()) else 1)
