#!/usr/bin/env python3
"""Reads a recording of record.py (PREFIX.bbs + PREFIX.trz) and answers: how much
of the run is covered by how little guest code, which instruction forms it
needs, how often flags are really used, and what the memory traffic is.

  anal.py PREFIX [--top 40] [--forms 80] [--dump VA]"""
import argparse, struct, sys
from collections import Counter, defaultdict
import numpy as np
import capstone as cs
from capstone import x86 as X

def load(prefix):
    d = open(prefix + ".bbs", "rb").read(); n, = struct.unpack_from("<I", d, 0); o = 4; bbs = []
    for i in range(n):
        va, nn, ntr, _ = struct.unpack_from("<4I", d, o); ne, nw = struct.unpack_from("<2Q", d, o + 16); o += 32
        ni, nb = nn & 0xFFFF, nn >> 16
        lens = d[o:o + ni]; o += ni; code = d[o:o + nb]; o += nb
        bbs.append((va, ni, nb, ntr, ne, nw, lens, code))
    return bbs

MD = {b: cs.Cs(cs.CS_ARCH_X86, m) for b, m in ((16, cs.CS_MODE_16), (32, cs.CS_MODE_32))}
for m in MD.values(): m.detail = True

def decode(bb):
    """(bits, [insn...]) -- the operand size that reproduces QEMU's lengths."""
    va, ni, nb, _, _, _, lens, code = bb
    best = None
    for bits in (32, 16) if va >= 0x100000 else (16, 32):
        r = []; o = 0; ok = 0
        for l in lens:
            i = next(MD[bits].disasm(code[o:o + l], va + o, 1), None)
            if i is not None and i.size == l: ok += 1
            r.append(i); o += l
        if best is None or ok > best[0]: best = (ok, bits, r)
        if ok == ni: break
    return best[1], best[2]

def form(i):
    if i is None: return "??"
    ops = []
    for o in i.operands:
        if o.type == X.X86_OP_REG:
            n = i.reg_name(o.reg)
            ops.append("seg" if n in ("ds", "es", "fs", "gs", "ss", "cs") else "r%d" % (o.size * 8))
        elif o.type == X.X86_OP_IMM: ops.append("i")
        else: ops.append("m%d" % (o.size * 8))
    return i.mnemonic + " " + ",".join(ops)

if __name__ == "__main__":
    ap = argparse.ArgumentParser(); ap.add_argument("prefix"); ap.add_argument("--top", type=int, default=30)
    ap.add_argument("--forms", type=int, default=70); ap.add_argument("--dump"); a = ap.parse_args()
    bbs = load(a.prefix)
    tot = sum(b[1] * b[5] for b in bbs); nex = sum(b[5] for b in bbs)
    act = [b for b in bbs if b[5]]
    print(f"{len(bbs)} blocks seen, {len(act)} run in the window; {tot/1e6:.1f} M insns, {nex/1e6:.2f} M block runs, {tot/nex:.1f} insns/block")
    print(f"guest code run in the window: {sum(b[2] for b in act)/1024:.1f} KB in {len({b[0]>>12 for b in act})} pages")
    act.sort(key=lambda b: -b[1] * b[5]); c = 0; cb = 0; k = 0; marks = [.5, .6, .7, .8, .85, .9, .95, .98, .99, .999]
    for b in act:
        c += b[1] * b[5]; cb += b[2]; k += 1
        while marks and c >= marks[0] * tot:
            print(f"  {marks[0]*100:5.1f} % of the instructions: {k:5d} blocks, {cb/1024:6.1f} KB of guest code"); marks.pop(0)
    print("\ntop blocks (va, insns, % of insns, runs in the window, versions)")
    vers = Counter(b[0] for b in bbs if b[5])
    for b in act[:a.top]:
        bits, ins = decode(b)
        print(f"  {b[0]:08x} {bits} {b[1]:3d} ins {100*b[1]*b[5]/tot:5.2f} %  runs {b[5]:8d}  versions {vers[b[0]]:4d}  {ins[0].mnemonic if ins[0] else '?'} ... {(ins[-1].mnemonic+' '+ins[-1].op_str) if ins[-1] else '?'}")
    F = Counter(); mode = Counter(); last = Counter()
    for b in act:
        bits, ins = decode(b); mode[bits] += b[1] * b[5]
        for i in ins: F[form(i)] += b[5]
        last[form(ins[-1])] += b[5]
    print("\nmode:", {k: f"{100*v/tot:.1f} %" for k, v in mode.items()})
    print("\ninstruction forms"); c = 0
    for n, (f, v) in enumerate(F.most_common(a.forms)):
        c += v; print(f"  {n+1:3d} {f:28s} {100*v/tot:6.2f} %  cum {100*c/tot:6.2f} %")
    print("\nblock ends"); c = 0
    for f, v in last.most_common(20): c += v; print(f"  {f:28s} {100*v/nex:6.2f} %  cum {100*c/nex:6.2f} %")
