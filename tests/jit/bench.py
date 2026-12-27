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
  bench.py forms [-n 6000] [--parts abcvwsrpl] [--match "shl r32"]
                                     random code: a = every instruction form by
                                     itself, b = every condition after every flag
                                     producer, c = N random sequences, v = pixel
                                     stores into the flat Mode Y card (vga_fast),
                                     w = addresses past 16 MB, which wrap,
                                     p = code and data in one page: stores over code
                                     that has a translation, and the page taken out
                                     and back in another frame in between
                                     r = the same instructions 16 to 140 times in a
                                     row, a displacement apart, entered at any copy
  bench.py frame SNAP... [-n 3] [--warm 1] [--cache 48] [--pool 0]
                                     a real game in play (a snapshot of snap.py in
                                     the scratch folder, by name): the translator as
                                     the console runs it, checked at every exit, and
                                     what it costs in counts (frame.py). --pool 60: a
                                     test, not for the counts: 60 pages in memory at
                                     a time, the rest come and go as with the pager
  bench.py sweep SNAP... [--kb 48 64] [--hot 32,32,400000 ...]
                                     `frame` in one line for each cache size and
                                     X86_JIT_HOT_WRAP,HOT_LINK,FORGET
  bench.py rolls GAME.EXE...         the loops a program has written out (unrolled.py):
                                     which of them become one copy that loops
  bench.py one --at VA --code HEX --regs "8 hex words" --fl HEX
                                     one case again (every report prints its line)

Options, after the test's name: --seed N, --max-bad N (stop after N mismatches),
--strict (also check that multiple/dual loads are aligned and that every line of
the code cache was cleaned and invalidated before it ran; twice as slow),
--stride 4104 (the console's frame stride and `frame`'s; 8192 in the rest),
--cache KB (48 in `frame`, 128 in the rest), --toy / --toy-bug (the toy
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


def ref_lacks(b):
    """F6 /1 and F7 /1 are TEST again, as on every chip; Unicorn calls them invalid (its error 10)."""
    c = b.prist[b.xr.bad_eip:b.xr.bad_eip + 16].tobytes().lstrip(b"\x66\x67\x26\x2e\x36\x3e\x64\x65")
    return b.xr.uc_err == 10 and c[0] in (0xF6, 0xF7) and c[1] >> 3 & 7 == 1


def one_run(b, j, st, entry, nbytes, budget=1000000, what="", x86_done=None, flags=ARITH, keep=False):
    """ARM from st, reference for as many instructions, compare. x86_done: (n, state)
    the reference already ran from st. Returns (ok, n) or (None, 0) for a bad state.
    keep: what it wrote stays (when both sides agree), else memory is put back."""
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
        if status in (BADMEM, CODEWRITE) or status == ERR and ref_lacks(b): b.restore(); return None, 0        # further on than the state was checked for
        if status != OK:
            why = f"it ran {n} instructions, the reference stops after {b.xr.count}, " + (
                f"in front of `{(b.insn(exp.eip) or type('q', (), {'text': '??'})).text}`, which writes a segment register" if status == SEG
                else f"status {status}, Unicorn error {b.xr.uc_err} at {b.xr.bad_eip:08x}")
            j.fault(st, why, what, entry, nbytes); b.restore(); return False, n
    ok = j.check(st, exp, got, n, entry, nbytes, what, flags)
    if not (keep and ok and b.lib.bh_checkpoint() == 0xFFFFFFFF): b.restore()
    return ok, n


# ---------------------------------------------------------------- test 1
def load_blocks(prefixes):
    sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "record"))
    from anal import load, decode
    best = {}; runs = Counter()
    for p in prefixes:
        if not Path(p + ".bbs").exists(): p = str(bl.qemu_dir() / p)
        rec = load(p); c = 5 if any(x[5] for x in rec) else 4               # no `rec` step in it: the whole run
        for x in rec:
            if not x[c]: continue
            runs[x[0]] += x[c]
            if x[0] not in best or x[c] > best[x[0]][c]: best[x[0]] = x
    out = []; n16 = 0
    for va, x in best.items():
        # 16-bit code, and the BIOS's own over the bench's 7 MB, which no title runs
        if va < 0x100000 or va + len(x[7]) > 0x700000 or decode(x)[0] != 32: n16 += runs[va] * x[1]; continue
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
        if "WATCH_ALL" in a.cflags: self.LO, self.HI = 0x140000, 0x180000       # not the slots of the data pages it watches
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
                if solve(b, st, at + len(pre), target(size)) and not st.r[4] & 3: break
            st.r[4] &= ~3                       # the way in refuses any other ESP (x86_jit_wrap)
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


P_OPS = {                                                # stores through [rm] of a value: (bytes, size, how the operand makes `new` out of `old`)
    "mov": (("88", 1), ("6689", 2), ("89", 4)), "mov i": (("C6", 1), ("66C7", 2), ("C7", 4)), "add": (("00", 1), ("6601", 2), ("01", 4)),
    "xor": (("30", 1), ("6631", 2), ("31", 4)), "xchg": (("86", 1), ("6687", 2), ("87", 4))}


def part_p(b, a, s, r, t0):
    """Code and data in one page, which the translator has to watch. Data next to code; stores over code
    that has a translation, by a site that is used to data; and the pager takes the page out in between:
    it comes back in another frame, and what the translator remembers of the old one is wrong.
    An INSTRUCTION stored over twice at the same place is not taken any more (hit(), x86_jit.c): counted."""
    j = s.j; r0, bad0 = s.runs, j.bad; b.call("x86_jit_flush"); b.lib.bh_x86_flush(); page = s.LO; ev0 = b.ctl.evictions; over = dropped = left = case = 0
    for op, forms in P_OPS.items():
        for code, size in forms:
            for base in (0, 1, 2, 3, 5, 6, 7):
                for disp in (0, r.randrange(-60, 60) * 4):
                    if j.full(): return
                    page = s.LO if page + 0x1000 >= 0x180000 else page + 0x1000; b.call("x86_jit_flush")
                    data = r.choice([q for q in ((0, 1, 2, 3) if size == 1 else (0, 1, 2, 3, 6, 7)) if q != base])
                    imm = gen.le(r.getrandbits(8 * size), size) if op == "mov i" else b""
                    S = page + 0x100; B = page + 0x800 + 64 * (case // 100); case += 1; pre = b"\x39\xC0" if r.random() < .5 else b""      # cmp eax,eax: live flags over it
                    head_ = pre + bytes.fromhex(code) + bytes((0x40 | (0 if op == "mov i" else data) << 3 | base, disp & 0xFF)) + imm
                    def victim(k, imm32=None): return b"\xB8" + gen.le(r.getrandbits(32) if imm32 is None else imm32, 4) + bytes((k, 0xC1, 0xF7, 0xD9, 0xEB, 0x02)) + b"\xF4" * 8   # mov eax,i ; add|sub.. ecx,eax ; neg ecx ; jmp
                    b.put(S, head_ + b"\xEB\x02" + b"\xF4" * 16); b.put(B, victim(0x01)); what = f"code and data in one page: {op} of {size}, base {RN[base]}{disp:+d}"
                    def run(at, st, w, keep=False):
                        nonlocal left
                        b.ctl.port_n = b.ctl.in_seq = 0; b.lib.bh_seed(0, a.seed)
                        try: entry, nb = translate(b, at)
                        except ArmFault as e: j.fault(st, e, what + w + ", translating"); return False
                        if not entry and at == B and over: left += 1; return True
                        if not entry: j.bad += 1; print(f"{what}{w}: not taken at {at:x}"); return False
                        ok, n = one_run(b, j, st, entry, nb, budget=1000, what=what + w, keep=keep); s.runs += 1; s.insns += n; return ok
                    def store(lin, val=None):
                        st = rnd_state(r, S); st.r[base] = (lin - (disp if -128 <= disp < 128 else 0)) & 0xFFFFFFFF
                        if val is not None:
                            old = int.from_bytes(b.prist[lin:lin + size].tobytes(), "little"); v = val - old if op == "add" else val ^ old if op == "xor" else val
                            m = (1 << 8 * size) - 1; st.r[data] = st.r[data] & ~m & 0xFFFFFFFF | v & m
                        return st
                    def other(): return page + 0xA00 + 64 * r.randrange(20) + 4 * r.randrange(16)         # data: a granule without code
                    for i in range(3): run(S, store(other()), f", data {i}")                              # through C, then through the thunk
                    run(B, rnd_state(r, B), ", the other block")
                    for turn in range(2):
                        for lin, val in ((B + 4 - 4 * r.randrange(2) if size == 4 else B + 2, None), (B + 5 - (1 if size == 4 else size == 2 and 1), "op")):
                            if op == "mov i" and val: continue                                              # its value is in the code
                            if val:                                                                         # 01 C1 -> 29 C1, 31 C1, 09 C1 ..., written as 1, 2 or 4 bytes
                                now = bytearray(b.prist[B:B + 16].tobytes()); now[5] = r.choice([k for k in (0x01, 0x29, 0x31, 0x09, 0x21) if k != now[5]])
                                val = int.from_bytes(now[lin - B:lin - B + size], "little")
                            elif lin == B:                                                                  # all of B8 and three bytes of its number
                                val = 0xB8 | r.getrandbits(24) << 8
                            elif lin == B + 4: val = int.from_bytes(bytes((r.getrandbits(8),)) + b.prist[B + 5:B + 8].tobytes(), "little")
                            if op == "mov i" and size == 4: continue
                            d0 = b.var("x86_jit_drops").value; ok = run(S, store(lin, val), f", over code at +{lin - B} (turn {turn})", True); over += 1
                            run(B, rnd_state(r, B), f", the block it was stored over at +{lin - B} (turn {turn})"); dropped += b.var("x86_jit_drops").value - d0
                            if not ok: break
                        b.evict(page >> 12, (page >> 12) + 1)
                        for i in range(2): run(S, store(other()), f", data after the page moved {i} (turn {turn})")
                        if turn == 0 and r.random() < .5: b.evict(page >> 12, (page >> 12) + 1)
                        run(B, rnd_state(r, B), f", the other block after the page moved (turn {turn})")
    print(f"code and data in one page: {s.runs - r0} runs, {over} stores over code ({dropped} blocks dropped, {left} not taken after that), {b.ctl.evictions - ev0} times out of memory, {j.bad - bad0} mismatches, {time.time() - t0:.1f} s")


def part_r(b, a, s, r, t0):
    """REP MOVS and STOS, translated: over pages that are not in memory, with budgets of any size, and with the
    run ended at some of the page faults (--cut: the sound is due). They have run what they took off the budget."""
    j = s.j; r0, bad0, f0 = s.runs, j.bad, b.ctl.faults; ended = done = 0
    for stos in (0, 1):
        for size in (1, 2, 4):
            what = f"rep {'stos' if stos else 'movs'}{'bw-d'[size - 1]}"
            code = (b"\x66" if size == 2 else b"") + bytes((0xF3, (0xAA if stos else 0xA4) + (size > 1)))
            for i in range(20 * a.k):
                if j.full(): return
                if i % 10 == 0: at = s.place(code + b"\xEB\x00"); s.snips += 1; entry, nb = translate(b, at)
                st = rnd_state(r, at); st.fl &= ~DF; st.r[1] = r.choice((r.randrange(20), r.randrange(6000), 4096 // size, 3 * 4096 // size))
                for q in (6, 7): st.r[q] = min(rnd_ptr(r), DATA + DATA_N - 6000 * size - 64)
                if i % 5: st.r[6] &= ~3; st.r[7] &= ~3
                cold(b); b.ctl.cut = i % 4; budget = r.choice((r.randrange(33, 60), r.randrange(33, 5000), 5000, 1000000))
                b.ctl.port_n = b.ctl.in_seq = 0; b.lib.bh_seed(0, a.seed); ok, n = one_run(b, j, st, entry, nb, budget, f"{what}, budget {budget}, ended at one fault in {b.ctl.cut}")
                s.runs += 1; s.insns += n; ended += b.ctl.cut_left > 0; done += n >= st.r[1]
    b.ctl.cut = a.cut
    print(f"rep movs/stos and the pager: {s.runs - r0} runs, {b.ctl.faults - f0} page faults, {ended} runs ended at one, {done} went through; {j.bad - bad0} mismatches, {time.time() - t0:.1f} s")


# Addresses past 16 MB, on both sides of 2 GB: the core takes them modulo 16 MB. The
# reference has no memory there and runs from the same state without the high part.
# (what, code, the register with it, the one that has it afterwards if not the same)
WRAPPED = (("mov eax,[ebx]", "8b03", 3), ("mov ax,[ebx+4]", "668b4304", 3), ("mov al,[ebx]", "8a03", 3), ("movsx eax,word [ebx]", "0fbf03", 3),
           ("mov [ebx],eax", "8903", 3), ("mov [ebx+4],cx", "66894b04", 3), ("mov [ebx],al", "8803", 3), ("add [ebx],eax", "0103", 3),
           ("or byte [ebx],1", "800b01", 3), ("xchg [ebx],eax", "8703", 3), ("push dword [ebx]", "ff33", 3), ("pop dword [ebx]", "8f03", 3),
           ("lodsd", "ad", 6), ("stosb", "aa", 7), ("stosd", "ab", 7), ("movsd from", "a5", 6), ("movsd to", "a5", 7), ("push eax", "50", 4),
           ("pop eax", "58", 4), ("push eax, ecx, edx", "505152", 4), ("pop eax, ecx, edx", "58595a", 4), ("call; pop eax", "e80000000058", 4),
           ("leave", "c9", 5, 4), ("push eax; mov [ebx],al; pop ecx", "50880359", 4))


def part_w(b, a, s, r, t0):
    j = s.j; r0, bad0, no = s.runs, j.bad, []
    for what, code, q, *then in WRAPPED:
        at = s.place(bytes.fromhex(code)); s.snips += 1; entry, nb = translate(b, at)
        if not entry: no.append(what); continue
        for i in range(24):
            hi = (0x01000000, 0x7F000000, 0x80000000, 0xFF000000)[i & 3]; st = rnd_state(r, at); st.fl &= ~DF
            for p in (3, 5, 6, 7): st.r[p] = rnd_ptr(r) & ~(3 if p == 5 or i < 12 else 0)
            up = St(list(st.r), st.eip, st.fl); up.r[q] = (up.r[q] + hi) & 0xFFFFFFFF; b.lib.bh_seed(0, a.seed)
            if i % 5 == 4: cold(b)
            try: got, n = b.enter(entry, up, 1000)
            except (GuestFault, ArmFault) as e: j.fault(up, e or "no such memory, it says", f"past 16 MB: {what}", entry, nb); b.restore(); continue
            exp, status = b.x86(st, n); p = then[0] if then else q; exp.r[p] = (exp.r[p] + hi) & 0xFFFFFFFF
            j.check(up, exp, got, n, entry, nb, f"past 16 MB: {what}"); b.restore(); s.runs += 1; s.insns += n
    print(f"past 16 MB: {s.runs - r0} runs, {j.bad - bad0} mismatches, {time.time() - t0:.1f} s" + (f"; not taken: {', '.join(no)}" if no else ""))


# (what, code): loads through ESI, for part_s
LOADS = (("mov eax,[esi]", "8b06"), ("mov ax,[esi]", "668b06"), ("mov al,[esi]", "8a06"), ("movzx eax,byte [esi]", "0fb606"), ("movsx eax,byte [esi]", "0fbe06"),
         ("movzx eax,word [esi]", "0fb706"), ("movsx eax,word [esi]", "0fbf06"), ("add eax,[esi]", "0306"), ("cmp ebx,[esi+4]", "3b5e04"), ("lodsd", "ad"), ("lodsw", "66ad"), ("lodsb", "ac"))


def part_s(b, a, s, r, t0):
    """What the review of 2026-12-24 found, none of it in a title. A load that has been to unaligned data and
    then reads the screen, with the window in the DTCM, where the console has it and its fold constant is under
    0xA0000000; more changing operands in a block than it has literals for; a store into the block's own code
    further on, or behind it and then further on; a loop next to a byte that keeps changing; the last page of
    the 16 MB in memory, whose entry is the one addresses past them come to."""
    j = s.j; r0, bad0 = s.runs, j.bad; b.call("x86_jit_flush"); word = lambda n, i=0: C.c_uint32.from_address(b.host(b.sym[n] + 4 * i))
    def wrong(t): j.bad += 1; print(f"part s: {t}")
    s.arm_vga(1); host = 0x20009FE0; b.cpu("CPU_VGA_BASE").value = host
    if b.sym["bench_dtcm_end"] > host: sys.exit("bench: the DTCM has no room for the window")
    for p in range(0xA0, 0xB0): b.fold[p] = (host - 0xA0000 + 0x80000000) & 0xFFFFFFFF
    b.dtcm[host - 0x20000000:host - 0x20000000 + 0x10000] = b.gmem[0xA0000:0xB0000]
    for what, code in LOADS:
        at = s.place(bytes.fromhex(code)); s.snips += 1; entry, nb = translate(b, at)
        for i in range(12):
            st = rnd_state(r, at); st.fl &= ~DF; n = 0
            st.r[6] = 0xA0100 + 4 * r.randrange(0x3F00) + (i > 8) if i & 1 else rnd_ptr(r) & ~0xFFF | 4 * r.randrange(1, 1000) | 1
            b.ctl.port_n = b.ctl.in_seq = 0; b.lib.bh_seed(0, a.seed); ok, n = one_run(b, j, st, entry, nb, 1000, f"window in the DTCM: {what}, {'the screen' if i & 1 else 'unaligned data'}")
            s.runs += 1; s.insns += n
    s.vga = 1; b.arm_vga(0); s.vga = 0; b.call("x86_jit_flush")
    for k in range(1, 15):                              # add r,imm32 and mov r8,[esi+disp32], k of 14 operands changing
        ops = []; code = b""
        for i in range(14):
            d = r.choice((0, 1, 2, 3, 5, 7)); code += bytes((0x81, 0xC0 | d)) if i & 1 else bytes((0x8A, 0x86 | r.randrange(8) << 3)); ops.append(len(code)); code += gen.le(r.randrange(4096), 4)
        at = s.place(code + b"\xEB\x00"); s.snips += 1; ch = sorted(r.sample(ops, k)); b.call("x86_jit_flush")
        for i, o in enumerate(ch): word("smc", 2 * i).value = at + o; word("smc", 2 * i + 1).value = 4
        word("nsmc").value = k; word("smc_lo").value = at + ch[0]; word("smc_n").value = ch[-1] + 4 - ch[0]
        try: entry, nb = translate(b, at)
        except ArmFault as e: wrong(f"{k} changing operands in a block: {e}"); word("nsmc").value = word("smc_n").value = 0; continue
        if word("nlit").value > 8: wrong(f"{k} changing operands in a block: {word('nlit').value} literals")
        for i in range(3):
            st = rnd_state(r, at); st.r[6] = rnd_ptr(r) & ~0xFFF; b.ctl.port_n = b.ctl.in_seq = 0; b.lib.bh_seed(0, a.seed)
            ok, n = one_run(b, j, st, entry, nb, 1000, f"{k} changing operands in a block"); s.runs += 1; s.insns += n
        word("nsmc").value = word("smc_n").value = 0
    for size, tail, reg in ((4, "81c5", 5), (4, "81c1", 1), (4, "bd", 5), (2, "81c5", 5), (1, "83c5", 5), (1, "81c5", 5)):
        for mid in (b"", b"\x42", b"\x85\xD2\x75\x40", b"\x42" * 12):                      # mov [L+n],ebx|bx|bl ; ... ; L: add ebp,i and the like
            t = bytes.fromhex(tail); at = s.at; ln = 6 + (size == 2) + len(mid); L = at + ln
            st_ = (b"\x66" if size == 2 else b"") + bytes((0x88 if size == 1 else 0x89, 0x1D)) + gen.le(L + len(t), 4)
            i32 = r.getrandbits(31); at = s.place(st_ + mid + t + (gen.le(i32, 4) if tail != "83c5" else bytes((5,))) + b"\xEB\x00"); s.snips += 1
            if at != L - ln: continue                                                # it went over a page's edge: other addresses
            b.call("x86_jit_flush"); entry, nb = translate(b, at)
            for i in range(3):
                st = rnd_state(r, at); st.r[2] = 0; got, n = b.enter(entry, st, 1000); s.runs += 1; s.insns += n
                new = i32 & ~((1 << 8 * size) - 1) | st.r[3] & ((1 << 8 * size) - 1)
                if tail == "83c5": new = (st.r[3] & 0x7F) - (st.r[3] & 0x80)
                want = (new + (0 if tail == "bd" else st.r[reg])) & 0xFFFFFFFF
                if not (got.eip == L or got.r[reg] == want): wrong(f"a store of {size} into the block's own code, {len(mid)} bytes on: {RN[reg]} {got.r[reg]:08x}, want {want:08x} ({n} instructions, eip {got.eip:x}, L {L:x})")
                b.restore(); b.call("x86_jit_flush"); entry, nb = translate(b, at)
    # the same with a loop in the way, translated before: its block has the number for a constant, and must go
    for st_, size in ((b"\x89\x05", 4), (b"\x66\x89\x05", 2), (b"\x88\x05", 1)):    # mov [T+2],eax ; cmp ecx,edx ; Z: adc ebx,0 ; T: add ebp,i ; dec esi ; jnz Z
        at = s.LO + 0x8000 + 64 * size; Z = at + len(st_) + 6; i32 = r.getrandbits(31); b.call("x86_jit_flush"); word("nsmc").value = word("smc_n").value = 0
        b.put(at, st_ + gen.le(Z + 5, 4) + b"\x39\xD1\x83\xD3\x00\x81\xC5" + gen.le(i32, 4) + b"\x4E\x75\xF4" + b"\xF4" * 16)
        if not b.translate(Z): wrong("the loop is not taken"); continue
        st = rnd_state(r, at); st.r[6] = 5; e0 = st.r[5]; new = i32 & ~((1 << 8 * size) - 1) | st.r[0] & ((1 << 8 * size) - 1); e = b.translate(at)
        while e and st.eip in (at, Z, Z + 9):
            st, n = b.enter(e, st, 1000); s.runs += 1; s.insns += n
            if st.eip == Z + 3: st.r[5] = (st.r[5] + sum(int(b.axi[b.frame_off(Z + 5 + i)]) << 8 * i for i in range(4))) & 0xFFFFFFFF; st.eip = Z + 9   # half a number: the interpreter's
            e = b.translate(st.eip)
        want = (e0 + 5 * new) & 0xFFFFFFFF; s.snips += 1
        if st.r[6] or st.r[5] != want: wrong(f"a store of {size} into a loop further on: ebp {st.r[5]:08x}, want {want:08x}, esi {st.r[6]}, eip {st.eip:x}")
        b.restore()
    # A byte the interpreter has changed twice marks FOUR: a loop that begins in the other three must not outlive that with them for constants
    at = s.LO + 0x9000; N = at + 2; b.call("x86_jit_flush"); word("nsmc").value = word("smc_n").value = 0
    b.put(at, bytes.fromhex("751083c5054975fa") + b"\xF4" * 24)                        # M: jne ; N: add ebp,i ; dec ecx ; jnz N
    def cold_store(lin, v): b.call("x86_jit_wrote", lin, 16); b.axi[b.frame_off(lin)] = v; b.call("x86_jit_settle")
    if not b.translate(N): wrong("the loop after a jump is not taken")
    for v in (0x11, 0x12): b.translate(at); cold_store(at + 1, v)
    if not word("nsmc").value: wrong("a byte changed twice is not marked")
    cold_store(at + 4, 9); e = b.translate(N); s.snips += 1
    if e:
        st = rnd_state(r, N); st.r[1] = 3; want = (st.r[5] + 27) & 0xFFFFFFFF; st, n = b.enter(e, st, 1000); s.runs += 1; s.insns += n
        if st.r[5] != want: wrong(f"a loop next to a byte that keeps changing: ebp {st.r[5]:08x}, want {want:08x}")
    b.restore(); b.call("x86_jit_flush"); word("nsmc").value = word("smc_n").value = 0
    # and a block that patches itself behind the store first: that store drops it while it runs, and it goes on
    at = s.LO + 0x9400; L = at + 17; b.put(at, b"\xB8\1\0\0\0\x89\x1D" + gen.le(at + 1, 4) + b"\x89\x1D" + gen.le(L + 1, 4) + b"\xBD\2\0\0\0\xEB\0" + b"\xF4" * 16); s.snips += 1
    for i in range(6):                                                                 # A: mov eax,i ; mov [A+1],ebx ; mov [L+1],ebx ; L: mov ebp,i
        st = rnd_state(r, at); want = st.r[3]; e = b.translate(at)
        if not e: wrong("a block that patches itself twice is not taken"); break
        st, n = b.enter(e, st, 1000); s.runs += 1; s.insns += n
        if st.eip != L and st.r[5] != want: wrong(f"a block that patches itself behind and further on, run {i}: ebp {st.r[5]:08x}, want {want:08x}")
    b.restore(); word("nsmc").value = word("smc_n").value = 0
    b.resident[0xFFF] = 1; b.call("x86_pager_refold", 0xFFF)
    if b.fold[0xFFF] != 0x80000000: wrong("the last page's entry is not held invalid")
    b.resident[0xFFF] = 0; b.call("x86_pager_refold", 0xFFF); b.call("x86_jit_flush")
    print(f"what the review found: {s.runs - r0} runs, {j.bad - bad0} mismatches, {time.time() - t0:.1f} s")


# ---- loops written out
def _rm(op, reg, base, disp, wide):
    """op reg,[base+disp] with a displacement of 32 bits or of 8."""
    return op + bytes(((0x80 if wide else 0x40) | reg << 3 | base,)) + gen.le(disp, 4 if wide else 1)


def _plain(r):
    """One instruction, or two that go together, that a loop can run a hundred times: EAX, ECX, EDX and EBX are
    the numbers; ESI, EDI and EBP point and stay."""
    d, q, c = r.randrange(4), r.randrange(4), r.randrange(8); d8 = r.randrange(-60, 60) & 0xFF; k = r.randrange(24); rr = lambda op, x, y: op + bytes((0xC0 | x << 3 | y,))
    if k < 5: return rr(bytes((r.choice((0x01, 0x29, 0x31, 0x21, 0x09, 0x39, 0x85)) - (r.random() < .3),)), q, d)
    if k == 5: return rr(b"\x01", q, d) + rr(bytes((r.choice((0x11, 0x19)),)), c & 3, q)                            # the carry stays in the copy
    if k == 6: return bytes((0x83, 0xC0 | r.choice((0, 1, 4, 5, 6, 7)) << 3 | d, r.randrange(256)))
    if k < 9: return rr(bytes((0x0F, r.choice((0xA4, 0xAC)))), q, d) + bytes((r.randrange(1, 32),))
    if k == 9: return bytes((0xC1, 0xC0 | r.choice((4, 5, 7)) << 3 | d, r.randrange(1, 32)))
    if k == 10: return bytes((0xD3, 0xC0 | r.choice((4, 5, 7)) << 3 | d))
    if k == 11: return bytes((r.choice((0x40, 0x48)) + d,))
    if k == 12: return bytes((0xF7, 0xC0 | r.choice((2, 3)) << 3 | d))
    if k == 13: return rr(bytes((0x0F, r.choice((0xB6, 0xBE, 0xB7, 0xAF)))), d, q)
    if k == 14: return bytes((0x8D, 0x44 | d << 3, r.randrange(3) << 6 | q << 3 | (c & 3), d8))
    if k == 15: return rr(bytes((r.choice((0x88, 0x89, 0x87, 0x86)),)), c if 0 else q, d)
    if k == 16: return r.choice((b"\x99", b"\x98", bytes((0x0F, 0xC8 + d))))
    if k < 20: return bytes((r.choice((0x8A, 0x8B, 0x33, 0x02)), 0x46 | d << 3, d8))                                # from [esi+d8]
    if k == 20: return bytes((0x0F, 0xB6, 0xC0 | d << 3 | q, 0x8A, 0x44 | c << 3, d << 3 | 5, 0))                    # movzx d,q8 ; mov c8,[ebp+d]
    if k == 21: return bytes((0x88, 0x47 | c << 3, d8))                                                             # to [edi+d8], the same for all
    skip = b"".join(_plain(r) for _ in range(r.randrange(1, 3))); test = r.choice((rr(b"\x08", c, c), rr(b"\x39", q, d), rr(b"\x85", d, d)))
    return test + bytes((0x70 | r.randrange(16), len(skip))) + skip if len(skip) < 40 else test                     # a jump over some of it


# (opcode, the register's field free, base): what can have the displacement that changes
CHANGES = ((b"\x88", 1, 7), (b"\x88", 1, 7), (b"\x89", 1, 7), (b"\x66\x89", 1, 7), (b"\x8A", 1, 6), (b"\x8B", 1, 6), (b"\x00", 1, 7), (b"\x31", 1, 7), (b"\x33", 1, 6),
           (b"\x0F\xB6", 1, 6), (b"\x8D", 1, 7), (b"\xC6", 0, 7), (b"\x80", 0, 7), (b"\xFE", 0, 7), (b"\xA2", None, None), (b"\xA0", None, None), (b"\x88\x05", None, None))


def part_l(b, a, s, r, t0):
    """The same instructions 16 to 140 times in a row, a displacement apart (roll_make() in x86_jit.c): one copy is
    translated, as a loop, and C lets everybody in, at any copy, for as many as the slice has room for. Each case goes
    from its copy to past the end, in slices of any length, and the reference goes along; what follows the loop reads the
    flags. Then the bytes of a copy change: by the loop's own stores, or by somebody else. And what only looks like such a
    loop, or is two: `kind` below."""
    j = s.j; r0, bad0, i0 = s.runs, j.bad, s.insns; hold, alls = b.hold.value, b.allflags.value; b.hold.value = b.allflags.value = 0
    rolls, ins = b.var("x86_jit_rolls"), b.var("x86_jit_roll_ins"); m0, e0 = rolls.value, ins.value; cases = left = lost = over = 0; at = s.LO; kinds = Counter()
    limit = b.bh.arm_blocks_limit; b.bh.arm_blocks_limit = 20 * limit         # a loop that writes on itself is made anew for every copy
    def go(st, end, what, moves=()):
        """From st to `end`."""
        nonlocal over
        b.lib.bh_seed(0, a.seed); got = exp = st; total = stuck = 0; b.ctl.port_n = b.ctl.in_seq = 0
        while got.eip != end:
            if moves and r.random() < .3: b.evict(*r.choice(moves))
            b.c_pit.value = room = r.choice((1, 3, 17, 60, 333, 2000, 9000, 9000, 9000)) if stuck < 9 else 100000; b.ctl.cut_left = 0
            try:
                e = b.call("x86_jit_indirect_c", got.eip) or b.translate(got.eip); had = b.c_pit.value; room -= b.ctl.cut_left       # --cut: C's own page faults end a run too
                if not e:
                    stuck += 1
                    if stuck < 13: continue
                    if b.var("nsmc").value: over += 1; return True              # an instruction that keeps changing: the interpreter's
                    j.fault(st, "nothing takes it", what); return False
                now, _ = b.enter(e, got, had, room); n = (room - b.c_pit.value - b.ctl.cut_left) & 0xFFFFFFFF
            except (GuestFault, ArmFault) as x: j.fault(st, x or "no such memory, it says", what); return False
            stuck = 0 if n else stuck + 1; total += n; status = OK
            for q in (1,) * n if own else (n,):         # the reference counts a store over its own block twice
                if status == OK: exp, status = b.x86(exp, q)
            if status != OK: j.fault(st, f"it ran {n} instructions at {got.eip:x}, the reference {b.xr.count}: status {status}", what); return False
            s.runs += 1; s.insns += n
            und = j.tainted
            if not j.check(st, exp, now, total, e, 900, what, 0): return False
            if j.tainted != und: return True              # it read a flag that is not defined; and looking for that put the memory back
            got = now
        return True
    while cases < a.n // 6 and not j.full():
        k = r.choice((16, 17, 30, 64, 100, 140)); step = r.choice((1, -1, 2, -2, 4, -4, 80, -80, 320, -320, 1024, 0)); base = {6: 0, 7: 0}; ops = []; own = r.random() < .15
        lo_, room = DATA + 0x400, DATA_N - 0x800 - k * abs(step)
        for _ in range(r.choice((0, 1, 1, 1, 2, 4)) if step else 0):
            op, reg, bs = r.choice(CHANGES); first = lo_ + r.randrange(room) + (k * -step if step < 0 else 0)
            if r.random() < .6: first &= ~3
            if bs is None: ops.append((op, None, None, first, 1)); continue
            if not base[bs]: base[bs] = (first - r.choice((0, 0x3D40, -0x2000, r.randrange(-60, 60)))) & 0xFFFFFFFF
            d = first - base[bs]; small = all(-128 <= d + i * step < 128 for i in range(k))
            if op == b"\xC6" or op == b"\x80": ops.append((op, r.choice((0, 1, 4, 5, 6)) if op == b"\x80" else 0, bs, d, not (small and r.random() < .7), bytes((r.randrange(256),))))
            else: ops.append((op, r.randrange(2) if not reg else r.randrange(4), bs, d, not (small and r.random() < .7)))
        body = [_plain(r) for _ in range(r.randrange(1, 9))]
        if r.random() < .1:                             # flags that only some of the copies set
            base[6] = base[6] or lo_; ops.append((b"\x8A", 1, 6, 0 if not step else -k * step if step < 0 else 0, 1)); body = [bytes((0xD3, 0xC0 | r.choice((4, 5, 7)) << 3 | r.choice((0, 2, 3))))]
            if r.random() < .5: body = [b"\x89\xC8", bytes((0x84, 0xC9, 0x74, 0x01, 0x40 + r.choice((0, 2, 3))))]
        body += ops; r.shuffle(body)
        # sib: a byte that is no displacement goes up with the copies. twin: the copy's first instruction is in it twice.
        # ret: called from a driver that writes a RET over the first byte of a copy, and puts it back (roll_ret).
        # inc: the carry of before the loop goes through it. pair: two loops with a copy in common, and the first stores into the other.
        kind = None if own else r.choice((None,) * 12 + ("sib", "sib", "twin", "twin", "inc", "inc", "pair", "pair", "ret", "ret", "ret"))
        if kind == "sib": k = 16; mod = r.choice((0x04, 0x44))
        if kind == "twin":
            x = next((x for x in body if not isinstance(x, bytes)), None)
            if x: body.remove(x); body = [x] + body + [(x[0], x[1], x[2], x[3] + r.randrange(-16, 17), 1) + x[5:]]; body[0] = x[:4] + (1,) + x[5:]
        if kind == "inc":
            base = {6: lo_ + r.randrange(0x1000), 7: lo_ + 0x4000 + r.randrange(0x1000)}; step = r.choice((1, 4, 80)); x, y = r.randrange(4), r.randrange(4)
            body = [bytes((r.choice((0x40, 0x48)) + r.randrange(4),)), (b"\x8A", x, 6, 0, 1), bytes((0x70 | r.choice((4, 5, 8, 9)), 6)), (b"\x88", y, 7, 0, 1)]
        def copy(i):
            out = b""
            for x in body:
                if isinstance(x, bytes): out += x; continue
                op, reg, bs, d, wide = x[:5]; out += (op + gen.le(d + i * step, 4) if bs is None else _rm(op, reg, bs, d + i * step, wide)) + (x[5] if len(x) > 5 else b"")
            return out
        cases += 1; tail = bytes((0x0F, 0x90 | r.randrange(16), 0xC0 | r.randrange(4), 0x83, 0xD0 | r.randrange(4), 0)) + b"\xF4" * 16
        if own:                                         # add eax,n ; mov [edi+..],cl on the n of the copy twenty before
            body = [_plain(r) for _ in range(r.randrange(1, 4))]; plain = b"".join(body); ln = len(plain) + 9; base = {6: 0, 7: 0x5000}
            copy = lambda i: plain + b"\x83\xC0\x05" + b"\x88\x8F" + gen.le(at + (i - 20) * ln + len(plain) + 2 - 0x5000, 4)
        code = b"".join(copy(i) for i in range(k)); ln = len(copy(0)); at = s.LO + r.randrange(0x1000) if (at + 0x2000 & ~0xFFF) + len(code) > 0x180000 else (at + 0x1000 & ~0xFFF) + r.randrange(0x1000)
        if own: code = b"".join(copy(i) for i in range(k))
        if kind == "sib":                               # mov cl,[eax+..] ; and what it read, into EDX
            copy = lambda i: bytes((0x8A, mod | 1 << 3, 8 * i)) + (b"\x10" if mod & 0x40 else b"") + b"\x01\xCA"; code = b"".join(copy(i) for i in range(k)); ln = len(copy(0))
        if kind == "pair":                              # add eax,n ; mov [edi+..],cl: one of the first loop's goes on an n of the second one's,
            while True:                                 # (nothing else of it may store there: [edi+d8])
                plain = b"".join(_plain(r) for _ in range(r.randrange(1, 4)))
                if not any(plain[q] == 0x88 and plain[q + 1] & 0xC7 == 0x47 for q in range(len(plain) - 1)): break
            ln = len(plain) + 9; k2 = 4400 // ln        # 4 KB on: not in the reference's own block
            step = r.choice((0x4000, 0x6000)); s2 = r.choice((4, 80, -80)); ds = [i * step for i in range(k)] + [(k - 1) * step + (i + 1) * s2 for i in range(k2 + 30)]
            code = b"".join(plain + b"\x83\xC0\x05\x88\x8F" + gen.le(d, 4) for d in ds)
        b.call("x86_jit_flush"); b.restore(); b.put(at, code + tail); end = at + len(code) + 6; pages = (at >> 12, end + 48 >> 12)
        start = None
        if kind == "ret":                               # the driver, on pages of its own; now and then a second RET, or another instruction
            start = drv = (end + 0x1FFF & ~0xFFF) + r.randrange(0x800); end_ = b""; b.put(at + len(code), b"\xC3" + tail)
            ALUS = b"\x01\x09\x21\x29\x31\x39"            # each as long as the others
            for _ in range(30):
                ms = [(at + r.randrange(k + (r.random() < .1)) * ln, 0xC3) for _ in range(1 + (r.random() < .1))]
                if r.random() < .1 and code[0] in ALUS: ms.append((at + r.randrange(k) * ln, r.choice(ALUS)))
                ms = [m for q, m in enumerate(ms) if m[0] < at + len(code) and m[0] not in [x[0] for x in ms[:q]]]; i = r.choice((0, 0, r.randrange(k)))
                for m, v in ms: end_ += b"\xC6\x05" + gen.le(m, 4) + bytes((v,)); assert drv + len(end_) < 0x1000000
                end_ += b"\xE8" + gen.le(at + i * ln - (drv + len(end_) + 5), 4) + bytes((0x0F, 0x90 | r.randrange(16), 0xC0 | r.randrange(4)))
                for m, v in ms: end_ += b"\xC6\x05" + gen.le(m, 4) + code[m - at:m - at + 1]
            b.put(drv, end_ + b"\xF4" * 16)
        what = f"written out: {k} copies of {ln} bytes, {step:+d} each" + (", which write on themselves" if own else f", {kind}" if kind else ""); n0 = rolls.value; kinds[kind] += 1
        b.put(end + 32, b"\x39\xD8\xFF\xE2" + b"\xF4" * 16)                           # cmp eax,ebx ; jmp edx: its flags are pending when the loop starts
        for turn in range(5):
            i = r.choice((0, 1, r.randrange(k), r.randrange(k), k - 1)) if not own else r.randrange(20, k) if k > 21 and turn < 2 else 0
            st = rnd_state(r, at + i * ln); st.fl &= ~DF; st.r[5] = DATA + 0x8000 + 4 * r.randrange(0x4000)
            for q in (6, 7): st.r[q] = base[q] or (DATA + 0x8000 + r.randrange(0x10000) & ~3)
            if kind == "sib": st.r[0:4] = [DATA + 0x8000] + [r.randrange(0x4000) for _ in range(3)]
            if kind == "pair":                          # both loops first, and nothing hit; then from the first one
                st.r[7] = DATA + 0x8000
                if turn < 2: st.eip = at + (2, k + 3)[turn ^ (cases & 1)] * ln
                else: i = r.randrange(3); q = i + r.randrange(2); st.eip = at + i * ln; st.r[7] = at + r.randrange(max(k, q + k2 + 2), k + k2 + 30) * ln + len(plain) + 2 - ds[q]
            elif not own and r.random() < .35: st.eip = end + 32; st.r[2] = at + i * ln
            if r.random() < .2: cold(b)
            if start: st.eip = start
            ok = go(st, start + len(end_) if start else end, f"{what}, from copy {i} (turn {turn})", [(p, p + 1) for p in range(pages[0], pages[1] + 1)] if own or r.random() < .2 else ())
            if not ok: b.restore(); break
            if start: b.call("x86_jit_flush")            # it may have given up half-way
            if not own and kind != "pair": b.restore()
            elif b.lib.bh_checkpoint() != 0xFFFFFFFF: b.restore()
            if turn == 3 and rolls.value != n0 and not own and not kind and body and isinstance(body[0], bytes) and body[0][0] == 0x83:         # an immediate changes, by the interpreter's hand
                lin = at + (k // 2) * ln + 2; b.call("x86_jit_wrote", lin, 16); b.put(lin, bytes((b.prist[lin] ^ 0x15,))); b.call("x86_jit_settle"); lost += 1
                if b.var("nroll").value: j.bad += 1; print(f"{what}: a copy changed and the loop is still there")
        left += rolls.value == n0
    # C empties the cache to make room for a loop, puts it where the jump that asked for it was, and this slice has no room for a copy
    word = lambda q: C.c_uint32.from_address(b.host(b.sym[q])).value; at = s.LO + 0x9000; first = at + 7; f = s.LO + 0x10000; fl0 = b.var("x86_jit_flushes").value
    b.call("x86_jit_flush"); b.restore(); b.put(at, b"\x01\xD8\xE9" + bytes(4) + b"".join(b"\x8A\x86" + gen.le(i, 4) + b"\x04\x05\x34\x03\x88\x87" + gen.le(i, 4) for i in range(30)) + b"\xF4" * 16); e = b.translate(at)
    while (room := word("code_end") - word("cp")) >= 256 + 4 * 128 and f < at + 0x20000: b.put(f, b"\x01\x83\0\0\x20\0" * (24 if room > 4000 else 1) + b"\xEB\0\xF4"); b.translate(f); f += 160
    hots = (C.c_uint8 * 2048).from_address(b.host(b.sym["hots"])); C.memset(hots, 48, 2048); hots[(first ^ first >> 10) & 2047] = 48 + 7          # its eighth time; 48 is HOT0 with heat at 1,
    C.c_uint32.from_address(b.host(b.sym["heat"])).value = 1          # which the slices before may have left higher
    st = rnd_state(r, at); st.r[3] = 0x1000; b.c_pit.value = 5; now, n = b.enter(e, st, 5)
    if (n, now.eip) != (2, first) or b.var("x86_jit_flushes").value == fl0: j.bad += 1; print(f"the jump whose stub went with the cache: {n} instructions, on to {now.eip:x} and not {first:x}")
    b.hold.value, b.allflags.value = hold, alls; b.bh.arm_blocks_limit = limit; b.call("x86_jit_flush"); b.restore()
    print(f"written-out loops: {cases} ({left} not made one), {s.runs - r0} runs, {s.insns - i0} instructions; {rolls.value - m0} made, entered {ins.value - e0} times, {lost} changed by others, {over} given up after changing twice; {', '.join(f'{v} {q}' for q, v in sorted(kinds.items(), key=str) if q)}; {j.bad - bad0} mismatches, {time.time() - t0:.1f} s")


def t_forms(b, a):
    b.lib.bh_x86_keep_clean(1)
    r = random.Random(a.seed); fill(b, a.seed); s = Snips(b, a, r); j = s.j; b.seed(a.seed); t0 = time.time()
    b.allflags.value = 1; refused = []; bad_forms = Counter(); names = [n for n in gen.FORMS if not a.match or a.match in n]
    # Two random pointers can add up to an address of the code itself. The reference counts an instruction that
    # writes over its own block twice (it starts it again): such a state is thrown away. Part p is about those.
    b.code_page[s.LO >> 12:s.HI >> 12] = 1; b.bh.stop_code_writes = 1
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
    if "w" in a.parts and not a.match: part_w(b, a, s, r, t0)
    if "s" in a.parts and not a.match: part_s(b, a, s, r, t0)
    if "r" in a.parts and not a.match: part_r(b, a, s, r, t0)
    b.bh.stop_code_writes = 0
    if "p" in a.parts and not a.match: part_p(b, a, s, r, t0)
    if "l" in a.parts and not a.match: part_l(b, a, s, r, t0)
    print(f"total: {s.snips} snippets, {s.runs} runs, {s.insns} guest instructions, {j.bad} MISMATCHES, {j.masked} differed only in undefined flags, "
          f"{j.tainted} read one, {s.bad_states} states thrown away, {s.host / 1024:.0f} KB of ARM code made, {s.wraps} address wraps, {time.time() - t0:.1f} s")
    if j.kinds:
        print("mismatches by kind:"); [print(f"  {v:5d}  {k}") for k, v in j.kinds.most_common(40)]
    return j.bad


# ---------------------------------------------------------------- loops written out, in a program
def t_rolls(b, a):
    """The stretches unrolled.py finds in a program: which of them the translator makes a roll of, entered at the
    fourth copy. The start of an instruction is looked for: the first byte from which it does."""
    import unrolled
    b.hold.value = b.allflags.value = 0; made = b.var("x86_jit_rolls"); word = lambda i: C.c_uint32.from_address(b.host(b.sym["roll"] + 4 * i)).value
    for path in a.program:
        data = Path(path).read_bytes(); took = size = 0; st = unrolled.stretches(data)
        for s, e, p in st:
            at = 0x110000 | s & 0xFFF; b.call("x86_jit_flush"); b0 = b.var("x86_jit_bytes").value; b.put(at, data[s:s + min(e - s + 64, 0x40000)]); said = "NOT TAKEN"
            for o in range(p):
                r0 = made.value; b.c_pit.value = 1000000; b.translate(at + 3 * p + o)
                if made.value != r0:
                    lo, hi, _, step, li, _ = (word(i) for i in range(6)); ln, ins = li & 0xFFFF, li >> 16; took += 1; size += hi + ln - lo
                    said = f"{(hi - lo) // ln + 1:4d} copies of {ln:3d} bytes, {ins:2d} instructions, {step - (step >> 31 << 32):+d} each: {b.var('x86_jit_bytes').value - b0} bytes of ARM code"; break
                b.call("x86_jit_flush"); b0 = b.var("x86_jit_bytes").value
            print(f"  {s:07x}  {(e - s) // p:4d} x {p:2d}: {said}"); a.v and print("\n".join(b.dis_guest(at + 3 * p + o, count=p // 2).split("\n")[:14]))
        print(f"{Path(path).name}: {took} of {len(st)} taken, {size} bytes of the program")
    return 0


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
    """The toy translator is right: 0 mismatches. With a bug: caught every time. The same for --strict.
    A toy that does not build or start is a failure of the test, never a bug caught."""
    import multiprocessing as mp
    bad = 0
    for kind, strict, want, name in ((1, False, False, "as it should be"), (2, False, True, "with a bug"), (1, True, False, "as it should be, --strict"), (3, True, True, "that forgets the I-cache, --strict")):
        p = mp.get_context("fork").Process(target=lambda: sys.exit(3 if _self(kind, a, strict) else 0)); p.start(); p.join()
        ok = p.exitcode == (3 if want else 0); bad += not ok
        print(f"self-test, toy translator {name}: { {0: 'no mismatch', 3: 'found mismatches'}.get(p.exitcode, f'DID NOT RUN (exit {p.exitcode})')} -> {'OK' if ok else 'WRONG'}")
    return bad


def _self(kind, a, strict):
    b = Bench(standin=kind, stride=a.stride or 8192, strict=strict); fill(b, 1); r = random.Random(1); a.max_bad = 1; j = Judge(b, a); b.seed(1)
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
    c.add_argument("--cut", type=int, default=0, metavar="N", help="one page fault in N ends the run, as when the sound is due (x86_run_cut)")
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sp = ap.add_subparsers(dest="cmd", required=True)
    sp.add_parser("self", parents=[c])
    p = sp.add_parser("blocks", parents=[c]); p.add_argument("prefix", nargs="+"); p.add_argument("-n", type=int, default=1500)
    p.add_argument("-k", type=int, default=8); p.add_argument("--top", type=int, default=40); p.add_argument("--only", type=H)
    p.add_argument("--first", action="store_true", help="one mismatch per block is enough")
    p = sp.add_parser("forms", parents=[c]); p.add_argument("-n", type=int, default=6000, help="random sequences")
    p.add_argument("-k", type=int, default=8, help="states each"); p.add_argument("--reps", type=int, default=9, help="variants of each form")
    p.add_argument("--parts", default="abcvwsrpl", help="l: loops written out, a: each form alone, b: conditions, c: sequences, v: pixel stores, w: addresses past 16 MB, s: what a review found, r: rep movs/stos and the pager, p: code and data in one page"); p.add_argument("--match", help="only forms with this in the name")
    p.add_argument("--first", action="store_true", help="one mismatch per snippet is enough")
    p = sp.add_parser("frame", parents=[c]); p.add_argument("snap", nargs="+", help="NAME for NAME.snap in the scratch folder, or a file"); p.add_argument("-n", type=float, default=3, help="million guest instructions measured")
    p.add_argument("--warm", type=float, default=1, help="... played and checked before that"); p.add_argument("--skip", type=float, default=0, help="... and before that by the reference alone")
    p.add_argument("--slice", type=int, default=10000, help="pit_counter at the start of a slice"); p.add_argument("--tick", type=int, default=60000, help="guest instructions per tick of the game's clock")
    p.add_argument("--pool", type=int, default=0, help="pages in memory at a time, as with the real pager: they come and go, in other frames (a test, not for the counts)")
    p.add_argument("--tick-at", type=H, help="the address of that clock (found by itself)"); p.add_argument("--look", type=int, default=64, help="instructions a wrong dead flag is followed for")
    p.add_argument("--top", type=int, default=15); p.add_argument("--picture", action="store_true", help="NAME.png in the scratch folder: the screen at the end"); p.add_argument("--wall", type=float, default=50, help="seconds each part may take")
    p.add_argument("--list", type=int, default=0, help="the ARM code of the N costliest blocks and thunks"); p.add_argument("--brief", action="store_true", help="one line, for `sweep`")
    p = sp.add_parser("sweep", parents=[c]); p.add_argument("snap", nargs="+"); p.add_argument("--kb", type=int, nargs="+", default=[48, 64]); p.add_argument("--hot", nargs="+", default=["-"], help="WRAP,LINK,FORGET (x86_jit.h); - = as they are")
    p.add_argument("-n", type=float, default=2); p.add_argument("--warm", type=float, default=1.5); p.add_argument("--slice", type=int, default=10000)
    p = sp.add_parser("rolls", parents=[c]); p.add_argument("program", nargs="+")
    p = sp.add_parser("one", parents=[c]); p.add_argument("--at", type=H, default=0x110000); p.add_argument("--code", required=True)
    p.add_argument("--regs", default="1 2 3 200000 3e4000 3e4010 200100 200200"); p.add_argument("--fl", default="202")
    p.add_argument("--allflags", type=int, default=1); p.add_argument("--vga", default="0", help="1, or FIRST+DISTANCE/ORDER: the flat card, as reports print it")
    p.add_argument("--times", type=int, default=3, help="runs through the same translation (the first may patch it)")
    a = ap.parse_args()
    if a.cmd == "self": sys.exit(t_self(a))
    if a.cmd == "frame": sys.exit(t_frame(a))
    if a.cmd == "sweep": import frame; frame.sweep(a); return
    b = Bench(a.standin, a.cache or 128, a.stride or 8192, strict=a.strict, extra=a.cflags.split(), opt=a.opt); b.ctl.cut = a.cut
    sys.exit(1 if {"blocks": t_blocks, "forms": t_forms, "one": t_one, "rolls": t_rolls}[a.cmd](b, a) else 0)


if __name__ == "__main__":
    main()
