#!/usr/bin/env python3
"""PC bench for the x86 -> Thumb-2 translator (x86_jit.c, x86_jit_glue.S).

The real translator is compiled for ARM, linked with a mock of the core
(bench_main.c, bench_glue.S, bench.ld) and run under Unicorn (Cortex-M7); the
same guest code runs under Unicorn x86-32 from the same state, and the two are
compared. Needs ~/.venvs/dosat (unicorn, capstone, numpy), the host's cc and
arm-none-eabi-gcc 15.2. Scratch: build/run/jit/bench (JIT_BENCH_DIR).

  bench.py self                      the bench tests itself with a toy translator
  bench.py blocks PREFIX... [-n 1500] [-k 8]
                                     every basic block a real program ran (a
                                     recording of build/run/jit/qemu, PREFIX.bbs),
                                     from K random states each
  bench.py forms [-n 6000] [--parts abcv] [--match "shl r32"]
                                     random code: a = every instruction form by
                                     itself, b = every condition after every flag
                                     producer, c = N random sequences, v = pixel
                                     stores into the flat Mode Y card (vga_fast)
  bench.py frame SNAP... [-n 3] [--warm 1] [--cache 48]
                                     a real game in play (a snapshot of snap.py in
                                     the scratch folder, by name): the translator as
                                     the console runs it, checked at every exit, and
                                     what it costs in counts (frame.py)
  bench.py sweep SNAP... [--kb 48 64] [--hot 32,32,400000 ...]
                                     `frame` in one line for each cache size and
                                     X86_JIT_HOT_WRAP,HOT_LINK,FORGET
  bench.py one --at VA --code HEX --regs "8 hex words" --fl HEX
                                     one case again (every report prints its line)

Options, after the test's name: --seed N, --max-bad N (stop after N mismatches),
--strict (also check that multiple/dual loads are aligned and that every line of
the code cache was cleaned and invalidated before it ran), --stride 4104 (the
console's frame stride and `frame`'s; 8192 in the rest), --cache KB (48 in `frame`,
128 in the rest), --toy / --toy-bug (the toy
translator instead of the real one), --cflags "...", -v.

What a report shows: the guest code, the state it started from, what the
reference got, what the translation got (differences marked *), the first
memory byte that differs, and the ARM code of the block.
"""
import argparse, random, sys, time
from collections import Counter, defaultdict
from pathlib import Path
import numpy as np
from benchlib import *
import benchlib as bl
import x86gen as gen

DATA, DATA_N = 0x200000, 0x40000            # where random pointers point; low, so that the sum of two is still memory (7 MB)
STACK, STACK_N = 0x3E0000, 0x10000
EDGE = (0, 1, 0x7FFFFFFF, 0x80000000, 0xFFFFFFFF, 0x7F, 0x80, 0xFF, 0x7FFF, 0x8000, 0xFFFF, 0x10000)


# ---------------------------------------------------------------- states
def fill(b, seed=1):
    """The pristine memory: a function of the address and nothing else. Half the
    dwords are pointers into the data area, so that code that chases them lives."""
    g = np.random.default_rng(seed); n = 1 << 22
    kind = g.integers(0, 100, n, dtype=np.uint8)
    v = g.integers(0, 1 << 32, n, dtype=np.uint32)
    ptr = DATA + (v % DATA_N); w = np.where(kind < 40, ptr & ~np.uint32(3), v)
    w = np.where((kind >= 40) & (kind < 45), ptr, w)
    w = np.where((kind >= 45) & (kind < 75), v & 0xFF, w)
    w = np.where((kind >= 75) & (kind < 85), v & 0xFFFF, w)
    w = np.where((kind >= 85) & (kind < 92), np.array(EDGE, np.uint32)[v % len(EDGE)], w)
    b.prist[:] = w.astype(np.uint32).view(np.uint8)
    b.lib.bh_load(0, b.npages)


def rnd_ptr(r):
    a = DATA + 0x100 + r.randrange(DATA_N - 0x200)
    k = r.random()
    if k < 0.55: a &= ~3
    elif k < 0.70: a = (a & ~0xFFF) + 0xFF8 + r.randrange(12)     # around a page edge
    return a


def rnd_val(r, tame=0):
    k = r.random()
    if k < 0.45 + tame * 0.3: return rnd_ptr(r)
    if k < 0.75 + tame * 0.2: return r.randrange(256) if r.random() < 0.7 else r.randrange(16)
    if k < 0.83: return r.randrange(65536)
    if k < 0.90: return r.getrandbits(32)
    return r.choice(EDGE)


def rnd_state(r, eip, tame=0):
    regs = [rnd_val(r, tame) for _ in range(8)]
    regs[4] = STACK + 0x4000 + (r.randrange(0x8000) & ~3)
    if r.random() < 0.08: regs[4] = (regs[4] & ~0xFFF) + 0xFE0 + 4 * r.randrange(17)     # always a multiple of 4: x86_jit_wrap
    if r.random() < 0.6: regs[5] = regs[4] + r.randrange(0x40) * 4
    f = 0x202
    for b in (CF, PF, AF, ZF, SF, OF):
        if r.random() < 0.5: f |= b
    return St(regs, eip, f)


def cold(b):
    """The data and the stack are not in memory: their first access goes through the pager."""
    b.evict(STACK >> 12, STACK + STACK_N >> 12); b.evict(DATA >> 12, DATA + DATA_N >> 12)


REGI = {n: i for i, n in enumerate(RN)}


def repair(b, r, st, bad_addr, bad_eip):
    """st with a register changed so that the access that missed lands in the
    data area -- true for a register the code only adds to before using it."""
    i = b.insn(bad_eip)
    if i is None: return False
    want = rnd_ptr(r); delta = (want - bad_addr) & 0xFFFFFFFF
    names = []
    for o in i.ops:
        if o.type == X.X86_OP_MEM:
            for q in (o.mem.base, o.mem.index):
                n = i.i.reg_name(q) if q else None
                if n in REGI and n != "esp": names.append((n, o.mem.scale if q == o.mem.index and q != o.mem.base else 1))
    if not names: names = [("esi", 1), ("edi", 1)] if i.mn.split()[-1][:4] in ("movs", "stos", "lods", "scas", "cmps") else []
    if not names: return False
    n, sc = r.choice(names)
    if sc == 1: st.r[REGI[n]] = (st.r[REGI[n]] + delta) & 0xFFFFFFFF
    else: st.r[REGI[n]] = r.randrange(64)
    return True


# ---------------------------------------------------------------- comparing
class Judge:
    """Compares the two sides after a run and explains the difference."""

    def __init__(self, b, a):
        self.b, self.max, self.bad, self.masked, self.tainted = b, a.max_bad, 0, 0, 0
        self.verbose = a.v; self.kinds = Counter()

    def check(self, st0, exp, got, n, entry, nbytes, what, flags=ARITH, code_end=None):
        """True if they agree (up to what x86 leaves undefined)."""
        b = self.b; diffs = []
        mask = (KEPT & ~ARITH) | flags
        if exp.eip != got.eip: diffs.append("eip")
        diffs += [n_ for n_, x, y in zip(RN, exp.r, got.r) if x != y]
        fd = (exp.fl ^ got.fl) & mask
        lin = b.L_diff() & 0xFFFFFFFF
        if lin != 0xFFFFFFFF: diffs.append(f"memory at {lin:08x}")
        if b.bh.slack_addr: diffs.append(f"store past the end of a frame, host {b.bh.slack_addr:08x} (ARM block {b.bh.slack_pc:08x} <{b.where(b.bh.slack_pc)}>)")
        if not b.ports_equal(): diffs.append("ports")
        if b.bh.strict_n:
            k = {1: "ran a line of the cache that was not cleaned", 2: "ran a line of the cache that was not invalidated",
                 3: "unaligned LDM/STM/LDRD/STRD, base"}[b.bh.strict_kind]
            diffs.append(f"strict: {k} {b.bh.strict_addr:08x} at pc {b.bh.strict_pc:08x} <{b.where(b.bh.strict_pc)}>"); b.bh.strict_n = 0
        cd = b.card_diff()
        if cd: diffs.append(cd)
        if not diffs and not fd: return True
        if fd and self.divide_error(exp): fd = 0
        mem = None
        if lin != 0xFFFFFFFF:
            mem = (lin, b.prist[lin:lin + 8].tobytes().hex(), b.gmem[lin:lin + 8].tobytes().hex(), b.arm_bytes(lin, 8).hex())
        ports = [] if b.ports_equal() else [(b.xports[i].tolist() if i < b.bh.port_n[0] else None, b.aports[i].tolist() if i < b.ctl.port_n else None)
                                            for i in range(min(6, max(b.bh.port_n[0], b.ctl.port_n)))]
        path = b.path(st0, n)
        und, tainted = b.undefined(path)
        if tainted: self.tainted += 1; return True
        fd &= ~(und | b.dead(exp.eip, exp.r))
        if not diffs and not fd: self.masked += 1; return True
        if fd: diffs.append("flags " + flags_str(fd))
        self.report(st0, exp, got, n, entry, nbytes, what, diffs, fd, mem, path, ports, und)
        return False

    def divide_error(self, s):
        """A DECISION: translated code that stops AT a DIV which cannot be done (#DE) has only kept the
        flags that something could still read; nothing reads them there."""
        i = self.b.insn(s.eip)
        return bool(i and i.mn in ("div", "idiv") and self.b.x86(s, 1)[1] == ERR)

    def report(self, st0, exp, got, n, entry, nbytes, what, diffs, fd, mem, path, ports=(), und=0):
        b = self.b; self.bad += 1
        last = path[-1][1].mn.split()[-1] if path and path[-1][1] else "?"
        self.kinds[", ".join(d.split(" at ")[0].split(",")[0] for d in diffs) + f" [{'/'.join(dict.fromkeys(p[1].mn for p in path if p[1]))}]"] += 1
        if self.bad > self.max: return
        print(f"\n===== MISMATCH {self.bad}: {what}: {', '.join(diffs)}  ({n} guest instructions run)")
        a0 = st0.eip; straight = [p for p in path]
        print("guest code run:")
        seen = 0
        for e, i, regs in straight:
            sz = i.size if i else 1; seen += 1
            if seen > 48: print("   ..."); break
            print(f"    {e:08x}  {b.prist[e:e + sz].tobytes().hex():20s} {i.text if i else '??'}")
        print(f"    then {exp.eip:08x}  {(b.insn(exp.eip) or type('q', (), {'text': '??'})).text}")
        row = lambda t, s, o=None: print(f"  {t}: " + " ".join(f"{q}={v:08x}{'*' if o and v != w else ' '}" for q, v, w in zip(RN, s.r, (o or s).r)) +
                                         f" eip={s.eip:08x}{'*' if o and s.eip != o.eip else ' '} fl={s.fl:04x} [{flags_str(s.fl)}]")
        row("in  ", st0); row("want", exp); row("got ", got, exp)
        if fd: print(f"  flags wrong: {flags_str(fd)}" + (f"   (undefined here, not compared: {flags_str(und)})" if und else ""))
        if mem: print(f"  memory {mem[0]:08x}: before {mem[1]}  want {mem[2]}  got {mem[3]}")
        for x, y in ports: print(f"  port (dir, port, size, value): want {x} got {y}")
        lo = min(p[0] for p in path); hi = max(p[0] + (p[1].size if p[1] else 1) for p in path)
        if hi - lo < 400:
            end = max(hi, exp.eip + 15) if lo <= exp.eip < hi + 16 else hi
            print(f"  again: bench.py one --at {st0.eip:x} --code {b.prist[st0.eip:end].tobytes().hex()} --regs \"{' '.join(f'{v:x}' for v in st0.r)}\" --fl {st0.fl:x} --seed {b.ctl.in_seed}{vga_opt(b)}")
        if entry: print(f"  ARM code (entry {entry:08x}, {nbytes} bytes):\n" + b.dis_arm(entry, min(nbytes, 1400)))
        sys.stdout.flush()

    def fault(self, st0, e, what, entry=0, nbytes=0):
        b = self.b; self.bad += 1; self.kinds["ARM fault"] += 1
        if self.bad > self.max: return
        print(f"\n===== FAULT {self.bad}: {what}: {e}")
        print("guest code:\n" + b.dis_guest(st0.eip, count=20)); print("  in  : " + st0.line())
        print(f"  again: bench.py one --at {st0.eip:x} --code {b.prist[st0.eip:st0.eip + 96].tobytes().hex()} --regs \"{' '.join(f'{v:x}' for v in st0.r)}\" --fl {st0.fl:x} --seed {b.ctl.in_seed}{vga_opt(b)}")
        if entry: print(f"  ARM code (entry {entry:08x}, {nbytes} bytes):\n" + b.dis_arm(entry, min(nbytes, 1400)))
        sys.stdout.flush()

    def full(self):
        return self.bad >= self.max


def vga_opt(b):
    """The aperture as it is now, as an option of `bench.py one`: 1, or FIRST+DISTANCE/ORDER (see Bench.arm_vga)."""
    on, pl, order = b.vga_cfg
    return "" if not on else " --vga 1" if not pl else f" --vga {pl[0]}+{pl[1]}/{''.join('-' if o is None else str(o) for o in order)}"


def vga_parse(t):
    if t in ("0", "1"): return int(t), None, (0, 1, 2, 3)
    p, o = t.split("/"); return 1, tuple(int(x) for x in p.split("+")), tuple(None if x == "-" else int(x) for x in o)


def rnd_vga(r):
    """The flat Mode Y card with one or two planes enabled; a chunk without an entry now and then."""
    p1 = r.randrange(4); order = [0, 1, 2, 3]; r.shuffle(order)
    return 1, (p1, r.randrange(4 - p1)), tuple(None if r.random() < .2 else o for o in order)


def translate(b, eip):
    """(entry, host bytes) of a fresh translation. 0 may only mean that the cache is full, or that this
    page cannot be watched next to those already watched: asked once more after a flush."""
    v = b.var("x86_jit_bytes"); n0 = v.value; e = b.translate(eip); n1 = v.value
    if not e: b.call("x86_jit_flush"); n0 = v.value; e = b.translate(eip); n1 = v.value
    return e, (n1 - n0 if n1 > n0 else n1)


def one_run(b, j, st, entry, nbytes, budget=1000000, what="", x86_done=None, flags=ARITH):
    """ARM from st, reference for as many instructions, compare. x86_done: (n, state)
    the reference already ran from st. Returns (ok, n) or (None, 0) for a bad state."""
    try:
        got, n = b.enter(entry, st, budget)
    except (GuestFault, ArmFault) as e:
        # an address without memory is only an error if the reference does not think so too
        b.restore(1); b.lib.bh_seed(0, b.ctl.in_seed); s, status = b.x86(st, min(budget, 2000)); b.restore()
        if status in (BADMEM, CODEWRITE): return None, 0
        j.fault(st, e, what, entry, nbytes); return False, 0
    if x86_done and x86_done[0] == n: exp = x86_done[1]
    else:
        b.restore(1); b.lib.bh_seed(0, b.ctl.in_seed); exp, status = b.x86(st, n)
        if status in (BADMEM, CODEWRITE): b.restore(); return None, 0        # further on than the state was checked for
        if status != OK:
            why = f"it ran {n} instructions, the reference stops after {b.xr.count}, " + (
                f"in front of `{(b.insn(exp.eip) or type('q', (), {'text': '??'})).text}`, which writes a segment register" if status == SEG
                else f"status {status}, Unicorn error {b.xr.uc_err} at {b.xr.bad_eip:08x}")
            j.fault(st, why, what, entry, nbytes); b.restore(); return False, n
    ok = j.check(st, exp, got, n, entry, nbytes, what, flags)
    b.restore(); return ok, n


# ---------------------------------------------------------------- test 1
def load_blocks(prefixes):
    sys.path.insert(0, str(bl.qemu_dir()))
    from anal import load, decode
    best = {}; runs = Counter()
    for p in prefixes:
        if not Path(p + ".bbs").exists(): p = str(bl.qemu_dir() / p)
        for x in load(p):
            if not x[5]: continue
            runs[x[0]] += x[5]
            if x[0] not in best or x[5] > best[x[0]][5]: best[x[0]] = x
    out = []; n16 = 0
    for va, x in best.items():
        if va < 0x100000 or decode(x)[0] != 32: n16 += runs[va] * x[1]; continue
        out.append((va, x[1], runs[va], x[6], x[7]))
    out.sort(key=lambda t: -t[1] * t[2])
    return out, n16


def t_blocks(b, a):
    b.lib.bh_x86_keep_clean(1)
    r = random.Random(a.seed); bbs, n16 = load_blocks(a.prefix); total = sum(x[1] * x[2] for x in bbs)
    fill(b, a.seed)
    for va, ni, w, lens, code in reversed(bbs):         # the hottest version of a byte wins
        b.prist[va:va + len(code)] = np.frombuffer(code, np.uint8)
    b.lib.bh_load(0, b.npages)
    for va, ni, w, lens, code in bbs:
        for p in range(va >> 12, (va + len(code) - 1 >> 12) + 1): b.code_page[p] = 1
    b.hold.value = 1; b.allflags.value = 1; b.bh.stop_code_writes = 1; b.seed(a.seed)
    j = Judge(b, a); t0 = time.time(); runs = insns = 0
    done_w = Counter(); no = Counter(); no_n = Counter(); smc = short = unt = 0; host = 0; hostw = 0.0
    lost_after = Counter(); ex = {}
    sel = bbs[:a.n]; selw = sum(x[1] * x[2] for x in sel)
    print(f"{len(bbs)} distinct 32-bit blocks ({n16 / (n16 + total) * 100:.1f} % of the run is 16-bit code, not looked at); "
          f"testing the {len(sel)} hottest = {100 * selw / total:.1f} % of the 32-bit instructions, {a.k} states each")
    cov = 0
    for num, (va, ni, w, lens, code) in enumerate(sel):
        if j.full(): break
        if a.only is not None and va != a.only: continue
        if b.prist[va:va + len(code)].tobytes() != code: b.put(va, code); b.call("x86_jit_flush")
        what = f"block {va:08x} ({ni} instructions, {100 * w * ni / total:.3f} % of the run)"
        try: entry, nb = translate(b, va)
        except ArmFault as e:
            j.fault(St([0] * 8, va, 2), e, what + ", translating"); b.call("x86_jit_flush"); continue
        if not entry:
            i = b.insn(va); no[i.mn if i else "??"] += w * ni; no_n[i.mn if i else "??"] += 1; ex.setdefault(i.mn if i else "??", (va, i.text if i else "??")); continue
        host += nb; hostw += nb * w
        got_n = 0; guess = ni; good = 0; tries = 0; is_smc = False
        while good < a.k and tries < a.k * 40:
            tries += 1; st = rnd_state(r, va, tame=min(1.0, tries / (a.k * 8))); fine = False
            b.ctl.port_n = 0; b.ctl.in_seq = 0; b.lib.bh_seed(0, a.seed)
            for _ in range(24):
                exp, status = b.x86(st, guess)
                if status == BADMEM:
                    ba, be = b.xr.bad_addr, b.xr.bad_eip; b.restore(1)
                    if not repair(b, r, st, ba, be): break
                    b.lib.bh_seed(0, a.seed); continue
                fine = status in (OK, CODEWRITE, SEG); break         # SEG: in front of a mov ss, an iret...
            if not fine: b.restore(1); continue
            if status == CODEWRITE:
                is_smc = True; b.restore(1); b.bh.stop_code_writes = 0; b.lib.bh_seed(0, a.seed); exp, status = b.x86(st, guess)
                if status not in (OK, SEG): b.bh.stop_code_writes = 1; b.restore(1); continue
            ran = b.xr.count
            if tries % 4 == 1: cold(b)
            # a block that loops onto itself stays inside: a small budget brings it out
            ok, n = one_run(b, j, st, entry, nb, budget=ni * 3 + 100, what=what + f", state {good}", x86_done=(ran, exp))
            if is_smc:                              # the code it wrote over is back: forget what came of it
                b.bh.stop_code_writes = 1; b.call("x86_jit_flush"); b.lib.bh_x86_flush(); smc += 1
                entry, nb = translate(b, va)
                if not entry: break
            if ok is None: continue
            good += 1; runs += 1; insns += n; guess = n if n else ni; got_n = max(got_n, n)
            if ok is False and a.first: break
            if is_smc and good >= 2: break
        if not good: unt += 1; no["(no valid state found)"] += w * ni; no_n["(no valid state found)"] += 1; ex.setdefault("(no valid state found)", (va, what)); continue
        cov += w * min(got_n, ni)
        if got_n < ni:                              # it stopped in front of something
            o = va + sum(lens[:got_n]); i = b.insn(o); m = i.mn if i else "??"; short += 1
            no[m] += w * (ni - got_n); no_n[m] += 1; ex.setdefault(m, (o, i.text if i else "??"))
        if a.v and num % 100 == 0: print(f"  {num} blocks, {time.time() - t0:.0f} s", flush=True)
    dt = time.time() - t0
    print(f"\n{runs} runs of {len(sel)} blocks, {insns} guest instructions, {dt:.1f} s; {j.bad} MISMATCHES, "
          f"{j.masked} differed only in undefined flags, {j.tainted} read an undefined flag; {smc} runs wrote on code pages")
    print(f"translated: {100 * cov / selw:.2f} % of the instructions of these blocks; {short} blocks stop early, "
          f"{sum(v for k, v in no_n.items()) - short} not taken at all; {host / 1024:.1f} KB of ARM code")
    if no:
        print("what it does not take (share of the instructions lost, blocks, first case):")
        for m, v in no.most_common(a.top): print(f"  {100 * v / selw:6.3f} %  {no_n[m]:4d}  {m:14s} {ex[m][0]:08x}  {ex[m][1]}")
    if j.kinds:
        print("mismatches by kind:"); [print(f"  {v:5d}  {k}") for k, v in j.kinds.most_common(30)]
    return j.bad


# ---------------------------------------------------------------- test 2
class Snips:
    """Puts snippets at fresh addresses and runs each from K states."""
    LO, HI = 0x110000, 0x190000      # the first 64 KB over 1 MB are the A20 alias: never translated

    def __init__(self, b, a, r):
        self.b, self.a, self.r = b, a, r; self.at = self.LO; self.j = Judge(b, a)
        self.runs = self.insns = self.bad_states = self.snips = self.wraps = self.host = 0; self.vga = 0; b.hold.value = 1

    def place(self, code):
        """Its address; now and then across a page edge."""
        r = self.r; at = self.at; n = len(code) + 16
        if r.random() < .06: at = (at | 0xFFF) + 1 - r.randrange(1, max(2, len(code)))
        if at + n >= self.HI:
            self.wraps += 1; self.at = at = self.LO; self.b.call("x86_jit_flush"); self.b.lib.bh_x86_flush()
        self.at = at + n + (0 if r.random() < .5 else r.randrange(16)); self.b.put(at, code + b"\xf4" * 16)
        return at

    def state(self, c, at):
        r = self.r; st = rnd_state(r, at)
        for q in c.P: st.r[q] = self.ptr(r)
        for q in c.I: st.r[q] = r.randrange(64) if r.random() < .85 else (-r.randrange(64)) & 0xFFFFFFFF if c.I[0] != 1 else r.randrange(256)
        if r.random() < .03: st.fl |= DF
        return st

    def ptr(self, r):
        if self.vga and r.random() < .5:
            a = 0xA0100 + r.randrange(0xFD00); return a & ~3 if r.random() < .5 else a
        return rnd_ptr(r)

    def arm_vga(self, on, planes=None, order=(0, 1, 2, 3)):
        if (on, planes, order) != self.b.vga_cfg: self.b.arm_vga(on, planes, order)
        self.vga = on

    def go(self, c, code, what, k, states=None):
        """None = refused at its first instruction, else the most instructions it ran. states(at): the next state."""
        b, j = self.b, self.j; at = self.place(code); self.snips += 1
        try: entry, nb = translate(b, at)
        except ArmFault as e:
            j.fault(St([0] * 8, at, 2), e, what + ", translating"); b.call("x86_jit_flush"); return 0
        if not entry: return None
        self.host += nb; most = 0
        for i in range(k):
            for _ in range(20):
                st = states(at) if states else self.state(c, at)
                b.ctl.port_n = b.ctl.in_seq = 0; b.lib.bh_seed(0, self.a.seed)
                if self.r.random() < .12: cold(b)
                ok, n = one_run(b, j, st, entry, nb, budget=1000, what=what)
                if ok is not None: break
                self.bad_states += 1
            else: continue
            self.runs += 1; self.insns += n; most = max(most, n)
            if j.full() or (ok is False and self.a.first): break
        return most


def ctx_for(r, ptr, name):
    for _ in range(400):
        c = gen.Ctx(r, ptr); k = gen.one(c, name, 1)
        if k: return c, k
    return None, None


def solve(b, st, at, target):
    """st with a register changed so that the store at `at` goes to `target`; False: it cannot."""
    m = b.insn(at).ops[0].mem; k = {}
    for q, n in ((m.base, 1), (m.index, m.scale)):
        if q: q = b.insn(at).i.reg_name(q); k[q] = k.get(q, 0) + n
    if not k: return True
    q = min(k, key=lambda q: k[q]); n = k.pop(q)
    d = (target - m.disp - sum(st.r[REGI[o]] * f for o, f in k.items())) & 0xFFFFFFFF
    if n & 1: d = d * pow(n, -1, 1 << 32) & 0xFFFFFFFF
    elif d % n: return False
    else: d //= n
    st.r[REGI[q]] = d; return True


def part_v(b, a, s, r, t0):
    """The pixel stores (vga_thunk() in x86_jit.c): MOV [mem],r8 / r16 / imm, STOSB and STOSW, with every register
    and addressing form. Each site runs a dozen times and more: to the card with one or two planes, to a chunk
    without an entry, over the end of a chunk or a page, with the aperture disarmed and to plain memory."""
    j = s.j; r0, bad0 = s.runs, j.bad; wrong = Counter(); hit = b.ctl.vga_stores

    def target(size):
        k = r.random(); top = 0x10000 - size
        if k < .40: return 0xA0000 + r.randrange(top + 1)
        if k < .55: return 0xA0000 + min(top, 0x4000 * r.randrange(1, 5) - r.randrange(1, 4))        # a chunk's end
        if k < .70: return 0xA0000 + min(top, 0x1000 * r.randrange(17) + r.randrange(3)) if r.random() < .4 else 0xA0000 + min(top, 0x1000 * r.randrange(1, 17) - r.randrange(1, 4))
        if k < .73: return r.choice((0x9FFFF, 0x9FFFE, 0xB0000))
        if k < .78: return r.randrange(0x1000, 0xF000)
        return rnd_ptr(r)

    def one(size, code, name, reg):
        pre = r.choice((b"", b"", bytes((0x39, 0xC0 | r.randrange(64))), bytes((0x85, 0xC0 | r.randrange(64))), bytes((0x83, 0xF8 | r.randrange(8), r.randrange(256)))))
        post = r.choice((b"", bytes((0x70 + r.randrange(16), 0x20)), bytes((0x40 + r.choice((0, 1, 2, 3, 5, 6, 7)),))))

        def state(at):
            s.arm_vga(*(rnd_vga(r) if r.random() < .75 else (r.randrange(2),)))
            for _ in range(50):
                st = rnd_state(r, at)
                if solve(b, st, at + len(pre), target(size)): break
            return st
        if s.snips % 8 == 0: b.call("x86_jit_flush")        # room for new thunks: there are only so many
        n0 = j.bad; s.go(None, pre + code + post, f"pixel store {name}", max(4, a.k * 3 // 2), state)
        if j.bad > n0: wrong[name] += j.bad - n0
    for size in (1, 2):
        w = b"\x66" * (size == 2); regs = ("al cl dl bl ah ch dh bh" if size == 1 else "ax cx dx bx sp bp si di").split() + ["imm"]
        for reg in range(9):
            for mod in range(3):
                for rm in range(8):
                    if j.full(): break
                    code = w + bytes((0xC5 + size if reg == 8 else 0x87 + size, mod << 6 | (reg & 7) << 3 | rm)); base = rm
                    if rm == 4: sib = r.randrange(256); code += bytes((sib,)); base = sib & 7
                    if mod == 1: code += bytes((r.randrange(256),))
                    elif mod == 2: code += gen.le(r.randrange(-0x2000, 0x2000), 4)
                    elif base == 5: code += gen.le(target(size) if rm == 5 or sib & 0x38 == 0x20 else r.randrange(-0x2000, 0x2000), 4)
                    if reg == 8: code += r.getrandbits(8 * size).to_bytes(size, "little")
                    one(size, code, f"m{8 * size},{regs[reg]}", reg)
        for _ in range(4):
            one(size, w + bytes((0xA1 + size,)) + gen.le(target(size), 4), f"moffs{8 * size}", 0)
            one(size, w + bytes((0xA9 + size,)), f"stos{'bw'[size - 1]}", 0)
    s.arm_vga(0)
    print(f"pixel stores: {s.runs - r0} runs, {b.ctl.vga_stores - hit} through the hook, {j.bad - bad0} mismatches, {time.time() - t0:.1f} s")
    if wrong: print("  WRONG: " + ", ".join(f"{n} ({v})" for n, v in wrong.most_common()))


def t_forms(b, a):
    b.lib.bh_x86_keep_clean(1)
    r = random.Random(a.seed); fill(b, a.seed); s = Snips(b, a, r); j = s.j; b.seed(a.seed); t0 = time.time()
    b.allflags.value = 1; refused = []; bad_forms = Counter(); names = [n for n in gen.FORMS if not a.match or a.match in n]
    if "a" in a.parts:                                   # every form by itself
        for n in names:
            b0 = j.bad; none = 0
            for v in range(a.reps):
                if v % 3 == 2: s.arm_vga(*(rnd_vga(r) if r.random() < .5 else (1,)))
                elif v % 3 == 0: s.arm_vga(0)
                c, k = ctx_for(r, s.ptr, n)
                if k is None: none += 1; continue
                if s.go(c, k, f"form {n}", a.k) is None: none += 1
                if j.bad - b0 >= 3: break                # enough of this one: the next may be another bug
            if none == a.reps: refused.append(n)
            if j.bad > b0: bad_forms[n] = j.bad - b0
        s.arm_vga(0)
        print(f"forms: {len(names)} tested alone, {len(names) - len(refused)} taken, {s.runs} runs, {j.bad} mismatches, {time.time() - t0:.1f} s")
        print("  not taken: " + ", ".join(refused))
        if bad_forms: print("  WRONG: " + ", ".join(f"{n} ({v})" for n, v in bad_forms.most_common()))
    if "b" in a.parts:                                   # every condition after every producer
        r0, bad0 = s.runs, j.bad; pairs = Counter(); lost = Counter()
        for n in (x for x in gen.PRODUCERS if x not in refused and (not a.match or a.match in x)):
            for cc in range(16):
                for mode in range(3 if a.reps > 1 else 1):
                    c, k = ctx_for(r, s.ptr, n)
                    if k is None or c.undef & gen.CC_FLAGS[cc]: continue
                    mid = b""; used = []
                    if mode: mid, used = gen.seq(c, r.randrange(1, 4), [x for x in gen.NEUTRAL if x not in refused])
                    if c.undef & gen.CC_FLAGS[cc]: continue
                    d = c.d8()
                    if mode == 1 and d is not None: end = bytes((0x0F, 0x90 + cc, 0xC0 | d)); u = "set"
                    elif mode == 2: end = bytes((0x0F, 0x80 + cc)) + gen.le(0x40, 4); u = "j32 "
                    else: end = bytes((0x70 + cc, 0x20)); u = "j"
                    b0 = j.bad; s.go(c, k + mid + end, f"{n} ; {' ; '.join(used + [''])}{u}{gen.CC[cc]}", max(3, a.k // 2))
                    if j.bad > b0: pairs[f"{n} -> {u}{gen.CC[cc]}"] += 1
        print(f"conditions: {s.runs - r0} runs, {j.bad - bad0} mismatches, {time.time() - t0:.1f} s")
        if pairs: print("  WRONG: " + ", ".join(f"{n} ({v})" for n, v in pairs.most_common(60)))
    if "c" in a.parts:                                   # sequences
        r0, bad0, i0 = s.runs, j.bad, s.insns; pool = [n for n in names if n not in refused and gen.WEIGHT[n] >= .05]; w = [gen.WEIGHT[n] for n in pool]
        for q in range(a.n):
            if j.full(): break
            if q % 200 == 0: s.arm_vga(*{800: (1,), 400: rnd_vga(r)}.get(q % 1000, (0,)))
            c = gen.Ctx(r, s.ptr); code, used = gen.seq(c, r.choice((2, 3, 4, 6, 8, 12)), pool, w); t, tn = gen.tail(c, r, 0)
            s.go(c, code + t, f"sequence {q}: {' ; '.join(used)} ; {tn}", max(2, a.k // 2))
        s.arm_vga(0)
        print(f"sequences: {s.runs - r0} runs, {s.insns - i0} instructions, {j.bad - bad0} mismatches, {time.time() - t0:.1f} s")
    if "v" in a.parts and (not a.match or "vga" in a.match): part_v(b, a, s, r, t0)
    print(f"total: {s.snips} snippets, {s.runs} runs, {s.insns} guest instructions, {j.bad} MISMATCHES, {j.masked} differed only in undefined flags, "
          f"{j.tainted} read one, {s.bad_states} states thrown away, {s.host / 1024:.0f} KB of ARM code made, {s.wraps} address wraps, {time.time() - t0:.1f} s")
    if j.kinds:
        print("mismatches by kind:"); [print(f"  {v:5d}  {k}") for k, v in j.kinds.most_common(40)]
    return j.bad


# ---------------------------------------------------------------- one case
def t_one(b, a):
    b.lib.bh_x86_keep_clean(1)
    fill(b, a.seed); b.hold.value = 1; b.allflags.value = a.allflags; b.seed(a.seed)
    code = bytes.fromhex(a.code); b.put(a.at, code + (b"" if len(code) > 80 else b"\xf4" * 16))
    st = St([int(x, 16) for x in a.regs.split()], a.at, int(a.fl, 16)); j = Judge(b, a)
    print("guest code:\n" + b.dis_guest(a.at, a.at + len(code)))
    b.arm_vga(*vga_parse(a.vga)); entry, nb = translate(b, a.at)
    if not entry: print("not taken at its first instruction"); return 0
    for k in range(a.times):
        ok, n = one_run(b, j, st, entry, nb, what=f"this case, run {k + 1}")
        if not ok: break
    print(f"\n{n} instructions run: " + {True: "both sides agree", False: "MISMATCH", None: "the state is not valid (address without memory)"}[ok])
    if ok: print(b.dis_arm(entry, nb))
    return j.bad


# ---------------------------------------------------------------- a game in play
def t_frame(a):
    """One process for each snapshot: the engines are one per process."""
    import multiprocessing as mp, frame
    a.judge = Judge; bad = 0
    for s in a.snap:
        p = mp.get_context("fork").Process(target=lambda: sys.exit(1 if frame.run(s, a) else 0)); p.start(); p.join(); bad += p.exitcode != 0
    return bad


# ---------------------------------------------------------------- the bench itself
def t_self(a):
    """The toy translator is right: 0 mismatches. With its bug: caught every time."""
    import multiprocessing as mp
    bad = 0
    for kind, want in ((1, False), (2, True)):
        p = mp.get_context("fork").Process(target=lambda: sys.exit(1 if _self(kind, a) else 0)); p.start(); p.join()
        ok = (p.exitcode != 0) == want; bad += not ok
        print(f"self-test, toy translator {'with a bug' if want else 'as it should be'}: {'found mismatches' if p.exitcode else 'no mismatch'} -> {'OK' if ok else 'WRONG'}")
    return bad


def _self(kind, a):
    b = Bench(standin=kind, stride=a.stride or 8192); fill(b, 1); r = random.Random(1); a.max_bad = 1; j = Judge(b, a); b.seed(1)
    at = 0x100000
    for n in range(400):
        code = b""
        for _ in range(r.randrange(1, 6)):
            d, s = r.randrange(8), r.randrange(8)
            code += r.choice((bytes((0x89, 0xC0 | s << 3 | d)), bytes((0x01, 0xC0 | s << 3 | d)), bytes((0xB8 | d,)) + r.getrandbits(32).to_bytes(4, "little")))
        b.put(at, code + b"\xf4"); entry, nb = translate(b, at)
        if not entry: b.call("x86_jit_flush"); entry, nb = translate(b, at)
        for _ in range(4): one_run(b, j, rnd_state(r, at), entry, nb, what=f"snippet {n}")
        at += 64
    return j.bad


def main():
    H = lambda x: int(x, 16)
    c = argparse.ArgumentParser(add_help=False)
    c.add_argument("--seed", type=int, default=1); c.add_argument("--max-bad", type=int, default=5)
    c.add_argument("--strict", action="store_true"); c.add_argument("--stride", type=int)
    c.add_argument("--cache", type=int); c.add_argument("--cflags", default=""); c.add_argument("--opt", default="-Os")
    c.add_argument("--toy", dest="standin", action="store_const", const=1, default=0, help="the toy translator of standin.c, not the real one")
    c.add_argument("--toy-bug", dest="standin", action="store_const", const=2); c.add_argument("-v", action="store_true")
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sp = ap.add_subparsers(dest="cmd", required=True)
    sp.add_parser("self", parents=[c])
    p = sp.add_parser("blocks", parents=[c]); p.add_argument("prefix", nargs="+"); p.add_argument("-n", type=int, default=1500)
    p.add_argument("-k", type=int, default=8); p.add_argument("--top", type=int, default=40); p.add_argument("--only", type=H)
    p.add_argument("--first", action="store_true", help="one mismatch per block is enough")
    p = sp.add_parser("forms", parents=[c]); p.add_argument("-n", type=int, default=6000, help="random sequences")
    p.add_argument("-k", type=int, default=8, help="states each"); p.add_argument("--reps", type=int, default=9, help="variants of each form")
    p.add_argument("--parts", default="abcv", help="a: each form alone, b: conditions, c: sequences, v: pixel stores"); p.add_argument("--match", help="only forms with this in the name")
    p.add_argument("--first", action="store_true", help="one mismatch per snippet is enough")
    p = sp.add_parser("frame", parents=[c]); p.add_argument("snap", nargs="+", help="NAME for NAME.snap in the scratch folder, or a file"); p.add_argument("-n", type=float, default=3, help="million guest instructions measured")
    p.add_argument("--warm", type=float, default=1, help="... played and checked before that"); p.add_argument("--skip", type=float, default=0, help="... and before that by the reference alone")
    p.add_argument("--slice", type=int, default=10000, help="pit_counter at the start of a slice"); p.add_argument("--tick", type=int, default=60000, help="guest instructions per tick of the game's clock")
    p.add_argument("--tick-at", type=H, help="the address of that clock (found by itself)"); p.add_argument("--look", type=int, default=64, help="instructions a wrong dead flag is followed for")
    p.add_argument("--top", type=int, default=15); p.add_argument("--picture", action="store_true", help="NAME.png in the scratch folder: the screen at the end"); p.add_argument("--wall", type=float, default=50, help="seconds each part may take")
    p.add_argument("--list", type=int, default=0, help="the ARM code of the N costliest blocks and thunks"); p.add_argument("--brief", action="store_true", help="one line, for `sweep`")
    p = sp.add_parser("sweep", parents=[c]); p.add_argument("snap", nargs="+"); p.add_argument("--kb", type=int, nargs="+", default=[48, 64]); p.add_argument("--hot", nargs="+", default=["-"], help="WRAP,LINK,FORGET (x86_jit.h); - = as they are")
    p.add_argument("-n", type=float, default=2); p.add_argument("--warm", type=float, default=1.5); p.add_argument("--slice", type=int, default=10000)
    p = sp.add_parser("one", parents=[c]); p.add_argument("--at", type=H, default=0x110000); p.add_argument("--code", required=True)
    p.add_argument("--regs", default="1 2 3 200000 3e4000 3e4010 200100 200200"); p.add_argument("--fl", default="202")
    p.add_argument("--allflags", type=int, default=1); p.add_argument("--vga", default="0", help="1, or FIRST+DISTANCE/ORDER: the flat card, as reports print it")
    p.add_argument("--times", type=int, default=3, help="runs through the same translation (the first may patch it)")
    a = ap.parse_args()
    if a.cmd == "self": sys.exit(t_self(a))
    if a.cmd == "frame": sys.exit(t_frame(a))
    if a.cmd == "sweep": import frame; frame.sweep(a); return
    b = Bench(a.standin, a.cache or 128, a.stride or 8192, strict=a.strict, extra=a.cflags.split(), opt=a.opt)
    sys.exit(1 if {"blocks": t_blocks, "forms": t_forms, "one": t_one}[a.cmd](b, a) else 0)


if __name__ == "__main__":
    main()
