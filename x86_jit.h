/*
 * x86_jit -- a dynamic translator from 32-bit flat x86 to Thumb-2.
 *
 * WHAT IT IS FOR. The interpreter costs ~62-68 host cycles per guest
 * instruction on Doom (console, 2026-12), and most of them are the fetch, the
 * dispatch and the ModRM walk, which are the same every time the same guest
 * bytes run. 90 % of what Doom executes in play is ~2,000 distinct guest
 * instructions (6 KB; QEMU recordings of demo1/demo3), so a translated copy of
 * them fits in 48 KB.
 *
 * WHAT IT TRANSLATES (v1). CS.D = 1, big stack, and CS, DS, ES and SS with
 * base 0 -- the flat model of every DOS/4GW title. Anything else runs in the
 * interpreter exactly as before; so does every instruction the translator does
 * not know: a block ends in front of it, and the interpreter carries on from
 * there until its next jump finds a translated block again.
 *
 * WHAT IT COSTS A TITLE THAT DOES NOT ASK FOR IT. Nothing: no ITCM, no DTCM and
 * no branch. The way in is the dispatch table (DTCM, built at start-up): with
 * the translator on, the entries of the short jumps, CALL, RET and JMP of the
 * 32-bit record point at x86_jit_wrap instead of at their handlers.
 *
 * REGISTERS INSIDE A BLOCK
 *     r3 EAX   r4 ECX   r5 EDX   r6 EBX   r7 ESP   r10 EBP   r11 ESI   r12 EDI
 *     r8 the CPU state, r9 the fold table (as in the interpreter)
 *     r0-r2, lr scratch
 * (LDM/STM r8,{r3-r7,r10-r12} is the whole register file.) EFLAGS live in
 * cpu->eflags with PF in cpu->pf_src, the interpreter's own representation, or
 * PENDING: the host's NZCV and the kind of instruction that left it in one
 * word, cpu->jit_fs, turned into EFLAGS only when somebody reads them.
 *
 * THE BUDGET. pit_counter is paid per block, on the way in, and a side exit
 * gives back what it did not run: guest time is exactly the interpreter's.
 *
 * SELF-MODIFIED CODE. A page with translated code in it is WATCHED: its fold
 * entry is held at FOLD_INVALID, so every data access to it traps into C
 * (x86_nor.c), and a store drops the blocks it touches. An immediate the guest
 * keeps patching (Doom's column and span steps) is read from guest memory by
 * the block each time.
 */
#ifndef X86_JIT_H
#define X86_JIT_H

#ifndef X86_JIT
#define X86_JIT 0
#endif

/* How often an address is reached before it is translated: from the
   interpreter's jumps, and from the exits of blocks already translated.
   When the cache fills up again and again both go up, to HOT_MAX, for as long as
   that stops it (heat_full in x86_jit.c). HOT_MAX, a power of two times HOT_WRAP;
   equal to it, they never move. */
#ifndef X86_JIT_HOT_WRAP
#define X86_JIT_HOT_WRAP  16
#endif
#ifndef X86_JIT_HOT_LINK
#define X86_JIT_HOT_LINK  8
#endif
#ifndef X86_JIT_HOT_MAX
#define X86_JIT_HOT_MAX   64
#endif
/* ...within this many guest instructions: lukewarm code would get there in the
   end, and push the hot code out of the cache. */
#ifndef X86_JIT_FORGET
#define X86_JIT_FORGET    100000u
#endif

/* The cache filled up twice within SOON guest instructions: it does not hold this
   title. LONG without: try with more of it translated. */
#ifndef X86_JIT_FULL_SOON
#define X86_JIT_FULL_SOON 4000000u
#endif
#ifndef X86_JIT_FULL_LONG
#define X86_JIT_FULL_LONG 60000000u
#endif

/* Counters, a power of two: addresses share them (HOT in x86_jit.c, HOTN in
   the glue). */
#define X86_JIT_HOT_BITS  11
#define X86_JIT_NHOT      (1 << X86_JIT_HOT_BITS)
/* Hash heads of the blocks, a power of two (HASH in x86_jit.c, x86_jit_wrap). */
#define X86_JIT_NHEAD     1024

#ifndef __ASSEMBLER__
#include <stdint.h>

#if X86_JIT

/* [mem, mem+bytes), 16-128 KB, is the code cache: arm the entry points. 0 when
   it is on. */
int  x86_jit_init(void *mem, uint32_t bytes);
/* Drop every block and stop watching every page (a savestate was loaded, the
   guest was reset, the cache is full). */
void x86_jit_flush(void);
/* Take the entry points out of the dispatch table again. */
void x86_jit_off(void);
/* Once a frame, with the guest's instruction count: the heat of the last
   X86_JIT_FORGET of them is forgotten. */
void x86_jit_tick(uint32_t insns);

/* The host entry (Thumb bit set) of a translation of the code at linear
   `eip`, translating it if there is none; 0 if its first instruction is not
   one the translator takes. */
uint32_t x86_jit_translate(uint32_t eip);

/* 1: page has translated code in it, and its fold entry must stay invalid. So
   must page 0's and the last one's for as long as there is a translator: they are
   the ones a linear address over 2 GB, and one over 16 MB, comes to in translated
   code (xlate() in x86_jit.c). */
#define X86_JIT_LAST   0xFFFu
#define X86_JIT_WPAGES 128u
extern uint16_t *x86_jit_wpage;             /* by page mod 128; 0xFFFF free */
static inline int x86_jit_held(uint32_t page)      /* those two: not even read in place */
{
    return x86_jit_wpage && (!page || page == X86_JIT_LAST);
}
static inline int x86_jit_watched(uint32_t page)
{
    return x86_jit_held(page)
           || (x86_jit_wpage && x86_jit_wpage[page & (X86_JIT_WPAGES - 1u)] == page);
}

/* Where a watched page is, for whoever comes to it again: host = k + lin while
   `tag` is the page. By page mod 128 too; NULL: off. C fills the two in at an
   access (frame_in, watched_hit in x86_nor.c); a flush, another page in the slot
   and the pager (x86_jit_gone) take them out. `mask`: the granules of 64 bytes
   with code in them. cpu_exec.S and watch_thunk() know the layout. */
typedef struct { uint32_t tag, k; uint64_t mask; } x86_jit_wpg_t;
extern x86_jit_wpg_t *x86_jit_wpg;
/* The host address of `lin`, in a watched page that the table has; 0: ask the
   pager (x86_pager_watched). Whoever stores there calls x86_jit_wrote() first. */
static inline uint8_t *x86_jit_known(uint32_t lin)
{
    const x86_jit_wpg_t *g = x86_jit_wpg;

    if (!g)
        return 0;
    g += (lin >> 12) & (X86_JIT_WPAGES - 1u);
    return g->tag == lin >> 12 ? (uint8_t *)(uintptr_t)(g->k + lin) : 0;
}

/* [lin, lin+n) is about to be written by anybody but a translated block. */
void x86_jit_wrote(uint32_t lin, uint32_t n);
/* The pager has taken the entry of `page`, a watched one, out of the table. */
void x86_jit_gone(uint32_t page);

/* --- counters, from the probe --- */
extern volatile uint32_t x86_jit_on;            /* 1 = armed                 */
extern volatile uint32_t x86_jit_blocks;        /* translated since the flush */
extern volatile uint32_t x86_jit_bytes;         /* host bytes in use         */
extern volatile uint32_t x86_jit_total;         /* translations ever made    */
extern volatile uint32_t x86_jit_heat;          /* 1, 2, 4: times HOT_WRAP    */
extern volatile uint32_t x86_jit_flushes;       /* cache full                */
extern volatile uint32_t x86_jit_drops;         /* blocks lost to a store    */
extern volatile uint32_t x86_jit_slow_n;        /* accesses served in C      */
extern volatile uint32_t x86_jit_slow_k[8];     /* of them: aperture load, store; watched
                                                   page load, store; flash load, store;
                                                   not resident; two granules          */
extern volatile uint32_t x86_jit_slow_lin;      /* where the last one was    */
extern volatile uint32_t x86_jit_stops[8];      /* why blocks ended: see .c  */
extern volatile uint32_t x86_jit_stop_op;       /* last opcode not taken     */
extern volatile uint32_t x86_jit_rolls;         /* loops written out that became one: made */
extern volatile uint32_t x86_jit_roll_ins;      /* ...and entered            */

#else
static inline int  x86_jit_watched(uint32_t page) { (void)page; return 0; }
static inline int  x86_jit_held(uint32_t page) { (void)page; return 0; }
static inline void x86_jit_wrote(uint32_t lin, uint32_t n) { (void)lin; (void)n; }
static inline void x86_jit_flush(void) {}
#endif
#endif /* __ASSEMBLER__ */
#endif
