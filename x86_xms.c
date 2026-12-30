/* XMS 2.0. See x86_xms.h. */
#include <stdint.h>
#include <string.h>
#include "cutils.h"
#include "x86_cpu.h"
#include "x86_pager.h"       /* X86_PG_SIZE -- the granule XMS moves split on */
#include "x86_ems.h"          /* x86_ems_present() -- gates the EMMXXXX0 open */
#include "lib/FatFs/ff.h"

/* ===========================================================================
 * XMS 2.0 -- the HIMEM interface. Rationale, the storage model and the two
 * things we refuse are all in x86_xms.h; this file is the mechanism.
 *
 * A file of its own since 2026-11-25: it is an OPTIONAL MODULE (x86_modules.h),
 * its code at the tail of the core image and handed to the guest when the .cfg
 * says `[dos] xms = false`. The variables stay in the core's .bss.
 * ===========================================================================
 */
#include "x86_xms.h"
#define SEG(x)          ((uint32_t)(x) << 4)

volatile uint32_t x86_xms_total_kb;
volatile uint32_t x86_xms_used_kb;
volatile uint32_t x86_xms_handles_used;
volatile uint32_t x86_xms_detects;
volatile uint32_t x86_xms_entry_reqs;
volatile uint32_t x86_xms_calls;
volatile uint32_t x86_xms_moves;
volatile uint32_t x86_xms_move_up;
volatile uint32_t x86_xms_move_down;
volatile uint32_t x86_xms_move_xx;
volatile uint32_t x86_xms_io_errors;
volatile uint32_t x86_xms_guest_errors;
volatile uint32_t x86_xms_last_err;
volatile uint32_t x86_xms_unhandled;

/* Error codes, spelled out because the numbers are the interface. */
#define XMSE_NOFUNC     0x80u   /* function not implemented                 */
#define XMSE_NOHMA      0x90u   /* the HMA does not exist                   */
#define XMSE_NOTALLOC   0x93u   /* HMA not allocated                        */
#define XMSE_NOMEM      0xA0u   /* all extended memory is allocated         */
#define XMSE_NOHANDLE   0xA1u   /* all handles are in use                   */
#define XMSE_BADHANDLE  0xA2u
#define XMSE_BADSRCH    0xA3u
#define XMSE_BADSRCO    0xA4u
#define XMSE_BADDSTH    0xA5u
#define XMSE_BADDSTO    0xA6u
#define XMSE_BADLEN     0xA7u
#define XMSE_OVERLAP    0xA8u
#define XMSE_PARITY     0xA9u   /* what a driver returns for a store failure */
#define XMSE_NOTLOCKED  0xAAu
#define XMSE_LOCKED     0xABu
#define XMSE_LOCKFAIL   0xADu

typedef struct {
    uint8_t  used;
    uint8_t  locks;
    uint32_t kb_off;            /* offset into the store, in KB  */
    uint32_t kb;                /* size, in KB                   */
} xms_handle_t;

static xms_handle_t xms_h[X86_XMS_HANDLES];
static x86_xms_open_fn  xms_open;
static x86_xms_close_fn xms_close;
static x86_xms_rd_fn    xms_rd;
static x86_xms_wr_fn    xms_wr;
static uint32_t         xms_kb;         /* the whole store, in KB */
static uint32_t         xms_a20_local;  /* AH=05h/06h nesting count */
#define XMS_LINEAR_BASE  (8u * 1024u * 1024u)

/* The ONLY buffer this interface owns, and it is 32 bytes because the two
   paths that need one are rare: an XMS->XMS move and the copy inside a growing
   AH=0Fh. (256 until 2026-10-30: the 224 B went to the SB direct DAC, the
   locked-move check and the dos386cfg/ path, which was the difference between
   157 and 158 guest frames.) Guest<->XMS moves need no buffer at all -- x86_guest_ptr() hands out
   a host pointer for one page-run and the store reads or writes straight
   through it, so the common path is zero-copy. */
#define XMS_CHUNK 32u
static uint8_t xms_buf[XMS_CHUNK];

void x86_xms_set_backing(x86_xms_open_fn op, x86_xms_close_fn cl,
                         x86_xms_rd_fn rd, x86_xms_wr_fn wr, uint32_t kb)
{
    xms_open = op;
    xms_close = cl;
    xms_rd = rd;
    xms_wr = wr;
    /* No store means no memory, and we say so rather than handing out bytes we
       cannot keep. See x86_xms.h. */
    xms_kb = (rd && wr) ? kb : 0u;
    x86_xms_reset();
}

/* Paragraphs of the upper memory block handed out so far: blocks are cut from
   its bottom in order and only the LAST one can be given back. */
uint16_t x86_xms_umb_used;
extern uint16_t x86_dos_umb_head;      /* x86_dos.c: DOS took the rest (mods/umb.c) */

/* The paused move ("A MOVE THAT LETS THE MUSIC PLAY", below). */
static struct {
    uint8_t active, done, to_xms, err;
    uint32_t ssp, req;                  /* SS:SP linear, DS:SI linear         */
    uint32_t lin, off, left, len;
} xms_p;

/* The first block: the sixteen pages become the pager's, and their fold entries
   go from the filler to a demand fault. mods/umb.c calls it too. */
__attribute__((noinline)) void x86_xms_umb_map(void)
{
    if (x86_xms_umb_used)
        return;
    x86_pager_own_aux(X86_UMB_FIRST_PAGE, X86_UMB_PAGES);
    for (uint32_t i = 0; i < X86_UMB_PAGES; i++)
        x86_pager_refold(X86_UMB_FIRST_PAGE + i);
}

void x86_xms_reset(void)
{
    for (unsigned i = 0; i < X86_XMS_HANDLES; i++)
        if (xms_h[i].used && xms_h[i].locks)
            x86_pager_own_aux((XMS_LINEAR_BASE + (xms_h[i].kb_off << 10))
                                  >> X86_PG_SHIFT, 0);
    for (unsigned i = 0; i < X86_XMS_HANDLES; i++) {
        xms_h[i].used = 0;
        xms_h[i].locks = 0;
        xms_h[i].kb_off = 0;
        xms_h[i].kb = 0;
    }
    xms_a20_local = 0;
    x86_xms_umb_used = 0;
    xms_p.active = 0;
    x86_xms_total_kb = xms_kb;
    x86_xms_used_kb = 0;
    x86_xms_handles_used = 0;
}

/* ---- the allocator -------------------------------------------------------
 * KB units throughout, because the interface is in KB and any other unit needs
 * a rounding rule that AH=08h and AH=0Eh would then have to agree on. First
 * fit over the live blocks: sixteen handles, so walking them is cheaper than
 * any structure that would keep them sorted.
 */
#define XMS_NO_OFF 0xFFFFFFFFu

static uint32_t xms_find_gap(uint32_t kb)
{
    uint32_t cand = 0;
    for (;;) {
        if (cand > xms_kb || xms_kb - cand < kb)
            return XMS_NO_OFF;
        uint32_t bump = 0;
        for (unsigned i = 0; i < X86_XMS_HANDLES; i++) {
            if (!xms_h[i].used)
                continue;
            uint32_t s = xms_h[i].kb_off, e = s + xms_h[i].kb;
            if (cand < e && s < cand + kb) {
                if (e > bump)
                    bump = e;
            }
        }
        if (!bump)
            return cand;
        cand = bump;
    }
}

/* The largest block AH=08h may promise. Not "total free" -- a guest that asks
   for the total and gets a fragmented refusal is the failure mode AX and DX
   are two separate registers to prevent. */
static uint32_t xms_largest_free(void)
{
    uint32_t best = 0;
    /* Every gap starts either at 0 or at the end of some live block. */
    for (unsigned i = 0; i <= X86_XMS_HANDLES; i++) {
        uint32_t start = 0;
        if (i < X86_XMS_HANDLES) {
            if (!xms_h[i].used)
                continue;
            start = xms_h[i].kb_off + xms_h[i].kb;
        }
        if (start >= xms_kb)
            continue;
        uint32_t end = xms_kb;
        for (unsigned j = 0; j < X86_XMS_HANDLES; j++) {
            if (!xms_h[j].used)
                continue;
            uint32_t s = xms_h[j].kb_off;
            if (s >= start && s < end)
                end = s;
        }
        if (end - start > best)
            best = end - start;
    }
    return best;
}

static uint32_t xms_free_kb(void)
{
    uint32_t used = 0;
    for (unsigned i = 0; i < X86_XMS_HANDLES; i++)
        if (xms_h[i].used)
            used += xms_h[i].kb;
    return xms_kb - used;
}

static void xms_account(void)
{
    uint32_t used = 0, n = 0;
    for (unsigned i = 0; i < X86_XMS_HANDLES; i++)
        if (xms_h[i].used) { used += xms_h[i].kb; n++; }
    x86_xms_used_kb = used;
    x86_xms_handles_used = n;
    x86_xms_total_kb = xms_kb;
}

static xms_handle_t *xms_get(uint16_t handle)
{
    if (handle == 0 || handle > X86_XMS_HANDLES)
        return NULL;
    xms_handle_t *h = &xms_h[handle - 1];
    return h->used ? h : NULL;
}

static void xms_alias_refresh(uint32_t first, uint32_t count)
{
    /* Locked blocks can share a 4 KB boundary page. Keep any page still
       covered by another locked handle registered when one block unlocks. */
    for (uint32_t p = first; p < first + count; p++) {
        int covered = 0;
        for (unsigned i = 0; i < X86_XMS_HANDLES; i++) {
            xms_handle_t *h = &xms_h[i];
            if (!h->used || !h->locks) continue;
            uint32_t lo = (XMS_LINEAR_BASE + (h->kb_off << 10)) >> X86_PG_SHIFT;
            uint32_t hi = (XMS_LINEAR_BASE + ((h->kb_off + h->kb) << 10)
                           + X86_PG_SIZE - 1u) >> X86_PG_SHIFT;
            if (p >= lo && p < hi) { covered = 1; break; }
        }
        if (!covered) x86_pager_own_aux(p, 0);
    }
    for (unsigned i = 0; i < X86_XMS_HANDLES; i++) {
        xms_handle_t *h = &xms_h[i];
        if (!h->used || !h->locks) continue;
        uint32_t lo = (XMS_LINEAR_BASE + (h->kb_off << 10)) >> X86_PG_SHIFT;
        uint32_t hi = (XMS_LINEAR_BASE + ((h->kb_off + h->kb) << 10)
                       + X86_PG_SIZE - 1u) >> X86_PG_SHIFT;
        x86_pager_own_aux(lo, hi - lo);
    }
}

/* ---- results -------------------------------------------------------------
 * AX=1/BL=0 for success, AX=0/BL=code for failure. There is NO CF here: the
 * control function is entered by CALL FAR, so there is no FLAGS word on the
 * stack to edit (x86_xms.h). Touching one would corrupt the caller's stack.
 */
static void xms_bl_set(uint8_t v)
{
    cpu_state_ptr->regs[3] = (cpu_state_ptr->regs[3] & 0xFFFFFF00u) | v;
}
static void xms_bh_set(uint8_t v)
{
    cpu_state_ptr->regs[3] = (cpu_state_ptr->regs[3] & 0xFFFF00FFu)
                             | ((uint32_t)v << 8);
}
static int xms_ok(void)   { x86_set_ax(1); xms_bl_set(0); return 1; }
static int xms_err(uint8_t code)
{
    x86_set_ax(0);
    xms_bl_set(code);
    x86_xms_last_err = code;
    return 1;
}

/* ---- the store -----------------------------------------------------------
 * One open per OPERATION, not per page-run: the pagefile is open-per-call and
 * ~25 ms of that is the open (docs/12 §1a), so bracketing the whole move is
 * the difference between one open and twenty-six for a 102 KB transfer.
 */
static int xms_store_begin(int write)
{
    if (!xms_rd || !xms_wr)
        return -1;
    if (xms_open && xms_open(write) != 0) {
        x86_xms_io_errors++;
        return -1;
    }
    return 0;
}
static void xms_store_end(void)
{
    if (xms_close)
        xms_close();
}

/*
 * Move one contiguous run between the store and GUEST memory.
 *
 * PAGE-RUN AT A TIME, and that is not an optimisation, it is the granule seam
 * (CLAUDE.md, docs/10). `host = lin + k` with one k per 4 KB granule and frames
 * handed out in FAULT order, so guest page N+1 is almost never the host memory
 * after page N -- one memcpy over `x86_guest_ptr(lin, bytes)` for a range that
 * spans a boundary runs off the top of a frame into an unrelated page. That is
 * the bug shape that made the exec fallback execute the IVT. x86_guest_ptr()
 * refuses a spanning request, so this splits at every boundary itself.
 */
/*
 * IN PIECES, WITH A YIELD BETWEEN THEM (2026-11-20). One store round trip is
 * SD time -- ~21 ms per 4 KB written on the console -- and the audio DMA wants
 * its free half refilled every ~16.7 ms. WOLF3D's level load is 605 moves
 * (1,154 KB up) and lost 74-98 audio halves doing them: the music garbles on
 * GET PSYCHED. So a run is cut to XMS_IO_PIECE and xms_yield, when the host
 * registered one, runs between pieces. docs/12 1b measured that the card
 * charges the same for 512 B x 64 as for one 32 KB write, so the pieces cost
 * nothing extra.
 *
 * NO GUEST POINTER IS HELD ACROSS THE YIELD. The host's yield renders audio,
 * the Sound Blaster's DMA reads guest memory, and that can fault a page in
 * and EVICT the frame `p` pointed into. Each piece therefore resolves its own
 * x86_guest_ptr() and the yield comes after the round trip that used it.
 */
#ifndef XMS_IO_PIECE
#define XMS_IO_PIECE 1024u     /* the harness builds with 16: tests/test_xms.py */
#endif
static void (*xms_yield)(void);
void x86_xms_set_yield(void (*fn)(void)) { xms_yield = fn; }

/* The store is also what a locked block's pages are filled from at 8 MB. No
   move is made while one of its own is in a frame (xms_alias_live), but one
   with translated code in it may be out: tell the translator (x86_jit.h).
   n is under a page. */
#if X86_JIT
X86_UC_TEXT(xms_jit_wrote) static void xms_jit_wrote(uint32_t off, uint32_t n)
{
    const uint32_t a = XMS_LINEAR_BASE + off;

    if (x86_jit_watched(a >> X86_PG_SHIFT)
        || x86_jit_watched((a + n - 1u) >> X86_PG_SHIFT))
        x86_jit_wrote(a, n);
}
#else
#define xms_jit_wrote(off, n) ((void)0)
#endif

/*
 * A MOVE THAT LETS THE MUSIC PLAY (2026-12-21). The guest is stopped for the
 * whole of a move, and on the card a 27 KB one is ~65 ms: Dune II unpacks its
 * intro into XMS while the Westwood logo's melody ends, and every move held a
 * note for as long as it took (console video vs DOSBox-X: notes 0.25-0.75 s
 * long that should be 0.12). On a PC the music keeps going, because the timer
 * interrupt is taken while the copy runs. So when the host says a timer tick
 * is due (xms_pause_due) the move stops after the piece in hand, keeps where
 * it got to in xms_p, and asks for a retry: the guest stays in the entry stub
 * with IF set (hle_retry), takes its IRQ 0 there, and the re-executed call
 * picks the move up again. Only when the caller had IF set and is in real mode
 * -- a caller with interrupts off gets the whole move, as before -- and only
 * guest<->store moves (store<->store is rare and stays whole).
 *
 * The resume is recognised by the stack: same SS:SP and DS:SI as the paused
 * call. Any other XMS call that arrives meanwhile (an interrupt handler's) first
 * finishes the paused move whole, and the paused caller then gets the result
 * kept in xms_p -- XMS was never re-entrant, so a move is never interleaved
 * with another call. A savestate needs nothing: a move is idempotent, and one
 * caught half done is simply done again when the stub re-executes after a load
 * (x86_xms_pause_clear).
 */
static int (*xms_pause_due)(void);
void x86_xms_set_pause(int (*fn)(void)) { xms_pause_due = fn; }
volatile uint32_t x86_xms_pauses;       /* moves stopped for a tick           */
volatile uint32_t x86_xms_pause_finish; /* paused moves finished by another call */
volatile uint8_t x86_xms_yield_req;     /* tells the frame loop: act as on HLT  */

void x86_xms_pause_clear(void) { xms_p.active = 0; }

/* Returns 0 done, -1 failed, 1 paused with xms_p holding the rest. */
static int xms_guest_run_p(uint32_t *plin, uint32_t *poff, uint32_t *pbytes,
                           int to_xms, int may_pause)
{
    uint32_t lin = *plin, off = *poff, bytes = *pbytes;
    int rc = 0;
    while (bytes) {
        uint32_t page_off = lin & (X86_PG_SIZE - 1u);
        uint32_t run = X86_PG_SIZE - page_off;
        if (run > bytes)
            run = bytes;
        if (run > XMS_IO_PIECE)
            run = XMS_IO_PIECE;
        void *p = x86_guest_ptr(lin, run);
        if (!p) {
            x86_xms_guest_errors++;
            rc = -1;
            break;
        }
        if (to_xms)
            xms_jit_wrote(off, run);
        if ((to_xms ? xms_wr(off, p, run) : xms_rd(off, p, run)) != 0) {
            x86_xms_io_errors++;
            rc = -1;
            break;
        }
        lin += run;
        off += run;
        bytes -= run;
        if (xms_yield)
            xms_yield();                /* `p` is dead from here */
        if (bytes && may_pause && xms_pause_due && xms_pause_due()) {
            rc = 1;
            break;
        }
    }
    *plin = lin; *poff = off; *pbytes = bytes;
    return rc;
}

/* The paused move, to the end, with no pause. Sets done/err for its caller. */
static void xms_pause_finish(void)
{
    int rc = 0;
    if (xms_store_begin(1) != 0)
        rc = -1;
    else {
        rc = xms_guest_run_p(&xms_p.lin, &xms_p.off, &xms_p.left, xms_p.to_xms, 0);
        xms_store_end();
    }
    xms_p.done = 1;
    xms_p.err = rc != 0;
    x86_xms_pause_finish++;
}

static uint32_t xms_ssp(void)
{
    return cpu_state_ptr->segs[2].base + (cpu_state_ptr->regs[4] & 0xFFFFu);
}

/* A paused move's result, counted as the whole move was. */
static int xms_move_result(int err, uint32_t len, int to_xms)
{
    if (err)
        return xms_err(XMSE_PARITY);
    if (to_xms) x86_xms_move_up += len; else x86_xms_move_down += len;
    x86_xms_moves++;
    return xms_ok();
}

/* Store to store. The only path that needs the buffer, and the only one where
   overlap is possible -- the spec allows a move within one handle, so an
   overlapping one is copied backwards rather than refused. */
static int xms_store_run(uint32_t dst, uint32_t src, uint32_t bytes)
{
    int back = (dst > src && dst < src + bytes);
    uint32_t done = 0;
    while (done < bytes) {
        uint32_t run = bytes - done;
        if (run > XMS_CHUNK)
            run = XMS_CHUNK;
        uint32_t s = back ? src + bytes - done - run : src + done;
        uint32_t d = back ? dst + bytes - done - run : dst + done;
        xms_jit_wrote(d, run);
        if (xms_rd(s, xms_buf, run) != 0 || xms_wr(d, xms_buf, run) != 0) {
            x86_xms_io_errors++;
            return -1;
        }
        done += run;
    }
    return 0;
}

/* ---- AH=0Bh --------------------------------------------------------------
 * DS:SI points at the move structure.
 *
 *   +0  dd  length in BYTES, must be even
 *   +4  dw  source handle, 0 = the source is a real-mode SEG:OFF
 *   +6  dd  source offset -- into the block, or (seg << 16) | off
 *   +10 dw  destination handle
 *   +12 dd  destination offset
 */
/* A LOCKED block may be moved to and from: the lock pins its address, it does
   not forbid access (HIMEM checks no lock on AH=0Bh). Dune II locks its 100 KB
   block only to learn the linear base and then moves through it; refusing
   with 0xAB sent its copy routine on with garbage and it crashed into the IVT.
   The one case that IS unsafe is ours: the alias at 8 MB shares the store's
   pagefile slots, so if any alias page of the range sits in a frame the store
   may be stale. A real-mode guest cannot touch the alias, so in practice this
   only refuses for a protected-mode one that did. */
static int xms_alias_live(uint32_t kb_off, uint32_t off, uint32_t len)
{
    uint32_t lin = XMS_LINEAR_BASE + (kb_off << 10) + off;
    for (uint32_t p = lin >> X86_PG_SHIFT; p <= (lin + len - 1u) >> X86_PG_SHIFT; p++)
        if (x86_pager_resident(p))
            return 1;
    return 0;
}

static int xms_move(void)
{
    uint8_t st[16];
    uint32_t lin = cpu_state_ptr->segs[3].base
                   + (cpu_state_ptr->regs[6] & 0xFFFFu);

    if (xms_p.active && xms_p.ssp == xms_ssp() && xms_p.req == lin) {
        if (!xms_p.done) {
            int rc = -1;
            if (xms_store_begin(1) == 0) {
                rc = xms_guest_run_p(&xms_p.lin, &xms_p.off, &xms_p.left,
                                     xms_p.to_xms, 1);
                xms_store_end();
            }
            if (rc == 1) {
                x86_xms_pauses++;
                x86_xms_yield_req = 1;
                return 2;               /* still paused: retry in the stub */
            }
            xms_p.err = rc != 0;
        }
        xms_p.active = 0;
        return xms_move_result(xms_p.err, xms_p.len, xms_p.to_xms);
    }

    if (x86_guest_copy_out(st, lin, sizeof(st)) != sizeof(st)) {
        x86_xms_guest_errors++;
        return xms_err(XMSE_PARITY);
    }
    uint32_t len = (uint32_t)st[0] | ((uint32_t)st[1] << 8)
                 | ((uint32_t)st[2] << 16) | ((uint32_t)st[3] << 24);
    uint16_t sh  = (uint16_t)(st[4] | (st[5] << 8));
    uint32_t so  = (uint32_t)st[6] | ((uint32_t)st[7] << 8)
                 | ((uint32_t)st[8] << 16) | ((uint32_t)st[9] << 24);
    uint16_t dh  = (uint16_t)(st[10] | (st[11] << 8));
    uint32_t dof = (uint32_t)st[12] | ((uint32_t)st[13] << 8)
                 | ((uint32_t)st[14] << 16) | ((uint32_t)st[15] << 24);

    if (len & 1u)
        return xms_err(XMSE_BADLEN);
    if (len == 0)
        return xms_ok();                    /* a legal no-op */

    /* Resolve both ends. A handle end is bounds-checked against the block; a
       conventional end is a seg:off that x86_guest_ptr() validates a run at a
       time, so a bad one fails as a guest error and not as a wild write. */
    uint32_t s_lin = 0, d_lin = 0, s_off = 0, d_off = 0;
    if (sh) {
        xms_handle_t *h = xms_get(sh);
        if (!h)
            return xms_err(XMSE_BADSRCH);
        if (so > (h->kb << 10) || (h->kb << 10) - so < len)
            return xms_err(XMSE_BADSRCO);
        if (h->locks && xms_alias_live(h->kb_off, so, len))
            return xms_err(XMSE_LOCKED);
        s_off = (h->kb_off << 10) + so;
    } else {
        s_lin = ((so >> 16) << 4) + (so & 0xFFFFu);
    }
    if (dh) {
        xms_handle_t *h = xms_get(dh);
        if (!h)
            return xms_err(XMSE_BADDSTH);
        if (dof > (h->kb << 10) || (h->kb << 10) - dof < len)
            return xms_err(XMSE_BADDSTO);
        if (h->locks && xms_alias_live(h->kb_off, dof, len))
            return xms_err(XMSE_LOCKED);
        d_off = (h->kb_off << 10) + dof;
    } else {
        d_lin = ((dof >> 16) << 4) + (dof & 0xFFFFu);
    }
    if (!sh && !dh) {
        /* Both ends conventional. The spec permits it; nothing in this project
           needs it, and doing it wrong is worse than saying no. */
        x86_xms_unhandled = 0x0B;
        return xms_err(XMSE_OVERLAP);
    }

    if (xms_store_begin(1) != 0)
        return xms_err(XMSE_PARITY);
    int rc;
    if (sh && dh) {
        rc = xms_store_run(d_off, s_off, len);
        if (rc == 0) x86_xms_move_xx += len;
    } else {
        int up = dh != 0;
        uint32_t g = up ? s_lin : d_lin, o = up ? d_off : s_off, left = len;
        int pausable = (cpu_state_ptr->eflags & 0x200u)
                       && !(cpu_state_ptr->cr0 & 1u)
                       && !xms_p.active;    /* one paused move at a time */
        rc = xms_guest_run_p(&g, &o, &left, up, pausable);
        if (rc == 1) {
            xms_store_end();
            xms_p.active = 1; xms_p.done = 0; xms_p.err = 0;
            xms_p.to_xms = (uint8_t)up;
            xms_p.ssp = xms_ssp(); xms_p.req = lin;
            xms_p.lin = g; xms_p.off = o; xms_p.left = left; xms_p.len = len;
            x86_xms_pauses++;
            x86_xms_yield_req = 1;
            return 2;                   /* retry in the stub (hle_retry) */
        }
        if (rc == 0) { if (up) x86_xms_move_up += len; else x86_xms_move_down += len; }
    }
    xms_store_end();
    if (rc != 0)
        return xms_err(XMSE_PARITY);
    x86_xms_moves++;
    return xms_ok();
}

/* ---- the control function ------------------------------------------------ */
int x86_xms_control(void)
{
    uint8_t func = (uint8_t)(cpu_state_ptr->regs[0] >> 8);
    uint16_t dx = (uint16_t)cpu_state_ptr->regs[2];
    uint16_t bx = (uint16_t)cpu_state_ptr->regs[3];
    x86_xms_calls++;
    if (xms_p.active && !xms_p.done
        && !(func == 0x0Bu && xms_p.ssp == xms_ssp()
             && xms_p.req == cpu_state_ptr->segs[3].base
                             + (cpu_state_ptr->regs[6] & 0xFFFFu)))
        xms_pause_finish();             /* never interleave two calls */
    switch (func) {
    case 0x00:                                  /* get version */
        /* 3.00, and the function set below IS the 3.0 set: the super-extended
           calls (88h/89h/8Eh/8Fh) are here since the DOSBox-X audit. A guest
           picks its path from this number, so it must never run ahead of
           them. */
        x86_set_ax(0x0300);                     /* 3.00: 88h/89h/8Eh/8Fh are here */
        x86_set_bx(0x0001);                     /* internal revision */
        x86_set_dx(0x0000);                     /* no HMA -- see x86_xms.h */
        return 1;

    case 0x01:                                  /* request the HMA */
    case 0x02:                                  /* release the HMA */
        return xms_err(XMSE_NOHMA);
    case 0x03:                                  /* global enable A20 */
        x86_a20_set(1);
        return xms_ok();
    case 0x04:                                  /* global disable A20 */
        if (xms_a20_local)
            return xms_err(XMSE_NOTALLOC);
        x86_a20_set(0);
        return xms_ok();
    case 0x05:                                  /* local enable A20 */
        /* Nesting, because a driver that enables locally twice and disables
           once expects the gate to still be open. One state, the machine's --
           x86_a20_set() and x86_a20_changes, the same gate the 8042 path in
           x86_io.c drives. There is no second A20 model here. */
        xms_a20_local++;
        x86_a20_set(1);
        return xms_ok();
    case 0x06:                                  /* local disable A20 */
        if (xms_a20_local)
            xms_a20_local--;
        if (!xms_a20_local)
            x86_a20_set(0);
        return xms_ok();
    case 0x07:                                  /* query A20 state */
        x86_set_ax((uint16_t)x86_a20_state);
        xms_bl_set(0);
        return 1;

    case 0x88: {                                /* query free, 32-bit (XMS 3.0) */
        uint32_t largest = xms_largest_free(), total = xms_free_kb();
        cpu_state_ptr->regs[0] = largest;       /* EAX */
        cpu_state_ptr->regs[2] = total;         /* EDX */
        cpu_state_ptr->regs[1] = XMS_LINEAR_BASE + (x86_xms_total_kb << 10) - 1u; /* ECX */
        xms_bl_set(largest ? 0 : XMSE_NOMEM);
        if (!largest)
            x86_xms_last_err = XMSE_NOMEM;
        return 1;
    }
    case 0x08: {                                /* query free extended memory */
        uint32_t largest = xms_largest_free(), total = xms_free_kb();
        x86_set_ax((uint16_t)(largest > 0xFFFFu ? 0xFFFFu : largest));
        x86_set_dx((uint16_t)(total > 0xFFFFu ? 0xFFFFu : total));
        if (largest == 0) {
            xms_bl_set(XMSE_NOMEM);
            x86_xms_last_err = XMSE_NOMEM;
        } else {
            xms_bl_set(0);
        }
        return 1;
    }

    case 0x89:                                  /* allocate, EDX KB (XMS 3.0) */
    case 0x09: {                                /* allocate */
        uint32_t want = func == 0x89 ? cpu_state_ptr->regs[2] : dx;
        if (want > 0xFFFFu)                     /* more than the store can hold */
            return xms_err(XMSE_NOMEM);
        dx = (uint16_t)want;
        unsigned i;
        for (i = 0; i < X86_XMS_HANDLES; i++)
            if (!xms_h[i].used)
                break;
        if (i == X86_XMS_HANDLES)
            return xms_err(XMSE_NOHANDLE);
        uint32_t off = xms_find_gap(dx);
        if (off == XMS_NO_OFF)
            return xms_err(XMSE_NOMEM);
        xms_h[i].used = 1;
        xms_h[i].locks = 0;
        xms_h[i].kb_off = off;
        xms_h[i].kb = dx;
        xms_account();
        xms_ok();
        x86_set_dx((uint16_t)(i + 1));
        return 1;
    }

    case 0x0A: {                                /* free */
        xms_handle_t *h = xms_get(dx);
        if (!h)
            return xms_err(XMSE_BADHANDLE);
        if (h->locks)
            return xms_err(XMSE_LOCKED);
        h->used = 0;
        h->kb = 0;
        xms_account();
        return xms_ok();
    }

    case 0x0B:
        return xms_move();

    case 0x0C:                                  /* lock a block */
        {
        xms_handle_t *h = xms_get(dx);
        if (!h)
            return xms_err(XMSE_BADHANDLE);
        if (h->locks == 255u)
            return xms_err(XMSE_LOCKFAIL);
        h->locks++;
        uint32_t linear = XMS_LINEAR_BASE + (h->kb_off << 10);
        uint32_t first = linear >> X86_PG_SHIFT;
        uint32_t last = (linear + (h->kb << 10) + X86_PG_SIZE - 1u)
                        >> X86_PG_SHIFT;
        xms_alias_refresh(first, last - first);
        x86_set_ax(1);
        xms_bl_set(0);
        x86_set_bx((uint16_t)linear);
        x86_set_dx((uint16_t)(linear >> 16));
        return 1;
        }
    case 0x0D:                                  /* unlock */
        {
        xms_handle_t *h = xms_get(dx);
        if (!h)
            return xms_err(XMSE_BADHANDLE);
        if (!h->locks)
            return xms_err(XMSE_NOTLOCKED);
        uint32_t linear = XMS_LINEAR_BASE + (h->kb_off << 10);
        uint32_t first = linear >> X86_PG_SHIFT;
        uint32_t last = (linear + (h->kb << 10) + X86_PG_SIZE - 1u)
                        >> X86_PG_SHIFT;
        h->locks--;
        xms_alias_refresh(first, last - first);
        return xms_ok();
        }

    case 0x8E:                                  /* handle information, 32-bit */
    case 0x0E: {                                /* get handle information */
        xms_handle_t *h = xms_get(dx);
        if (!h)
            return xms_err(XMSE_BADHANDLE);
        unsigned free_h = 0;
        for (unsigned i = 0; i < X86_XMS_HANDLES; i++)
            if (!xms_h[i].used)
                free_h++;
        uint32_t kb = h->kb;
        x86_set_ax(1);
        xms_bh_set(h->locks);
        if (func == 0x8E) {                     /* CX free handles, EDX size */
            x86_set_cx((uint16_t)free_h);
            cpu_state_ptr->regs[2] = kb;
            return 1;
        }
        xms_bl_set((uint8_t)free_h);
        x86_set_dx((uint16_t)kb);
        return 1;
    }

    case 0x8F:                                  /* reallocate, EBX KB (XMS 3.0) */
    case 0x0F: {                                /* reallocate */
        if (func == 0x8F) {
            if (cpu_state_ptr->regs[3] > 0xFFFFu)
                return xms_err(XMSE_NOMEM);
            bx = (uint16_t)cpu_state_ptr->regs[3];
        }
        xms_handle_t *h = xms_get(dx);
        if (!h)
            return xms_err(XMSE_BADHANDLE);
        if (h->locks)
            return xms_err(XMSE_LOCKED);
        if (bx <= h->kb) {                      /* shrink in place */
            h->kb = bx;
            xms_account();
            return xms_ok();
        }
        /* Grow. Search with this block taken out of the picture, so growing in
           place is found first; only a move costs a store-to-store copy. */
        uint32_t want = bx;
        uint32_t old_off = h->kb_off, old_kb = h->kb;
        h->used = 0;
        uint32_t off = xms_find_gap(want);
        h->used = 1;
        if (off == XMS_NO_OFF)
            return xms_err(XMSE_NOMEM);
        if (off != old_off && old_kb) {
            if (xms_store_begin(1) != 0)
                return xms_err(XMSE_PARITY);
            int rc = xms_store_run(off << 10, old_off << 10, old_kb << 10);
            xms_store_end();
            if (rc != 0)
                return xms_err(XMSE_PARITY);
        }
        h->kb_off = off;
        h->kb = want;
        xms_account();
        return xms_ok();
    }

    case 0x10: {                                /* request an upper memory block */
        uint16_t left = (uint16_t)(X86_UMB_PARAS - x86_xms_umb_used);
        if (!left) {
            x86_set_dx(0);
            return xms_err(0xB1);               /* no UMBs available */
        }
        if (dx > left || dx == 0) {
            x86_set_dx(left);
            return xms_err(0xB0);               /* only a smaller one */
        }
        x86_xms_umb_map();
        x86_set_bx((uint16_t)(X86_UMB_SEG + x86_xms_umb_used));
        x86_set_dx(dx);
        x86_xms_umb_used = (uint16_t)(x86_xms_umb_used + dx);
        x86_set_ax(1);
        return 1;
    }
    case 0x11:                                  /* release an upper memory block */
        if (x86_xms_umb_used && dx >= X86_UMB_SEG &&
            dx < X86_UMB_SEG + x86_xms_umb_used) {
            /* The memory stays mapped; what DOS has linked stays DOS's. */
            if (dx == X86_UMB_SEG && !x86_dos_umb_head)
                x86_xms_umb_used = 0;
            x86_set_ax(1);
            return 1;
        }
        return xms_err(0xB2);                   /* not a UMB segment */

    default:
        /* Loud, like every other unimplemented service in this tree. */
        x86_xms_unhandled = func;
        return xms_err(XMSE_NOFUNC);
    }
}

/* ---- INT 2Fh -------------------------------------------------------------
 * ONLY AX=4300h and AX=4310h. Every other multiplex subfunction returns with
 * the guest's registers exactly as they arrived, which is what the bare IRET
 * this replaces did and what "no handler" is defined to look like.
 */
int x86_xms_int2f(void)
{
    uint16_t ax = (uint16_t)cpu_state_ptr->regs[0];

    if (ax == 0x4300) {
        /* AL=80h is the whole detection protocol. With no store we are NOT
           present -- advertising a driver with nothing behind it is worse than
           being absent, because the guest then stops looking elsewhere. */
        if (!xms_kb)
            return 1;
        x86_set_al(0x80);
        x86_xms_detects++;
        return 1;
    }
    if (ax == 0x4310) {
        if (!xms_kb)
            return 1;
        cpu_state_ptr->segs[0].sel  = X86_XMS_ENTRY_SEG;   /* ES */
        cpu_state_ptr->segs[0].base = SEG(X86_XMS_ENTRY_SEG);
        x86_set_bx(X86_XMS_ENTRY_OFF);
        x86_xms_entry_reqs++;
        return 1;
    }
    return 1;
}
