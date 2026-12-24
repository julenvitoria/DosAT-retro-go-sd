#!/usr/bin/env python3
"""Find the loops a game's program has WRITTEN OUT: the same few instructions copied
tens or hundreds of times in a row, with only an address changing from one to the next.

    python3 tests/jit/unrolled.py HERETIC.EXE DARK.EXE ...

Why it matters to the translator (docs/16 section 7): a drawer written out like that is
entered at another point for each height or length, so every entry is one more block
that runs to the end of the loop, and the code cache fills with copies of the same
thing. Dark Forces was the first seen; Heretic and Hexen draw the same way; Doom and
Doom II, whose drawers are real loops, do not.

It compares the file with itself, shifted by every period from 10 to 40 bytes, and
prints the stretches where a copy differs from the next in three bytes at most (a
32-bit displacement that goes up or down by less than 64 KB). Data can look the same
(tables of zeros and of FFh are left out; a table of similar records is not): read the
bytes, and disassemble before believing it. Counts code, not time.
"""
import argparse
import os

import numpy as np

COPIES = 24                 # fewer is not worth a line
PERIODS = range(10, 41)     # bytes: 4 to 12 instructions
DIFFER = 3


def stretches(data):
    """(start, end, period), the shortest period first where several fit."""
    a = np.frombuffer(data, dtype=np.uint8)
    full = np.concatenate(([0], np.cumsum(a != 0)))
    varied = np.concatenate(([0], np.cumsum(a[1:] != a[:-1])))
    found = []
    for p in PERIODS:
        same = np.concatenate(([0], np.cumsum(a[:-p] == a[p:])))
        n = len(same) - p
        ok = ((same[p:] - same[:-p] >= p - DIFFER)
              & (full[p:p + n] - full[:n] >= p * 0.6)
              & (varied[p - 1:p - 1 + n] - varied[:n] >= p * 0.6))
        edge = np.flatnonzero(np.diff(np.concatenate(([0], ok.view(np.int8), [0]))))
        for s, e in zip(edge[::2], edge[1::2]):
            if e - s >= p * COPIES and not any(
                    s >= S - 64 and e + p <= E + 64 for S, E, _ in found):
                found.append((int(s), int(e) + p, p))
    return sorted(found)


def main():
    p = argparse.ArgumentParser(description=__doc__,
                                formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("program", nargs="+")
    for path in p.parse_args().program:
        with open(path, "rb") as f:
            data = f.read()
        print(f"{os.path.basename(path)}  {len(data)} bytes")
        for s, e, n in stretches(data):
            print(f"  {s:07x}..{e:07x}  {(e - s) // n:4d} copies of {n:2d} bytes   "
                  f"{data[s + 3 * n:s + 4 * n].hex(' ')}")


if __name__ == "__main__":
    main()
