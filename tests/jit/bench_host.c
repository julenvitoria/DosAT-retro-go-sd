/*
 * bench_host.c -- the PC side of the translator bench: two Unicorn engines
 * (x86-32, the reference; Cortex-M7, the translated code) over shared memory,
 * with every hook in C. bench.py builds it with the host's cc, loads it with
 * ctypes and does the rest (states, comparison reports, tests).
 *
 * MEMORY. The reference sees `gmem`, 16 MB flat. The ARM side sees DTCM, one
 * AXI block (the bench ELF, the code cache) and one FRAME per guest page,
 * FRAME_STRIDE bytes apart: a guest page's neighbour is never its neighbour in
 * host memory, and the slack after it holds garbage, so an access that runs
 * off the top of a frame reads garbage and is caught writing it. `prist` is
 * what both memories go back to after a run (bh_restore).
 *
 * WILD ADDRESSES. From 16 MB on the fold table's index wraps and a guest
 * address reaches host + N * 16 MB. With npages <= 0x700 no page's frame plus
 * such a multiple is the bench's own code or DTCM, so what the reference calls
 * a bad address cannot break the ARM side behind our back.
 *
 * THE FLAT MODE Y CARD (cpu->vga_fast). A byte stored at a window offset whose
 * 16 K chunk has an entry goes to one or two planes of the card and not to
 * linear memory, on both sides: the reference's store is undone before its next
 * instruction and made on the reference's own copy of the card.
 *
 * COUNTING. A guest instruction is one tick, a REP string instruction one per
 * element (one when ECX is 0): the interpreter's accounting, not Unicorn's
 * (which makes one more pass to find ECX at 0).
 */
#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unicorn/unicorn.h>
#include "bench_ctl.h"

#define EXPORT __attribute__((visibility("default")))
#define GMEM_BYTES  (16u << 20)
#define GPAGES      4096u
#define DTCM_BASE   0x20000000u
#define DTCM_BYTES  0x20000u
#define AXI_BASE    0x24000000u
#define TRACE_N     (1u << 16)
#define PORTLOG_N   4096u

/* ---- shared with Python (ctypes mirrors these two structs) ------------- */
typedef struct {
    uint32_t regs[8], eip, eflags;              /* in and out */
    uint32_t count;                             /* guest instructions run  */
    uint32_t status;                            /* RUN_* below             */
    uint32_t bad_addr, bad_size, bad_type, bad_eip;
    uint32_t uc_err;
} run_t;
enum { RUN_OK = 0, RUN_BADMEM = 1, RUN_ERR = 2, RUN_CODEWRITE = 3, RUN_SEG = 4 };

typedef struct {
    uint32_t axi_bytes, frames, stride, npages;
    uint32_t trace_i;                           /* reference: next slot of trace[] */
    uint32_t port_n[2];                         /* 0 reference, 1 ARM (copied) */
    uint32_t dirty_n[2];
    uint32_t arm_insns_on;                      /* 1 = count ARM instructions */
    uint32_t strict;                            /* 1 = alignment + cache maintenance checks */
    uint64_t arm_insns[4];                      /* cache, glue+C, (spare), blocks */
    uint32_t cache_lo, cache_hi;                /* the code cache's host range */
    uint32_t arm_blocks_limit;                  /* a run longer than this is a hang */
    uint32_t slack_addr, slack_pc;              /* first store into a frame's slack */
    uint32_t strict_n, strict_kind, strict_addr, strict_pc;
    uint32_t stop_code_writes;                  /* reference: stop at a store to a code page */
    uint32_t track_reads;
    uint32_t vfast_on, vfast[5];                /* cpu->vga_fast[] as the ARM side has it */
    struct bench_vga v;                         /* v.on: the ports pick the planes (bench.py frame) */
    uint32_t latch;                             /* ... the window offset last read */
    uint32_t arm_count, a_flushes;              /* 1 = count as bench_play.h says; where x86_jit_flushes is */
    uint32_t o_pit, o_fs, o_eflags;             /* offsets in the CPU, to tell what an ARM instruction is for */
    uint32_t a_flush, a_thunk, a_nthunk;        /* x86_jit_flush, the table of thunks and its length; 0 = not known */
    uint32_t a_slow_lin, a_slow_k, a_blk, a_nblk, a_code;       /* x86_jit_slow_lin, _k[8], the block table, its length,
                                                   the cache's start (a pointer); 0 = not known */
    uint32_t far_ret, far_end;                  /* the cache starts with jumps to the glue, then (far_ret) a copy of
                                                   x86_jit_ret, then (far_end) thunks and blocks; 0 = nothing there */
} ctl_t;

EXPORT ctl_t   bh;
EXPORT uint32_t bh_trace[TRACE_N];              /* EIPs the reference executed */
EXPORT uint32_t bh_ports[PORTLOG_N][4];         /* reference: dir, port, size, val */
EXPORT uint8_t  bh_dirty[2][GPAGES];
EXPORT uint32_t bh_dirty_list[2][GPAGES];
EXPORT uint8_t  bh_code_page[GPAGES];           /* 1 = holds code under test */
EXPORT uint32_t bh_reads[4096][2];              /* spin detector: addr, size */
EXPORT uint32_t bh_reads_n;
#define WLOG_N 65536u
EXPORT uint32_t bh_wlog[WLOG_N][2];             /* the last run's stores: addr, size (the first 65,536) */
EXPORT uint32_t bh_wlog_n;
#define AHIST_N 65536u
EXPORT uint8_t  bh_wrapped[256];                /* opcodes the dispatch gives to x86_jit_wrap */

/* A0000-AFFFF is one block of 64 KB behind the frames, as the console's aperture is. */
#define APERTURE    (bh.frames + 2u * BENCH_OTHER * bh.stride)
#define IS_VGA(p)   ((p) - 0xA0u < 16u)
#define FRAME(p)    (axi + (IS_VGA(p) ? APERTURE + ((p) - 0xA0u) * 4096u : bh.frames + ((p) + (moved && moved[p] ? BENCH_OTHER : 0u)) * bh.stride) - AXI_BASE)

#define CARD        (APERTURE + 0x10000u)       /* the flat Mode Y card: 64 K cells of 4 planes */
#define CARD_BYTES  0x40000u

static uc_engine *X, *A;
static uint8_t *gmem, *prist, *dtcm, *axi;
static uint8_t *moved;                          /* bench_moved[] of bench_main.c: which of its two frames a page is in */
static uint8_t *cardx, *cardp;                  /* the reference's card, the pristine one */
static uint8_t card_pg[2][CARD_BYTES >> 12];     /* which 4 KB of it were written */
static uint32_t card_dirty[2];
static inline void card_mark(int side, uint32_t o) { card_pg[side][(o & (CARD_BYTES - 1)) >> 12] = 1; card_dirty[side] = 1; }
static uint32_t x_limit, x_count, x_last, x_stop;
static uint32_t x_rep;                          /* the REP string instruction being run, or NONE */
#define NONE 0xFFFFFFFFu
static run_t x_rs;                              /* the reference's run in flight */
static uint8_t  x_ran[GPAGES];                  /* pages it has run code from: a write from the PC side does not
                                                   drop what Unicorn translated from them */
static uint32_t x_until, x_until_min;           /* 1: stop in front of an opcode of bh_wrapped[], after this many */
static uint32_t x_sign, x_sig;                  /* 1: a hash of the path and the stores */
static uint32_t x_segw;                         /* a segment register was written */
static uint32_t x_edge;                         /* opcodes in a page's last 15 bytes: the core stages those (x86_code_reloc) */
static uint32_t in_seq, in_seed;

/* the same function as bench_main.c's x86_port_read */
static uint32_t port_value(uint32_t port, uint32_t seq, uint32_t seed)
{
    uint32_t h = (port * 0x9E3779B1u) ^ (seq * 0x85EBCA6Bu) ^ seed;
    h ^= h >> 15; h *= 0xC2B2AE35u; h ^= h >> 13;
    return h;
}

static uint32_t first_diff(const uint8_t *a, const uint8_t *b)
{
    for (uint32_t i = 0; i < 4096; i++) if (a[i] != b[i]) return i;
    return 4096;
}

/* ---- the reference ------------------------------------------------------ */
static inline void dirty(int side, uint32_t page)
{
    if (page < GPAGES && !bh_dirty[side][page]) {
        bh_dirty[side][page] = 1; bh_dirty_list[side][bh.dirty_n[side]++] = page;
    }
}
/* 0 no, 1 yes, 2 yes and it leaves flags (CMPS, SCAS) */
static int is_rep_string(uint32_t eip)
{
    int rep = 0;
    for (int i = 0; i < 6 && eip + i < GMEM_BYTES; i++) {
        uint8_t b = gmem[eip + i];
        if (b == 0xF2 || b == 0xF3) { rep = 1; continue; }
        if (b == 0x66 || b == 0x67 || (b & 0xE7) == 0x26 || (b & 0xFE) == 0x64) continue;
        if (!rep || !((b >= 0x6C && b <= 0x6F) || (b >= 0xA4 && b <= 0xA7) || (b >= 0xAA && b <= 0xAF))) return 0;
        return (b & 0xFE) == 0xA6 || (b & 0xFE) == 0xAE ? 2 : 1;
    }
    return 0;
}
static int maybe_prefix(uint8_t b)
{
    return b == 0xF2 || b == 0xF3 || b == 0x66 || b == 0x67 || (b & 0xE7) == 0x26 || (b & 0xFE) == 0x64;
}
static uc_context *x_clean; static int x_noseg;
/* 1 mov/pop sreg, lds les lss lfs lgs; 2 far jmp/call/ret, int, iret, hlt */
static int writes_segment(uint32_t a)
{
    uint8_t b = 0; int i = 0;
    for (; i < 12 && a + i < GMEM_BYTES; i++) if (!maybe_prefix(b = gmem[a + i]) && b != 0xF0) break;
    const uint8_t c = gmem[(a + i + 1) & (GMEM_BYTES - 1)];
    switch (b) {
    case 0x07: case 0x17: case 0x1F: case 0x8E: case 0xC4: case 0xC5: return 1;
    case 0xEA: case 0x9A: case 0xCA: case 0xCB: case 0xCC: case 0xCD: case 0xCE: case 0xCF: case 0xF1: return 2;
    case 0xF4: return x_noseg == 2 ? 2 : 0;
    case 0x0F: return c == 0xA1 || c == 0xA9 || c == 0xB2 || c == 0xB4 || c == 0xB5;
    case 0xFF: return ((c >> 3) & 7) == 3 || ((c >> 3) & 7) == 5 ? 2 : 0;
    }
    return 0;
}
/* The bytes a store has put in linear memory that belong on the card. */
static struct { uint32_t a; uint8_t old; } pend[64]; static uint32_t pend_n;
static void card_undo(void) { while (pend_n) { pend_n--; gmem[pend[pend_n].a] = pend[pend_n].old; } }
static void card_store(uint32_t a, int size, uint64_t val)
{
    for (; size > 0; size--, a++, val >>= 8) {
        const uint32_t o = a - 0xA0000u, f = o < 0x10000u ? bh.vfast[o >> 14] : 0u;
        if ((!f && !bh.v.on) || o >= 0x10000u || pend_n >= 64u) continue;
        if (bh.v.on) {
            bench_vga_store(&bh.v, cardx, o, (uint32_t)val & 0xFFu, bh.latch); card_mark(0, 4u * o);
        } else {
            const uint32_t c = f + 4u * o - CARD;
            cardx[c % CARD_BYTES] = (uint8_t)val; cardx[(c + bh.vfast[4]) % CARD_BYTES] = (uint8_t)val;
            card_mark(0, c); card_mark(0, c + bh.vfast[4]);
        }
        pend[pend_n].a = a; pend[pend_n++].old = gmem[a];
    }
}
static void x_code(uc_engine *uc, uint64_t addr, uint32_t size, void *u)
{
    uint32_t a = (uint32_t)addr; (void)size; (void)u;
    const int rep = a < GMEM_BYTES && maybe_prefix(gmem[a]) ? is_rep_string(a) : 0;
    if (pend_n) card_undo();
    if (a == x_last && rep) {
        uint32_t ecx; uc_reg_read(uc, UC_X86_REG_ECX, &ecx);
        if (!ecx) return;                       /* the pass that only finds ECX at 0 */
    }
    if (x_count >= x_limit) { x_stop = 1; uc_emu_stop(uc); return; }
    if (x_rep != NONE && x_rep != a) { x_stop = 3; uc_emu_stop(uc); return; }   /* see bh_x86_run */
    if (rep == 1 && x_rep != a) { x_stop = 2; uc_emu_stop(uc); return; }
    if (x_until && x_count >= x_until_min && bh_wrapped[gmem[a & (GMEM_BYTES - 1)]]) { x_stop = 1; uc_emu_stop(uc); return; }
    if (x_noseg) {
        const int w = writes_segment(a);
        if (w >= x_noseg) { x_rs.status = RUN_SEG; x_stop = 1; uc_emu_stop(uc); return; }
        x_segw |= (uint32_t)w;
    }
    x_count++; x_last = a; x_ran[(a >> 12) & (GPAGES - 1)] = 1; x_edge += (a & 0xFFFu) > 0xFF0u;
    if (x_sign) x_sig = (x_sig ^ a) * 0x01000193u;
    bh_trace[bh.trace_i++ & (TRACE_N - 1)] = a;
}
static void x_write(uc_engine *uc, uc_mem_type t, uint64_t addr, int size, int64_t val, void *u)
{
    uint32_t a = (uint32_t)addr, p = a >> 12, q = (a + size - 1) >> 12; (void)t; (void)val; (void)u;
    if (bh.stop_code_writes && ((p < GPAGES && bh_code_page[p]) || (q < GPAGES && bh_code_page[q]))) {
        x_rs.bad_addr = a; x_rs.bad_size = size; x_rs.bad_eip = x_last; x_rs.status = RUN_CODEWRITE; uc_emu_stop(uc);
    }
    if (bh_wlog_n < WLOG_N) { bh_wlog[bh_wlog_n][0] = a; bh_wlog[bh_wlog_n][1] = size; }
    bh_wlog_n++;
    dirty(0, p); if (q != p) dirty(0, q);
    if ((bh.vfast_on || bh.v.on) && (IS_VGA(p) || IS_VGA(q))) card_store(a, size, (uint64_t)val);
    if (x_sign) x_sig = (x_sig ^ a ^ (uint32_t)val * 0x9E3779B1u ^ (uint32_t)size << 28) * 0x01000193u;
}
static void x_read(uc_engine *uc, uc_mem_type t, uint64_t addr, int size, int64_t val, void *u)
{
    (void)uc; (void)t; (void)val; (void)u;
    if (bh_reads_n < 4096) { bh_reads[bh_reads_n][0] = (uint32_t)addr; bh_reads[bh_reads_n++][1] = size; }
}
static void x_read_vga(uc_engine *uc, uc_mem_type t, uint64_t addr, int size, int64_t val, void *u)
{
    (void)uc; (void)t; (void)size; (void)val; (void)u; bh.latch = (uint32_t)addr - 0xA0000u;
}
static bool x_bad(uc_engine *uc, uc_mem_type t, uint64_t addr, int size, int64_t val, void *u)
{
    (void)uc; (void)val; (void)u;
    x_rs.bad_addr = (uint32_t)addr; x_rs.bad_size = size; x_rs.bad_type = t; x_rs.bad_eip = x_last; x_rs.status = RUN_BADMEM;
    return false;
}
static uint32_t x_in(uc_engine *uc, uint32_t port, int size, void *u)
{
    uint32_t v = port_value(port, in_seq++, in_seed); (void)uc; (void)u;
    if (size < 4) v &= (1u << (size * 8)) - 1;
    if (bh.v.on) v = bench_vga_in(&bh.v, port, v);
    uint32_t *l = bh_ports[bh.port_n[0]++ & (PORTLOG_N - 1)]; l[0] = 0; l[1] = port; l[2] = size; l[3] = v;
    return v;
}
static void x_out(uc_engine *uc, uint32_t port, int size, uint32_t v, void *u)
{
    (void)uc; (void)u; if (size < 4) v &= (1u << (size * 8)) - 1;
    uint32_t *l = bh_ports[bh.port_n[0]++ & (PORTLOG_N - 1)]; l[0] = 1; l[1] = port; l[2] = size; l[3] = v;
    if (bh.v.on) bench_vga_out(&bh.v, port, v, (uint32_t)size, CARD, bh.vfast);
}

static uc_hook hrd;
static int x_regs[] = { UC_X86_REG_EAX, UC_X86_REG_ECX, UC_X86_REG_EDX, UC_X86_REG_EBX, UC_X86_REG_ESP,
                        UC_X86_REG_EBP, UC_X86_REG_ESI, UC_X86_REG_EDI, UC_X86_REG_EFLAGS, UC_X86_REG_EIP };

/* 1: from here on every run of the reference starts from the CPU as it is now
   (but for the registers it is given), and stops in front of any instruction
   that writes a segment register or leaves by a gate: RUN_SEG. Without it a
   block of the DOS extender that loads SS left a 16-bit stack behind for every
   test after it. 0: it keeps what it has (one long run). */
EXPORT int bh_x86_keep_clean(int on)
{
    x_noseg = on ? 1 : 0;
    if (!on) { if (x_clean) uc_context_free(x_clean); x_clean = 0; return 0; }
    if (!x_clean && uc_context_alloc(X, &x_clean)) return 1;
    return (int)uc_context_save(X, x_clean);
}
/* Run the reference n guest instructions from r (regs, eip, eflags). */
EXPORT int bh_x86_run(run_t *r, uint32_t n)
{
    uint32_t v[10]; void *p[10];
    if (x_clean) uc_context_restore(X, x_clean);
    for (int i = 0; i < 10; i++) p[i] = &v[i];
    memcpy(v, r->regs, 32); v[8] = r->eflags | 2; v[9] = r->eip;
    uc_reg_write_batch(X, x_regs, p, 9);
    memset(&x_rs, 0, sizeof x_rs); x_limit = n; x_count = 0; bh_wlog_n = 0; x_last = NONE;
    /* REP MOVS and its kin leave the flags alone, but a hook at every element
       makes Unicorn lose the CF of the CMP before them: such an instruction
       runs by itself (x_stop 2 in front of it, 3 behind) and the flags of
       before are put back. */
    uint32_t eip = r->eip, fl = 0; uc_err e;
    for (x_rep = NONE;;) {
        x_stop = 0; e = uc_emu_start(X, eip, 1ull << 40, 0, 0);
        if (e || x_rs.status || x_stop < 2) break;
        uc_reg_read(X, UC_X86_REG_EIP, &eip);
        if (x_stop == 2) { uc_reg_read(X, UC_X86_REG_EFLAGS, &fl); x_rep = eip; }
        else { uc_reg_write(X, UC_X86_REG_EFLAGS, &fl); x_rep = NONE; }
    }
    if (x_rep != NONE) uc_reg_write(X, UC_X86_REG_EFLAGS, &fl);
    if (pend_n) card_undo();
    uc_reg_read_batch(X, x_regs, p, 10);
    memcpy(r->regs, v, 32); r->eflags = v[8]; r->eip = v[9]; r->count = x_count;
    r->status = x_rs.status; r->bad_addr = x_rs.bad_addr; r->bad_size = x_rs.bad_size; r->bad_type = x_rs.bad_type; r->bad_eip = x_rs.bad_eip;
    r->uc_err = e;
    if (r->status == RUN_OK && (e || !x_stop)) { r->status = RUN_ERR; r->bad_eip = x_last; }
    return (int)r->status;
}

/* ---- the ARM side -------------------------------------------------------- */
/* Unicorn: a write hook inside an IT block, and a run that ends in one, leave the
   IT state behind; the next block's first instructions would be skipped. */
#define XPSR_IT 0x0600FC00u
static inline void it_clear(uc_engine *uc)
{
    uint32_t x; uc_reg_read(uc, UC_ARM_REG_XPSR, &x);
    if (x & XPSR_IT) { x &= ~XPSR_IT; uc_reg_write(uc, UC_ARM_REG_XPSR, &x); }
}
static uint32_t a_blocks, a_pc;
static void arm_count(uc_engine *uc, uint32_t pc, uint32_t size), ic_drop(uint32_t line);       /* bench_play.h */
static uint8_t  hw_state[1 << 18];              /* strict: per half-word of the cache: 1 written and not cleaned since,
                                                   2 not invalidated since. By half-word and not by line: the padding
                                                   in front of a thunk dirties a line of code that is good as it is. */

static void a_block(uc_engine *uc, uint64_t addr, uint32_t size, void *u)
{
    (void)u; a_pc = (uint32_t)addr;
    if (bh.arm_count) arm_count(uc, a_pc, size);
    if (++a_blocks > bh.arm_blocks_limit) uc_emu_stop(uc);
}
static void strict(uint32_t kind, uint32_t addr, uint32_t pc)
{
    if (!bh.strict_n++) { bh.strict_kind = kind; bh.strict_addr = addr; bh.strict_pc = pc; }
}
static void a_code(uc_engine *uc, uint64_t addr, uint32_t size, void *u)
{
    uint32_t a = (uint32_t)addr; (void)u; (void)size;
    int in = a >= bh.cache_lo && a < bh.cache_hi;
    bh.arm_insns[in ? 0 : 1]++;
    if (!bh.strict || a < AXI_BASE || a - AXI_BASE >= bh.axi_bytes) return;
    uint16_t h = *(uint16_t *)(axi + (a - AXI_BASE)); int rn = -1; uint32_t off = 0;
    if (in) for (uint32_t l = (a - bh.cache_lo) >> 1; l <= (a + size - 1 - bh.cache_lo) >> 1; l++)
        if (hw_state[l]) strict(hw_state[l] & 1 ? 1 : 2, a, a);              /* 1 not cleaned, 2 not invalidated */
    if ((h & 0xFE00) == 0xE800) rn = h & 15;                                 /* LDM/STM/LDRD/STRD/EX/TBB */
    else if ((h & 0xF000) == 0xC000) rn = (h >> 8) & 7;
    if (rn < 0 || rn == 15 || (h & 0xFFF0) == 0xE8D0) return;
    static const int ar[] = { UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_R2, UC_ARM_REG_R3, UC_ARM_REG_R4, UC_ARM_REG_R5,
        UC_ARM_REG_R6, UC_ARM_REG_R7, UC_ARM_REG_R8, UC_ARM_REG_R9, UC_ARM_REG_R10, UC_ARM_REG_R11, UC_ARM_REG_R12, UC_ARM_REG_SP, UC_ARM_REG_LR };
    uint32_t v; uc_reg_read(uc, ar[rn], &v);
    if ((v + off) & 3) strict(3, v, a);                                      /* 3 unaligned multiple/dual */
}
static void a_write(uc_engine *uc, uc_mem_type t, uint64_t addr, int size, int64_t val, void *u)
{
    uint32_t o = (uint32_t)addr - bh.frames, p = o / bh.stride, in = o % bh.stride; (void)t; (void)val; (void)u;
    it_clear(uc);
    if ((uint32_t)addr >= CARD) { card_mark(1, (uint32_t)addr - CARD); card_mark(1, (uint32_t)addr + size - 1 - CARD); return; }
    if ((uint32_t)addr >= APERTURE) {
        o = (uint32_t)addr - APERTURE; dirty(1, 0xA0u + (o >> 12)); if (((o + size - 1) >> 12) < 16u) dirty(1, 0xA0u + ((o + size - 1) >> 12));
        return;
    }
    const uint32_t g = p & (BENCH_OTHER - 1u);                               /* the page, and is it in this frame now? */
    if ((in + size > 4096u || (moved && p != g + (moved[g] ? BENCH_OTHER : 0u))) && !bh.slack_addr) { bh.slack_addr = (uint32_t)addr; bh.slack_pc = a_pc; }
    dirty(1, g);
}
static void a_cache_write(uc_engine *uc, uc_mem_type t, uint64_t addr, int size, int64_t val, void *u)
{
    (void)t; (void)val; (void)u; uint32_t a = (uint32_t)addr;
    it_clear(uc);
    if (!bh.strict || a < bh.cache_lo || a >= bh.cache_hi) return;
    for (uint32_t l = (a - bh.cache_lo) >> 1; l <= (a + size - 1 - bh.cache_lo) >> 1; l++) hw_state[l] = 3;
}
static void a_ppb_write(uc_engine *uc, uc_mem_type t, uint64_t addr, int size, int64_t val, void *u)
{
    (void)t; (void)size; (void)u; const uint32_t op = (uint32_t)addr, a = (uint32_t)val & ~31u;
    it_clear(uc);
    uint32_t lo = 0, hi = (bh.cache_hi - bh.cache_lo) >> 1;                 /* ICIALLU: all of it */
    if (op != 0xE000EF50u) { if (a < bh.cache_lo || a >= bh.cache_hi) lo = hi; else { lo = (a - bh.cache_lo) >> 1; hi = lo + 16u; } }
    if (bh.arm_count && (op == 0xE000EF50u || op == 0xE000EF58u)) ic_drop(op == 0xE000EF50u ? 0u : a >> 5);
    if (op == 0xE000EF50u || op == 0xE000EF58u) { for (; lo < hi; lo++) if (!(hw_state[lo] & 1)) hw_state[lo] = 0; }    /* ICIALLU,
                                                   ICIMVAU: an invalidate before the clean does not count */
    else if (op == 0xE000EF64u || op == 0xE000EF68u || op == 0xE000EF70u) { for (; lo < hi; lo++) hw_state[lo] &= 2; }  /* DCCMVAU,
                                                   DCCMVAC, DCCIMVAC */
}
static run_t a_state;
static bool a_bad(uc_engine *uc, uc_mem_type t, uint64_t addr, int size, int64_t val, void *u)
{
    (void)val; (void)u; uint32_t pc; uc_reg_read(uc, UC_ARM_REG_PC, &pc);
    a_state.bad_addr = (uint32_t)addr; a_state.bad_size = size; a_state.bad_type = t; a_state.bad_eip = pc; a_state.status = RUN_BADMEM;
    return false;
}

/* Run the ARM side from `pc` until `until`. 0 = got there; a_state has the rest. */
EXPORT int bh_arm_run(uint32_t pc, uint32_t until, run_t *r)
{
    uint32_t xpsr = 0x01000000u; uc_reg_write(A, UC_ARM_REG_XPSR, &xpsr);
    memset(&a_state, 0, sizeof a_state); a_blocks = 0;
    uc_err e = uc_emu_start(A, pc | 1, until, 0, 0);
    uint32_t at; uc_reg_read(A, UC_ARM_REG_PC, &at);
    bh.arm_insns[3] += a_blocks;
    a_state.uc_err = e; a_state.eip = at;
    if (a_state.status == RUN_OK && (e || (at & ~1u) != (until & ~1u))) { a_state.status = RUN_ERR; a_state.bad_eip = at; }
    if (r) *r = a_state;
    return (int)a_state.status;
}
EXPORT void bh_arm_regs(uint32_t *out /* r0-r12, sp, lr, pc, xpsr */)
{
    static int ids[] = { UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_R2, UC_ARM_REG_R3, UC_ARM_REG_R4, UC_ARM_REG_R5, UC_ARM_REG_R6,
        UC_ARM_REG_R7, UC_ARM_REG_R8, UC_ARM_REG_R9, UC_ARM_REG_R10, UC_ARM_REG_R11, UC_ARM_REG_R12, UC_ARM_REG_SP, UC_ARM_REG_LR,
        UC_ARM_REG_PC, UC_ARM_REG_XPSR };
    for (int i = 0; i < 17; i++) uc_reg_read(A, ids[i], out + i);
}

/* ---- comparing and restoring -------------------------------------------- */

/* The pages either side wrote: the first linear address that differs, or ~0. */
EXPORT uint32_t bh_diff_dirty(void)
{
    for (int s = 0; s < 2; s++) for (uint32_t i = 0; i < bh.dirty_n[s]; i++) {
        uint32_t p = bh_dirty_list[s][i];
        if (p < bh.npages && memcmp(gmem + p * 4096u, FRAME(p), 4096)) return p * 4096u + first_diff(gmem + p * 4096u, FRAME(p));
    }
    return 0xFFFFFFFFu;
}
/* The card: the first byte that differs (4 * cell + plane), or ~0. */
EXPORT uint32_t bh_card_diff(void)
{
    if (!card_dirty[0] && !card_dirty[1]) return NONE;
    const uint8_t *a = axi + (CARD - AXI_BASE);
    for (uint32_t p = 0; p < CARD_BYTES >> 12; p++)
        if ((card_pg[0][p] | card_pg[1][p]) && memcmp(cardx + p * 4096u, a + p * 4096u, 4096))
            return p * 4096u + first_diff(cardx + p * 4096u, a + p * 4096u);
    return NONE;
}
static void card_back(int s)
{
    if (!card_dirty[s]) return;
    uint8_t *d = s ? axi + (CARD - AXI_BASE) : cardx;
    for (uint32_t p = 0; p < CARD_BYTES >> 12; p++) if (card_pg[s][p]) { memcpy(d + p * 4096u, cardp + p * 4096u, 4096); card_pg[s][p] = 0; }
    card_dirty[s] = 0;
}
/* Both cards and the pristine one, from a seed. */
EXPORT void bh_card_fill(uint32_t seed)
{
    for (uint32_t i = 0; i < CARD_BYTES; i++) { seed = seed * 1664525u + 1013904223u; cardp[i] = (uint8_t)(seed >> 24); }
    memcpy(cardx, cardp, CARD_BYTES); memcpy(axi + (CARD - AXI_BASE), cardp, CARD_BYTES); card_dirty[0] = card_dirty[1] = 0; memset(card_pg, 0, sizeof card_pg);
}
/* Every page, from page `from`: the first linear address that differs, or ~0. */
EXPORT uint32_t bh_diff_all(uint32_t from)
{
    for (uint32_t p = from; p < bh.npages; p++)
        if (memcmp(gmem + p * 4096u, FRAME(p), 4096)) return p * 4096u + first_diff(gmem + p * 4096u, FRAME(p));
    return 0xFFFFFFFFu;
}
/* A frame whose slack is no longer the garbage it was filled with, or ~0. */
EXPORT uint32_t bh_slack_check(void)
{
    for (uint32_t p = 0; p < bh.npages; p++) for (uint32_t i = 4096; i < 4104 && !IS_VGA(p); i++)
        if (FRAME(p)[i] != 0xDB) return p;
    return 0xFFFFFFFFu;
}
EXPORT void bh_clean(void)
{
    for (int s = 0; s < 2; s++) { for (uint32_t i = 0; i < bh.dirty_n[s]; i++) bh_dirty[s][bh_dirty_list[s][i]] = 0; bh.dirty_n[s] = 0; }
    bh.port_n[0] = 0;
}
/* sides: 1 the reference's writes, 2 the ARM side's, 3 both. */
EXPORT void bh_restore(int sides)
{
    for (int s = 0; s < 2; s++) if (sides >> s & 1) {
        for (uint32_t i = 0; i < bh.dirty_n[s]; i++) {
            uint32_t p = bh_dirty_list[s][i]; bh_dirty[s][p] = 0;
            if (p >= bh.npages) continue;
            if (!s && x_ran[p] && memcmp(gmem + p * 4096u, prist + p * 4096u, 4096)) uc_ctl_remove_cache(X, (uint64_t)p * 4096u, (uint64_t)(p + 1) * 4096u);
            memcpy(s ? FRAME(p) : gmem + p * 4096u, prist + p * 4096u, 4096);
        }
        bh.dirty_n[s] = 0;
    }
    if (sides & 1) bh.port_n[0] = 0;
    if (sides & 2) bh.slack_addr = 0;
    if (sides & 1) card_back(0);
    if (sides & 2) card_back(1);
}
/* End of a slice: every page either side wrote must be equal; then the pristine
   image becomes this moment, so that bh_restore() comes back here. ~0 = equal,
   else the first linear address that differs (nothing is changed then).
   bh_changed = pages whose contents are no longer what they were. */
EXPORT uint32_t bh_changed;
EXPORT uint32_t bh_checkpoint(void)
{
    uint32_t d = bh_diff_dirty(); bh_changed = 0;
    if (d != 0xFFFFFFFFu) return d;
    for (int s = 0; s < 2; s++) {
        for (uint32_t i = 0; i < bh.dirty_n[s]; i++) {
            uint32_t p = bh_dirty_list[s][i]; bh_dirty[s][p] = 0;
            if (p < bh.npages && memcmp(prist + p * 4096u, gmem + p * 4096u, 4096)) { bh_changed++; memcpy(prist + p * 4096u, gmem + p * 4096u, 4096); }
        }
        bh.dirty_n[s] = 0;
    }
    bh.port_n[0] = 0;
    return d;
}
/* Pages [p0, p1) of the pristine image to both memories. */
EXPORT void bh_load(uint32_t p0, uint32_t p1)
{
    for (uint32_t p = p0; p < p1; p++) {
        memcpy(gmem + p * 4096u, prist + p * 4096u, 4096); memcpy(FRAME(p), prist + p * 4096u, 4096); if (!IS_VGA(p)) memset(FRAME(p) + 4096, 0xDB, 8);
    }
}
/* The reference's bytes [lin, lin+n) to the ARM side (the "interpreter" wrote them). */
EXPORT void bh_copy_across(uint32_t lin, uint32_t n)
{
    for (; n && lin < GMEM_BYTES; lin++, n--) FRAME(lin >> 12)[lin & 4095u] = gmem[lin];
}
/* Every page the reference dirtied, across. */
EXPORT void bh_copy_dirty_across(void)
{
    for (uint32_t i = 0; i < bh.dirty_n[0]; i++) memcpy(FRAME(bh_dirty_list[0][i]), gmem + bh_dirty_list[0][i] * 4096u, 4096);
}
EXPORT void bh_seed(uint32_t seq, uint32_t seed) { in_seq = seq; in_seed = seed; }
EXPORT uint32_t bh_in_seq(void) { return in_seq; }
EXPORT int bh_x86_forget(uint32_t lo, uint32_t hi) { return uc_ctl_remove_cache(X, (uint64_t)lo, (uint64_t)hi); }
EXPORT int bh_x86_flush(void) { return uc_ctl_flush_tb(X); }
EXPORT int bh_arm_flush(void) { return uc_ctl_flush_tb(A); }
EXPORT int bh_arm_forget(uint32_t lo, uint32_t hi) { return uc_ctl_remove_cache(A, (uint64_t)lo, (uint64_t)hi); }
EXPORT void bh_track_reads(int on)
{
    if (on && !hrd) uc_hook_add(X, &hrd, UC_HOOK_MEM_READ, x_read, 0, 1, 0);
    if (!on && hrd) { uc_hook_del(X, hrd); hrd = 0; }
    bh_reads_n = 0;
}
static uc_hook hcode;
EXPORT void bh_arm_code_hook(int on)
{
    if (on && !hcode) uc_hook_add(A, &hcode, UC_HOOK_CODE, a_code, 0, 1, 0);
    if (!on && hcode) { uc_hook_del(A, hcode); hcode = 0; }
    uc_ctl_flush_tb(A);
}

/* bench_main.c takes a page out: its bytes go to its other frame, where the next
   fault finds them, and the one it had is somebody else's now: garbage. */
static void a_move(uc_engine *uc, uc_mem_type t, uint64_t addr, int size, int64_t val, void *u)
{
    const uint32_t p = (uint32_t)val; (void)uc; (void)t; (void)addr; (void)size; (void)u;
    it_clear(uc);
    if (p >= bh.npages || IS_VGA(p)) return;
    uint8_t *a = FRAME(p); moved[p] ^= 1u; uint8_t *b = FRAME(p);
    memcpy(b, a, 4096); memset(b + 4096, 0xDB, 8); memset(a, 0xDB, 4096 + 8);
}
EXPORT int bh_can_move(uint32_t ctl_move, uint32_t a_moved)
{
    static uc_hook h; moved = axi + (a_moved - AXI_BASE);
    return uc_hook_add(A, &h, UC_HOOK_MEM_WRITE, a_move, 0, ctl_move, ctl_move + 3u);
}

static void *big(size_t n) { void *p = mmap(0, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0); return p == MAP_FAILED ? 0 : p; }
#include "bench_play.h"

/* The reference's segment registers and GDT, for code that reloads them. */
EXPORT int bh_x86_segs(uint32_t gdt, uint32_t limit, uint32_t cs, uint32_t ds, uint32_t es, uint32_t ss)
{
    uc_x86_mmr g = { .base = gdt, .limit = limit }; int e = uc_reg_write(X, UC_X86_REG_GDTR, &g);
    uint16_t v[] = { (uint16_t)cs, (uint16_t)ss, (uint16_t)ds, (uint16_t)es }; int id[] = { UC_X86_REG_CS, UC_X86_REG_SS, UC_X86_REG_DS, UC_X86_REG_ES };
    for (int i = 0; i < 4; i++) e = e ? e : (int)uc_reg_write(X, id[i], &v[i]);
    return e;
}
EXPORT void *bh_ptr(int which) { void *p[] = { gmem, prist, dtcm, axi, cardx, cardp }; return p[which]; }

/* 0 = ready. bh.axi_bytes, frames, stride and npages must be set, and v.on. */
EXPORT int bh_init(void)
{
    uc_hook h; uc_err e;
    gmem = big(GMEM_BYTES); prist = big(GMEM_BYTES); dtcm = big(DTCM_BYTES); axi = big(bh.axi_bytes);
    cardx = big(CARD_BYTES); cardp = big(CARD_BYTES);
    if (!gmem || !prist || !dtcm || !axi || !cardx || !cardp) return 1;
    if ((e = uc_open(UC_ARCH_X86, UC_MODE_32, &X))) return 100 + e;
    if ((e = uc_mem_map_ptr(X, 0, bh.npages * 4096u, UC_PROT_ALL, gmem))) return 200 + e;
    uc_hook_add(X, &h, UC_HOOK_CODE, x_code, 0, 1, 0);
    uc_hook_add(X, &h, UC_HOOK_MEM_WRITE, x_write, 0, 1, 0);
    if (bh.v.on) uc_hook_add(X, &h, UC_HOOK_MEM_READ, x_read_vga, 0, 0xA0000, 0xAFFFF);
    uc_hook_add(X, &h, UC_HOOK_MEM_INVALID, x_bad, 0, 1, 0);
    uc_hook_add(X, &h, UC_HOOK_INSN, x_in, 0, 1, 0, UC_X86_INS_IN);
    uc_hook_add(X, &h, UC_HOOK_INSN, x_out, 0, 1, 0, UC_X86_INS_OUT);
    if ((e = uc_open(UC_ARCH_ARM, UC_MODE_THUMB | UC_MODE_MCLASS, &A))) return 300 + e;
    if ((e = uc_ctl_set_cpu_model(A, UC_CPU_ARM_CORTEX_M7))) return 400 + e;
    if ((e = uc_mem_map_ptr(A, DTCM_BASE, DTCM_BYTES, UC_PROT_ALL, dtcm))) return 500 + e;
    if ((e = uc_mem_map_ptr(A, AXI_BASE, bh.axi_bytes, UC_PROT_ALL, axi))) return 600 + e;
    if ((e = uc_mem_map(A, 0xE0000000u, 0x100000u, UC_PROT_READ | UC_PROT_WRITE))) return 700 + e;
    uc_hook_add(A, &h, UC_HOOK_BLOCK, a_block, 0, 1, 0);
    uc_hook_add(A, &h, UC_HOOK_MEM_WRITE, a_write, 0, bh.frames, CARD + CARD_BYTES - 1);
    uc_hook_add(A, &h, UC_HOOK_MEM_INVALID, a_bad, 0, 1, 0);
    uc_hook_add(A, &h, UC_HOOK_MEM_WRITE, a_ppb_write, 0, 0xE000EF50u, 0xE000EF7Fu);
    if (bh.strict) uc_hook_add(A, &h, UC_HOOK_MEM_WRITE, a_cache_write, 0, AXI_BASE, bh.frames - 1);
    return 0;
}
/* The translator's own code, whole pages of it: a wild store stops there and then,
   not a thousand blocks later when a routine of it no longer is what it was. */
EXPORT int bh_protect(uint32_t end)
{
    return uc_mem_protect(A, AXI_BASE, (end - AXI_BASE) & ~4095u, UC_PROT_READ | UC_PROT_EXEC);
}
