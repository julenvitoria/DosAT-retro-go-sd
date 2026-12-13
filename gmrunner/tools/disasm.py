#!/usr/bin/env python3
"""Disassemble the bytecode of a GameMaker Studio 1.x data.win (bytecode 14).

    python3 gmrunner/tools/disasm.py DATA.WIN gml_Object_obj_player_Create_0
    python3 gmrunner/tools/disasm.py DATA.WIN --grep alarm      # names only
"""
import argparse
import os
import struct
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from gmwin import DataWin, INSTANCE_NAMES, OPS, TYPE_NAMES  # noqa: E402


def fmt(w, code):
    out = []
    for a, op, t1, t2, low, opd in w.instructions(code):
        name = OPS.get(op, f"?{op:02x}")
        rel = (a - code.offset) // 4
        ty = f".{TYPE_NAMES.get(t1, t1)}"
        if op in (0x03, 0x41) or 0x04 <= op <= 0x16:
            ty += f".{TYPE_NAMES.get(t2, t2)}"
        arg = ""
        if isinstance(opd, tuple) and opd[0] == "var":
            inst = struct.unpack("<h", struct.pack("<H", low))[0]
            where = INSTANCE_NAMES.get(inst, f"obj{inst}") if inst < 0 \
                else f"obj{inst}"
            kind = {0x00: "[array]", 0x80: "[stacktop]", 0xA0: ""}.get(
                opd[2], f"[{opd[2]:#x}]")
            arg = f"{kind}{where}.{opd[1]}"
        elif isinstance(opd, tuple) and opd[0] == "func":
            arg = f"{opd[1]}(argc={low})"
        elif op in (0xB7, 0xB8, 0xB9, 0xBB, 0xBC):
            arg = f"-> {(opd - code.offset) // 4}"
        elif op == 0x82:
            arg = str(low & 0xFF)
        elif opd is not None:
            arg = repr(opd)
        out.append(f"{rel:5d}  {name}{ty:8s} {arg}")
    return "\n".join(out)


def main():
    p = argparse.ArgumentParser(description=__doc__,
                                formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("data_win")
    p.add_argument("name", nargs="?", help="code entry name (or substring)")
    p.add_argument("--grep", help="list code entry names containing this")
    a = p.parse_args()
    w = DataWin(a.data_win)
    if a.grep:
        for c in w.codes:
            if a.grep in c.name:
                print(c.name, c.length)
        return
    hits = [c for c in w.codes if c.name == a.name] or \
        [c for c in w.codes if a.name in c.name]
    for c in hits[:3]:
        print(f"== {c.name} ({c.length} bytes)")
        print(fmt(w, c))


if __name__ == "__main__":
    main()
