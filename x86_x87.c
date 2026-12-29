/*
 * x86_x87.c -- the 387 escape group (D8-DF), to the depth the shipped library
 * actually demands.
 *
 * ---- Why this exists at all -----------------------------------------------
 *
 * A library-wide static scan (docs/15) found that exactly ONE title in the
 * tree computes in floating point: Dark Forces. `DF E0 9E` -- FNSTSW AX; SAHF,
 * a byte idiom that can only be x87 -- appears 32x in DF/DF.EXE and 12x in
 * DF/KEYCONFI.EXE and ZERO times anywhere else in the library. DF.EXE at
 * +0xa7608 is a genuine double-precision compare:
 *
 *     d9ee        fldz
 *     dc5d10      fcomp qword ptr [ebp+0x10]
 *     dfe0        fnstsw ax
 *     9e          sahf
 *     730a        jae ...
 *
 * Under the old `.op_esc_x87` no-coprocessor stub none of that faulted: FLDZ
 * and FCOMP did nothing, FNSTSW left AX alone, and SAHF then set the flags
 * from whatever junk was in AH. Dark Forces did not crash -- it SILENTLY TOOK
 * THE WRONG BRANCH. That is what this file replaces, and it is why a partial
 * implementation that is CORRECT is strictly better than the stub while a
 * partial implementation that is WRONG is indistinguishable from it.
 *
 * ---- THE PRECISION DECISION -- read this before filing a last-ULP bug ------
 *
 * A real x87 register is 80-bit extended (64-bit significand, 15-bit exponent).
 * THESE ARE 64-BIT DOUBLES. That is a deliberate trade and it is observable:
 *
 *   - the significand is 53 bits, not 64, so a long chain of accumulations can
 *     differ from real silicon in the last few ULPs;
 *   - the exponent range is smaller, so a value that a real 387 held as an
 *     unnormalised extended intermediate may overflow or underflow here;
 *   - FLD m80 / FSTP m80 (DB /5, DB /7) cannot round-trip a value we never
 *     held at that width, and are therefore NOT implemented (see below).
 *
 * Why take it anyway. This part is an STM32H7B0VB, whose FPv5-D16 FPU is
 * HARDWARE DOUBLE PRECISION -- the core is built `-mfpu=fpv5-d16
 * -mfloat-abi=hard` (sdk/Makefile:64-65) and SystemInit grants CP10/CP11 full
 * access, so `double` here is single VFP instructions. True 80-bit would be a
 * software significand library on the interpreter's hot path, for a title
 * whose floating point is geometry and audio mixing, not numerics. DOSBox and
 * DOSBox-X made the identical call for the identical reason, and their default
 * builds run Dark Forces. If a title ever disagrees with real hardware in the
 * last few bits, THIS PARAGRAPH IS THE ANSWER and 80-bit is the fix.
 *
 * ABI note: the interpreter's assembly holds no FP registers, so nothing has
 * to be saved across the call into here. AAPCS makes d0-d7 caller-saved (we
 * have none live) and GCC's prologue saves d8-d15 itself. Executing a VFP
 * instruction sets CONTROL.FPCA, so the exception entry that follows stacks an
 * FP frame -- with lazy stacking (the reset default) that is address space,
 * not cycles, unless the handler itself touches the FPU.
 *
 * ---- What is implemented, and what is deliberately not -------------------
 *
 * Built: the instructions Dark Forces demonstrably ISSUES, taken from a
 * census of the LE code object (`build/run/x87scan.py`'s method; see the lane
 * report). Everything with a count of 3 or more, plus the cheap neighbours
 * that sit in the same switch.
 *
 * NOT built, and each is COUNTED rather than silently ignored, in
 * `x86_x87_escapes` -- which keeps that counter's old meaning exactly ("an ESC
 * the interpreter did not execute"):
 *
 *   - (m80 load and store ARE built, rounded to double -- DOS Rally);
 *   - the IEEE exception machinery beyond the status-word bits FNSTSW needs:
 *     no exception masking, no #MF, no denormal/precision reporting. The
 *     invalid-operation flag IS raised for stack faults and for compares
 *     against a NaN, because the condition codes depend on it.
 *
 * If `x86_x87_escapes` is non-zero after a Dark Forces run, one of the above
 * was reached and the arithmetic downstream of it is wrong. That number is the
 * whole degradation story and it must be read, never inferred from silence.
 */

/* For size: the time of an x87 instruction is in the escape's way in and in the memory
   operand, and every 4 KB of code is a page of the guest's. */
#pragma GCC optimize("Os")

#include <stdint.h>
#include <string.h>

#include "cutils.h"
#include "x86_cpu.h"

/* ---- state ---------------------------------------------------------------
 *
 * A file-static, NOT a member of X86CPUState. The assembly never reads any of
 * it, so putting it in the DTCM context would spend the scarcest memory in the
 * build (5,856 B free) on something only C touches. It costs RAM_EMU .bss
 * instead: 8 doubles + 8 tags + two halfwords = 80 bytes.
 */
#define X87_TAG_VALID  0
#define X87_TAG_ZERO   1
#define X87_TAG_SPEC   2
#define X87_TAG_EMPTY  3

static double  x87_st[8];
static uint8_t x87_tag[8] = {
    X87_TAG_EMPTY, X87_TAG_EMPTY, X87_TAG_EMPTY, X87_TAG_EMPTY,
    X87_TAG_EMPTY, X87_TAG_EMPTY, X87_TAG_EMPTY, X87_TAG_EMPTY,
};
static uint16_t x87_sw;                 /* status word, TOP in bits 13:11 */
static uint16_t x87_cw = 0x037F;        /* control word, the FNINIT value  */
static uint8_t  x87_top;                /* kept out of sw; folded in on read */

/* A 64-BIT INTEGER GOES THROUGH WHOLE. FILD m64 / FISTP m64 was the fast way to copy
   memory on a Pentium, two at a time with an FXCH between, and a double keeps 53 bits of
   the 64. So the integer stays beside its register, for as long as the register holds
   what it was rounded to. */
static int64_t x87_i64[8];
static uint8_t x87_has_i64;             /* a bit for each physical register */

/* Instructions EXECUTED here. The companion to x86_x87_escapes, which keeps
   its old meaning: an ESC the interpreter did NOT execute. */
volatile uint32_t x86_x87_ops = 0;

/* WHICH escapes were not executed, not only how many: the first eight
   distinct ones as (opcode << 8 | modrm), with a count each. A memory form is
   logged with its /r field only (mod and r/m zeroed), so one instruction is
   one entry whatever it addressed. Dark Forces could not walk for want of
   FSQRT while x86_x87_escapes said 3,307 and nothing said of what. */
volatile uint16_t x86_x87_esc_op[8];
volatile uint32_t x86_x87_esc_n[8];

static int x87_escape(uint32_t op, uint32_t modrm, int is_mem)
{
    uint16_t key = (uint16_t)(((0xD8u | (op & 7u)) << 8) | (is_mem ? (modrm & 0x38u) : (modrm & 0xFFu)));
    unsigned i;
    x86_x87_escapes++;
    for (i = 0; i < 8; i++) {
        if (x86_x87_esc_n[i] == 0) x86_x87_esc_op[i] = key;
        if (x86_x87_esc_op[i] == key) { x86_x87_esc_n[i]++; break; }
    }
    return 1;
}

/* Status-word condition-code bits. These are the whole point of the file: the
   FNSTSW AX / SAHF idiom moves C0 -> CF, C2 -> PF and C3 -> ZF, which is how
   every x87 compare becomes a conditional branch. */
#define SW_IE   0x0001                  /* invalid operation                */
#define SW_ZE   0x0004                  /* division by zero                 */
#define SW_SF   0x0040                  /* the stack, over or under         */
#define SW_C0   0x0100
#define SW_C1   0x0200
#define SW_C2   0x0400
#define SW_C3   0x4000
#define SW_CC   (SW_C0 | SW_C1 | SW_C2 | SW_C3)

static inline double *st_ref(unsigned i)  { return &x87_st[(x87_top + i) & 7]; }
static inline uint8_t *tag_ref(unsigned i) { return &x87_tag[(x87_top + i) & 7]; }

static void x87_set_tag(unsigned i, double v)
{
    uint8_t t = X87_TAG_VALID;
    if (v == 0.0)
        t = X87_TAG_ZERO;
    else if (!(v == v) || v * 0.5 == v)  /* NaN, or an infinity */
        t = X87_TAG_SPEC;
    *tag_ref(i) = t;
}

static void x87_push(double v)
{
    x87_top = (uint8_t)((x87_top - 1) & 7);
    if (*tag_ref(0) != X87_TAG_EMPTY)
        x87_sw |= SW_IE | SW_SF | SW_C1; /* stack overflow */
    x87_has_i64 &= (uint8_t)~(1u << x87_top);
    *st_ref(0) = v;
    x87_set_tag(0, v);
}

static void x87_pop(void)
{
    if (*tag_ref(0) == X87_TAG_EMPTY)
        x87_sw = (uint16_t)((x87_sw & ~SW_C1) | SW_IE | SW_SF);   /* stack underflow */
    *tag_ref(0) = X87_TAG_EMPTY;
    x87_top = (uint8_t)((x87_top + 1) & 7);
}

/*
 * FCOM's condition codes. This is the table the whole lane exists for, so it
 * is written out rather than derived:
 *
 *   ST(0) > src        C3 C2 C0 = 0 0 0
 *   ST(0) < src        C3 C2 C0 = 0 0 1
 *   ST(0) = src        C3 C2 C0 = 1 0 0
 *   unordered (a NaN)  C3 C2 C0 = 1 1 1, and IE is raised
 *
 * After FNSTSW AX; SAHF that becomes CF=C0, ZF=C3, PF=C2 -- i.e. exactly the
 * flags a CMP would have left, which is why JB/JE/JA read correctly and why
 * the unordered case (CF=ZF=PF=1) looks like "below" to a JAE. C1 is cleared
 * on a compare that is not a stack fault.
 */
static void x87_compare(double a, double b)
{
    x87_sw &= (uint16_t)~SW_CC;
    if (!(a == a) || !(b == b)) {                  /* either operand is NaN */
        x87_sw |= SW_C0 | SW_C2 | SW_C3 | SW_IE;
    } else if (a > b) {
        /* all three clear */
    } else if (a < b) {
        x87_sw |= SW_C0;
    } else {
        x87_sw |= SW_C3;
    }
}

/* Unaligned by construction: the guest chooses the address. A packed member is the load
   itself; this build turns memcpy(p, q, 4) into a call. */
typedef struct __attribute__((packed)) { uint16_t v; } x87_u16;
typedef struct __attribute__((packed)) { uint32_t v; } x87_u32;
typedef struct __attribute__((packed)) { uint32_t lo, hi; } x87_u64;
typedef union { double d; uint32_t w[2]; uint64_t u; int64_t i; } x87_bits;
static uint32_t load_u32(const void *p) { return ((const x87_u32 *)p)->v; }
static int32_t load_i32(const void *p)  { return (int32_t)load_u32(p); }
static int32_t load_i16(const void *p)  { return (int16_t)((const x87_u16 *)p)->v; }
static void store_u32(void *p, uint32_t v) { ((x87_u32 *)p)->v = v; }
static void store_u16(void *p, uint32_t v) { ((x87_u16 *)p)->v = (uint16_t)v; }

static double load_f32(const void *p)
{
    union { float f; uint32_t u; } b;
    b.u = load_u32(p);
    return (double)b.f;
}

static x87_bits load_64(const void *p)
{
    x87_bits b;
    b.w[0] = ((const x87_u64 *)p)->lo;
    b.w[1] = ((const x87_u64 *)p)->hi;
    return b;
}

static void store_64(void *p, x87_bits b)
{
    ((x87_u64 *)p)->lo = b.w[0];
    ((x87_u64 *)p)->hi = b.w[1];
}

static double load_f64(const void *p)  { return load_64(p).d; }
static int64_t load_i64(const void *p) { return load_64(p).i; }

static void store_f32(void *p, double v)
{
    union { float f; uint32_t u; } b;
    b.f = (float)v;
    store_u32(p, b.u);
}

static void store_f64(void *p, double v) { store_64(p, (x87_bits){ .d = v }); }

/* 64-BIT INTEGER <-> DOUBLE WITHOUT libgcc. A cast pulls in __aeabi_l2d and
   __aeabi_d2lz, and those bring the whole soft-float add/subtract with them:
   ~970 B of RAM_EMU (measured, 2026-11-21) for FILD m64 and FISTP m64. The FPU
   converts 32 bits at a time, and both halves are exact: hi * 2^32 has no
   rounding, and the one add rounds the true sum once, as the cast would. */
#define X87_2P32 4294967296.0
static double i64_to_double(int64_t v)
{
    return (double)(int32_t)(v >> 32) * X87_2P32 + (double)(uint32_t)v;
}

/* r is already an integer in [-2^63, 2^63): store_int() checked. */
static int64_t double_to_i64(double r)
{
    double a = r < 0.0 ? -r : r;
    uint32_t hi = (uint32_t)(a * (1.0 / X87_2P32));    /* exact, truncates */
    uint32_t lo = (uint32_t)(a - (double)hi * X87_2P32);
    uint64_t u = ((uint64_t)hi << 32) | lo;
    return (int64_t)(r < 0.0 ? 0u - u : u);
}

/* Round to integer under the control word's RC field (bits 11:10):
   0 nearest-even, 1 down, 2 up, 3 truncate toward zero. FIST/FISTP and
   FRNDINT all obey it; getting this wrong is a silent off-by-one in every
   float-to-int conversion the guest makes, which for Dark Forces is 109 static
   FISTP sites. */
static double x87_round_int(double v)
{
    /* No integer cast anywhere in here, deliberately. `(double)(int64_t)v` is
       __aeabi_d2lz plus __floatdidf out of libgcc -- several hundred bytes of
       RAM_EMU (dos_core.ld puts .text in RAM_EMU, so code IS pager frames) for
       something the FPU does in one instruction. Adding and then subtracting
       2^52 forces every bit below the units place off the end of the
       significand under the FPU's own rounding mode, which is round-to-nearest
       -EVEN -- exactly the x87 default. Values at or above 2^52 are already
       integers and are returned untouched. */
    const double BIG = 4503599627370496.0;             /* 2^52 */
    double m = v < 0.0 ? -v : v;
    double r;

    if (!(m < BIG))                                    /* also catches NaN/inf */
        return v;
    r = v < 0.0 ? (v - BIG) + BIG : (v + BIG) - BIG;   /* nearest-even         */
    switch ((x87_cw >> 10) & 3) {
    case 1: if (r > v) r -= 1.0; break;                /* toward -inf          */
    case 2: if (r < v) r += 1.0; break;                /* toward +inf          */
    case 3:                                            /* toward zero          */
        if (v < 0.0) { if (r < v) r += 1.0; }
        else         { if (r > v) r -= 1.0; }
        break;
    default: break;                                    /* nearest-even         */
    }
    return r;
}

/* The x87 "integer indefinite": what a conversion that cannot be represented
   stores, and what the guest sees instead of a wrapped value. */
static void store_int(void *p, unsigned bytes, double v)
{
    const double r = x87_round_int(v);
    const double lim = bytes == 2 ? 32768.0 : bytes == 4 ? 2147483648.0 : 9223372036854775808.0;
    x87_bits x;

    if (!(r >= -lim && r < lim)) {                 /* a NaN too */
        x87_sw |= SW_IE;
        x.u = 0x8000000000000000ull;
        if (bytes != 8)
            x.w[0] = bytes == 2 ? 0x8000u : 0x80000000u;
    } else if (bytes == 8) {
        x.i = double_to_i64(r);
    } else {
        x.w[0] = (uint32_t)(int32_t)r;
    }
    if (bytes == 2)
        store_u16(p, x.w[0]);
    else if (bytes == 4)
        store_u32(p, x.w[0]);
    else
        store_64(p, x);
}

/* The eight arithmetic sub-opcodes, shared by every escape that has them.
   `rev` swaps the operands, which is how the DC/DE register forms encode
   FSUB/FSUBR and FDIV/FDIVR the other way round from the D8/DC memory forms. */
/* sqrt of a non-negative double. The core is built for the FPv5-D16 and this
 * is one VSQRT.F64, correctly rounded. The tier-1 test core is built WITHOUT
 * an FPU, where it is Newton's iteration from an exponent-halving seed --
 * exact for the perfect squares the fuzz grades, within an ULP otherwise, and
 * never what a console runs. */
static double x87_sqrt(double a)
{
#if defined(__ARM_FP) && (__ARM_FP & 8)
    double r;
    __asm__ volatile ("vsqrt.f64 %P0, %P1" : "=w"(r) : "w"(a));
    return r;
#else
    union { double d; uint64_t u; } v;
    double r;
    int i;
    if (a == 0.0 || a != a || a > 1.7e308) return a;
    v.d = a;
    v.u = (v.u >> 1) + (0x3FF0000000000000ull >> 1);
    r = v.d;
    for (i = 0; i < 6; i++) r = 0.5 * (r + a / r);
    return r;
#endif
}

/* ---- sine, cosine, arctangent ---------------------------------------------
 *
 * Written out here rather than pulled from libm: newlib's sin/cos/atan2 with
 * their reduction tables are several KB of RAM_EMU, i.e. pager frames taken
 * from every title, for the one title that issues them. Dark Forces takes each
 * wall's ANGLE with FPATAN while a level loads (1,280 in level 1) and turns
 * the result into a 14-bit angle, so what it needs is ~1e-5 rad; these are
 * good to about 1e-15 over the arguments a game produces. NOT the 387's
 * 66-bit pi: an argument of 1e15 radians reduces differently on silicon.
 */
#define X87_PI    3.14159265358979323846
#define X87_PI_2  1.57079632679489661923

/* atan on [0, tan(pi/8)], the odd Maclaurin series: z = t*t <= 0.1716, so 22
   terms end below 1e-18. */
static double x87_atan_small(double t)
{
    double z = t * t, r = 0.0;
    int k;
    for (k = 21; k >= 0; k--) {
        double c = 1.0 / (double)(2 * k + 1);
        r = r * z + ((k & 1) ? -c : c);
    }
    return r * t;
}

static double x87_atan2(double y, double x)
{
    double ay = y < 0.0 ? -y : y, ax = x < 0.0 ? -x : x, t, r;
    if (y != y || x != x) return y + x;
    if (ay == 0.0 && ax == 0.0) r = 0.0;
    else {
        int swap = ay > ax;
        t = swap ? ax / ay : ay / ax;                  /* 0..1            */
        if (t > 0.41421356237309504880)                /* > tan(pi/8)     */
            r = X87_PI / 4 + x87_atan_small((t - 1.0) / (t + 1.0));
        else
            r = x87_atan_small(t);
        if (swap) r = X87_PI_2 - r;
    }
    if (x < 0.0 || (x == 0.0 && (1.0 / x) < 0.0)) r = X87_PI - r;
    return y < 0.0 || (y == 0.0 && (1.0 / y) < 0.0) ? -r : r;
}

/* sin and cos of x, |x| < 2^63 (the 387's own limit; the caller sets C2
   beyond it). Reduced by the nearest multiple of pi/2, with pi/2 split in two
   so the subtraction keeps its low bits, then the Maclaurin series on
   [-pi/4, pi/4]. */
static void x87_sincos(double x, double *sn, double *cs)
{
    const double BIG = 4503599627370496.0;             /* 2^52: see x87_round_int */
    double q = x * 0.63661977236758134308;             /* x * 2/pi        */
    double n = q < 0.0 ? (q - BIG) + BIG : (q + BIG) - BIG;
    double r = (x - n * 1.57079632673412561417) - n * 6.07710050650619224932e-11;
    double h = n * 0.25;
    double quad = n - 4.0 * (h < 0.0 ? (h - BIG) + BIG : (h + BIG) - BIG);  /* -2..2 */
    double z = r * r, s = 1.0, c = 1.0, t;
    int k;
    for (k = 11; k >= 1; k--) {                        /* Maclaurin, nested */
        s = 1.0 - z * s / (double)((2 * k) * (2 * k + 1));
        c = 1.0 - z * c / (double)((2 * k - 1) * (2 * k));
    }
    s *= r;
    if (quad == 1.0)       { t = s; s = c;  c = -t; }
    else if (quad == -1.0) { t = s; s = -c; c = t;  }
    else if (quad != 0.0)  { s = -s; c = -c; }
    *sn = s; *cs = c;
}

static double x87_arith(unsigned sub, double a, double b)
{
    if (sub >= 6) {
        const double n = sub == 6 ? a : b, d = sub == 6 ? b : a;
        if (d == 0.0 && n == n)
            x87_sw |= n == 0.0 ? SW_IE : SW_ZE;
    }
    switch (sub) {
    case 0: return a + b;                          /* FADD  */
    case 1: return a * b;                          /* FMUL  */
    case 4: return a - b;                          /* FSUB  */
    case 5: return b - a;                          /* FSUBR */
    case 6: return a / b;                          /* FDIV  */
    case 7: return b / a;                          /* FDIVR */
    default: return a;                             /* 2/3 are FCOM/FCOMP */
    }
}

void x86_x87_init(void)
{
    unsigned i;
    x87_sw = 0;
    x87_cw = 0x037F;
    x87_top = 0;
    x87_has_i64 = 0;
    for (i = 0; i < 8; i++) {
        x87_st[i] = 0.0;
        x87_tag[i] = X87_TAG_EMPTY;
    }
}

/* The status word as the guest sees it: TOP folded into bits 13:11. */
uint16_t x86_x87_status(void)
{
    /* Error summary and busy: only for an exception the control word lets out. */
    return (uint16_t)((x87_sw & 0x477Fu) | ((unsigned)x87_top << 11) |
                      ((x87_sw & ~x87_cw & 0x3Fu) ? 0x8080u : 0u));
}

/* Host-readable state, for tests/test_x87.py. The harness cannot reach a
   file-static, and exposing the array wholesale would let a test read a
   register the guest never wrote. */
double   x86_x87_peek_st(unsigned i) { return *st_ref(i); }
unsigned x86_x87_peek_top(void)      { return x87_top; }
unsigned x86_x87_peek_tag(unsigned i){ return *tag_ref(i); }
uint16_t x86_x87_peek_cw(void)       { return x87_cw; }

/*
 * The single entry point from `.op_esc_x87`.
 *
 *   op    -- the escape opcode, D8-DF
 *   modrm -- the ModRM byte
 *   mem   -- host pointer to the memory operand, already folded, seam-synced
 *            and trapped by the caller; NULL when mod == 3
 *
 * Returns 0 when the instruction was executed and non-zero when it was not
 * (the caller counts that into x86_x87_escapes and moves on, which is the old
 * no-coprocessor behaviour preserved for exactly the opcodes listed at the top
 * of this file).
 */

/* The core runs the instructions from ITCM and the rare half of this file from RAM
   (dos_core.ld): a BL does not reach from the second to the first, and the linker's
   veneer would land in memory the guest is lent (tests/budgets.json). */
#define X87_FAR(target) __attribute__((long_call, alias(#target)))
static void     x87_set_tag_far(unsigned i, double v) X87_FAR(x87_set_tag);
static uint16_t x87_status_far(void) X87_FAR(x86_x87_status);
static double   x87_scale_far(double v, double n) X87_FAR(x87_scale);
static double   x87_log2_far(double x) X87_FAR(x87_log2);

/* 2^e for e in [-1022, 1023], straight from the exponent field. */
static double x87_mk2(int e)
{
    x87_bits b;
    b.w[0] = 0;
    b.w[1] = (uint32_t)(e + 1023) << 20;
    return b.d;
}

static double x87_log2(double x);
static int x87_exp_of(double v)                         /* unbiased, normals */
{
    return (int)((x87_bits){ .d = v }.w[1] >> 20 & 0x7FFu) - 1023;
}

/* v * 2^n, in steps the exponent field can hold. FSCALE. */
static double x87_scale(double v, double n)
{
    const double BIG = 4503599627370496.0;             /* 2^52 */
    double m = n < 0.0 ? -n : n;
    if (m < BIG) {                                     /* truncate toward 0 */
        double r = (m + BIG) - BIG;
        if (r > m) r -= 1.0;
        m = r;
    }
    if (m > 4000.0) m = 4000.0;
    int k = (int)m;
    if (n < 0.0) k = -k;
    while (k > 1000)  { v *= x87_mk2(1000);  k -= 1000; }
    while (k < -1000) { v *= x87_mk2(-1000); k += 1000; }
    return v * x87_mk2(k);
}

/* 2^x - 1 for |x| <= 1. F2XM1. The series of e^y - 1 at y = x ln 2 (|y| <=
   0.694): 25 terms leave the error below the double's own. */
static double x87_f2xm1(double x)
{
    double y = x * 0.69314718055994530942;
    double term = y, sum = y;
    for (int k = 2; k <= 25; k++) {
        term *= y / (double)k;
        sum += term;
    }
    return sum;
}

/* FPREM: ST0 - Q*ST1 with Q = trunc(ST0/ST1), by long division on the
   exponents so each subtraction is exact (Sterbenz) whatever Q is. Reports
   Q's bits 2, 1 and 0 in C0, C3 and C1 and the reduction as complete (C2 = 0).
   Watcom's fmod() and its sin/cos argument reduction loop on it -- DOS Rally
   (2026-12-10) executed 160,000 of these as no-ops before anything drew. */
static void x87_fprem(double *a, double b, int nearest)
{
    double r = *a < 0.0 ? -*a : *a;
    double d = b < 0.0 ? -b : b;
    unsigned q = 0;

    x87_sw &= (uint16_t)~SW_CC;
    if (d == 0.0 || r != r || d != d || r > 1.7e308) {
        x87_sw |= SW_IE;
        *a = 0.0 / 0.0;
        return;
    }
    if (d > 1.7e308)                                   /* x rem inf = x */
        return;
    while (r >= d) {
        int k = x87_exp_of(r) - x87_exp_of(d);
        double t = d * x87_mk2(k > 1023 ? 1023 : k);
        if (t > r) { t *= 0.5; k--; }
        r -= t;
        if (k < 3) q += 1u << k;
    }
    if (nearest && (r > d - r || (r == d - r && (q & 1u)))) {  /* FPREM1: Q rounded */
        r -= d;
        q++;
    }
    *a = *a < 0.0 ? -r : r;
    if (q & 4) x87_sw |= SW_C0;
    if (q & 2) x87_sw |= SW_C3;
    if (q & 1) x87_sw |= SW_C1;
}


/* log2(1 + x), good near 0 too: 2 atanh(x / (2 + x)) / ln 2. |x| <= 0.42 leaves the
   series' ratio under 0.031, so 11 terms are the double's own error. */
static double x87_log2_1p(double x)
{
    if (x < -0.3 || x > 0.42)
        return x87_log2_far(1.0 + x);
    double s = x / (2.0 + x), z = s * s, t = 0.0;
    for (int k = 10; k >= 0; k--)
        t = t * z + 1.0 / (double)(2 * k + 1);
    return 2.88539008177792681472 * s * t;             /* 2 / ln 2 */
}

static double x87_log2(double x)
{
    if (!(x > 0.0)) {
        x87_sw |= x == 0.0 ? SW_ZE : SW_IE;
        return x == 0.0 ? -1.0 / 0.0 : 0.0 / 0.0;
    }
    if (x > 1.7e308)
        return x;
    int e = x87_exp_of(x);
    if (e < -1022) { x *= x87_mk2(64); e = x87_exp_of(x) - 64; x *= x87_mk2(-64); }
    x *= x87_mk2(-e);                                  /* [1, 2) */
    if (x > 1.41421356237309504880) { x *= 0.5; e++; }
    return (double)e + x87_log2_1p(x - 1.0);
}

/* Ten bytes, two decimal digits in each and the sign in the last. */
static double x87_load_bcd(const uint8_t *p)
{
    double v = 0.0;
    for (int i = 8; i >= 0; i--)
        v = v * 100.0 + (double)((p[i] >> 4) * 10 + (p[i] & 15));
    return p[9] & 0x80u ? -v : v;
}

static void x87_store_bcd(uint8_t *p, double v)
{
    double r = x87_round_int(v);
    p[9] = r < 0.0 ? 0x80u : 0u;
    if (r < 0.0)
        r = -r;
    if (!(r < 1e18)) {                                 /* the BCD indefinite */
        static const uint8_t ind[10] = { 0, 0, 0, 0, 0, 0, 0, 0xC0, 0xFF, 0xFF };
        x87_sw |= SW_IE;
        memcpy(p, ind, 10);
        return;
    }
    uint64_t n = (uint64_t)double_to_i64(r);
    for (int i = 0; i < 9; i++) {
        uint32_t d = (uint32_t)(n % 100u);
        n /= 100u;
        p[i] = (uint8_t)(d / 10u << 4 | d % 10u);
    }
}


/* m80 <-> double. The 64-bit significand is rounded to the double's 53 on a
   load, so a value that round-trips through memory as m80 is exact only to the
   precision this core computes in anyway (see the header). Watcom spills
   long-lived temporaries as m80 -- DOS Rally, 2026-12-10, 650 of them. */
static double x87_load80(const uint8_t *p)
{
    uint32_t lo, hi;
    uint16_t se;
    lo = load_u32(p); hi = load_u32(p + 4); se = (uint16_t)load_i16(p + 8);
    int e = se & 0x7FFF;
    double v;
    if (e == 0x7FFF)
        v = ((hi & 0x7FFFFFFFu) | lo) ? 0.0 / 0.0 : 1.0 / 0.0;
    else if (!(hi | lo))
        v = 0.0;
    else
        v = x87_scale_far((double)hi * 4294967296.0 + (double)lo,
                      (double)(e - 16383 - 63));
    return (se & 0x8000u) ? -v : v;
}

static void x87_store80(uint8_t *p, double v)
{
    uint64_t b;
    uint32_t lo = 0, hi = 0;
    uint16_t se;
    b = (x87_bits){ .d = v }.u;
    se = (b >> 63) ? 0x8000u : 0u;
    int e = (int)((b >> 52) & 0x7FFu);
    uint64_t m = b & 0xFFFFFFFFFFFFFull;
    if (e == 0x7FF) {                                  /* inf / NaN */
        se |= 0x7FFF;
        hi = 0x80000000u | (m ? 0x40000000u : 0u);
    } else if (e || m) {
        int ex = e - 1023;
        if (!e) {                                      /* denormal: normalise */
            ex = -1022;
            while (!(m & 0x10000000000000ull)) { m <<= 1; ex--; }
        } else {
            m |= 0x10000000000000ull;
        }
        m <<= 11;
        hi = (uint32_t)(m >> 32); lo = (uint32_t)m;
        se |= (uint16_t)(ex + 16383);
    }
    store_u32(p, lo); store_u32(p + 4, hi); store_u16(p + 8, se);
}

/* Whether the instruction that ends at EIP had a 32-bit operand size, which only the four
   below ask. Read back from its bytes, so that every other x87 instruction does not have
   to carry it. */
static uint32_t x87_wide(X86CPUState *cpu, uint32_t op, uint32_t modrm)
{
    const uint32_t d = (cpu->segs[X86_CPU_SEG_CS].flags & X86_DESC_D_FLAG) != 0;
    const uint32_t end = cpu->sreg_r6 - cpu->code_k, mod = modrm >> 6, rm = modrm & 7u;
    uint8_t b[16];

    if (end < 16u || x86_guest_copy_out(b, end - 16u, 16) != 16)
        return d;
    for (uint32_t a32 = 0; a32 < 2u; a32++) {
        uint32_t n = 2;                             /* opcode, ModRM */
        if (!a32)
            n += mod == 1u ? 1u : mod == 2u || rm == 6u ? 2u : 0u;
        else {
            uint32_t base = rm;
            if (rm == 4u) {
                n++;
                base = b[16u - (mod == 1u ? 2u : mod == 2u ? 5u : 1u)] & 7u;
            }
            n += mod == 1u ? 1u : mod == 2u || base == 5u ? 4u : 0u;
        }
        uint32_t i = 16u - n, n66 = 0, n67 = 0;
        if (b[i] != (0xD8u | (op & 7u)) || b[i + 1u] != modrm)
            continue;
        while (i-- > 0u && (b[i] == 0x66u || b[i] == 0x67u || b[i] == 0x9Bu || (b[i] & 0xE7u) == 0x26u ||
                            b[i] == 0x64u || b[i] == 0x65u)) {
            n66 |= b[i] == 0x66u;
            n67 |= b[i] == 0x67u;
        }
        if ((d ^ n67) == a32)
            return d ^ n66;
    }
    return d;
}

/* FNSTENV, FLDENV, FNSAVE, FRSTOR. The instruction and operand pointers are stored as 0. */
static void x87_env(X86CPUState *cpu, uint32_t op, uint32_t modrm)
{
    const uint32_t w = x87_wide(cpu, op, modrm) ? 4u : 2u, all = (op & 7u) == 5u;
    uint32_t lin = cpu->sreg_ip, i, v[7] = { 0 };
    uint8_t m[10];

    if (modrm & 0x10u) {                            /* /6: store */
        v[0] = x87_cw;
        v[1] = x87_status_far();
        for (i = 0; i < 8u; i++)
            v[2] |= (uint32_t)x87_tag[i] << 2u * i;
        for (i = 0; i < 7u; i++, lin += w)
            x86_guest_copy_in(lin, &v[i], w);
        for (i = 0; all && i < 8u; i++, lin += 10u) {
            x87_store80(m, *st_ref(i));
            x86_guest_copy_in(lin, m, 10);
        }
        if (all)
            x86_x87_init();
        else
            x87_cw |= 0x3Fu;
        return;
    }
    for (i = 0; i < 7u; i++, lin += w)
        x86_guest_copy_out(&v[i], lin, w);
    x87_cw = (uint16_t)v[0];
    x87_sw = (uint16_t)v[1];
    x87_top = (uint8_t)(v[1] >> 11 & 7u);
    x87_has_i64 = 0;
    for (i = 0; i < 8u; i++) {
        const uint32_t r = (x87_top + i) & 7u;
        if (all) {
            x86_guest_copy_out(m, lin, 10);
            lin += 10u;
            x87_st[r] = x87_load80(m);
        }
        x87_set_tag_far(i, x87_st[r]);
        if ((v[2] >> 2u * r & 3u) == X87_TAG_EMPTY)
            x87_tag[r] = X87_TAG_EMPTY;
    }
}

int x86_x87_exec(X86CPUState *cpu, uint32_t op, uint32_t modrm, void *mem)
{
    unsigned sub = (modrm >> 3) & 7;
    unsigned rm  = modrm & 7;
    unsigned esc = op & 7;
    double a, b;
    double *const s0 = st_ref(0), *const si = st_ref(rm);     /* before any push or pop */

    x86_x87_ops++;

    if (mem) {
        /* ---- memory forms ------------------------------------------- */
        switch (esc) {
        case 0:                                    /* D8: m32 real       */
        case 4:                                    /* DC: m64 real       */
            b = (esc == 0) ? load_f32(mem) : load_f64(mem);
            if (sub == 2 || sub == 3) {            /* FCOM / FCOMP       */
                x87_compare(*s0, b);
                if (sub == 3) x87_pop();
            } else {
                *s0 = x87_arith(sub, *s0, b);
                goto tag0;
            }
            return 0;

        case 2:                                    /* DA: m32 integer    */
        case 6:                                    /* DE: m16 integer    */
            b = (esc == 2) ? (double)load_i32(mem) : (double)load_i16(mem);
            if (sub == 2 || sub == 3) {            /* FICOM / FICOMP     */
                x87_compare(*s0, b);
                if (sub == 3) x87_pop();
            } else {
                *s0 = x87_arith(sub, *s0, b);
                goto tag0;
            }
            return 0;

        case 1:                                    /* D9                 */
            switch (sub) {
            case 0: x87_push(load_f32(mem)); return 0;          /* FLD m32   */
            case 2: store_f32(mem, *s0); return 0;       /* FST m32   */
            case 3: store_f32(mem, *s0); x87_pop(); return 0; /* FSTP */
            case 5:                                             /* FLDCW     */
                x87_cw = (uint16_t)load_i16(mem);
                return 0;
            case 7: store_u16(mem, x87_cw); return 0;           /* FNSTCW    */
            case 4: case 6: x87_env(cpu, op, modrm); return 0;  /* FLDENV, FNSTENV */
            default: break;
            }
            break;

        case 3:                                    /* DB                 */
            switch (sub) {
            case 0: x87_push((double)load_i32(mem)); return 0;  /* FILD m32  */
            case 2: store_int(mem, 4, *s0); return 0;    /* FIST m32  */
            case 3: store_int(mem, 4, *s0); x87_pop(); return 0;
            case 5: x87_push(x87_load80(mem)); return 0;        /* FLD m80   */
            case 7: x87_store80(mem, *s0); x87_pop(); return 0; /* FSTP m80 */
            default: break;
            }
            break;

        case 5:                                    /* DD                 */
            switch (sub) {
            case 0: x87_push(load_f64(mem)); return 0;          /* FLD m64   */
            case 2: store_f64(mem, *s0); return 0;       /* FST m64   */
            case 3: store_f64(mem, *s0); x87_pop(); return 0;
            case 7: store_u16(mem, x86_x87_status()); return 0; /* FNSTSW m16 */
            case 4: case 6: x87_env(cpu, op, modrm); return 0;  /* FRSTOR, FNSAVE */
            default: break;
            }
            break;

        case 7:                                    /* DF                 */
            switch (sub) {
            case 0: x87_push((double)load_i16(mem)); return 0;  /* FILD m16  */
            case 2: store_int(mem, 2, *s0); return 0;    /* FIST m16  */
            case 3: store_int(mem, 2, *s0); x87_pop(); return 0;
            case 5:                                             /* FILD m64  */
                x87_push(i64_to_double(load_i64(mem)));
                x87_i64[x87_top] = load_i64(mem);
                x87_has_i64 |= (uint8_t)(1u << x87_top);
                return 0;
            case 7:                                             /* FISTP m64 */
                if ((x87_has_i64 >> x87_top & 1u) && *s0 == i64_to_double(x87_i64[x87_top]))
                    store_64(mem, (x87_bits){ .i = x87_i64[x87_top] });
                else
                    store_int(mem, 8, *s0);
                x87_pop();
                return 0;
            case 4: x87_push(x87_load_bcd(mem)); return 0;      /* FBLD      */
            case 6: x87_store_bcd(mem, *s0); x87_pop(); return 0; /* FBSTP */
            default: break;
            }
            break;
        }
        return x87_escape(op, modrm, 1);
    }

    /* ---- register forms (mod == 3) ---------------------------------- */
    switch (modrm & 0xF8u) {                       /* names nobody wrote down */
    case 0xC0: if (esc == 7) { *tag_ref(rm) = X87_TAG_EMPTY; x87_pop(); return 0; } break;  /* FFREEP */
    case 0xC8: if (esc == 5 || esc == 7) esc = 1; break;                    /* FXCH  */
    case 0xD0: if (esc == 7) { esc = 5; sub = 3; }                          /* FSTP  */
               else if (esc == 4) esc = 0;                                  /* FCOM  */
               else if (esc == 6) { esc = 0; sub = 3; }                     /* FCOMP */
               break;
    case 0xD8: if (esc == 7 || esc == 1) esc = 5;                           /* FSTP  */
               else if (esc == 4) esc = 0;                                  /* FCOMP */
               break;
    default: break;
    }
    switch (esc) {
    case 2:                                        /* DA                 */
        if (modrm != 0xE9) break;                  /* E9: FUCOMPP        */
        x87_compare(*s0, *st_ref(1));
        x87_pop();
        x87_pop();
        return 0;

    case 0:                                        /* D8: ST(0) op ST(i) */
        if (sub == 2 || sub == 3) {
            x87_compare(*s0, *si);
            if (sub == 3) x87_pop();
        } else {
            *s0 = x87_arith(sub, *s0, *si);
            goto tag0;
        }
        return 0;

    case 4:                                        /* DC: ST(i) op ST(0) */
    case 6:                                        /* DE: same, then pop */
        if (esc == 6 && sub == 3) {                /* DE D9 = FCOMPP     */
            if (rm != 1) break;
            x87_compare(*s0, *st_ref(1));
            x87_pop();
            x87_pop();
            return 0;
        }
        if (sub == 2 || sub == 3) break;           /* no such encoding   */
        {
            /* The reversal: in these forms /4 is FSUBR and /5 is FSUB,
               /6 is FDIVR and /7 is FDIV -- the opposite of D8/DC memory.
               Feeding x87_arith the swapped sub number is the whole fix. */
            unsigned s = sub;
            if (s == 4) s = 5; else if (s == 5) s = 4;
            else if (s == 6) s = 7; else if (s == 7) s = 6;
            *si = x87_arith(s, *si, *s0);
            x87_set_tag(rm, *si);
            if (esc == 6) x87_pop();
        }
        return 0;

    case 1:                                        /* D9                 */
        switch (sub) {
        case 0: x87_push(*si); return 0;               /* FLD ST(i) */
        case 1:                                                /* FXCH      */
            a = *s0; b = *si;
            *s0 = b; *si = a;
            { uint8_t t = *tag_ref(0); *tag_ref(0) = *tag_ref(rm); *tag_ref(rm) = t; }
            if (x87_has_i64) {
                const unsigned x = x87_top, y = (x87_top + rm) & 7u;
                const int64_t t = x87_i64[x];
                x87_i64[x] = x87_i64[y];
                x87_i64[y] = t;
                if ((x87_has_i64 >> x ^ x87_has_i64 >> y) & 1u)
                    x87_has_i64 ^= (uint8_t)(1u << x | 1u << y);
            }
            x87_sw &= (uint16_t)~SW_C1;
            return 0;
        case 2: if (rm == 0) return 0; break;                  /* FNOP      */
        case 4:
            switch (rm) {
            case 0: *s0 = -*s0; return 0;        /* FCHS      */
            case 1: ((uint32_t *)s0)[1] &= 0x7FFFFFFFu; return 0;      /* FABS */
            case 4: x87_compare(*s0, 0.0); return 0;    /* FTST      */
            case 5:                                            /* FXAM      */
                x87_sw &= (uint16_t)~SW_CC;
                if (((uint32_t *)s0)[1] >> 31) x87_sw |= SW_C1;
                if (*tag_ref(0) == X87_TAG_EMPTY)      x87_sw |= SW_C0 | SW_C3;
                else if (*tag_ref(0) == X87_TAG_ZERO)  x87_sw |= SW_C3;
                else if (!(*s0 == *s0))  x87_sw |= SW_C0;
                else if (*tag_ref(0) == X87_TAG_SPEC)  x87_sw |= SW_C0 | SW_C2;
                else                                   x87_sw |= SW_C2;
                return 0;
            default: break;
            }
            break;
        case 5:                                                /* the constants */
            {
                static const double k[7] = {                   /* FLD1 L2T L2E PI LG2 LN2 Z */
                    1.0, 3.321928094887362348, 1.442695040888963407, 3.141592653589793239,
                    0.301029995663981195, 0.693147180559945309, 0.0,
                };
                if (rm == 7) break;
                x87_push(k[rm]);
                return 0;
            }
        case 6:
            if (rm == 0) {                                     /* F2XM1     */
                a = *s0;
                if (a >= -1.0 && a <= 1.0) {
                    *s0 = x87_f2xm1(a);
                    goto tag0;
                }
                return 0;
            }
            if (rm == 3) {                                     /* FPATAN    */
                a = x87_atan2(*st_ref(1), *s0);
                goto pop_a;
            }
            if (rm == 2) {                                     /* FPTAN     */
                a = *s0;
                if (a < 9.2e18 && a > -9.2e18) {
                    x87_sincos(a, &a, &b);
                    *s0 = a / b;
                    x87_set_tag(0, *s0);
                    x87_push(1.0);
                    x87_sw &= (uint16_t)~SW_C2;
                } else x87_sw |= SW_C2;
                return 0;
            }
            if (rm == 1) {                                     /* FYL2X     */
                a = *st_ref(1) * x87_log2(*s0);
                goto pop_a;
            }
            if (rm == 4) {                                     /* FXTRACT   */
                a = *s0;
                if (a == 0.0) { x87_sw |= SW_ZE; b = -1.0 / 0.0; }
                else { b = (double)x87_exp_of(a); a *= x87_mk2(-(int)b); }
                *s0 = b;
                x87_set_tag(0, b);
                x87_push(a);
                return 0;
            }
            if (rm == 5) {                                     /* FPREM1    */
                x87_fprem(s0, *st_ref(1), 1);
                goto tag0;
            }
            if (rm == 6) { x87_top = (uint8_t)((x87_top - 1) & 7); return 0; } /* FDECSTP */
            if (rm == 7) { x87_top = (uint8_t)((x87_top + 1) & 7); return 0; } /* FINCSTP */
            break;
        case 7:
            if (rm >= 6 || rm == 3) {                          /* FSIN FCOS FSINCOS */
                a = *s0;
                if (a < 9.2e18 && a > -9.2e18) {
                    double sn, cs;
                    x87_sincos(a, &sn, &cs);
                    *s0 = (rm == 7) ? cs : sn;
                    x87_set_tag(0, *s0);
                    if (rm == 3) x87_push(cs);
                    x87_sw &= (uint16_t)~SW_C2;
                } else x87_sw |= SW_C2;                        /* out of range: untouched */
                return 0;
            }
            if (rm == 2) {                                     /* FSQRT     */
                /* One VSQRT.F64 on the FPv5-D16, no libm. Dark Forces' level
                 * loader takes each wall's LENGTH with it; while this was an
                 * uncounted-by-anyone escape the length stayed dx*dx+dz*dz,
                 * every wall direction came out 1/length long, and the
                 * collision response refused every step the player took.
                 * A negative operand gives the default NaN, as on a 387. */
                a = *s0;
                if (a < 0.0) { x87_sw |= SW_IE; a = 0.0 / 0.0; x87_sw &= (uint16_t)~SW_C1; }
                else b = x87_sqrt(a);
                *s0 = (a != a) ? a : b;
                goto tag0;
            }
            if (rm == 1) {                                     /* FYL2XP1   */
                a = *st_ref(1) * x87_log2_1p(*s0);
                goto pop_a;
            }
            if (rm == 0) {                                     /* FPREM     */
                x87_fprem(s0, *st_ref(1), 0);
                goto tag0;
            }
            if (rm == 5) {                                     /* FSCALE    */
                *s0 = x87_scale(*s0, *st_ref(1));
                goto tag0;
            }
            if (rm == 4) {                                     /* FRNDINT   */
                *s0 = x87_round_int(*s0);
                goto tag0;
            }
            break;
        default: break;
        }
        break;

    case 3:                                        /* DB                 */
        if (sub == 4 && rm == 2) {                 /* FNCLEX             */
            x87_sw &= (uint16_t)~(SW_IE | 0x3F);
            return 0;
        }
        if (sub == 4 && (rm == 0 || rm == 1 || rm == 4)) /* FNENI FNDISI FNSETPM: */
            return 0;                              /* nothing on a 387   */
        if (sub == 4 && rm == 3) {                 /* FNINIT             */
            x86_x87_init();
            return 0;
        }
        break;

    case 5:                                        /* DD                 */
        switch (sub) {
        case 0: *tag_ref(rm) = X87_TAG_EMPTY; return 0;        /* FFREE     */
        case 2: *si = *s0;                      /* FST ST(i) */
                x87_set_tag(rm, *si); return 0;
        case 3: *si = *s0;                      /* FSTP ST(i)*/
                x87_set_tag(rm, *si); x87_pop(); return 0;
        case 4: x87_compare(*s0, *si); return 0; /* FUCOM    */
        case 5: x87_compare(*s0, *si);           /* FUCOMP   */
                x87_pop(); return 0;
        default: break;
        }
        break;

    case 7:                                        /* DF                 */
        if (sub == 4 && rm == 0) {                 /* FNSTSW AX          */
            cpu->regs[0] = (cpu->regs[0] & 0xFFFF0000u) | x86_x87_status();
            return 0;
        }
        break;

    default:
        break;
    }

    return x87_escape(op, modrm, 0);

pop_a:                                             /* the result goes where ST(1) was */
    x87_pop();
    *st_ref(0) = a;
tag0:
    x87_set_tag(0, *st_ref(0));
    return 0;
}

