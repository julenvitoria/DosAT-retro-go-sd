#!/usr/bin/env python3
"""
Tier-1 check that the BIOS ROM, F0000-FFFFF, reads and takes no store.

The case that found it is Prehistorik 2 (console, 2026-12-17): INT 3 pointed at
F000:00FC, `mov al,[bx] / xor byte [bx],55h / sub al,[bx] / add cs:[code],al`.
On a PC the XOR changes nothing and AL is 0; with the page mapped like RAM it
was 55h, the game spoiled its own code with it and died a level later. That
sequence is the first thing the guest here runs. Then, in order: a word store;
stores and read-modify-writes on the BIOS page itself, where the load half must
see the ROM's byte (FCh + 4 = 0 with ZF and CF); XCHG; REP STOSB over a whole
page; the font read back with REP MOVSB; a far call INTO the ROM; and the word
read at 0xFFFFE that DOS/4GW makes, half in the ROM and half in what A20 makes
of 0x100000, with a store just before it.

The same guest then runs with the pages mapped like RAM: those answers must be
the wrong ones, or the test could not tell.
"""
import argparse
import struct
import sys
import time

sys.path.insert(0, ".")
from scripts.common.runner import add_runner_args, build_and_create_runner
from scripts.common.elf import get_symbols

CODE, RES, FONT = 0x3000, 0x6000, 0x6100    # tests/main.c CDT_CODE; results
MODEL, DATE0 = 0xFC, ord("0")


def guest():
    c = bytearray()

    def e(*b):
        c.extend(b)

    def res(slot):                          # mov ss:[RES+slot],al  (SS = 0)
        e(0x36, 0xA2, (RES + slot) & 0xFF, (RES + slot) >> 8)

    e(0xFC, 0xB8, 0x00, 0xF0, 0x8E, 0xD8, 0x8E, 0xC0)   # cld; ds = es = F000
    # 0: the title's check
    e(0xBB, 0xFC, 0x00, 0x8A, 0x07, 0x80, 0x37, 0x55, 0x2A, 0x07); res(0)
    # 1, 2: a word store, read back
    e(0xC7, 0x06, 0x00, 0x02, 0x34, 0x12, 0xA1, 0x00, 0x02); res(1)
    e(0x88, 0xE0); res(2)
    # 3: the model byte after a store
    e(0xC6, 0x06, 0xFE, 0xFF, 0x00, 0xA0, 0xFE, 0xFF); res(3)
    # 4, 5: add byte [FFFE],4 -> the flags of FCh + 4; and the byte after it
    e(0x80, 0x06, 0xFE, 0xFF, 0x04, 0x9F, 0x88, 0xE0); res(4)
    e(0xA0, 0xFE, 0xFF); res(5)
    # 6, 7: xchg al,[FFF5] gives the byte that was there, and leaves it
    e(0xB0, 0x00, 0x86, 0x06, 0xF5, 0xFF); res(6)
    e(0xA0, 0xF5, 0xFF); res(7)
    # 8, 9: rep stosb over F000:0000-0FFF, then two bytes of it
    e(0x31, 0xFF, 0xB9, 0x00, 0x10, 0xB0, 0x00, 0xF3, 0xAA)
    e(0xA0, 0x00, 0x00); res(8)
    e(0xA0, 0x00, 0x08); res(9)
    # 10: call far F000:F900 (mov al,5Ah / retf), planted by the host
    e(0xB0, 0x00, 0x9A, 0x00, 0xF9, 0x00, 0xF0); res(10)
    # 11, 12: a store, then the word at 0xFFFFE (FFFF:000E)
    e(0xC6, 0x06, 0x00, 0x00, 0x77)
    e(0xB8, 0xFF, 0xFF, 0x8E, 0xD8, 0xA1, 0x0E, 0x00); res(11)
    e(0x88, 0xE0); res(12)
    # the glyph of 'A' from the CGA font, F000:FA6E + 41h * 8, to 0:FONT
    e(0xB8, 0x00, 0xF0, 0x8E, 0xD8, 0x31, 0xC0, 0x8E, 0xC0)
    off = 0xFA6E + 0x41 * 8
    e(0xBE, off & 0xFF, off >> 8, 0xBF, FONT & 0xFF, FONT >> 8)
    e(0xB9, 0x08, 0x00, 0xF3, 0xA4, 0xF4)
    return bytes(c)


WANT = [(0, 0x00, "the title's check: a byte of the ROM changed under XOR"),
        (1, 0xFF, "a word store stuck (low byte)"),
        (2, 0xFF, "a word store stuck (high byte)"),
        (3, MODEL, "the model byte took a store"),
        (4, 0x57, "ADD did not load the ROM's byte (flags of FCh + 4: "
                  "CF PF AF ZF)"),
        (5, MODEL, "the model byte took a read-modify-write"),
        (6, DATE0, "XCHG did not load the ROM's byte"),
        (7, DATE0, "XCHG stored into the ROM"),
        (8, 0xFF, "REP STOSB stuck (first byte)"),
        (9, 0xFF, "REP STOSB stuck (middle of the page)"),
        (10, 0x5A, "code in the ROM did not run"),
        (11, MODEL, "the straddling word's low byte")]


def run(b, syms, protect):
    ram = syms["test_ram"]
    b.write_memory(ram + CODE, guest())
    b.write_memory(ram + RES, bytes(16))
    b.write_memory(ram + FONT, bytes(8))
    b.write_memory(syms["romtest_code"], b"\xB0\x5A\xCB" + bytes(13))
    b.write_uint32(syms["run_romtest_flag"], 1 if protect else 2)
    for _ in range(200):
        if b.read_uint32(syms["run_romtest_flag"]) == 0:
            break
        time.sleep(0.05)
    else:
        return None
    return ([b.read_uint32(syms["romtest_r"] + 4 * i) for i in range(4)],
            bytes(b.read_memory(ram + RES, 16)),
            bytes(b.read_memory(ram + FONT, 8)),
            b.read_memory(ram, 1)[0])


def main(args):
    runner = build_and_create_runner(args)
    try:
        runner.start()
        b = runner.backend
        syms = get_symbols("test_core.elf")
        for n in ("run_romtest_flag", "romtest_r", "romtest_code",
                  "test_ram", "x86_rom_page"):
            if n not in syms:
                print(f"missing symbol {n} -- rebuild tests/main.c")
                return False
        time.sleep(0.5)
        got = run(b, syms, True)
        if got is None:
            print("FAIL: the arm never completed")
            return False
        r, v, font, low0 = got
        print(f"exit {r[0]}  stores thrown away {r[1]}  ROM bytes "
              f"{r[2]:06x}  answers {v[:13].hex(' ')}  glyph {font.hex(' ')}")
        ok = True
        for i, want, why in WANT + [(12, low0, "the straddling word's high "
                                               "byte (A20 closed: linear 0)")]:
            if v[i] != want:
                print(f"FAIL [{i}] got {v[i]:02x} want {want:02x}: {why}")
                ok = False
        if r[2] != 0xB0 << 16 | DATE0 << 8 | MODEL:
            print(f"FAIL: the BIOS page itself changed ({r[2]:06x})")
            ok = False
        if not any(font) or font == b"\xff" * 8:
            print(f"FAIL: the font did not read back ({font.hex(' ')})")
            ok = False
        if not r[1]:
            print("FAIL: no store was counted; nothing was protected")
            ok = False

        got = run(b, syms, False)
        if got is None:
            print("FAIL: the control never completed")
            return False
        r, v, _, _ = got
        if v[0] != 0x55 or v[3] == MODEL or r[1]:
            print(f"FAIL: mapped like RAM the check answers {v[0]:02x} (want "
                  f"55) and the model byte {v[3]:02x}: this guest cannot tell "
                  f"a ROM from RAM")
            ok = False
        else:
            print("control: mapped like RAM the title's check answers 55h")
        print("\nPASS" if ok else "\nFAIL")
        return ok
    finally:
        runner.stop()


if __name__ == "__main__":
    p = argparse.ArgumentParser(description=__doc__)
    add_runner_args(p)
    sys.exit(0 if main(p.parse_args()) else 1)
