/*
 * Demand paging over the fold table. The design, the tiers and the
 * compare-at-eviction dirty rule are in x86_pager.h; this file is the
 * mechanism.
 *
 * Nothing here runs on the fast path. Every entry point is reached from a
 * trap the interpreter was already taking for an unmapped page, or from the
 * host side, so the cost of the whole subsystem to a resident access is zero
 * instructions -- which is the property that has to be preserved and is why
 * not one byte of assembly changes.
 */
#include <stdint.h>
#include <string.h>

#include "cutils.h"
#include "x86_pager.h"
#include "x86_arena.h"
#include "x86_cpu.h"
#include "x86_modules.h"
#include "x86_ems.h"

#ifndef X86_HMA_NEGCTL
#define X86_HMA_NEGCTL 0        /* see the Makefile; 0 ships */
#endif

volatile uint32_t x86_pg_frames_total = 0;
volatile uint32_t x86_pg_frames_free  = 0;
volatile uint32_t x86_pg_resident     = 0;
volatile uint32_t x86_pg_faults_r     = 0;
volatile uint32_t x86_pg_faults_w     = 0;
volatile uint32_t x86_pg_faults_host  = 0;
volatile uint32_t x86_pg_fill_zero    = 0;
volatile uint32_t x86_pg_fill_nor     = 0;
volatile uint32_t x86_pg_fill_file    = 0;
volatile uint32_t x86_pg_evictions    = 0;
volatile uint32_t x86_pg_drop_clean   = 0;
volatile uint32_t x86_pg_drop_same    = 0;  /* FILE page, unchanged: no rewrite */
volatile uint32_t x86_pg_wb_zero      = 0;
volatile uint32_t x86_pg_wb_file      = 0;
volatile uint32_t x86_pg_wb_bytes     = 0;
volatile uint32_t x86_pg_wb_opens     = 0;
volatile uint32_t x86_pg_wb_us_worst  = 0;
/* TOTAL time in writeback. _worst says whether the cost is a tail; only a
   total can be divided into a frame budget, and attribution needed one. */
volatile uint32_t x86_pg_wb_us_total  = 0;
volatile uint32_t x86_pg_io_errors    = 0;
volatile uint32_t x86_pg_exhausted    = 0;
volatile uint32_t x86_pg_unmapped     = 0;
volatile uint32_t x86_pg_donated      = 0;
volatile uint32_t x86_pg_donate_bytes = 0;
volatile uint32_t x86_pg_donate_refused = 0;
volatile uint32_t x86_pg_reclaim_busy = 0;
/* ---- the donation POLICY's own state, all host-readable ------------------ */
volatile uint32_t x86_pg_resident_peak  = 0;
volatile uint32_t x86_pg_reserve_eff    = 0;
volatile uint32_t x86_pg_shrink_signals = 0;
volatile uint32_t x86_pg_grow_signals   = 0;
volatile uint32_t x86_pg_policy_ratchet = 0;
#ifndef X86_PG_PROF
#define X86_PG_PROF 0
#endif
#if X86_PG_PROF
/* DEBUG: DWT cycles (>>6) spent in the fault path and its parts. */
#define PGP_NOW() (*(volatile uint32_t *)0xE0001004u)
volatile uint32_t x86_pgp_fault, x86_pgp_evict, x86_pgp_fill, x86_pgp_hash, x86_pgp_n;
#define PGP_T0(v) uint32_t v = PGP_NOW()
#define PGP_ADD(acc, v) ((acc) += (PGP_NOW() - (v)) >> 6)
#else
#define PGP_T0(v) do { } while (0)
#define PGP_ADD(acc, v) do { } while (0)
#endif

/* ---- per-page state ------------------------------------------------------
 *
 * Three arrays indexed by guest page number, 8 KB of DTCM for the whole 8 MB
 * space. Deliberately NOT packed into the fold entry: the fold is read on
 * every guest memory access and the one-add translation is what it buys, so
 * anything the fast path does not need stays out of it.
 */
#define PG_RESIDENT   0x01u
#define PG_TIER_MASK  0x06u
#define PG_TIER_ZERO  0x00u
#define PG_TIER_NOR   0x02u
#define PG_TIER_FILE  0x04u

/* The block is supplied by the caller, and it belongs in DTCM. It is read on
 * every fault and written on every hotness bump, and DTCM is the 0-wait-state
 * memory this project pins its hot state to. It is not declared here because a
 * retro-go core cannot place static .bss in DTCM -- that pool is handed out at
 * runtime through mem_ctl() -- and 8 KB of ordinary .bss overflowed RAM_EMU in
 * the tier-1 harness by 176 bytes, which is exactly the silent-overrun shape
 * this project keeps getting bitten by. */
static uint8_t  *pg_flags;
static uint8_t  *pg_hot;
static uint8_t  *pg_frame;
static uint8_t  *frame_hash;    /* 4 B per frame, see file_hash() */
/* IN THE TABLE BLOCK (DTCM in the core), not in .bss: the two were 1,024 B
   of RAM_EMU, which is guest frames -- the lazy 0Dh shadow had just cost the
   157th -- while DTCM had five kilobytes to spare. Set by
   x86_pager_set_tables(); nothing indexes them before frame_count is set. */
static uint16_t *frame_page;                /* which guest page holds it */
static uint16_t *free_list;

/* Once, from app_init_once() before mods_claim(): the ONCE section, given to
   the guest with the rest of start-up (x86_modules.h). */
X86_ONCE_TEXT int x86_pager_set_tables(void *block, uint32_t bytes)
{
    if (!block || bytes < X86_PG_TABLE_BYTES)
        return -1;
    uint8_t *b = (uint8_t *)block;
    pg_flags = b;
    pg_hot   = b + X86_PG_PAGES;
    pg_frame = b + 2u * X86_PG_PAGES;
    frame_hash = b + 3u * X86_PG_PAGES;
    {
        /* two uint16 arrays after the hashes, on a 4-byte boundary whatever
           the block's own alignment (X86_PG_TABLE_BYTES carries the slack) */
        uintptr_t w = ((uintptr_t)(b + 3u * X86_PG_PAGES + 4u * X86_PG_MAX_FRAMES)
                       + 3u) & ~(uintptr_t)3u;
        frame_page = (uint16_t *)w;
        free_list  = frame_page + X86_PG_MAX_FRAMES;
    }
    x86_pager_reset();
    return 0;
}

#define NO_FRAME 0xFFFFu
#define PG_NO_FRAME 0xFFu

/*
 * WORKING-SET SAMPLER (X86_PG_WSS=1, diagnostic, OFF in every shipping build).
 *
 * x86_pg_resident_peak counts every page EVER made resident, and that is what
 * the donation policy reserves -- so a page touched once while a title
 * unpacked itself costs the EGA card as much as one touched every frame. This
 * measures the other number: how many resident pages the guest actually
 * TOUCHES in a window. Each sample counts the pages marked accessed since the
 * last one, then unmaps every resident, unpinned page (the frame stays theirs)
 * so the next touch takes the cheap reinstall fault below and marks it again.
 * An access bit made out of minor faults; the cost is one reinstall per live
 * page per window. Called at a frame boundary, after the seam flush.
 */
#ifndef X86_PG_WSS
#define X86_PG_WSS 1
#endif
/* Evictions in one window above which the working set is said NOT to fit,
   whatever the sampler counted: the guest is paying SD writes for pages it is
   still using. Cold pages going out once is the point of the policy; this is
   the line between that and thrash. */
#if X86_PG_WSS
#define PG_ACCESSED 0x08u
volatile uint32_t x86_pg_wss_last = 0;      /* pages touched in the last window */
volatile uint32_t x86_pg_wss_max = 0;
volatile uint32_t x86_pg_wss_min = 0xFFFFFFFFu;
volatile uint32_t x86_pg_wss_samples = 0;
volatile uint32_t x86_pg_wss_resident = 0;  /* resident at that sample          */
volatile uint32_t x86_pg_ws_est = 0;        /* what the policy reserves for     */
volatile uint32_t x86_pg_ws_ev_window = 0;  /* evictions in the last window     */
static uint32_t ws_prev, ws_ev_mark, ws_ev_prev;
#endif

/* ---- frames --------------------------------------------------------------
 *
 * A frame is one 4 KB page of AXI. They come from up to four extents, because
 * the AXI this part can offer is not one block: RAM_EMU past the core's BSS
 * and whatever the LCD bonus pool has left are disjoint.
 */
#define MAX_FRAMES X86_PG_MAX_FRAMES
#define MAX_EXTENTS 8u   /* 4 + the lent framebuffer and its split (src/main.c single_fb) + the arena loan + the AHB block */

typedef struct { uint8_t *base; uint32_t first, count; } extent_t;
static extent_t extents[MAX_EXTENTS];
static uint32_t extent_count;

/* frame_page[] and free_list[] are in the table block: see their declaration. */
static uint32_t frame_count;
static uint32_t free_count;

/* The NOR snapshot, mirrored from x86_nor.c so a fill can read it. */
static const uint8_t *nor_base;
static uint32_t nor_pages;
static uint32_t nor_first;

static x86_pg_read_fn  backing_read;
static x86_pg_write_fn backing_write;

static uint32_t own_first, own_count;
/* The extra windows; see x86_pager.h. Two of them: EMS at linear 4 MB and the
   HMA at 1 MB, which comes and goes with the A20 gate. */
#define AUX_WINDOWS 20
static struct { uint32_t first, count; } aux_win[AUX_WINDOWS];

/* The clock hand. One index, not a list: see the policy note in x86_pager.h. */
static uint32_t victim_hand;
static uint32_t evict_hashed;   /* frame + 1 whose hash clean_redirect() matched a moment ago; 0 none */
static uint32_t price_top;      /* evict_by_price(): no page is over it until the next look; 0 not known */

/* The extent currently lent to the arena, so it can be taken back exactly. */
volatile uint32_t x86_pg_lent, x86_pg_lend_pinned;
#define LEND_SLOTS 4u
static uint8_t  *lend_base[LEND_SLOTS];
static uint32_t  lend_first[LEND_SLOTS], lend_count[LEND_SLOTS];
static uint8_t   lend_out[LEND_SLOTS];
static uint8_t *donated_base;
static uint32_t donated_frames;
static uint32_t donated_lo;      /* its first frame index, kept for the return */
static uint32_t donate_reserve = X86_PG_DONATE_RESERVE;
static uint32_t donate_cap;         /* x86_pager_set_donate_cap(); 0 = none */
#if X86_PG_WSS
static uint32_t loan_judged;        /* sampler window from which the loan counts */
#endif
static uint32_t pol_floor;          /* defined with the policy, below */

#define DWT_CYCCNT (*(volatile uint32_t *)0xE0001004)

static uint8_t *frame_addr(uint32_t f)
{
    for (uint32_t e = 0; e < extent_count; e++) {
        if (f >= extents[e].first && f < extents[e].first + extents[e].count)
            return extents[e].base + (f - extents[e].first) * X86_PG_STRIDE;
    }
    return NULL;
}

static uint16_t direct_rev[256];     /* DIRECT PAGES, below */
void x86_pager_reset(void)
{
    memset(direct_rev, 0xFF, sizeof(direct_rev));
    if (pg_flags) {
        memset(pg_flags, 0, X86_PG_PAGES);
        memset(pg_hot, 0, X86_PG_PAGES);
        for (uint32_t i = 0; i < X86_PG_PAGES; i++)
            pg_frame[i] = PG_NO_FRAME;
    }
    memset(extents, 0, sizeof(extents));
    extent_count = frame_count = free_count = 0;
    price_top = 0;
#if X86_PG_WSS
    /* The sampler's history belongs to the guest that made it: left standing,
       the next title's reserve was the LAST title's working set until two of
       its own windows had been seen. */
    ws_prev = ws_ev_mark = ws_ev_prev = 0;
    x86_pg_wss_samples = x86_pg_ws_est = x86_pg_ws_ev_window = 0;
#endif
    own_first = own_count = 0;
    memset(aux_win, 0, sizeof(aux_win));
    victim_hand = 0;
    donated_base = NULL;
    donated_frames = donated_lo = 0;
    /* A lend's frame indices belonged to the pool that was just cleared. */
    memset(lend_count, 0, sizeof(lend_count));
    memset(lend_out, 0, sizeof(lend_out));
    x86_pg_frames_total = x86_pg_frames_free = x86_pg_resident = 0;
    x86_pg_donated = x86_pg_donate_bytes = 0;
    x86_pager_policy_reset();
}

/* `align` is the boundary the first frame is rounded up to: 8 bytes for the
   pool, for the module slot (x86_mod.c), whose two frames have to fill its
   8,208 bytes exactly or the slot would cost the guest a frame, and for the AHB
   block, which a heap handed out. */
static int add_frames_aligned(void *base, uint32_t bytes, uint32_t align)
{
    if (!base || extent_count >= MAX_EXTENTS)
        return -1;
    uint32_t start = ((uint32_t)(uintptr_t)base + align - 1u) & ~(align - 1u);
    uint32_t end = (uint32_t)(uintptr_t)base + bytes;
    if (end <= start)
        return -1;
    /* STRIDE, not SIZE. Each frame owns X86_PG_SLACK bytes past its top so a
       straddling guest access has somewhere to land that belongs to nobody --
       see the seam block in x86_pager.h. A pool sized in whole pages therefore
       yields one fewer frame than it used to, which is why every caller was
       moved to X86_PG_POOL_BYTES() rather than left to lose a frame silently. */
    uint32_t n = (end - start) / X86_PG_STRIDE;
    if (frame_count + n > MAX_FRAMES)
        n = MAX_FRAMES - frame_count;
    if (!n)
        return -1;

    extents[extent_count].base  = (uint8_t *)(uintptr_t)start;
    extents[extent_count].first = frame_count;
    extents[extent_count].count = n;
    extent_count++;

    for (uint32_t i = 0; i < n; i++) {
        uint32_t f = frame_count + i;
        frame_page[f] = NO_FRAME;
        free_list[free_count++] = (uint16_t)f;
    }
    frame_count += n;

    x86_pg_frames_total = frame_count;
    x86_pg_frames_free  = free_count;
    return 0;
}

int x86_pager_add_frames(void *base, uint32_t bytes)
{
    return add_frames_aligned(base, bytes, 8u);
}

void x86_pager_set_backing(x86_pg_read_fn rd, x86_pg_write_fn wr)
{
    backing_read = rd;
    backing_write = wr;
}

void x86_pager_own(uint32_t first_page, uint32_t count)
{
    own_first = first_page;
    own_count = count;
}

/* Is `page` in a frame right now? For XMS: a move through a LOCKED block goes
   to the pagefile slots its alias shares, which is only coherent while no
   alias page is resident (and possibly dirty) in a frame. */
int x86_pager_resident(uint32_t page)
{
    return page < X86_PG_PAGES && pg_frame && pg_frame[page] != PG_NO_FRAME;
}

void x86_pager_own_aux(uint32_t first_page, uint32_t count)
{
    if (!count) {
        x86_pager_direct_drop_all();     /* a window is going away: rare */
        if (!first_page) {
            memset(aux_win, 0, sizeof(aux_win));   /* drop them all */
            return;
        }
        for (uint32_t i = 0; i < AUX_WINDOWS; i++)
            if (aux_win[i].count && aux_win[i].first == first_page)
                aux_win[i].count = 0;
        return;
    }
    for (uint32_t i = 0; i < AUX_WINDOWS; i++)
        if (aux_win[i].count && aux_win[i].first == first_page) {
            aux_win[i].count = count;              /* re-register, not a dup */
            return;
        }
    for (uint32_t i = 0; i < AUX_WINDOWS; i++)
        if (!aux_win[i].count) {
            aux_win[i].first = first_page;
            aux_win[i].count = count;
            return;
        }
    /* Out of windows. Silently dropping one would make a whole region of guest
       memory un-ownable with no counter to say so, so this refuses the NEW
       window and leaves the established ones alone -- the failure then shows
       up as x86_pg_unmapped on the region that was just asked for. */
}

void x86_pager_set_nor(const void *base, uint32_t bytes, uint32_t first_page)
{
    nor_base  = (const uint8_t *)base;
    nor_pages = bytes >> X86_PG_SHIFT;
    nor_first = first_page;
    /* Every page the snapshot covers is NOR tier from here on. Its fold entry
       is x86_nor.c's business; what this records is where a fill comes from
       once the page is pulled into AXI. */
    if (!pg_flags)
        return;
    for (uint32_t i = 0; i < nor_pages; i++) {
        uint32_t p = first_page + i;
        if (p < X86_PG_PAGES && !(pg_flags[p] & PG_RESIDENT))
            pg_flags[p] = (uint8_t)((pg_flags[p] & ~PG_TIER_MASK) | PG_TIER_NOR);
    }
}

static int owns(uint32_t page)
{
    if (!pg_flags || page >= X86_PG_PAGES)
        return 0;
    if (own_count && page >= own_first && page < own_first + own_count)
        return 1;
    for (uint32_t i = 0; i < AUX_WINDOWS; i++)
        if (aux_win[i].count && page >= aux_win[i].first
            && page < aux_win[i].first + aux_win[i].count)
            return 1;
    return 0;
}

/*
 * IS THIS FOLD ENTRY THE WRAP'S RATHER THAN OURS?
 *
 * While A20 is masked the sixteen entries at 1 MB hold the ALIAS onto low
 * memory, and that is the guest-visible truth for those addresses. A page of
 * the HMA may still be RESIDENT from an earlier open window -- its frame holds
 * the guest's HMA data and must survive the toggle -- but its fold entry is
 * not the pager's to write while the gate is shut. Without this, evicting such
 * a page writes FOLD_INVALID over a live alias and the real-mode wrap stops
 * working at one address in sixteen, silently.
 */
static int fold_is_wrapped(uint32_t page)
{
#if X86_HMA_NEGCTL == 1
    (void)page;
    return 0;                       /* NEGATIVE CONTROL: the wrap owns nothing */
#else
    return !x86_io.a20_open
           && page >= X86_HMA_FIRST_PAGE
           && page <  X86_HMA_FIRST_PAGE + X86_HMA_PAGES;
#endif
}

/*
 * Install a page's fold entry, and the HMA alias if the A20 gate is masked.
 *
 * The alias is why this is a function and not a store. x86_mem_wrap_1mb()
 * points the sixteen pages above 1 MB at the bottom of memory while A20 is
 * masked, so a page that faults in without fixing its alias leaves a guest
 * reaching the same memory through a wrapped address looking at FOLD_INVALID
 * -- an endless refault on a page that is already resident.
 */
#if X86_JIT
static int fold_held(uint32_t page);
#else
#define fold_held(page) 0
#endif
static void fold_install(uint32_t page, uint8_t *host)
{
    if (fold_held(page))
        return;
    if (!fold_is_wrapped(page))
        guest_page_table_ptr[page] = FOLD_K(host, page); x86_code_invalidate();
    if (page < X86_HMA_PAGES && !x86_io.a20_open) {
        uint32_t a = X86_HMA_FIRST_PAGE + page;
        if (a < FOLD_ENTRIES)
            guest_page_table_ptr[a] = FOLD_K(host, a); x86_code_invalidate();
    }
}

static void fold_clear(uint32_t page)
{
#if X86_JIT
    if (x86_jit_watched(page))
        x86_jit_gone(page);
#endif
    if (!fold_is_wrapped(page))
        guest_page_table_ptr[page] = FOLD_INVALID; x86_code_invalidate();
    if (page < X86_HMA_PAGES && !x86_io.a20_open) {
        uint32_t a = X86_HMA_FIRST_PAGE + page;
        if (a < FOLD_ENTRIES)
            guest_page_table_ptr[a] = FOLD_INVALID; x86_code_invalidate();
    }
}

#if X86_JIT
/* A page with translated code in it (x86_jit.h) is resident with its entry held
   invalid -- and its alias's -- so that every access to it traps. */
X86_UC_TEXT(fold_held) static int fold_held(uint32_t page)
{
    if (!x86_jit_watched(page))
        return 0;
    fold_clear(page);
    return 1;
}
#endif

#if X86_PG_WSS
void x86_pager_wss_sample(void)
{
    uint32_t n = 0, res = 0;
    if (!pg_flags || !guest_page_table_ptr)
        return;
    for (uint32_t page = 0; page < X86_PG_PAGES; page++) {
        if (!(pg_flags[page] & PG_RESIDENT))
            continue;
        res++;
        if (pg_flags[page] & PG_ACCESSED)
            n++;
        pg_flags[page] &= (uint8_t)~PG_ACCESSED;
        if (!x86_page_is_pinned(page))
            fold_clear(page);
    }
    x86_pg_wss_samples++;
    /* The estimate is the larger of the last two windows: one window can end
       halfway through a burst, two cannot both miss it. */
    x86_pg_ws_est = (n > ws_prev) ? n : ws_prev;
    ws_prev = n;
    ws_ev_prev = x86_pg_ws_ev_window;
    x86_pg_ws_ev_window = x86_pg_evictions - ws_ev_mark;
    ws_ev_mark = x86_pg_evictions;
    x86_pg_wss_last = n;
    x86_pg_wss_resident = res;
    if (x86_pg_wss_samples > 2) {          /* the first windows are the boot */
        if (n > x86_pg_wss_max) x86_pg_wss_max = n;
        if (n < x86_pg_wss_min) x86_pg_wss_min = n;
    }
}
#endif

void x86_pager_refold(uint32_t page)
{
    if (!guest_page_table_ptr || page >= X86_PG_PAGES)
        return;
#if X86_JIT
    /* The translator refolds any page it stops watching, one read in place in
       the flash too: that entry is direct_unmap()'s to drop. */
    if (x86_pager_is_direct(page))
        return;
#endif
    if (pg_flags && (pg_flags[page] & PG_RESIDENT)
        && pg_frame[page] < MAX_FRAMES) {
        uint8_t *host = frame_addr(pg_frame[page]);
        if (host) {
            fold_install(page, host);
            return;
        }
    }
    fold_clear(page);
}

/*
 * THE HOTNESS BYTE IS A REFERENCE HISTORY (2026-11-19), most recent window in
 * the top bit: a fault -- a real one, or the reinstall fault a page takes
 * after x86_pager_age() unmapped it -- sets bit 7, and every ageing pass
 * shifts the byte right. So "smallest byte" is "longest unreferenced", which
 * is what the victim picker wants and what a fault COUNT never was: the count
 * moved once per 5 s sampler window, a clock sweep halved it away, and a burst
 * of evictions then took pages in frame order -- on the console WOLF3D in
 * play touched 75-100 pages a window with 123 frames and still evicted two a
 * second, each a 12 ms card write, some of them pages it wanted back at once.
 */
/* And the look (below) it was last seen in, for the rule that weighs prices. */
static uint8_t frame_seen[MAX_FRAMES], look_no;
static uint8_t frame_cheap[MAX_FRAMES];     /* its bytes are in the flash */

static void hot_bump(uint32_t page)
{
    pg_hot[page] |= 0x80u;
    if (pg_flags[page] & PG_RESIDENT)
        frame_seen[pg_frame[page]] = look_no;
}

/* One ageing pass: shift every resident page's history and unmap it (the
   frame stays its own) so its next touch is seen. Same mechanism and the same
   call site rules as x86_pager_wss_sample(): a frame boundary, after the seam
   flush. The cost is one reinstall fault per live page per pass. */
static void look(uint32_t shift)
{
    if (!pg_flags || !guest_page_table_ptr)
        return;
    for (uint32_t f = 0; f < frame_count; f++) {
        uint32_t page = frame_page[f];
        if (page == NO_FRAME || page >= X86_PG_PAGES
            || !(pg_flags[page] & PG_RESIDENT))
            continue;
        pg_hot[page] >>= shift;
        if ((uint8_t)(look_no - frame_seen[f]) == 254u)
            frame_seen[f]++;                /* as old as a byte can say */
        if (!x86_page_is_pinned(page))
            fold_clear(page);
    }
    look_no++;
    price_top = 0;
}

void x86_pager_age(void)
{
    look(1);
}

/* Every frame of the loop. HALF A SECOND IS TOO LONG FOR A TITLE THAT DOES NOT
   FIT: Doom goes through its whole pool in less, every page is then "just
   used", and the victims are whatever the hand meets. While pages are being
   thrown out, look at what is in use every X86_PG_LOOK_MS instead. A look is
   ~1 % of the machine at that rate; a title that fits never takes one. */
#ifndef X86_PG_LOOK_MS
#define X86_PG_LOOK_MS 60u
#endif
void x86_pager_look(uint32_t now_ms)
{
    static uint32_t at, ev;

    if (!x86_pg_rule || now_ms - at < X86_PG_LOOK_MS)
        return;
    at = now_ms;
    if (x86_pg_evictions - ev >= 2u) {
        look(0);
        x86_pg_looks++;
    }
    ev = x86_pg_evictions;
}

void x86_pager_note_eip(uint32_t lin)
{
    uint32_t p = lin >> X86_PG_SHIFT;
    if (pg_hot && p < X86_PG_PAGES)
        hot_bump(p);
}

void x86_pager_decay(void)
{
    if (!pg_hot)
        return;
    for (uint32_t i = 0; i < X86_PG_PAGES; i++)
        pg_hot[i] >>= 1;
    look_no++;
    price_top = 0;
}

/* ---- filling a fresh frame ---------------------------------------------- */

static int fill_frame(uint32_t page, uint8_t *dst)
{
    switch (pg_flags[page] & PG_TIER_MASK) {
    case PG_TIER_NOR:
        if (nor_base && page >= nor_first && page < nor_first + nor_pages) {
            memcpy(dst, nor_base + (page - nor_first) * X86_PG_SIZE,
                   X86_PG_SIZE);
            x86_pg_fill_nor++;
            return 0;
        }
        /* The snapshot went away under us. Zero is the only safe answer, and
           it is counted as a zero fill rather than silently as a NOR one. */
        break;
    case PG_TIER_FILE:
        if (backing_read && backing_read(page, dst) == 0) {
            x86_pg_fill_file++;
            return 0;
        }
        /* A pagefile read that fails is DATA LOSS, not a slow path. It must be
           loud: the guest gets zeroes and the counter says the guest's memory
           is no longer what it wrote. */
        x86_pg_io_errors++;
        break;
    default:
        break;
    }
    memset(dst, 0, X86_PG_SIZE);
    x86_pg_fill_zero++;
    return 0;
}

static uint32_t take_free_frame(void)
{
    if (!free_count)
        return NO_FRAME;
    uint32_t f = free_list[--free_count];
    x86_pg_frames_free = free_count;
    return f;
}

/* ---- eviction ------------------------------------------------------------
 *
 * The dirty test is a COMPARISON, not a permission bit and not a guess. See
 * the header: this is the whole reason the previous project's 566 MB of
 * pagefile traffic and 98.6% wasted writes do not happen here.
 */

/*
 * A FILE PAGE THAT DID NOT CHANGE IS NOT WRITTEN AGAIN (2026-11-20).
 *
 * A FILE-tier page has no in-memory authority to compare against, so until
 * now it was dirty by definition: every eviction rewrote its 4 KB, at ~11 ms
 * on the console and up to 400, whether or not the guest had touched it.
 * WHO IT IS FOR, MEASURED ON THE CONSOLE: not WOLF3D -- every page it evicts
 * has changed, and it gains nothing. It is the DOS/4GW titles, whose 8 MB
 * live in a locked XMS block on the card and whose code and data are read
 * far more than written: 72% of DOOM's evictions and 79% of Dark Forces'
 * find the page unchanged (Dark Forces: 189 M -> 316 M instructions in the
 * same three minutes, SD time 82 -> 45 s).
 *
 * So the page's contents are hashed when it is filled FROM THE FILE, and
 * hashed again at eviction: equal means the slot still holds exactly these
 * bytes (the ring never hands out a live slot, and nothing writes a slot but
 * a writeback) and the page is dropped with no I/O. PG_FILE_SAME marks a
 * resident page whose frame_hash entry is valid; it is cleared with
 * PG_RESIDENT.
 *
 * 32 bits: a wrong "equal" needs a collision between a page's old and new
 * contents, 2^-32 per changed eviction -- at two evictions a second, one in
 * decades of continuous play. The hash lives in the table block (DTCM in the
 * core), so a savestate carries it with the flags it belongs to.
 */
#define PG_FILE_SAME 0x10u

/* ---- DIRECT PAGES: read from the flash tier in place ----------------------
 *
 * A FILE page whose bytes the flash tier holds (src/main.c, pgf_direct) need
 * not be COPIED to be read: the flash is memory. A read fault on one installs
 * a fold entry that points INTO the flash -- 0x9xxxxxxx, so every access still
 * traps, exactly as a NOR snapshot page did -- and takes NO frame. A read then
 * costs the trap and a cache line from the flash instead of a 4 KB copy, two
 * hashes and somebody else's eviction; the first store, a host-side access or
 * `x86_pg_direct_promote` reads bring the page into a frame the ordinary way.
 *
 * WHY (console, Dark Forces in level 1, 2026-12-04): 750-900 faults a second,
 * each ~58 k cycles (fill 39 k, evict 15 k, hash 7 k), and the opcode profile
 * puts 38% of the guest's cycles on the one texture read that takes them --
 * ~125 k such reads a second, so a page that is copied in serves ~150 reads
 * before it is thrown out again.
 *
 * pg_hot[] of a direct page counts its reads (a page with no frame has no
 * reference history to keep). direct_rev[] finds the page from the flash
 * address the trap hands over: direct-mapped on the flash page number, and a
 * collision simply unmaps the older page, which then faults again. */
#define PG_DIRECT 0x20u
#define DIRECT_SLOTS 256u
#define DIRECT_NONE 0xFFFFu
static uint16_t direct_rev[DIRECT_SLOTS];
static x86_pg_direct_fn backing_direct;
volatile uint32_t x86_pg_direct_on = X86_PG_DIRECT;
volatile uint32_t x86_pg_direct_promote = 255;   /* Doom 2.70-2.75 M insns/s at 255, 2.54-2.69 at 128 */
volatile uint32_t x86_pg_direct_maps, x86_pg_direct_reads, x86_pg_direct_promoted,
                  x86_pg_direct_bumped;

/* Once or twice per fault. It sat in ITCM while RAM_EMU had no room; ITCM is
   the scarcer of the two now (2026-11-21), so it is back here. */
#define PGH_ROT(h) (((h) << 15) | ((h) >> 17))
/* `copy`, a constant: copy the page to `d` too. */
static inline __attribute__((always_inline)) uint32_t page_hash(const uint32_t *w, uint32_t *d, int copy)
{
    /* FOUR LANES (2026-12-04). One murmur chain is five dependent operations
       a word: 18.8 k cycles a page on the console, twice per fill, 3.7% of
       the CPU with Doom paging 278 pages a second. A lane is (h ^ w) * odd --
       a bijection in h for a given word and in the word for a given h, so a
       page that differs in any one word differs in that lane for good -- and
       four of them run side by side on a dual-issue core. A hash from an
       older core in a savestate simply fails to match: the page is written
       back once, which is the safe direction. */
    uint32_t h0 = 0x9E3779B9u, h1 = 0x85EBCA6Bu, h2 = 0xC2B2AE35u, h3 = 0x27D4EB2Fu, h;
    PGP_T0(pt);
    for (uint32_t i = 0; i < X86_PG_SIZE / 4u; i += 4u) {
        /* The rotate (free on ARM: an operand shift) carries a difference
           DOWN. A multiply only carries up: without it two words of a lane
           that each flip their top bit cancel. */
        uint32_t w0, w1, w2, w3;
#ifdef __arm__
        /* The words in this order, whatever the compiler would like better: a
           cache line is asked for from the word that missed, and one that starts
           in the middle is two reads for the flash. */
        if (copy)
            __asm__ volatile ("ldrd %0, %1, [%4]\n\tldrd %2, %3, [%4, #8]"
                              : "=&r" (w0), "=&r" (w1), "=&r" (w2), "=&r" (w3)
                              : "r" (w + i) : "memory");
        else
#endif
            w0 = w[i], w1 = w[i + 1u], w2 = w[i + 2u], w3 = w[i + 3u];
        if (copy) {
            d[i] = w0;
            d[i + 1u] = w1;
            d[i + 2u] = w2;
            d[i + 3u] = w3;
        }
        h0 = (PGH_ROT(h0) ^ w0) * 0xCC9E2D51u;
        h1 = (PGH_ROT(h1) ^ w1) * 0x1B873593u;
        h2 = (PGH_ROT(h2) ^ w2) * 0x9E3779B1u;
        h3 = (PGH_ROT(h3) ^ w3) * 0x85EBCA77u;
    }
    h = h0 ^ ((h1 << 7) | (h1 >> 25)) ^ ((h2 << 15) | (h2 >> 17)) ^ ((h3 << 23) | (h3 >> 9));
    h ^= h >> 16; h *= 0x85EBCA6Bu;
    h ^= h >> 13; h *= 0xC2B2AE35u;
    PGP_ADD(x86_pgp_hash, pt);
    return h ^ (h >> 16);
}
__attribute__((noinline)) static uint32_t file_hash(const uint8_t *p)
{
    return page_hash((const uint32_t *)(const void *)p, NULL, 0);
}

/* A PAGE OUT OF THE FLASH, AND ITS HASH ON THE WAY. The core waits for the flash
   at every line of the copy (~290 cycles for 32 bytes) and has the time; the hash
   was one more walk through the page after it. pager_fault_inner() looks here for
   the hash of what it has just had read. */
static const void *hashed_at;
static uint32_t hashed;
void x86_pager_copy_page(void *dst, const void *src)
{
    if ((uintptr_t)dst & 3u) {                  /* an XMS move, to anywhere */
        memcpy(dst, src, X86_PG_SIZE);
        return;
    }
    hashed = page_hash((const uint32_t *)src, (uint32_t *)dst, 1);
    hashed_at = dst;
}
static uint32_t hash_get(uint32_t f)
{
    uint32_t v;
    memcpy(&v, frame_hash + 4u * f, 4);
    return v;
}
static void hash_set(uint32_t f, uint32_t v)
{
    memcpy(frame_hash + 4u * f, &v, 4);
}

/* Word-at-a-time, because a frame is 4 KB aligned and the answer is almost
   always "yes, still zero" -- which is the case that has to be cheap. */
static int page_all_zero(const uint8_t *p)
{
    const uint32_t *w = (const uint32_t *)(const void *)p;
    for (uint32_t i = 0; i < X86_PG_SIZE / 4u; i++) {
        if (w[i])
            return 0;
    }
    return 1;
}

/* The NOR snapshot page backing `page`, or NULL if the snapshot does not cover
   it (a NOR-tier page whose snapshot went away has no authority to compare
   against and must be treated as dirty). */
static const uint8_t *nor_page_of(uint32_t page)
{
    if (!nor_base || page < nor_first || page >= nor_first + nor_pages)
        return NULL;
    return nor_base + (page - nor_first) * X86_PG_SIZE;
}

static void writeback(uint32_t page, const uint8_t *host)
{
    if (!backing_write) {
        /* No pagefile at all. The bytes are GONE, and that is data loss rather
           than a slow path -- exactly the same rule fill_frame() applies to a
           failed read. The tier is left alone so a refill produces zeroes, and
           the counter is the only thing that can say the guest's memory is no
           longer what it wrote. */
        x86_pg_io_errors++;
        return;
    }
    uint32_t t0 = DWT_CYCCNT;
    int rc = backing_write(page, host);
    uint32_t dt = DWT_CYCCNT - t0;

    x86_pg_wb_opens++;
    if (rc != 0) {
        x86_pg_io_errors++;
        return;
    }
    /* Only now is FILE tier true. Marking it before the write succeeds would
       point a later fill at a slot that was never written. */
    pg_flags[page] = (uint8_t)((pg_flags[page] & ~PG_TIER_MASK) | PG_TIER_FILE);
    x86_pg_wb_file++;
    x86_pg_wb_bytes += X86_PG_SIZE;
    {
        uint32_t per_us = x86_disk_cycles_per_us;
        uint32_t us = per_us ? (dt / per_us) : 0u;
        x86_pg_wb_us_total += us;
        if (us > x86_pg_wb_us_worst)
            x86_pg_wb_us_worst = us;
    }
}

/* Take `f` away from whatever page holds it. The frame is NOT returned to the
   free list -- the caller is about to use it, and a round trip through the list
   is a window in which something else could take it. */
/*
 * Is this page byte-identical to its tier's authoritative copy?
 *
 * The exact test, shared by the eviction itself and by the VICTIM PICKER --
 * which needs it because a pool with no pagefile may only ever evict a page it
 * can drop. Two implementations of "clean" that could disagree is how a page
 * gets chosen as droppable and then written, or worse, chosen and then lost.
 */
static int page_is_clean(uint32_t page, const uint8_t *host)
{
    uint32_t tier = pg_flags[page] & PG_TIER_MASK;

    if (tier == PG_TIER_NOR) {
        const uint8_t *snap = nor_page_of(page);
        return snap && memcmp(host, snap, X86_PG_SIZE) == 0;
    }
    /* ZERO is clean while it is still zero. FILE has no in-memory authority,
       but the same scan gives its one free case away: a page the guest has
       zeroed out again reverts to ZERO tier and never reaches the card. */
    return page_all_zero(host);
}

/* Take `f` away from whatever page holds it. The frame is NOT returned to the
   free list -- the caller is about to use it, and a round trip through the list
   is a window in which something else could take it. */
static void evict_frame(uint32_t f)
{
    uint32_t page = frame_page[f];
    uint8_t *host = frame_addr(f);

    /* Unmap FIRST. Everything below reads the frame as the page's final
       contents, and an interpreter that could still reach it through the fold
       would be racing its own writeback. */
    fold_clear(page);

    if (host) {
        if ((pg_flags[page] & (PG_TIER_MASK | PG_FILE_SAME))
                == (PG_TIER_FILE | PG_FILE_SAME)
            && frame_hash && (f + 1u == evict_hashed || file_hash(host) == hash_get(f))) {
            x86_pg_drop_same++;         /* the slot already holds these bytes */
        } else if (page_is_clean(page, host)) {
            if ((pg_flags[page] & PG_TIER_MASK) == PG_TIER_FILE) {
                /* It was dirty once and is all zeroes again: back to ZERO tier,
                   and the pagefile slot it used to own is simply abandoned. */
                pg_flags[page] &= (uint8_t)~PG_TIER_MASK;
                x86_pg_wb_zero++;
            }
            x86_pg_drop_clean++;        /* reverts to its tier, no SD I/O */
        } else {
            writeback(page, host);
        }
    }

    frame_page[f]  = NO_FRAME;
    pg_frame[page] = PG_NO_FRAME;
    pg_flags[page] &= (uint8_t)~(PG_RESIDENT | PG_FILE_SAME);
    pg_hot[page] = 0;
    if (x86_pg_resident)
        x86_pg_resident--;
    x86_pg_evictions++;
}

/*
 * Choose a victim and free its frame. NO_FRAME means every resident page is
 * vetoed, which is the only remaining route to x86_pg_exhausted.
 *
 * The page with the smallest reference history (see hot_bump) that the vetoes
 * allow, so a pool in which everything is hot still makes progress instead of
 * reporting exhaustion for a page it could have had.
 */
/* CLEAN FIRST, WITHIN A WINDOW. A changed page costs a card write (9.7 ms a
   page on the console, 2026-12-02) on top of the read that brings it back; an
   unchanged one only the read. Dark Forces in play evicts ~90 pages a second
   and ~20 of them are writes -- half its SD time. So when the coldest page
   would be written, an unchanged page that has not been touched for two
   ageing pass more recently than it at most goes instead (pg_hot up to twice
   the victim's; a first build with a fixed bound of 0x20 never fired: the
   victims themselves sit above it). One hash proves it; a page whose hash no
   longer matches loses PG_FILE_SAME for good, so no page is hashed twice for
   nothing. X86_PG_CLEAN_WIN 0 turns the bias off. */
#ifndef X86_PG_CLEAN_WIN
#define X86_PG_CLEAN_WIN 1
#endif
/* How many ageing passes warmer than the victim the unchanged page may be.
   8 IS "ANY": a byte shifted by eight outranks every other byte, so the
   unchanged page goes unless the victim has not been touched at all (0) and
   the unchanged one has. The costs are that far apart -- writing a changed
   page is ~10 ms of card and it comes back from the card, an unchanged one
   is dropped and comes back from the flash tier in ~0.2 ms. Console,
   2026-12-04, Dark Forces turning in level 1: 1.97-2.12 M insns/s against
   1.74-1.80 at 1 (and 1.84-1.88 at 3); Doom 2.39-2.49 against 2.37-2.39. */
#ifndef X86_PG_CLEAN_SHIFT
#define X86_PG_CLEAN_SHIFT 8
#endif
/* THE BIAS IS FOR THE XMS ALIAS ONLY. "Any unchanged page goes" also made
   the ~150 pagefile pages of low memory the standing victim, and those are
   not cold: DOS/4GW goes through them on every real-mode call, the pager just
   cannot see a reference to a resident page. Console, 2026-12-06, boot to the
   first level: Doom 25,862 pagefile reads (39.5 s) of 152 pages ever written,
   Heretic 33,077 (52 s), Hexen 21,798 (35 s). Out of the bias they go by age
   like any other page and are read ~200 times instead.

   TRIED AND REJECTED the same day, so nobody repeats it: narrowing the bias
   further to pages the FLASH holds (card-backed XMS pages by age, or with a
   shift of 1 or 2). Doom's boot is the same to a second, but Dark Forces
   then has only its flash pages to give and they are in use: evictions in
   play 420/s -> 1,000-1,500/s, 2.4-3.0 M insns/s -> 2.0-2.5 M, the mission
   load 25.7 s of card -> 30.7-34.7 s. */
/* The first page the bias applies to. 0 -- every page, as before -- until the
   platform says where its cheap-to-refill pages start: src/main.c passes the
   XMS alias (linear 8 MB), which is its concept and not the pager's. */
volatile uint32_t x86_pg_clean_first = 0;
void x86_pager_set_clean_first(uint32_t page) { x86_pg_clean_first = page; }
volatile uint32_t x86_pg_clean_pick = 0;  /* evictions the bias redirected */
volatile uint32_t x86_pg_clean_miss = 0;  /* pages its hash found changed   */

/* Will evicting frame `f` write it? The eviction's own two tests, in its
   order. A FILE page read from the pagefile carries PG_FILE_SAME until its
   hash is checked, written or not -- most writebacks are such pages, so the
   flag alone says nothing; a page found changed loses it for good, and
   evict_frame() then skips the rehash. */
X86_UC_TEXT(frame_dirty) static int frame_dirty(uint32_t f)
{
    uint32_t p = frame_page[f];
    uint8_t *h = frame_addr(f);

    if (!h)
        return 0;
    if ((pg_flags[p] & (PG_TIER_MASK | PG_FILE_SAME))
            != (PG_TIER_FILE | PG_FILE_SAME))
        return !page_is_clean(p, h);
    if (file_hash(h) == hash_get(f))
        return 0;
    pg_flags[p] &= (uint8_t)~PG_FILE_SAME;
    x86_pg_clean_miss++;
    return 1;
}

/* The second half of evict_one(): the victim, or the coldest other unchanged
   page if the victim would be written and that page is cold enough.

   RAM_UC, with frame_dirty(): inline in evict_one() it pushed RAM_EMU past a
   page step (one pool frame). It sat in ITCM for a day, while RAM_UC had no
   room; ITCM's last bytes went to the four-page Mode Y layout (2026-12-03). */
X86_UC_TEXT(clean_redirect) static uint32_t clean_redirect(uint32_t best, uint32_t same, uint32_t same2)
{
    if (same == best)
        same = same2;
    if (same == NO_FRAME || !frame_hash
        || pg_hot[frame_page[same]] > (uint32_t)pg_hot[frame_page[best]] << X86_PG_CLEAN_SHIFT)
        return best;
    /* Whichever goes, its hash has just been checked here: evict_frame() is
       told, and does not hash the same 4 KB again (one hash in three of the
       fault path; ~500 evictions a second in Doom). */
    if (!frame_dirty(best)) {
        evict_hashed = best + 1u;
        return best;
    }
    if (frame_dirty(same))
        return best;
    evict_hashed = same + 1u;
    x86_pg_clean_pick++;
    return same;
}

/* THE FRAME THE INTERPRETER IS EXECUTING FROM is not a victim while it is.
 *
 * R10 is a host pointer into the code granule's frame, and cpu->code_k is that
 * frame's host base less the linear base the code was folded through. A trap
 * taken INSIDE an instruction runs the fault, and so this picker, before the
 * handler has fetched the rest of the instruction: 69/6B IMUL, C0/C1, F6/F7
 * TEST and 0F A4/AC read their immediate through R10 after the memory operand.
 * Handing the code frame to the faulting page gave the immediate that page's
 * bytes at the same offset, and nothing else was wrong -- the evict clears the
 * fold, so the next dispatch folds again and the following instruction is
 * right. Dark Forces, mission 1 load, 2026-12-22/23: imul eax,[eax+1Ch],0A4h
 * multiplied by 0x7D2400BF, two halves of pointers out of the sector table the
 * operand had just faulted in, and the walk stopped at a MEM_FAULT at
 * 0148:008D4158 in three loads of six with nothing attached, and five in five
 * with a probe session held open through the load.
 *
 * A match is "code_k folds the page this frame holds, or that page's A20
 * alias, onto this frame". Alignment alone is not enough: any region mapped
 * with one k across the pool (the tier-1 harness runs its programs from
 * test_ram, which holds the pool) makes some frame look page-aligned against
 * code_k, and that veto moved test_paging's victims. An EMS window is the one
 * other way to fold a frame, and its backing pages are pinned while mapped
 * (a page shown in two windows keeps its pin until neither shows it:
 * x86_ems.c, ems_shown_elsewhere). code_k
 * is never stale in the way that matters: it is rewritten at every fold, and
 * while the dispatch is folding a code page that is not resident it holds
 * FOLD_INVALID, which matches no frame. A flash-mapped code page has no frame
 * to take; an instruction staged into DTCM (x86_code_reloc) has its bytes
 * already. A false match costs one extra frame of choice and nothing else.
 *
 * X86_PG_CODE_VETO 0 is the negative control for tests/test_seam.py
 * --frame-negative and nothing else. */
#ifndef X86_PG_CODE_VETO
#define X86_PG_CODE_VETO 1
#endif
volatile uint32_t x86_pg_code_veto = 0;
volatile uint32_t x86_pg_code_veto_pages = 0;

#if X86_PG_CODE_VETO
static int frame_is_code(uint32_t f, uint32_t p)
{
    const uint8_t *h = frame_addr(f);
    if (!h || !cpu_state_ptr)
        return 0;
    const uint32_t lin = (uint32_t)(uintptr_t)h - cpu_state_ptr->code_k;
    if (lin & (X86_PG_SIZE - 1u))
        return 0;
    const uint32_t g = lin >> X86_PG_SHIFT;
    return g == p || (p < X86_HMA_PAGES && g == X86_HMA_FIRST_PAGE + p);
}
#endif

/*
 * AGE AGAINST THE PRICE OF HAVING THE PAGE BACK (2026-12-24, x86_pg_rule 1).
 *
 * A page in the flash tier comes back with a copy (~45 k cycles on the console),
 * one in the pagefile with a card read (~450 k), and one the guest has changed
 * is written before that (~980 k more). So the victim is the page that has gone
 * unused the longest FOR ITS PRICE: a changed page is kept 16 times as long as
 * a flash page, a page of the card 4 times. The rule below (evict_one) takes any
 * unchanged XMS page before any other, however busy, in the order of a history
 * that moves twice a second.
 *
 * WHY, on recordings of Doom replayed through both rules with the console's
 * prices (docs/12 §9k): standing at the start of E1M1 they are the same; in the
 * demos, which walk whole levels, page traffic falls by two thirds. ON THE CONSOLE
 * (2026-12-24, together with the frames of §9j): Dark Forces loads its first
 * mission in 84 s where v0.3.10 took 111 and walks at 2.77 frames/s for 2.37; Doom
 * without the translator is the same. Write 0 to x86_pg_rule for the old rule, live.
 *
 * THE SWEEP STOPS AT THE FIRST PAGE THAT NONE CAN BEAT (`price_top`). Between two
 * looks a price only falls -- a page is touched and is young again -- and a page
 * that has just come in is as cheap as can be, so the best of one sweep is the
 * most that the next one can find. The same victims for a sixth to a half of the
 * frames gone through (Doom's recordings, tests/pager). Not when a veto ends
 * before the look does: that page then waits for it, twice in 1,000 with the
 * translator, whose code pages nobody sees used. X86_PG_SWEEP_CHECK=1 makes a
 * whole sweep too, each time, and counts the ones that found another page.
 */
#ifndef X86_PG_RULE
#define X86_PG_RULE 1
#endif
volatile uint32_t x86_pg_rule = X86_PG_RULE;
volatile uint32_t x86_pg_w_flash = 16, x86_pg_w_card = 4;   /* a changed page: 1 */
volatile uint32_t x86_pg_looks;

#if X86_PG_SWEEP_CHECK                      /* tests/test_paging.py: see below */
volatile uint32_t x86_pg_sweep_n, x86_pg_sweep_bad, x86_pg_sweep_len[2];
static uint32_t sweep_all;
#endif
/* The page to go: the first one from the hand of those with the highest price.
   `enough`: no page has a higher one; 0: not known. */
static inline uint32_t sweep(uint32_t exclude_page, uint32_t enough, uint32_t *price, uint32_t *clean)
{
    const uint32_t w_flash = x86_pg_w_flash, w_card = x86_pg_w_card;
    uint32_t best = NO_FRAME, top = 0;

    for (uint32_t i = 0; i < frame_count; i++) {
        uint32_t f = victim_hand + i;
#if X86_PG_SWEEP_CHECK
        x86_pg_sweep_len[sweep_all]++;
#endif
        if (f >= frame_count)
            f -= frame_count;
        const uint32_t p = frame_page[f];
        if (p >= X86_PG_PAGES || p == exclude_page || !(pg_flags[p] & PG_RESIDENT))
            continue;
        const uint32_t c = (pg_flags[p] & (PG_TIER_MASK | PG_FILE_SAME))
                           == (PG_TIER_FILE | PG_FILE_SAME);
        uint32_t s = 2u * (uint8_t)(look_no - frame_seen[f]) + 1u;
        if (c)
            s *= frame_cheap[f] ? w_flash : w_card;
        if (s <= top || x86_page_is_pinned(p) || x86_livemap_holds(p))
            continue;                   /* the vetoes are evict_one()'s */
#if X86_PG_CODE_VETO
        if (frame_is_code(f, p)) {
            x86_pg_code_veto++;
            x86_pg_code_veto_pages = (exclude_page << 16) | p;
            continue;
        }
#endif
        best = f;
        top = s;
        *clean = c;
        if (enough && s >= enough)
            break;
    }
    *price = top < w_flash ? w_flash : top;
    return best;
}

static uint32_t evict_by_price(uint32_t exclude_page)
{
    uint32_t best, clean = 0;

    do {
#if X86_PG_SWEEP_CHECK
        uint32_t price, c, all;
        sweep_all = 1;
        all = sweep(exclude_page, 0, &price, &c);
        sweep_all = 0;
#endif
        best = sweep(exclude_page, price_top, &price_top, &clean);
#if X86_PG_SWEEP_CHECK
        x86_pg_sweep_n++;
        x86_pg_sweep_bad += all != best;
#endif
        if (best == NO_FRAME)
            return NO_FRAME;
        /* "Unchanged" is a flag until the hash has been checked; a page that
           did change loses it here and is weighed again as what it is. */
    } while (clean && frame_dirty(best));
    victim_hand = best + 1u;
    evict_hashed = clean ? best + 1u : 0u;
    evict_frame(best);
    evict_hashed = 0;
    return best;
}

static uint32_t evict_one(uint32_t exclude_page)
{
    uint32_t best = NO_FRAME, best_hot = 0x100u;
    /* The two coldest unchanged-looking pages: the coldest is often the
       victim itself, and then the other is the alternative. */
    uint32_t same = NO_FRAME, same_hot = 0x100u, same2 = NO_FRAME, same2_hot = 0x100u;

    if (!frame_count)
        return NO_FRAME;
    if (victim_hand >= frame_count)
        victim_hand = 0;
    if (x86_pg_rule && backing_write)
        return evict_by_price(exclude_page);

    /* ONE SWEEP FROM THE HAND FOR THE LONGEST-UNREFERENCED LEGAL PAGE. The
       hand only breaks ties, so equally cold pages still go round-robin. */
    for (uint32_t i = 0; i < frame_count && (best_hot || same2_hot); i++) {
        uint32_t f = victim_hand + i;
        if (f >= frame_count)
            f -= frame_count;

        uint32_t p = frame_page[f];
        if (p == NO_FRAME || p >= X86_PG_PAGES)
            continue;
        if (p == exclude_page || !(pg_flags[p] & PG_RESIDENT))
            continue;
        int is_same = p >= x86_pg_clean_first
                      && (pg_flags[p] & (PG_TIER_MASK | PG_FILE_SAME))
                         == (PG_TIER_FILE | PG_FILE_SAME);
        if (pg_hot[p] >= best_hot && !(is_same && pg_hot[p] < same2_hot))
            continue;
        /* The two vetoes. Pinned is display storage; the ring is a raw host
           pointer nobody will hand back. Both are in x86_arena.h. All three
           vetoes stay ABOVE the same/same2 bookkeeping below: code loaded
           above 1 MB is typically an unchanged FILE page, which the clean
           redirect would otherwise pick as `same`. */
        if (x86_page_is_pinned(p) || x86_livemap_holds(p))
            continue;
#if X86_PG_CODE_VETO
        /* And the third: the code frame (frame_is_code, above). */
        if (frame_is_code(f, p)) {
            x86_pg_code_veto++;
            x86_pg_code_veto_pages = (exclude_page << 16) | p;
            continue;
        }
#endif
        /* WITHOUT A PAGEFILE, ONLY A DROPPABLE PAGE MAY GO.
         *
         * src/main.c wires no backing store today, and evicting a modified
         * page with nowhere to put it is not a slow path -- it is silent
         * data loss. MEASURED on KEEN4 under gwemu before this check
         * existed: 38 evictions, 38 x86_pg_io_errors, 38 pages of the
         * guest's memory gone. So the picker asks the same exact question
         * the eviction would, and a pool with nothing droppable left
         * reports exhaustion -- a clean X86_EXIT_MEM_FAULT and a counter
         * rather than a guest quietly reading rubbish. */
        if (!backing_write) {
            uint8_t *h = frame_addr(f);
            if (!h || !page_is_clean(p, h))
                continue;
        }
        if (is_same && pg_hot[p] < same2_hot) {
            if (pg_hot[p] < same_hot) {
                same2 = same; same2_hot = same_hot;
                same = f; same_hot = pg_hot[p];
            } else {
                same2 = f; same2_hot = pg_hot[p];
            }
        }
        if (pg_hot[p] < best_hot) {
            best = f;
            best_hot = pg_hot[p];
        }
    }
    if (best == NO_FRAME)
        return NO_FRAME;
    if (X86_PG_CLEAN_WIN && same != NO_FRAME)
        best = clean_redirect(best, same, same2);
    victim_hand = best + 1u;
    evict_frame(best);
    evict_hashed = 0;
    return best;
}

/* ---- donating frames to the arena --------------------------------------- */

/* Whole pages inside [start, start+span): both ends rounded INWARD, which is
   exactly what x86_arena_add_region() will do to the same extent. Computing it
   the same way here is what makes "did we donate enough" answerable before
   anything moves. */
static uint32_t usable_bytes(uint32_t start, uint32_t span)
{
    uint32_t lo = (start + X86_PG_SIZE - 1u) & ~(X86_PG_SIZE - 1u);
    uint32_t hi = (start + span) & ~(X86_PG_SIZE - 1u);
    return (hi > lo) ? (hi - lo) : 0u;
}

/* Frames whose index is no longer covered by any extent are LENT OUT. They
   keep their index -- renumbering would repoint every frame in the pool -- and
   frame_addr() is the single place that knows. */
static int frame_live(uint32_t f)
{
    return frame_addr(f) != NULL;
}

X86_UC_TEXT(rebuild_free_list) static void rebuild_free_list(void)
{
    uint32_t live = 0;

    free_count = 0;
    for (uint32_t f = 0; f < frame_count; f++) {
        if (!frame_live(f))
            continue;               /* lent out: to the arena or back to its owner */
        live++;
        if (frame_page[f] == NO_FRAME)
            free_list[free_count++] = (uint16_t)f;
    }
    x86_pg_frames_free = free_count;
    x86_pg_frames_total = live;
}

/* Merge extents that are adjacent in BOTH frame index and address. A mode
   change donates and reclaims on every entry to and exit from 0Dh, and without
   this the pool would fragment into MAX_EXTENTS after four of them and then
   refuse to take its own memory back. */
static void extents_normalize(void)
{
    int again = 1;
    while (again) {
        again = 0;
        for (uint32_t a = 0; a < extent_count && !again; a++) {
            for (uint32_t b = 0; b < extent_count; b++) {
                if (a == b)
                    continue;
                if (extents[a].first + extents[a].count != extents[b].first)
                    continue;
                if (extents[a].base + extents[a].count * X86_PG_STRIDE
                    != extents[b].base)
                    continue;
                extents[a].count += extents[b].count;
                for (uint32_t i = b + 1u; i < extent_count; i++)
                    extents[i - 1u] = extents[i];
                extent_count--;
                again = 1;
                break;
            }
        }
    }
}

void x86_pager_set_donate_reserve(uint32_t frames)
{
    donate_reserve = frames;
}

/*
 * Donate one contiguous run of frames.
 *
 * The run may be ANYWHERE inside an extent, not just at its top, and that is
 * not generality for its own sake. Frames are handed out from the top of the
 * free list, so after a title has settled the resident frames are the HIGH
 * ones and the idle ones are LOW -- a donor that could only take the top would
 * have to evict a live working set to reach memory that was free all along.
 * Taking a run from the middle splits the extent in two, which costs one
 * extent slot and no renumbering.
 *
 * The run is scored by how many resident pages it would displace and the
 * cheapest wins, so a donation costs nothing at all when enough of the pool is
 * idle -- which is the case this exists for.
 */
X86_UC_TEXT(x86_pager_donate_to_arena) uint32_t x86_pager_donate_to_arena(uint32_t bytes)
{
    uint32_t best_lo = 0, best_n = 0, best_cost = 0xFFFFFFFFu, best_got = 0;
    uint32_t best_ext = 0;

    if (!bytes || !extent_count || donated_frames || extent_count >= MAX_EXTENTS)
        goto refuse;
    /*
     * NO PAGEFILE, NO DONATION. MEASURED, KEEN4, gwemu tier 2.
     *
     * With a backing store wired this is the whole point of the feature: the
     * donation placed a 245,760 B EGA card (60 KB/plane, against 8 KB/plane
     * shipped) out of 60 idle frames, x86_pg_io_errors stayed 0 and the two
     * evictions it cost were both clean drops.
     *
     * Without one it is unsafe, and not subtly: guest RAM fell to 100 frames,
     * Keen 4's working set does not fit in that, only 2 pages were ever
     * droppable, and the guest took X86_EXIT_MEM_FAULT with x86_pg_exhausted=1
     * -- loud and non-corrupting, but the title stops. No reserve fixes it,
     * because a card big enough to be worth having (the reference wants
     * 65,536/plane; nothing between 8 KB and 64 KB renders,
     * references/8086tiny/docs/video/11-ega-planar.md:299-330) costs more
     * frames than the guest can spare.
     *
     * So the mechanism ships DORMANT and becomes live the moment src/main.c
     * calls x86_pager_set_backing() with an SD pagefile. That is one call in a
     * file this does not own, and it is the only thing between here and the
     * card.
     */
    if (!backing_write)
        goto refuse;
    {
        /* The smallest run that can possibly cover `bytes` after BOTH ends are
           rounded inward. Each end can lose up to a page. */
        uint32_t n = (bytes + 2u * X86_PG_SIZE - 2u + X86_PG_STRIDE - 1u)
                     / X86_PG_STRIDE;
        uint32_t live = frame_count - donated_frames;
        /* The reserve is the POLICY's, which with the policy off is the static
           constant this used to read directly. One call, at a mode set. */
        uint32_t reserve = x86_pager_policy_reserve();
        /* A card the title's .cfg ASKED for (`[video] vga_pages`) is the
           user choosing the picture over the frames. Dark Forces' working
           set is the whole pool (reserve_eff == frames_total), so the
           measured reserve refused its pages outright and its Mode X intro
           drew four pages into one: the smear. Pinned, only the hard floor
           holds. A 16-colour card at its mode set is the same thing with a
           higher floor (X86_EGA_GUEST_FRAMES, x86_video.c). */
        const int capped = donate_cap && reserve > donate_cap;
        if (capped)
            reserve = donate_cap;
        if (!n || live < reserve || n > live - reserve)
            goto refuse;

        for (uint32_t e = 0; e < extent_count; e++) {
            if (extents[e].count < n)
                continue;
            unsigned lent = 0;          /* who lent it must get it back whole: the */
            while (lent < LEND_SLOTS && !(lend_out[lent] && extents[e].base == lend_base[lent]))
                lent++;                 /* menu its screen, a savestate its buffer */
            if (lent < LEND_SLOTS)
                continue;
            for (uint32_t lo = extents[e].first;
                 lo + n <= extents[e].first + extents[e].count; lo++) {
                uint32_t start = (uint32_t)(uintptr_t)extents[e].base
                                 + (lo - extents[e].first) * X86_PG_STRIDE;
                uint32_t got = usable_bytes(start, n * X86_PG_STRIDE);
                if (got < bytes)
                    continue;
                uint32_t cost = 0;
                int ok = 1;
                for (uint32_t f = lo; f < lo + n; f++) {
                    uint32_t p = frame_page[f];
                    if (p == NO_FRAME)
                        continue;
                    /* The two vetoes, and one more: with no pagefile an
                       eviction of a dirty page is DATA LOSS, so a pool with no
                       backing store may only donate frames that are already
                       free. src/main.c has no pagefile today, which makes this
                       the rule that actually governs on the target. */
                    if (!backing_write
                        || (p < X86_PG_PAGES
                            && (x86_page_is_pinned(p) || x86_livemap_holds(p)))) {
                        ok = 0;
                        break;
                    }
                    cost++;
                }
                if (!ok || cost >= best_cost)
                    continue;
                best_cost = cost; best_lo = lo; best_n = n;
                best_got = got; best_ext = e;
                if (!cost)
                    break;              /* free run: nothing beats it */
            }
            if (!best_cost)
                break;
        }
        if (best_cost == 0xFFFFFFFFu)
            goto refuse;

        uint8_t *base = extents[best_ext].base
                        + (best_lo - extents[best_ext].first) * X86_PG_STRIDE;
        if (x86_arena_add_region(base, best_n * X86_PG_STRIDE) != 0)
            goto refuse;

        for (uint32_t f = best_lo; f < best_lo + best_n; f++) {
            if (frame_page[f] != NO_FRAME)
                evict_frame(f);
        }

        /* Split the extent around the run. The tail becomes a new extent with
           its own base and its ORIGINAL frame indices, so frame_addr() keeps
           answering the same question for every frame that stayed. */
        extent_t *e = &extents[best_ext];
        uint32_t tail_first = best_lo + best_n;
        uint32_t tail_count = e->first + e->count - tail_first;
        e->count = best_lo - e->first;
        if (tail_count) {
            extents[extent_count].base  = base + best_n * X86_PG_STRIDE;
            extents[extent_count].first = tail_first;
            extents[extent_count].count = tail_count;
            extent_count++;
        }
        if (!e->count) {
            for (uint32_t i = best_ext + 1u; i < extent_count; i++)
                extents[i - 1u] = extents[i];
            extent_count--;
        }

        victim_hand = 0;
        donated_base = base;
        donated_frames = best_n;
        donated_lo = best_lo;
        x86_pg_donated = best_n;
        x86_pg_donate_bytes = best_got;
        rebuild_free_list();
#if X86_PG_WSS
        /* A LOAN THE CAP FORCED IS JUDGED BY WHAT COMES AFTER IT. The windows
           before it are the load that made the measured set big, and the
           evictions of this very loan are its price, not thrash: counted, a
           SHRINK took the loan back while the level was still being drawn. The
           tick waits for two windows of its own (policy_tick), and the ratchet
           starts again with them: left at the load's peak, the first SHRINK
           of the session could lend nothing back. */
        loan_judged = x86_pg_wss_samples;
        if (capped) {
            loan_judged += 2u;
            ws_ev_mark = x86_pg_evictions;
            x86_pg_policy_ratchet = 0;
        }
#endif
        return best_got;
    }
refuse:
    x86_pg_donate_refused++;
    return 0;
}

/*
 * Donate the largest run between `max_bytes` and `min_bytes`, stepping down a
 * page at a time. The EGA card is sized by what fits, so asking once for the
 * maximum and giving up would leave a smaller card unbuilt -- and putting the
 * ladder here rather than in the video path keeps the refusal counter honest:
 * one refusal for a donation that could not be made at all, not one per rung.
 */
uint32_t x86_pager_donate_upto(uint32_t max_bytes, uint32_t min_bytes)
{
    uint32_t refused = x86_pg_donate_refused;
    for (uint32_t want = max_bytes; want >= min_bytes; want -= X86_PG_SIZE) {
        uint32_t got = x86_pager_donate_to_arena(want);
        if (got) {
            x86_pg_donate_refused = refused;
            return got;
        }
        if (want < min_bytes + X86_PG_SIZE)
            break;
    }
    x86_pg_donate_refused = refused + 1u;
    return 0;
}

int x86_pager_reclaim_from_arena(void)
{
    if (!donated_frames)
        return 0;
    /* The arena rounded the extent's start UP to a page, so the base it holds
       is not the base we lent it. Round the same way rather than hand it an
       address it will not recognise. */
    uint8_t *arena_base = (uint8_t *)(uintptr_t)
        (((uint32_t)(uintptr_t)donated_base + X86_PG_SIZE - 1u)
         & ~(X86_PG_SIZE - 1u));
    if (x86_arena_drop_last_region(arena_base) != 0) {
        /* The display still holds pages in there. Refusing is the only safe
           answer and the frames stay lent -- with eviction that costs the guest
           speed, where taking them back would cost it correctness. */
        x86_pg_reclaim_busy++;
        return -1;
    }
    if (extent_count < MAX_EXTENTS) {
        extents[extent_count].base  = donated_base;
        extents[extent_count].first = donated_lo;
        extents[extent_count].count = donated_frames;
        extent_count++;
        for (uint32_t i = 0; i < donated_frames; i++)
            frame_page[donated_lo + i] = NO_FRAME;
        donated_base = NULL;
        donated_frames = 0;
        extents_normalize();
        rebuild_free_list();
    }
    x86_pg_donated = 0;
    x86_pg_donate_bytes = 0;
    return 0;
}

/* ---- the donation POLICY -------------------------------------------------
 *
 * Everything above this line is MECHANISM: donate a run, take it back. What
 * was missing is the decision, and until now that decision was a build-time
 * constant (X86_PG_DONATE_RESERVE) evaluated ONCE, at mode adoption. A
 * constant cannot serve a title whose working set varies -- KEEN4's intro
 * wants a big card and few frames, its gameplay the opposite -- so the pick
 * between "EGA" and "frames" was an artefact of when the question was asked,
 * not a property of the memory.
 *
 * The rule here, in one line: THE RESERVE IS THE MEASURED WORKING SET PLUS A
 * RUNWAY, and it only ever goes up within a session.
 *
 *   reserve = max(FLOOR, resident_peak + MARGIN, ratchet)
 *
 * x86_pg_resident_peak is measured on the fill path (free -- a compare after
 * a 4 KB copy). The ratchet records what pressure has already taught us, so a
 * working set that dips does not invite the card to grow back into it and
 * re-learn the same lesson at 433 ms a page.
 *
 * WHY A WATERMARK AND NOT "SHRINK AT THE FIRST EVICTION". An eviction is the
 * cost, not the warning: by the time x86_pg_evictions moves, the guest has
 * already paid one 4 KB pagefile write, and on silicon that is up to 433 ms
 * (x86_pg_wb_us_worst) -- a dropped frame at best. So the primary signal is
 * FREE FRAMES falling below the same MARGIN the reserve carries, which fires
 * while the pool still has runway and hands the frames back BEFORE the first
 * write. The eviction counter is kept as a BACKSTOP for the case the
 * watermark cannot see (a burst inside one tick), not as the trigger.
 *
 * WHY NOT A HYSTERESIS LOOP ON THE EVICTION RATE. It has to thrash to sample:
 * every probe upward costs real writebacks, and the loop converges by paying
 * the exact cost it exists to avoid. The peak is free to measure and is
 * strictly better information.
 *
 * NOTHING HERE IS ON A HOT PATH. x86_pager_policy_tick() is called once per
 * FRAME by the video path, and acts only at a moment the renderer tolerates.
 */
#ifndef X86_PG_POLICY
#define X86_PG_POLICY 1
#endif
/* The two negative controls, built as arms rather than argued: with the shrink
   compiled out the evictions must appear, and with the grow compiled out the
   card must stay at the arena's size. run_paging_controls.py builds both. */
#ifndef X86_PG_POLICY_NO_SHRINK
#define X86_PG_POLICY_NO_SHRINK 0
#endif
#ifndef X86_PG_POLICY_NO_GROW
#define X86_PG_POLICY_NO_GROW 0
#endif

static uint8_t  policy_on = X86_PG_POLICY;
static uint32_t pol_ev_seen;
static uint32_t pol_quiet;
/* The three numbers, runtime rather than #define, for the same reason
   x86_pager_set_donate_reserve() exists: the tier-1 harness runs an 8-frame
   pool and must state its own arithmetic instead of the shipping part's. */
static uint32_t pol_floor  = X86_PG_RESERVE_FLOOR;

void x86_pager_set_donate_cap(uint32_t frames) { donate_cap = frames; }
void x86_pager_set_donate_pinned(int on) { donate_cap = on ? pol_floor : 0u; }
static uint32_t pol_margin = X86_PG_RESERVE_MARGIN;
static uint32_t pol_quiet_n = X86_PG_POLICY_QUIET;

void x86_pager_policy_config(uint32_t floor, uint32_t margin, uint32_t quiet)
{
    pol_floor = floor;
    pol_margin = margin ? margin : 1u;
    pol_quiet_n = quiet;
}

void x86_pager_policy_enable(int on)
{
    policy_on = (uint8_t)(on && X86_PG_POLICY);
}

void x86_pager_policy_reset(void)
{
    pol_ev_seen = x86_pg_evictions;
    pol_quiet = 0;
    x86_pg_policy_ratchet = 0;
    x86_pg_resident_peak = x86_pg_resident;
    x86_pg_shrink_signals = x86_pg_grow_signals = 0;
}

/*
 * WHAT THE RESERVE IS BUILT ON. With the sampler (X86_PG_WSS, the default) it
 * is the WORKING SET: pages the guest touched in the last two windows. Without
 * it, the resident peak -- every page ever made resident, which charges a page
 * touched once at load time as much as one touched every frame, and is why a
 * Galaxy-engine title's EGA card could never stay full in play (docs/12 §5c).
 * Until two windows have been seen there is no measurement, and the honest
 * stand-in is everything resident.
 */
static uint32_t ws_basis(void)
{
#if X86_PG_WSS
    if (x86_pg_wss_samples >= 2u)
        return x86_pg_ws_est;
    return x86_pg_resident;
#else
    return x86_pg_resident_peak;
#endif
}

uint32_t x86_pager_policy_reserve(void)
{
    uint32_t r;

    if (!policy_on)
        return donate_reserve;
    r = ws_basis() + pol_margin;
    if (r < pol_floor)
        r = pol_floor;
    if (r < x86_pg_policy_ratchet)
        r = x86_pg_policy_ratchet;
    if (r > frame_count)
        r = frame_count;
    x86_pg_reserve_eff = r;
    return r;
}

/*
 * What a donation could take RIGHT NOW without breaking the reserve, in bytes.
 *
 * Two pages are held back because x86_arena_add_region() rounds BOTH ends of
 * the run inward and the caller is about to compare this against a card size:
 * an over-estimate here turns into a refit that releases a good card and
 * cannot rebuild it, which is a visible defect rather than a missed
 * optimisation.
 */
uint32_t x86_pager_policy_headroom(void)
{
    uint32_t reserve = x86_pager_policy_reserve();
    uint32_t live = frame_count - donated_frames;

    if (live <= reserve + 2u)
        return 0;
    return (live - reserve - 2u) * X86_PG_STRIDE;
}

int x86_pager_policy_tick(void)
{
    uint32_t ev, live, want;
    int pressure;

    if (!policy_on)
        return X86_PG_POLICY_HOLD;

#if X86_PG_WSS
    /* Both of the sampler's windows are still from before the loan. */
    if (donated_frames && (int32_t)(loan_judged - x86_pg_wss_samples) > 0)
        return X86_PG_POLICY_HOLD;
#endif
    ev = x86_pg_evictions;
    live = frame_count - donated_frames;
    /* The watermark first (it fires BEFORE a write), the eviction counter
       second (it fires after one, and only catches what the watermark could
       not see inside a single tick). */
#if X86_PG_WSS
    /* With a measured working set, an eviction is no longer the warning: the
       cold pages are SUPPOSED to go out (once). Pressure is the working set
       not fitting what the guest has, or the window's evictions saying it is
       paying SD writes for pages it still uses. */
    pressure = (ws_basis() + pol_margin > live)
               || (x86_pg_ws_ev_window > X86_PG_THRASH_EV);
    (void)ev;
#else
    pressure = (x86_pg_frames_free < pol_margin)
               || (ev != pol_ev_seen);
#endif
    pol_ev_seen = ev;

    if (pressure) {
        pol_quiet = 0;
        /* Learn. The set is at least this big, so never lend into it again. */
        want = ws_basis() + pol_margin;
        if (want > x86_pg_policy_ratchet)
            x86_pg_policy_ratchet = want;
        (void)x86_pager_policy_reserve();
        if (X86_PG_POLICY_NO_SHRINK || !donated_frames)
            return X86_PG_POLICY_HOLD;
        /* A SHRINK THAT CANNOT SHRINK IS ONLY A WIPE (2026-11-20). The video
           side answers SHRINK by returning the whole loan and borrowing again
           inside the reserve, and what comes back is zeroed. While the loan
           already fits the reserve that round trip lends the same frames, so
           all it did was erase the card's second piece -- and pressure is a
           STATE: the thrash arm holds for a whole sampler window, so it did
           that on every tick of it. Console, KEEN4 entering Border Village:
           600 shrink signals in one load, the card back at 65,536 offsets
           after each, and black bands wherever the game had drawn into the
           second piece in between. */
        if (frame_count - donated_frames >= x86_pg_reserve_eff)
            return X86_PG_POLICY_HOLD;
#if X86_PG_WSS
        /* AND ONLY FOR THRASH THAT LASTS (2026-11-21). A shrink costs the
           card's second piece its contents -- what cannot be evacuated reads
           back as zero and is BLACK on the panel until the game redraws it,
           which a title that only repaints what changed never does. KEEN4
           takes one at every level load (the working set peaks at ~120 of
           157 frames for a few seconds) and came up with black bands across
           the level. Leaving the loan alone there costs ~15 more evictions
           and 0.2 s of card time over the whole load, now that an eviction is
           often unwritten. So the working-set watermark alone no longer
           shrinks: it takes more than X86_PG_THRASH_EV evictions in TWO
           windows running -- ten seconds of a guest paying for pages it is
           using -- which is the case a shrink is the way out of. */
        if (!(x86_pg_ws_ev_window > X86_PG_THRASH_EV
              && ws_ev_prev > X86_PG_THRASH_EV))
            return X86_PG_POLICY_HOLD;
#endif
        x86_pg_shrink_signals++;
        return X86_PG_POLICY_SHRINK;
    }

    (void)x86_pager_policy_reserve();
    if (X86_PG_POLICY_NO_GROW)
        return X86_PG_POLICY_HOLD;
    /* Quiet for a whole second of frames before lending anything: a title
       loading a level is idle between bursts, and growing into the gap is how
       a policy manages to be wrong in both directions at once. */
    if (++pol_quiet < pol_quiet_n)
        return X86_PG_POLICY_HOLD;
    if (live <= x86_pg_reserve_eff)
        return X86_PG_POLICY_HOLD;
    /* PERMISSION, not an instruction. The caller still has to find that a
       bigger card actually fits -- a refit costs the card's contents, so it
       may not be done speculatively. */
    x86_pg_grow_signals++;
    return X86_PG_POLICY_GROW;
}

uint8_t *x86_pager_slack(uint32_t page)
{
#if X86_HMA_NEGCTL == 2
    /* NEGATIVE CONTROL: no slack over the HMA, so a straddling access inside
       it cannot be served. The seam counts the refusal and the guest gets the
       wrong high byte -- which is exactly what the shipping build must not do
       now that those sixteen pages hold real, separately-framed memory. */
    if (page >= X86_HMA_FIRST_PAGE && page < X86_HMA_FIRST_PAGE + X86_HMA_PAGES)
        return NULL;
#endif
    /* A20 MASKED: the sixteen pages at 1 MB are the alias of the bottom of
       memory, and fold_install() points them at the LOW page's frame -- so the
       slack is the low page's too. Asking for the alias page's own flags said
       "not resident" and the seam refused every straddle through the wrap.
       Measured: Rick Dangerous' loader, the walk through FF26h described in
       x86_pager_fault() below, straddled 0x102FFE, 0x106FFC and 0x10AFFC and
       left x86_seam_overflow at 3 on every boot (tier 2 and the console). */
    if (!x86_io.a20_open && page >= X86_HMA_FIRST_PAGE
        && page < X86_HMA_FIRST_PAGE + X86_HMA_PAGES)
        page -= X86_HMA_FIRST_PAGE;
    /* An EMS window granule shows a backing page's frame: its slack is that
       page's (x86_ems.c). EMS is an optional module: without its flag the
       code is guest memory, and calling it hard-faulted Doom at boot. */
    if (x86_mod_ems) {
        uint32_t back = x86_ems_frame_back(page);
        if (back)
            page = back;
    }
    if (!pg_flags || page >= X86_PG_PAGES || !(pg_flags[page] & PG_RESIDENT))
        return NULL;
    uint8_t *host = frame_addr(pg_frame[page]);
    return host ? host + X86_PG_SIZE : NULL;
}

#if X86_JIT
X86_UC_TEXT(x86_pager_frame) uint8_t *x86_pager_frame(uint32_t page)
{
    if (!pg_flags || page >= X86_PG_PAGES || !(pg_flags[page] & PG_RESIDENT)
        || (!x86_io.a20_open && page - X86_HMA_FIRST_PAGE < X86_HMA_PAGES))
        return NULL;
    hot_bump(page);
#if X86_PG_WSS
    pg_flags[page] |= PG_ACCESSED;
#endif
    return frame_addr(pg_frame[page]);
}

uint8_t *x86_pager_watched(uint32_t lin, uint32_t wr)
{
    uint8_t *f;

    /* A20 masked: the 64 KB at 1 MB are the bottom of memory. */
    if (!x86_io.a20_open
        && (lin >> X86_PG_SHIFT) - X86_HMA_FIRST_PAGE < X86_HMA_PAGES)
        lin -= (uint32_t)X86_HMA_FIRST_PAGE << X86_PG_SHIFT;
    if (!x86_jit_watched(lin >> X86_PG_SHIFT))
        return NULL;
    if (wr)
        x86_jit_wrote(lin, wr);
    if ((f = x86_jit_known(lin)) != 0)
        return f;
    f = x86_pager_frame(lin >> X86_PG_SHIFT);
    return f ? f + (lin & (X86_PG_SIZE - 1u)) : NULL;
}
#endif

static void direct_unmap(uint32_t page)
{
    uint32_t slot = ((guest_page_table_ptr[page] + (page << X86_PG_SHIFT))
                     >> X86_PG_SHIFT) & (DIRECT_SLOTS - 1u);
    if (direct_rev[slot] == page)
        direct_rev[slot] = DIRECT_NONE;
    guest_page_table_ptr[page] = FOLD_INVALID; x86_code_invalidate();
    pg_flags[page] &= (uint8_t)~PG_DIRECT;
    pg_hot[page] = 0;
}

void x86_pager_set_direct(x86_pg_direct_fn fn) { backing_direct = fn; }

int x86_pager_is_direct(uint32_t page)
{
    return pg_flags && page < X86_PG_PAGES && (pg_flags[page] & PG_DIRECT);
}

/* The flash copy of `page` stops being its truth (a store to its file slot),
   or of every page (the flash is about to be written, a savestate, a window
   going away). The page is simply not mapped any more; the file is its
   authority, as it always was. */
void x86_pager_direct_drop(uint32_t page)
{
    if (x86_pager_is_direct(page))
        direct_unmap(page);
}

void x86_pager_direct_drop_all(void)
{
    if (!pg_flags || !guest_page_table_ptr)
        return;
    for (uint32_t i = 0; i < DIRECT_SLOTS; i++)
        if (direct_rev[i] != DIRECT_NONE) {
            uint32_t page = direct_rev[i];
            direct_rev[i] = DIRECT_NONE;
            if (page < X86_PG_PAGES && (pg_flags[page] & PG_DIRECT))
                direct_unmap(page);
        }
}

/* A trap on a 0x9xxxxxxx pointer. 0: not one of ours. A read below the
   promotion count is answered with the pointer itself; anything else brings
   the page into a frame and answers with that. */
uint32_t x86_pager_direct_hit(uint32_t bad, int write)
{
    uint32_t page = direct_rev[(bad >> X86_PG_SHIFT) & (DIRECT_SLOTS - 1u)];
    if (page >= X86_PG_PAGES || !pg_flags || !(pg_flags[page] & PG_DIRECT)
        || ((guest_page_table_ptr[page] + (page << X86_PG_SHIFT)) ^ bad) >> X86_PG_SHIFT)
        return 0;
    /* write: 0 a read, 1 bring it in now, n > 1 bring it in after n accesses
       (a code page: x86_pg_code_promote). */
    if (write != 1 && pg_hot[page] < (write ? (uint32_t)write : x86_pg_direct_promote)
        && pg_hot[page] != 0xFFu) {
        pg_hot[page]++;
        x86_pg_direct_reads++;
        return bad;
    }
    return x86_pager_fault((page << X86_PG_SHIFT) | (bad & (X86_PG_SIZE - 1u)), 1);
}

/* THE WHOLE FAULT IS TIME THE GUEST DID NOT LIVE, not only its card or flash
   read: eviction, the hash, the fold work are another ~20 k cycles each, and a
   mission start takes ~2,000 faults a second. Whatever of the service was not
   already charged to io_block_us by a read or a write is charged here, so the
   tick clocks (src/main.c, "THE GUEST'S CLOCK DOES NOT OUTRUN THE GUEST") see
   all of it. Dark Forces, 2026-12-05: with the reads alone 3 entries of 5
   arrived at health 100, the others at 070 and 093. */
/* Weak: src/main.c owns it; the bare-metal tests have no frame loop. */
__attribute__((weak)) volatile uint32_t io_block_us;
extern volatile uint32_t x86_disk_cycles_per_us;
volatile uint32_t x86_pg_fault_us;          /* fault service not spent in I/O */
const volatile uint32_t *x86_run_clock;     /* x86_cpu.h */
uint32_t x86_run_clock_seen;
static uint32_t pager_fault_inner(uint32_t lin, int write);
uint32_t x86_pager_fault(uint32_t lin, int write)
{
    const uint32_t t0 = *(volatile uint32_t *)0xE0001004u;   /* DWT_CYCCNT */
    const uint32_t io0 = io_block_us;
    const uint32_t r = pager_fault_inner(lin, write);
    const uint32_t per = x86_disk_cycles_per_us;
    if (per) {
        const uint32_t us = (*(volatile uint32_t *)0xE0001004u - t0) / per;
        const uint32_t io = io_block_us - io0;
        if (us > io) {
            x86_pg_fault_us += us - io;
            io_block_us += us - io;
        }
    }
    if (x86_run_clock && *x86_run_clock != x86_run_clock_seen)
        x86_run_cut();
    return r;
}

static uint32_t pager_fault_inner(uint32_t lin, int write)
{
    uint32_t page = lin >> X86_PG_SHIFT;

    /* A20 MASKED: the sixteen pages at 1 MB are the ALIAS of the bottom of
       memory, and fold_install() keeps that alias only while the low page is
       RESIDENT. A wrapped access to a low page that is not resident lands
       here with its 1 MB address -- outside every window -- and used to be
       refused as unmapped. Fault the page it aliases instead; fold_install()
       then writes both entries. Measured: Rick Dangerous' loader walks DS
       through FF26h after reading RICK.EGA, the 8088 wrap it was written for,
       and died there with x86_pg_unmapped 1 whenever the page underneath had
       not been touched yet. */
    if (!x86_io.a20_open && page >= X86_HMA_FIRST_PAGE
        && page < X86_HMA_FIRST_PAGE + X86_HMA_PAGES) {
        page -= X86_HMA_FIRST_PAGE;
        lin  -= (uint32_t)X86_HMA_FIRST_PAGE << X86_PG_SHIFT;
    }

    if (!owns(page)) {
        /* Not a page fault at all -- a genuinely unmapped address. The caller
           takes X86_EXIT_MEM_FAULT, which is the honest answer and the one
           that names the guest's own bug rather than ours. */
        x86_pg_unmapped++;
        return 0;
    }

    if (write)
        x86_pg_faults_w++;
    else
        x86_pg_faults_r++;
    hot_bump(page);

    if (pg_flags[page] & PG_RESIDENT) {
        /* Already resident: the fold entry disagreed with our own state, which
           means something repointed it behind us. Reinstall rather than
           allocate a second frame for the same page. */
        uint8_t *host = frame_addr(pg_frame[page]);
        if (host) {
#if X86_PG_WSS
            pg_flags[page] |= PG_ACCESSED;
#endif
            if (write)
                x86_pager_watched(lin, 16);
            fold_install(page, host);
            return (uint32_t)(uintptr_t)host + (lin & (X86_PG_SIZE - 1u));
        }
    }

    if (pg_flags[page] & PG_DIRECT) {
        /* A store, a host-side access or enough reads: into a frame. */
        direct_unmap(page);
        hot_bump(page);
        x86_pg_direct_promoted++;
    } else if (!write && x86_pg_direct_on && backing_direct && !x86_jit_held(page)
               && (pg_flags[page] & PG_TIER_MASK) == PG_TIER_FILE) {
        const uint8_t *fp = backing_direct(page);
        if (fp) {
            uint32_t slot = ((uint32_t)(uintptr_t)fp >> X86_PG_SHIFT) & (DIRECT_SLOTS - 1u);
            if (direct_rev[slot] != DIRECT_NONE) {
                uint32_t old = direct_rev[slot];
                if (old < X86_PG_PAGES && (pg_flags[old] & PG_DIRECT))
                    direct_unmap(old);
                x86_pg_direct_bumped++;
            }
            direct_rev[slot] = (uint16_t)page;
            pg_flags[page] |= PG_DIRECT;
            pg_hot[page] = 0;
            guest_page_table_ptr[page] = FOLD_K((uint8_t *)(uintptr_t)fp, page); x86_code_invalidate();
            x86_pg_direct_maps++;
            return (uint32_t)(uintptr_t)fp + (lin & (X86_PG_SIZE - 1u));
        }
    }
    PGP_T0(pt_all);
    uint32_t f = take_free_frame();
    if (f == NO_FRAME) {
        PGP_T0(pt_ev);
        f = evict_one(page);        /* make room; see the header for the rules */
        PGP_ADD(x86_pgp_evict, pt_ev);
    }
    if (f == NO_FRAME) {
        /* LOUD, and now it means something much narrower than "the pool is
           full": every resident page is PINNED or LIVE-MAPPED, so there was no
           legal victim. A pool that silently eats stores is indistinguishable
           from one that works, and this project has hit silent allocation
           failure five times. The guest takes a clean memory fault and the
           counter says exactly why. */
        x86_pg_exhausted++;
        return 0;
    }

    uint8_t *host = frame_addr(f);
    if (!host) {
        x86_pg_exhausted++;
        return 0;
    }
    {
        uint32_t ff0 = x86_pg_fill_file;
        PGP_T0(pt_fl);
        hashed_at = NULL;
        fill_frame(page, host);
        PGP_ADD(x86_pgp_fill, pt_fl);
        /* Filled from its pagefile slot, and only then: remember what the
           slot holds, so an eviction that finds it unchanged writes nothing. */
        if (x86_pg_fill_file != ff0 && frame_hash) {
            hash_set(f, hashed_at == host ? hashed : file_hash(host));
            pg_flags[page] |= PG_FILE_SAME;
            frame_cheap[f] = backing_direct && backing_direct(page);
        } else {
            pg_flags[page] &= (uint8_t)~PG_FILE_SAME;
        }
    }
    /* Prime the slack from the neighbour AS IT STANDS NOW. A page becoming
       resident takes a fresh snapshot; storing and restoring an old one is the
       stale-neighbour bug the prior port traced
       (references/8086tiny/8086tiny.c:10182-10190). A straddling access still
       goes through x86_seam_sync(), which pulls live bytes -- this only means
       the eight bytes are never uninitialised. */
    {
        uint32_t nk = (page + 1u < FOLD_ENTRIES)
                      ? guest_page_table_ptr[page + 1u] : FOLD_INVALID;
        if (nk != FOLD_INVALID)
            memcpy(host + X86_PG_SIZE,
                   x86_fold_ptr((page + 1u) << X86_PG_SHIFT, nk),
                   X86_PG_SLACK);
        else
            memset(host + X86_PG_SIZE, 0, X86_PG_SLACK);
    }

    frame_page[f] = (uint16_t)page;
    frame_seen[f] = look_no;
    pg_frame[page] = (uint8_t)f;
    pg_flags[page] |= PG_RESIDENT;
    x86_pg_resident++;
    /* The high-water mark IS the working set, measured rather than assumed,
       and it is the input the donation policy runs on. One compare on a path
       that has just done a 4 KB fill. */
    if (x86_pg_resident > x86_pg_resident_peak)
        x86_pg_resident_peak = x86_pg_resident;
#if X86_PG_WSS
    pg_flags[page] |= PG_ACCESSED;
#endif
    if (write)
        x86_pager_watched(lin, 16);
    fold_install(page, host);
#if X86_PG_PROF
    {
        uint32_t d = PGP_NOW() - pt_all;
        x86_pgp_fault += d >> 6;
        x86_pgp_n++;
#if X86_PROFILE
        /* Keep the fill out of the opcode profile: move the open slot's start
           past it, so the faulting opcode is charged its own work only. */
        {
            extern uint32_t *x86_profile_ptr;
            if (x86_profile_ptr)
                x86_profile_ptr[1] += d;
        }
#endif
    }
#endif

    return (uint32_t)(uintptr_t)host + (lin & (X86_PG_SIZE - 1u));
}

/* ---- lent frames (x86_pager.h) ------------------------------------------ */
/* Four slots: 0 the LCD's second framebuffer (src/main.c single_fb), 1 the
   arena's loan (x86_arena.h), 2 the module slot (x86_mod.c), 3 the .dsk sector
   cache's AHB block (src/main.c ahb_lend). Each lends the SAME memory every
   time, so after the first lend its frame indices are put back rather than new
   ones taken. The AHB block is the exception: it is a heap's, and a savestate
   brings the pager's tables of a launch that had it elsewhere or had more of
   it. Nothing is in a frame that is not lent, so its address may change, and
   the indices past the block's end are never used again. */

static void lent_recount(void)
{
    x86_pg_lent = 0;
    for (unsigned s = 0; s < LEND_SLOTS; s++)
        if (lend_out[s])
            x86_pg_lent += lend_count[s];
}

X86_UC_TEXT(x86_pager_lend_slot) int x86_pager_lend_slot(unsigned s, void *base, uint32_t bytes)
{
    if (s >= LEND_SLOTS || lend_out[s])
        return -1;
    if (lend_count[s]) {
        if (extent_count >= MAX_EXTENTS)
            return -1;
        if (s == 3u) {
            if (bytes < X86_PG_STRIDE)
                return -1;
            lend_base[s] = (uint8_t *)base;
            if (lend_count[s] > bytes / X86_PG_STRIDE)
                lend_count[s] = bytes / X86_PG_STRIDE;
        }
        extents[extent_count].base  = lend_base[s];
        extents[extent_count].first = lend_first[s];
        extents[extent_count].count = lend_count[s];
        extent_count++;
        for (uint32_t i = 0; i < lend_count[s]; i++)
            frame_page[lend_first[s] + i] = NO_FRAME;
    } else {
        const uint32_t first = frame_count;
        if (add_frames_aligned(base, bytes, s >= 2u ? 8u : X86_PG_SIZE) != 0)
            return -1;
        lend_base[s]  = extents[extent_count - 1u].base;
        lend_first[s] = first;
        lend_count[s] = frame_count - first;
    }
    lend_out[s] = 1;
    rebuild_free_list();
    lent_recount();
    return 0;
}

int x86_pager_lend(void *base, uint32_t bytes) { return x86_pager_lend_slot(0, base, bytes); }
int x86_pager_unlend(void) { return x86_pager_unlend_slot(0); }

/* Write what the guest changed in slot `s` and keep it all: -1 if a page could not
   be written (a full card), with nothing let go. evict_frame() drops a page whether
   its write worked or not, so a caller that can still refuse asks here first. */
X86_UC_TEXT(x86_pager_flush_slot) int x86_pager_flush_slot(unsigned s)
{
    if (s >= LEND_SLOTS || !lend_out[s])
        return 0;
    for (uint32_t f = lend_first[s]; f < lend_first[s] + lend_count[s]; f++) {
        const uint32_t page = frame_page[f], errors = x86_pg_io_errors;
        if (page == NO_FRAME || !frame_dirty(f))
            continue;
        writeback(page, frame_addr(f));
        if (x86_pg_io_errors != errors)
            return -1;
        if (frame_hash) {                   /* evict_frame() will not write it again */
            hash_set(f, file_hash(frame_addr(f)));
            pg_flags[page] |= PG_FILE_SAME;
            frame_cheap[f] = 0;             /* the flash's copy is of before */
            price_top = 0;
        }
    }
    return 0;
}

X86_UC_TEXT(x86_pager_unlend_slot) int x86_pager_unlend_slot(unsigned s)
{
    uint32_t e, pinned = 0;

    if (s >= LEND_SLOTS || !lend_out[s])
        return 0;
    for (e = 0; e < extent_count; e++)
        if (extents[e].base == lend_base[s] && extents[e].first == lend_first[s])
            break;
    if (!lend_count[s] || e == extent_count)
        return 0;
    for (uint32_t f = lend_first[s]; f < lend_first[s] + lend_count[s]; f++) {
        const uint32_t p = frame_page[f];
        if (p == NO_FRAME)
            continue;
        /* A pinned page is a locked XMS block's or an EMS window's. It is
           written out like any other; the first is found again by its next
           access, the second is what a window shows (below). */
        if (p < X86_PG_PAGES && x86_page_is_pinned(p))
            pinned++;
        evict_frame(f);
    }
    x86_pg_lend_pinned += pinned;
    for (uint32_t i = e + 1u; i < extent_count; i++)
        extents[i - 1u] = extents[i];
    extent_count--;
    victim_hand = 0;
    lend_out[s] = 0;
    rebuild_free_list();
    lent_recount();
    if (pinned && x86_mod_ems)
        x86_ems_remap();                /* its entries still name the old frames */
    return 0;
}
