"""bench.py frame -- a real game in play, on the translator as the console runs it.

A snapshot of the whole machine in the middle of a game (snap.py, from QEMU) goes
on under two engines: the reference (Unicorn x86-32) and the real translator with
its links, thunks, hot counters and cache, reached through x86_jit_wrap as the
interpreter's dispatch does. What the translator leaves to the interpreter the
reference plays, and at every exit of translated code registers, flags, memory,
video card and ports are compared (bench_play.h).

What is played besides the CPU: the DOS reads of the files the game has open, a
Mode Y VGA, and the clock's tick -- the dword the game waits on is found by itself
and goes up by one every --tick guest instructions. No interrupts: the sound and
timer handlers do not run. Everything printed is a COUNT; nothing here is time.
"""
import bisect, ctypes as C, re, struct, sys, time, zlib
from collections import Counter
from pathlib import Path
import numpy as np
from benchlib import *
import benchlib as bl
import snap

U32, U64 = C.c_uint32, C.c_uint64
WHERE = ("blocks", "thunks", "x86_jit_mem and its C", "link / ret", "translate", "port / rep", "flags (x86_jit_mat)", "div", "ways in and out", "x86_jit_wrote")
W_MEM, W_LINK, W_XLATE, W_PORT, W_FLAGS, W_DIV, W_INOUT, W_WROTE = range(2, 10)
DOORS = {"x86_jit_mem": W_MEM, "x86_jit_memf": W_MEM, "x86_jit_link": W_LINK, "x86_jit_ret": W_LINK, "x86_jit_ret_miss": W_LINK, "x86_jit_translate": W_XLATE, "x86_jit_port": W_PORT,
         "x86_jit_rep": W_PORT, "x86_jit_mat": W_FLAGS, "x86_jit_div": W_DIV, "x86_jit_wrap": W_INOUT, "x86_jit_enter": W_INOUT, "x86_jit_stop": W_INOUT,
         "x86_jit_budget": W_INOUT, "x86_jit_wrote": W_WROTE}
BENCH_OWN = ("bench_call", "bench_enter", "bench_wrap", "x86_interp_new_eip", "bench_interp", "x86_interp_mem_fault", "bench_out", "bench_stop")
WRAPPED = [*range(0x70, 0x80), 0xC2, 0xC3, 0xE2, 0xE3, 0xE8, 0xE9, 0xEB]        # arm() in x86_jit.c
DONE, DIFF, FLAGS_, ARM, REF, INT, WRAP = range(7)                               # bench_play.h
WHY = {DIFF: "the two sides differ", FLAGS_: "a wrong flag that the code after it reads", ARM: "the ARM side stopped", REF: "the reference stopped",
       WRAP: "it left in a way of its own"}
KIND = ("the interpreter is at a jump with no translation", "translated code went on to where there is none (yet)", "the slice was over", "AN INSTRUCTION THAT IS NOT TAKEN",
        "a stack or segments that are not for translated code", "another page of code has its place among the watched")
CAUSE = ((0, "(a) the interpreter reached a jump with no translation (below the threshold)"), (1, "(a) translated code went on to code with no translation (below the threshold)"),
         (3, "(b) an instruction the translator does not take"), (2, "(c) the slice was over, or nearly"), (4, "(d) ESP not a multiple of 4, or segments that are not flat"),
         (5, "(d) its page cannot be watched: another page of code has the place (X86_JIT_WPAGES)"))
SLOW = ("aperture load", "aperture store", "watched page load", "watched page store", "flash load", "flash store", "not resident", "over a page's end, or unaligned", "?")


class Play(C.Structure):
    _fields_ = [(n, U32) for n in "a_wrap a_call a_stop f_wrote wpage ctl ports end dtcm_end cpu o_regs o_eip o_eflags o_pf o_pit o_code_k o_vfast o_latch o_spwrap".split()] + [
        ("o_base", U32 * 4)] + [(n, U32) for n in "gdt slice look rec2 off f_tick wpages a_stopped a_xlate pit".split()] + [("at", Run), ("want", Run), ("got", Run)] + [
        (n, U32) for n in "n diff why key kind zero window".split()] + [(n, U64) for n in "win jit interp runs refused looks undecided changed wrote".split()]


class Icache(C.Structure):
    _fields_ = [("tag", U32 * 512), ("miss", U64), ("lines", U64)]


class Slow(C.Structure):
    _fields_ = [(n, U32) for n in "eip_len off kind lo hi lin".split()] + [("regs", U32 * 8), ("n", U64)]


class Mat(C.Structure):
    _fields_ = [("eip_len", U32), ("off", U32), ("n", U64)]


class Cost(C.Structure):
    _fields_ = [(n, U32) for n in "thunk id len bytes".split()] + [("insns", U64), ("times", U64)]


class StopAt(C.Structure):
    _fields_ = [("eip", U32), ("kind", U32), ("n", U64), ("insns", U64)]


class Dos:
    """The DOS and DPMI calls of a game in play: seeks and reads of its data file."""

    def __init__(self, img):
        self.name, self.data = snap.data_file(img); self.pos = Counter(); self.reads = self.bytes = 0; self.seen = Counter()

    def call(self, b, p, num):
        """Does it; None, or what it is that is not played."""
        r = p.at.regs; ah, ax = r[0] >> 8 & 0xFF, r[0] & 0xFFFF; h = r[3] & 0xFFFF; cf = 0; self.seen[f"{num:02X}h/{ax if num == 0x31 else ah:02X}h"] += 1
        lo = lambda i, v: r.__setitem__(i, (r[i] & 0xFFFF0000) | (v & 0xFFFF))
        if num == 0x21 and ah == 0x42:
            off = (r[1] & 0xFFFF) << 16 | (r[2] & 0xFFFF); off -= (off & 0x80000000) << 1
            self.pos[h] = max(0, off + (0, self.pos[h], len(self.data))[ax & 3]) if ax & 3 < 3 else 0
            lo(0, self.pos[h]); lo(2, self.pos[h] >> 16)
        elif num == 0x21 and ah == 0x3F:
            d = self.data[self.pos[h]:self.pos[h] + r[1]]; self.pos[h] += len(d); self.reads += 1; self.bytes += len(d)
            if b.lib.bh_play_poke(C.byref(p), r[2], d, len(d)): return f"a read to {r[2]:08x}, which is not memory"
            r[0] = len(d)
        elif num == 0x31 and ax in (0x600, 0x601): pass
        elif num == 0x33: r[1] = r[2] = 0; r[3] = 0
        else: return f"INT {num:02X}h with AX={ax:04X}"
        p.at.eflags = (p.at.eflags & ~CF) | cf; p.at.eip += 2
        return None


def define(name, default):
    m = re.search(rf"define {name}\s+(\d+)", (bl.ROOT / "x86_jit.h").read_text()); return int(m[1]) if m else default


def bench(name, a):
    """(the bench with the snapshot loaded, head, ram, Play)"""
    f = Path(name) if name.endswith(".snap") else bl.build_dir() / f"{name}.snap"
    if not f.exists(): sys.exit(f"bench: there is no {f}; `python snap.py IMAGE {f.with_suffix('')} --at 200` makes one (needs QEMU)")
    head, ram = snap.load(f)
    b = Bench(a.standin, a.cache or 48, a.stride or 4104, npages=len(ram) >> 12, strict=a.strict, extra=a.cflags.split(), opt=a.opt, modey=True)
    L, S, O = b.lib, b.sym, b.off; p = Play(); mine = [C.sizeof(t) for t in (bl.Bh, Play, Slow, StopAt, Mat, Cost, bl.Ctl)]
    if list((U32 * 7).in_dll(L, "bh_play_sizes")) != mine: sys.exit(f"bench: frame.py and bench_play.h do not agree on their structures: {mine}")
    p.o_base[:] = [O[f"SEG_{s}_BASE"] for s in ("ES", "CS", "SS", "DS")]
    for k, v in dict(a_wrap=S["bench_wrap"], a_call=b.a_call, a_stop=b.a_stop, f_wrote=S["x86_jit_wrote"], wpage=S["x86_jit_wpage"], ctl=S["bench_ctl"], ports=S["bench_ports"],
                     end=S["end"], dtcm_end=S["bench_dtcm_end"], cpu=b.cpu_addr, o_regs=O["CPU_REGS"], o_eip=O["CPU_EIP"], o_eflags=O["CPU_EFLAGS"], o_pf=O["CPU_PF_SRC"],
                     o_pit=O["CPU_PIT_COUNTER"], o_code_k=O["CPU_CODE_K"], o_vfast=O["CPU_VGA_FAST"], o_latch=O["CPU_VGA_LATCH"], o_spwrap=O["CPU_SP_WRAP"],
                     gdt=int(head["tables"]["GDT"][0], 16), slice=a.slice, look=a.look, rec2=b.call("x86_mode_table", 1, 1), f_tick=S.get("x86_jit_tick", 0), wpages=define("X86_JIT_WPAGES", 0), a_stopped=S["x86_jit_stop"] & ~1, a_xlate=S["x86_jit_translate"] & ~1).items(): setattr(p, k, v)
    b.bh.a_flushes = S["x86_jit_flushes"]; b.hold.value = b.allflags.value = 0; b.bh.arm_blocks_limit = 4000000
    (C.c_uint8 * 256).in_dll(L, "bh_wrapped")[:] = [int(i in WRAPPED) for i in range(256)]
    door, kind = ((C.c_uint8 * 65536).in_dll(L, n) for n in ("bh_door", "bh_kind")); glue = re.findall(r"^FN (\w+)", (bl.ROOT / "x86_jit_glue.S").read_text(), re.M)
    for n in set(glue) - set(DOORS): print(f"note: {n} (x86_jit_glue.S) is new to this test: counted under \"{WHERE[W_INOUT]}\"")
    for n in {*glue, *DOORS} & set(S): door[S[n] - 0x24000000 >> 1] = 1 + DOORS.get(n, W_INOUT)
    mock = set(re.findall(r"^(?:static )?(?:uint32_t|uint8_t \*|void|int) ?(\w+)\(", (bl.HERE / "bench_main.c").read_text(), re.M))
    ends = [x for x, _ in b.by_addr] + [S["end"]]
    for i, (x, n) in enumerate(b.by_addr):
        if not 0x24000000 <= x < 0x24000000 + 131072: continue
        k = 2 if n in BENCH_OWN else 1 if n.split(".")[0] in mock else 0
        for h in range(x - 0x24000000 >> 1, min(65536, ends[i + 1] - 0x24000000 >> 1)): kind[h] = k
    b.a_code = S.get("jit_code") or S.get("code_base"); heads = 2 * define("X86_JIT_NHEAD", 256); b.a_blk = S["jit_find"] + heads if "jit_find" in S else b.var("blk").value if "blk" in S else 0      # x86_jit.c: u16 head[], blk[]
    b.nblk_max = (b.by_addr[bisect.bisect_left(b.by_addr, (S["jit_find"], "jit_find")) + 1][0] - S["jit_find"] - heads) // 12 if "jit_find" in S else 0
    if "cp" in S and b.a_code:                              # nothing is translated yet: what the cache starts with
        x, end = U32.from_address(b.host(b.a_code)).value, b.var("cp").value; b.bh.far_end = end
        while x < end and b.axi[x - 0x24000000:x - 0x24000000 + 4].tobytes() == b"\xdf\xf8\x00\xf0": x += 8     # LDR.W pc,[pc] and its word
        b.bh.far_ret = x
    if b.a_code and b.a_blk and "x86_jit_slow_lin" in S: b.bh.a_slow_lin, b.bh.a_slow_k, b.bh.a_blk, b.bh.a_nblk, b.bh.a_code = S["x86_jit_slow_lin"], S["x86_jit_slow_k"], b.a_blk, S["nblk"], b.a_code
    b.bh.a_flush = S["x86_jit_flush"] & ~1; b.bh.o_pit, b.bh.o_fs, b.bh.o_eflags = O["CPU_PIT_COUNTER"], O.get("CPU_JIT_FS", 0xFFFF), O["CPU_EFLAGS"]
    if re.search(r"struct \{ uint8_t size, rt, rm; uint16_t at; \} thunk\[", (bl.ROOT / "x86_jit.c").read_text()): b.bh.a_thunk, b.bh.a_nthunk = S["thunk"], S["nthunk"]
    reset(b, head, ram, p)
    return b, head, ram, p


def reset(b, head, ram, p):
    L = b.lib; H = lambda x: int(x, 16); g = head["segs"]; R = head["regs"]
    b.prist[:] = 0; b.prist[:len(ram)] = np.frombuffer(ram, np.uint8); L.bh_load(0, b.npages); L.bh_clean(); L.bh_x86_keep_clean(0); L.bh_x86_flush()
    if L.bh_x86_segs(H(head["tables"]["GDT"][0]), H(head["tables"]["GDT"][1]), H(g["CS"][0]), H(g["DS"][0]), H(g["ES"][0]), H(g["SS"][0])): sys.exit("bench: the snapshot's segments do not load")
    for i in (0, 4, 5): (C.c_uint8 * 0x40000).from_address(L.bh_ptr(4 if i == 0 else 5))[:] = bytes(0x40000)
    b.axi[FRAMES - 0x24000000 + bl.NFRAMES * b.stride + 0x10000:][:0x40000] = 0
    b.flat_state(); b.arm_vga(1); v = b.bh.v; v.seq_i, v.mask, v.gc_i, v.wmode, v.crtc_i, v.start, v.flips = 2, 15, 5, 0, 12, 0, 0; b.bh.latch = 0; b.bh.vfast[:] = [0] * 5
    b.seed(1); p.at.regs[:] = [R[n] for n in RN]; p.at.eip, p.at.eflags = R["eip"], R["efl"]
    p.pit = p.jit = p.interp = p.runs = p.refused = p.looks = p.undecided = p.changed = p.wrote = p.zero = p.win = p.key = p.kind = 0


class Game:
    """Plays: the ticks, the DOS calls, the failures."""

    def __init__(self, b, head, ram, p, a):
        self.b, self.p, self.a, self.pp = b, p, a, C.byref(p); self.dos = Dos(bl.qemu_dir() / head["img"]); self.tick = None; self.ticks = 0; self.bad = 0
        self.play = b.lib.bh_play; self.play.argtypes = [C.c_void_p, U64]; self.next = 0; self.stopped = None; self.t0 = time.time()

    def done(self): return self.p.jit + self.p.interp

    def run(self, n, wall=1e9):
        """n guest instructions more; False: it cannot go on."""
        p, b = self.p, self.b; end = self.done() + n; t0 = time.time()
        while self.done() < end:
            if time.time() - t0 > wall: self.stopped = f"{wall:.0f} s are over"; return False
            if self.tick is not None and self.done() >= self.next:
                self.next += self.a.tick; self.ticks += 1; v = int.from_bytes(b.gmem[self.tick:self.tick + 4].tobytes(), "little") + 1
                b.lib.bh_play_poke(self.pp, self.tick, (v & 0xFFFFFFFF).to_bytes(4, "little"), 4)
            left = min(end, self.next if self.tick is not None else end) - self.done()
            why = self.play(self.pp, max(1, left))
            if why == DONE: continue
            if why == INT:
                m = b.gmem; e = p.at.eip
                what = self.dos.call(b, p, int(m[e + 1])) if m[e] == 0xCD else f"`{b.insn(e).text}`"
                if what: self.stopped = f"{what} at {e:08x} is not played here"; return False
                continue
            if not self.failed(why): return False
        return True

    def failed(self, why):
        """Finds the block that went wrong, tells, and goes on with the reference's result."""
        p, b, a = self.p, self.b, self.a; L = b.lib; self.bad += 1; n, diff, at = p.n, p.diff, St(p.at.regs[:], p.at.eip, p.at.eflags); again = L.bh_play_again; count = b.bh.arm_count; b.bh.arm_count = 0
        kind = ", ".join(t for i, t in enumerate(("eip", "registers", "flags", "memory", "card", "ports", "a store past the end of a frame", "strict", "latch")) if diff >> i & 1)
        print(f"\n===== FAILURE {self.bad} after {self.done()} guest instructions: {WHY.get(why, why)}" + (f" ({flags_str(diff)})" if why == FLAGS_ else f" ({kind})" if diff else ""))
        if why == REF: print(f"  reference: status {p.want.status}, Unicorn {p.want.uc_err}, at {p.want.bad_eip:08x} `{(b.insn(p.want.bad_eip) or type('q', (), {'text': '??'})).text}`, address {p.want.bad_addr:08x}")
        if why == ARM: print("  " + str(ArmFault(b, "running translated code")))
        if why == REF and p.want.status and not n: self.stopped = "the reference cannot go on"; return False
        if p.kind != 0 and why == REF and p.want.count == n and p.off: self.stopped = "the reference cannot go on"; return False
        lo, hi = 0, max(p.pit, 33)                                          # budgets: equal with lo, not with hi
        if again(self.pp, hi) == 0: print("  the same run from the same state is right the second time")
        else:
            for t, x in (("reference ", p.want), ("translated", p.got)): print(f"  {t}: " + St(x.regs[:], x.eip, x.eflags).line())
            while hi - lo > 1:
                mid = (lo + hi) // 2
                if again(self.pp, mid): hi = mid
                else: lo = mid
            again(self.pp, lo); good = p.n; L.bh_play_accept(self.pp); s = St(p.at.regs[:], p.at.eip, p.at.eflags)
            print(f"  right for {good} instructions from {at.eip:08x}; then the block at {s.eip:08x} (budget {hi} shows it)")
            b.hold.value = 1; j = self.a.judge(b, a); j.max = 10; b.ctl.in_seq = L.bh_in_seq(); entry = 0
            try: entry = b.translate(s.eip); nb = 600; self.one(j, s, entry, nb)
            except ArmFault as e: print("  translating it: " + str(e))
            b.hold.value = 0
            if not j.bad:
                print("  by itself, from the same state, that block is right: it takes the links or the thunks of the run")
                print("  guest code there:\n" + b.dis_guest(s.eip, count=28)); print("  in  : " + s.line())
                if entry: print("  ARM code:\n" + b.dis_arm(entry, 400))
            p.want = p.at
        L.bh_restore(3); b.call("x86_jit_flush"); L.bh_play_over(self.pp, 1 if self.bad < 1 else 64); b.call("x86_jit_flush"); b.bh.arm_count = count; sys.stdout.flush()
        if self.bad >= a.max_bad: self.stopped = "enough failures"; return False
        return True

    def one(self, j, s, entry, nb):
        """The block by itself from s, with the reports of the other tests."""
        b = self.b; got, n = b.enter(entry, s); b.lib.bh_restore(1); exp, status = b.x86(s, n)
        j.check(s, exp, got, n, entry, nb, "the block by itself")


def find_tick(g, b):
    """The dword the game waits on: what `mov eax,[x] ; ret` or `cmp dword [x],n` reads, when nothing but waiting is left."""
    g.p.off = 1; ok = g.run(4_000_000, 20); g.p.off = 0; n = b.bh.trace_i; tr = b.trace; c = Counter()
    if not ok and g.stopped and "is not played" in g.stopped: print("  while looking for the clock: " + g.stopped)
    for i in range(1, min(n, 60000)):
        e = int(tr[(n - i) & 65535])
        if e >= len(b.gmem) - 16: continue
        if b.gmem[e] == 0xA1 and b.gmem[e + 5] == 0xC3: c[int.from_bytes(b.gmem[e + 1:e + 5].tobytes(), "little")] += 1
        elif b.gmem[e] == 0x83 and b.gmem[e + 1] == 0x3D: c[int.from_bytes(b.gmem[e + 2:e + 6].tobytes(), "little")] += 1       # Dark Forces: cmp dword [x],2
    return c.most_common(1)[0][0] if c else None


def picture(b, f, data):
    """What is on the screen (320 x 200 of the card at the CRTC's start), with the first palette of Doom's WAD."""
    st = b.bh.v.start; card = np.ctypeslib.as_array((C.c_uint8 * 0x40000).from_address(b.lib.bh_ptr(4))); i = (st + np.arange(16000)) & 0xFFFF
    px = card.reshape(65536, 4)[i].reshape(200, 320); pal = snap.playpal(data) or bytes(v for i in range(256) for v in (i, i, i))
    chunk = lambda t, d: struct.pack(">I", len(d)) + t + d + struct.pack(">I", zlib.crc32(t + d))
    Path(f).write_bytes(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", 320, 200, 8, 3, 0, 0, 0)) + chunk(b"PLTE", pal) + chunk(b"IDAT", zlib.compress(b"".join(b"\0" + r.tobytes() for r in px))) + chunk(b"IEND", b""))


def run(name, a):
    b, head, ram, p = bench(name, a); L = b.lib; g = Game(b, head, ram, p, a); M = 1e6
    if a.tick_at is None:
        t = find_tick(g, b); reset(b, head, ram, p); g = Game(b, head, ram, p, a)
        if t is None: print(f"{name}: the game's clock was not found: no ticks")
        g.tick = t
    else: g.tick = a.tick_at
    v = lambda n: b.var("x86_jit_" + n).value; names = ("total", "flushes", "drops", "slow_n"); p.window = 100000
    ok = True
    b.ctl.cut = a.cut
    if a.pool: b.ctl.pool = a.pool; b.call("bench_reset", 0)            # nothing is in memory yet; the reference does not need it to be
    if a.skip: p.off = 1; ok = g.run(int(a.skip * M)); p.off = 0
    ok = ok and g.run(int(a.warm * M), a.wall)
    c0 = {n: v(n) for n in names}; j0, i0, r0, w0, t0, f0, l0 = p.jit, p.interp, p.runs, p.wrote, g.ticks, b.bh.v.flips, L.bh_count_reset()
    U32.in_dll(L, "bh_lines_n").value = 0; p.win = 0; stops = (StopAt * 32768).in_dll(L, "bh_stops"); C.memset(stops, 0, C.sizeof(stops)); p.kind = 0; b.bh.arm_count = 1
    ok = ok and g.run(int(a.n * M), a.wall); b.bh.arm_count = 0
    jit, interp = p.jit - j0, p.interp - i0; tot = jit + interp; c = {n: v(n) - c0[n] for n in names}
    full = L.bh_diff_all(0); wh = np.ctypeslib.as_array((U64 * 30).in_dll(L, "bh_where")).reshape(10, 3).astype(float); mine, mock = wh[:, 0], wh[:, 1]
    if a.brief:
        if g.stopped or not jit: print(f"{name}: stopped early: {g.stopped}")
        t = max(1, tot); xl = mine[4] + mock[4]; est = (mine.sum() + mock.sum()) / t + 65 * interp / t; q = U32.in_dll(L, "bh_lines_n").value; ln = np.array((U32 * 4096).in_dll(L, "bh_lines")[:q] or [0]); ic = (Icache * 2).in_dll(L, "bh_ic")
        print(f"BRIEF {name} {b.cache_kb} {tot / M:.2f} {c['total'] / t * M:.0f} {c['flushes'] / t * M:.1f} {xl / t:.2f} {100 * jit / t:.2f} {est:.2f} {(mine.sum() + mock.sum() - xl) / t:.2f} {g.bad + (full != 0xFFFFFFFF)} "
              f"{ln.mean():.0f} {1000 * ic[1].miss / t:.1f} {U32.in_dll(L, 'bh_most_blocks').value}" + (f" {b.var('x86_jit_heat').value}" if "x86_jit_heat" in b.sym else ""))
        return g.bad + (full != 0xFFFFFFFF)
    print(f"\n{name}: {tot / M:.2f} M guest instructions of play after {(j0 + i0) / M:.2f} M of warm-up; {b.bh.v.flips - f0} frames drawn, {g.ticks - t0} ticks, "
          f"{g.dos.reads} reads of {g.dos.name} ({g.dos.bytes >> 10} KB); {time.time() - g.t0:.0f} s")
    if g.stopped: print(f"  it stopped early: {g.stopped}")
    print(f"  {g.bad} FAILURES in {p.runs} runs of translated code (registers, flags, memory, card and ports after each); all of memory at the end: "
          + ("equal" if full == 0xFFFFFFFF else f"DIFFERS at {full:08x}") + f"; {p.looks} wrong dead flags followed, {p.undecided} still alive after {a.look} instructions")
    if a.pool: print(f"  the pager: {a.pool} pages in memory at a time; since the start {b.ctl.evictions} went out, {b.ctl.evictions * 1000 / max(1, p.jit + p.interp):.2f} per 1,000 guest instructions (the counts below have that work in them)")
    if not tot or not jit: return g.bad + 1
    print(f"  translated code ran {100 * jit / tot:.2f} % of them, {jit / max(1, p.runs - r0):.0f} per way in; the interpreter {100 * interp / tot:.2f} %")
    print(f"  of the interpreter's, {1000 * U64.in_dll(L, 'bh_edge').value / tot:.3f} per 1,000 guest instructions begin in a page's last 15 bytes (x86_code_reloc)")
    print(f"  ARM instructions per guest instruction that translated code ran (cache of {b.cache_kb} KB):")
    for i, n in enumerate(WHERE):
        if wh[i].any(): print(f"    {mine[i] / jit:7.3f}  {n:24s}" + (f" {1000 * wh[i, 2] / jit:8.2f} times per 1,000" if wh[i, 2] else "") + (f"   (+ {mock[i] / jit:.3f} in the bench's stand-ins for the core)" if mock[i] else ""))
    print(f"    {mine.sum() / jit:7.3f}  in all" + f"   (+ {mock.sum() / jit:.3f} in stand-ins)")
    cap = b.cache_kb * 1024 - (U32.from_address(b.host(b.a_code)).value - bl.CACHE_BASE) if b.a_code else 0
    print(f"  translations: {c['total']} here, {v('total')} since the start; flushes {c['flushes']} / {v('flushes')}; blocks lost to a store {c['drops']} / {v('drops')}; "
          f"accesses served in C {c['slow_n']}; the interpreter's writes to watched pages {p.wrote - w0}")
    print(f"  cache in use at the end: {v('bytes')} bytes of code in {v('blocks')} blocks" + (f", of {cap}" if cap else ""))
    if "jit_find" in b.sym: print(f"  the most blocks at a time: {U32.in_dll(L, 'bh_most_blocks').value} of the {b.nblk_max} there is room for (x86_jit.c, NBLK: the core has fewer than the bench)")
    n = U32.in_dll(L, "bh_lines_n").value; w = np.array((U32 * 4096).in_dll(L, "bh_lines")[:n])
    if n: print(f"  32-byte lines of translated code touched per 100,000 guest instructions: {w.mean():.0f} on average = {w.mean() / 32:.1f} KB ({w.min()} to {w.max()}, {n} windows)")
    ic = (Icache * 2).in_dll(L, "bh_ic")
    print(f"  I-cache model (16 KB, 2 ways, 32-byte lines, LRU), misses per 1,000 guest instructions: {1000 * ic[0].miss / tot:.2f} translated code alone, {1000 * ic[1].miss / tot:.2f} with the glue and the C")
    by, times = by_function(b, np.ctypeslib.as_array((U64 * 131072).in_dll(L, "bh_ahist")).reshape(65536, 2))
    print("  outside the blocks, by function (ARM instructions per 1,000 guest instructions, calls per 1,000):")
    for n, k in by.most_common(a.top): print(f"    {1000 * k / jit:9.2f}  {1000 * times[n] / jit:8.2f}  {n}")
    if c["total"]:
        xh = np.ctypeslib.as_array((U64 * 131072).in_dll(L, "bh_xhist")).reshape(65536, 2); xby, xtimes = by_function(b, xh); allx = sum(xby.values())
        print(f"  the translator by function ({allx / c['total']:.0f} ARM instructions per translation: how many here, share, calls per translation, instructions per call):")
        for n, k in xby.most_common(2 * a.top): print(f"    {k / c['total']:9.1f}  {100 * k / allx:5.1f} %  {xtimes[n] / c['total']:7.2f}  {k / max(1, xtimes[n]):7.1f}  {n}")
    way = [(n, by[n], times[n]) for n in ("x86_jit_wrap", "x86_jit_wanted", "x86_jit_enter", "jit_leave", "x86_jit_stop", "x86_jit_budget", "x86_jit_mat") if n in by]
    print(f"  the ways in and out, ARM instructions per guest instruction of the whole run: " + ", ".join(f"{n} {k / tot:.3f} ({1000 * t / tot:.1f} times per 1,000)" for n, k, t in way) + f"; {sum(k for _, k, _ in way) / tot:.3f} in all")
    mat_report(b, L, a, tot); slow_report(b, L, a, tot, c)
    if "x86_jit_stops" in b.sym: print(f"  why the {v('total')} blocks since the start ended: " + ", ".join(f"{U32.from_address(b.host(b.sym['x86_jit_stops'] + 4 * i)).value} {t}" for i, t in enumerate(("an instruction not taken, or too long", "a loop, four jumps or 28 instructions", "the next one is translated", "a jump or call"))))
    st = sorted((s for s in stops if s.insns), key=lambda s: -s.insns)
    print("  what the interpreter ran, by cause (share of all guest instructions, times):")
    for k, n in CAUSE:
        q = [s for s in stops if s.kind == k and s.n]
        if q: print(f"    {100 * sum(s.insns for s in q) / tot:6.2f} %  {sum(s.n for s in q):8d}  {n}")
    ops = Counter(); cnt = Counter()
    for s in stops:
        if s.kind == 3 and s.n: m = opname(b, s.eip); ops[m] += s.insns; cnt[m] += s.n
    if ops: print("    (b) by instruction: " + "; ".join(f"{m} {100 * v / tot:.3f} % ({cnt[m]})" for m, v in ops.most_common(10)))
    print("  what the interpreter ran, by where it had to take over (share of all guest instructions, times, instructions each time):")
    for s in st[:a.top]: print(f"    {100 * s.insns / tot:6.3f} %  {s.n:7d}  {s.insns / max(1, s.n):7.1f}  {s.eip:08x}  {(b.insn(s.eip) or type('q', (), {'text': '??'})).text:34s} {KIND[s.kind]}")
    in_cache(b); a.jit = jit; costs(b, L, a, tot, mine.sum())
    if a.picture: f = bl.build_dir() / f"{name}.png"; picture(b, f, g.dos.data); print(f"  the screen: {f}")
    return g.bad + (full != 0xFFFFFFFF)


def by_function(b, hist):
    """(ARM instructions, calls) by function, of a histogram of basic blocks."""
    by = Counter(); times = Counter(); text = [x for x in b.by_addr if x[0] >= 0x24000000]
    for i in np.nonzero(hist[:, 1])[0]:
        x = 0x24000000 + 2 * int(i); at, n = text[bisect.bisect_right(text, (x, "\x7f")) - 1]; by[n] += int(hist[i, 0]); times[n] += int(hist[i, 1]) if at == x else 0
    return by, times


def sweep(a):
    """The same play with several hot thresholds and cache sizes, two processes at a time."""
    import concurrent.futures as cf, subprocess
    me = Path(__file__).with_name("bench.py"); jobs = [(h, k, s) for k in a.kb for h in a.hot for s in a.snap]

    def one(j):
        h, k, s = j; w = h.split(","); d = [f"-D{n}={v}" for n, v in zip(("X86_JIT_HOT_WRAP", "X86_JIT_HOT_LINK", "X86_JIT_FORGET"), w)] if h != "-" else []
        r = subprocess.run([sys.executable, str(me), "frame", s, "--brief", "-n", str(a.n), "--warm", str(a.warm), "--cache", str(k), "--slice", str(a.slice), f"--cflags={' '.join([*a.cflags.split(), *d])}"], capture_output=True, text=True)
        l = next((l for l in r.stdout.splitlines() if l.startswith("BRIEF")), None); note = [l for l in r.stdout.splitlines() if "early" in l or "FAILURE" in l]
        return j, l.split()[2:] if l else None, note or ([] if l else [r.stdout[-300:] + r.stderr[-300:]])
    head = f"{'recording':9s} {'KB':>3s} {'WRAP,LINK,FORGET':18s} {'transl/M':>8s} {'flush/M':>7s} {'translate':>9s} {'in transl.':>10s} {'rest':>6s} {'ESTIMATE':>8s} {'lines':>5s} {'I$ miss':>7s} {'blocks':>6s}  failures"
    print("ARM instructions per guest instruction of the whole run; ESTIMATE = all of them + 65 for each one left to the interpreter; blocks = the most at a time\n" + head); mean = {}
    with cf.ThreadPoolExecutor(2) as ex:
        for (h, k, s), v, note in ex.map(one, jobs):
            if v:
                kb, n, tr, fl, xl, share, est, rest, bad, lines, ic, most, *heat = v; mean.setdefault((k, h), []).append(float(est))
                print(f"{s:9s} {k:3d} {h:18s} {tr:>8s} {fl:>7s} {xl:>9s} {share + ' %':>10s} {rest:>6s} {est:>8s} {lines:>5s} {ic:>7s} {most:>6s}  {bad}" + (f"  T = {heat[0]} at the end" if heat else ""))
            for l in note: print("    " + l)
            sys.stdout.flush()
    print("mean ESTIMATE of the recordings:"); [print(f"  {k:3d} KB  {h:18s} {sum(e) / len(e):7.2f}" + (f"   ({len(e)} of {len(a.snap)})" if len(e) < len(a.snap) else "")) for (k, h), e in sorted(mean.items(), key=lambda x: (x[0][0], sum(x[1]) / len(x[1])))]


def opname(b, eip):
    """The mnemonic and what its operands are: `mov sreg,m16`."""
    i = b.insn(eip)
    if not i: return f"?? {b.gmem[eip]:02x}"
    sreg = ("es", "cs", "ss", "ds", "fs", "gs"); r = lambda o: ("sreg" if i.i.reg_name(o.reg) in sreg else f"r{8 * o.size}") if o.type == X.X86_OP_REG else f"m{8 * o.size}" if o.type == X.X86_OP_MEM else "imm"
    return f"{i.mn} {','.join(r(o) for o in i.ops)}".strip()


def mat_report(b, L, a, tot):
    """Which blocks ask for the flags to be made (x86_jit_mat)."""
    m = [s for s in (Mat * 4096).in_dll(L, "bh_mats") if s.n]; al = sum(s.n for s in m)
    if not al: return
    first = lambda s: b.insn(s.eip_len & 0xFFFFFF); cj = lambda i: i is not None and i.mn[0] == "j" and i.mn != "jmp"; by = Counter()
    for s in m: by["blocks that start at a conditional jump" if cj(first(s)) else "other blocks, at their start" if s.off < 16 else "other blocks, further on"] += s.n
    jcc = Counter()
    for s in m:
        if cj(first(s)): jcc[first(s).mn] += s.n
    print(f"  x86_jit_mat called from translated code {1000 * al / tot:.1f} times per 1,000: " + "; ".join(f"{100 * n / al:.1f} % {k}" for k, n in by.most_common()) + (" (" + ", ".join(f"{k} {100 * n / al:.1f} %" for k, n in jcc.most_common(8)) + ")" if jcc else ""))
    for s in sorted(m, key=lambda s: -s.n)[:max(3, a.top // 2)]: print(f"    {1000 * s.n / tot:7.3f}  {s.eip_len & 0xFFFFFF:08x} + {2 * s.off:3d} bytes of code   {(first(s) or type('q', (), {'text': '??'})).text}")


def slow_report(b, L, a, tot, c):
    """x86_jit_slow_k[], and which guest instructions they come from."""
    if not b.bh.a_slow_k: return
    sl = [s for s in (Slow * 4096).in_dll(L, "bh_slows") if s.n]; by = Counter()
    for s in sl: by[s.kind] += s.n
    print("  accesses served in C, per 1,000 guest instructions: " + ("; ".join(f"{SLOW[k]} {1000 * n / tot:.2f}" for k, n in by.most_common()) or "none"))
    one = {}
    for s in sl:                                            # the same guest instruction in several blocks
        e, end = s.eip_len & 0xFFFFFF, (s.eip_len & 0xFFFFFF) + (s.eip_len >> 24); hit = None; r = list(s.regs)
        while e < end and hit is None:
            i = b.insn(e)
            if i is None: break
            for o in i.ops:
                if o.type == X.X86_OP_MEM:
                    g = lambda q: r[RN.index(i.i.reg_name(q))] if q and i.i.reg_name(q) in RN else 0
                    if (g(o.mem.base) + g(o.mem.index) * o.mem.scale + o.mem.disp & 0xFFFFFF) == s.lin: hit = e
            e += i.size
        k = (hit if hit is not None else -(s.eip_len & 0xFFFFFF), s.kind); q = one.setdefault(k, [0, s.lo, s.hi]); q[0] += s.n; q[1] = min(q[1], s.lo); q[2] = max(q[2], s.hi)
    for (e, k), (n, lo, hi) in sorted(one.items(), key=lambda x: -x[1][0])[:max(3, a.top // 2)]:
        t = f"{e:08x}  {b.insn(e).text}" if e >= 0 else f"somewhere in the block {-e:08x}"
        print(f"    {1000 * n / tot:7.3f}  {SLOW[k]:20s} {lo:06x}-{hi:06x}  {t}")


def in_cache(b):
    """How much of the cache is the same guest code again, and how many blocks start at a jump."""
    if not b.a_code or not b.a_blk: return
    rd = lambda x, n: int.from_bytes(b.axi[x - 0x24000000:x - 0x24000000 + n].tobytes(), "little"); base = rd(b.a_code, 4); bs = []
    for i in range(b.var("nblk").value):
        e = b.a_blk + 12 * i; eip, ln, at = rd(e, 4) & 0xFFFFFF, rd(e + 3, 1), base + 2 * rd(e + 4, 2)
        if ln and rd(at - 4, 4) != eip: print("  (what is in the cache: the translator's block table is not as this test knows it)"); return
        bs.append((at, eip, ln))
    bs.sort(); size = {x[1]: y[0] - x[0] for x, y in zip(bs, bs[1:] + [(base + b.var("x86_jit_bytes").value, 0, 0)])}; live = [(e, n) for _, e, n in bs if n]
    once = len(set().union(*(range(e, e + n) for e, n in live))) if live else 0; allg = sum(n for _, n in live); atj = [e for e, _ in live if b.insn(e) and b.insn(e).mn[0] == "j"]
    print(f"  what is in the cache at the end: {len(live)} blocks, {allg} guest bytes in {sum(size[e] for e, _ in live)} bytes of ARM code; {once} different guest bytes, so {100 * (allg - once) / max(1, allg):.0f} % is there more than once; "
          f"{len(atj)} blocks start AT a jump ({sum(size[e] for e in atj)} bytes)")


OPS = {1: "byte", 2: "word", 4: "dword"}; HOST = {3: "eax", 4: "ecx", 5: "edx", 6: "ebx", 7: "esp", 10: "ebp", 11: "esi", 12: "edi"}


def thunk_name(k):
    """A row of thunk[] in x86_jit.c: vga_thunk(), near_thunk(), far_thunk(), watch_thunk()."""
    size, rt, rm = k & 0xFF, k >> 8 & 0xFF, k >> 16; r = lambda x: f"r{x}" + (f"={HOST[x]}" if x in HOST else ""); w = OPS.get(size & 7, "?")
    what = f"{w} {'load' if size & 0x80 else 'store'}, address in {r(rm)}"
    if size & 0x10: return f"watch_thunk, {what}" + (", flags kept" if size & 0x20 else "")
    return f"near_thunk, {what}" if size & 0xC0 else f"far_thunk, {w}, address in {r(rm)}" if size & 0x20 else f"vga_thunk, {w} store of {r(rt)}, address in {r(rm)}"


MIX = ("the guest's own work", "budget", "memory: which page", "memory: its table", "memory: the test", "flags kept or fetched", "constants", "parts of registers", "addresses", "jumps", "other fields of the CPU")


def costs(b, L, a, tot, allk):
    """What every block and thunk has cost, over the flushes; the first --list of them in full."""
    ch = np.ctypeslib.as_array((U64 * 131072).in_dll(L, "bh_chist")).reshape(65536, 2).copy(); L.bh_cost_fold(); rd = lambda x, n: int.from_bytes(b.axi[x - 0x24000000:x - 0x24000000 + n].tobytes(), "little")
    cs = sorted((c for c in (Cost * 8192).in_dll(L, "bh_costs") if c.insns), key=lambda c: -c.insns)
    if not cs: return
    base = rd(b.a_code, 4); at = {}
    for i in range(b.var("nblk").value): e = b.a_blk + 12 * i; at[0, rd(e, 4) & 0xFFFFFF] = base + 2 * rd(e + 4, 2)
    for i in range(b.var("nthunk").value if b.bh.a_thunk else 0): e = b.bh.a_thunk + 6 * i; at[1, rd(e, 3)] = base + 2 * rd(e + 4, 2)
    mx = np.ctypeslib.as_array((U64 * 11).in_dll(L, "bh_mix")).astype(float); jit = max(1, a.jit)
    print("  what the ARM instructions of the blocks are for (per guest instruction that translated code ran, share): " + "; ".join(f"{t} {mx[i] / jit:.3f} ({100 * mx[i] / mx.sum():.1f} %)" for i, t in enumerate(MIX) if mx[i]) + f"; {mx.sum() / jit:.3f} in all")
    n = sum(1 for c in cs if not c.thunk); half = np.cumsum([c.insns for c in cs]); print(f"  {n} blocks and {len(cs) - n} thunks ran; half of their ARM instructions are in {int(np.searchsorted(half, half[-1] / 2)) + 1} of them, 90 % in {int(np.searchsorted(half, half[-1] * .9)) + 1}")
    print("  the costliest (ARM instructions per 1,000 guest instructions, share of all ARM instructions, times per 1,000, ARM instructions each time, guest instructions, bytes of ARM code):")
    for c in cs[:a.top]:
        m = 0; e = c.id
        while not c.thunk and e < c.id + c.len and b.insn(e): e += b.insn(e).size; m += 1
        print(f"    {1000 * c.insns / tot:8.1f}  {100 * c.insns / allk:5.2f} %  {1000 * c.times / tot:7.2f}  {c.insns / max(1, c.times):6.1f}  {m if not c.thunk else '':>3}  {c.bytes:4d}  " + (thunk_name(c.id) if c.thunk else f"{c.id:08x}  {(b.insn(c.id) or type('q', (), {'text': '??'})).text}"))
    for c in cs[:a.list]:
        x = at.get((c.thunk, c.id)); print(f"\n  ---- {thunk_name(c.id) if c.thunk else f'block {c.id:08x}'}: {c.insns / max(1, c.times):.1f} ARM instructions each time, {1000 * c.times / tot:.2f} times per 1,000")
        if not c.thunk: print(b.dis_guest(c.id, end=c.id + c.len, count=60))
        if x is None: print("    (not in the cache at the end)"); continue
        print("    how often (where a run of them starts, since the last flush)")
        for l in b.dis_arm(x, c.bytes).splitlines():
            t = l.split(); h = int(t[0], 16) - bl.CACHE_BASE >> 1; print(f"  {int(ch[h, 1]) or '':>8}{l}")
