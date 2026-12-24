"""x86gen -- random 32-bit x86 for `bench.py forms`: a small encoder and a
table of instruction forms.

FORMS maps a name ("add r32,m") to a generator taking a Ctx; it returns bytes,
or None when this Ctx cannot give it a sensible operand (EAX is a pointer here
and the form writes EAX). Ctx splits the registers of one snippet: P point into
memory, I are small indices, D are free. Only D (and ESP by pushes and pops) is
written, so every address stays valid whatever ran before.
"""
import random

ALU = ("add", "or", "adc", "sbb", "and", "sub", "xor", "cmp")
SHF = ("rol", "ror", "rcl", "rcr", "shl", "shr", "sal", "sar")
CC = ("o", "no", "b", "ae", "e", "ne", "be", "a", "s", "ns", "p", "np", "l", "ge", "le", "g")
CF, PF, ZF, SF, OF = 1, 4, 0x40, 0x80, 0x800
CC_FLAGS = (OF, OF, CF, CF, ZF, ZF, CF | ZF, CF | ZF, SF, SF, PF, PF, SF | OF, SF | OF, SF | OF | ZF, SF | OF | ZF)
ALL = CF | PF | ZF | SF | OF
EDGE = (0, 1, 2, 0x7F, 0x80, 0xFF, 0x7FFF, 0x8000, 0xFFFF, 0x7FFFFFFF, 0x80000000, 0xFFFFFFFF, 0xFFFFFF80, 0xFFFFFFFE)


def le(v, n):
    return (v & ((1 << (8 * n)) - 1)).to_bytes(n, "little")


class Ctx:
    def __init__(self, r, ptr):
        """ptr(r): a random valid data address."""
        self.r, self.ptr = r, ptr; regs = [0, 1, 2, 3, 5, 6, 7]; r.shuffle(regs)
        self.P, self.I, self.D = regs[:2], regs[2:3], regs[3:]
        self.undef = 0            # flags x86 may have left undefined here

    # ---- operands
    def d32(self): return self.r.choice(self.D)
    def s32(self): return self.r.choice(self.D) if self.r.random() < .7 else self.r.randrange(8)
    def d8(self):
        c = [q for q in range(8) if (q & 3) in self.D]
        return self.r.choice(c) if c else None
    def s8(self): return self.r.randrange(8)
    def dn(self, w): return self.d8() if w == 8 else self.d32()
    def sn(self, w): return self.s8() if w == 8 else self.s32()

    def imm(self, n):
        k = self.r.random()
        return le(self.r.choice(EDGE) if k < .4 else self.r.randrange(256) if k < .7 else self.r.getrandbits(32), n)

    def mem(self, reg):
        """ModRM + SIB + displacement of a random addressing shape."""
        r = self.r; k = r.random(); p = r.choice(self.P); i = self.I[0]
        small = r.choice((0, 0, r.randrange(-128, 128), r.randrange(-128, 128) & ~3, r.randrange(-0x800, 0x800)))
        if k < .34: b, x, s, d = p, None, 0, small
        elif k < .52: b, x, s, d = p, i, r.randrange(4), small
        elif k < .60: b, x, s, d = i, p, 0, small
        elif k < .72: b, x, s, d = None, None, 0, self.ptr(r)
        elif k < .82: b, x, s, d = None, i, r.randrange(4), self.ptr(r)
        elif k < .88: b, x, s, d = i, None, 0, self.ptr(r)
        elif k < .95: b, x, s, d = 4, (i if r.random() < .4 else None), r.randrange(4), r.choice((0, 4, 8, r.randrange(-64, 64), r.randrange(0x400)))
        else: b, x, s, d = self.P[0], self.P[1], 0, small
        big = r.random() < .08
        return self.modrm(reg, b, x, s, d, big, r.random() < .05)

    @staticmethod
    def modrm(reg, b, x, s, d, big=False, sib=False):
        reg = (reg & 7) << 3
        if b is None and x is None:
            return bytes((reg | 4, 0x25)) + le(d, 4) if sib else bytes((reg | 5,)) + le(d, 4)
        if b is None: return bytes((reg | 4, s << 6 | x << 3 | 5)) + le(d, 4)
        if d == 0 and b != 5 and not big: mod, dd = 0, b""
        elif -128 <= d < 128 and not big: mod, dd = 0x40, le(d, 1)
        else: mod, dd = 0x80, le(d, 4)
        if x is None and b != 4 and not sib: return bytes((mod | reg | b,)) + dd
        return bytes((mod | reg | 4, s << 6 | (4 if x is None else x) << 3 | b)) + dd

    def rm(self, reg, w, dst):
        """r/m: a memory shape (m) or a register, in the name's order."""
        return self.mem(reg)


def r_(reg, rm): return bytes((0xC0 | (reg & 7) << 3 | rm,))
def px(w): return b"\x66" if w == 16 else b""


FORMS = {}; WEIGHT = {}; USES = {}; UNDEF = {}      # name -> generator, weight, flags read, flags possibly left undefined


def form(name, weight=1.0, uses=0, undef=0):
    def deco(f): FORMS[name] = f; WEIGHT[name] = weight; USES[name] = uses; UNDEF[name] = undef; return f
    return deco


def _alu(o, n, w):
    wr = n != "cmp"; use = CF if n in ("adc", "sbb") else 0; op = o * 8 + (0 if w == 8 else 1); k = {8: "8", 16: "16", 32: "32"}[w]; W = 3 if w == 32 else 1
    def dreg(c): return c.dn(w) if wr else c.sn(w)
    @form(f"{n} r{k},r{k}", W, use)
    def f(c):
        d = dreg(c); s = c.sn(w)
        if d is None: return None
        return px(w) + (bytes((op,)) + r_(s, d) if c.r.random() < .5 else bytes((op + 2,)) + r_(d, s))
    @form(f"{n} r{k},m", W, use)
    def f(c):
        d = dreg(c)
        return None if d is None else px(w) + bytes((op + 2,)) + c.mem(d)
    @form(f"{n} m,r{k}", W, use)
    def f(c): return px(w) + bytes((op,)) + c.mem(c.sn(w))
    @form(f"{n} r{k},i", W, use)
    def f(c):
        d = dreg(c)
        if d is None: return None
        if d == 0 and c.r.random() < .5: return px(w) + bytes((o * 8 + (4 if w == 8 else 5),)) + c.imm(w // 8)
        if w != 8 and c.r.random() < .5: return px(w) + b"\x83" + r_(o, d) + c.imm(1)
        return px(w) + (b"\x80" if w == 8 else b"\x81") + r_(o, d) + c.imm(w // 8)
    @form(f"{n} m,i{k}", W, use)
    def f(c):
        if w != 8 and c.r.random() < .5: return px(w) + b"\x83" + c.mem(o) + c.imm(1)
        return px(w) + (b"\x80" if w == 8 else b"\x81") + c.mem(o) + c.imm(w // 8)


for _o, _n in enumerate(ALU):
    for _w in (8, 16, 32): _alu(_o, _n, _w)


def _width(w):
    b8 = 0 if w == 8 else 1; k = str(w); W = 3 if w == 32 else 1
    @form(f"test r{k},r{k}", W)
    def f(c): return px(w) + bytes((0x84 + b8,)) + r_(c.sn(w), c.sn(w))
    @form(f"test r{k},r{k} same", W)
    def f(c): d = c.sn(w); return px(w) + bytes((0x84 + b8,)) + r_(d, d)
    @form(f"test m,r{k}", W)
    def f(c): return px(w) + bytes((0x84 + b8,)) + c.mem(c.sn(w))
    @form(f"test r{k},i", W)
    def f(c):
        d = c.sn(w)
        if d == 0 and c.r.random() < .5: return px(w) + bytes((0xA8 + b8,)) + c.imm(w // 8)
        return px(w) + bytes((0xF6 + b8,)) + r_(0, d) + c.imm(w // 8)
    @form(f"test m,i{k}", W)
    def f(c): return px(w) + bytes((0xF6 + b8,)) + c.mem(0) + c.imm(w // 8)
    @form(f"mov r{k},r{k}", W)
    def f(c):
        d, s = c.dn(w), c.sn(w)
        if d is None: return None
        return px(w) + (bytes((0x88 + b8,)) + r_(s, d) if c.r.random() < .5 else bytes((0x8A + b8,)) + r_(d, s))
    @form(f"mov r{k},m", 2 * W)
    def f(c):
        d = c.dn(w)
        if d is None: return None
        if d == 0 and c.r.random() < .3: return px(w) + bytes((0xA0 + b8,)) + le(c.ptr(c.r), 4)
        return px(w) + bytes((0x8A + b8,)) + c.mem(d)
    @form(f"mov m,r{k}", 2 * W)
    def f(c):
        s = c.sn(w)
        if s == 0 and c.r.random() < .3: return px(w) + bytes((0xA2 + b8,)) + le(c.ptr(c.r), 4)
        return px(w) + bytes((0x88 + b8,)) + c.mem(s)
    @form(f"mov r{k},i", W)
    def f(c):
        d = c.dn(w)
        if d is None: return None
        if c.r.random() < .8: return px(w) + bytes(((0xB0 if w == 8 else 0xB8) + d,)) + c.imm(w // 8)
        return px(w) + bytes((0xC6 + b8,)) + r_(0, d) + c.imm(w // 8)
    @form(f"mov m,i{k}", W)
    def f(c): return px(w) + bytes((0xC6 + b8,)) + c.mem(0) + c.imm(w // 8)
    @form(f"xchg r{k},r{k}", .5)
    def f(c):
        d, s = c.dn(w), c.dn(w)
        if d is None or s is None: return None
        if w != 8 and d == 0 and c.r.random() < .5: return px(w) + bytes((0x90 + s,))
        return px(w) + bytes((0x86 + b8,)) + r_(d, s)
    @form(f"xchg m,r{k}", .5)
    def f(c):
        d = c.dn(w)
        return None if d is None else px(w) + bytes((0x86 + b8,)) + c.mem(d)
    for e, n in enumerate(("inc", "dec")):
        @form(f"{n} r{k}", W)
        def f(c, e=e):
            d = c.dn(w)
            if d is None: return None
            if w != 8 and c.r.random() < .8: return px(w) + bytes((0x40 + 8 * e + d,))
            return px(w) + bytes((0xFE + b8,)) + r_(e, d)
        @form(f"{n} m{k}", W)
        def f(c, e=e): return px(w) + bytes((0xFE + b8,)) + c.mem(e)
    for e, n in ((2, "not"), (3, "neg")):
        @form(f"{n} r{k}", W)
        def f(c, e=e):
            d = c.dn(w)
            return None if d is None else px(w) + bytes((0xF6 + b8,)) + r_(e, d)
        @form(f"{n} m{k}", .5)
        def f(c, e=e): return px(w) + bytes((0xF6 + b8,)) + c.mem(e)
    for e, n in ((4, "mul"), (5, "imul")):
        @form(f"{n} r{k}", W, undef=SF | ZF | PF)
        def f(c, e=e): return px(w) + bytes((0xF6 + b8,)) + r_(e, c.sn(w)) if 0 in c.D and (w == 8 or 2 in c.D) else None
        @form(f"{n} m{k}", W, undef=SF | ZF | PF)
        def f(c, e=e): return px(w) + bytes((0xF6 + b8,)) + c.mem(e) if 0 in c.D and (w == 8 or 2 in c.D) else None
    for e, n in ((6, "div"), (7, "idiv")):
        def dv(c, e, tail):
            if 0 not in c.D or (w != 8 and 2 not in c.D): return None
            pre = px(w) + (b"\x98" if w == 8 else b"\x99") if e == 7 or c.r.random() < .1 else b"\xB4\x00" if w == 8 else b"\x31\xD2"
            if w == 8 and e == 7: pre = b"\x66\x98"
            if c.r.random() < .1: pre = b""                 # any dividend: mostly a divide error
            return pre + px(w) + bytes((0xF6 + b8,)) + tail
        @form(f"{n} r{k}", W, undef=ALL)
        def f(c, e=e, dv=dv): return dv(c, e, r_(e, c.sn(w)))
        @form(f"{n} m{k}", W, undef=ALL)
        def f(c, e=e, dv=dv): return dv(c, e, c.mem(e))
    for e, n in enumerate(SHF):
        W2 = W if n in ("shl", "shr", "sar") else .3; use = CF if n in ("rcl", "rcr") else 0
        U1 = 0 if w == 32 or n in ("rol", "ror", "rcl", "rcr", "sar") else CF
        @form(f"{n} r{k},1", W2, use)
        def f(c, e=e):
            d = c.dn(w)
            return None if d is None else px(w) + bytes((0xD0 + b8,)) + r_(e, d)
        @form(f"{n} r{k},i", 2 * W2, use, OF | U1)
        def f(c, e=e):
            d = c.dn(w)
            return None if d is None else px(w) + bytes((0xC0 + b8,)) + r_(e, d) + bytes((c.r.choice((c.r.randrange(1, w), c.r.randrange(32), c.r.randrange(256))),))
        @form(f"{n} r{k},cl", 2 * W2, use, OF | U1)
        def f(c, e=e):
            d = c.dn(w)
            return None if d is None else px(w) + bytes((0xD2 + b8,)) + r_(e, d)
        @form(f"{n} m{k},1", W2, use)
        def f(c, e=e): return px(w) + bytes((0xD0 + b8,)) + c.mem(e)
        @form(f"{n} m{k},i", W2, use, OF | U1)
        def f(c, e=e): return px(w) + bytes((0xC0 + b8,)) + c.mem(e) + bytes((c.r.choice((c.r.randrange(1, w), c.r.randrange(32))),))
        @form(f"{n} m{k},cl", W2, use, OF | U1)
        def f(c, e=e): return px(w) + bytes((0xD2 + b8,)) + c.mem(e)
    if w == 8: return
    @form(f"lea r{k},m", 2 * W)
    def f(c):
        d = c.d32()
        if c.r.random() < .5:       # any register, any scale: it does not touch memory
            x = c.r.choice((None, 0, 1, 2, 3, 5, 6, 7)); return px(w) + b"\x8D" + c.modrm(d, c.r.choice((None, *range(8))), x, c.r.randrange(4), c.r.choice((0, c.r.randrange(-128, 128), c.r.getrandbits(32) - (1 << 31))))
        return px(w) + b"\x8D" + c.mem(d)
    @form(f"imul r{k},r{k}", W, undef=SF | ZF | PF)
    def f(c): return px(w) + b"\x0F\xAF" + r_(c.d32(), c.s32())
    @form(f"imul r{k},m", W, undef=SF | ZF | PF)
    def f(c): return px(w) + b"\x0F\xAF" + c.mem(c.d32())
    @form(f"imul r{k},r{k},i", W, undef=SF | ZF | PF)
    def f(c): return px(w) + (b"\x6B" + r_(c.d32(), c.s32()) + c.imm(1) if c.r.random() < .6 else b"\x69" + r_(c.d32(), c.s32()) + c.imm(w // 8))
    @form(f"imul r{k},m,i", W, undef=SF | ZF | PF)
    def f(c): return px(w) + (b"\x6B" + c.mem(c.d32()) + c.imm(1) if c.r.random() < .6 else b"\x69" + c.mem(c.d32()) + c.imm(w // 8))
    for op, n in ((0xA4, "shld"), (0xAC, "shrd")):
        U = ALL if w == 16 else OF
        @form(f"{n} r{k},r{k},i", W, undef=U)
        def f(c, op=op): return px(w) + bytes((0x0F, op)) + r_(c.s32(), c.d32()) + bytes((c.r.randrange(w) if c.r.random() < .9 else c.r.randrange(256),))
        @form(f"{n} m,r{k},i", W * .5, undef=U)
        def f(c, op=op): return px(w) + bytes((0x0F, op)) + c.mem(c.s32()) + bytes((c.r.randrange(w),))
        @form(f"{n} r{k},r{k},cl", W, undef=U)
        def f(c, op=op): return px(w) + bytes((0x0F, op + 1)) + r_(c.s32(), c.d32())
        @form(f"{n} m,r{k},cl", W * .5, undef=U)
        def f(c, op=op): return px(w) + bytes((0x0F, op + 1)) + c.mem(c.s32())
    for op, n in ((0xB6, "movzx"), (0xBE, "movsx")):
        @form(f"{n} r{k},r8", W)
        def f(c, op=op): return px(w) + bytes((0x0F, op)) + r_(c.d32(), c.s8())
        @form(f"{n} r{k},m8", W)
        def f(c, op=op): return px(w) + bytes((0x0F, op)) + c.mem(c.d32())
        if w == 32:
            @form(f"{n} r32,r16", W)
            def f(c, op=op): return bytes((0x0F, op + 1)) + r_(c.d32(), c.s32())
            @form(f"{n} r32,m16", W)
            def f(c, op=op): return bytes((0x0F, op + 1)) + c.mem(c.d32())
    for e, n in ((0xA3, "bt"), (0xAB, "bts"), (0xB3, "btr"), (0xBB, "btc")):
        @form(f"{n} r{k},r{k}", .3, undef=OF | SF | PF)
        def f(c, e=e): return px(w) + bytes((0x0F, e)) + r_(c.s32(), c.d32())
        @form(f"{n} r{k},i", .3, undef=OF | SF | PF)
        def f(c, e=e): return px(w) + b"\x0F\xBA" + r_(4 + (e >> 3 & 3), c.d32()) + bytes((c.r.randrange(32),))
        @form(f"{n} m{k},i", .3, undef=OF | SF | PF)
        def f(c, e=e): return px(w) + b"\x0F\xBA" + c.mem(4 + (e >> 3 & 3)) + bytes((c.r.randrange(32),))
        @form(f"{n} m{k},r", .2, undef=OF | SF | PF)
        def f(c, e=e): return px(w) + bytes((0x0F, e)) + c.mem(c.I[0])      # a small bit index: the reference reads beyond the operand
    for e, n in ((0xBC, "bsf"), (0xBD, "bsr")):
        @form(f"{n} r{k},r{k}", .3, undef=ALL & ~ZF)
        def f(c, e=e): return px(w) + bytes((0x0F, e)) + r_(c.d32(), c.s32())
        @form(f"{n} r{k},m", .3, undef=ALL & ~ZF)
        def f(c, e=e): return px(w) + bytes((0x0F, e)) + c.mem(c.d32())
    @form(f"push r{k}", 2 * W)
    def f(c): return px(w) + bytes((0x50 + c.r.randrange(8),))
    @form(f"pop r{k}", 2 * W)
    def f(c): return px(w) + bytes((0x58 + c.d32(),))
    @form(f"push m{k}", W)
    def f(c): return px(w) + b"\xFF" + c.mem(6)
    @form(f"pop m{k}", W)
    def f(c): return px(w) + b"\x8F" + c.mem(0)
    @form(f"push i{k}", W)
    def f(c): return px(w) + (b"\x6A" + c.imm(1) if c.r.random() < .5 else b"\x68" + c.imm(w // 8))
    @form(f"cbw{k}", W)
    def f(c): return px(w) + b"\x98" if 0 in c.D else None
    @form(f"cwd{k}", W)
    def f(c): return px(w) + b"\x99" if 2 in c.D else None


for _w in (8, 16, 32): _width(_w)

for _i, _n in enumerate(CC):
    def _mk(i, n):
        @form(f"set{n} r8", .5, CC_FLAGS[i])
        def f(c):
            d = c.d8()
            return None if d is None else bytes((0x0F, 0x90 + i)) + r_(c.r.randrange(8), d)
        @form(f"set{n} m8", .2, CC_FLAGS[i])
        def f(c): return bytes((0x0F, 0x90 + i)) + c.mem(0)
    _mk(_i, _n)

for _n, _b, _u in (("nop", b"\x90", 0), ("clc", b"\xF8", 0), ("stc", b"\xF9", 0), ("cmc", b"\xF5", CF), ("cld", b"\xFC", 0),
                   ("lahf", b"\x9F", ALL & ~OF), ("sahf", b"\x9E", 0), ("pushfd", b"\x9C", ALL), ("pushad", b"\x60", 0), ("leave", b"\xC9", 0),
                   ("xlatb", b"\xD7", 0), ("salc", b"\xD6", CF)):
    def _mk(n, code, u):
        need = {"lahf": (0,), "leave": (5,), "xlatb": (0,), "salc": (0,)}.get(n, ())
        @form(n, .3, u)
        def f(c):
            if n == "leave" and 5 not in c.P: return None
            if n == "xlatb" and (3 not in c.P or 0 not in c.D): return None
            if n in ("lahf", "salc") and 0 not in c.D: return None
            return code
    _mk(_n, _b, _u)

for _n, _op in (("movs", 0xA4), ("cmps", 0xA6), ("stos", 0xAA), ("lods", 0xAC), ("scas", 0xAE)):
    for _w in (8, 16, 32):
        def _mk(n, op, w):
            code = px(w) + bytes((op + (w != 8),))
            def ok(c):
                p = [q for q, u in ((6, n in ("movs", "cmps", "lods")), (7, n != "lods")) if u]
                return all(q in c.P for q in p) and (n not in ("lods",) or 0 in c.D)
            @form(f"{n}{w}", .6)
            def f(c): return code if ok(c) else None
            @form(f"rep {n}{w}", .4)
            def f(c):
                if not ok(c) or c.I[0] != 1: return None
                return (b"\xF2" if n in ("cmps", "scas") and c.r.random() < .5 else b"\xF3") + code
        _mk(_n, _op, _w)

for _w in (8, 16, 32):
    def _mk(w):
        b8 = w != 8
        @form(f"in{w},dx", .3)
        def f(c): return px(w) + bytes((0xEC + b8,)) if 0 in c.D else None
        @form(f"in{w},i", .3)
        def f(c): return px(w) + bytes((0xE4 + b8, c.r.randrange(256))) if 0 in c.D else None
        @form(f"out dx,{w}", .3)
        def f(c): return px(w) + bytes((0xEE + b8,))
        @form(f"out i,{w}", .3)
        def f(c): return px(w) + bytes((0xE6 + b8, c.r.randrange(256)))
        @form(f"xadd r{w},r{w}", .1)
        def f(c):
            d, s = c.dn(w), c.dn(w)
            return None if d is None or s is None else px(w) + bytes((0x0F, 0xC0 + b8)) + r_(s, d)
    _mk(_w)


@form("pushfd popfd", .1, ALL)
def _f(c): return b"\x9C\x9D"


@form("popad", .05)
def _f(c): return b"\x61"


@form("std", .05)
def _f(c): return b"\xFD"


@form("cli", .05)
def _f(c): return b"\xFA"


@form("sti", .05)
def _f(c): return b"\xFB"


@form("bswap", .3)
def _f(c): return bytes((0x0F, 0xC8 + c.d32()))


PRODUCERS = [n for n in FORMS if n.split()[0] in ALU + SHF + ("test", "inc", "dec", "neg", "shld", "shrd", "mul", "imul", "bt", "bsf", "sahf", "clc", "stc", "cmc", "cmps32", "scas8", "xadd")]
NEUTRAL = [n for n in FORMS if n.split()[0] in ("mov", "lea", "push", "pop", "movzx", "movsx", "xchg", "not", "nop", "cbw32", "cwd32", "stos8", "stos32", "movs8", "lods8", "lods32", "div")
           and not UNDEF[n]]
JCC = [(f"j{n}", i) for i, n in enumerate(CC)]


def one(c, name, tries=20):
    """(bytes, name) of this form in this Ctx, or None; keeps c.undef."""
    if USES[name] & c.undef: return None
    for _ in range(tries):
        k = FORMS[name](c)
        if k is not None: break
    else: return None
    m = name.split()[0]
    if UNDEF[name]: c.undef = UNDEF[name] | (c.undef if m in SHF or m in ("shld", "shrd") else 0)
    elif m in ALU or m in ("test", "neg", "sahf") or m[:4] in ("cmps", "scas", "xadd"): c.undef = 0
    elif m in ("inc", "dec"): c.undef &= CF
    elif m in ("clc", "stc", "cmc"): c.undef &= ~CF
    elif m in SHF: c.undef = c.undef & ~(ALL if m in ("shl", "sal", "shr", "sar") else CF | OF)
    return k


def seq(c, n, names=None, weights=None):
    """n random instructions, never one that reads a flag left undefined: (bytes, [names])."""
    names = names or list(FORMS); weights = weights or [WEIGHT[x] for x in names]; out = b""; used = []
    for _ in range(200 * n):                                # with --match the only form may not go twice (LEAVE)
        if len(used) == n: break
        m = c.r.choices(names, weights)[0]; k = one(c, m, 4)
        if k: out += k; used.append(m)
    return out, used


def tail(c, r, at):
    """How a block ends. `at` is not needed: every target is relative to it."""
    k = r.random(); fwd = r.choice((r.randrange(2, 100), -r.randrange(3, 100)))
    ok = [i for i in range(16) if not CC_FLAGS[i] & c.undef]
    if k < .30: return b"\xF4", "hlt"
    if k < .60 and ok: i = r.choice(ok); return bytes((0x70 + i,)) + le(fwd, 1) + b"\xF4", "jcc8"
    if k < .72 and ok: i = r.choice(ok); return bytes((0x0F, 0x80 + i)) + le(fwd * 50, 4) + b"\xF4", "jcc32"
    if k < .77: return b"\xEB" + le(fwd, 1), "jmp8"
    if k < .80: return b"\xE9" + le(fwd * 40, 4), "jmp32"
    if k < .85: return b"\xE8" + le(fwd * 40, 4), "call"
    if k < .89: return b"\xC3" if r.random() < .7 else b"\xC2" + le(r.randrange(8) * 4, 2), "ret"
    if k < .92: return b"\xFF" + r_(2 if r.random() < .5 else 4, r.randrange(8)), "jmp/call r32"
    if k < .95: return b"\xFF" + c.mem(2 if r.random() < .5 else 4), "jmp/call m32"
    if k < .98 and not c.undef & ZF: return bytes((0xE0 + r.randrange(4),)) + le(fwd, 1) + b"\xF4", "loop"
    return b"\xF4", "hlt"
