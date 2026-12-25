"""benchlib -- the engine under bench.py: builds the ARM side (the real
x86_jit.c + x86_jit_glue.S with bench_main.c/bench_glue.S) and the host helper
(bench_host.c), and offers one object, Bench, that runs a guest state on the
translator (Unicorn Cortex-M7) and on the reference (Unicorn x86-32), compares
the two and prints a reproducer.

State: `St(regs[8], eip, eflags)`, EFLAGS always complete (PF included; the
translator's pf_src is converted on the way in and out). AF is never compared.
"""
import ctypes as C, fcntl, os, re, struct, subprocess, sys, zlib
from pathlib import Path
import numpy as np
import capstone as cs
from capstone import x86 as X

HERE = Path(__file__).resolve().parent
ROOT = Path(os.environ.get("JIT_BENCH_SRC") or HERE.parents[1])     # where x86_jit.c is: another one, to try a variant of it
RN = ("eax", "ecx", "edx", "ebx", "esp", "ebp", "esi", "edi")
CF, PF, AF, ZF, SF, TF, IF, DF, OF = 1, 4, 0x10, 0x40, 0x80, 0x100, 0x200, 0x400, 0x800
ARITH = CF | PF | ZF | SF | OF
KEPT = ARITH | DF | IF | 0x7000                 # what is compared at an exit
FLN = ((CF, "CF"), (PF, "PF"), (AF, "AF"), (ZF, "ZF"), (SF, "SF"), (TF, "TF"), (IF, "IF"), (DF, "DF"), (OF, "OF"))
FOLD_INVALID = 0x80000000
CACHE_BASE = 0x24080000
FRAMES = 0x24200000
NFRAMES = 8192                              # two for each page (BENCH_OTHER in bench_ctl.h), then the aperture and the card
OK, BADMEM, ERR, CODEWRITE, SEG = 0, 1, 2, 3, 4        # bench_host.c, RUN_*
PARITY = [PF if bin(i).count("1") % 2 == 0 else 0 for i in range(256)]


def flags_str(f):
    return " ".join(n for b, n in FLN if f & b) or "-"


def build_dir():
    """Scratch lives in build/run/jit/bench of the main checkout, also when the
    bench runs from a worktree under build/run/ (JIT_BENCH_DIR overrides)."""
    if os.environ.get("JIT_BENCH_DIR"):
        return Path(os.environ["JIT_BENCH_DIR"])
    for p in ROOT.parents:
        if p.name == "run" and p.parent.name == "build":
            return p / "jit" / "bench"
    return ROOT / "build" / "run" / "jit" / "bench"


def qemu_dir():
    """The folder of the recordings and of their disk images: build/run/jit/qemu."""
    sys.path.insert(0, str(HERE.parent / "record"))
    from record import folder
    return folder()


def sh(cmd):
    r = subprocess.run([str(c) for c in cmd], capture_output=True, text=True, env=dict(os.environ, TMPDIR=str(build_dir())))
    if r.returncode:
        sys.exit("bench: this failed:\n  " + " ".join(map(str, cmd)) + "\n" + r.stdout + r.stderr)
    if r.stderr.strip() and "x86_jit" in r.stderr:
        print(r.stderr, file=sys.stderr)
    return r.stdout


def put(f, text):
    """Not touched if it says that already: another bench may be reading it."""
    if not f.exists() or f.read_text() != text: t = f.with_suffix(".new"); t.write_text(text); t.rename(f)


def tool(name):
    g = os.environ.get("GCC_PATH", "")
    if g and "15.2" in g:
        return str(Path(g) / name)
    d = Path.home() / "arm-gnu-toolchain-15.2.rel1-x86_64-arm-none-eabi" / "bin" / name
    return str(d) if d.exists() else name


def build(standin=0, extra=(), opt="-Os", sync=False):
    """(ELF, host .so). standin: 0 the real translator, 1 the toy, 2 and 3 the toy with a bug. Each set of
    flags has its own ELF, and one build runs at a time: several benches can run side by side. sync: with
    the cache maintenance of the core, which x86_jit.c leaves out of the bench."""
    B = build_dir(); B.mkdir(parents=True, exist_ok=True)
    with open(B / "lock", "w") as f:
        fcntl.flock(f, fcntl.LOCK_EX); return _build(B, standin, extra, opt, sync and not standin)


def _build(B, standin, extra, opt, sync):
    import unicorn
    U = Path(unicorn.__file__).resolve().parent; tag = f"-{zlib.crc32(' '.join([opt, *extra]).encode()):08x}" if extra or opt != "-Os" else ""; tag += "-sync" if sync else ""
    so, elf = B / "bench_host.so", B / (f"standin{standin}{tag}.elf" if standin else f"bench{tag}.elf")
    src = HERE / "bench_host.c"
    if not so.exists() or so.stat().st_mtime < max((HERE / n).stat().st_mtime for n in ("bench_host.c", "bench_ctl.h", "bench_play.h")):
        lib = next((U / "lib").glob("libunicorn.so*"))
        sh(["cc", "-O2", "-Wall", "-shared", "-fPIC", f"-I{U}/include", "-o", so, src, lib, f"-Wl,-rpath,{U}/lib"])
    trans = [HERE / "standin.c"] if standin else [ROOT / "x86_jit.c", ROOT / "x86_jit_glue.S"]
    srcs = [HERE / "bench_main.c", HERE / "bench_glue.S", *trans]
    deps = srcs + [HERE / "bench.ld", HERE / "bench_ctl.h", ROOT / "offset.c", ROOT / "x86_cpu.h", ROOT / "x86_jit.h"]
    stamp = B / (elf.name + ".flags"); flags = " ".join([opt, *extra, *(f"{d}:{d.stat().st_mtime_ns}:{d.stat().st_size}" for d in deps)])   # changed, not newer: an older file can come back
    if elf.exists() and stamp.exists() and stamp.read_text() == flags:
        return elf, so
    sh(["cc", "-DX86_JIT=1", "-DX86_JIT_BENCH=1", f"-I{ROOT}", "-o", B / "offset_gen", ROOT / "offset.c"])
    put(B / "x86_offsets.inc", sh([B / "offset_gen"]))
    core = re.search(r"^int x86_div64\(.*?^}\n", (ROOT / "x86_cpu.c").read_text(), re.S | re.M)       # the core's own, not a copy
    put(B / "core_bits.c", '#include <stddef.h>\n#include <stdint.h>\n#include "cutils.h"\n#include "x86_cpu.h"\n' + core.group(0))
    if not standin: srcs = [*srcs, B / "core_bits.c"]
    if sync:
        text, n = re.subn(r"(static void sync_code\(const void \*p, uint32_t n\)\n\{\n)#ifndef X86_JIT_BENCH\n", r"\1#if 1\n", (ROOT / "x86_jit.c").read_text())
        if n != 1: sys.exit("bench: sync_code() of x86_jit.c is not as this test knows it (benchlib.py, _build)")
        put(B / "x86_jit_sync.c", f'#line 1 "{ROOT}/x86_jit.c"\n' + text); srcs[srcs.index(ROOT / "x86_jit.c")] = B / "x86_jit_sync.c"
    sh([tool("arm-none-eabi-gcc"), "-mcpu=cortex-m7", "-mthumb", "-mfloat-abi=soft", opt, "-Wall", "-g", "-DX86_JIT=1", "-DX86_JIT_BENCH=1",
        "-DIS_LITTLE_ENDIAN", "-D_GNU_SOURCE", "-DCONFIG_X86EMU", *([f"-DX86_STANDIN_BUG={standin - 1}"] if standin > 1 else []), *extra,
        "-include", HERE / "bench_decl.h", f"-I{ROOT}", f"-I{B}", f"-I{HERE}", "-nostartfiles", f"-Wl,-T,{HERE}/bench.ld", "-Wl,--no-warn-rwx-segments", "-o", elf, *srcs])
    stamp.write_text(flags)
    return elf, so


class Run(C.Structure):
    _fields_ = [("regs", C.c_uint32 * 8)] + [(n, C.c_uint32) for n in
                "eip eflags count status bad_addr bad_size bad_type bad_eip uc_err".split()]


class Vga(C.Structure):
    _fields_ = [(n, C.c_uint32) for n in "on seq_i mask gc_i wmode crtc_i start flips".split()]


class Bh(C.Structure):
    _fields_ = [(n, C.c_uint32) for n in "axi_bytes frames stride npages trace_i".split()] + [
        ("port_n", C.c_uint32 * 2), ("dirty_n", C.c_uint32 * 2), ("arm_insns_on", C.c_uint32), ("strict", C.c_uint32),
        ("arm_insns", C.c_uint64 * 4)] + [(n, C.c_uint32) for n in
        "cache_lo cache_hi arm_blocks_limit slack_addr slack_pc strict_n strict_kind strict_addr strict_pc stop_code_writes track_reads vfast_on".split()] + [
        ("vfast", C.c_uint32 * 5), ("v", Vga), ("latch", C.c_uint32), ("arm_count", C.c_uint32), ("a_flushes", C.c_uint32),
        ("o_pit", C.c_uint32), ("o_fs", C.c_uint32), ("o_eflags", C.c_uint32), ("a_flush", C.c_uint32), ("a_thunk", C.c_uint32), ("a_nthunk", C.c_uint32), ("a_slow_lin", C.c_uint32), ("a_slow_k", C.c_uint32), ("a_blk", C.c_uint32), ("a_nblk", C.c_uint32), ("a_code", C.c_uint32),
        ("far_ret", C.c_uint32), ("far_end", C.c_uint32)]


class Ctl(C.Structure):
    _fields_ = [(n, C.c_uint32) for n in "kind sp r8 r9 fn".split()] + [("arg", C.c_uint32 * 4)] + [(n, C.c_uint32) for n in
                "ret frames stride npages vga port_n in_seq in_seed faults slow_r slow_w slow_bad vga_stores bad_lin pool evictions cut cut_left move".split()] + [("v", Vga)]


class St:
    __slots__ = ("r", "eip", "fl")

    def __init__(self, r, eip, fl):
        self.r, self.eip, self.fl = list(r), eip, fl

    def copy(self):
        return St(self.r, self.eip, self.fl)

    def line(self):
        return " ".join(f"{n}={v:08x}" for n, v in zip(RN, self.r)) + f" eip={self.eip:08x} fl={self.fl:04x}"


class Insn:
    """One decoded guest instruction, reduced to what the bench asks about."""
    __slots__ = ("i", "size", "mn", "text", "tests", "ops", "grp")

    def __init__(self, i):
        self.i, self.size, self.mn = i, i.size, i.mnemonic
        self.text = f"{i.mnemonic} {i.op_str}".strip()
        e = i.eflags; t = 0
        for bit, f in ((X.X86_EFLAGS_TEST_CF, CF), (X.X86_EFLAGS_TEST_PF, PF), (X.X86_EFLAGS_TEST_ZF, ZF),
                       (X.X86_EFLAGS_TEST_SF, SF), (X.X86_EFLAGS_TEST_OF, OF)):
            if e & bit: t |= f
        b = self.mn.split()[-1]
        if b in ("pushfd", "pushf"): t = ARITH
        elif b == "lahf": t = CF | PF | ZF | SF
        elif b in ("rcl", "rcr", "adc", "sbb", "cmc"): t |= CF
        elif b in ("bt", "sahf"): t = 0
        self.tests = t; self.ops = i.operands; self.grp = i.groups


class Decoder:
    def __init__(self):
        self.md = cs.Cs(cs.CS_ARCH_X86, cs.CS_MODE_32); self.md.detail = True; self.c = {}
        self.arm = cs.Cs(cs.CS_ARCH_ARM, cs.CS_MODE_THUMB | cs.CS_MODE_MCLASS)

    def one(self, code, va):
        k = (bytes(code[:15]), va); r = self.c.get(k)
        if r is None:
            i = next(self.md.disasm(k[0], va, 1), None)
            r = self.c[k] = Insn(i) if i is not None else False
            if len(self.c) > 200000: self.c.clear()
        return r or None


SHL = ("shl", "sal", "shr", "sar")


def flag_effect(ins, regs):
    """(defined, undefined) arithmetic flags after `ins` ran with `regs` before it."""
    m = ins.mn.split()[-1]
    if m in ("add", "sub", "adc", "sbb", "cmp", "neg", "xadd", "cmpxchg", "cmpxchg8b") or m[:4] in ("cmps", "scas"):
        if ins.mn.startswith("rep") and regs[1] == 0: return 0, 0
        return ARITH, 0
    if m in ("inc", "dec"): return ARITH & ~CF, 0
    if m in ("and", "or", "xor", "test"): return ARITH, 0
    if m in SHL or m in ("rol", "ror", "rcl", "rcr", "shld", "shrd"):
        op = ins.ops[-1]; size = ins.ops[0].size * 8
        n = (op.imm if op.type == X.X86_OP_IMM else regs[1]) & 31
        if len(ins.ops) == 1: n = 1
        if n == 0: return 0, 0
        if m in SHL:
            # A DECISION, not x86: OF after a shift BY CL is not compared even when the count is 1.
            # The interpreter does not give it either, and no compiler or hand-written code tests it.
            by_cl = len(ins.ops) == 2 and op.type == X.X86_OP_REG
            u = (0 if n == 1 and not by_cl else OF) | (CF if m != "sar" and n >= size else 0)
            return ARITH & ~u, u
        if m in ("shld", "shrd"):
            u = ARITH if n > size else (0 if n == 1 else OF)
            return ARITH & ~u, u
        if m in ("rcl", "rcr") and n % (size + 1) == 0: return 0, OF
        return (CF | OF, 0) if n == 1 else (CF, OF)
    if m in ("mul", "imul"): return CF | OF, SF | ZF | PF
    if m in ("div", "idiv"): return 0, ARITH
    if m in ("bt", "bts", "btr", "btc"): return CF, OF | SF | PF
    if m in ("bsf", "bsr"): return ZF, ARITH & ~ZF
    if m in ("aaa", "aas"): return CF, ARITH & ~CF
    if m in ("daa", "das"): return ARITH & ~OF, OF
    if m in ("aam", "aad"): return SF | ZF | PF, CF | OF
    if m in ("clc", "stc", "cmc"): return CF, 0
    if m == "sahf": return ARITH & ~OF, 0
    if m in ("popfd", "popf"): return ARITH, 0
    return 0, 0


class Bench:
    def __init__(self, standin=0, cache_kb=128, stride=8192, npages=0x700, strict=False, extra=(), opt="-Os", modey=False):
        elf, so = build(standin, extra, opt, strict or modey)
        self.lib = L = C.CDLL(str(so)); self.elf = elf
        self.bh = Bh.in_dll(L, "bh"); b = self.bh
        b.axi_bytes = FRAMES - 0x24000000 + NFRAMES * stride + 0x50000; b.frames = FRAMES; b.stride = stride; b.npages = npages
        b.strict = int(strict); b.arm_blocks_limit = 200000; b.v.on = int(modey)
        b.cache_lo, b.cache_hi = CACHE_BASE, CACHE_BASE + cache_kb * 1024
        e = L.bh_init()
        if e: sys.exit(f"bench: Unicorn did not start ({e})")
        if strict: L.bh_arm_code_hook(1)
        L.bh_ptr.restype = C.c_void_p
        for n in ("bh_diff_dirty", "bh_diff_all", "bh_slack_check", "bh_in_seq", "bh_card_diff"): getattr(L, n).restype = C.c_uint32
        g, p, d, a = (L.bh_ptr(i) for i in range(4))
        self.pd, self.pa = d, a
        arr = lambda q, n: np.ctypeslib.as_array(C.cast(q, C.POINTER(C.c_uint8)), (n,))
        self.gmem, self.prist, self.dtcm, self.axi = arr(g, 1 << 24), arr(p, 1 << 24), arr(d, 1 << 17), arr(a, b.axi_bytes)
        self.trace = np.ctypeslib.as_array((C.c_uint32 * 65536).in_dll(L, "bh_trace"))
        self.xports = np.ctypeslib.as_array((C.c_uint32 * 16384).in_dll(L, "bh_ports")).reshape(4096, 4)
        self.code_page = np.ctypeslib.as_array((C.c_uint8 * 4096).in_dll(L, "bh_code_page"))
        self.reads = np.ctypeslib.as_array((C.c_uint32 * 8192).in_dll(L, "bh_reads")).reshape(4096, 2)
        self.reads_n = C.c_uint32.in_dll(L, "bh_reads_n")
        self.dirty_list = np.ctypeslib.as_array((C.c_uint32 * 8192).in_dll(L, "bh_dirty_list")).reshape(2, 4096)
        self.dec = Decoder(); self.xr, self.ar = Run(), Run(); self.pxr, self.par = C.byref(self.xr), C.byref(self.ar)
        self._load(elf)
        if L.bh_protect(self.sym["bench_text_end"]): sys.exit("bench: the code could not be made read-only")
        c = self.ctl; c.frames, c.stride, c.npages = FRAMES, stride, npages
        self.stride, self.npages, self.cache_kb = stride, npages, cache_kb
        self.flat_state(); L.bh_card_fill(1); self.vga_cfg = (0, None, (0, 1, 2, 3))
        self.hold, self.allflags = self.var("x86_jit_hold"), self.var("x86_jit_allflags")
        self.L_xrun, self.L_arun, self.L_restore, self.L_diff = L.bh_x86_run, L.bh_arm_run, L.bh_restore, L.bh_diff_dirty
        r = self.call("x86_jit_init", CACHE_BASE, cache_kb * 1024)
        if r: sys.exit(f"bench: x86_jit_init said {r}")
        self.call("bench_reset", 1)

    # ---- the ARM side's memory and symbols
    def host(self, addr):
        if 0x20000000 <= addr < 0x20020000: return self.pd + addr - 0x20000000
        return self.pa + addr - 0x24000000

    def _load(self, elf):
        d = Path(elf).read_bytes()
        phoff, = struct.unpack_from("<I", d, 28); phsz, phn = struct.unpack_from("<HH", d, 42)
        for i in range(phn):
            t, off, va, _, fs, ms, _, _ = struct.unpack_from("<8I", d, phoff + i * phsz)
            if t == 1 and ms:
                C.memset(self.host(va), 0, ms)
                if fs: C.memmove(self.host(va), d[off:off + fs], fs)
        self.sym = {}
        for l in sh([tool("arm-none-eabi-nm"), "-n", elf]).splitlines():
            p = l.split()
            if len(p) == 3 and not p[2].startswith("$"): self.sym[p[2]] = int(p[0], 16)
        for n in ("bench_call", "bench_enter", "bench_stop", "x86_jit_enter"):
            if n not in self.sym: sys.exit(f"bench: {n} is not in {elf}")
        self.by_addr = sorted((a, n) for n, a in self.sym.items())
        self.ctl = Ctl.from_address(self.host(self.sym["bench_ctl"]))
        self.a_call, self.a_enter, self.a_stop = self.sym["bench_call"], self.sym["bench_enter"], self.sym["bench_stop"]
        self.off = {}
        for l in (Path(elf).parent / "x86_offsets.inc").read_text().splitlines():
            p = l.replace(",", " ").split()
            if len(p) == 3 and p[0] == ".equ": self.off[p[1]] = int(p[2])
        cpu = self.cpu_addr = self.sym["bench_cpu"]; h = self.host(cpu)
        self.c_regs = (C.c_uint32 * 8).from_address(h + self.off["CPU_REGS"])
        self.c_eip = C.c_uint32.from_address(h + self.off["CPU_EIP"])
        self.c_fl = C.c_uint32.from_address(h + self.off["CPU_EFLAGS"])
        self.c_pf = C.c_uint8.from_address(h + self.off["CPU_PF_SRC"])
        self.c_pit = C.c_uint32.from_address(h + self.off["CPU_PIT_COUNTER"])
        self.fold = np.ctypeslib.as_array((C.c_uint32 * 4096).from_address(self.host(self.sym["bench_fold"])))
        self.resident = np.ctypeslib.as_array((C.c_uint8 * 4096).from_address(self.host(self.sym["bench_resident"])))
        self.moved = np.ctypeslib.as_array((C.c_uint8 * 4096).from_address(self.host(self.sym["bench_moved"])))
        if self.lib.bh_can_move(self.sym["bench_ctl"] + Ctl.move.offset, self.sym["bench_moved"]): sys.exit("bench: Unicorn refused a hook")
        self.aports = np.ctypeslib.as_array((C.c_uint32 * 16384).from_address(self.host(self.sym["bench_ports"]))).reshape(4096, 4)

    def var(self, name, t=C.c_uint32):
        return t.from_address(self.host(self.sym[name])) if name in self.sym else t(0)

    def cpu(self, field, t=C.c_uint32):
        return t.from_address(self.host(self.cpu_addr) + self.off[field])

    def flat_state(self):
        """Protected mode, flat, 32-bit code, big stack: what the translator asks for."""
        for i, n in enumerate(("ES", "CS", "SS", "DS", "FS", "GS")):
            self.cpu(f"SEG_{n}_BASE").value = 0; self.cpu(f"SEG_{n}_LIMIT").value = 0xFFFFFFFF
            self.cpu(f"SEG_{n}_SEL", C.c_uint16).value = 0x10 if n == "CS" else 0x18
            self.cpu(f"SEG_{n}_FLAGS", C.c_uint16).value = (0x9BCF if n == "CS" else 0x93CF)
        self.cpu("CPU_CR0").value = 0x11; self.cpu("CPU_SP_WRAP").value = 0; self.cpu("CPU_PIT_RELOAD").value = 1000000

    def where(self, addr):
        import bisect
        i = bisect.bisect_right(self.by_addr, (addr & ~1, "\x7f")) - 1
        if CACHE_BASE <= addr < CACHE_BASE + self.cache_kb * 1024: return f"cache+{addr - CACHE_BASE:x}"
        return f"{self.by_addr[i][1]}+{(addr & ~1) - self.by_addr[i][0]:x}" if i >= 0 else hex(addr)

    # ---- running
    def call(self, fn, *a):
        c = self.ctl; c.fn = (self.sym[fn] if isinstance(fn, str) else fn) | 1
        for i in range(4): c.arg[i] = a[i] & 0xFFFFFFFF if i < len(a) else 0
        c.kind = 0xFFFFFFFF
        if self.L_arun(self.a_call, self.a_stop, self.par) or c.kind != 0:
            raise ArmFault(self, f"calling {fn}({', '.join(hex(x) for x in a)})")
        return c.ret

    def translate(self, eip):
        return self.call("x86_jit_translate", eip)

    def enter(self, entry, st, budget=1000000, most=0):
        """Run translated code from st. (state, instructions run) or raises ArmFault.
        most: that may be left at the end. A written-out loop pays for all its copies on the way in, and gives
        back those it does not get to (roll_drop()): after a cut too, and what it paid before this call."""
        c = self.ctl; self.c_regs[:] = st.r
        self.c_fl.value = (st.fl & ~PF) | (0 if st.r[0] & 1 else PF) | 2   # PF in the word is stale on purpose
        self.c_pf.value = (0x03 if st.fl & PF else 0x07); self.c_pit.value = budget; self.c_eip.value = 0xEEEEEEEE
        c.fn = entry; c.kind = 0xFFFFFFFF; c.cut_left = 0
        if self.L_arun(self.a_enter, self.a_stop, self.par): raise ArmFault(self, "running a block")
        if c.kind == 2: raise GuestFault()
        if c.kind != 1 or c.sp != 0x20020000 or c.r8 != self.cpu_addr or c.r9 != self.sym["bench_fold"]:
            raise ArmFault(self, f"left with kind={c.kind} sp={c.sp:08x} r8={c.r8:08x} r9={c.r9:08x} (expected 1, 20020000, "
                                 f"{self.cpu_addr:08x}, {self.sym['bench_fold']:08x})")
        if self.c_pit.value > (most or (64 if c.cut_left else budget)): raise ArmFault(self, f"left with {self.c_pit.value:#x} instructions to go, of {budget}, {'ended at a page fault' if c.cut_left else 'not ended'}")
        return St(self.c_regs[:], self.c_eip.value, (self.c_fl.value & ~PF) | PARITY[self.c_pf.value]), (budget - self.c_pit.value - c.cut_left) & 0xFFFFFFFF

    def x86(self, st, n):
        """Run the reference n instructions. (state, status); self.xr has the details."""
        r = self.xr; r.regs[:] = st.r; r.eip = st.eip; r.eflags = st.fl
        s = self.L_xrun(self.pxr, n)
        return St(r.regs[:], r.eip, r.eflags), s

    def ports_equal(self):
        n = self.bh.port_n[0]
        return n == self.ctl.port_n and (n == 0 or bool((self.xports[:n] == self.aports[:n]).all()))

    def evict(self, p0, p1):
        """The pager took these pages' frames back: every access faults them in again, in another one."""
        if self.ctl.vga and p0 < 0xB0 and p1 > 0xA0: raise ValueError("the aperture is not paged")
        self.call("bench_evict", p0, p1 - p0)

    def arm_vga(self, on, planes=None, order=(0, 1, 2, 3)):
        """A0000-AFFFF as memory (0) or as a planar aperture (1): every store through
        x86_vga_planar_store. planes = (the first, how far the second is): also cpu->vga_fast,
        the flat Mode Y card; 16 K chunk c lives in quarter order[c] of it, None = no entry."""
        host = FRAMES + NFRAMES * self.stride; self.ctl.vga = int(on); self.cpu("CPU_VGA_BASE").value = host if on else 0
        v = [0] * 5
        if on and planes:
            for c, o in enumerate(order):
                if o is not None: v[c] = host + 0x10000 + o * 0x10000 + planes[0] - 4 * (c << 14)
            v[4] = planes[1]
        self.cpu("CPU_VGA_FAST", C.c_uint32 * 5)[:] = v; self.bh.vfast[:] = v; self.bh.vfast_on = int(any(v[:4])); self.vga_cfg = (on, planes, order)
        for p in range(0xA0, 0xB0): self.fold[p] = (host - 0xA0000 + (0x80000000 if on else 0)) & 0xFFFFFFFF
        self.resident[0xA0:0xB0] = 1

    def card_diff(self):
        """What is wrong on the flat card, in words, or None."""
        d = self.lib.bh_card_diff()
        if d == 0xFFFFFFFF: return None
        _, pl, order = self.vga_cfg; c = order.index(d >> 16) if d >> 16 in order else None
        at = f"window offset {(c << 14) + (d >> 2 & 0x3FFF):05x}" if c is not None else "a quarter no chunk uses"
        w, g = (C.c_uint8 * 0x40000).from_address(self.lib.bh_ptr(4))[d], self.axi[FRAMES - 0x24000000 + NFRAMES * self.stride + 0x10000 + d]
        return f"card at {at}, plane {d & 3} (planes {pl}, order {order}): want {w:02x} got {g:02x}"

    def seed(self, s):
        self.lib.bh_seed(0, s); self.ctl.in_seq, self.ctl.in_seed, self.ctl.port_n = 0, s, 0

    def restore(self, sides=3):
        self.L_restore(sides)

    # ---- guest code
    def put(self, va, code):
        """Guest bytes into the pristine image and both memories; drops what was translated from them."""
        n = len(code); a = np.frombuffer(bytes(code), np.uint8)
        self.prist[va:va + n] = a; self.gmem[va:va + n] = a
        for i in range(n): self.axi[self.frame_off(va + i)] = code[i]
        self.lib.bh_x86_forget(va & ~0xFFF, (va + n + 0xFFF) & ~0xFFF)

    def frame_off(self, lin):
        p = lin >> 12
        return FRAMES - 0x24000000 + (NFRAMES * self.stride + lin - 0xA0000 if 0xA0 <= p < 0xB0 else (p + (4096 if self.moved[p] else 0)) * self.stride + (lin & 0xFFF))

    def arm_bytes(self, lin, n):
        return bytes(self.axi[self.frame_off(lin + i)] for i in range(n))

    def insn(self, va, mem=None):
        m = self.gmem if mem is None else mem
        return self.dec.one(m[va:va + 15].tobytes(), va) if va < (1 << 24) - 16 else None

    def path(self, st, n):
        """The instructions the reference runs from st: [(eip, Insn, regs before)], by single steps."""
        out = []; self.restore(3); self.lib.bh_seed(0, self.ctl.in_seed); s = st.copy()
        for _ in range(n):
            out.append((s.eip, self.insn(s.eip), s.r[:]))
            s, e = self.x86(s, 1)
            if e: break
        return out

    def undefined(self, path):
        """(flags x86 leaves undefined at the end of `path`, True if one was read while undefined)."""
        u = 0; tainted = False
        for _, i, regs in path:
            if i is None: continue
            if i.tests & u: tainted = True
            d, un = flag_effect(i, regs); u = (u & ~d) | un
        return u, tainted

    def dead(self, eip, regs):
        """Flags the code from `eip` on writes before it reads them: a translator that has
        stopped there may leave them as they were."""
        dead = read = 0
        for _ in range(12):
            i = self.insn(eip)
            if i is None: break
            read |= i.tests & ~dead
            if i.mn[0] == "j" or i.mn.split()[-1] in ("call", "ret", "retf", "iretd", "int", "loop", "loope", "loopne"): break
            if i.ops and i.ops[-1].type == X.X86_OP_REG and i.mn in SHL + ("rol", "ror", "rcl", "rcr", "shld", "shrd"):
                eip += i.size; continue         # a count of 0 keeps them all: it ends nothing, and hides nothing
            d, un = flag_effect(i, regs); dead |= (d | un) & ~read; eip += i.size
        return dead

    # ---- reports
    def dis_guest(self, va, end=None, count=40, mark=None, mem=None):
        out = []
        while count and (end is None or va < end):
            i = self.insn(va, mem); m = self.gmem if mem is None else mem
            sz = i.size if i else 1
            out.append(f"  {'>' if va == mark else ' '} {va:08x}  {m[va:va + sz].tobytes().hex():20s} {i.text if i else '??'}")
            va += sz; count -= 1
        return "\n".join(out)

    def dis_arm(self, entry, nbytes):
        a = entry & ~1; code = bytes(self.axi[a - 0x24000000:a - 0x24000000 + nbytes]); out = []; o = 0
        while o < nbytes:
            i = next(self.dec.arm.disasm(code[o:o + 4], a + o, 1), None)
            if i is None:
                out.append(f"    {a + o:08x}  {code[o:o + 2].hex():10s} .short"); o += 2; continue
            t = f"{i.mnemonic} {i.op_str}"
            if i.mnemonic.split(".")[0] in ("b", "bl", "beq", "bne", "bls", "bhi", "blo", "bhs", "bmi", "bpl", "bge", "blt", "bgt", "ble", "bvs", "bvc", "cbz", "cbnz"):
                try: t += f"   <{self.where(int(i.op_str.split('#')[-1], 16))}>"
                except ValueError: pass
            out.append(f"    {a + o:08x}  {code[o:o + i.size].hex():10s} {t}"); o += i.size
        return "\n".join(out)


class ArmFault(Exception):
    def __init__(self, b, doing):
        r = b.ar; why = {BADMEM: f"access to {r.bad_addr:08x} (size {r.bad_size}, Unicorn type {r.bad_type})", ERR: f"Unicorn error {r.uc_err}"}.get(r.status, "")
        regs = (C.c_uint32 * 17)(); b.lib.bh_arm_regs(regs)
        self.guest_addr = r.bad_addr
        super().__init__(f"ARM side stopped while {doing}: {why} at pc={r.bad_eip:08x} <{b.where(r.bad_eip)}>\n    " +
                         " ".join(f"r{i}={v:08x}" for i, v in enumerate(regs[:13])) + f"\n    sp={regs[13]:08x} lr={regs[14]:08x} <{b.where(regs[14])}> xpsr={regs[16]:08x}")


class GuestFault(Exception):
    """The translated code left through x86_interp_mem_fault."""
