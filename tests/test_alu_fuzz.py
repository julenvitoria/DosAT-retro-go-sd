#!/usr/bin/env python3
"""
Differential fuzz of the ARITHMETIC core against Unicorn, in 16-bit real mode.

## Why this exists

`tests/test_opcodes.py` is 273 HAND-WRITTEN cases, and a hand-written case can
only pin down a behaviour someone already thought of. Wolfenstein 3-D's
corrupted gameplay was traced to `finetangent[]` -- a table the guest COMPUTES
at startup through Borland's software 80x87 emulator, i.e. through plain
integer instructions -- coming out wrong on our core while the level map, the
player position and the whole video path were byte-correct. That is a class of
bug no picture and no golden can localise, and no hand-written case had
covered: the arithmetic is right for the operands somebody chose and wrong for
the ones a mantissa normalisation actually produces.

So this fuzzes the instructions such an emulator lives on -- the Grp2 shifts
and rotates by 1/imm8/CL, the Grp3 multiply and divide, the carry-consuming
add/subtract, the decimal/sign-extension helpers and the 0F bit and
double-shift set (BT/BTS/BTR/BTC, BSF/BSR, SHLD/SHRD) -- over RANDOM operands,
and compares registers and flags against Unicorn instruction by instruction.

## What it does NOT compare, and why

* **AF after shifts, rotates, logic and MUL/DIV/IMUL/IDIV.** x86 leaves it
  architecturally undefined there and the two implementations are entitled to
  disagree. Same rule `scripts/trace_diff.py` already applies.
* **OF after a multi-bit shift or rotate.** Also undefined; only the count==1
  forms pin it.
* F6/F7 /1 (TEST's undocumented alias) is graded against Unicorn running the
  /0 form, which is all Unicorn accepts; our core runs the /1 bytes as given.
* A case that FAULTS on either side (a divide overflow) is skipped rather than
  compared -- the fault path has its own tests, and a #DE leaves Unicorn and
  our core in deliberately different states.

## Running it

    python3 tests/test_alu_fuzz.py                  # 4000 cases, seeded
    python3 tests/test_alu_fuzz.py --cases 20000
    python3 tests/test_alu_fuzz.py --seed 7 --group grp2
    python3 tests/test_alu_fuzz.py --replay 1234    # one case, verbosely

The seed is printed and fixed by default, so a failure is reproducible and the
suite is not a different test on every run.
"""

import argparse
import os
import random
import sys
import time

sys.path.append(os.path.abspath(os.path.join(os.path.dirname(__file__), "..")))
from scripts.common.runner import build_and_create_runner, add_runner_args  # noqa: E402
from scripts.common.elf import get_symbols                                  # noqa: E402

# Mirrors tests/test_opcodes.py -- same struct, same offsets file.
import re


def _generated_offsets(path="x86_offsets.inc"):
    out = {}
    for line in open(path):
        m = re.match(r"\s*\.equ\s+(\w+)\s*,\s*(\d+)", line)
        if m:
            out[m.group(1)] = int(m.group(2))
    return out


OFF = _generated_offsets()
CR0_OFFSET = OFF["CPU_CR0"]
EXIT_REASON_OFFSET = OFF["CPU_EXIT_REASON"]
HLE_ENABLED_OFFSET = OFF["CPU_HLE_ENABLED"]
PIT_COUNTER_OFFSET = OFF["CPU_PIT_COUNTER"]
HARD_INT_OFFSET = OFF["CPU_HARD_INT_PENDING"]

SEG_BASE_OFFSETS = {"ES": 52, "CS": 64, "SS": 76, "DS": 88, "FS": 100, "GS": 112}
SEG_ORDER = ("ES", "CS", "SS", "DS", "FS", "GS")

CF, PF, AF, ZF, SF, OF = 1 << 0, 1 << 2, 1 << 4, 1 << 6, 1 << 7, 1 << 11

# Register order used by the x86 encoding, which is also the order the CPU
# struct stores them in.
REG16 = ["AX", "CX", "DX", "BX", "SP", "BP", "SI", "DI"]


class Case:
    """One instruction, its operands, and which flags are architecturally defined."""

    def __init__(self, name, code, regs, flags_in, flag_mask,
                 mem=None, count=1):
        self.name = name
        self.code = code
        self.regs = regs                # index -> 32-bit value
        self.flags_in = flags_in
        self.flag_mask = flag_mask      # flags worth comparing
        # An x87 case is not one instruction and its operands are not in
        # registers, so a case may carry memory to plant on BOTH sides and a
        # count of instructions to run. Everything else keeps count == 1 and
        # no memory, which is the shape every group before x87 had.
        self.mem = mem or {}
        self.count = count
        self.wide = False               # 32-bit operands: compare whole registers


def rnd16(rng):
    """Operands a normalisation loop actually produces: powers of two and their
    neighbours as often as uniform noise, because that is where a carry or a
    borrow changes the exponent."""
    r = rng.random()
    if r < 0.30:
        b = rng.randrange(16)
        return (1 << b) + rng.choice((-1, 0, 1)) & 0xFFFF
    if r < 0.40:
        return rng.choice((0, 1, 0xFFFF, 0x8000, 0x7FFF, 0x8001))
    return rng.randrange(0x10000)


def gen_grp2(rng):
    """C0/C1/D0/D1/D2/D3 -- ROL ROR RCL RCR SHL SHR SAL SAR, all three count
    forms, both widths."""
    op = rng.randrange(8)
    names = ["ROL", "ROR", "RCL", "RCR", "SHL", "SHR", "SAL", "SAR"]
    w16 = rng.random() < 0.5
    form = rng.choice(("1", "imm", "cl"))
    dest = rng.randrange(8) if w16 else rng.randrange(4)   # 8-bit: AL..BL only
    regs = {i: rnd16(rng) for i in range(8)}
    modrm = 0xC0 | (op << 3) | dest
    if form == "1":
        code = bytes([0xD1 if w16 else 0xD0, modrm])
        count = 1
    elif form == "imm":
        count = rng.randrange(0, 40)
        code = bytes([0xC1 if w16 else 0xC0, modrm, count])
    else:
        count = rng.randrange(0, 40)
        regs[1] = (regs[1] & 0xFF00) | count               # CL
        code = bytes([0xD3 if w16 else 0xD2, modrm])
    eff = count & 31
    mask = CF | PF | ZF | SF
    if op >= 4:                                            # a shift writes SF/ZF/PF
        if eff == 1:
            mask |= OF
    else:                                                  # a rotate leaves them alone
        mask = CF | (OF if eff == 1 else 0)
    if eff == 0:
        mask = 0                                           # no flag is touched at all
    nm = "%s %s,%s" % (names[op], REG16[dest] if w16 else ["AL", "CL", "DL", "BL"][dest],
                       "1" if form == "1" else (str(count) if form == "imm" else "CL"))
    return Case(nm, code, regs, rng.randrange(2) * CF, mask)


def gen_grp3(rng):
    """F6/F7 -- TEST NOT NEG MUL IMUL DIV IDIV, both widths."""
    op = rng.randrange(8)
    names = ["TEST", "TEST", "NOT", "NEG", "MUL", "IMUL", "DIV", "IDIV"]
    w16 = rng.random() < 0.5
    src = rng.randrange(8) if w16 else rng.randrange(4)
    regs = {i: rnd16(rng) for i in range(8)}
    if op in (6, 7):
        # Keep the divisor away from zero; a #DE is a different test.
        v = regs[src] & (0xFFFF if w16 else 0xFF)
        if v == 0:
            regs[src] |= 1
    modrm = 0xC0 | (op << 3) | src
    code = bytes([0xF7 if w16 else 0xF6, modrm])
    if op in (0, 1):
        code += bytes([rng.randrange(256)] if not w16
                      else [rng.randrange(256), rng.randrange(256)])
    if op in (0, 1):
        mask = CF | PF | ZF | SF | OF
    elif op == 2:
        mask = 0
    elif op == 3:
        mask = CF | PF | ZF | SF | OF
    elif op in (4, 5):
        mask = CF | OF
    else:
        mask = 0                                           # DIV/IDIV: all undefined
    nm = "%s %s" % (names[op], REG16[src] if w16 else ["AL", "CL", "DL", "BL"][src])
    return Case(nm, code, regs, rng.randrange(2) * CF, mask)


def gen_alu(rng):
    """The carry chain: ADC/SBB/ADD/SUB/CMP/AND/OR/XOR, r/m,r at both widths."""
    op = rng.randrange(8)
    names = ["ADD", "OR", "ADC", "SBB", "AND", "SUB", "XOR", "CMP"]
    w16 = rng.random() < 0.5
    d = rng.randrange(8) if w16 else rng.randrange(4)
    s = rng.randrange(8) if w16 else rng.randrange(4)
    regs = {i: rnd16(rng) for i in range(8)}
    code = bytes([(op << 3) | (1 if w16 else 0), 0xC0 | (s << 3) | d])
    nm = "%s %s,%s" % (names[op],
                       REG16[d] if w16 else ["AL", "CL", "DL", "BL"][d],
                       REG16[s] if w16 else ["AL", "CL", "DL", "BL"][s])
    return Case(nm, code, regs, rng.randrange(2) * CF,
                CF | PF | ZF | SF | OF | AF)


def gen_misc(rng):
    """CBW/CWD, AAM/AAD, SHLD/SHRD, XCHG, INC/DEC -- the helpers around the
    mantissa work."""
    regs = {i: rnd16(rng) for i in range(8)}
    which = rng.randrange(6)
    if which == 0:
        return Case("CBW", bytes([0x98]), regs, 0, 0)
    if which == 1:
        return Case("CWD", bytes([0x99]), regs, 0, 0)
    if which == 2:
        b = rng.randrange(1, 256)
        return Case("AAM %d" % b, bytes([0xD4, b]), regs, 0, PF | ZF | SF)
    if which == 3:
        b = rng.randrange(256)
        return Case("AAD %d" % b, bytes([0xD5, b]), regs, 0, PF | ZF | SF)
    if which == 4:
        # SHLD/SHRD Ew,Gw. The count is capped at the OPERAND SIZE: above it the
        # destination is architecturally undefined, and our core follows
        # dosbox-x's DSHLW/DSHRW there while Unicorn follows QEMU's. Grading
        # that would be grading two legal answers against each other.
        d, s = rng.randrange(8), rng.randrange(8)
        n = rng.randrange(0, 17)
        opc = rng.choice((0xA4, 0xAC, 0xA5, 0xAD))
        cl = opc in (0xA5, 0xAD)
        if cl:
            regs[1] = (regs[1] & 0xFF00) | n
            code = bytes([0x0F, opc, 0xC0 | (s << 3) | d])
        else:
            code = bytes([0x0F, opc, 0xC0 | (s << 3) | d, n])
        return Case("%s %s,%s,%s" % ("SHLD" if opc in (0xA4, 0xA5) else "SHRD",
                                     REG16[d], REG16[s],
                                     "CL=%d" % n if cl else str(n)),
                    code, regs, 0, (CF | PF | ZF | SF) if (n & 31) else 0)
    r = rng.randrange(8)
    inc = rng.random() < 0.5
    return Case("%s %s" % ("INC" if inc else "DEC", REG16[r]),
                bytes([(0x40 if inc else 0x48) | r]), regs,
                rng.randrange(2) * CF, PF | ZF | SF | OF | AF)


def gen_bits(rng):
    """0F A3/AB/B3/BB BT/BTS/BTR/BTC and 0F BC/BD BSF/BSR, register forms.

    The bit-string offset is deliberately drawn from the FULL signed 16-bit
    range, not from 0..15: the register form is defined to take it modulo the
    operand size, and an implementation that instead treats it as an unmasked
    shift agrees for the small offsets and disagrees for everything else."""
    regs = {i: rnd16(rng) for i in range(8)}
    if rng.random() < 0.6:
        opc, nm = rng.choice(((0xA3, "BT"), (0xAB, "BTS"),
                              (0xB3, "BTR"), (0xBB, "BTC")))
        d, s = rng.randrange(8), rng.randrange(8)
        if d != s:
            regs[s] = rng.choice((rng.randrange(0x10000), rng.randrange(16)))
        code = bytes([0x0F, opc, 0xC0 | (s << 3) | d])
        # Only CF is architecturally defined for the whole group.
        return Case("%s %s,%s" % (nm, REG16[d], REG16[s]), code, regs,
                    rng.randrange(2) * CF, CF)
    opc, nm = rng.choice(((0xBC, "BSF"), (0xBD, "BSR")))
    d, s = rng.randrange(8), rng.randrange(8)
    if rng.random() < 0.15:
        regs[s] = 0                                        # the ZF case
    code = bytes([0x0F, opc, 0xC0 | (d << 3) | s])
    # Only ZF is defined; the destination on a zero source is not, and Unicorn
    # leaves it alone exactly as we do, so the register comparison still holds.
    return Case("%s %s,%s" % (nm, REG16[d], REG16[s]), code, regs, 0, ZF)


def rnd32(rng):
    r = rng.random()
    if r < 0.30:
        b = rng.randrange(32)
        return ((1 << b) + rng.choice((-1, 0, 1))) & 0xFFFFFFFF
    if r < 0.40:
        return rng.choice((0, 1, 0xFFFFFFFF, 0x80000000, 0x7FFFFFFF, 0x80000001,
                           0xFFFF, 0x10000, 0x8000, 0xFFFF8000))
    if r < 0.55:
        return rng.randrange(0x10000)                      # small: 16.16 integers
    return rng.randrange(1 << 32)


REG32 = ["EAX", "ECX", "EDX", "EBX", "ESP", "EBP", "ESI", "EDI"]


def gen_wide(rng):
    """The 32-BIT operand forms, reached from real mode with a 66 prefix.

    Everything above is 8- and 16-bit, which is what a real-mode title and
    Borland's emulator use. A DOS/4GW title (Doom, Dark Forces) lives on the
    32-bit forms instead -- 16.16 fixed point is IMUL r/m32 then SHRD, and
    CDQ / SHLD / IDIV r/m32 -- and those went through no differential at all.
    Dark Forces turning but never walking (console, 2026-12-04) is what sent
    this here."""
    regs = {i: rnd32(rng) for i in range(8)}
    regs[4] = 0x8000                                       # keep a sane stack
    k = rng.randrange(12)
    d, s = rng.randrange(8), rng.randrange(8)
    cin = rng.randrange(2) * CF
    full = CF | PF | ZF | SF | OF
    def C(name, code, mask, fl=cin):
        c = Case(name, bytes([0x66]) + bytes(code), regs, fl, mask)
        c.wide = True
        return c
    if k == 0:                                             # Grp2 shifts/rotates
        op = rng.randrange(8)
        names = ["ROL", "ROR", "RCL", "RCR", "SHL", "SHR", "SAL", "SAR"]
        form = rng.choice(("1", "imm", "cl"))
        modrm = 0xC0 | (op << 3) | d
        count = 1
        if form == "1":
            code = [0xD1, modrm]
        elif form == "imm":
            count = rng.randrange(0, 40); code = [0xC1, modrm, count]
        else:
            count = rng.randrange(0, 40)
            regs[1] = (regs[1] & 0xFFFFFF00) | count; code = [0xD3, modrm]
        eff = count & 31
        if op >= 4:
            mask = CF | PF | ZF | SF | (OF if eff == 1 else 0)
        else:
            mask = CF | (OF if eff == 1 else 0)
        if eff == 0:
            mask = 0
        return C("%s %s,%s%d" % (names[op], REG32[d], form, count), code, mask)
    if k == 1:                                             # Grp3
        op = rng.choice((2, 3, 4, 5, 6, 7))
        names = ["TEST", "TEST", "NOT", "NEG", "MUL", "IMUL", "DIV", "IDIV"]
        if op in (6, 7):
            if regs[s] == 0:
                regs[s] = 1
            r = rng.random()
            if r < 0.5:                                    # CDQ-shaped dividend
                regs[2] = 0xFFFFFFFF if regs[0] & 0x80000000 else 0
            elif r < 0.9:                                  # FixedDiv-shaped
                v = rng.randrange(-(1 << 30), 1 << 30)
                q = (v << 16) & 0xFFFFFFFFFFFFFFFF
                regs[0], regs[2] = q & 0xFFFFFFFF, q >> 32
        mask = {2: 0, 3: full, 4: CF | OF, 5: CF | OF, 6: 0, 7: 0}[op]
        return C("%s %s" % (names[op], REG32[s]), [0xF7, 0xC0 | (op << 3) | s], mask)
    if k == 2:                                             # ALU r/m32,r32
        op = rng.randrange(8)
        names = ["ADD", "OR", "ADC", "SBB", "AND", "SUB", "XOR", "CMP"]
        return C("%s %s,%s" % (names[op], REG32[d], REG32[s]),
                 [(op << 3) | 1, 0xC0 | (s << 3) | d], full | AF)
    if k == 3:                                             # SHLD/SHRD
        n = rng.randrange(0, 32)
        opc = rng.choice((0xA4, 0xAC, 0xA5, 0xAD))
        if opc in (0xA5, 0xAD):
            regs[1] = (regs[1] & 0xFFFFFF00) | n
            code = [0x0F, opc, 0xC0 | (s << 3) | d]
        else:
            code = [0x0F, opc, 0xC0 | (s << 3) | d, n]
        return C("%s %s,%s,%d" % ("SHLD" if opc in (0xA4, 0xA5) else "SHRD",
                                  REG32[d], REG32[s], n), code,
                 (CF | PF | ZF | SF) if n else 0, 0)
    if k == 4:                                             # IMUL r32,r/m32
        return C("IMUL %s,%s" % (REG32[d], REG32[s]),
                 [0x0F, 0xAF, 0xC0 | (d << 3) | s], CF | OF)
    if k == 5:                                             # IMUL r32,r/m32,imm
        if rng.random() < 0.5:
            i = rng.randrange(256)
            return C("IMUL %s,%s,i8 %02x" % (REG32[d], REG32[s], i),
                     [0x6B, 0xC0 | (d << 3) | s, i], CF | OF)
        i = rnd32(rng)
        return C("IMUL %s,%s,i32 %08x" % (REG32[d], REG32[s], i),
                 [0x69, 0xC0 | (d << 3) | s] + list(i.to_bytes(4, "little")), CF | OF)
    if k == 6:                                             # MOVSX/MOVZX
        opc = rng.choice((0xB6, 0xB7, 0xBE, 0xBF))
        if opc in (0xB6, 0xBE):
            s &= 3
        return C("MOV%sX %s,r%d(%d)" % ("Z" if opc < 0xBE else "S", REG32[d], s, opc & 1),
                 [0x0F, opc, 0xC0 | (d << 3) | s], 0)
    if k == 7:
        return C(*rng.choice((("CWDE", [0x98], 0), ("CDQ", [0x99], 0))))
    if k == 8:                                             # BT group / BSF / BSR
        if rng.random() < 0.5:
            opc, nm = rng.choice(((0xA3, "BT"), (0xAB, "BTS"), (0xB3, "BTR"), (0xBB, "BTC")))
            return C("%s %s,%s" % (nm, REG32[d], REG32[s]),
                     [0x0F, opc, 0xC0 | (s << 3) | d], CF)
        opc, nm = rng.choice(((0xBC, "BSF"), (0xBD, "BSR")))
        if rng.random() < 0.15:
            regs[s] = 0
        return C("%s %s,%s" % (nm, REG32[d], REG32[s]),
                 [0x0F, opc, 0xC0 | (d << 3) | s], ZF)
    if k == 9:                                             # INC/DEC/NEG/NOT via FF/F7, short forms
        inc = rng.random() < 0.5
        return C("%s %s" % ("INC" if inc else "DEC", REG32[d]),
                 [(0x40 if inc else 0x48) | d], PF | ZF | SF | OF | AF)
    if k == 10:                                            # ALU r/m32,imm (81 / 83)
        op = rng.randrange(8)
        names = ["ADD", "OR", "ADC", "SBB", "AND", "SUB", "XOR", "CMP"]
        if rng.random() < 0.5:
            i = rng.randrange(256)
            return C("%s %s,i8 %02x" % (names[op], REG32[d], i),
                     [0x83, 0xC0 | (op << 3) | d, i], full | AF)
        i = rnd32(rng)
        return C("%s %s,i32 %08x" % (names[op], REG32[d], i),
                 [0x81, 0xC0 | (op << 3) | d] + list(i.to_bytes(4, "little")), full | AF)
    # SETcc after a 32-bit CMP: two instructions, the signed compare chain
    cc = rng.randrange(16)
    c = Case("CMP %s,%s; SET%x BL" % (REG32[d], REG32[s], cc),
             bytes([0x66, 0x39, 0xC0 | (s << 3) | d, 0x0F, 0x90 | cc, 0xC3]),
             regs, cin, full | AF, count=2)
    c.wide = True
    return c


MEM_AT = 0x400


def _mem_operand(rng, regs, reg_field):
    """A ModRM (+ prefix) that addresses MEM_AT, in one of the shapes a 32-bit
    title really emits. Returns (prefix_bytes, modrm_bytes, text). Sets the
    address registers in `regs`; they are EBX and ECX only."""
    k = rng.randrange(6)
    r = reg_field << 3
    if k == 0:                                             # [disp16]
        return [], [0x06 | r, MEM_AT & 0xFF, MEM_AT >> 8], "[d16]"
    if k == 1:                                             # [BX+disp8]
        d = rng.randrange(-128, 128)
        regs[3] = (MEM_AT - d) & 0xFFFF
        return [], [0x47 | r, d & 0xFF], "[BX%+d]" % d
    if k == 2:                                             # 67: [EBX]
        regs[3] = MEM_AT
        return [0x67], [0x03 | r], "[EBX]"
    if k == 3:                                             # 67: [disp32]
        return [0x67], [0x05 | r] + list(MEM_AT.to_bytes(4, "little")), "[d32]"
    if k == 4:                                             # 67: [EBX+disp32]
        d = rng.randrange(-0x300, 0x300)
        regs[3] = (MEM_AT - d) & 0xFFFFFFFF
        return [0x67], [0x83 | r] + list((d & 0xFFFFFFFF).to_bytes(4, "little")), "[EBX%+d]" % d
    sc = rng.randrange(4)                                  # 67: [EBX+ECX*n+disp8]
    idx = rng.randrange(0, 0x40)
    d = rng.randrange(-128, 128)
    regs[1] = idx
    regs[3] = (MEM_AT - (idx << sc) - d) & 0xFFFFFFFF
    return [0x67], [0x44 | r, (sc << 6) | (1 << 3) | 3, d & 0xFF], "[EBX+ECX*%d%+d]" % (1 << sc, d)


def gen_widemem(rng):
    """gen_wide's instructions with the r/m operand IN MEMORY, through 16-bit
    and (67) 32-bit addressing with and without a SIB byte.

    `wide` graded the register forms only, and a DOS/4GW title keeps its
    fixed-point state in memory: `imul dword [x]`, `add [ebp-8], eax`,
    `shrd [x], edx, 16`. A destination in memory is read back into EDI by a
    second instruction so the register comparison grades it."""
    regs = {i: rnd32(rng) for i in range(8)}
    regs[4] = 0x8000
    regs[3] = regs[1] = 0
    val = rnd32(rng)
    full = CF | PF | ZF | SF | OF
    cin = rng.randrange(2) * CF
    ops = [0, 2, 5, 6]                                     # operand regs: not the address regs, not EDI/ESP
    d = rng.choice(ops)
    readback = [0x66, 0x8B, 0x3E, MEM_AT & 0xFF, MEM_AT >> 8]   # MOV EDI,[MEM_AT]

    def C(name, opc, reg_field, tail, mask, fl=cin, rb=True, pre=(0x66,)):
        px, mrm, txt = _mem_operand(rng, regs, reg_field)
        code = list(pre) + px + list(opc) + mrm + list(tail)
        c = Case("%s %s" % (name, txt), bytes(code + (readback if rb else [])),
                 regs, fl, mask, mem={MEM_AT: val.to_bytes(4, "little")},
                 count=2 if rb else 1)
        c.wide = True
        return c

    k = rng.randrange(12)
    if k == 0:                                             # Grp2 on memory
        op = rng.randrange(8)
        names = ["ROL", "ROR", "RCL", "RCR", "SHL", "SHR", "SAL", "SAR"]
        form = rng.choice(("1", "imm"))
        count = 1 if form == "1" else rng.randrange(0, 40)
        eff = count & 31
        mask = (CF | PF | ZF | SF | (OF if eff == 1 else 0)) if op >= 4 else (CF | (OF if eff == 1 else 0))
        if eff == 0:
            mask = 0
        return C("%s m,%d" % (names[op], count), [0xD1] if form == "1" else [0xC1], op,
                 [] if form == "1" else [count], mask)
    if k == 1:                                             # Grp3 on memory
        op = rng.choice((3, 4, 5, 6, 7, 2))
        names = ["TEST", "TEST", "NOT", "NEG", "MUL", "IMUL", "DIV", "IDIV"]
        if op in (6, 7):
            if val == 0:
                val = 1
            r = rng.random()
            if r < 0.5:
                regs[2] = 0xFFFFFFFF if regs[0] & 0x80000000 else 0
            elif r < 0.9:
                v = rng.randrange(-(1 << 30), 1 << 30)
                q = (v << 16) & 0xFFFFFFFFFFFFFFFF
                regs[0], regs[2] = q & 0xFFFFFFFF, q >> 32
        mask = {2: 0, 3: full, 4: CF | OF, 5: CF | OF, 6: 0, 7: 0}[op]
        return C(names[op] + " m", [0xF7], op, [], mask)
    if k == 2:                                             # ALU m,r and r,m
        op = rng.randrange(8)
        names = ["ADD", "OR", "ADC", "SBB", "AND", "SUB", "XOR", "CMP"]
        if rng.random() < 0.5:
            return C("%s m,%s" % (names[op], REG32[d]), [(op << 3) | 1], d, [], full | AF)
        return C("%s %s,m" % (names[op], REG32[d]), [(op << 3) | 3], d, [], full | AF, rb=False)
    if k == 3:                                             # SHLD/SHRD m,r,imm
        n = rng.randrange(0, 32)
        opc = rng.choice((0xA4, 0xAC))
        return C("%s m,%s,%d" % ("SHLD" if opc == 0xA4 else "SHRD", REG32[d], n),
                 [0x0F, opc], d, [n], (CF | PF | ZF | SF) if n else 0, 0)
    if k == 4:                                             # IMUL r,m
        return C("IMUL %s,m" % REG32[d], [0x0F, 0xAF], d, [], CF | OF, rb=False)
    if k == 5:                                             # IMUL r,m,imm
        if rng.random() < 0.5:
            i = rng.randrange(256)
            return C("IMUL %s,m,i8 %02x" % (REG32[d], i), [0x6B], d, [i], CF | OF, rb=False)
        i = rnd32(rng)
        return C("IMUL %s,m,i32 %08x" % (REG32[d], i), [0x69], d,
                 list(i.to_bytes(4, "little")), CF | OF, rb=False)
    if k == 6:                                             # MOVSX/MOVZX r,m
        opc = rng.choice((0xB6, 0xB7, 0xBE, 0xBF))
        return C("MOV%sX %s,m(%d)" % ("Z" if opc < 0xBE else "S", REG32[d], opc & 1),
                 [0x0F, opc], d, [], 0, rb=False)
    if k == 7:                                             # INC/DEC m
        op = rng.randrange(2)
        return C("%s m" % ("INC", "DEC")[op], [0xFF], op, [], PF | ZF | SF | OF | AF)
    if k == 8:                                             # ALU m,imm
        op = rng.randrange(8)
        names = ["ADD", "OR", "ADC", "SBB", "AND", "SUB", "XOR", "CMP"]
        if rng.random() < 0.5:
            i = rng.randrange(256)
            return C("%s m,i8 %02x" % (names[op], i), [0x83], op, [i], full | AF)
        i = rnd32(rng)
        return C("%s m,i32 %08x" % (names[op], i), [0x81], op,
                 list(i.to_bytes(4, "little")), full | AF)
    if k == 9:                                             # MOV both ways, MOV m,imm, XCHG
        w = rng.randrange(4)
        if w == 0:
            return C("MOV %s,m" % REG32[d], [0x8B], d, [], 0, rb=False)
        if w == 1:
            return C("MOV m,%s" % REG32[d], [0x89], d, [], 0)
        if w == 2:
            i = rnd32(rng)
            return C("MOV m,i32", [0xC7], 0, list(i.to_bytes(4, "little")), 0)
        return C("XCHG m,%s" % REG32[d], [0x87], d, [], 0)
    if k == 10:                                            # LEA: the address arithmetic itself
        return C("LEA %s,m" % REG32[d], [0x8D], d, [], 0, rb=False)
    op = rng.choice((0x85, 0x39, 0x3B))                    # TEST / CMP against memory
    return C("%s m,%s" % ({0x85: "TEST", 0x39: "CMP", 0x3B: "CMPr"}[op], REG32[d]), [op], d, [],
             (full | AF) if op != 0x85 else full, rb=False)


CC_NEEDS = [OF, OF, CF, CF, ZF, ZF, CF | ZF, CF | ZF, SF, SF, PF, PF,
            SF | OF, SF | OF, ZF | SF | OF, ZF | SF | OF]


def gen_flagcc(rng):
    """A CONDITION read straight after each kind of 32-bit instruction.

    The other groups grade EFLAGS as it is materialised at the HLT. A program
    never looks at it that way: it runs Jcc or SETcc on whatever the last
    instruction left, which here is a LAZY flag state with one specialised
    handler per short Jcc. `wide` only tried SETcc after CMP. This tries
    SETcc, Jcc short and Jcc near after ALU, INC/DEC, NEG, TEST, the shifts,
    IMUL and SHLD/SHRD -- only conditions whose flags that instruction
    defines (or preserves from the flags it was entered with)."""
    regs = {i: rnd32(rng) for i in range(8)}
    regs[4] = 0x8000
    d, s = rng.choice((0, 1, 2, 5, 6, 7)), rng.choice((0, 1, 2, 5, 6, 7))
    allf = CF | PF | ZF | SF | OF
    fin = 0
    for f in (CF, PF, ZF, SF, OF, AF):
        if rng.random() < 0.5:
            fin |= f
    k = rng.randrange(9)
    if k == 0:
        op = rng.randrange(8)
        nm = ["ADD", "OR", "ADC", "SBB", "AND", "SUB", "XOR", "CMP"][op]
        code, defined = [0x66, (op << 3) | 1, 0xC0 | (s << 3) | d], allf
        nm = "%s %s,%s" % (nm, REG32[d], REG32[s])
    elif k == 1:
        op = rng.randrange(8)
        nm = ["ADD", "OR", "ADC", "SBB", "AND", "SUB", "XOR", "CMP"][op]
        i = rng.randrange(256)
        code, defined = [0x66, 0x83, 0xC0 | (op << 3) | d, i], allf
        nm = "%s %s,i8 %02x" % (nm, REG32[d], i)
    elif k == 2:
        inc = rng.random() < 0.5
        code, defined = [0x66, (0x40 if inc else 0x48) | d], allf     # CF is preserved
        nm = "%s %s" % ("INC" if inc else "DEC", REG32[d])
    elif k == 3:
        code, defined = [0x66, 0xF7, 0xD8 | d], allf
        nm = "NEG %s" % REG32[d]
    elif k == 4:
        code, defined = [0x66, 0x85, 0xC0 | (s << 3) | d], allf
        nm = "TEST %s,%s" % (REG32[d], REG32[s])
    elif k == 5:                                           # SHL/SHR/SAR
        op = rng.choice((4, 5, 7))
        n = rng.choice((1, 1, rng.randrange(2, 32)))
        code = [0x66, 0xD1, 0xC0 | (op << 3) | d] if n == 1 else [0x66, 0xC1, 0xC0 | (op << 3) | d, n]
        defined = CF | PF | ZF | SF | (OF if n == 1 else 0)
        nm = "%s %s,%d" % ({4: "SHL", 5: "SHR", 7: "SAR"}[op], REG32[d], n)
    elif k == 6:                                           # ROL/ROR by 1: the rest is preserved
        op = rng.randrange(2)
        code, defined = [0x66, 0xD1, 0xC0 | (op << 3) | d], allf
        nm = "%s %s,1" % (("ROL", "ROR")[op], REG32[d])
    elif k == 7:
        code, defined = [0x66, 0x0F, 0xAF, 0xC0 | (d << 3) | s], CF | OF
        nm = "IMUL %s,%s" % (REG32[d], REG32[s])
    else:
        n = rng.randrange(1, 32)
        opc = rng.choice((0xA4, 0xAC))
        code, defined = [0x66, 0x0F, opc, 0xC0 | (s << 3) | d, n], CF | PF | ZF | SF
        nm = "%s %s,%s,%d" % ("SHLD" if opc == 0xA4 else "SHRD", REG32[d], REG32[s], n)
    ccs = [c for c in range(16) if not (CC_NEEDS[c] & ~defined)]
    cc = rng.choice(ccs)
    how = rng.randrange(3)
    regs[3] = 0x11223344
    if how == 0:                                           # SETcc BL
        tail, cnt, w = [0x0F, 0x90 | cc, 0xC3], 2, "SET"
    elif how == 1:                                         # Jcc short over MOV BL,AA
        tail, cnt, w = [0x70 | cc, 0x02, 0xB3, 0xAA], 0, "J"
    else:                                                  # Jcc near (16-bit rel) over MOV BL,AA
        tail, cnt, w = [0x0F, 0x80 | cc, 0x02, 0x00, 0xB3, 0xAA], 0, "JN"
    c = Case("%s; %s%x" % (nm, w, cc), bytes(code + tail), regs, fin, 0, count=cnt)
    c.wide = True
    return c


def gen_carrychain(rng):
    """CARRY handed from one 32-bit instruction to the next.

    ADC/SBB after ADD/SUB is every 64-bit sum and is everywhere. What a game's
    hand-written maths also does is rarer: `CMP a,b; RCL r,1`, `SHL a,1; RCL
    d,1`, `SHR a,1; RCL d,1` (Dark Forces' atan2) -- the carry of a LAZY flag
    state consumed by a rotate-through-carry or an ADC/SBB, after every kind
    of instruction that defines (or preserves) CF."""
    regs = {i: rnd32(rng) for i in range(8)}
    regs[4] = 0x8000
    d, s = rng.choice((0, 1, 2, 5, 6, 7)), rng.choice((0, 1, 2, 5, 6, 7))
    t, u = rng.choice((0, 1, 2, 3, 5, 6, 7)), rng.choice((0, 1, 2, 3, 5, 6, 7))
    fin = 0
    for f in (CF, PF, ZF, SF, OF, AF):
        if rng.random() < 0.5:
            fin |= f
    k = rng.randrange(8)
    if k == 0:
        op = rng.randrange(8)
        code = [0x66, (op << 3) | 1, 0xC0 | (s << 3) | d]
        nm = "%s %s,%s" % (["ADD", "OR", "ADC", "SBB", "AND", "SUB", "XOR", "CMP"][op], REG32[d], REG32[s])
    elif k == 1:
        op, i = rng.randrange(8), rng.randrange(256)
        code = [0x66, 0x83, 0xC0 | (op << 3) | d, i]
        nm = "%s %s,i8 %02x" % (["ADD", "OR", "ADC", "SBB", "AND", "SUB", "XOR", "CMP"][op], REG32[d], i)
    elif k == 2:
        inc = rng.random() < 0.5
        code = [0x66, (0x40 if inc else 0x48) | d]              # CF is preserved
        nm = "%s %s" % ("INC" if inc else "DEC", REG32[d])
    elif k == 3:
        code, nm = [0x66, 0xF7, 0xD8 | d], "NEG %s" % REG32[d]
    elif k == 4:
        code, nm = [0x66, 0x85, 0xC0 | (s << 3) | d], "TEST %s,%s" % (REG32[d], REG32[s])
    elif k == 5 or k == 6:                                  # SHL/SHR/SAR, mostly by 1
        op = rng.choice((4, 5, 7))
        n = rng.choice((1, 1, 1, rng.randrange(2, 32)))
        code = [0x66, 0xD1, 0xC0 | (op << 3) | d] if n == 1 else [0x66, 0xC1, 0xC0 | (op << 3) | d, n]
        nm = "%s %s,%d" % ({4: "SHL", 5: "SHR", 7: "SAR"}[op], REG32[d], n)
    else:
        n = rng.randrange(1, 32)
        opc = rng.choice((0xA4, 0xAC))
        code = [0x66, 0x0F, opc, 0xC0 | (s << 3) | d, n]
        nm = "%s %s,%s,%d" % ("SHLD" if opc == 0xA4 else "SHRD", REG32[d], REG32[s], n)
    j = rng.randrange(4)
    if j == 0:                                              # RCL/RCR r,1
        op = rng.choice((2, 3))
        tail, tn = [0x66, 0xD1, 0xC0 | (op << 3) | t], "%s %s,1" % (("RCL", "RCR")[op - 2], REG32[t])
    elif j == 1:                                            # RCL/RCR r,n
        op, n = rng.choice((2, 3)), rng.randrange(2, 32)
        tail, tn = [0x66, 0xC1, 0xC0 | (op << 3) | t, n], "%s %s,%d" % (("RCL", "RCR")[op - 2], REG32[t], n)
    elif j == 2:                                            # ADC/SBB r,r
        op = rng.choice((2, 3))
        tail, tn = [0x66, (op << 3) | 1, 0xC0 | (u << 3) | t], "%s %s,%s" % (("ADC", "SBB")[op - 2], REG32[t], REG32[u])
    else:                                                   # ADC/SBB r,imm8
        op, i = rng.choice((2, 3)), rng.randrange(256)
        tail, tn = [0x66, 0x83, 0xC0 | (op << 3) | t, i], "%s %s,i8 %02x" % (("ADC", "SBB")[op - 2], REG32[t], i)
    c = Case("%s; %s" % (nm, tn), bytes(code + tail), regs, fin, 0, count=2)
    c.wide = True
    return c


# ---------------------------------------------------------------------------
# x87 (D8-DF). What is graded here is the CONDITION CODE, because the defect
# this group was written for is a wrong BRANCH: `FNSTSW AX` moves C0/C2/C3 into
# AH and `SAHF` then makes them CF/PF/ZF. AX is a general register, so the
# harness's existing register comparison grades the whole status word for free.
#
# WHY THE OPERANDS ARE EXACT INTEGERS AND POWERS OF TWO. Unicorn is QEMU and
# QEMU's x87 is 80-BIT EXTENDED; ours is 64-bit double (the trade is argued at
# the top of x86_x87.c). For any value and any result exactly representable in
# a double the two widths agree bit for bit, so restricting the fuzz to exact
# operands makes this a real differential rather than a flaky one. A last-ULP
# disagreement is EXPECTED here, and grading it would only teach the suite to
# ignore failures.
# ---------------------------------------------------------------------------
X87_ARITH = ((0, "FADD"), (1, "FMUL"), (4, "FSUB"), (5, "FSUBR"))


def x87_exact(rng):
    """A value both a double and an 80-bit extended hold exactly."""
    r = rng.random()
    if r < 0.15:
        return 0.0
    if r < 0.30:
        return float(rng.choice((1, -1, 2, -2, 256, -256, 1 << 20, -(1 << 20))))
    if r < 0.45:
        return float(rng.randrange(-8, 9)) / 4.0            # exact quarters
    return float(rng.randrange(-(1 << 22), 1 << 22))


def gen_x87(rng):
    import struct
    a, b = x87_exact(rng), x87_exact(rng)
    if rng.random() < 0.25:
        b = a                                               # force the equal case
    if rng.random() < 0.25:
        # FPATAN, FSIN, FCOS: graded as |result - expected| < 1e-12, because
        # the oracle's 80-bit result and our double differ in the last bits.
        # Dark Forces takes every wall's ANGLE with FPATAN as a level loads.
        import math
        k = rng.randrange(3)
        code = bytes([0xDB, 0xE3, 0xDD, 0x06, 0x00, 0x04])            # fninit ; fld [0x400]
        if k == 0:
            y = rng.choice((0.0, 1.0, -1.0, rng.uniform(-300, 300), rng.uniform(-1, 1)))
            x = rng.choice((0.0, 1.0, -1.0, rng.uniform(-300, 300), rng.uniform(-1, 1)))
            a, b, exp = y, x, math.atan2(y, x)
            code += bytes([0xDD, 0x06, 0x08, 0x04, 0xD9, 0xF3])       # fld [0x408] ; fpatan
            name, n = "FPATAN %r %r" % (y, x), 8
        else:
            a = rng.choice((0.0, rng.uniform(-7, 7), rng.uniform(-1000, 1000), rng.uniform(-1e6, 1e6)))
            b, exp = 0.0, (math.sin(a) if k == 1 else math.cos(a))
            code += bytes([0xD9, 0xFE if k == 1 else 0xFF])           # fsin / fcos
            name, n = "%s %r" % ("FSIN" if k == 1 else "FCOS", a), 7
        mem = {0x400: struct.pack("<d", a), 0x408: struct.pack("<d", b),
               0x410: struct.pack("<d", exp), 0x418: struct.pack("<d", 1e-12)}
        code += bytes([0xDC, 0x26, 0x10, 0x04, 0xD9, 0xE1,            # fsub [0x410] ; fabs
                       0xDC, 0x1E, 0x18, 0x04, 0xDF, 0xE0])           # fcomp [0x418] ; fnstsw ax
        regs = {i: rnd16(rng) for i in range(8)}
        regs[0] = 0xFFFF
        return Case(name, code, regs, 0, 0, mem=mem, count=n)
    sq = rng.random() < 0.15
    if sq:
        # FSQRT of a perfect square, compared with the root or a neighbour of
        # it. Dark Forces takes every wall's length this way; as a no-op it
        # left the SQUARE in ST(0), and the player could not take one step.
        k = rng.randrange(0, 4096)
        a, b = float(k * k), float(k + rng.choice((-1, 0, 0, 1)))
    mem = {0x400: struct.pack("<d", a), 0x408: struct.pack("<d", b)}
    # fninit ; fld qword [0x400] ; ... ; fnstsw ax
    code = bytes([0xDB, 0xE3, 0xDD, 0x06, 0x00, 0x04])
    if sq:
        code += bytes([0xD9, 0xFA, 0xDC, 0x1E, 0x08, 0x04])   # fsqrt ; fcomp qword [0x408]
        name = "FLD/FSQRT/FCOMP m64 %r %r" % (a, b)
        n = 5
    elif rng.random() < 0.35:
        sub, nm = rng.choice(X87_ARITH)
        c = x87_exact(rng)
        mem[0x410] = struct.pack("<d", c)
        code += bytes([0xDC, 0x06 | (sub << 3), 0x08, 0x04])
        code += bytes([0xDC, 0x1E, 0x10, 0x04])             # fcomp qword [0x410]
        name = "FLD/%s/FCOMP m64 %r %r %r" % (nm, a, b, c)
        n = 5
    else:
        cmpsub, nm = rng.choice(((2, "FCOM"), (3, "FCOMP")))
        code += bytes([0xDC, 0x06 | (cmpsub << 3), 0x08, 0x04])
        name = "FLD/%s m64 %r %r" % (nm, a, b)
        n = 4
    code += bytes([0xDF, 0xE0])                             # fnstsw ax
    # AX starts non-zero so an implementation that leaves it alone -- exactly
    # what the old no-coprocessor stub did -- cannot pass by accident.
    regs = {i: rnd16(rng) for i in range(8)}
    regs[0] = 0xFFFF
    return Case(name, code, regs, 0, 0, mem=mem, count=n)


def gen_regform(rng):
    """EVERY register-form handler the other groups do not reach, both widths.

    Written for the day the register file moved to offset 0 of the CPU context
    (2026-12-05): a handler that special-cases a register OFFSET -- SHLD/SHRD
    used 0 for "the destination is memory" -- or indexes it with a literal is
    wrong for one register only, and nothing above touches XCHG, MOVZX, SETcc,
    BSWAP, XADD, CMPXCHG, LEA, the stack, IMUL's three-operand forms, ..."""
    wide = rng.random() < 0.6
    rnd = rnd32 if wide else rnd16
    regs = {i: rnd(rng) for i in range(8)}
    regs[4] = 0x8000                                       # a sane stack
    d, s = rng.randrange(8), rng.randrange(8)
    rr = 0xC0 | (d << 3) | s
    if not wide:                       # a 16-bit SHLD/SHRD by more than 16 is undefined
        regs[1] = (regs[1] & ~0x1F) | rng.randrange(16)
    fin = rng.randrange(1 << 12) & (CF | PF | AF | ZF | SF | OF) | 2   # bit 1 reads 1
    ALL = CF | PF | AF | ZF | SF | OF
    imm8 = rng.randrange(256)
    immv = list(rng.randrange(1 << (32 if wide else 16)).to_bytes(4 if wide else 2, "little"))
    cc = rng.randrange(16)
    T = [
        ("XCHG r,r",    [0x87, rr], ALL, 1),
        ("XCHG r8,r8",  [0x86, rr], ALL, 1),
        ("XCHG AX,r",   [0x90 + (s or 1)], ALL, 1),
        ("MOV r,r 89",  [0x89, rr], ALL, 1),
        ("MOV r,r 8B",  [0x8B, rr], ALL, 1),
        ("MOV r8,r8 88", [0x88, rr], ALL, 1),
        ("MOV r8,r8 8A", [0x8A, rr], ALL, 1),
        ("MOV r8,i8",   [0xB0 + d, imm8], ALL, 1),
        ("MOV r,iv",    [0xB8 + d] + immv, ALL, 1),
        ("MOV r,iv C7", [0xC7, 0xC0 | s] + immv, ALL, 1),
        ("MOV r8,i8 C6", [0xC6, 0xC0 | s, imm8], ALL, 1),
        ("MOVZX r,r8",  [0x0F, 0xB6, rr], ALL, 1),
        ("MOVZX r,r16", [0x0F, 0xB7, rr], ALL, 1),
        ("MOVSX r,r8",  [0x0F, 0xBE, rr], ALL, 1),
        ("MOVSX r,r16", [0x0F, 0xBF, rr], ALL, 1),
        ("SET%X r8" % cc, [0x0F, 0x90 + cc, 0xC0 | s], ALL, 1),
        ("XADD r,r",    [0x0F, 0xC1, rr], ALL, 1),
        ("XADD r8,r8",  [0x0F, 0xC0, rr], ALL, 1),
        ("CMPXCHG r,r", [0x0F, 0xB1, rr], ALL, 1),
        ("CMPXCHG r8",  [0x0F, 0xB0, rr], ALL, 1),
        ("BT r,r",      [0x0F, 0xA3, rr], CF, 1),
        ("BTS r,r",     [0x0F, 0xAB, rr], CF, 1),
        ("BTR r,r",     [0x0F, 0xB3, rr], CF, 1),
        ("BTC r,r",     [0x0F, 0xBB, rr], CF, 1),
        ("BTx r,i8",    [0x0F, 0xBA, 0xC0 | (rng.randrange(4, 8) << 3) | s, imm8], CF, 1),
        ("IMUL r,r",    [0x0F, 0xAF, rr], CF | OF, 1),
        ("IMUL r,r,i8", [0x6B, rr, imm8], CF | OF, 1),
        ("IMUL r,r,iv", [0x69, rr] + immv, CF | OF, 1),
        ("INC r",       [0x40 + s], ALL, 1),
        ("DEC r",       [0x48 + s], ALL, 1),
        ("INC r FF",    [0xFF, 0xC0 | s], ALL, 1),
        ("DEC r FF",    [0xFF, 0xC8 | s], ALL, 1),
        ("INC r8",      [0xFE, 0xC0 | s], ALL, 1),
        ("DEC r8",      [0xFE, 0xC8 | s], ALL, 1),
        ("TEST r,r",    [0x85, rr], ALL & ~AF, 1),
        ("TEST r8,r8",  [0x84, rr], ALL & ~AF, 1),
        ("TEST r,iv",   [0xF7, 0xC0 | s] + immv, ALL & ~AF, 1),
        ("TEST AX,iv",  [0xA9] + immv, ALL & ~AF, 1),
        ("NOT r",       [0xF7, 0xD0 | s], ALL, 1),
        ("NEG r",       [0xF7, 0xD8 | s], ALL, 1),
        ("NOT r8",      [0xF6, 0xD0 | s], ALL, 1),
        ("NEG r8",      [0xF6, 0xD8 | s], ALL, 1),
        ("CBW/CWDE",    [0x98], ALL, 1),
        ("CWD/CDQ",     [0x99], ALL, 1),
        ("LAHF",        [0x9F], ALL, 1),
        ("SAHF",        [0x9E], ALL, 1),
        ("ALU r,iv 81", [0x81, 0xC0 | (rng.randrange(8) << 3) | s] + immv, ALL & ~AF, 1),
        ("ALU r,i8 83", [0x83, 0xC0 | (rng.randrange(8) << 3) | s, imm8], ALL & ~AF, 1),
        ("ALU r8,i8 80", [0x80, 0xC0 | (rng.randrange(8) << 3) | s, imm8], ALL & ~AF, 1),
        ("ALU AX,iv",   [0x05 | (rng.randrange(8) << 3)] + immv, ALL & ~AF, 1),
        ("ALU AL,i8",   [0x04 | (rng.randrange(8) << 3), imm8], ALL & ~AF, 1),
        ("SHLD r,r,i8", [0x0F, 0xA4, rr, imm8 & (31 if wide else 15)], 0, 1),
        ("SHRD r,r,i8", [0x0F, 0xAC, rr, imm8 & (31 if wide else 15)], 0, 1),
        ("SHLD r,r,CL", [0x0F, 0xA5, rr], 0, 1),
        ("SHRD r,r,CL", [0x0F, 0xAD, rr], 0, 1),
    ]
    if wide:
        T += [("BSWAP r", [0x0F, 0xC8 + s], ALL, 1),
              ("BSF r,r", [0x0F, 0xBC, rr], ZF, 1),
              ("BSR r,r", [0x0F, 0xBD, rr], ZF, 1)]
    # LEA: an address computation only, so every 16-bit ModRM form and (with
    # 67) every 32-bit one with a SIB is graded without touching memory.
    mod = rng.randrange(3)
    rm = rng.randrange(8)
    disp16 = list(rng.randrange(1 << 16).to_bytes(2, "little"))
    disp32 = list(rng.randrange(1 << 32).to_bytes(4, "little"))
    m16 = [(mod << 6) | (d << 3) | rm] + ([] if mod == 0 and rm != 6 else
                                         disp16 if (mod == 2 or (mod == 0 and rm == 6))
                                         else [imm8])
    T.append(("LEA r,m16", [0x8D] + m16, ALL, 1))
    if rm == 4:
        sib = rng.randrange(256)
        tail = disp32 if (mod == 2 or (mod == 0 and (sib & 7) == 5)) else \
               ([imm8] if mod == 1 else [])
        m32 = [(mod << 6) | (d << 3) | 4, sib] + tail
    else:
        tail = disp32 if (mod == 2 or (mod == 0 and rm == 5)) else \
               ([imm8] if mod == 1 else [])
        m32 = [(mod << 6) | (d << 3) | rm] + tail
    T.append(("LEA r,m32", [0x67, 0x8D] + m32, ALL, 1))
    # The stack: a PUSH and the POP that reads it back, into another register.
    if s != 4 and d != 4:
        T.append(("PUSH r; POP r", [0x50 + s, 0x58 + d], ALL, 2))
        T.append(("PUSH r FF; POP r 8F", [0xFF, 0xF0 | s, 0x8F, 0xC0 | d], ALL, 2))
        T.append(("PUSH iv; POP r", [0x68] + immv + [0x58 + d], ALL, 2))
        T.append(("PUSHA; POPA", [0x60, 0x61], ALL, 2))
        T.append(("PUSHF; POP r", [0x9C, 0x58 + d], 0, 2))
    name, code, mask, count = rng.choice(T)
    pre = [0x66] if wide else []
    if wide and code[0] == 0x67:
        pre, code = [0x67, 0x66], code[1:]
    c = Case(name.replace(" ", "_", 1) + (" /32" if wide else " /16"), bytes(pre + code), regs, fin, mask,
             count=count)
    c.wide = wide
    return c


GROUPS = {"grp2": gen_grp2, "grp3": gen_grp3, "alu": gen_alu, "misc": gen_misc,
          "bits": gen_bits, "x87": gen_x87, "wide": gen_wide,
          "widemem": gen_widemem, "flagcc": gen_flagcc, "carrychain": gen_carrychain,
          "regform": gen_regform}


def unicorn_run(case):
    """The oracle. Returns (regs16, eflags) or None if the case faulted."""
    from unicorn import Uc, UC_ARCH_X86, UC_MODE_16, UcError
    from unicorn.x86_const import (
        UC_X86_REG_EAX, UC_X86_REG_ECX, UC_X86_REG_EDX, UC_X86_REG_EBX,
        UC_X86_REG_ESP, UC_X86_REG_EBP, UC_X86_REG_ESI, UC_X86_REG_EDI,
        UC_X86_REG_EFLAGS, UC_X86_REG_CS, UC_X86_REG_DS, UC_X86_REG_ES,
        UC_X86_REG_SS, UC_X86_REG_IP)
    ids = [UC_X86_REG_EAX, UC_X86_REG_ECX, UC_X86_REG_EDX, UC_X86_REG_EBX,
           UC_X86_REG_ESP, UC_X86_REG_EBP, UC_X86_REG_ESI, UC_X86_REG_EDI]
    m = 0xFFFFFFFF if case.wide else 0xFFFF
    code = case.code
    # F6/F7 /1 is the undocumented alias of TEST (/0) on every x86 since the
    # 8086, and gen_grp3 emits it half the time -- but Unicorn rejects it as
    # an invalid opcode, so those cases came back None, were skipped as
    # "faulted" and never graded: 77 of the 185 ungraded cases at seed 1.
    # The oracle runs the /0 form; our core still executes the /1 bytes.
    if len(code) >= 2 and code[0] in (0xF6, 0xF7) and (code[1] & 0x38) == 0x08:
        code = bytes([code[0], code[1] & ~0x38]) + code[2:]
    uc = Uc(UC_ARCH_X86, UC_MODE_16)
    uc.mem_map(0, 0x10000)
    uc.mem_write(0, code)
    for r in (UC_X86_REG_CS, UC_X86_REG_DS, UC_X86_REG_ES, UC_X86_REG_SS):
        uc.reg_write(r, 0)
    for i, rid in enumerate(ids):
        uc.reg_write(rid, case.regs.get(i, 0) & m)
    uc.reg_write(UC_X86_REG_EFLAGS, 0x2 | case.flags_in)
    uc.reg_write(UC_X86_REG_IP, 0)
    for addr, data in case.mem.items():
        uc.mem_write(addr, data)
    try:
        uc.emu_start(0, len(code), count=case.count)
    except UcError:
        return None
    return ([uc.reg_read(r) & m for r in ids],
            uc.reg_read(UC_X86_REG_EFLAGS))


def main():
    p = argparse.ArgumentParser(description=__doc__.split("\n")[1])
    add_runner_args(p)
    p.add_argument("--cases", type=int, default=4000)
    p.add_argument("--seed", type=int, default=1)
    p.add_argument("--group", choices=sorted(GROUPS), action="append")
    p.add_argument("--stop-after", type=int, default=12,
                   help="give up after this many distinct failures")
    args = p.parse_args()

    try:
        import unicorn                                     # noqa: F401
    except ImportError:
        print("unicorn is not installed (pip install unicorn) -- SKIP")
        return 0

    groups = args.group or sorted(GROUPS)
    rng = random.Random(args.seed)
    print(f"seed={args.seed} cases={args.cases} groups={','.join(groups)}")

    runner = build_and_create_runner(args)
    runner.start()
    b = runner.backend
    fails, checked, unimpl = [], 0, set()
    try:
        syms = get_symbols("test_core.elf")
        dtcm, ram = syms["cpu_state_dtcm"], syms["test_ram"]
        run_flag, page_table = syms["run_flag"], syms["guest_page_table"]

        deadline = 50
        while deadline > 0 and b.read_uint32(page_table) != ram:
            time.sleep(0.1)
            deadline -= 1

        for n in range(args.cases):
            case = GROUPS[rng.choice(groups)](rng)
            want = unicorn_run(case)
            if want is None:
                continue                                   # faulted: not ours to grade
            checked += 1

            b.write_memory(ram, case.code + bytes([0xF4]))
            for addr, data in case.mem.items():
                b.write_memory(ram + addr, data)
            b.write_uint32(dtcm + OFF["CPU_EIP"], 0)
            b.write_uint32(dtcm + OFF["CPU_EFLAGS"], case.flags_in)
            m = 0xFFFFFFFF if case.wide else 0xFFFF
            for i in range(8):
                b.write_uint32(dtcm + OFF["CPU_REGS"] + i * 4, case.regs.get(i, 0) & m)
            for seg in SEG_ORDER:
                off = SEG_BASE_OFFSETS[seg] - 4
                b.write_uint32(dtcm + off, 0)              # sel 0, flags 0 -> 16-bit
                b.write_uint32(dtcm + off + 4, 0)
            b.write_uint32(dtcm + CR0_OFFSET, 0)
            b.write_uint32(dtcm + HLE_ENABLED_OFFSET, 0)
            b.write_uint32(dtcm + 40, 0)
            b.write_uint32(dtcm + HARD_INT_OFFSET, 0)
            b.write_uint32(dtcm + PIT_COUNTER_OFFSET, 0xFFFFFFFF)
            b.write_uint32(dtcm + EXIT_REASON_OFFSET, 0)
            b.write_uint32(run_flag, 1)

            t = 200
            while t > 0 and b.read_uint32(run_flag) != 0:
                time.sleep(0.005)
                t -= 1
            if t == 0:
                fails.append((case, "TIMEOUT", None, None))
                break

            # An opcode with no handler exits with X86_EXIT_UNIMPLEMENTED and
            # leaves the registers alone. That is a LOUD, known gap, not a
            # wrong answer, so it is reported as a gap rather than graded --
            # otherwise the one real arithmetic bug drowns in 40 of these.
            if b.read_uint32(dtcm + EXIT_REASON_OFFSET) == 4:
                unimpl.add(case.name.split()[0])
                checked -= 1
                continue

            got = [b.read_uint32(dtcm + OFF["CPU_REGS"] + i * 4) & m for i in range(8)]
            gfl = b.read_uint32(dtcm + OFF["CPU_EFLAGS"])
            bad = []
            for i in range(8):
                if got[i] != want[0][i]:
                    bad.append("%s ours=%x ref=%x" % (REG16[i], got[i], want[0][i]))
            if (gfl ^ want[1]) & case.flag_mask:
                for nm, bit in (("CF", CF), ("PF", PF), ("AF", AF),
                                ("ZF", ZF), ("SF", SF), ("OF", OF)):
                    if case.flag_mask & bit and (gfl ^ want[1]) & bit:
                        bad.append("%s ours=%d ref=%d" %
                                   (nm, bool(gfl & bit), bool(want[1] & bit)))
            if bad:
                fails.append((case, "; ".join(bad), got, want))
                print("FAIL #%d %-24s code=%s in=%s" %
                      (n, case.name, case.code.hex(),
                       {REG16[i]: "%x" % (case.regs.get(i, 0) & m)
                        for i in range(8)}))
                print("      " + "; ".join(bad))
                if len(fails) >= args.stop_after:
                    break
    finally:
        try:
            b.halt()
        except Exception:                                   # noqa: BLE001
            pass
        runner.stop()

    if unimpl:
        print("not implemented by this core (exit_reason=UNIMPLEMENTED): "
              + ", ".join(sorted(unimpl)))
    print(f"\n{checked - len(fails)}/{checked} graded cases agree with Unicorn")
    if fails:
        print(f"{len(fails)} DISAGREEMENTS -- the first is the one to fix")
        return 1
    print("all agree")
    return 0


if __name__ == "__main__":
    sys.exit(main())
