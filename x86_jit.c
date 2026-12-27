/*
 * x86_jit.c -- 32-bit flat x86 to Thumb-2, one block at a time. The design, the
 * register map and what it does not do are in x86_jit.h; the ways in and out
 * are in x86_jit_glue.S.
 *
 * A block is straight-line guest code from one address: up to a backward or
 * unconditional transfer, an instruction not taken (J_STOP), or MAXI. A forward
 * Jcc does not end it; its taken side leaves through a stub behind the block.
 *
 * In the cache:   .word guest address
 *         entry:  budget check, code, exits, stubs, literals
 */
#include <stdint.h>
#include <string.h>

#include "cutils.h"
#include "x86_cpu.h"
#include "x86_pager.h"
#include "x86_modules.h"
#include "x86_jit.h"

#if X86_JIT

/* ---- state ------------------------------------------------------------- */

enum { FC = 1, FP = 2, FZ = 4, FS = 8, FO = 16, FALL = 31 };
/* What left the host's NZCV: the low three bits of cpu->jit_fs
   (x86_jit_mat, x86_jit_glue.S). */
enum { JF_NONE, JF_SUB, JF_ADD, JF_LOGIC, JF_INC, JF_SHIFT, JF_MUL };

typedef struct {
    uint32_t eip_len;               /* guest address : 24, guest bytes : 8 */
    uint16_t code;                  /* entry, in half-words from code_base */
    uint16_t next;                  /* hash chain */
    uint32_t sum;                   /* of the guest bytes, dynamic ones out : 27,
                                       the flags read before they are set : 5 */
} Blk;
#define NOBLK 0xFFFFu
#define NHEAD ((uint32_t)X86_JIT_NHEAD)
#define NHOT  ((uint32_t)X86_JIT_NHOT)
#define MAXI  28u
/* Blocks at a time, of ~130 bytes: 96 KB hold ~720, 128 KB ~950. */
#ifdef X86_JIT_BENCH
#define NBLK  2048u
#else
#define NBLK  1280u
#endif

/* The tables are the module's own .bss (dos_core.ld): RAM_EMU, and only when a
   title asks for the translator. The claimed memory is all code. */
uint16_t *x86_jit_wpage;            /* NULL: off; or wpages */
uint8_t  *x86_jit_hot;              /* hots, x86_jit_wrap's */
static uint16_t  wpages[X86_JIT_WPAGES];
static uint8_t   hots[NHOT];
x86_jit_wpg_t *x86_jit_wpg;         /* NULL: off; or wpg */
static x86_jit_wpg_t wpg[X86_JIT_WPAGES];
_Static_assert(sizeof(x86_jit_wpg_t) == 16 && offsetof(x86_jit_wpg_t, k) == 4 && offsetof(x86_jit_wpg_t, mask) == 8,
               "watch_thunk, MEM_TRAP_R_CODE");
/* x86_jit_wrap walks these two by itself: the order and the sizes are its. */
struct { uint16_t head[NHEAD]; Blk blk[NBLK]; } jit_find;
#define head jit_find.head
#define blk  jit_find.blk
_Static_assert(sizeof(Blk) == 12 && offsetof(Blk, code) == 4 && offsetof(Blk, next) == 6, "x86_jit_wrap");
static uint32_t  nblk;
uint16_t *jit_code;                 /* where the cache starts, for the same */
#define code_base jit_code
static uint16_t *code_end, *cp;

/* Guest dwords the guest keeps rewriting. An instruction that has one as its
   own imm32/disp32 reads it at run time; one that overlaps it in any other way
   is not taken. */
#define NSMC 24u
static struct { uint32_t lin, n; } smc[NSMC];
static uint32_t nsmc, smc_lo, smc_n;                /* a stretch with all of them */
/* ... the literals that hold their values, one per use in a block. */
#define NDYN 32u
static struct { uint32_t lin; uint32_t *lit; uint32_t own; } dyn[NDYN];
static uint32_t ndyn;
/* The accesses that trap and need no C, one for each set of registers:
   vga_thunk(), near_thunk(). */
#define NTHUNK 40u
static struct { uint8_t size, rt, rm; uint16_t at; } thunk[NTHUNK];
static uint32_t nthunk;
/* Writes seen by x86_jit_wrote() and not looked into yet. One store of the
   interpreter's says 16 bytes, the most it can be: `was` is what they held. */
#define NDIRTY  8u
#define ONE     16u
static struct { uint32_t lin, n; uint8_t was[ONE]; } dirty[NDIRTY];
static uint32_t lasthit[8], nlasthit;
/* The pages with a loop written out that has a RET put into it now and then:
   roll_ret(). What a block there hands on may be read by whoever called. */
#define NRETPG  8u
static uint16_t retpg[NRETPG];
static uint32_t nretpg;
static uint32_t ret_page(uint32_t page)
{
    for (uint32_t i = 0; i < nretpg; i++)
        if (retpg[i] == page)
            return 1;
    return 0;
}
/* Loops written out: roll_make(). */
typedef struct {
    uint32_t lo, hi;                /* the first copy and the last: that one is an ordinary block's */
    uint32_t disp, step;            /* the first copy's displacement, and how it goes on */
    uint32_t ret;                   /* a copy that begins with a RET for now: roll_ret() */
    uint16_t len, insns, code;      /* of a copy; the entry, in half-words from code_base */
    uint8_t  op;                    /* the byte a copy begins with */
} Roll;
#define NROLL 32u
static Roll roll[NROLL];
static uint32_t nroll, roll_on;     /* the one that runs, if one does: CPU_ROLL */
/* The instructions of the body, by bit, that have the displacement that changes. */
static uint32_t vary;
#define VARIES(j) (vary && vary >> ((j) - ji) & 1u)

volatile uint32_t x86_jit_on, x86_jit_blocks, x86_jit_bytes, x86_jit_total;
volatile uint32_t x86_jit_heat = 1;
volatile uint32_t x86_jit_flushes, x86_jit_drops, x86_jit_slow_n, x86_jit_slow_k[8], x86_jit_slow_lin;
volatile uint32_t x86_jit_stops[8], x86_jit_stop_op, x86_jit_rolls, x86_jit_roll_ins;
#ifdef X86_JIT_BENCH
volatile uint32_t x86_jit_hold, x86_jit_allflags;
#else
#define x86_jit_hold 0u
#define x86_jit_allflags 0u
#endif

#define CPU        cpu_state_ptr
#define JT         ((uint32_t *)(void *)((uint8_t *)CPU + offsetof(X86CPUState, tlb_read_tag)))
                                        /* 128 x {eip, host} */
#define CPU_DIRTY  (CPU->tlb_write_tag[4])
#define CPU_TGT    (CPU->tlb_write_tag[3])
#define O_FS       offsetof(X86CPUState, tlb_write_tag[0])
#define O_TGT      offsetof(X86CPUState, tlb_write_tag[3])
#define O_PIT      offsetof(X86CPUState, pit_counter)
#define O_EFLAGS   offsetof(X86CPUState, eflags)
#define O_PF       offsetof(X86CPUState, pf_src)
#define O_T0       offsetof(X86CPUState, tlb_write_tag[1])
#define O_VBASE    offsetof(X86CPUState, vga_base)
#define O_VFAST    offsetof(X86CPUState, vga_fast)
/* The roll that runs: the displacement of this copy, the one to stop at, and the
   guest address that is then. The first two are equal when none does. */
#define CPU_ROLL   (&CPU->tlb_write_tag[5])
#define O_ROLL     offsetof(X86CPUState, tlb_write_tag[5])

/* x86_jit_glue.S */
extern void x86_jit_budget(void), x86_jit_stop(void), x86_jit_link(void);
extern void x86_jit_ret(void), x86_jit_ret_miss(void), x86_jit_mem(void), x86_jit_memf(void);
extern void x86_jit_mat(void), x86_jit_div(void), x86_jit_port(void);
extern void x86_jit_rep(void), x86_jit_wrap(void);
extern const uint32_t opcode_table_32[256];
extern int x86_div64(uint32_t lo, uint32_t hi, uint32_t d, uint32_t sgn);
extern uint8_t *x86_pager_frame(uint32_t page);
/* It is in ITCM, out of a BL's reach from here: a long call, or the linker's
   veneer goes behind the start-up code, into memory that is given away
   (dos_core.ld, scripts/common/budgets.py). */
extern void planar_store(uint32_t off, uint32_t val, uint32_t size)
    __asm__("x86_vga_planar_store") __attribute__((long_call));

/* ---- Thumb-2 ----------------------------------------------------------- */

enum { R_AX = 3, R_CX = 4, R_DX = 5, R_BX = 6, R_SP = 7, R_LR = 14, R_NO = 15 };
static const uint8_t HR[8] = { 3, 4, 5, 6, 7, 10, 11, 12 };
enum { A_AND = 0, A_BIC = 1, A_ORR = 2, A_ORN = 3, A_EOR = 4, A_ADD = 8,
       A_ADC = 10, A_SBC = 11, A_SUB = 13, A_RSB = 14 };
enum { LSL = 0, LSR = 1, ASR = 2, ROR = 3 };
enum { EQ = 0, NE = 1, HS = 2, LO = 3, MI = 4, PL = 5, VS = 6, VC = 7, HI = 8,
       LS = 9, GE = 10, LT = 11, GT = 12, LE = 13, AL = 14 };

/* The host's NZCV holds guest flags that something later still reads: only
   encodings that leave them alone. */
static uint8_t fkeep;

static void H(uint32_t v) { *cp++ = (uint16_t)v; }
typedef uint32_t __attribute__((aligned(1), may_alias)) u32u;
typedef uint16_t __attribute__((aligned(1), may_alias)) u16u;
static void put_word(uint32_t v) { *(u32u *)cp = v; cp += 2; }
static void W(uint32_t v) { put_word(v >> 16 | v << 16); }
static uint32_t get_word(const uint16_t *p) { return p[0] | (uint32_t)p[1] << 16; }

/* The twelve bits i:imm3:imm8 of a modified immediate, or -1. */
static int modimm(uint32_t v)
{
    const uint32_t b = v & 0xFFu, c = (v >> 8) & 0xFFu;
    if (v == b)
        return (int)b;
    if (v == (b | b << 16))
        return (int)(0x100u | b);
    if (v == (c << 8 | c << 24))
        return (int)(0x200u | c);
    if (v == b * 0x01010101u)
        return (int)(0x300u | b);
    const uint32_t lz = (uint32_t)__builtin_clz(v);
    if (v & ~(0xFF000000u >> lz))
        return -1;
    return (int)((8u + lz) << 7 | ((v >> (24u - lz)) & 0x7Fu));
}
#define I12(x) (((uint32_t)(x) & 0x800u) << 15 | ((uint32_t)(x) & 0x700u) << 4 | ((uint32_t)(x) & 0xFFu))

static void dpi(uint32_t op, uint32_t s, uint32_t rd, uint32_t rn, int m)
{
    W(0xF0000000u | op << 21 | s << 20 | rn << 16 | rd << 8 | I12(m));
}
static void dpr(uint32_t op, uint32_t s, uint32_t rd, uint32_t rn, uint32_t rm,
                uint32_t ty, uint32_t n)
{
    W(0xEA000000u | op << 21 | s << 20 | rn << 16 | (n & 0x1Cu) << 10 | rd << 8
      | (n & 3u) << 6 | ty << 4 | rm);
}
static void movw(uint32_t rd, uint32_t v, uint32_t base)
{
    W(base | (v & 0xF000u) << 4 | I12(v & 0xFFFu) | rd << 8);
}
static void movi(uint32_t rd, uint32_t v)
{
    int m;
    if (!fkeep && rd < 8u && v < 256u)
        H(0x2000u | rd << 8 | v);
    else if ((m = modimm(v)) >= 0)
        W(0xF04F0000u | I12(m) | rd << 8);
    else if ((m = modimm(~v)) >= 0)
        W(0xF06F0000u | I12(m) | rd << 8);
    else {
        movw(rd, v & 0xFFFFu, 0xF2400000u);
        if (v >> 16)
            movw(rd, v >> 16, 0xF2C00000u);
    }
}
static void movr(uint32_t rd, uint32_t rm)
{
    if (rd != rm)
        H(0x4600u | (rd & 8u) << 4 | rm << 3 | (rd & 7u));
}
/* rd = rm shifted by the constant n, 1..31 */
static void shi(uint32_t s, uint32_t ty, uint32_t rd, uint32_t rm, uint32_t n)
{
    if ((s || !fkeep) && ty != ROR && rd < 8u && rm < 8u)
        H(ty << 11 | n << 6 | rm << 3 | rd);
    else
        dpr(A_ORR, s, rd, 15, rm, ty, n);
}
static void ubfx(uint32_t rd, uint32_t rn, uint32_t lsb, uint32_t w)
{
    W(0xF3C00000u | rn << 16 | (lsb & 0x1Cu) << 10 | rd << 8 | (lsb & 3u) << 6 | (w - 1u));
}
static void sbfx(uint32_t rd, uint32_t rn, uint32_t lsb, uint32_t w)
{
    W(0xF3400000u | rn << 16 | (lsb & 0x1Cu) << 10 | rd << 8 | (lsb & 3u) << 6 | (w - 1u));
}
static void bfi(uint32_t rd, uint32_t rn, uint32_t lsb, uint32_t w)     /* rn 15: BFC */
{
    W(0xF3600000u | rn << 16 | (lsb & 0x1Cu) << 10 | rd << 8 | (lsb & 3u) << 6 | (lsb + w - 1u));
}
/* rd = rn OP (rm shifted). s: NZCV must be this result's. rd = 15 compares. */
static void op3r(uint32_t op, uint32_t s, uint32_t rd, uint32_t rn, uint32_t rm,
                 uint32_t ty, uint32_t n)
{
    static const int8_t t1[16] = { 0, 14, 12, -1, 1, -1, -1, -1, -1, -1, 5, 6, -1, -1, -1, -1 };
    if (!n) {
        if (rd == 15u) {
            if (op == A_SUB) {
                if (rn < 8u && rm < 8u)
                    H(0x4280u | rm << 3 | rn);
                else
                    H(0x4500u | (rn & 8u) << 4 | rm << 3 | (rn & 7u));
                return;
            }
            if (op == A_AND && rn < 8u && rm < 8u) {
                H(0x4200u | rm << 3 | rn);
                return;
            }
        } else if (op == A_ADD && !s && (rd == rn || rd == rm)) {
            H(0x4400u | (rd & 8u) << 4 | (rd == rn ? rm : rn) << 3 | (rd & 7u));
            return;
        } else if ((s || !fkeep) && (rd | rn | rm) < 8u) {
            if (op == A_ADD || op == A_SUB) {
                H((op == A_ADD ? 0x1800u : 0x1A00u) | rm << 6 | rn << 3 | rd);
                return;
            }
            if (t1[op] >= 0) {
                if (rd == rn) {
                    H(0x4000u | (uint32_t)t1[op] << 6 | rm << 3 | rd);
                    return;
                }
                if (rd == rm && op != A_BIC && op != A_SBC) {
                    H(0x4000u | (uint32_t)t1[op] << 6 | rn << 3 | rd);
                    return;
                }
            }
        }
    }
    dpr(op, s, rd, rn, rm, ty, n);
}
/* rd = rn OP v; tmp is free. An ADD of v and a SUB of -v leave the same NZCV
   (v other than 0 and 80000000h), so either will do. */
static void op3i(uint32_t op, uint32_t s, uint32_t rd, uint32_t rn, uint32_t v, uint32_t tmp)
{
    int m;
    if (op == A_ADD || op == A_SUB) {
        if (rd != 15u && (s || !fkeep) && rd < 8u && rn < 8u) {
            uint32_t a = v, o = op;
            if (v && 0u - v < 256u) {
                a = 0u - v;
                o = op ^ (A_ADD ^ A_SUB);
            }
            if (a < 8u) {
                H((o == A_ADD ? 0x1C00u : 0x1E00u) | a << 6 | rn << 3 | rd);
                return;
            }
            if (a < 256u && rd == rn) {
                H((o == A_ADD ? 0x3000u : 0x3800u) | rd << 8 | a);
                return;
            }
        }
        if (rd == 15u && op == A_SUB && rn < 8u && v < 256u) {
            H(0x2800u | rn << 8 | v);
            return;
        }
        if ((m = modimm(v)) >= 0) {
            dpi(op, s, rd, rn, m);
            return;
        }
        if (v != 0x80000000u && (m = modimm(0u - v)) >= 0) {
            dpi(op ^ (A_ADD ^ A_SUB), s, rd, rn, m);
            return;
        }
        if (!s) {
            const uint32_t neg = 0u - v < 4096u, a = neg ? 0u - v : v;
            if (a < 4096u) {
                W(((op == A_ADD) != (neg != 0u) ? 0xF2000000u : 0xF2A00000u)
                  | rn << 16 | rd << 8 | I12(a));
                return;
            }
        }
    } else {
        if ((m = modimm(v)) >= 0) {
            dpi(op, s, rd, rn, m);
            return;
        }
        if ((op == A_AND || op == A_ORR) && (m = modimm(~v)) >= 0) {
            /* there is no TST with an inverted constant: the result goes to lr */
            dpi(op == A_AND ? A_BIC : A_ORN, s, rd == 15u ? R_LR : rd, rn, m);
            return;
        }
        if (op == A_AND && !s && !(v & (v + 1u))) {
            ubfx(rd, rn, 0, 32u - (uint32_t)__builtin_clz(v));
            return;
        }
    }
    movi(tmp, v);
    op3r(op, s, rd, rn, tmp, 0, 0);
}
/* Loads and stores, register offset, in the order of the 16-bit encoding. */
enum { STR_W, STR_H, STR_B, LDR_SB, LDR_W, LDR_H, LDR_B, LDR_SH };
static const uint16_t ldst32[8] = { 0xF840, 0xF820, 0xF800, 0xF910, 0xF850, 0xF830, 0xF810, 0xF930 };
static const uint8_t ld_of[5] = { 0, LDR_B, LDR_H, 0, LDR_W }, st_of[5] = { 0, STR_B, STR_H, 0, STR_W };
static void ldst(uint32_t o, uint32_t rt, uint32_t rn, uint32_t rm)
{
    if ((rt | rn | rm) < 8u)
        H(0x5000u | o << 9 | rm << 6 | rn << 3 | rt);
    else
        W((uint32_t)(ldst32[o] | rn) << 16 | rt << 12 | rm);
}
static void ldc(uint32_t rt, uint32_t off) { W(0xF8D80000u | rt << 12 | off); }
static void stc(uint32_t rt, uint32_t off) { W(0xF8C80000u | rt << 12 | off); }
static void pf_from(uint32_t rt) { W(0xF8880000u | rt << 12 | O_PF); }

static uint32_t enc_b(const uint16_t *at, uint32_t to, uint32_t base)   /* B.W, BL */
{
    const uint32_t o = (to & ~1u) - ((uint32_t)(uintptr_t)at + 4u);
    const uint32_t s = o >> 31;
    return base | s << 26 | (o >> 12 & 0x3FFu) << 16 | ((o >> 23 ^ s ^ 1u) & 1u) << 13
         | ((o >> 22 ^ s ^ 1u) & 1u) << 11 | (o >> 1 & 0x7FFu);
}
#define B_W 0xF0009000u
#define B_L 0xF000D000u
static uint32_t enc_bcc(const uint16_t *at, uint32_t to, uint32_t c)
{
    if (c == AL)
        return enc_b(at, to, B_W);
    const uint32_t o = (to & ~1u) - ((uint32_t)(uintptr_t)at + 4u);
    return 0xF0008000u | (o >> 31) << 26 | c << 22 | (o >> 12 & 0x3Fu) << 16
         | (o >> 18 & 1u) << 13 | (o >> 19 & 1u) << 11 | (o >> 1 & 0x7FFu);
}
/*
 * THE WAYS OUT. The cache can be out of a BL's reach of the core (AHB SRAM is
 * 190 MB away): it starts with one `LDR.W pc, [pc]` and its word for each
 * routine of the glue, and with a copy of x86_jit_ret's fast path.
 */
enum { V_MEM, V_MEMF, V_LINK, V_STOP, V_BUDGET, V_MAT, V_DIV, V_PORT, V_REP, V_RETS, V_N };
static uint32_t far(uint32_t v) { return (uint32_t)(uintptr_t)code_base + 8u * v; }
#define FAR_RET far(V_N)
static void bl(uint32_t v) { W(enc_b(cp, far(v), B_L)); }
static void it(uint32_t c) { H(0xBF08u | c << 4); }
static void patch32(uint16_t *at, uint32_t v) { at[0] = (uint16_t)(v >> 16); at[1] = (uint16_t)v; }

/* What was written as data is about to run as code. */
static void sync_code(const void *p, uint32_t n)
{
#ifndef X86_JIT_BENCH
    uint32_t a = (uint32_t)(uintptr_t)p & ~31u, e = (uint32_t)(uintptr_t)p + n;
    __asm volatile ("dsb");
    for (uint32_t x = a; x < e; x += 32u)
        *(volatile uint32_t *)0xE000EF64u = x;              /* DCCMVAU */
    __asm volatile ("dsb");
    for (uint32_t x = a; x < e; x += 32u)
        *(volatile uint32_t *)0xE000EF58u = x;              /* ICIMVAU */
    __asm volatile ("dsb\n\tisb");
#else
    (void)p; (void)n;
#endif
}

/* ---- guest code bytes --------------------------------------------------- */

/* The host page of a guest code page, bringing it in if `fault`. */
static const uint8_t *page_host(uint32_t page, int fault)
{
    const uint32_t k = guest_page_table_ptr[page & 0xFFFu];
    if (!(k >> 31))
        return (const uint8_t *)(uintptr_t)(k + (page << 12));
    const uint8_t *f = x86_jit_known(page << 12);
    if (f)
        return f;
    f = x86_pager_frame(page);
    if (f || !fault)
        return f;
    return (const uint8_t *)(uintptr_t)x86_pager_fault(page << 12, 1);
}
/* n guest bytes at lin -> d; how many of them there are. */
static uint32_t code_copy(uint8_t *d, uint32_t lin, uint32_t n, int fault)
{
    uint32_t done = 0;
    while (done < n) {
        const uint32_t a = lin + done, off = a & 0xFFFu;
        uint32_t c = 0x1000u - off;
        const uint8_t *p = page_host(a >> 12, fault);
        if (!p)
            break;
        if (c > n - done)
            c = n - done;
        memcpy(d + done, p + off, c);
        done += c;
    }
    return done;
}

/* THE BYTES BEING DECODED, a run of them at a time: decode() wants fifteen at
   every instruction, and the way through the pager costs more than the rest of
   it. Good for as long as nobody writes guest memory: one x86_jit_translate(). */
static uint8_t  win[96];
static uint32_t win_lin, win_n;

/* The code at eip, 15 bytes of it if there are (then zeros). */
static const uint8_t *code_at(uint32_t eip, uint32_t *have, int fault)
{
    if (eip - win_lin >= win_n || win_n - (eip - win_lin) < 16u) {
        uint32_t n = 0x1000u - (eip & 0xFFFu);  /* no page is faulted in early */
        n = n < 16u ? 16u : n > 72u ? 72u : n;
        win_lin = eip;
        win_n = code_copy(win, eip, n, fault);
        memset(win + win_n, 0, 24);
    }
    *have = win_n - (eip - win_lin);
    return win + (eip - win_lin);
}

/* ---- decoding ----------------------------------------------------------- */

enum { J_STOP, J_NOP, J_ALU, J_TEST, J_MOV, J_LEA, J_XCHG, J_INC, J_DEC, J_NOT,
       J_NEG, J_SHI, J_SHCL, J_SHD, J_MOVX, J_IMUL, J_MUL, J_DIV, J_PUSH, J_POP,
       J_JCC, J_LOOP, J_JCXZ, J_JMP, J_CALL, J_JMPI, J_CALLI, J_RET, J_SETCC,
       J_CWDE, J_CDQ, J_BSWAP, J_LEAVE, J_MOVS, J_STOS, J_LODS, J_REP, J_PORT,
       J_FLAG, J_PUSHA, J_POPA };
enum { NR = 0xFF };
enum { M_NO, M_DST, M_SRC };        /* which operand is the memory one */

typedef struct {
    uint32_t eip, disp, imm, t;     /* t: branch target */
    uint8_t  op, alu, size, ssize;  /* ssize: MOVZX/MOVSX source; |0x80 signed */
    uint8_t  mem, rd, rs, isimm;
    uint8_t  base, index, scale, len;
    uint8_t  dispdyn, immdyn;       /* offset of a dynamic imm32/disp32, 0 none */
    uint8_t  fdef, fuse, live, tlive, clob, opc;
} JI;

static const uint8_t cc_use[8] = { FO, FC, FZ, FC | FZ, FS, FP, FS | FO, FZ | FS | FO };

static uint32_t rd32(const uint8_t *p) { return *(const u32u *)p; }

/* A third of a translation's time is spent here: for speed. */
#pragma GCC push_options
#pragma GCC optimize("O2")

/* ModRM at p[pos]; returns the position past it, SIB and displacement. The
   register field goes to *reg; mod 3 leaves base = NR, index = the rm field and
   returns with *ismem = 0. */
static uint32_t modrm(JI *j, const uint8_t *p, uint32_t pos, uint32_t *reg, uint32_t *ismem,
                      uint32_t *dispoff)
{
    const uint32_t m = p[pos++], mod = m >> 6;
    uint32_t rm = m & 7u;
    *reg = (m >> 3) & 7u;
    *dispoff = 0;
    if (mod == 3u) {
        *ismem = 0;
        j->index = (uint8_t)rm;
        return pos;
    }
    *ismem = 1;
    if (rm == 4u) {
        const uint32_t s = p[pos++];
        rm = s & 7u;
        if (((s >> 3) & 7u) != 4u) {
            j->index = (uint8_t)((s >> 3) & 7u);
            j->scale = (uint8_t)(s >> 6);
        }
    }
    if (mod == 0u && rm == 5u) {
        *dispoff = pos;
        j->disp = rd32(p + pos);
        return pos + 4u;
    }
    j->base = (uint8_t)rm;
    if (mod == 1u) {
        j->disp = (uint32_t)(int32_t)(int8_t)p[pos];
        return pos + 1u;
    }
    if (mod == 2u) {
        *dispoff = pos;
        j->disp = rd32(p + pos);
        return pos + 4u;
    }
    return pos;
}

/* One guest instruction. J_STOP for one the translator does not take. */
static void decode(JI *j, uint32_t eip, int fault)
{
    uint32_t pos = 0, opsz = 4, rep = 0, b, reg = 0, ism = 0, doff = 0, ioff = 0, w, have;
    const uint8_t *p = code_at(eip, &have, fault);

    _Static_assert(sizeof(JI) == 36, "cleared by words: it is done ~18 times a block");
    u32u *z = (u32u *)j;
    z[0] = eip;
    z[1] = z[2] = z[3] = z[4] = z[5] = z[6] = z[7] = z[8] = 0;
    j->base = j->index = NR;
    j->clob = 1;
    for (;;) {
        static const uint32_t pfx[8] = { 0, 0x40404040u, 0, 0x40u, 0, 0, 0, 0xC0000u };
        b = p[pos++];
        if (!(pfx[b >> 5] >> (b & 31u) & 1u))
            break;
        if (b == 0x66u)
            opsz = 2;
        else if (b >= 0xF2u)
            rep = b;                /* the other four: base 0, the flat model */
        if (pos > 4u)
            goto stop;
    }
    j->opc = (uint8_t)b;
    w = (b & 1u) ? opsz : 1u;
    j->size = (uint8_t)w;
    if (rep && (b & 0xFCu) != 0xA4u && (b & 0xFEu) != 0xAAu)
        goto stop;

    if (b < 0x40u && (b & 7u) < 6u) {                       /* ALU */
        j->op = J_ALU;
        j->alu = (uint8_t)(b >> 3);
        j->fdef = FALL;
        if ((b & 4u) == 0u) {
            pos = modrm(j, p, pos, &reg, &ism, &doff);
            if (b & 2u) {
                j->rd = (uint8_t)reg;
                j->mem = ism ? M_SRC : M_NO;
                j->rs = j->index;
            } else {
                j->rs = (uint8_t)reg;
                j->mem = ism ? M_DST : M_NO;
                j->rd = j->index;
            }
        } else {
            j->isimm = 1;
            goto imm;
        }
        goto alu_done;
    }
    switch (b) {
    case 0x40: case 0x41: case 0x42: case 0x43: case 0x44: case 0x45: case 0x46: case 0x47:
    case 0x48: case 0x49: case 0x4A: case 0x4B: case 0x4C: case 0x4D: case 0x4E: case 0x4F:
        j->op = b & 8u ? J_DEC : J_INC;
        j->size = (uint8_t)opsz;
        j->rd = b & 7u;
        j->fdef = FALL & ~FC;
        j->clob = 0;
        break;
    case 0x50: case 0x51: case 0x52: case 0x53: case 0x54: case 0x55: case 0x56: case 0x57:
        j->op = J_PUSH;
        j->rs = b & 7u;
        goto stack32;
    case 0x58: case 0x59: case 0x5A: case 0x5B: case 0x5C: case 0x5D: case 0x5E: case 0x5F:
        j->op = J_POP;
        j->rd = b & 7u;
    stack32:
        j->size = 4;
        if (opsz != 4u)
            goto stop;
        break;
    case 0x60: case 0x61:
        j->op = b & 1u ? J_POPA : J_PUSHA;
        goto stack32;
    case 0x68:
        j->op = J_PUSH;
        j->isimm = 1;
        j->size = 4;
        if (opsz != 4u)
            goto stop;
        ioff = pos;
        j->imm = rd32(p + pos);
        pos += 4;
        break;
    case 0x6A:
        j->op = J_PUSH;
        j->isimm = 1;
        j->imm = (uint32_t)(int32_t)(int8_t)p[pos++];
        goto stack32;
    case 0x69: case 0x6B:
        pos = modrm(j, p, pos, &reg, &ism, &doff);
        j->op = J_IMUL;
        j->size = 4;
        j->rd = (uint8_t)reg;
        j->rs = j->index;
        j->mem = ism ? M_SRC : M_NO;
        j->isimm = 1;
        j->fdef = FALL;
        if (opsz != 4u)
            goto stop;
        if (b == 0x69u) {
            j->imm = rd32(p + pos);
            pos += 4;
        } else
            j->imm = (uint32_t)(int32_t)(int8_t)p[pos++];
        break;
    case 0x70: case 0x71: case 0x72: case 0x73: case 0x74: case 0x75: case 0x76: case 0x77:
    case 0x78: case 0x79: case 0x7A: case 0x7B: case 0x7C: case 0x7D: case 0x7E: case 0x7F:
        j->imm = (uint32_t)(int32_t)(int8_t)p[pos++];
    jcc:
        j->op = J_JCC;
        j->alu = b & 15u;
        j->fuse = cc_use[(b & 15u) >> 1];
        j->clob = (b & 14u) == 10u;
        goto rel;
    case 0x80: case 0x81: case 0x83:
        pos = modrm(j, p, pos, &reg, &ism, &doff);
        j->op = J_ALU;
        j->alu = (uint8_t)reg;
        j->mem = ism ? M_DST : M_NO;
        j->rd = j->index;
        j->isimm = 1;
        j->fdef = FALL;
        if (b == 0x83u) {
            j->imm = (uint32_t)(int32_t)(int8_t)p[pos++];
            goto alu_done;
        }
        goto imm;
    case 0x84: case 0x85:
        pos = modrm(j, p, pos, &reg, &ism, &doff);
        j->op = J_TEST;
        j->mem = ism ? M_DST : M_NO;
        j->rd = j->index;
        j->rs = (uint8_t)reg;
        j->fdef = FALL;
        break;
    case 0x86: case 0x87:
        pos = modrm(j, p, pos, &reg, &ism, &doff);
        j->op = J_XCHG;
        j->mem = ism ? M_DST : M_NO;
        j->rd = j->index;
        j->rs = (uint8_t)reg;
        j->clob = (uint8_t)ism;
        if (ism && w == 1u && reg > 3u)
            goto stop;              /* no register left for the high byte */
        break;
    case 0x88: case 0x89: case 0x8A: case 0x8B:
        pos = modrm(j, p, pos, &reg, &ism, &doff);
        j->op = J_MOV;
        if (b & 2u) {
            j->rd = (uint8_t)reg;
            j->rs = j->index;
            j->mem = ism ? M_SRC : M_NO;
        } else {
            j->rs = (uint8_t)reg;
            j->rd = j->index;
            j->mem = ism ? M_DST : M_NO;
        }
        j->clob = (uint8_t)ism;
        break;
    case 0x8D:
        pos = modrm(j, p, pos, &reg, &ism, &doff);
        if (!ism || opsz != 4u)
            goto stop;
        j->op = J_LEA;
        j->rd = (uint8_t)reg;
        j->clob = 0;
        break;
    case 0x90:
        j->op = J_NOP;
        j->clob = 0;
        break;
    case 0x91: case 0x92: case 0x93: case 0x94: case 0x95: case 0x96: case 0x97:
        j->op = J_XCHG;
        j->size = (uint8_t)opsz;
        j->rd = b & 7u;
        j->clob = 0;
        break;
    case 0x98: case 0x99:
        j->op = b & 1u ? J_CDQ : J_CWDE;
        j->size = (uint8_t)opsz;
        j->clob = 0;
        break;
    case 0xA0: case 0xA1: case 0xA2: case 0xA3:
        j->op = J_MOV;
        doff = pos;
        j->disp = rd32(p + pos);
        pos += 4;
        j->mem = b & 2u ? M_DST : M_SRC;
        break;
    case 0xA4: case 0xA5: case 0xAA: case 0xAB:
        j->op = b & 8u ? J_STOS : J_MOVS;
        if (rep) {
            j->ssize = j->op;
            j->op = J_REP;
        }
        break;
    case 0xAC: case 0xAD:
        j->op = J_LODS;
        break;
    case 0xA8: case 0xA9:
        j->op = J_TEST;
        j->isimm = 1;
        j->fdef = FALL;
        goto imm;
    case 0xB0: case 0xB1: case 0xB2: case 0xB3: case 0xB4: case 0xB5: case 0xB6: case 0xB7:
        j->op = J_MOV;
        j->size = 1;
        j->rd = b & 7u;
        j->isimm = 1;
        j->clob = 0;
        goto imm;
    case 0xB8: case 0xB9: case 0xBA: case 0xBB: case 0xBC: case 0xBD: case 0xBE: case 0xBF:
        j->op = J_MOV;
        j->size = (uint8_t)opsz;
        j->rd = b & 7u;
        j->isimm = 1;
        j->clob = 0;
        goto imm;
    case 0xC0: case 0xC1: case 0xD0: case 0xD1: case 0xD2: case 0xD3:
        pos = modrm(j, p, pos, &reg, &ism, &doff);
        j->alu = (uint8_t)(reg == 6u ? 4u : reg);
        j->rd = j->index;
        j->mem = ism ? M_DST : M_NO;
        if (reg == 2u || reg == 3u)
            goto stop;                                      /* RCL, RCR */
        if (b & 2u) {                                       /* by CL */
            j->op = J_SHCL;
            j->clob = 0;
            if (ism || w != 4u || reg < 2u)
                goto stop;
            break;
        }
        j->imm = (b & 0x10u ? 1u : p[pos++]) & 31u;
        j->op = J_SHI;
        if (!j->imm) {
            if (ism)
                goto stop;
            j->op = J_NOP;
            j->clob = 0;
            break;
        }
        if (reg < 2u) {                                     /* ROL, ROR */
            j->fdef = FC | FO;
            j->clob = 0;
            if (ism || w != 4u)
                goto stop;
        } else {
            j->fdef = FALL;
            if (j->alu == 4u && j->imm > w * 8u - 1u)
                goto stop;
        }
        break;
    case 0xC2:
        j->imm = p[pos] | (uint32_t)p[pos + 1u] << 8;
        pos += 2;
        /* fall through */
    case 0xC3:
        j->op = J_RET;
        if (j->imm & 3u)
            goto stop;
        goto stack32;
    case 0xC6: case 0xC7:
        pos = modrm(j, p, pos, &reg, &ism, &doff);
        if (reg)
            goto stop;
        j->op = J_MOV;
        j->rd = j->index;
        j->mem = ism ? M_DST : M_NO;
        j->isimm = 1;
        j->clob = (uint8_t)ism;
        goto imm;
    case 0xC9:
        j->op = J_LEAVE;
        goto stack32;
    case 0xE2: case 0xE3:
        j->op = b & 1u ? J_JCXZ : J_LOOP;
        j->imm = (uint32_t)(int32_t)(int8_t)p[pos++];
        goto rel;
    case 0xE4: case 0xE5: case 0xE6: case 0xE7:
        j->imm = p[pos++];
        j->op = J_PORT;
        break;
    case 0xEC: case 0xED: case 0xEE: case 0xEF:
        j->imm = 0x10000u;
        j->op = J_PORT;
        break;
    case 0xE8: case 0xE9:
        j->op = b & 1u ? J_JMP : J_CALL;
        j->clob = !(b & 1u);
        j->imm = rd32(p + pos);
        pos += 4;
        goto rel;
    case 0xEB:
        j->op = J_JMP;
        j->clob = 0;
        j->imm = (uint32_t)(int32_t)(int8_t)p[pos++];
    rel:
        if (opsz != 4u)
            goto stop;
        j->t = eip + pos + j->imm;
        if (j->t >> 24)
            goto stop;
        break;
    case 0xF5: case 0xF8: case 0xF9: case 0xFC: case 0xFD:
        j->op = J_FLAG;
        j->alu = (uint8_t)b;
        j->clob = 0;
        if (b < 0xFCu)
            j->fdef = FC;
        if (b == 0xF5u)
            j->fuse = FC;
        break;
    case 0xF6: case 0xF7:
        pos = modrm(j, p, pos, &reg, &ism, &doff);
        j->rd = j->index;
        j->mem = ism ? M_DST : M_NO;
        switch (reg) {
        case 0: case 1:
            j->op = J_TEST;
            j->isimm = 1;
            j->fdef = FALL;
            goto imm;
        case 2:
            j->op = J_NOT;
            j->clob = (uint8_t)ism;
            break;
        case 3:
            j->op = J_NEG;
            j->fdef = FALL;
            break;
        default:
            if (w != 4u)
                goto stop;
            j->op = reg < 6u ? J_MUL : J_DIV;
            j->alu = reg & 1u;                              /* signed */
            j->mem = ism ? M_SRC : M_NO;
            j->rs = j->rd;
            if (reg < 6u)
                j->fdef = FALL;                 /* DIV leaves them alone: #DE */
        }
        break;
    case 0xFE: case 0xFF:
        pos = modrm(j, p, pos, &reg, &ism, &doff);
        j->rd = j->rs = j->index;
        j->mem = ism ? M_DST : M_NO;
        if (reg < 2u) {
            j->op = reg ? J_DEC : J_INC;
            j->fdef = FALL & ~FC;
            j->clob = (uint8_t)ism;
            break;
        }
        if (b == 0xFEu || opsz != 4u)
            goto stop;
        j->mem = ism ? M_SRC : M_NO;
        if (reg == 2u)
            j->op = J_CALLI;
        else if (reg == 4u) {
            j->op = J_JMPI;
            j->clob = (uint8_t)ism;
        } else if (reg == 6u)
            j->op = J_PUSH;
        else
            goto stop;
        break;
    case 0x0F:
        b = p[pos++];
        j->size = (uint8_t)opsz;
        if ((b & 0xF0u) == 0x80u) {
            j->imm = rd32(p + pos);
            pos += 4;
            goto jcc;
        }
        if ((b & 0xF0u) == 0x90u) {
            pos = modrm(j, p, pos, &reg, &ism, &doff);
            j->op = J_SETCC;
            j->size = 1;
            j->alu = b & 15u;
            j->fuse = cc_use[(b & 15u) >> 1];
            j->rd = j->index;
            j->mem = ism ? M_DST : M_NO;
            j->clob = (b & 14u) == 10u;
            break;
        }
        if (b >= 0xC8u && b < 0xD0u) {
            j->op = J_BSWAP;
            j->rd = b & 7u;
            j->clob = 0;
            if (opsz != 4u)
                goto stop;
            break;
        }
        switch (b) {
        case 0xA4: case 0xAC:
            pos = modrm(j, p, pos, &reg, &ism, &doff);
            j->op = J_SHD;
            j->alu = b == 0xACu;
            j->rd = j->index;
            j->rs = (uint8_t)reg;
            j->imm = p[pos++] & 31u;
            j->fdef = FALL;
            if (ism || opsz != 4u || j->imm < 2u)
                goto stop;                      /* by one defines OF */
            break;
        case 0xAF:
            pos = modrm(j, p, pos, &reg, &ism, &doff);
            j->op = J_IMUL;
            j->rd = (uint8_t)reg;
            j->rs = j->index;
            j->mem = ism ? M_SRC : M_NO;
            j->fdef = FALL;
            if (opsz != 4u)
                goto stop;
            break;
        case 0xB6: case 0xB7: case 0xBE: case 0xBF:
            pos = modrm(j, p, pos, &reg, &ism, &doff);
            j->op = J_MOVX;
            j->ssize = (uint8_t)((b & 1u ? 2u : 1u) | (b & 8u ? 0x80u : 0u));
            j->rd = (uint8_t)reg;
            j->rs = j->index;
            j->mem = ism ? M_SRC : M_NO;
            j->clob = (uint8_t)ism;
            break;
        default:
            goto stop;
        }
        break;
    default:
        goto stop;
    }
    goto done;

imm:
    if (j->size == 1u)
        j->imm = (uint32_t)(int32_t)(int8_t)p[pos++];
    else if (j->size == 2u) {
        j->imm = (uint32_t)(int32_t)(int16_t)(p[pos] | p[pos + 1u] << 8);
        pos += 2;
    } else {
        ioff = pos;
        j->imm = rd32(p + pos);
        pos += 4;
    }
    if (j->op != J_ALU)
        goto done;
alu_done:
    if (j->alu == 2u || j->alu == 3u) {                     /* ADC, SBB */
        j->fuse = FC;
        j->clob = j->mem != M_NO;
        if (j->size != 4u || (j->mem == M_DST && j->isimm && modimm(j->imm) < 0))
            goto stop;
    }
done:
    if (pos > have || pos > 15u)
        goto stop;
    j->len = (uint8_t)pos;
    if (eip + pos - smc_lo < smc_n + pos)       /* nearly never */
        for (uint32_t i = 0; i < nsmc; i++) {
            const uint32_t a = smc[i].lin, n = smc[i].n;
            if (a + n <= eip || a >= eip + pos)
                continue;
            if (n == 4u && ioff && a == eip + ioff && j->mem != M_DST
                && (j->op == J_ALU || j->op == J_MOV) && j->size == 4u
                && j->alu != 2u && j->alu != 3u)
                j->immdyn = (uint8_t)ioff;
            else if (n == 4u && doff && a == eip + doff && j->mem)
                j->dispdyn = (uint8_t)doff;
            else
                goto stop;
        }
    return;
stop:
    j->op = J_STOP;
    j->len = 0;
    j->fdef = 0;
    j->fuse = FALL;
}

static Blk *find(uint32_t eip);
/* The block being made, and how many of it are decoded. */
static JI       ji[MAXI + 1u];
static uint32_t nji;

/* The flags the code at `eip` can still read of what it is handed. */
static uint32_t live_at(uint32_t eip, uint32_t depth)
{
    uint32_t und = FALL, live = 0, k = nji;
    JI j;
    if (x86_jit_allflags)
        return FALL;
    for (uint32_t i = 0; i < 12u; i++) {
        if (++k >= nji && eip - ji[0].eip <= ji[nji - 1u].eip - ji[0].eip)
            for (k = 0; k < nji && ji[k].eip != eip; k++)
                ;                               /* into the block itself: a loop */
        const Blk *b;
        if (k < nji && ji[k].eip == eip)
            j = ji[k];
        else if (nretpg && ret_page(eip >> 12))
            break;
        else if ((b = find(eip)) != 0)
            return live | (b->sum & und);
        else
            decode(&j, eip, 0);
        live |= j.fuse & und;
        und &= ~(uint32_t)j.fdef;
        if (!und)
            return live;
        if (j.op == J_STOP || j.op == J_RET || j.op == J_JMPI || j.op == J_CALLI)
            break;
        if (j.op == J_JCC || j.op == J_LOOP || j.op == J_JCXZ) {
            if (depth >= 2u)
                break;
            live |= live_at(j.t, depth + 1u) & und;
        }
        eip = j.op == J_JMP || j.op == J_CALL ? j.t : eip + j.len;
    }
    return live | und;
}

#pragma GCC pop_options

/* ---- blocks -------------------------------------------------------------- */

#define EIP_OF(b) ((b)->eip_len & 0xFFFFFFu)
#define LEN_OF(b) ((b)->eip_len >> 24)
#define HASH(e)   (((e) ^ (e) >> 10) & (NHEAD - 1u))         /* and x86_jit_wrap */
#define HOT(e)    (((e) ^ (e) >> 10) & (NHOT - 1u))

static uint32_t host_of(const Blk *b) { return (uint32_t)(uintptr_t)(code_base + b->code) | 1u; }

static Blk *find(uint32_t eip)
{
    for (uint32_t i = head[HASH(eip)]; i != NOBLK; i = blk[i].next)
        if (EIP_OF(&blk[i]) == eip)
            return &blk[i];
    return 0;
}

static uint32_t *jt_of(uint32_t eip) { return &JT[((eip ^ eip >> 7) & 127u) * 2u]; }
static void jt_put(uint32_t eip, uint32_t host)
{
    uint32_t *e = jt_of(eip);
    e[0] = eip;
    e[1] = host;
}

/* Of a block's guest bytes. A dword in smc[] counts as zero. *all = 0: some of
   them are not in memory (and `fault` says not to bring them). */
static uint32_t block_sum(uint32_t eip, uint32_t len, int fault, uint32_t *all)
{
    uint32_t s = 0, w[16];
    uint8_t *t = (uint8_t *)w;
    for (uint32_t i = 0; i < len; i += sizeof w) {
        const uint32_t c = len - i < sizeof w ? len - i : (uint32_t)sizeof w;
        if (c < sizeof w)
            w[c / 4u] = 0;
        if (code_copy(t, eip + i, c, fault) != c) {
            *all = 0;
            return s;
        }
        for (uint32_t q = 0; q < nsmc; q++)
            for (uint32_t k = 0; k < smc[q].n; k++)
                if (smc[q].lin + k - (eip + i) < c)
                    t[smc[q].lin + k - (eip + i)] = 0;
        for (uint32_t k = 0; k < (c + 3u) / 4u; k++)
            s = (s << 5 | s >> 27) + w[k] * 0x9E3779B1u;
    }
    return s * 0x9E3779B1u;                     /* its low five bits are not kept: into the others */
}

/* Lose a block: whatever still jumps to it finds a link stub at its entry. */
static void drop(Blk *b)
{
    const uint32_t eip = EIP_OF(b), i = (uint32_t)(b - blk);
    uint16_t *e = code_base + b->code, *q = &head[HASH(eip)];
    uint32_t *t = jt_of(eip);

    while (*q != i && *q != NOBLK)
        q = &blk[*q].next;
    if (*q == NOBLK)
        return;                                 /* already gone */
    *q = b->next;
    if (t[0] == eip)
        t[0] = ~0u;
    b->eip_len &= 0xFFFFFFu;                    /* no bytes: nothing overlaps it */
    patch32(e, enc_b(e, far(V_LINK), B_L));
    e[2] = (uint16_t)eip;
    e[3] = (uint16_t)(eip >> 16);
    sync_code(e, 8);
    for (uint32_t k = 0; k < ndyn; )
        if (dyn[k].own == i)
            dyn[k] = dyn[--ndyn];
        else
            k++;
    x86_jit_drops++;
}

/* x86_jit_ret up to its miss, and the way to the rest of it. */
#define RET_HW 16u
static void ways_out(void)
{
    static void (*const fn[V_N])(void) = {
        x86_jit_mem, x86_jit_memf, x86_jit_link, x86_jit_stop, x86_jit_budget,
        x86_jit_mat, x86_jit_div, x86_jit_port, x86_jit_rep, x86_jit_ret_miss };
    const uint16_t *r = (const uint16_t *)((uintptr_t)x86_jit_ret & ~(uintptr_t)1u),
                   *e = (const uint16_t *)((uintptr_t)x86_jit_ret_miss & ~(uintptr_t)1u);
    cp = code_base;
    for (uint32_t i = 0; i < V_N; i++) {
        W(0xF8DFF000u);                         /* LDR.W pc, [pc, #0] */
        put_word((uint32_t)(uintptr_t)fn[i] | 1u);
    }
    while (r < e)
        H(*r++);
    W(enc_b(cp, far(V_RETS), B_W));
    sync_code(code_base, 8u * V_N + 2u * RET_HW);
}

#ifdef X86_JIT_WATCH_ALL                         /* the bench: data in watched pages */
static void watch_all(void)
{
    for (uint32_t page = X86_JIT_WATCH_ALL; page < X86_JIT_WATCH_ALL + 64u; page++) {
        x86_jit_wpage[page & 127u] = (uint16_t)page;
        wpg[page & 127u].mask = 0x8421084210842108ull;
        x86_pager_refold(page);
    }
}
#else
#define watch_all() ((void)0)
#endif

void x86_jit_flush(void)
{
    if (!x86_jit_wpage)
        return;
    memset(head, 0xFF, sizeof head);
    for (uint32_t i = 0; i < 128u; i++)
        JT[i * 2u] = ~0u;
    nblk = ndyn = nlasthit = nthunk = nroll = nretpg = 0;
    CPU_ROLL[0] = CPU_ROLL[1];
    CPU_DIRTY = 0;
    cp = code_base + 4u * V_N + RET_HW;
    x86_jit_blocks = x86_jit_bytes = 0;
    for (uint32_t i = 0; i < X86_JIT_WPAGES; i++) {
        const uint32_t page = x86_jit_wpage[i];
        x86_jit_wpage[i] = 0xFFFFu;
        wpg[i].tag = ~0u;
        wpg[i].mask = 0;
        if (page != 0xFFFFu)
            x86_pager_refold(page);
    }
    watch_all();
}

/* The counters start at what is left to HOT_MAX, for the glue compares with a
   constant. `heat`: times HOT_WRAP and HOT_LINK. */
static uint32_t heat = 1, now, full_at, hopeless;
#define HOT0 (X86_JIT_HOT_MAX - heat * X86_JIT_HOT_WRAP)
/* The cache is full. Again, soon after the last time: what this title runs does
   not fit. If only what is run more often goes in, it may; if it does not even
   so, less of it translated is a loss, and it goes back. */
static void heat_full(void)
{
    const uint32_t was = heat;
    if (now - full_at < X86_JIT_FULL_SOON && !hopeless) {
        if (heat * X86_JIT_HOT_WRAP < X86_JIT_HOT_MAX)
            heat *= 2;
        else {
            heat = 1;
            hopeless = 1;
        }
    }
    full_at = now;
    x86_jit_heat = heat;
    x86_jit_flush();
    x86_jit_flushes++;
    if (heat != was)
        memset(x86_jit_hot, (int)HOT0, NHOT);
}

/* May `page` hold translated code? */
static int watchable(uint32_t page)
{
    const uint32_t w = x86_jit_wpage[page & (X86_JIT_WPAGES - 1u)];
    if (page >= 0xA0u && page < 0x110u)
        return 0;                               /* video, ROM, UMB, EMS frame, A20's alias */
#ifndef X86_JIT_BENCH
    if (x86_mod_ems && page >= 0x400u && page < 0x500u)
        return 0;                               /* EMS pages, seen twice */
#endif
    return w == 0xFFFFu || w == page;
}
static void watch(uint32_t lin, uint32_t len)
{
    for (uint32_t a = lin & ~63u; a < lin + len; a += 64u) {
        const uint32_t page = a >> 12, i = page & (X86_JIT_WPAGES - 1u);
        if (x86_jit_wpage[i] != page) {
            x86_jit_wpage[i] = (uint16_t)page;
            wpg[i].tag = ~0u;
            wpg[i].mask = 0;
            x86_pager_refold(page);
        }
        wpg[i].mask |= 1ull << ((a >> 6) & 63u);
    }
}
static int mask_hit(uint32_t lin, uint32_t n)
{
    for (uint32_t a = lin & ~63u; a < lin + n; a += 64u) {
        const uint32_t page = a >> 12, i = page & (X86_JIT_WPAGES - 1u);
        if (x86_jit_wpage[i] == page && (wpg[i].mask >> ((a >> 6) & 63u)) & 1u)
            return 1;
    }
    return 0;
}

/* The pager has taken out the entry of `page`, a watched one. */
void x86_jit_gone(uint32_t page)
{
    wpg[page & (X86_JIT_WPAGES - 1u)].tag = ~0u;
}
/* A watched page's frame, and where its data is from now on. */
static uint8_t *frame_in(uint32_t page)
{
    uint8_t *f = x86_jit_known(page << 12);
    if (f)
        return f;
    f = x86_pager_frame(page);
    if (f) {
        wpg[page & (X86_JIT_WPAGES - 1u)].tag = page;
        wpg[page & (X86_JIT_WPAGES - 1u)].k = (uint32_t)(uintptr_t)f - (page << 12);
    }
    return f;
}

static uint32_t in_smc(uint32_t lin, uint32_t n)
{
    for (uint32_t i = 0; i < nsmc; i++)
        if (lin >= smc[i].lin && lin + n <= smc[i].lin + smc[i].n)
            return 1;
    return 0;
}
static uint32_t block_at(uint32_t i, uint32_t lin, uint32_t n);
/* Lose the rolls with a byte in [lin, lin + n). Nothing jumps to one but C, so out
   of the table is gone; the one that runs ends with the copy it is in. */
static uint32_t roll_drop(uint32_t lin, uint32_t n)
{
    uint32_t any = 0, *now = CPU_ROLL;
    for (uint32_t i = 0; i < nroll; ) {
        const Roll *r = &roll[i];
        if (r->lo >= lin + n || r->hi + r->len <= lin) {
            i++;
            continue;
        }
        if (i == roll_on) {
            if (now[0] != now[1]) {
                const uint32_t k = (uint32_t)((int32_t)(now[1] - now[0]) / (int32_t)r->step) - 1u;
                now[1] = now[0] + r->step;
                now[2] -= k * r->len;
                CPU->pit_counter += (int32_t)(k * r->insns);
            }
            roll_on = ~0u;                      /* for the rest of the copy, not in the table */
        } else if (roll_on == nroll - 1u)
            roll_on = i;
        roll[i] = roll[--nroll];
        any = 1;
    }
    return any;
}
/* The floors of Heretic and Hexen: a RET is written over the first byte of the copy
   where this strip ends, the loop is called, and the byte is put back. That is no other
   code, it is where to stop. 1: it is that, and the rolls at lin know. */
static uint32_t ret_habit(uint32_t lin)
{
    const uint32_t page = lin >> 12, from = (page << 12) - 1u;
    if (ret_page(page))
        return 1;
    if (nretpg == NRETPG)
        return 0;
    retpg[nretpg++] = (uint16_t)page;
    for (uint32_t i = 0; (i = block_at(i, from, 0x1001u)) < nblk; i++)
        drop(&blk[i]);                          /* they took flags for dead */
    return 1;
}
static uint32_t roll_ret(uint32_t lin)
{
    uint32_t mine = 0;
    uint8_t v;
    for (uint32_t i = 0; i < nroll; i++) {
        Roll *r = &roll[i];
        const uint32_t off = lin - r->lo;
        if (off >= r->hi + r->len - r->lo)
            continue;
        if (off % r->len || (i == roll_on && CPU_ROLL[0] != CPU_ROLL[1]) || code_copy(&v, lin, 1, 0) != 1u)
            return 0;
        if (v == r->op) {
            if (r->ret == lin)
                r->ret = 0;
        } else if (v == 0xC3u && (!r->ret || r->ret == lin))
            r->ret = lin;
        else
            return 0;
        mine = 1;
    }
    return mine && ret_habit(lin);
}
/* The same store, and there is no loop yet, or not of that copy: do not call the byte a
   habit, or there never will be. */
static uint32_t ret_in_copies(uint32_t lin, uint32_t n)
{
    uint8_t c[6], d[6];
    if (n != 1u || code_copy(c, lin, sizeof c, 0) != sizeof c)
        return 0;
    for (uint32_t i = 0; i < nroll; i++)
        if (lin - roll[i].lo < roll[i].hi + roll[i].len - roll[i].lo)
            return ret_habit(lin);
    /* It is like the copy behind it, or, the last ones, the one before: one of those
       called a habit and the loop would be lost for good. (Put back: the RET may have
       been written when nobody watched the page.) */
    const uint32_t k = c[0] == 0xC3u;
    for (uint32_t p = 8; p < 59u; p++)
        if ((code_copy(d, lin + p, sizeof d, 0) == sizeof d && !memcmp(d + k, c + k, sizeof d - k))
            || (code_copy(d, lin - p, sizeof d, 0) == sizeof d && !memcmp(d + k, c + k, sizeof d - k)))
            return ret_habit(lin);
    return 0;
}
static void smc_add(uint32_t lin, uint32_t n)
{
    for (uint32_t i = 0; i < nsmc; i++)
        if (smc[i].lin == lin && smc[i].n == n)
            return;
    if (nsmc == NSMC) {                         /* start again, without any */
        nsmc = 0;
        roll_drop(0, 0x1000000u);
        for (uint32_t i = 0; i < nblk; i++)
            if (LEN_OF(&blk[i]))
                drop(&blk[i]);
    }
    if (!nsmc)
        smc_lo = lin, smc_n = n;
    if (lin < smc_lo)
        smc_n += smc_lo - lin, smc_lo = lin;
    if (lin + n > smc_lo + smc_n)
        smc_n = lin + n - smc_lo;
    /* From here on a store there drops no block, so none may keep a byte of it
       for a constant: hit() marks FOUR bytes where one changed, and a block that
       begins in the other three outlived the change that marked them. */
    for (uint32_t i = 0; (i = block_at(i, lin, n)) < nblk; i++)
        drop(&blk[i]);
    roll_drop(lin, n);
    smc[nsmc].lin = lin;
    smc[nsmc].n = n;
    nsmc++;
}
/* Code at `lin` was changed by a store of n bytes: the second time the same
   one is, it is a habit. */
static void hit(uint32_t lin, uint32_t n)
{
    for (uint32_t i = 0; i < 8u && i < nlasthit; i++)
        if (lasthit[i] == lin) {
            smc_add(lin, n);
            return;
        }
    lasthit[nlasthit++ & 7u] = lin;
}
static void dyn_refresh(uint32_t lin, uint32_t n)
{
    for (uint32_t i = 0; i < ndyn; i++)
        if (dyn[i].lin < lin + n && dyn[i].lin + 4u > lin) {
            uint8_t t[4];
            if (code_copy(t, dyn[i].lin, 4, 0) == 4u)
                *dyn[i].lit = rd32(t);
            else {                              /* written, and paged out since */
                drop(&blk[dyn[i].own]);         /* takes its entries off the list */
                i = ~0u;
            }
        }
}

/* The first block from the i-th on with a byte in [lin, lin + n); nblk if none.
   Every store next to translated code comes here, with hundreds of blocks. */
__attribute__((optimize("O2")))
static uint32_t block_at(uint32_t i, uint32_t lin, uint32_t n)
{
    const uint32_t lo = lin - 255u, span = n + 255u, end = nblk;
    for (; i < end; i++) {
        const uint32_t w = blk[i].eip_len, e = w & 0xFFFFFFu;
        if (e - lo < span && w >> 24 && e + (w >> 24) > lin && e < lin + n)
            break;
    }
    return i;
}

/* n bytes at lin, a watched page, have other values. Did a block have them for
   code? */
static uint32_t changed(uint32_t lin, uint32_t n)
{
    uint32_t any = 0;
    if (in_smc(lin, n)) {
        dyn_refresh(lin, n);
        return 0;
    }
    if (!mask_hit(lin, n))
        return 0;
    if (nroll && !(n == 1u && roll_ret(lin)))
        any = roll_drop(lin, n);
    for (uint32_t i = 0; (i = block_at(i, lin, n)) < nblk; i++) {
        drop(&blk[i]);
        any = 1;
    }
    dyn_refresh(lin, n);
    return any;
}
/* A translated block has stored n bytes at lin. */
static void stored(uint32_t lin, uint32_t n)
{
    if (changed(lin, n) && !ret_in_copies(lin, n))
        hit(lin, n);
}

void x86_jit_wrote(uint32_t lin, uint32_t n)
{
    if (!x86_jit_wpage || !n)
        return;
    if (n < 0x10000u && !mask_hit(lin, n))
        return;
    uint32_t c = CPU_DIRTY;
    for (uint32_t i = 0; i < c; i++)
        if (dirty[i].lin == lin && dirty[i].n >= n)
            return;
    if (c == NDIRTY) {
        dirty[0].lin = 0;
        dirty[0].n = 0x1000000u;
        CPU_DIRTY = 1;
        return;
    }
    dirty[c].lin = lin;
    dirty[c].n = n;
    if (n == ONE && code_copy(dirty[c].was, lin, ONE, 0) != ONE)
        dirty[c].n = ONE + 1u;                  /* not all here: by the sums */
    CPU_DIRTY = c + 1u;
}
/* Those writes are done: which blocks did they change? NO PAGE IS BROUGHT IN
   HERE. That is a write too, so it makes a new list, and x86_jit_wrap comes back
   until there is none: a block across two pages that kept evicting each other
   went round for ever (Doom's zone code, under gwemu). */
void x86_jit_settle(void)
{
    const uint32_t c = CPU_DIRTY;
    __typeof__(dirty[0]) d[NDIRTY];
    memcpy(d, dirty, sizeof d);
    CPU_DIRTY = 0;
    for (uint32_t k = 0; k < c; k++) {
        const uint32_t lin = d[k].lin, n = d[k].n;
        uint8_t now[ONE];
        if (n == ONE && code_copy(now, lin, ONE, 0) == ONE) {
            /* Which are other than they were, run by run. The store itself is
               taken for a dword: only its first four count for a habit. */
            uint32_t any = 0;
            for (uint32_t i = 0, e; i < ONE; i = e + 1u) {
                for (e = i; e < ONE && now[e] != d[k].was[e]; e++)
                    ;
                if (e != i && changed(lin + i, e - i) && i < 4u && !ret_in_copies(lin + i, e - i))
                    any = 1;
            }
            if (any)
                hit(lin, 4);
            continue;
        }
        for (uint32_t i = 0; (i = block_at(i, lin, n)) < nblk; i++) {
            uint32_t all = 1;
            const uint32_t s = block_sum(EIP_OF(&blk[i]), LEN_OF(&blk[i]), 0, &all);
            if (!all || (s ^ blk[i].sum) >> 5)
                drop(&blk[i]);
        }
        if (nroll)
            roll_drop(lin, n);
        dyn_refresh(lin, n);
    }
}

/* ---- translation ---------------------------------------------------------- */

enum { L_MEM, L_ENTRY, L_APSR, L_SPILL };
/* Where the guest's flags are: cpu->eflags; the same, or pending from another
   block; the host's NZCV; cpu->jit_fs. */
static uint8_t fs_loc, fs_kind, fs_set, fs_saved;

enum { ST_EXIT, ST_RMW, ST_BAIL, ST_DIV, ST_RUN, ST_SKIP };
typedef struct {
    uint16_t *site, *back;
    uint32_t t;
    uint8_t type, i, cond, lin, gb, live;
    uint8_t loc, kind, set, saved, keep;
} Stub;
static Stub     st[(MAXI + 1u) * 2u];
static uint32_t nst, cur_eip;
static uint16_t *cur_entry;
#define NLIT 8u                                 /* x86_jit_translate cuts a block there */
static struct { uint16_t *site; uint32_t lin; } lits[NLIT];
static uint32_t nlit;

static Stub *stub(uint32_t type, uint32_t cond, uint32_t i)
{
    Stub *s = &st[nst++];
    s->type = (uint8_t)type;
    s->cond = (uint8_t)cond;
    s->i = (uint8_t)i;
    s->site = cp;
    s->back = 0;
    s->live = 0;
    s->loc = fs_loc; s->kind = fs_kind; s->set = fs_set; s->saved = fs_saved; s->keep = fkeep;
    W(0);
    return s;
}

static void flags_def(uint32_t kind, uint32_t set)
{
    fs_kind = (uint8_t)kind;
    fs_set = (uint8_t)(set & (FC | FZ | FS | FO));
    fs_loc = fs_set ? L_APSR : L_MEM;
    fs_saved = 0;
    fkeep = fs_set != 0;
}
static void flags_spill(void)                   /* r0 = the word it stored */
{
    W(0xF3EF8000u);                             /* MRS r0, APSR */
    dpi(A_ORR, 0, 0, 0, fs_kind);
    stc(0, O_FS);
    fs_loc = L_SPILL;
    fs_saved = 1;
}
static void flags_to_mem(void)                  /* r0-r2, lr */
{
    if (fs_loc == L_APSR && !fs_saved)
        flags_spill();
    else if (fs_loc != L_MEM)
        ldc(0, O_FS);
    if (fs_loc == L_ENTRY)
        H(0xB108);                              /* CBZ r0 over the BL */
    if (fs_loc != L_MEM)
        bl(V_MAT);
    fs_loc = L_MEM;
    fkeep = 0;
}
static void flags_reload(void)
{
    ldc(0, O_FS);
    W(0xF3808800u);                             /* MSR APSR_nzcvq, r0 */
    fs_loc = L_APSR;
}

static const int8_t natc[7][16] = {
    /* O   NO  B   AE  E   NE  BE  A   S   NS  P   NP  L   GE  LE  G */
    { -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1 },
    { VS, VC, LO, HS, EQ, NE, LS, HI, MI, PL, -1, -1, LT, GE, LE, GT },     /* SUB */
    { VS, VC, HS, LO, EQ, NE, -1, -1, MI, PL, -1, -1, LT, GE, LE, GT },     /* ADD */
    { -1, -1, -1, -1, EQ, NE, -1, -1, MI, PL, -1, -1, -1, -1, -1, -1 },     /* LOGIC */
    { VS, VC, -1, -1, EQ, NE, -1, -1, MI, PL, -1, -1, LT, GE, LE, GT },     /* INC */
    { -1, -1, HS, LO, EQ, NE, -1, -1, MI, PL, -1, -1, -1, -1, -1, -1 },     /* SHIFT */
    { NE, EQ, NE, EQ, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1 },     /* MUL */
};
/* Leave NZCV so that the returned host condition is x86 condition cc. */
static uint32_t flags_cond(uint32_t cc)
{
    if ((cc & 14u) == 10u) {                    /* P, NP: the parity of pf_src */
        W(0xF8980000u | O_PF);                  /* LDRB.W r0, [r8, #pf_src] */
        dpr(A_EOR, 0, 0, 0, 0, LSR, 4);
        dpr(A_EOR, 0, 0, 0, 0, LSR, 2);
        dpr(A_EOR, 0, 0, 0, 0, LSR, 1);
        dpi(A_AND, 1, 15, 0, 1);
        return cc & 1u ? NE : EQ;
    }
    if (fs_loc == L_SPILL && natc[fs_kind][cc] >= 0)
        flags_reload();
    if (fs_loc == L_APSR && natc[fs_kind][cc] >= 0)
        return (uint32_t)natc[fs_kind][cc];
    flags_to_mem();
    ldc(0, O_EFLAGS);
    static const uint16_t bits[5] = { 0x800, 0x001, 0x040, 0x041, 0x080 };
    if (cc < 10u)
        dpi(A_AND, 1, 15, 0, modimm(bits[cc >> 1]));
    else {
        dpr(A_EOR, 0, 1, 0, 0, LSR, 4);         /* bit 7 = SF ^ OF */
        if (cc < 14u)
            dpi(A_AND, 1, 15, 1, 0x80);
        else {
            dpi(A_AND, 0, 1, 1, 0x80);
            dpi(A_AND, 0, 0, 0, 0x40);
            H(0x4308);                          /* ORRS r0, r1 */
        }
    }
    return cc & 1u ? EQ : NE;
}
/* ARM's C = CF (inv 0, for ADCS) or its complement (inv 1, for SBCS). lr. */
static void carry_in(uint32_t inv)
{
    if (fs_loc == L_SPILL && ((fs_kind == JF_SUB && inv) || (fs_kind != JF_SUB && !inv && natc[fs_kind][2] == HS)))
        flags_reload();
    if (fs_loc == L_APSR && ((fs_kind == JF_SUB && inv) || (!inv && natc[fs_kind][2] == HS)))
        return;
    flags_to_mem();
    ldc(R_LR, O_EFLAGS);
    if (inv)
        dpi(A_EOR, 0, R_LR, R_LR, 1);
    dpr(A_ORR, 1, R_LR, 15, R_LR, LSR, 1);
}

/* Go on at guest address t, where `live` flags are still read. */
static void exit_to(uint32_t t, uint32_t live)
{
    const Blk *b;
    if (fs_loc == L_APSR && !fs_saved && (live & fs_set))
        flags_spill();
    if (t == cur_eip)
        W(enc_b(cp, (uint32_t)(uintptr_t)cur_entry, B_W));
    else if (!x86_jit_hold && (b = find(t)) != 0)
        W(enc_b(cp, host_of(b), B_W));
    else {
        bl(V_LINK);
        put_word(t);
    }
}
static void giveback(uint32_t n)
{
    if (n) {
        ldc(0, O_PIT);
        dpi(A_ADD, 0, 0, 0, (int)n);
        stc(0, O_PIT);
    }
}

/* A dynamic imm32/disp32 at guest address lin. */
static void dynload(uint32_t rd, uint32_t lin)
{
    lits[nlit].site = cp;
    lits[nlit++].lin = lin;
    W(0xF8DF0000u | rd << 12);                  /* LDR.W rd, [pc, #...] */
}

/* The linear address of j's memory operand: the register it is in. r0 or a
   guest register that already is it. r2 survives. */
static uint32_t ea(const JI *j)
{
    if (VARIES(j)) {                            /* j->disp: from the roll's own */
        ldc(0, O_ROLL);
        if (j->disp)
            op3i(A_ADD, 0, 0, 0, j->disp, 1);
        if (j->base != NR)
            op3r(A_ADD, 0, 0, 0, HR[j->base], 0, 0);
        if (j->index != NR)
            op3r(A_ADD, 0, 0, 0, HR[j->index], LSL, j->scale);
        return 0;
    }
    if (j->dispdyn) {
        dynload(0, j->eip + j->dispdyn);
        if (j->base != NR)
            op3r(A_ADD, 0, 0, 0, HR[j->base], 0, 0);
        if (j->index != NR)
            op3r(A_ADD, 0, 0, 0, HR[j->index], LSL, j->scale);
        return 0;
    }
    if (j->base == NR && j->index == NR) {
        movi(0, j->disp);
        return 0;
    }
    if (j->index == NR) {
        if (!j->disp)
            return HR[j->base];
        op3i(A_ADD, 0, 0, HR[j->base], j->disp, 0);
        return 0;
    }
    if (j->base == NR) {
        if (!j->scale && !j->disp)
            return HR[j->index];
        movi(0, j->disp);
        op3r(A_ADD, 0, 0, 0, HR[j->index], LSL, j->scale);
        return 0;
    }
    op3r(A_ADD, 0, 0, HR[j->base], HR[j->index], LSL, j->scale);
    if (j->disp)
        op3i(A_ADD, 0, 0, 0, j->disp, 1);
    return 0;
}
/* r1 = the fold constant of `lin`'s page: host = r1 + lin. Returns the condition
   under which that is not so -- the page is not plain memory, or the access may
   run over its end (any unaligned one is sent the slow way). lr. The index is
   saturated, not masked: an address past 16 MB finds the table's last entry, one
   past 2 GB its first, both held invalid for this (x86_jit_watched: the last page
   is memory with 8 MB of XMS), and C wraps them as the interpreter does. */
static uint32_t xlate(uint32_t lin, uint32_t size, const JI *k)
{
    const uint32_t fixed = k && !k->dispdyn && !VARIES(k);
    const uint32_t konst = fixed && k->base == NR && k->index == NR;
    const uint32_t a = konst ? k->disp : 0;
    if (fixed && k->base == 4u && k->index == NR && !(k->disp & (size - 1u)))
        size = 1;                               /* ESP is a multiple of 4: esp_loose() */
    if (konst && a >> 12 < 1024u)
        W(0xF8D91000u | (a >> 12) * 4u);
    else {
        W(0xF3A0310Cu | lin << 16);             /* USAT r1, #12, lin, ASR #12 */
        W(0xF8591021u);                         /* LDR.W r1, [r9, r1, LSL #2] */
    }
    if (size == 1u || (konst && (a & 0xFFFu) + size <= 0x1000u)) {
        H(0x2900);
        return MI;
    }
    if (konst)
        return AL;
    if (size == 2u) {
        dpr(A_ORR, 1, R_LR, 1, lin, LSL, 31);
        return MI;
    }
    dpr(A_ORR, 0, R_LR, 1, lin, LSL, 30);
    dpi(A_SUB, 1, 15, R_LR, modimm(0x40000000u));
    return HS;
}
static void access_(uint32_t o, uint32_t rt, uint32_t lin, uint32_t c)
{
    if (c != AL)
        it(c);
    bl(V_MEM);
    ldst(o, rt, 1, lin);
}
static void load(const JI *j, uint32_t o, uint32_t size, uint32_t rt)
{
    const uint32_t lin = ea(j);
    access_(o, rt, lin, xlate(lin, size, j));
}
static void store(const JI *j, uint32_t rt)
{
    const uint32_t lin = ea(j);
    access_(st_of[j->size], rt, lin, xlate(lin, j->size, j));
}
/*
 * THE STACK. ESP is a multiple of 4 for as long as translated code runs: the way
 * in checks it (x86_jit_wrap), and an instruction that could change that is
 * followed by a test that leaves (esp_loose()); LEAVE, which uses the new value
 * itself, tests it first and leaves undone. A push, a pop, a call and a
 * return then need no alignment test, and a run of them one lookup.
 */
static void push(uint32_t rt)                   /* not r0, r1, nor ESP */
{
    op3i(A_SUB, 0, R_SP, R_SP, 4, 0);
    access_(STR_W, rt, R_SP, xlate(R_SP, 1, 0));
}
static void pop(uint32_t rt)
{
    access_(LDR_W, rt, R_SP, xlate(R_SP, 1, 0));
    if (rt != R_SP)
        op3i(A_ADD, 0, R_SP, R_SP, 4, 0);
}
static uint32_t esp_loose(const JI *j)
{
    switch (j->op) {
    case J_ALU:
        if (j->mem == M_DST || j->rd != 4u || j->size == 1u || j->alu == 7u)
            return 0;
        return !(j->isimm && !j->immdyn && j->alu != 2u && j->alu != 3u
                 && (j->alu == 4u || !(j->imm & 3u)));
    case J_MOV:
        return j->mem != M_DST && j->rd == 4u && j->size != 1u
            && !(j->isimm && !j->immdyn && !(j->imm & 3u));
    case J_LEA:
        return j->rd == 4u && !(j->base == 4u && j->index == NR && !j->dispdyn && !(j->disp & 3u));
    case J_XCHG:
        return j->size != 1u && (j->rs == 4u || (!j->mem && j->rd == 4u));
    case J_INC: case J_DEC: case J_NOT: case J_NEG: case J_SHI: case J_SHCL: case J_SHD:
        return !j->mem && j->rd == 4u && j->size != 1u;
    case J_MOVX: case J_IMUL: case J_POP: case J_BSWAP:
        return j->rd == 4u;
    default:
        return 0;
    }
}

/* Byte register n's bits, zero-extended or not: a register whose low 8 are it. */
static uint32_t byte_in(uint32_t n, uint32_t tmp)
{
    if (n < 4u)
        return HR[n];
    ubfx(tmp, HR[n - 4u], 8, 8);
    return tmp;
}
static void put_reg(uint32_t n, uint32_t size, uint32_t rs)
{
    if (size == 4u)
        movr(HR[n], rs);
    else if (size == 2u)
        bfi(HR[n], rs, 0, 16);
    else
        bfi(HR[n & 3u], rs, n & 4u ? 8 : 0, 8);
}

/* rd-register or r2 (`mem`) OP= source, any size, with the flags still read.
   The source: j->isimm, the register j->rs, or r2 (M_SRC). keep: 0 = compare. */
static void alu(const JI *j, uint32_t aop, uint32_t dstmem, uint32_t keep)
{
    static const uint8_t ao[8] = { A_ADD, A_ORR, A_ADC, A_SBC, A_AND, A_SUB, A_EOR, A_SUB };
    const uint32_t op = ao[aop], logic = op == A_ORR || op == A_AND || op == A_EOR;
    const uint32_t need = j->live & j->fdef, nz = need & (FC | FZ | FS | FO);
    const uint32_t full = logic && (nz & (FC | FO));        /* CF = OF = 0 too */
    const uint32_t incdec = j->op == J_INC || j->op == J_DEC;
    const uint32_t kind = incdec ? JF_INC : logic ? (full ? JF_SUB : JF_LOGIC)
                        : op == A_ADD || op == A_ADC ? JF_ADD : JF_SUB;
    const uint32_t srcmem = j->mem == M_SRC, same = !j->isimm && !srcmem && !dstmem && j->rs == j->rd;
    uint32_t s = nz && !full, a, b, out;

    if (!keep && !need)
        return;
    if (j->size == 4u) {
        a = dstmem ? 2u : HR[j->rd];
        out = keep ? a : (need & FP) || full ? R_LR : R_NO;
        if (same && op != A_ADC && op != A_SBC && op != A_ADD) {
            if (op == A_EOR || (op == A_SUB && keep)) {
                movi(a, 0);
            } else if (op == A_SUB)
                goto plain;                                 /* cmp r,r */
            if (nz) {                                       /* r itself, against 0 */
                op3i(A_SUB, 1, 15, a, 0, R_LR);
                flags_def(JF_SUB, nz);
            }
            if (need & FP)
                pf_from(a);
            return;
        }
    plain:
        if (j->isimm) {
            if (j->immdyn) {
                dynload(0, j->eip + j->immdyn);
                op3r(op, s, out, a, 0, 0, 0);
            } else {
                if (op == A_ADC || op == A_SBC) {
                    uint32_t r = 0;
                    if (modimm(j->imm) < 0) {
                        fkeep = 1;
                        movi(0, j->imm);
                        r = 1;
                    }
                    if (r) {                                /* r0 is taken: CF first */
                        cp -= modimm(~j->imm) >= 0 || !(j->imm >> 16) ? 2 : 4;
                        carry_in(op == A_SBC);
                        fkeep = 1;
                        movi(0, j->imm);
                        dpr(op, s, out, a, 0, 0, 0);
                    } else {
                        carry_in(op == A_SBC);
                        dpi(op, s, out, a, modimm(j->imm));
                    }
                } else
                    op3i(op, s, out, a, j->imm, R_LR);
            }
        } else {
            b = srcmem ? 2u : HR[j->rs];
            if (op == A_ADC || op == A_SBC) {
                carry_in(op == A_SBC);
                fkeep = 1;
            }
            op3r(op, s, out, a, b, 0, 0);
        }
        if (full)
            op3i(A_SUB, 1, 15, out, 0, R_LR);
        if (nz)
            flags_def(kind, nz);
        if (need & FP)
            pf_from(out);
        return;
    }

    /* 8 and 16 bits */
    const uint32_t sh = 32u - 8u * j->size, mask = 0xFFFFFFFFu >> sh;
    const uint32_t hid = !dstmem && j->size == 1u && j->rd > 3u;
    const uint32_t hr = dstmem ? 2u : HR[j->size == 1u ? j->rd & 3u : j->rd];
    const uint32_t T = dstmem ? 2u : 0u;

    if (!need) {
        if (!dstmem && j->isimm && logic) {
            const uint32_t v = (j->imm & mask) << (hid ? 8 : 0), m = mask << (hid ? 8 : 0);
            op3i(op, 0, hr, hr, op == A_AND ? v | ~m : v, R_LR);
            return;
        }
        if (same && (op == A_EOR || op == A_SUB)) {
            bfi(hr, 15, hid ? 8 : 0, 8u * j->size);
            return;
        }
        a = hid ? byte_in(j->rd, 0) : hr;
        if (j->isimm)
            op3i(op, 0, T, a, j->imm, R_LR);
        else {
            b = srcmem ? 2u : j->size == 1u ? byte_in(j->rs, R_LR) : HR[j->rs];
            op3r(op, 0, T, a, b, 0, 0);
        }
        if (!dstmem)
            put_reg(j->rd, j->size, T);
        return;
    }
    if (!keep && op == A_AND && j->isimm && need == FZ) {   /* test, for ZF only */
        op3i(A_AND, 1, 15, hr, (j->imm & mask) << (hid ? 8 : 0), R_LR);
        flags_def(JF_LOGIC, FZ);
        return;
    }
    b = 0;
    if (!j->isimm)
        b = srcmem ? 2u : j->size == 1u ? byte_in(j->rs, R_LR) : HR[j->rs];
    if (hid) {
        ubfx(T, hr, 8, 8);
        shi(0, LSL, T, T, sh);
    } else
        shi(0, LSL, T, hr, sh);
    out = keep || (need & FP) || full ? T : R_NO;
    if (j->isimm)
        op3i(op, s, out, T, j->imm << sh, R_LR);
    else
        dpr(op, s, out, T, b, LSL, sh);
    if (full)
        op3i(A_SUB, 1, 15, out, 0, R_LR);
    if (nz)
        flags_def(kind, nz);
    if (keep || (need & FP))
        shi(0, LSR, T, T, sh);
    if (need & FP)
        pf_from(T);
    if (keep && !dstmem)
        put_reg(j->rd, j->size, T);
}

/* SHL, SHR, SAR by a constant: x -> out, both r2 for memory. */
static void shift(const JI *j, uint32_t dstmem)
{
    static const uint8_t ty[8] = { 0, 0, 0, 0, LSL, LSR, LSL, ASR };
    const uint32_t t = ty[j->alu], n = j->imm;
    /* OF of a shift left by one is made of CF and SF: shift_of() */
    const uint32_t need = (j->live & j->fdef) | (t == LSL && n == 1u && (j->live & FO) ? FC | FS : 0u);
    const uint32_t nz = need & (FC | FZ | FS), s = nz != 0;
    if (j->size == 4u) {
        const uint32_t r = dstmem ? 2u : HR[j->rd];
        shi(s, t, r, r, n);
        if (s)
            flags_def(JF_SHIFT, nz);
        if (need & FP)
            pf_from(r);
        return;
    }
    const uint32_t sh = 32u - 8u * j->size, T = dstmem ? 2u : 0u;
    const uint32_t hid = !dstmem && j->size == 1u && j->rd > 3u;
    const uint32_t hr = dstmem ? 2u : HR[j->size == 1u ? j->rd & 3u : j->rd];
    if (t == LSL) {
        if (hid)
            ubfx(T, hr, 8, 8);
        shi(s, LSL, T, hid ? T : hr, sh + n);
    } else {
        if (t == ASR)
            sbfx(T, hr, hid ? 8 : 0, 8u * j->size);
        else
            ubfx(T, hr, hid ? 8 : 0, 8u * j->size);
        shi(s, t, T, T, n);
    }
    if (s)
        flags_def(JF_SHIFT, nz);
    if (t == LSL)
        shi(0, LSR, T, T, sh);
    if (need & FP)
        pf_from(T);
    if (!dstmem)
        put_reg(j->rd, j->size, T);
}
/* OF of a shift by one, when somebody reads it. r = the result, zero-extended or
   not; r0, r1 free. */
static void shift_of(const JI *j, uint32_t r)
{
    if (!(j->live & FO) || j->imm != 1u)
        return;
    const uint32_t top = 8u * j->size - 1u;
    if (r < 2u) {                               /* keep it from the helper */
        stc(r, O_TGT);
    } else if (r == 2u)
        stc(2, O_TGT);
    flags_to_mem();
    if (r <= 2u)
        ldc(2, O_TGT), r = 2;
    ldc(0, O_EFLAGS);
    if (j->alu == 7u)
        bfi(0, 15, 11, 1);                      /* SAR: 0 */
    else if (j->alu == 5u) {
        ubfx(1, r, top - 1u, 1);                /* SHR: the old sign */
        bfi(0, 1, 11, 1);
    } else {
        dpr(A_EOR, 0, 1, 0, 0, LSR, 7);         /* SHL: CF ^ SF */
        bfi(0, 1, 11, 1);
    }
    stc(0, O_EFLAGS);
}

/* The operation of a read-modify-write on r2; r0 = address and r1 stay. */
static void rmw_op(const JI *j)
{
    switch (j->op) {
    case J_ALU:  alu(j, j->alu, 1, 1); break;
    case J_INC:  alu(j, 0, 1, 1); break;
    case J_DEC:  alu(j, 5, 1, 1); break;
    case J_SHI:  shift(j, 1); break;
    case J_NOT:  W(0xEA6F0002u | 2u << 8); break;           /* MVN.W r2, r2 */
    case J_NEG: {
        const uint32_t need = j->live & j->fdef, nz = need & (FC | FZ | FS | FO), sh = 32u - 8u * j->size;
        if (sh)
            shi(0, LSL, 2, 2, sh);
        dpi(A_RSB, nz != 0, 2, 2, 0);
        if (nz)
            flags_def(JF_SUB, nz);
        if (sh)
            shi(0, LSR, 2, 2, sh);
        if (need & FP)
            pf_from(2);
        break;
    }
    default: break;                                         /* XCHG */
    }
}
static uint32_t rmw_src(const JI *j)            /* the register the store takes */
{
    return j->op == J_XCHG ? HR[j->rs] : 2u;
}
static void rmw(const JI *j, uint32_t i)
{
    const uint32_t lin = ea(j), c = xlate(lin, j->size, j);
    Stub *s = stub(ST_RMW, c, i);
    s->lin = (uint8_t)lin;
    ldst(ld_of[j->size], 2, 1, lin);
    rmw_op(j);
    ldst(st_of[j->size], rmw_src(j), 1, lin);
    s->back = cp;
    if (j->op == J_XCHG)
        put_reg(j->rs, j->size, 2);
    if (j->op == J_SHI)
        shift_of(j, 2);
}

static void emit(JI *j, uint32_t i, uint32_t n)
{
    const uint32_t need = j->live & j->fdef;
    uint32_t r, c;

    switch (j->op) {
    case J_NOP:
        break;
    case J_INC: case J_DEC:
        if (need && (j->live & FC))
            flags_to_mem();                     /* CF outlives this one */
        j->isimm = 1;
        j->imm = 1;
        if (j->mem) {
            rmw(j, i);
            break;
        }
        alu(j, j->op == J_INC ? 0 : 5, 0, 1);
        break;
    case J_ALU:
        if (j->mem && (j->alu == 2u || j->alu == 3u))
            flags_to_mem();
        if (j->mem == M_SRC)
            load(j, ld_of[j->size], j->size, 2);
        if (j->mem == M_DST) {
            if (j->alu != 7u) {
                rmw(j, i);
                break;
            }
            if (!need)
                break;
            load(j, ld_of[j->size], j->size, 2);
            alu(j, 7, 1, 0);
            break;
        }
        alu(j, j->alu, 0, j->alu != 7u);
        break;
    case J_TEST:
        if (!need)
            break;
        if (j->mem)
            load(j, ld_of[j->size], j->size, 2);
        alu(j, 4, j->mem != M_NO, 0);
        break;
    case J_NOT:
        if (j->mem)
            rmw(j, i);
        else if (j->size == 4u)
            W(0xEA6F0000u | (uint32_t)HR[j->rd] << 8 | HR[j->rd]);
        else {
            const uint32_t m = 0xFFFFFFFFu >> (32u - 8u * j->size);
            r = HR[j->size == 1u ? j->rd & 3u : j->rd];
            op3i(A_EOR, 0, r, r, m << (j->size == 1u && j->rd > 3u ? 8 : 0), 0);
        }
        break;
    case J_NEG:
        if (j->mem) {
            rmw(j, i);
            break;
        }
        if (j->size == 4u) {
            r = HR[j->rd];
            if (r < 8u && (need || !fkeep))
                H(0x4240u | r << 3 | r);
            else
                dpi(A_RSB, need != 0, r, r, 0);
            if (need)
                flags_def(JF_SUB, need);
            if (need & FP)
                pf_from(r);
        } else {
            r = HR[j->size == 1u ? j->rd & 3u : j->rd];
            ubfx(2, r, j->size == 1u && j->rd > 3u ? 8 : 0, 8u * j->size);
            rmw_op(j);
            put_reg(j->rd, j->size, 2);
        }
        break;
    case J_SHI:
        if (j->alu < 2u) {                      /* ROL, ROR r32 */
            const uint32_t rol = !j->alu;
            r = HR[j->rd];
            if (need)
                flags_to_mem();
            dpr(A_ORR, 0, r, 15, r, ROR, rol ? 32u - j->imm : j->imm);
            if (need) {
                ldc(0, O_EFLAGS);
                if (rol) {
                    bfi(0, r, 0, 1);
                    dpr(A_EOR, 0, 1, r, r, LSR, 31);
                } else {
                    dpr(A_ORR, 0, 1, 15, r, LSR, 31);
                    bfi(0, 1, 0, 1);
                    dpr(A_EOR, 0, 1, 1, r, LSR, 30);
                }
                if (j->imm == 1u)
                    bfi(0, 1, 11, 1);
                stc(0, O_EFLAGS);
            }
            break;
        }
        if (j->mem) {
            rmw(j, i);
            break;
        }
        shift(j, 0);
        shift_of(j, j->size == 4u ? HR[j->rd] : 0u);
        break;
    case J_SHCL: {
        static const uint8_t ty[8] = { 0, 0, 0, 0, LSL, LSR, LSL, ASR };
        const uint32_t t = ty[j->alu], fl = j->live & FALL;
        uint16_t *skip = 0;
        r = HR[j->rd];
        if (fl)
            flags_to_mem();
        dpi(A_AND, fl != 0, 0, R_CX, 31);
        if (fl) {
            skip = cp;
            H(0);
        }
        W(0xFA00F000u | t << 21 | (fl ? 1u << 20 : 0u) | r << 16 | r << 8);
        if (fl) {
            fs_kind = JF_SHIFT;
            if (fl & FP)
                pf_from(r);
            flags_spill();
            *skip = (uint16_t)(0xD000u | (((uint32_t)(cp - skip) - 2u) & 0xFFu));
            fs_loc = L_ENTRY;                   /* pending, or not */
        }
        break;
    }
    case J_SHD: {
        const uint32_t nz = need & (FC | FZ | FS), d = HR[j->rd], s = HR[j->rs], m = j->imm;
        const uint32_t t1 = j->alu ? LSR : LSL, t2 = j->alu ? LSL : LSR;
        dpr(A_ORR, (nz & FC) != 0, 0, 15, d, t1, m);
        if (nz & FC)
            fkeep = 1;
        dpr(A_ORR, nz && !(nz & FC), d, 0, s, t2, 32u - m);
        if (nz & FC)
            dpr(A_AND, 1, 15, d, d, 0, 0);      /* N, Z; C stays the shift's */
        if (nz)
            flags_def(nz & FC ? JF_SHIFT : JF_LOGIC, nz);
        if (need & FP)
            pf_from(d);
        break;
    }
    case J_MOV:
        if (j->mem == M_SRC) {
            if (j->size == 4u)
                load(j, LDR_W, 4, HR[j->rd]);
            else {
                load(j, ld_of[j->size], j->size, 2);
                put_reg(j->rd, j->size, 2);
            }
        } else if (j->mem == M_DST) {
            if (j->isimm) {
                movi(2, j->size == 4u ? j->imm : j->imm & (0xFFFFFFFFu >> (32u - 8u * j->size)));
                store(j, 2);
            } else
                store(j, j->size == 1u ? byte_in(j->rs, 2) : HR[j->rs]);
        } else if (j->isimm) {
            if (j->immdyn)
                dynload(HR[j->rd], j->eip + j->immdyn);
            else if (j->size == 4u)
                movi(HR[j->rd], j->imm);
            else if (!(j->imm & (0xFFFFFFFFu >> (32u - 8u * j->size))))
                put_reg(j->rd, j->size, 15);    /* BFC */
            else {
                movi(0, j->imm & (0xFFFFFFFFu >> (32u - 8u * j->size)));
                put_reg(j->rd, j->size, 0);
            }
        } else
            put_reg(j->rd, j->size, j->size == 1u ? byte_in(j->rs, 0) : HR[j->rs]);
        break;
    case J_LEA:
        r = HR[j->rd];
        if (j->dispdyn || VARIES(j) || (j->base == NR && j->index != NR && (j->scale || j->disp))) {
            c = ea(j);
            movr(r, c);
        } else if (j->base == NR && j->index == NR)
            movi(r, j->disp);
        else if (j->index == NR || j->base == NR) {
            const uint32_t b = HR[j->base == NR ? j->index : j->base];
            if (j->disp)
                op3i(A_ADD, 0, r, b, j->disp, 0);
            else
                movr(r, b);
        } else {
            op3r(A_ADD, 0, r, HR[j->base], HR[j->index], LSL, j->scale);
            if (j->disp)
                op3i(A_ADD, 0, r, r, j->disp, 0);
        }
        break;
    case J_XCHG:
        if (j->mem) {
            rmw(j, i);
            break;
        }
        if (j->rd == j->rs)
            break;
        if (j->size == 1u) {
            r = byte_in(j->rs, 0);
            c = byte_in(j->rd, 1);
            if (r > 1u)
                movr(0, r);
            put_reg(j->rs, 1, c);
            put_reg(j->rd, 1, 0);
        } else {
            movr(0, HR[j->rs]);
            put_reg(j->rs, j->size, HR[j->rd]);
            put_reg(j->rd, j->size, 0);
        }
        break;
    case J_MOVX: {
        const uint32_t ss = j->ssize & 7u, sg = j->ssize >> 7;
        r = j->size == 4u ? HR[j->rd] : 2u;
        if (j->mem)
            load(j, sg ? (ss == 1u ? LDR_SB : LDR_SH) : ld_of[ss], ss, r);
        else {
            const uint32_t hi = ss == 1u && j->rs > 3u, q = HR[ss == 1u ? j->rs & 3u : j->rs];
            if (sg)
                sbfx(r, q, hi ? 8 : 0, ss * 8u);
            else
                ubfx(r, q, hi ? 8 : 0, ss * 8u);
        }
        if (r == 2u)
            put_reg(j->rd, 2, 2);
        break;
    }
    case J_CWDE:
        if (j->size == 4u)
            H(0xB200u | R_AX << 3 | R_AX);      /* SXTH */
        else {
            H(0xB240u | R_AX << 3 | 0u);        /* SXTB r0 */
            put_reg(0, 2, 0);
        }
        break;
    case J_CDQ:
        if (j->size == 4u)
            shi(0, ASR, R_DX, R_AX, 31);
        else {
            sbfx(0, R_AX, 15, 1);
            put_reg(2, 2, 0);
        }
        break;
    case J_BSWAP:
        r = HR[j->rd];
        W(0xFA90F080u | r << 16 | r << 8 | r);
        break;
    case J_IMUL: {
        const uint32_t a = j->mem ? 2u : HR[j->rs], ov = need & (FC | FO);
        uint32_t b = HR[j->rd];
        if (j->mem)
            load(j, LDR_W, 4, 2);
        if (j->isimm) {
            movi(1, j->imm);
            b = 1;
        }
        r = HR[j->rd];
        if (!ov) {
            W(0xFB00F000u | a << 16 | r << 8 | b);
        } else {
            W(0xFB800000u | a << 16 | 0u << 12 | (uint32_t)R_LR << 8 | b);  /* SMULL r0, lr */
            dpr(A_SUB, 1, 15, R_LR, 0, ASR, 31);
            flags_def(JF_MUL, ov);
            movr(r, 0);
        }
        break;
    }
    case J_MUL: {
        const uint32_t a = j->mem ? 2u : HR[j->rs], ov = need & (FC | FO);
        if (j->mem)
            load(j, LDR_W, 4, 2);
        W((j->alu ? 0xFB800000u : 0xFBA00000u) | R_AX << 16 | R_AX << 12 | R_DX << 8 | a);
        if (ov) {
            if (j->alu)
                dpr(A_SUB, 1, 15, R_DX, R_AX, ASR, 31);
            else
                H(0x2800u | R_DX << 8);
            flags_def(JF_MUL, ov);
        }
        break;
    }
    case J_DIV: {
        const uint32_t d = j->mem ? 2u : HR[j->rs];
        Stub *s;
        if (j->mem)
            load(j, LDR_W, 4, 2);
        if (j->alu)
            dpr(A_SUB, 1, 15, R_DX, R_AX, ASR, 31);
        else
            H(0x2800u | R_DX << 8);
        r = nst;
        s = stub(ST_DIV, NE, i);                /* the dividend needs EDX */
        s->lin = (uint8_t)d;
        if (j->alu) {
            dpi(A_ADD, 0, 0, d, 1);             /* divisor 0 or -1: C knows */
            dpi(A_SUB, 1, 15, 0, 1);
            s = stub(ST_DIV, LS, i);
        } else {
            op3i(A_SUB, 1, 15, d, 0, 0);
            s = stub(ST_DIV, EQ, i);
        }
        s->lin = (uint8_t)d;
        W((j->alu ? 0xFB90F0F0u : 0xFBB0F0F0u) | R_AX << 16 | 0u << 8 | d);     /* r0 = quotient */
        W(0xFB000010u | 0u << 16 | (uint32_t)R_AX << 12 | (uint32_t)R_DX << 8 | d); /* MLS */
        movr(R_AX, 0);
        st[r].back = st[r + 1u].back = cp;
        break;
    }
    case J_PUSH:
        if (j->mem) {
            load(j, LDR_W, 4, 2);
            push(2);
        } else if (j->isimm) {
            movi(2, j->imm);
            push(2);
        } else if (j->rs == 4u) {
            movr(2, R_SP);
            push(2);
        } else
            push(HR[j->rs]);
        break;
    case J_POP:
        pop(HR[j->rd]);
        break;
    case J_PUSHA:
        stc(R_SP, O_TGT);                       /* the ESP it stores */
        for (r = 0; r < 8u; r++) {
            if (r == 4u)
                ldc(2, O_TGT);
            push(r == 4u ? 2u : HR[r]);
        }
        break;
    case J_POPA:
        for (r = 8u; r-- > 0u; ) {
            if (r == 4u)
                op3i(A_ADD, 0, R_SP, R_SP, 4, 0);
            else
                pop(HR[r]);
        }
        break;
    case J_LEAVE: {                             /* EBP is nobody's: looked at before the pop */
        dpr(A_ORR, 1, 0, 15, HR[5], LSL, 30);
        Stub *s = stub(ST_BAIL, NE, i);
        s->gb = (uint8_t)(n - i);
        s->t = j->eip;
        movr(R_SP, HR[5]);
        pop(HR[5]);
        break;
    }
    case J_SETCC:
        c = flags_cond(j->alu);
        H(0xBF00u | c << 4 | (c & 1u ? 0u : 8u) | 4u);      /* ITE */
        H(0x2201);
        H(0x2200);
        if (!j->mem) {
            put_reg(j->rd, 1, 2);
            break;
        }
        if (fs_loc == L_APSR && (j->live & fs_set)) {
            if (!fs_saved)
                flags_spill();
            fs_loc = L_SPILL;
        }
        fkeep = 0;
        store(j, 2);
        break;
    case J_FLAG:
        if (j->alu < 0xFCu) {
            if (!need)
                break;
            flags_to_mem();
        }
        ldc(0, O_EFLAGS);
        switch (j->alu) {
        case 0xF5: dpi(A_EOR, 0, 0, 0, 1); break;
        case 0xF8: dpi(A_BIC, 0, 0, 0, 1); break;
        case 0xF9: dpi(A_ORR, 0, 0, 0, 1); break;
        case 0xFC: dpi(A_BIC, 0, 0, 0, modimm(0x400)); break;
        default:   dpi(A_ORR, 0, 0, 0, modimm(0x400)); break;
        }
        stc(0, O_EFLAGS);
        break;
    case J_MOVS: case J_STOS: case J_LODS: {
        ldc(0, O_EFLAGS);                       /* backwards: the interpreter's */
        dpi(A_AND, 1, 15, 0, modimm(0x400));
        Stub *s = stub(ST_BAIL, NE, i);
        s->gb = (uint8_t)(n - i);
        s->t = j->eip;
        if (j->op == J_STOS)
            r = R_AX;
        else {
            access_(ld_of[j->size], 2, HR[6], xlate(HR[6], j->size, 0));
            r = 2;
        }
        if (j->op == J_LODS)
            put_reg(0, j->size, 2);
        else {
            access_(st_of[j->size], r, HR[7], xlate(HR[7], j->size, 0));
            op3i(A_ADD, 0, HR[7], HR[7], j->size, 0);
        }
        if (j->op != J_STOS)
            op3i(A_ADD, 0, HR[6], HR[6], j->size, 0);
        break;
    }
    case J_JCC: case J_LOOP: case J_JCXZ: {
        const Blk *b = 0;
        const uint32_t gb = n - 1u - i;
        uint32_t host = 0;
        if (j->op == J_JCC)
            c = flags_cond(j->alu);
        else if (j->op == J_LOOP) {
            op3i(A_SUB, 1, R_CX, R_CX, 1, 0);
            c = NE;
        } else {
            H(0x2800u | R_CX << 8);
            c = EQ;
        }
        if (j->t == cur_eip)
            host = (uint32_t)(uintptr_t)cur_entry;
        else if (!x86_jit_hold && (b = find(j->t)) != 0)
            host = host_of(b);
        if (host && !gb && !(fs_loc == L_APSR && !fs_saved && (j->tlive & fs_set))) {
            W(enc_bcc(cp, host, c));
            break;
        }
        Stub *s = stub(ST_EXIT, c, i);
        s->t = j->t;
        s->gb = (uint8_t)gb;
        s->live = j->tlive;
        break;
    }
    case J_JMP:
        exit_to(j->t, j->live);
        break;
    case J_CALL:
        movi(2, j->eip + j->len);
        push(2);
        exit_to(j->t, j->live);
        break;
    case J_CALLI:
        if (j->mem)
            load(j, LDR_W, 4, 2);
        stc(j->mem ? 2u : HR[j->rs], O_TGT);
        movi(2, j->eip + j->len);
        push(2);
        ldc(2, O_TGT);
        W(enc_b(cp, FAR_RET, B_W));
        break;
    case J_JMPI:
        if (j->mem)
            load(j, LDR_W, 4, 2);
        else
            movr(2, HR[j->rs]);
        goto indirect;
    case J_RET:
        access_(LDR_W, 2, R_SP, xlate(R_SP, 1, 0));
        op3i(A_ADD, 0, R_SP, R_SP, 4u + j->imm, 0);
    indirect:
        if (fs_loc == L_APSR && !fs_saved && (j->live & fs_set))
            flags_spill();
        W(enc_b(cp, FAR_RET, B_W));
        break;
    case J_PORT:
        bl(V_PORT);
        put_word(j->eip);
        put_word((j->imm & 0x1FFFFu) | (j->opc & 2u) << 16 | (uint32_t)j->size << 20 | (uint32_t)j->len << 24);
        exit_to(j->eip + j->len, j->live);
        break;
    case J_REP:
        bl(V_REP);
        put_word(j->eip);
        put_word((j->ssize == J_STOS) | (uint32_t)j->size << 4);
        exit_to(j->eip + j->len, j->live);
        break;
    default:
        break;
    }
}

/* Pushes, or pops, in a row: ji[i], how many. A CALL ends a run of pushes as the
   push of its return address, a RET one of pops. */
static uint32_t run_len(uint32_t i, uint32_t n)
{
    const uint32_t op = ji[i].op, last = op == J_PUSH ? J_CALL : J_RET;
    uint32_t c = 0;
    if (op != J_PUSH && op != J_POP)
        return 0;
    while (i + c < n && c < 8u && ji[i + c].op == op && !ji[i + c].mem
           && (op == J_PUSH ? ji[i + c].isimm || ji[i + c].rs != 4u : ji[i + c].rd != 4u))
        c++;
    if (c && c < 8u && i + c < n && ji[i + c].op == last)
        c++;
    return c < 2u ? 0 : c;
}
/* The register the k-th of the run stores, or loads; r2 for a constant. */
static uint32_t run_reg(const JI *j)
{
    if (j->op == J_POP)
        return HR[j->rd];
    if (j->op == J_PUSH && !j->isimm)
        return HR[j->rs];
    if (j->op != J_RET)
        movi(2, j->op == J_CALL ? j->eip + j->len : j->imm);
    return 2;
}
/* Not one lookup's worth of memory: each by itself. */
static void run_slow(const JI *j, uint32_t pushes, uint32_t c)
{
    fkeep = 0;
    for (uint32_t k = 0; k < c; k++) {
        const uint32_t off = 4u * (pushes ? c - 1u - k : k), r = run_reg(&j[k]);
        if (off)
            op3i(A_ADD, 0, 0, R_SP, off, 0);
        else
            movr(0, R_SP);
        bl(V_MEMF);                             /* there is no r1 for a thunk */
        ldst(pushes ? STR_W : LDR_W, r, 1, 0);
    }
}
static void run(uint32_t i, uint32_t c)
{
    const JI *j = &ji[i], *e = &ji[i + c - 1u];
    const uint32_t pushes = j->op == J_PUSH;
    Stub *s;

    if (pushes)
        op3i(A_SUB, 0, R_SP, R_SP, 4u * c, 0);
    W(0xF3A0310Cu | R_SP << 16);                /* USAT r1, #12, ESP, ASR #12 */
    W(0xF8591021u);                             /* LDR.W r1, [r9, r1, LSL #2] */
    dpr(A_ORR, 0, 0, 15, R_SP, LSL, 20);
    dpi(A_ADD, 1, 15, 0, modimm((4u * c - 1u) << 20));      /* over the page's end: C */
    it(LO);
    dpi(A_ADD, 1, 15, 1, modimm(0x80000000u));              /* not memory: C */
    s = stub(ST_RUN, HS, i);
    s->lin = (uint8_t)pushes;
    s->gb = (uint8_t)c;
    op3r(A_ADD, 0, 1, 1, R_SP, 0, 0);
    for (uint32_t k = 0; k < c; k++) {
        const uint32_t off = 4u * (pushes ? c - 1u - k : k), r = run_reg(&j[k]);
        if (r < 8u)
            H((pushes ? 0x6000u : 0x6800u) | (off / 4u) << 6 | 1u << 3 | r);
        else
            W((pushes ? 0xF8C10000u : 0xF8D10000u) | r << 12 | off);
    }
    s->back = cp;
    if (!pushes)
        op3i(A_ADD, 0, R_SP, R_SP, 4u * c + (e->op == J_RET ? e->imm : 0u), 1);
    if (e->op == J_CALL)
        exit_to(e->t, e->live);
    else if (e->op == J_RET) {
        if (fs_loc == L_APSR && !fs_saved && (e->live & fs_set))
            flags_spill();
        W(enc_b(cp, FAR_RET, B_W));
    }
}

static void emit_stubs(void)
{
    for (uint32_t k = 0; k < nst; k++) {
        Stub *s = &st[k];
        const JI *j = &ji[s->i];
        patch32(s->site, enc_bcc(s->site, (uint32_t)(uintptr_t)cp, s->cond));
        fs_loc = s->loc; fs_kind = s->kind; fs_set = s->set; fs_saved = s->saved; fkeep = s->keep;
        switch (s->type) {
        case ST_EXIT:
            if (fs_loc == L_APSR && !fs_saved && (s->live & fs_set))
                flags_spill();
            giveback(s->gb);
            exit_to(s->t, 0);
            break;
        case ST_BAIL:
            if (fs_loc == L_APSR && !fs_saved && (s->live & fs_set))
                flags_spill();
            giveback(s->gb);
            bl(V_STOP);
            put_word(s->t);
            break;
        case ST_SKIP:                           /* a jump inside a roll's copy */
            giveback(s->gb);
            W(enc_b(cp, (uint32_t)(uintptr_t)s->back, B_W));
            break;
        case ST_RUN:
            run_slow(j, s->lin, s->gb);
            W(enc_b(cp, (uint32_t)(uintptr_t)s->back, B_W));
            break;
        case ST_DIV:
            if (s->lin != 2u)
                movr(2, s->lin);
            W(0xF04F0100u | j->alu);            /* MOV.W r1, #signed */
            bl(V_DIV);
            W(enc_bcc(cp, (uint32_t)(uintptr_t)s->back, EQ));
            giveback((uint32_t)s->gb);
            bl(V_STOP);
            put_word(j->eip);
            break;
        default:                                /* ST_RMW */
            bl(V_MEM);
            ldst(ld_of[j->size], 2, 1, s->lin);
            rmw_op(j);
            bl(V_MEMF);
            ldst(st_of[j->size], rmw_src(j), 1, s->lin);
            W(enc_b(cp, (uint32_t)(uintptr_t)s->back, B_W));
        }
    }
}

/* ---- loops written out ----------------------------------------------------- */
/*
 * Heretic, Hexen and Dark Forces draw with the same few instructions copied 80 to 320
 * times in a row, a displacement apart, and go into them at another copy for each
 * height. As blocks, each way in is a translation of all that follows (docs/16 §7).
 * A ROLL is one copy, translated once as a loop, for all of them but the last, which
 * is an ordinary block with what comes behind it: so no flag is ever read across the
 * end of the loop. (Nor the end a RET makes, roll_ret(): the interpreter does the copy
 * before it.) C lets everybody in: roll_in() works the count out of the guest
 * address, pays the budget for all of it, and leaves a copy's displacement, the one to
 * stop at and the address that is then in CPU_ROLL.
 */
#define ROLL_COPIES 16u             /* fewer are not worth it */
#define ROLL_LEFT   3u              /* nor is the way in for fewer than these */
#define ROLL_BYTES  160u            /* the longest copy */
#define NVARY       8u

/* What target() gave out is good for this time only: not to be kept. */
static uint32_t once;
static uint32_t roll_in(uint32_t eip)
{
    for (uint32_t i = 0; i < nroll; i++) {
        const Roll *r = &roll[i];
        const uint32_t off = eip - r->lo, k = off / r->len;
        uint32_t n, *now = CPU_ROLL;
        if (off >= r->hi - r->lo || k * r->len != off)
            continue;
        n = (r->hi - r->lo) / r->len - k;
        if (n < ROLL_LEFT)
            continue;                           /* two may share a copy: the end of one, the start of another */
        once = 1;
        if (r->ret >= eip) {                    /* that copy, and the one before it for its flags: the interpreter's */
            const uint32_t d = (r->ret - eip) / r->len;
            if (d < 2u)
                return 0;
            if (n >= d)
                n = d - 1u;
        }
        const uint32_t left = (uint32_t)CPU->pit_counter - 1u, m = left / r->insns;
        if (left >> 31 || !m)
            return 0;                           /* the slice ends here: the interpreter's */
        if (m < n)
            n = m;
        CPU->pit_counter -= n * r->insns;
        now[0] = r->disp + k * r->step;
        now[1] = now[0] + n * r->step;
        now[2] = eip + n * r->len;
        roll_on = i;
        x86_jit_roll_ins++;
        return (uint32_t)(uintptr_t)(code_base + r->code) | 1u;
    }
    return 0;
}

/* Where in the instruction at p its displacement is, and its bytes; 0: it has none. */
static uint32_t disp_at(const uint8_t *p, uint32_t *size)
{
    uint32_t pos = 0, reg, ism, off;
    JI j;
    while ((p[pos] & 0xE7u) == 0x26u || (p[pos] >= 0x64u && p[pos] <= 0x66u))
        pos++;
    *size = 4;
    if ((p[pos] & 0xFCu) == 0xA0u)              /* MOV AL/EAX, [disp32] and back */
        return pos + 1u;
    pos += p[pos] == 0x0Fu ? 2u : 1u;
    const uint32_t mod = p[pos] >> 6;
    pos = modrm(&j, p, pos, &reg, &ism, &off);
    if (off)
        return off;
    *size = 1;
    return mod == 1u ? pos - 1u : 0;            /* not the SIB byte, which may go up too */
}
static uint32_t roll_takes(const JI *j)
{
    switch (j->op) {
    case J_NOP: case J_ALU: case J_TEST: case J_MOV: case J_LEA: case J_XCHG: case J_INC:
    case J_DEC: case J_NOT: case J_NEG: case J_SHI: case J_SHCL: case J_SHD: case J_MOVX:
    case J_IMUL: case J_MUL: case J_CWDE: case J_CDQ: case J_BSWAP:
        return !esp_loose(j);
    case J_JCC:
        return 1;
    default:
        return 0;
    }
}

/* The bytes of one copy, and the displacements in it that go up by `step` from each to
   the next: a bit for each instruction in `vary`, and where they are. */
static struct { uint8_t at, size; uint32_t disp; } field[NVARY];
static uint32_t nfield;
static uint8_t  body[2u * ROLL_BYTES + 16u];
/* The copy at lin is the one in body[] with `by` added to those? One of them may have
   a RET over its first byte (roll_ret). */
static uint32_t roll_copy(uint32_t lin, uint32_t len, uint32_t by, uint32_t *ret)
{
    uint8_t is[ROLL_BYTES];
    uint32_t c3 = 0;
    if (lin >> 24 || (lin + len) >> 24 || code_copy(is, lin, len, 1) != len)
        return 0;
    if (is[0] == 0xC3u && body[0] != 0xC3u && !*ret) {
        is[0] = body[0];
        c3 = lin;
    }
    for (uint32_t q = 0; q < nfield; q++) {
        const uint32_t v = field[q].disp + by;
        uint8_t *b = &is[field[q].at];
        if (field[q].size == 4u ? rd32(b) != v : (uint32_t)(int32_t)(int8_t)*b != v)
            return 0;
        memcpy(b, &body[field[q].at], field[q].size);
    }
    if (memcmp(is, body, len))
        return 0;
    if (c3)
        *ret = c3;
    return 1;
}
/* body[] has len bytes, the instructions ji[0..p), and as many behind them. What
   differs are displacements, and all by the same? The instructions, by bit. */
static uint32_t roll_fields(uint32_t p, uint32_t len, uint32_t *step)
{
    uint32_t bits = 0, d = 0;
    nfield = 0;
    for (uint32_t i = 0; i < p; i++) {
        const uint32_t o = ji[i].eip - ji[0].eip, l = ji[i].len;
        uint32_t size, at;
        if (!memcmp(body + o, body + len + o, l))
            continue;
        if (!ji[i].mem && ji[i].op != J_LEA)
            return ~0u;
        at = disp_at(body + o, &size);
        if (!at || nfield == NVARY || at + size > l)
            return ~0u;
        for (uint32_t k = 0; k < l; k++)
            if (k - at >= size && body[o + k] != body[len + o + k])
                return ~0u;
        const uint8_t *b = body + len + o + at;
        const uint32_t v = (size == 4u ? rd32(b) : (uint32_t)(int32_t)(int8_t)*b) - ji[i].disp;
        if ((d && v != d) || v + 0x100000u > 0x200000u)
            return ~0u;                         /* (a thousand of them go in 31 bits) */
        d = v;
        field[nfield].at = (uint8_t)(o + at);
        field[nfield].size = (uint8_t)size;
        field[nfield++].disp = ji[i].disp;
        bits |= 1u << i;
    }
    *step = d;
    return bits;
}

/* Before instruction i of n: what its translation may do to the host's flags. */
static void flags_before(const JI *j)
{
    const uint32_t in = (j->live & ~(uint32_t)j->fdef) | j->fuse;
    fkeep = 0;
    if (fs_loc == L_APSR && (in & fs_set)) {
        if (!j->clob)
            fkeep = 1;
        else {
            if (!fs_saved)
                flags_spill();
            fs_loc = L_SPILL;
        }
    }
}

/* The jumps to the guest address t land here. */
static void roll_join(uint32_t t)
{
    for (uint32_t k = 0; k < nst; k++)
        if (st[k].type == ST_SKIP && st[k].t == t)
            st[k].back = cp;
}
/* ji[0..n) was decoded at eip: make a roll of it if it is a loop written out, with
   enough of it left. */
static uint32_t roll_make(uint32_t eip, uint32_t n)
{
    uint32_t step, p, len, lo, hi, ret, joins = 0, sets = 0, bits;
    uint8_t skip[MAXI], in[MAXI + 1u], old[MAXI + 1u];

    if (nroll == NROLL || x86_jit_allflags)
        return 0;
    /* How long is a copy? The next one starts with the same bytes, and there are many. */
    len = ji[n - 1u].eip + ji[n - 1u].len - eip;
    p = code_copy(body, eip, (len < ROLL_BYTES ? len : ROLL_BYTES) + 4u, 0);
    memset(body + p, 0, sizeof body - p);
    for (p = 1; ; p++) {
        if (p > n || !roll_takes(&ji[p - 1u]))
            return 0;
        len = ji[p - 1u].eip + ji[p - 1u].len - eip;
        if (len > ROLL_BYTES)
            return 0;
        if (p < 2u || *(const u16u *)body != *(const u16u *)(body + len))
            continue;
        if (code_copy(body, eip, 2u * len, 1) != 2u * len)
            return 0;
        if ((bits = roll_fields(p, len, &step)) == ~0u)
            continue;
        lo = hi = eip;
        ret = 0;
        for (uint32_t k = 1; k < 1024u && roll_copy(hi + len, len, k * step, &ret); k++)
            hi += len;
        if (hi - eip < ROLL_LEFT * len)
            continue;
        for (uint32_t k = 1; k < 1024u && roll_copy(lo - len, len, 0u - k * step, &ret); k++)
            lo -= len;
        if (hi - lo >= (ROLL_COPIES - 1u) * len)
            break;
    }
    /* The flags: none may be read that a copy has not set, nor where a jump comes in.
       old: those the end of a copy may have from before it. All of them, by copies that
       set none, or none. One that a copy sets now and then only (a shift by CL, a jump
       over it) would be another copy's at the end; and INC leaves alone a carry from
       before the loop, which is where the spill of its own flags goes. */
    in[p] = 0;
    old[p] = FALL;
    for (uint32_t i = p; i-- > 0u; ) {
        JI *j = &ji[i];
        j->live = in[i + 1u];
        j->tlive = 0;
        old[i] = old[i + 1u] & (uint8_t)~j->fdef;
        sets |= j->op == J_SHCL ? FALL : j->fdef;
        if (j->op == J_JCC) {
            uint32_t q = i + 1u;
            while (q < p && ji[q].eip != j->t)
                q++;
            if ((q == p && j->t != eip + len) || in[q])
                return 0;
            joins |= 1u << q;
            skip[i] = (uint8_t)(q - i - 1u);
            old[i] |= old[q];
        }
        in[i] = (uint8_t)((j->live & ~j->fdef) | j->fuse);
    }
    if (in[0] || (old[0] && sets))
        return 0;
    for (uint32_t page = lo >> 12; page <= (hi + len - 1u) >> 12; page++)
        if (!watchable(page))
            return 0;
    for (uint32_t q = 0; q < nsmc; q++)
        if (smc[q].lin < hi + len && smc[q].lin + smc[q].n > lo)
            return 0;

    if ((uint32_t)((uint8_t *)code_end - (uint8_t *)cp) < 256u + p * 128u) {
        heat_full();
    }
    if ((uintptr_t)cp & 2u)
        H(0xBF00);
    put_word(lo);
    cur_eip = ~0u;
    cur_entry = cp;
    nst = nlit = 0;
    fs_loc = L_ENTRY;
    fs_kind = fs_set = fs_saved = 0;
    if (!step)
        step = 1;                               /* it only counts */
    const uint32_t first = nfield ? field[0].disp : 0;
    vary = bits;
    for (uint32_t i = 0; i < p; i++) {
        JI *j = &ji[i];
        if (bits >> i & 1u)
            j->disp -= first;
        if (joins >> i & 1u) {
            roll_join(j->eip);
            fs_loc = L_ENTRY;                   /* nobody reads them here */
            fs_kind = fs_set = fs_saved = 0;
        }
        flags_before(j);
        if (j->op != J_JCC) {
            emit(j, i, p);
            continue;
        }
        Stub *s = stub(ST_SKIP, flags_cond(j->alu), i);
        s->t = j->t;
        s->gb = skip[i];
    }
    vary = 0;
    roll_join(eip + len);
    fkeep = 0;
    ldc(0, O_ROLL);
    ldc(1, O_ROLL + 4u);
    op3i(A_ADD, 0, 0, 0, step, 2);
    op3r(A_SUB, 1, 15, 0, 1, 0, 0);
    stc(0, O_ROLL);
    W(enc_bcc(cp, (uint32_t)(uintptr_t)cur_entry, NE));
    ldc(2, O_ROLL + 8u);
    W(enc_b(cp, FAR_RET, B_W));
    emit_stubs();

    Roll *r = &roll[nroll++];
    r->lo = lo;
    r->hi = hi;
    r->ret = ret;
    r->op = body[0];
    r->step = step;
    r->disp = first - (eip - lo) / len * step;
    r->len = (uint16_t)len;
    r->insns = (uint16_t)p;
    r->code = (uint16_t)(cur_entry - code_base);
    watch(lo, hi + len - lo);
    sync_code(cur_entry - 2, (uint32_t)((uint8_t *)cp - (uint8_t *)cur_entry) + 4u);
    x86_jit_bytes = (uint32_t)((uint8_t *)cp - (uint8_t *)code_base);
    x86_jit_rolls++;
    return 1;
}

/* The block is one jump, the one the interpreter is at: what comes after it is
   a block of its own, and would be in the cache twice. */
static uint32_t lone;
uint32_t x86_jit_translate(uint32_t eip)
{
    uint32_t n, cur, njcc, nd, why, live, len, page, tries = 0;
    Blk *b;

    if (!x86_jit_wpage || eip >> 24)
        return 0;
    if ((b = find(eip)) != 0)
        return host_of(b);
    if (CPU_DIRTY)
        x86_jit_settle();

again:
    win_n = n = njcc = nd = 0;
    cur = eip;
    page = ~0u;
    for (;;) {
        JI *j = &ji[n];
        if (n == MAXI) {
            why = 1;
            break;
        }
        const uint32_t known = n && !x86_jit_hold && find(cur);
        decode(j, cur, 1);
        if (known && !j->fuse) {                /* a Jcc is worth having twice: */
            why = 2;                            /* flags are dear between blocks */
            break;
        }
        if (j->op != J_STOP && (cur + j->len - 1u) >> 12 != page) {
            page = (cur + j->len - 1u) >> 12;
            if (!watchable(cur >> 12) || !watchable(page))
                j->op = J_STOP;
        }
        if (j->op == J_STOP || cur + j->len - eip > 240u) {
            why = 0;
            x86_jit_stop_op = j->opc;
            break;
        }
        nd += (j->immdyn != 0) + (j->dispdyn != 0);
        if (nd > NLIT || (nd && ndyn + nd > NDYN)) {
            why = nd > NLIT;                    /* the rest is the next block's; the list is full */
            break;
        }
        n++;
        cur += j->len;
        if (j->op == J_JMP || j->op == J_CALL || j->op == J_JMPI || j->op == J_CALLI
            || j->op == J_RET || j->op == J_PORT || j->op == J_REP) {
            why = 3;
            break;
        }
        if (lone || j->op == J_LOOP || (j->op == J_JCC && (j->t <= j->eip || ++njcc == 4u))) {
            why = 1;
            break;
        }
    }
    if (n >= 4u && !lone && !x86_jit_hold && roll_make(eip, n))
        return roll_in(eip);
    /* A store into this block's own code. The block would run what was there when
       it was made (drop() keeps it from being entered, not from going on): what is
       written there is read at run time from the start. Behind the store counts
       too: it would drop the block it runs in, and with it the refresh of what
       the block patches further on. A store through a register is not seen here:
       the first two after a change run the old one (docs/16). */
    for (uint32_t i = 0; i < n; i++) {
        const JI *j = &ji[i];
        if (j->mem == M_DST && j->base == NR && j->index == NR && !j->dispdyn
            && j->disp + j->size > eip && j->disp < cur && !in_smc(j->disp, j->size)
            && tries++ < NSMC) {
            smc_add(j->disp, j->size);          /* a block that has it for a constant goes */
            goto again;
        }
    }
    x86_jit_stops[why]++;
    if (!why)                                   /* AF is not kept: DAA and its kin, */
        switch (x86_jit_stop_op) {              /* LAHF and PUSHF want what set it */
        case 0x27: case 0x2F: case 0x37: case 0x3F: case 0x9C: case 0x9F:
            while (n && !(ji[n - 1u].fdef & FZ))
                n--;
            if (n)
                n--;
            cur = n ? ji[n - 1u].eip + ji[n - 1u].len : eip;
        }
    if (!n)
        return 0;
    len = cur - eip;
    nji = n;

    /* what is still read, backwards */
    live = why == 3u && (ji[n - 1u].op == J_JMP || ji[n - 1u].op == J_CALL) ? live_at(ji[n - 1u].t, 0)
         : why == 3u && ji[n - 1u].op != J_PORT && ji[n - 1u].op != J_REP ? (uint32_t)FALL
         : why ? live_at(cur, 0) : (uint32_t)FALL;
    for (uint32_t i = n; i-- > 0u; ) {
        JI *j = &ji[i];
        if (j->op == J_JCC || j->op == J_LOOP || j->op == J_JCXZ) {
            j->tlive = (uint8_t)live_at(j->t, 0);
            live |= j->tlive;
        }
        j->live = (uint8_t)live;
        live = (live & ~(uint32_t)j->fdef) | j->fuse;
    }

    if (nblk == NBLK || (uint32_t)((uint8_t *)code_end - (uint8_t *)cp) < 256u + n * 128u) {
        heat_full();
    }

    /* emit */
    if ((uintptr_t)cp & 2u)
        H(0xBF00);
    put_word(eip);
    cur_eip = eip;
    cur_entry = cp;
    nst = nlit = 0;
    fkeep = 0;
    fs_loc = L_ENTRY;
    fs_kind = fs_set = fs_saved = 0;
    ldc(0, O_PIT);
    H(0x3800u | n);                             /* SUBS r0, #n */
    it(LS);
    bl(V_BUDGET);
    stc(0, O_PIT);
    for (uint32_t i = 0, c; i < n; i++) {
        JI *j = &ji[i];
        flags_before(j);
        if ((c = run_len(i, n)) != 0) {
            run(i, c);
            i += c - 1u;
            continue;
        }
        emit(j, i, n);
        if (esp_loose(j)) {
            if (fs_loc == L_APSR && (j->live & fs_set)) {
                if (!fs_saved)
                    flags_spill();
                fs_loc = L_SPILL;
            }
            H(0x0780u | R_SP << 3);             /* LSLS r0, ESP, #30 */
            Stub *b2 = stub(ST_BAIL, NE, i);
            b2->gb = (uint8_t)(n - 1u - i);
            b2->t = j->eip + j->len;
        }
        if (j->op == J_DIV)
            for (uint32_t k = 0; k < nst; k++)
                if (st[k].type == ST_DIV && st[k].i == i)
                    st[k].gb = (uint8_t)(n - i);
    }
    if (why != 3u) {
        if (why)
            exit_to(cur, ji[n - 1u].live);
        else {
            if (fs_loc == L_APSR && !fs_saved && (ji[n - 1u].live & fs_set))
                flags_spill();
            bl(V_STOP);
            put_word(cur);
        }
    }
    emit_stubs();
    if (nlit && (uintptr_t)cp & 2u)
        H(0xBF00);

    b = &blk[nblk];
    for (uint32_t i = 0; i < nlit; i++) {
        uint8_t t[4];
        const uint32_t pc = ((uint32_t)(uintptr_t)lits[i].site + 4u) & ~3u;
        lits[i].site[1] = (uint16_t)(lits[i].site[1] | ((uint32_t)(uintptr_t)cp - pc));
        code_copy(t, lits[i].lin, 4, 1);
        dyn[ndyn].lin = lits[i].lin;
        dyn[ndyn].lit = (uint32_t *)(void *)cp;
        dyn[ndyn++].own = nblk;
        put_word(rd32(t));
    }
    b->eip_len = eip | len << 24;
    b->code = (uint16_t)(cur_entry - code_base);
    b->sum = (block_sum(eip, len, 1, &why) & ~31u) | live;
    b->next = head[HASH(eip)];
    head[HASH(eip)] = (uint16_t)nblk++;
    watch(eip, len);
    sync_code(cur_entry - 2, (uint32_t)((uint8_t *)cp - (uint8_t *)cur_entry) + 4u);
    x86_jit_blocks = nblk;
    x86_jit_bytes = (uint32_t)((uint8_t *)cp - (uint8_t *)code_base);
    x86_jit_total++;
    return host_of(b);
}

/* ---- called from the glue -------------------------------------------------- */

static uint32_t flat(void)
{
    return !(CPU->segs[X86_CPU_SEG_CS].base | CPU->segs[X86_CPU_SEG_DS].base
             | CPU->segs[X86_CPU_SEG_ES].base | CPU->segs[X86_CPU_SEG_SS].base | CPU->sp_wrap);
}

void x86_jit_tick(uint32_t insns)
{
    static uint32_t last;
    now = insns;
    if (!x86_jit_wpage || insns - last < X86_JIT_FORGET)
        return;
    last = insns;
    if (insns - full_at > X86_JIT_FULL_LONG) {  /* another level, less code */
        x86_jit_heat = heat = heat > 1u ? heat / 2u : 1u;
        full_at = insns;
        hopeless = 0;
    }
    memset(x86_jit_hot, (int)HOT0, NHOT);
}

/* The interpreter is at a jump it has reached X86_JIT_HOT_WRAP times. */
uint32_t x86_jit_wanted(uint32_t eip)
{
    uint32_t h = 0;
    if (flat()) {
        lone = 1;
        h = x86_jit_translate(eip);
        lone = 0;
    }
    if (h)
        jt_put(eip, h);
    else
        x86_jit_hot[HOT(eip)] = 255;            /* not again until the next tick */
    return h;
}

/* The target of a transfer inside translated code: its translation, if it has
   one or deserves one. */
static uint32_t target(uint32_t eip, uint32_t *never)
{
    const Blk *b;
    *never = 0;
    if (x86_jit_hold)
        return 0;
    if ((b = find(eip)) != 0)
        return host_of(b);
    uint32_t h;
    if (nroll && ((h = roll_in(eip)) != 0 || once))
        return h;
    uint8_t *hot = &x86_jit_hot[HOT(eip)];
    if (*hot == 255u || ++*hot < HOT0 + heat * X86_JIT_HOT_LINK)
        return 0;
    h = x86_jit_translate(eip);
    if (!h && !once) {
        *hot = 255;
        *never = 1;
    }
    return h;
}
uint32_t x86_jit_link_c(uint16_t *stubp)
{
    const uint32_t eip = get_word(stubp + 2), fl = x86_jit_flushes;
    uint32_t never;
    once = 0;
    const uint32_t h = target(eip, &never);
    if (once || fl != x86_jit_flushes)
        return h;                               /* another time, another count; or the stub is gone */
    if (h)
        patch32(stubp, enc_b(stubp, h, B_W));
    else if (never)
        patch32(stubp, enc_b(stubp, far(V_STOP), B_L));
    else
        return 0;
    sync_code(stubp, 4);
    return h;
}
/* An indirect jump to `eip`, which has no translation, and is not there often enough
   to deserve one. Into a loop written out? Each height goes in at an address of its
   own, so it is the second jump to the same KILOBYTE that counts. */
static uint32_t roll_wanted(uint32_t eip)
{
    uint8_t *hot = &x86_jit_hot[HOT(~(eip >> 10))], c[64];
    uint32_t n, p;
    if (*hot == 255u || ++*hot < HOT0 + 2u)
        return 0;
    *hot = 255;                                 /* one try, until the next tick */
    if (code_copy(c, eip, sizeof c, 1) != sizeof c || !watchable(eip >> 12))
        return 0;                               /* the same few bytes twice, near here? */
    for (p = 8; p < 59u && (rd32(c) != rd32(c + p) || c[4] != c[p + 4u]); p++)
        ;
    if (p == 59u)
        return 0;
    win_n = 0;
    for (n = p = 0; n < MAXI && p < ROLL_BYTES; p += ji[n++].len) {
        decode(&ji[n], eip + p, 1);
        if (!roll_takes(&ji[n]))
            break;
    }
    return n && roll_make(eip, n) ? roll_in(eip) : 0;
}
uint32_t x86_jit_indirect_c(uint32_t eip)
{
    uint32_t never, h;
    once = 0;
    if (eip >> 24)
        return 0;
    h = target(eip, &never);
    if (!h && !once && !never && !x86_jit_hold)
        h = roll_wanted(eip);
    if (h && !once)
        jt_put(eip, h);
    return h;
}

uint32_t x86_jit_div_c(uint32_t d, uint32_t sgn)
{
    if (!d)
        return 1;
    return (uint32_t)x86_div64(CPU->regs[0], CPU->regs[2], d, sgn);
}

static uint32_t mem_rd(uint32_t lin, uint32_t n, uint32_t *bad)
{
    lin &= 0xFFFFFFu;
    if ((lin & 0xFFFu) + n > 0x1000u) {
        uint32_t v = 0;
        for (uint32_t i = 0; i < n; i++)
            v |= mem_rd(lin + i, 1, bad) << 8 * i;
        return v;
    }
    uint32_t p = lin + guest_page_table_ptr[(lin >> 12) & 0xFFFu];
    if (p >> 31) {
        uint8_t *f;
        if (X86_FOLD_IS_VGA(p)) {
            p = X86_FOLD_VGA_HOST(p);
            CPU->vga_latch = p;
        } else if (x86_jit_watched(lin >> 12) && (f = frame_in(lin >> 12)) != 0)
            p = (uint32_t)(uintptr_t)f + (lin & 0xFFFu);
        else if (p < 0x90000000u) {
            if (n == 1u)
                x86_nor_slow_rb(p);
            else
                x86_nor_slow_r(p);
            p = CPU->nor_ptr;
            if (!p) {
                *bad = 1;
                return 0;
            }
        }
    }
    return n == 1u ? *(uint8_t *)(uintptr_t)p : n == 2u ? *(u16u *)(uintptr_t)p : *(u32u *)(uintptr_t)p;
}
volatile uint32_t x86_jit_flash_w, x86_jit_silent_w;
static void mem_wr(uint32_t lin, uint32_t v, uint32_t n, uint32_t *bad)
{
    lin &= 0xFFFFFFu;
    if ((lin & 0xFFFu) + n > 0x1000u) {
        for (uint32_t i = 0; i < n; i++)
            mem_wr(lin + i, (v >> 8 * i) & 0xFFu, 1, bad);
        return;
    }
    uint32_t p = lin + guest_page_table_ptr[(lin >> 12) & 0xFFFu], w = 0;
    if (p >> 31) {
        uint8_t *f;
        if (X86_FOLD_IS_VGA(p))
            p = X86_FOLD_VGA_HOST(p);
        else if ((w = (uint32_t)x86_jit_watched(lin >> 12)) != 0 && (f = frame_in(lin >> 12)) != 0)
            p = (uint32_t)(uintptr_t)f + (lin & 0xFFFu);
        else {
            /* A store of what is there already, on a page the flash holds, is no
               store: the page stays there and takes no frame. Never a read of
               the card in front of a store on it: that loads its latches. */
            if ((p >> 28) == 8u && !X86_FOLD_IS_ROM(p) && (lin < 0xA0000u || lin >= 0x100000u)) {
                x86_nor_slow_r(p);
                p = lin + guest_page_table_ptr[(lin >> 12) & 0xFFFu];
            }
            if ((p >> 28) == 9u && !X86_FOLD_IS_VGA(p)) {
                const uint32_t was = n == 1u ? *(const uint8_t *)(uintptr_t)p
                                     : n == 2u ? *(const u16u *)(uintptr_t)p : *(const u32u *)(uintptr_t)p;
                x86_jit_flash_w++;
                if (!((was ^ v) << (32u - 8u * n))) {
                    x86_jit_silent_w++;
                    return;
                }
            }
            if (p >> 31) {
                x86_nor_slow_w(p);
                p = CPU->nor_ptr;
            }
            if (!p) {
                *bad = 1;
                return;
            }
        }
    }
    if (CPU->vga_base && p - CPU->vga_base < 0x10000u) {
        planar_store(p - CPU->vga_base, v, n);
        return;
    }
    if (n == 1u)
        *(uint8_t *)(uintptr_t)p = (uint8_t)v;
    else if (n == 2u)
        *(u16u *)(uintptr_t)p = (uint16_t)v;
    else
        *(u32u *)(uintptr_t)p = v;
    if (w)
        stored(lin, n);
}

/* A guest register by its host number; r0 and r2 as x86_jit_mem saved them. */
static uint32_t *hreg(uint32_t r)
{
    return r == 0u ? &CPU->tlb_write_tag[1] : r == 2u ? &CPU->tlb_write_tag[2]
         : r < 8u ? &CPU->regs[r - 3u] : &CPU->regs[r - 5u];
}

/*
 * A BYTE OR A WORD INTO THE FLAT MODE Y CARD, WITHOUT C. Doom's column and span
 * loops store nothing else, two pixels an iteration, and x86_jit_mem_c() costs
 * more than the rest of the loop. The site's BL is pointed here the first time
 * it traps on the aperture; what it does is the interpreter's VGA_ST_B_FAST and
 * VGA_ST_H_FAST (cpu_exec.S): cpu->vga_fast[] or nothing.
 * In: r1 = the fold constant, rm = the address, LR = the site's own store.
 * The byte: the first plane's is stored here and r1 comes back so that the
 * site's store is the second one's (the same again with one plane enabled).
 */
static uint16_t *vga_thunk(uint32_t size, uint32_t rt, uint32_t rm)
{
    uint16_t *at, *j1, *j2, *j3 = 0;
    for (uint32_t i = 0; i < nthunk; i++)
        if (thunk[i].size == size && thunk[i].rt == rt && thunk[i].rm == rm)
            return code_base + thunk[i].at;
    if (nthunk == NTHUNK || (uint8_t *)code_end - (uint8_t *)cp < 128)
        return 0;
    if ((uintptr_t)cp & 2u)
        H(0xBF00);
    at = cp;
    fkeep = 0;
    if (!rm)
        stc(0, O_T0);
    op3r(A_ADD, 0, 1, 1, rm, 0, 0);
    ldc(0, O_VBASE);
    dpi(A_BIC, 0, 1, 1, modimm(0x80000000u));
    op3r(A_SUB, 1, 1, 1, 0, 0, 0);              /* the window offset */
    dpi(A_SUB, 1, 15, 1, modimm(0x10000u));
    j1 = cp;
    H(0);
    if (size == 2u) {                           /* a chunk's last byte: two chunks */
        W(0xEA6F0001u);                         /* MVN.W r0, r1 */
        H(0x0480u);                             /* LSLS r0, r0, #18 */
        j3 = cp;
        H(0);
    }
    shi(1, LSR, 0, 1, 14);
    dpr(A_ADD, 0, 0, 8, 0, LSL, 2);
    W(0xF8D00000u | O_VFAST);                   /* LDR.W r0, [r0, #vga_fast] */
    j2 = cp;
    H(0);
    dpr(A_ADD, 0, 1, 0, 1, LSL, 2);             /* the cell's byte, first plane */
    W(0xF8810000u | rt << 12);                  /* STRB.W rt, [r1] */
    ldc(0, O_VFAST + 16u);
    if (size == 1u) {
        op3r(A_ADD, 0, 1, 1, 0, 0, 0);
        if (!rm)
            ldc(0, O_T0);
        op3r(A_SUB, 0, 1, 1, rm, 0, 0);
    } else {
        op3r(A_ADD, 0, 0, 0, 1, 0, 0);
        W(0xF8800000u | rt << 12);
        dpr(A_ORR, 0, rt, 15, rt, ROR, 8);
        W(0xF8810000u | rt << 12 | 4u);
        W(0xF8800000u | rt << 12 | 4u);
        dpr(A_ORR, 0, rt, 15, rt, ROR, 24);
        dpi(A_ADD, 0, R_LR, R_LR, (rt | rm) < 8u ? 2 : 4);
    }
    H(0x4770);                                  /* BX lr */
    *j1 = (uint16_t)(0xD200u | (((uint32_t)(cp - j1) - 2u) & 0xFFu));       /* BHS */
    *j2 = (uint16_t)(0xB100u | ((uint32_t)(cp - j2) - 2u) << 3);            /* CBZ r0 */
    if (j3)
        *j3 = (uint16_t)(0xD000u | (((uint32_t)(cp - j3) - 2u) & 0xFFu));   /* BEQ */
    if (!rm)
        ldc(0, O_T0);
    W(enc_b(cp, far(V_MEM), B_W));
    sync_code(at, (uint32_t)((uint8_t *)cp - (uint8_t *)at));
    thunk[nthunk].size = (uint8_t)size;
    thunk[nthunk].rt = (uint8_t)rt;
    thunk[nthunk].rm = (uint8_t)rm;
    thunk[nthunk++].at = (uint16_t)(at - code_base);
    x86_jit_bytes = (uint32_t)((uint8_t *)cp - (uint8_t *)code_base);
    return at;
}
/* AN ACCESS THAT NEEDS NO C AFTER ALL: not aligned but inside its page, or a load
   from a page read in place in the flash (x86_pager.c, the direct pages), whose
   fold constant is good as it is although it looks like a trap. The site's own
   instruction does it. In: r1 = the fold constant, rm = the address. */
static uint16_t *near_thunk(uint32_t size, uint32_t rm, uint32_t load)
{
    const uint32_t key = size | (load ? 0x80u : 0x40u);
    uint16_t *at, *j1 = 0, *j2, *j3 = 0;
    for (uint32_t i = 0; i < nthunk; i++)
        if (thunk[i].size == key && thunk[i].rm == rm)
            return code_base + thunk[i].at;
    if (nthunk == NTHUNK || (uint8_t *)code_end - (uint8_t *)cp < 128)
        return 0;
    if ((uintptr_t)cp & 2u)
        H(0xBF00);
    at = cp;
    fkeep = 0;
    H(0x2900);                                  /* CMP r1, #0 */
    if (load) {
        H(0xD505);                              /* BPL: RAM */
        dpi(A_SUB, 1, 15, 1, modimm(0x8F000000u)); /* not mapped, or the ROM */
        j1 = cp;
        H(0);
        /* The aperture. This is the CONSTANT, host - lin, and X86_FOLD_VGA_MIN is for
           the address: 0x9FF6.... with the window in the DTCM, as the console has it.
           In place in the flash it is below 0x94000000 with 64 MB of it. */
        dpi(A_SUB, 1, 15, 1, modimm(0x9F000000u));
    }
    j2 = cp;
    H(0);
    if (size > 1u) {                            /* up to the page's last byte */
        if (!rm)
            stc(0, O_T0);
        W(0xEA6F0000u | rm);                    /* MVN.W r0, rm */
        H(0x0500);                              /* LSLS r0, r0, #20 */
        if (size == 4u)
            dpi(A_SUB, 1, 15, 0, modimm(0x300000u));
        if (!rm)
            ldc(0, O_T0);
        j3 = cp;
        H(0);
    }
    H(0x4770);                                  /* BX lr */
    if (j1)
        *j1 = (uint16_t)(0xD900u | (((uint32_t)(cp - j1) - 2u) & 0xFFu));   /* BLS */
    *j2 = (uint16_t)((load ? 0xD200u : 0xD400u) | (((uint32_t)(cp - j2) - 2u) & 0xFFu)); /* BHS, BMI */
    if (j3)
        *j3 = (uint16_t)((size == 4u ? 0xD300u : 0xD000u) | (((uint32_t)(cp - j3) - 2u) & 0xFFu)); /* BLO, BEQ */
    W(enc_b(cp, far(V_MEM), B_W));
    sync_code(at, (uint32_t)((uint8_t *)cp - (uint8_t *)at));
    thunk[nthunk].size = (uint8_t)key;
    thunk[nthunk].rt = 0;
    thunk[nthunk].rm = (uint8_t)rm;
    thunk[nthunk++].at = (uint16_t)(at - code_base);
    x86_jit_bytes = (uint32_t)((uint8_t *)cp - (uint8_t *)code_base);
    return at;
}
/* The same for a site with no fold constant in r1 and live flags (V_MEMF: the
   second half of a read-modify-write, a run of pushes taken one by one). */
static uint16_t *far_thunk(uint32_t size, uint32_t rm)
{
    const uint32_t key = size | 0x20u, lg = size >> 1;
    uint16_t *at, *j;
    for (uint32_t i = 0; i < nthunk; i++)
        if (thunk[i].size == key && thunk[i].rm == rm)
            return code_base + thunk[i].at;
    if (nthunk == NTHUNK || (uint8_t *)code_end - (uint8_t *)cp < 128)
        return 0;
    if ((uintptr_t)cp & 2u)
        H(0xBF00);
    at = cp;
    fkeep = 1;
    stc(0, O_T0);
    W(0xF3A0310Cu | rm << 16);                  /* USAT r1, #12, rm, ASR #12 */
    W(0xF8591021u);                             /* LDR.W r1, [r9, r1, LSL #2] */
    if (size > 1u) {                            /* 0: the page's last bytes */
        W(0xEA6F0000u | rm);                    /* MVN.W r0, rm */
        ubfx(0, 0, lg, 12u - lg);
    } else
        dpi(A_ORR, 0, 0, 15, modimm(1));
    dpr(A_BIC, 0, 0, 0, 1, ASR, 31);            /* or: not memory */
    j = cp;
    H(0);
    ldc(0, O_T0);
    H(0x4770);                                  /* BX lr */
    *j = (uint16_t)(0xB100u | ((uint32_t)(cp - j) - 2u) << 3);              /* CBZ r0 */
    ldc(0, O_T0);
    W(enc_b(cp, far(V_MEMF), B_W));
    fkeep = 0;
    sync_code(at, (uint32_t)((uint8_t *)cp - (uint8_t *)at));
    thunk[nthunk].size = (uint8_t)key;
    thunk[nthunk].rt = 0;
    thunk[nthunk].rm = (uint8_t)rm;
    thunk[nthunk++].at = (uint16_t)(at - code_base);
    x86_jit_bytes = (uint32_t)((uint8_t *)cp - (uint8_t *)code_base);
    return at;
}
/* Data in a page that has code too (Dark Forces: one access in sixteen while it
   loads): wpg[] has the frame. Not a store to a granule with code, and nothing
   unaligned. NZCV survives: it serves V_MEMF sites as well. */
static uint16_t *watch_thunk(uint32_t size, uint32_t rm, uint32_t load, uint32_t f)
{
    const uint32_t key = size | 0x10u | (load ? 0x80u : 0x40u) | (f ? 0x20u : 0u);
    uint16_t *at, *j[2] = { 0, 0 }, *lit;
    for (uint32_t i = 0; i < nthunk; i++)
        if (thunk[i].size == key && thunk[i].rm == rm)
            return code_base + thunk[i].at;
    if (nthunk == NTHUNK || (uint8_t *)code_end - (uint8_t *)cp < 128)
        return 0;
    if ((uintptr_t)cp & 2u)
        H(0xBF00);
    at = cp;
    fkeep = 1;
    stc(0, O_T0);
    stc(2, O_T0 + 4u);
    ubfx(2, rm, 12, 7);
    lit = cp;
    W(0xF8DF1000u);                             /* LDR.W r1, =wpg */
    op3r(A_ADD, 0, 1, 1, 2, LSL, 4);
    H(0x680A);                                  /* LDR r2, [r1] */
    dpr(A_EOR, 0, 2, 2, rm, LSR, 12);
    if (size > 1u)
        dpr(A_ORR, 0, 2, 2, rm, LSL, size == 4u ? 30 : 31);
    j[0] = cp;
    H(0);
    if (!load) {
        ubfx(2, rm, 11, 1);
        op3r(A_ADD, 0, 2, 1, 2, LSL, 2);
        H(0x6892);                              /* LDR r2, [r2, #8] */
        ubfx(0, rm, 6, 5);
        W(0xFA22F200u);                         /* LSR.W r2, r2, r0 */
        dpi(A_AND, 0, 2, 2, 1);
        j[1] = cp;
        H(0);
    }
    H(0x6849);                                  /* LDR r1, [r1, #4] */
    ldc(0, O_T0);
    ldc(2, O_T0 + 4u);
    H(0x4770);                                  /* BX lr */
    for (uint32_t i = 0; i < 2u; i++)
        if (j[i])
            *j[i] = (uint16_t)(0xB902u | ((uint32_t)(cp - j[i]) - 2u) << 3);        /* CBNZ r2 */
    ldc(0, O_T0);
    ldc(2, O_T0 + 4u);
    W(enc_b(cp, far(f ? V_MEMF : V_MEM), B_W));
    if ((uintptr_t)cp & 2u)
        H(0xBF00);
    lit[1] = (uint16_t)(lit[1] | ((uint32_t)(uintptr_t)cp - (((uint32_t)(uintptr_t)lit + 4u) & ~3u)));
    put_word((uint32_t)(uintptr_t)wpg);
    fkeep = 0;
    sync_code(at, (uint32_t)((uint8_t *)cp - (uint8_t *)at));
    thunk[nthunk].size = (uint8_t)key;
    thunk[nthunk].rt = 0;
    thunk[nthunk].rm = (uint8_t)rm;
    thunk[nthunk++].at = (uint16_t)(at - code_base);
    x86_jit_bytes = (uint32_t)((uint8_t *)cp - (uint8_t *)code_base);
    return at;
}
/* The access at ip has just gone through C and need not next time. */
enum { T_NEAR, T_VGA, T_WATCH, T_FAR, T_WATCHF };               /* V_MEM's, V_MEMF's */
static void site_patch(uint16_t *ip, uint32_t size, uint32_t rt, uint32_t rm, uint32_t kind, uint32_t load)
{
    uint16_t *site = ip - 2, *t;
    if (((uint32_t)site[0] << 16 | site[1]) != enc_b(site, far(kind >= T_FAR ? V_MEMF : V_MEM), B_L))
        return;
    if ((t = kind == T_VGA ? vga_thunk(size, rt, rm) : kind == T_FAR ? far_thunk(size, rm)
           : kind == T_NEAR ? near_thunk(size, rm, load)
           : watch_thunk(size, rm, load, kind == T_WATCHF)) == 0)
        return;
    patch32(site, enc_b(site, (uint32_t)(uintptr_t)t, B_L));
    sync_code(site, 4);
}

#ifdef X86_JIT_RING                              /* diagnosis: served without a page fault */
uint32_t x86_jit_ring[128], x86_jit_ringn;
#endif
/* ip = the load or store that must not run (it would use a fold constant that
   is not one). Do it here; returns its length. 0: there is no such memory. */
uint32_t x86_jit_mem_c(uint16_t *ip, uint32_t patch)
{
    static const uint8_t opw[8] = { STR_B, LDR_B, STR_H, LDR_H, STR_W, LDR_W, 0, 0 };
    const uint32_t h = ip[0];
    uint32_t o, rt, rm, len, bad = 0, v;

    x86_jit_slow_n++;
    if ((h & 0xF000u) == 0x5000u) {
        o = (h >> 9) & 7u;
        rm = (h >> 6) & 7u;
        rt = h & 7u;
        len = 2;
    } else {
        o = h & 0x100u ? (h & 0x20u ? LDR_SH : LDR_SB) : opw[(h >> 4) & 7u];
        rm = ip[1] & 15u;
        rt = ip[1] >> 12;
        len = 4;
    }
    static const uint8_t sz[8] = { 4, 2, 1, 1, 4, 2, 1, 2 };
    const uint32_t lin = *hreg(rm) & 0xFFFFFFu, p = lin + guest_page_table_ptr[lin >> 12];
#ifdef X86_JIT_RING
    extern volatile uint32_t x86_pg_faults_r, x86_pg_faults_w;
    const uint32_t f0 = x86_pg_faults_r + x86_pg_faults_w, six = p >> 31 && !X86_FOLD_IS_VGA(p) && !x86_jit_watched(lin >> 12) && p < 0x90000000u;
#endif
    x86_jit_slow_lin = lin;
    x86_jit_slow_k[(lin & 0xFFFu) + sz[o] > 0x1000u || !(p >> 31) ? 7u
                   : X86_FOLD_IS_VGA(p) ? (o < LDR_SB) : x86_jit_watched(lin >> 12) ? 2u + (o < LDR_SB)
                   : p >= 0x90000000u ? 4u + (o < LDR_SB) : 6u]++;
    if (p >> 31 && !X86_FOLD_IS_VGA(p) && x86_jit_watched(lin >> 12)) {
        if (!(lin & (sz[o] - 1u)) && (o >= LDR_SB || !mask_hit(lin, sz[o])))
            site_patch(ip, sz[o], rt, rm, patch ? T_WATCH : T_WATCHF, o >= LDR_SB);
    } else if (patch) {
        const uint32_t off = X86_FOLD_VGA_HOST(p) - CPU->vga_base;
        if ((lin & 0xFFFu) + sz[o] <= 0x1000u
            && (!(p >> 31) || (o >= LDR_SB && p - 0x90000000u < 0x10000000u)))
            site_patch(ip, sz[o], rt, rm, T_NEAR, o >= LDR_SB);
        else if (o < LDR_SB && o != STR_W && CPU->vga_base && off < 0x10000u && CPU->vga_fast[off >> 14])
            site_patch(ip, sz[o], rt, rm, T_VGA, 0);
    } else if ((lin & 0xFFFu) + sz[o] <= 0x1000u && !(p >> 31))
        site_patch(ip, sz[o], rt, rm, T_FAR, 0);
    switch (o) {
    case STR_W: mem_wr(lin, *hreg(rt), 4, &bad); break;
    case STR_H: mem_wr(lin, *hreg(rt) & 0xFFFFu, 2, &bad); break;
    case STR_B: mem_wr(lin, *hreg(rt) & 0xFFu, 1, &bad); break;
    case LDR_W: v = mem_rd(lin, 4, &bad); goto set;
    case LDR_H: v = mem_rd(lin, 2, &bad); goto set;
    case LDR_B: v = mem_rd(lin, 1, &bad); goto set;
    case LDR_SB: v = (uint32_t)(int32_t)(int8_t)mem_rd(lin, 1, &bad); goto set;
    default: v = (uint32_t)(int32_t)(int16_t)mem_rd(lin, 2, &bad);
    set:
        if (!bad)
            *hreg(rt) = v;
    }
#ifdef X86_JIT_RING
    if (six && x86_pg_faults_r + x86_pg_faults_w == f0) {
        uint32_t *q = &x86_jit_ring[4u * (x86_jit_ringn++ % 32u)];
        q[0] = lin; q[1] = p; q[2] = guest_page_table_ptr[lin >> 12]; q[3] = (uint32_t)(uintptr_t)ip;
    }
#endif
    if (bad) {
        CPU_TGT = lin;
        return 0;
    }
    if (CPU_DIRTY)
        x86_jit_settle();
    return len;
}

/* info: the instruction's address; port | DX << 16 | OUT << 17 | size << 20 |
   length << 24. */
uint32_t x86_jit_port_c(const uint16_t *info)
{
    const uint32_t eip = get_word(info), w = get_word(info + 2), size = (w >> 20) & 7u;
    const uint32_t port = w & 0x10000u ? CPU->regs[2] & 0xFFFFu : w & 0xFFu;

    if ((CPU->eflags & 0x20000u)
        || ((CPU->cr0 & 1u) && (CPU->segs[X86_CPU_SEG_CS].sel & 3u) > ((CPU->eflags >> 12) & 3u)))
        return 0;
    if (w & 0x20000u) {
        x86_port_write(port, size == 4u ? CPU->regs[0] : CPU->regs[0] & (0xFFFFFFFFu >> (32u - 8u * size)), size);
        return 1;
    }
    /* x86_retrace_skip() reads the code behind the IN through these two. */
    const uint32_t next = eip + (w >> 24);
    const uint8_t *p = page_host(next >> 12, 1);
    if (!p || (next & 0xFFFu) > 0xFF0u)
        return 0;
    CPU->io_eip = next;
    CPU->code_k = (uint32_t)(uintptr_t)p - (next & ~0xFFFu);
    const uint32_t v = x86_port_read(port, size);
    if (size == 4u)
        CPU->regs[0] = v;
    else if (size == 2u)
        CPU->regs[0] = (CPU->regs[0] & 0xFFFF0000u) | (v & 0xFFFFu);
    else
        CPU->regs[0] = (CPU->regs[0] & 0xFFFFFF00u) | (v & 0xFFu);
    return 1;
}

/* A host pointer good for n bytes at lin, or 0: not plain memory. */
static uint8_t *plain(uint32_t lin, int wr)
{
    uint32_t p = lin + guest_page_table_ptr[(lin >> 12) & 0xFFFu];
    if (p >> 31) {
        if (p >> 24 != 0x80u || (lin - 0xA0000u) < 0x60000u)
            return 0;
        if (x86_jit_watched(lin >> 12))
            return 0;
        if (wr)
            x86_nor_slow_w(p);
        else
            x86_nor_slow_r(p);
        p = CPU->nor_ptr;
        if (p >> 31)
            return 0;
    }
    if (CPU->vga_base && p - CPU->vga_base < 0x10000u)
        return 0;
    return (uint8_t *)(uintptr_t)p;
}
/* info: address; STOS | size << 4. The block has paid for one element. The
   budget is read behind the page faults: one may have ended the run (x86_run_cut). */
uint32_t x86_jit_rep_c(const uint16_t *info)
{
    const uint32_t w = get_word(info + 2), stos = w & 1u, size = (w >> 4) & 7u;
    uint32_t *r = CPU->regs, left = r[1];

    if (!left)
        return 1;
    CPU->pit_counter++;
    if (!(CPU->eflags & 0x400u))
        while (left && CPU->pit_counter > 1u) {
            const uint32_t di = r[7], si = r[6];
            uint32_t c = (0x1000u - (di & 0xFFFu)) / size;
            uint8_t *d, *s = 0;
            if (!stos && (0x1000u - (si & 0xFFFu)) / size < c)
                c = (0x1000u - (si & 0xFFFu)) / size;
            if (c > left)
                c = left;
            if (!c)
                break;                          /* an element over a page's end */
            d = plain(di, 1);
            if (!d)
                break;
            if (!stos) {
                s = plain(si, 0);
                /* the second lookup may have taken the first one's frame, and the
                   third the second one's */
                if (!s || plain(di, 1) != d
                    || si + guest_page_table_ptr[(si >> 12) & 0xFFFu] != (uint32_t)(uintptr_t)s)
                    break;
            }
            if (c > CPU->pit_counter - 1u && !(c = CPU->pit_counter - 1u))
                break;
            if (stos) {
                uint32_t v = r[0];
                if (size == 1u)
                    memset(d, (int)v, c);
                else if (size == 2u)
                    for (uint32_t i = 0; i < c; i++)
                        ((u16u *)d)[i] = (uint16_t)v;
                else
                    for (uint32_t i = 0; i < c; i++)
                        ((u32u *)d)[i] = v;
            } else if (di - si >= c * size) {   /* not onto its own tail */
                memmove(d, s, c * size);
                r[6] = si + c * size;
            } else {
                for (uint32_t i = 0; i < c; i++)
                    if (size == 1u)
                        d[i] = s[i];
                    else if (size == 2u)
                        ((u16u *)d)[i] = ((u16u *)s)[i];
                    else
                        ((u32u *)d)[i] = ((u32u *)s)[i];
                r[6] = si + c * size;
            }
            r[7] = di + c * size;
            left -= c;
            CPU->pit_counter -= c;
        }
    r[1] = left;
    return !left;                               /* or the interpreter goes on with it */
}

/* ---- on and off -------------------------------------------------------------- */

static void arm(int on)
{
    /* the short Jcc, CALL, JMP, RET and LOOP/JECXZ */
    uint32_t *t = (uint32_t *)(uintptr_t)x86_mode_table(1, 1);
    for (uint32_t op = 0; op < 256u; op++)
        if ((op & 0xF0u) == 0x70u || op == 0xC2u || op == 0xC3u || op == 0xE2u || op == 0xE3u
            || op == 0xE8u || op == 0xE9u || op == 0xEBu)
            t[op] = on ? (uint32_t)(uintptr_t)x86_jit_wrap | 1u : opcode_table_32[op];
}

int x86_jit_init(void *mem, uint32_t bytes)
{
    if (!mem || bytes < 16u * 1024u || bytes > 128u * 1024u)
        return -1;
    code_base = (uint16_t *)(((uintptr_t)mem + 31u) & ~(uintptr_t)31u);
    code_end = (uint16_t *)(((uintptr_t)mem + bytes) & ~(uintptr_t)3u);
    x86_jit_wpage = wpages;
    x86_jit_wpg = wpg;
    x86_jit_hot = hots;
    full_at = now - X86_JIT_FULL_SOON;          /* the first time is not `again` */
    memset(x86_jit_hot, (int)HOT0, NHOT);
    memset(x86_jit_wpage, 0xFF, X86_JIT_WPAGES * sizeof *x86_jit_wpage);
    ways_out();
    nsmc = smc_n = nretpg = 0;
    x86_jit_flush();
    x86_pager_direct_drop(0);                   /* held from here on */
    x86_pager_direct_drop(X86_JIT_LAST);
    x86_pager_refold(0);
    x86_pager_refold(X86_JIT_LAST);
    x86_jit_on = 1;
#ifndef X86_JIT_BENCH
    arm(1);
#else
    (void)arm;
#endif
    return 0;
}

void x86_jit_off(void)
{
    if (!x86_jit_wpage)
        return;
    x86_jit_flush();
    arm(0);
    x86_jit_wpage = 0;
    x86_jit_wpg = 0;
    x86_pager_refold(0);
    x86_pager_refold(X86_JIT_LAST);
    x86_jit_on = 0;
}

#endif /* X86_JIT */
