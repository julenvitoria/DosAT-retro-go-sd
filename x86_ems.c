/*
 * LIM EMS 3.2 -- the mechanism. The design, the residency rule and the reason
 * this is the opposite shape to XMS are all in x86_ems.h.
 *
 * This is a translation unit of its own, unlike XMS which lives inside
 * x86_dos.c: EMS is not a DOS service. It is a memory MAPPING that happens to
 * be reached through an interrupt, it touches the fold table and the pager's
 * pin bitmap directly, and putting that next to the FatFs file handlers would
 * hide what it is.
 */
#include <stdint.h>
#include <string.h>

#include "cutils.h"
#include "x86_cpu.h"
#include "x86_arena.h"
#include "x86_pager.h"
#include "x86_ems.h"
#include "x86_ems_mod.h"
#include "x86_mod.h"

volatile uint32_t x86_ems_present_v;
volatile uint32_t x86_ems_frame_refused;
volatile uint32_t x86_ems_total_pages;
volatile uint32_t x86_ems_used_pages;
volatile uint32_t x86_ems_handles_used;
volatile uint32_t x86_ems_calls;
volatile uint32_t x86_ems_maps;
volatile uint32_t x86_ems_map_fails;
volatile uint32_t x86_ems_pinned_pages;
volatile uint32_t x86_ems_last_err;
volatile uint32_t x86_ems_unhandled;

/* What AH=46h answers: 3.2 unless the title's .cfg says `ems_version = 40`
   (x86_ems_set_version). */
static uint8_t ems_version = 0x32;
void x86_ems_set_version(unsigned bcd) { ems_version = (bcd == 0x40) ? 0x40 : 0x32; }

/* RAM_UC: 1.2 KB, looked at once a call. */
X86_UC_BSS(ems_h) static ems_handle_t ems_h[X86_EMS_HANDLES];

/* What each window currently shows. EMS_NO_PAGE in `lpage` means unmapped, and
   then `gpage` is meaningless. `gpage` is the GLOBAL logical page, which is what
   the backing address is derived from -- keeping the handle-relative number as
   well is what lets AH=4Eh report the map the way the guest set it. */
static uint16_t win_handle[X86_EMS_WINDOWS];
static uint16_t win_lpage[X86_EMS_WINDOWS];
static uint16_t win_gpage[X86_EMS_WINDOWS];

/* The sixteen fold entries covering the page frame, as they were BEFORE EMS
   took the region: the open-bus filler alias. Restored on unmap so an unmapped
   window reads 0xFF rather than faulting. See x86_ems.h. */
static uint32_t frame_idle_fold[X86_EMS_FRAME_BYTES / 4096u];
/*
 * Have we captured them yet? This is not defensiveness, it is the FIRST-CALL
 * case: `win_lpage` starts as .bss zero, which reads as "logical page 0 is in
 * window 0", so the very first x86_ems_reset() walks the unmap path with
 * frame_idle_fold still all zeroes and would write sixteen fold entries of 0
 * over the page frame. FOLD_K == 0 means host == idx << 12 -- a small positive
 * address that PASSES the interpreter's sentinel check and is then
 * dereferenced, which is the exact hard-fault-instead-of-clean-fault shape
 * x86_map_fixed() refuses a NULL backing to avoid.
 */
static int frame_taken;
static uint32_t ems_pages;          /* logical pages advertised; 0 = absent */

/* ---- results -------------------------------------------------------------
 * INT 67h reports in AH and DOES NOT USE CF. That is not a simplification: the
 * spec has no carry convention, and editing the stacked FLAGS the way an INT
 * 21h service does would make a guest that ignores AH (most of them do not, but
 * some check both) see a success it was never given.
 */
static int ems_ok(void)   { x86_set_ah(X86_EMM_OK); return 1; }
static int ems_err(uint8_t code)
{
    x86_set_ah(code);
    x86_ems_last_err = code;
    return 1;
}

static ems_handle_t *ems_get(uint16_t handle)
{
    if (handle == 0 || handle > X86_EMS_HANDLES)
        return NULL;
    ems_handle_t *h = &ems_h[handle - 1];
    return h->used ? h : NULL;
}

static void ems_account(void)
{
    uint32_t used = 0, n = 0;
    for (unsigned i = 0; i < X86_EMS_HANDLES; i++)
        if (ems_h[i].used) { used += ems_h[i].count; n++; }
    x86_ems_used_pages = used;
    x86_ems_handles_used = n;
    x86_ems_total_pages = ems_pages;
}

/* First fit over the live handles, in logical pages. Few handles, so
   walking them beats any structure that would keep them sorted -- the same
   trade x86_dos.c's XMS allocator makes for the same reason. */
#define EMS_NO_OFF 0xFFFFFFFFu
static uint32_t ems_find_gap(uint32_t count)
{
    uint32_t cand = 0;
    for (;;) {
        if (cand > ems_pages || ems_pages - cand < count)
            return EMS_NO_OFF;
        uint32_t bump = 0;
        for (unsigned i = 0; i < X86_EMS_HANDLES; i++) {
            if (!ems_h[i].used)
                continue;
            uint32_t s = ems_h[i].first, e = s + ems_h[i].count;
            if (cand < e && s < cand + count && e > bump)
                bump = e;
        }
        if (!bump)
            return cand;
        cand = bump;
    }
}

static uint32_t ems_free_pages(void)
{
    uint32_t used = 0;
    for (unsigned i = 0; i < X86_EMS_HANDLES; i++)
        if (ems_h[i].used)
            used += ems_h[i].count;
    return ems_pages - used;
}

/* ---- the mapping itself, which is the whole interface -------------------
 *
 * THE ORDER OF THE THREE STEPS IS THE CORRECTNESS ARGUMENT. Fault the granule
 * in, PIN IT IMMEDIATELY, and only then install the window's fold entry -- and
 * do that per granule rather than in three passes. Faulting granule 2 can evict
 * granule 1 when the pool is tight, and a window entry installed before the pin
 * would then point at whatever page took the frame, with nothing anywhere
 * saying so. That is the exact shape of the eviction bug x86_pager.h records as
 * "5 evictions producing 26,329 wrong bytes with cow_lost == 0 throughout".
 */
/* ONE LOGICAL PAGE MAY BE SHOWN IN SEVERAL WINDOWS AT ONCE, AND THE PIN IS ONE
 * BIT, NOT A COUNT. AH=44h allows the same page in two physical pages, and a
 * window that slides one page at a time (pages 0-3 shown, then 1-4) passes
 * through exactly that state on every step: window 0 moves onto the page
 * window 1 shows, then window 1 moves on -- and its unmap cleared the bit
 * window 0 still relied on. The page was then an ordinary victim while
 * window 0's fold entries pointed at its frame, and the next squeeze handed
 * that frame to another page: the guest reads another page's bytes through
 * the window, the same failure the order-of-steps argument above exists to
 * prevent. So a window only lets go of a page no OTHER window still shows,
 * and the key is the GLOBAL page: two handles each have a logical page 1.
 * A map restore (AH=4Eh/4Fh/50h) applies windows one at a time and passes
 * through the same state. X86_EMS_PIN_SHARED 0 is the negative control for
 * tests/test_ems.py: the unconditional unpin this replaced. */
#ifndef X86_EMS_PIN_SHARED
#define X86_EMS_PIN_SHARED 1
#endif
static int ems_shown_elsewhere(uint32_t w, uint16_t gpage)
{
#if X86_EMS_PIN_SHARED
    for (uint32_t v = 0; v < X86_EMS_WINDOWS; v++)
        if (v != w && win_lpage[v] != EMS_NO_PAGE && win_gpage[v] == gpage)
            return 1;
#else
    (void)w; (void)gpage;
#endif
    return 0;
}

static void ems_unmap_window(uint32_t w)
{
    if (win_lpage[w] == EMS_NO_PAGE)
        return;
    uint32_t back = X86_EMS_BACK_PAGE + win_gpage[w] * X86_EMS_SUBPAGES;
    if (!ems_shown_elsewhere(w, win_gpage[w]))
        x86_unpin_pages(back, X86_EMS_SUBPAGES);
    for (uint32_t s = 0; s < X86_EMS_SUBPAGES; s++) {
        if (x86_ems_pinned_pages)
            x86_ems_pinned_pages--;
        /* Back to the open-bus filler. NOT FOLD_INVALID: an unmapped EMS window
           on real hardware reads whatever the board drives, and a guest that
           reads one -- a scan looking for the frame does exactly that -- must
           get 0xFF and not a memory fault. */
        if (frame_taken)
            guest_page_table_ptr[(X86_EMS_FRAME_LIN >> 12)
                                 + w * X86_EMS_SUBPAGES + s]
                = frame_idle_fold[w * X86_EMS_SUBPAGES + s]; x86_code_invalidate();
    }
    win_handle[w] = 0;
    win_lpage[w] = EMS_NO_PAGE;
    win_gpage[w] = 0;
}

static int ems_map_window(uint32_t w, uint16_t handle, uint16_t lpage,
                          uint16_t gpage)
{
    ems_unmap_window(w);

    uint32_t back = X86_EMS_BACK_PAGE + (uint32_t)gpage * X86_EMS_SUBPAGES;
    uint32_t first = (X86_EMS_FRAME_LIN >> 12) + w * X86_EMS_SUBPAGES;

    for (uint32_t s = 0; s < X86_EMS_SUBPAGES; s++) {
        uint8_t *host = (uint8_t *)x86_guest_ptr((back + s) << 12, 4096u);
        if (!host) {
            /* Could not back it. Unwind what this call already pinned so a
               refusal costs nothing permanent, and say so LOUDLY -- a half
               mapped window that reported success is the failure this project
               keeps hitting. */
            /* Unconditional, unlike ems_unmap_window(): a page another
               window shows is pinned and resident, so x86_guest_ptr() cannot
               fail on it, and this unwind only ever sees a page no other
               window shows. */
            for (uint32_t u = 0; u < s; u++) {
                x86_unpin_pages(back + u, 1);
                if (x86_ems_pinned_pages)
                    x86_ems_pinned_pages--;
                guest_page_table_ptr[first + u] =
                    frame_idle_fold[w * X86_EMS_SUBPAGES + u]; x86_code_invalidate();
            }
            x86_ems_map_fails++;
            return -1;
        }
        x86_pin_pages(back + s, 1);
        x86_ems_pinned_pages++;
        guest_page_table_ptr[first + s] = FOLD_K(host, first + s); x86_code_invalidate();
    }
    /* The live-pointer ring saw four x86_guest_ptr() calls above. Those
       pointers do not outlive this function -- the fold entries do, and they
       are protected by the PIN, which is durable where the ring is not. */
    win_handle[w] = handle;
    win_lpage[w] = lpage;
    win_gpage[w] = gpage;
    return 0;
}

/* The pager had to give frames back to their owner, a window's among them, pinned
   or not (x86_pager_unlend_slot): the same pages again, wherever they are now. */
void x86_ems_remap(void)
{
    for (uint32_t w = 0; w < X86_EMS_WINDOWS; w++)
        if (win_lpage[w] != EMS_NO_PAGE)
            (void)ems_map_window(w, win_handle[w], win_lpage[w], win_gpage[w]);
}

/* The backing page behind a page-frame granule, or 0 when the granule is not
   a mapped window. The seam asks: a window granule is not a pager page of its
   own, so it has no slack -- but the frame it shows does, and that frame's
   eight bytes past the top belong to nobody exactly as they do for its
   backing page. X-Wing's 32-bit accesses straddling the 4 KB pieces of its
   EMS windows were refused 13,652 times in forty seconds without this, and
   its cutscenes came out broken. */
uint32_t x86_ems_frame_back(uint32_t page)
{
    uint32_t first = X86_EMS_FRAME_LIN >> 12;
    if (!frame_taken || page < first
        || page >= first + X86_EMS_WINDOWS * X86_EMS_SUBPAGES)
        return 0;
    uint32_t i = page - first, w = i / X86_EMS_SUBPAGES;
    if (win_lpage[w] == EMS_NO_PAGE)
        return 0;
    return X86_EMS_BACK_PAGE + (uint32_t)win_gpage[w] * X86_EMS_SUBPAGES
           + i % X86_EMS_SUBPAGES;
}

/* Move a handle's pages to global page `to`; the ranges may overlap. */
X86_UC_TEXT(ems_move) static int move_block(ems_handle_t *h, uint32_t to)
{
    uint32_t src = X86_EMS_BACK_LIN + (uint32_t)h->first * X86_EMS_PAGE_SIZE;
    uint32_t dst = X86_EMS_BACK_LIN + to * X86_EMS_PAGE_SIZE;
    uint32_t len = (uint32_t)h->count * X86_EMS_PAGE_SIZE;
    uint8_t a[256];

    if (src != dst)
        for (uint32_t done = 0; done < len; done += sizeof(a)) {
            uint32_t o = dst > src ? len - done - sizeof(a) : done;
            if (x86_guest_copy_out(a, src + o, sizeof(a)) != sizeof(a)
                || x86_guest_copy_in(dst + o, a, sizeof(a)) != sizeof(a))
                return -1;
        }
    h->first = (uint16_t)to;
    return 0;
}

/*
 * Room for `h` to be `want` pages long, the caller having checked that enough
 * are free. A handle's pages are contiguous here (57h leans on it), which a
 * guest cannot know: Aces Over Europe grows a 3-page handle with another right
 * after it and most of the megabyte free, and quit on the refusal.
 *
 * Whatever is below `h`, and `h`, go down to the bottom; whatever is above goes
 * up to the top: all the free pages end up right after `h`. Blocks that are
 * already out of the way of the growth do not move.
 */
X86_UC_TEXT(ems_room) int x86_ems_make_room(ems_handle_t *h, uint32_t want)
{
    uint32_t mine = h->first, pos;
    uint64_t moved = 0;
    int rc = 0;

    /* In place, if the pages after it are free. */
    uint32_t lim = ems_pages;
    for (unsigned i = 0; i < X86_EMS_HANDLES; i++) {
        ems_handle_t *o = &ems_h[i];
        if (o->used && o != h && o->count && o->first >= mine && o->first < lim)
            lim = o->first;
    }
    if (lim - mine >= want)
        return 0;

    /* Down, lowest first, `h` last. */
    pos = 0;
    for (;;) {
        ems_handle_t *n = h;
        for (unsigned i = 0; i < X86_EMS_HANDLES; i++) {
            ems_handle_t *o = &ems_h[i];
            if (o->used && o->count && !(moved >> i & 1u) && o->first < n->first)
                n = o;
        }
        moved |= 1ull << (n - ems_h);
        rc |= move_block(n, pos);
        pos += n->count;
        if (n == h)
            break;
    }
    /* Up, highest first, and only while the growth still needs it. */
    pos = ems_pages;
    for (;;) {
        ems_handle_t *n = 0, *low = 0;
        for (unsigned i = 0; i < X86_EMS_HANDLES; i++) {
            ems_handle_t *o = &ems_h[i];
            if (!o->used || !o->count || (moved >> i & 1u))
                continue;
            if (!n || o->first > n->first)
                n = o;
            if (!low || o->first < low->first)
                low = o;
        }
        if (!n || low->first >= h->first + want)
            break;
        moved |= 1ull << (n - ems_h);
        pos -= n->count;
        rc |= move_block(n, pos);
    }
    /* The windows show the same logical pages, wherever they are now. */
    for (uint32_t w = 0; w < X86_EMS_WINDOWS; w++) {
        uint16_t hnd = win_handle[w], lp = win_lpage[w];
        ems_handle_t *o = lp == EMS_NO_PAGE ? 0 : ems_get(hnd);
        if (o)
            rc |= ems_map_window(w, hnd, lp, (uint16_t)(o->first + lp));
    }
    return rc;
}

/* ---- bring-up ----------------------------------------------------------- */

void x86_ems_reset(void)
{
    for (uint32_t w = 0; w < X86_EMS_WINDOWS; w++)
        ems_unmap_window(w);
    for (unsigned i = 0; i < X86_EMS_HANDLES; i++) {
        ems_h[i].used = 0;
        ems_h[i].saved = 0;
        ems_h[i].first = 0;
        ems_h[i].count = 0;
        memset(ems_h[i].name, 0, sizeof ems_h[i].name);
    }
    x86_ems_pinned_pages = 0;
    ems_account();
}

int x86_ems_present(void) { return x86_ems_present_v ? 1 : 0; }

/*
 * The device header and the INT 67h stub, planted only when EMS is real.
 *
 * Two detection routes, because titles use both: DOS's own -- open the
 * character device EMMXXXX0 with INT 21h AH=3Dh, which x86_dos.c answers -- and
 * the direct one, which reads the INT 67h vector, takes its SEGMENT and
 * compares the eight bytes at offset 0x0A against the name. Both are answered
 * by the same eighteen bytes, and neither is answered at all when there is no
 * backing store.
 */
static int ems_install_entry(void)
{
    uint8_t *hdr = (uint8_t *)x86_guest_ptr(X86_EMS_HDR_LIN, 0x24u);
    uint8_t *ivt = (uint8_t *)x86_guest_ptr(0x67u * 4u, 4u);
    if (!hdr || !ivt)
        return -1;

    /* A DOS character-device header. Only the name is ever read by a probe,
       but a plausible header costs eighteen bytes and an implausible one is
       exactly the kind of thing a defensive loader rejects. */
    hdr[0] = 0xFF; hdr[1] = 0xFF; hdr[2] = 0xFF; hdr[3] = 0xFF; /* next: none */
    hdr[4] = 0x00; hdr[5] = 0x80;            /* attribute: character device  */
    hdr[6] = 0x00; hdr[7] = 0x00;            /* strategy   -- never called   */
    hdr[8] = 0x00; hdr[9] = 0x00;            /* interrupt  -- never called   */
    memcpy(hdr + 0x0A, "EMMXXXX0", 8);

    /* 0F 0B 67 IRET, at 0064:0020. Ends 0xCF and not 0xCB: INT 67h is entered
       by an interrupt, unlike the XMS control entry it shares a block with. */
    hdr[X86_EMS_ENTRY_OFF - X86_EMS_HDR_OFF + 0] = 0x0F;
    hdr[X86_EMS_ENTRY_OFF - X86_EMS_HDR_OFF + 1] = 0x0B;
    hdr[X86_EMS_ENTRY_OFF - X86_EMS_HDR_OFF + 2] = 0x67;
    hdr[X86_EMS_ENTRY_OFF - X86_EMS_HDR_OFF + 3] = 0xCF;

    ivt[0] = (uint8_t)X86_EMS_ENTRY_OFF;
    ivt[1] = (uint8_t)(X86_EMS_ENTRY_OFF >> 8);
    ivt[2] = (uint8_t)X86_EMS_ENTRY_SEG;
    ivt[3] = (uint8_t)(X86_EMS_ENTRY_SEG >> 8);
    return 0;
}

int x86_ems_set_backing(uint32_t pages)
{
    x86_ems_present_v = 0;
    x86_ems_frame_refused = 0;
    ems_pages = 0;
    x86_ems_reset();
    frame_taken = 0;

    if (pages == 0)
        return -1;                  /* honestly absent; see x86_ems.h */
    if (pages > X86_EMS_PAGES)
        pages = X86_EMS_PAGES;

    /*
     * IS THE PAGE FRAME ACTUALLY FREE? Checked, not assumed, and the check is
     * the aliasing property itself: the whole upper megabyte except VRAM, the
     * 13h aperture and the BIOS id page is ONE 4 KB page of 0xFF mapped sixteen
     * ways over each 64 KB, so a free window is sixteen fold entries that are
     * mapped and all resolve to the SAME host address. VRAM or the aperture
     * straying into this region would each resolve somewhere of their own and
     * fail this test rather than silently losing the guest's display.
     */
    uint32_t idx0 = X86_EMS_FRAME_LIN >> 12;
    uint32_t host0 = 0;
    for (uint32_t i = 0; i < X86_EMS_FRAME_BYTES / 4096u; i++) {
        uint32_t k = guest_page_table_ptr[idx0 + i];
        if (k == FOLD_INVALID) {
            x86_ems_frame_refused = 1;
            return -1;
        }
        uint32_t host = k + ((idx0 + i) << 12);
        if (i == 0)
            host0 = host;
        else if (host != host0) {
            x86_ems_frame_refused = 1;
            return -1;
        }
        frame_idle_fold[i] = k;
    }
    frame_taken = 1;

    if (ems_install_entry() != 0) {
        x86_ems_frame_refused = 1;
        return -1;
    }

    ems_pages = pages;
    x86_ems_present_v = 1;
    ems_account();
    return 0;
}

/* ---- AH=4Eh's page map --------------------------------------------------
 * The format is DRIVER DEFINED -- the spec says only that AL=03h reports its
 * size and that a buffer produced by 4Eh/00h is accepted by 4Eh/01h. Four
 * windows, each a handle word and a logical-page word: sixteen bytes.
 */

static int ems_map_save_to(uint32_t lin)
{
    uint8_t buf[EMS_MAP_BYTES];
    for (uint32_t w = 0; w < X86_EMS_WINDOWS; w++) {
        buf[w * 4 + 0] = (uint8_t)win_handle[w];
        buf[w * 4 + 1] = (uint8_t)(win_handle[w] >> 8);
        buf[w * 4 + 2] = (uint8_t)win_lpage[w];
        buf[w * 4 + 3] = (uint8_t)(win_lpage[w] >> 8);
    }
    return x86_guest_copy_in(lin, buf, sizeof(buf)) == sizeof(buf) ? 0 : -1;
}

static int ems_map_apply(const uint16_t *hnd, const uint16_t *lpg)
{
    /* Two passes, and the first one is not optional: a restore that mapped as
       it validated would leave the windows half-way through the OLD map and
       half-way through the new one if the fifth word turned out to be wrong. */
    for (uint32_t w = 0; w < X86_EMS_WINDOWS; w++) {
        if (lpg[w] == EMS_NO_PAGE)
            continue;
        ems_handle_t *h = ems_get(hnd[w]);
        if (!h)
            return X86_EMM_BAD_HANDLE;
        if (lpg[w] >= h->count)
            return X86_EMM_BAD_LOGICAL;
    }
    for (uint32_t w = 0; w < X86_EMS_WINDOWS; w++) {
        if (lpg[w] == EMS_NO_PAGE) {
            ems_unmap_window(w);
            continue;
        }
        ems_handle_t *h = ems_get(hnd[w]);
        if (ems_map_window(w, hnd[w], lpg[w],
                           (uint16_t)(h->first + lpg[w])) != 0)
            return X86_EMM_SOFT_ERR;
    }
    return X86_EMM_OK;
}

static int ems_map_load_from(uint32_t lin)
{
    uint8_t buf[EMS_MAP_BYTES];
    uint16_t hnd[X86_EMS_WINDOWS], lpg[X86_EMS_WINDOWS];
    if (x86_guest_copy_out(buf, lin, sizeof(buf)) != sizeof(buf))
        return X86_EMM_SOFT_ERR;
    for (uint32_t w = 0; w < X86_EMS_WINDOWS; w++) {
        hnd[w] = (uint16_t)(buf[w * 4 + 0] | (buf[w * 4 + 1] << 8));
        lpg[w] = (uint16_t)(buf[w * 4 + 2] | (buf[w * 4 + 3] << 8));
    }
    return ems_map_apply(hnd, lpg);
}

/* ---- the service --------------------------------------------------------- */

int x86_ems_int67(void)
{
    uint8_t func = (uint8_t)(cpu_state_ptr->regs[0] >> 8);
    uint8_t al   = (uint8_t)cpu_state_ptr->regs[0];
    uint16_t bx  = (uint16_t)cpu_state_ptr->regs[3];
    uint16_t dx  = (uint16_t)cpu_state_ptr->regs[2];

    x86_ems_calls++;
    if (!x86_ems_present_v)
        return ems_err(X86_EMM_HARD_ERR);

    switch (func) {
    case 0x40:                                  /* get manager status */
        return ems_ok();

    case 0x41:                                  /* get page frame segment */
        x86_set_bx(X86_EMS_FRAME_SEG);
        return ems_ok();

    case 0x42:                                  /* get unallocated / total */
        x86_set_bx((uint16_t)ems_free_pages());
        x86_set_dx((uint16_t)ems_pages);
        return ems_ok();

    case 0x5A:                                  /* allocate standard / raw pages */
        /* EMS 4.0: as 43h, except that zero pages is a legal request (a
           handle to grow later with 51h). Raw pages are standard pages here. */
        if (al > 1)
            return ems_err(X86_EMM_BAD_SUBFUNC);
        /* fall through */
    case 0x43: {                                /* allocate pages */
        if (bx == 0 && func == 0x43)
            return ems_err(X86_EMM_ZERO_PAGES);
        if (bx > ems_pages)
            return ems_err(X86_EMM_TOO_MANY);
        unsigned i;
        for (i = 0; i < X86_EMS_HANDLES; i++)
            if (!ems_h[i].used)
                break;
        if (i == X86_EMS_HANDLES)
            return ems_err(X86_EMM_NO_HANDLES);
        if (bx > ems_free_pages())
            return ems_err(X86_EMM_NO_PAGES);
        uint32_t off = ems_find_gap(bx);
        const int split = off == EMS_NO_OFF;    /* free, but in pieces */
        ems_h[i].used = 1;
        ems_h[i].saved = 0;
        ems_h[i].first = (uint16_t)(split ? ems_pages : off);
        ems_h[i].count = split ? 0 : bx;
        memset(ems_h[i].name, 0, sizeof ems_h[i].name);
        ems_account();
        x86_set_dx((uint16_t)(i + 1));
        if (split) {                    /* an empty handle, grown to BX */
            if (x86_ems_make_room(&ems_h[i], bx) != 0) {
                ems_h[i].used = 0;
                return ems_err(X86_EMM_SOFT_ERR);
            }
            ems_h[i].count = bx;
            ems_account();
        }
        return ems_ok();
    }

    case 0x44: {                                /* map a page into a window */
        if (al >= X86_EMS_WINDOWS)
            return ems_err(X86_EMM_BAD_PHYSICAL);
        ems_handle_t *h = ems_get(dx);
        if (!h)
            return ems_err(X86_EMM_BAD_HANDLE);
        if (bx == EMS_NO_PAGE) {                /* the documented unmap */
            ems_unmap_window(al);
            return ems_ok();
        }
        if (bx >= h->count)
            return ems_err(X86_EMM_BAD_LOGICAL);
        if (ems_map_window(al, dx, bx, (uint16_t)(h->first + bx)) != 0)
            return ems_err(X86_EMM_SOFT_ERR);
        x86_ems_maps++;
        return ems_ok();
    }

    case 0x45: {                                /* deallocate pages */
        ems_handle_t *h = ems_get(dx);
        if (!h)
            return ems_err(X86_EMM_BAD_HANDLE);
        if (h->saved)
            return ems_err(X86_EMM_SAVE_STATE);
        /* Any window still showing this handle's memory has to let go of its
           pins FIRST -- otherwise the pages stay pinned for the life of the
           title and the pool loses four frames per leaked handle. */
        for (uint32_t w = 0; w < X86_EMS_WINDOWS; w++)
            if (win_lpage[w] != EMS_NO_PAGE && win_handle[w] == dx)
                ems_unmap_window(w);
        h->used = 0;
        h->count = 0;
        ems_account();
        return ems_ok();
    }

    case 0x46:                                  /* get version */
        /* 3.2 in BCD, and the function set below is the 3.2 set plus the 4.0
           calls titles were found making (50h, 53h, 57h). See x86_ems.h for
           why claiming 4.0 for everyone would be worse than useless; a title
           that refuses 3.2 (Master of Orion) gets 4.0 from its .cfg. */
        x86_set_al(ems_version);
        return ems_ok();

    case 0x47: {                                /* save page map */
        ems_handle_t *h = ems_get(dx);
        if (!h)
            return ems_err(X86_EMM_BAD_HANDLE);
        if (h->saved)
            return ems_err(X86_EMM_SAVE_DONE);
        for (uint32_t w = 0; w < X86_EMS_WINDOWS; w++) {
            h->save_h[w] = win_handle[w];
            h->save_l[w] = win_lpage[w];
        }
        h->saved = 1;
        return ems_ok();
    }

    case 0x48: {                                /* restore page map */
        ems_handle_t *h = ems_get(dx);
        if (!h)
            return ems_err(X86_EMM_BAD_HANDLE);
        if (!h->saved)
            return ems_err(X86_EMM_NO_SAVE);
        uint8_t rc = (uint8_t)ems_map_apply(h->save_h, h->save_l);
        h->saved = 0;
        return rc == X86_EMM_OK ? ems_ok() : ems_err(rc);
    }

    case 0x4B:                                  /* get handle count */
        /* Handle 0 is the driver's own and is never issued, so it counts. */
        x86_set_bx((uint16_t)(x86_ems_handles_used + 1u));
        return ems_ok();

    case 0x4C: {                                /* pages owned by a handle */
        ems_handle_t *h = ems_get(dx);
        if (!h)
            return ems_err(X86_EMM_BAD_HANDLE);
        x86_set_bx(h->count);
        return ems_ok();
    }

    case 0x4D: {                                /* pages owned by ALL handles */
        uint32_t lin = cpu_state_ptr->segs[0].base
                       + (cpu_state_ptr->regs[7] & 0xFFFFu);   /* ES:DI */
        uint16_t n = 0;
        for (unsigned i = 0; i < X86_EMS_HANDLES; i++) {
            uint8_t e[4];
            if (!ems_h[i].used)
                continue;
            e[0] = (uint8_t)(i + 1); e[1] = 0;
            e[2] = (uint8_t)ems_h[i].count;
            e[3] = (uint8_t)(ems_h[i].count >> 8);
            if (x86_guest_copy_in(lin + n * 4u, e, 4) != 4)
                return ems_err(X86_EMM_SOFT_ERR);
            n++;
        }
        x86_set_bx(n);
        return ems_ok();
    }

    case 0x4E:                                  /* get / set the page map */
        switch (al) {
        case 0x00: {                            /* get, to ES:DI */
            uint32_t lin = cpu_state_ptr->segs[0].base
                           + (cpu_state_ptr->regs[7] & 0xFFFFu);
            if (ems_map_save_to(lin) != 0)
                return ems_err(X86_EMM_SOFT_ERR);
            return ems_ok();
        }
        case 0x01: {                            /* set, from DS:SI */
            uint32_t lin = cpu_state_ptr->segs[3].base
                           + (cpu_state_ptr->regs[6] & 0xFFFFu);
            uint8_t rc = (uint8_t)ems_map_load_from(lin);
            return rc == X86_EMM_OK ? ems_ok() : ems_err(rc);
        }
        case 0x02: {                            /* get to ES:DI, set from DS:SI */
            uint32_t dst = cpu_state_ptr->segs[0].base
                           + (cpu_state_ptr->regs[7] & 0xFFFFu);
            uint32_t src = cpu_state_ptr->segs[3].base
                           + (cpu_state_ptr->regs[6] & 0xFFFFu);
            if (ems_map_save_to(dst) != 0)
                return ems_err(X86_EMM_SOFT_ERR);
            uint8_t rc = (uint8_t)ems_map_load_from(src);
            return rc == X86_EMM_OK ? ems_ok() : ems_err(rc);
        }
        case 0x03:                              /* size of the map, in bytes */
            x86_set_al(EMS_MAP_BYTES);
            return ems_ok();
        default:
            x86_ems_unhandled = 0x4E00u | al;
            return ems_err(X86_EMM_BAD_SUBFUNC);
        }

    case 0x4F: {                                /* partial page map */
        /*
         * EMS 4.0, Kyrandia 2's next call once AH=50h worked. The format is
         * driver defined like 4Eh's: a word holding the mask of the windows
         * saved, then the full 4Eh map. A restore changes ONLY the windows in
         * the mask -- the rest are re-applied as they stand now, which is
         * what "partial" promises.
         */
        if (al == 0x02) {
            x86_set_al((uint8_t)(2u + EMS_MAP_BYTES));
            return ems_ok();
        }
        uint32_t src = cpu_state_ptr->segs[3].base
                       + (cpu_state_ptr->regs[6] & 0xFFFFu);
        if (al == 0x00) {
            uint16_t list[1 + X86_EMS_WINDOWS];
            if (x86_guest_copy_out(list, src, 2) != 2)
                return ems_err(X86_EMM_SOFT_ERR);
            if (list[0] > X86_EMS_WINDOWS)
                return ems_err(X86_EMM_BAD_PHYSICAL);
            if (list[0] && x86_guest_copy_out(list + 1, src + 2, list[0] * 2u)
                               != list[0] * 2u)
                return ems_err(X86_EMM_SOFT_ERR);
            uint16_t mask = 0;
            for (uint32_t i = 1; i <= list[0]; i++) {
                uint16_t d = (uint16_t)(list[i] - X86_EMS_FRAME_SEG);
                if (list[i] < X86_EMS_FRAME_SEG || (d % (X86_EMS_PAGE_SIZE >> 4))
                    || d / (X86_EMS_PAGE_SIZE >> 4) >= X86_EMS_WINDOWS)
                    return ems_err(X86_EMM_BAD_PHYSICAL);
                mask |= (uint16_t)(1u << (d / (X86_EMS_PAGE_SIZE >> 4)));
            }
            uint32_t dst = cpu_state_ptr->segs[0].base
                           + (cpu_state_ptr->regs[7] & 0xFFFFu);
            if (x86_guest_copy_in(dst, &mask, 2) != 2 || ems_map_save_to(dst + 2))
                return ems_err(X86_EMM_SOFT_ERR);
            return ems_ok();
        }
        if (al == 0x01) {
            uint8_t buf[2 + EMS_MAP_BYTES];
            uint16_t hnd[X86_EMS_WINDOWS], lpg[X86_EMS_WINDOWS];
            if (x86_guest_copy_out(buf, src, sizeof(buf)) != sizeof(buf))
                return ems_err(X86_EMM_SOFT_ERR);
            uint16_t mask = (uint16_t)(buf[0] | (buf[1] << 8));
            for (uint32_t w = 0; w < X86_EMS_WINDOWS; w++) {
                const uint8_t *e = buf + 2 + w * 4;
                if (mask & (1u << w)) {
                    hnd[w] = (uint16_t)(e[0] | (e[1] << 8));
                    lpg[w] = (uint16_t)(e[2] | (e[3] << 8));
                } else {
                    hnd[w] = win_handle[w];
                    lpg[w] = win_lpage[w];
                }
            }
            uint8_t rc = (uint8_t)ems_map_apply(hnd, lpg);
            return rc == X86_EMM_OK ? ems_ok() : ems_err(rc);
        }
        x86_ems_unhandled = 0x4F00u | al;
        return ems_err(X86_EMM_BAD_SUBFUNC);
    }

    case 0x57: {                                /* move / exchange a region */
        /*
         * EMS 4.0; Kyrandia 2 moves its scenes in and out of EMS with it, and
         * refused with 84h it quit to text mode at "Start a new game". A
         * handle's pages are contiguous in the backing store (ems_find_gap),
         * so an expanded address is ONE linear address and the copy needs no
         * page walk. Conventional memory includes the frame, which the fold
         * resolves to the same backing -- a move through a mapped window and
         * one through the handle agree.
         *
         * DS:SI: dd length; then source and destination, each db type
         * (0 conventional, 1 expanded), dw handle, dw offset, dw seg/page.
         */
        if (al > 1)
            return ems_err(X86_EMM_BAD_SUBFUNC);
        uint8_t d[18];
        uint32_t src = cpu_state_ptr->segs[3].base
                       + (cpu_state_ptr->regs[6] & 0xFFFFu);
        if (x86_guest_copy_out(d, src, sizeof(d)) != sizeof(d))
            return ems_err(X86_EMM_SOFT_ERR);
        uint32_t len = (uint32_t)d[0] | ((uint32_t)d[1] << 8)
                       | ((uint32_t)d[2] << 16) | ((uint32_t)d[3] << 24);
        if (len > 0x100000u)
            return ems_err(0x96u);
        uint32_t lin[2];
        for (uint32_t s = 0; s < 2; s++) {
            const uint8_t *e = d + 4 + s * 7;
            uint16_t hnd = (uint16_t)(e[1] | (e[2] << 8));
            uint16_t off = (uint16_t)(e[3] | (e[4] << 8));
            uint16_t sp  = (uint16_t)(e[5] | (e[6] << 8));
            if (e[0] == 0) {
                lin[s] = ((uint32_t)sp << 4) + off;
                if (lin[s] + len > 0x100000u)
                    return ems_err(0xA2u);
            } else if (e[0] == 1) {
                ems_handle_t *h = ems_get(hnd);
                if (!h)
                    return ems_err(X86_EMM_BAD_HANDLE);
                if (off >= X86_EMS_PAGE_SIZE)
                    return ems_err(0x95u);
                if (sp >= h->count)
                    return ems_err(X86_EMM_BAD_LOGICAL);
                if ((uint32_t)sp * X86_EMS_PAGE_SIZE + off + len
                        > (uint32_t)h->count * X86_EMS_PAGE_SIZE)
                    return ems_err(0x93u);
                lin[s] = (X86_EMS_BACK_PAGE << 12)
                         + ((uint32_t)h->first + sp) * X86_EMS_PAGE_SIZE + off;
            } else {
                return ems_err(0x98u);
            }
        }
        int overlap = lin[0] < lin[1] + len && lin[1] < lin[0] + len && len;
        if (al == 1 && overlap)
            return ems_err(0x97u);
        uint8_t a[128], b[128];
        if (al == 0) {
            /* memmove: walk backwards when the destination is above an
               overlapping source, or the copy reads its own output. */
            int back = overlap && lin[1] > lin[0];
            for (uint32_t done = 0; done < len; ) {
                uint32_t n = len - done > sizeof(a) ? sizeof(a) : len - done;
                uint32_t o = back ? len - done - n : done;
                if (x86_guest_copy_out(a, lin[0] + o, n) != n
                    || x86_guest_copy_in(lin[1] + o, a, n) != n)
                    return ems_err(X86_EMM_SOFT_ERR);
                done += n;
            }
        } else {
            for (uint32_t o = 0; o < len; ) {
                uint32_t n = len - o > sizeof(a) ? sizeof(a) : len - o;
                if (x86_guest_copy_out(a, lin[0] + o, n) != n
                    || x86_guest_copy_out(b, lin[1] + o, n) != n
                    || x86_guest_copy_in(lin[0] + o, b, n) != n
                    || x86_guest_copy_in(lin[1] + o, a, n) != n)
                    return ems_err(X86_EMM_SOFT_ERR);
                o += n;
            }
        }
        if (overlap)
            return ems_err(0x92u);              /* done, but it overlapped */
        return ems_ok();
    }

    case 0x50: {                                /* map/unmap MULTIPLE pages */
        /*
         * EMS 4.0, and called whatever AH=46h says: Kyrandia 2 (The Hand of
         * Fate) maps its buffers only through this. Refused with 84h it went
         * on drawing into an UNMAPPED frame -- the title logo vanished and
         * "Start a new game" stayed black (console, 2026-12-12), with
         * x86_seam_overflow counting its 32-bit stores across the filler.
         *
         * DS:SI holds CX pairs {logical page, physical page} (AL=0) or
         * {logical page, segment} (AL=1); logical FFFFh unmaps. Every pair is
         * checked BEFORE any window changes, so a bad entry leaves the map as
         * the guest had it rather than half applied.
         */
        if (al > 1)
            return ems_err(X86_EMM_BAD_SUBFUNC);
        ems_handle_t *h = ems_get(dx);
        if (!h)
            return ems_err(X86_EMM_BAD_HANDLE);
        uint16_t cx = (uint16_t)cpu_state_ptr->regs[1];
        uint32_t src = cpu_state_ptr->segs[3].base
                       + (cpu_state_ptr->regs[6] & 0xFFFFu);
        uint16_t pr[2 * X86_EMS_WINDOWS];
        if (cx > X86_EMS_WINDOWS)
            return ems_err(X86_EMM_BAD_PHYSICAL);
        if (cx && x86_guest_copy_out(pr, src, cx * 4u) != cx * 4u)
            return ems_err(X86_EMM_SOFT_ERR);
        for (uint32_t i = 0; i < cx; i++) {
            uint16_t lp = pr[2 * i], ph = pr[2 * i + 1];
            if (al == 1) {
                uint16_t d = (uint16_t)(ph - X86_EMS_FRAME_SEG);
                if (ph < X86_EMS_FRAME_SEG || (d % (X86_EMS_PAGE_SIZE >> 4)))
                    return ems_err(X86_EMM_BAD_PHYSICAL);
                ph = (uint16_t)(d / (X86_EMS_PAGE_SIZE >> 4));
                pr[2 * i + 1] = ph;
            }
            if (ph >= X86_EMS_WINDOWS)
                return ems_err(X86_EMM_BAD_PHYSICAL);
            if (lp != EMS_NO_PAGE && lp >= h->count)
                return ems_err(X86_EMM_BAD_LOGICAL);
        }
        for (uint32_t i = 0; i < cx; i++) {
            uint16_t lp = pr[2 * i], ph = pr[2 * i + 1];
            if (lp == EMS_NO_PAGE) {
                ems_unmap_window(ph);
                continue;
            }
            if (ems_map_window(ph, dx, lp, (uint16_t)(h->first + lp)) != 0)
                return ems_err(X86_EMM_SOFT_ERR);
            x86_ems_maps++;
        }
        return ems_ok();
    }

    default: {
        /* The rare EMS 4.0 calls are the EMS40 module (mods/ems40.c). */
        int mr = x86_mod_call(0x67, func, al);
        if (mr >= 0)
            return mr;
        /* Loud, like every other unimplemented service in this tree. A 4.0
           call landing here is the signal that AH=46h's 3.2 was ignored. */
        x86_ems_unhandled = func;
        if (func == 0xDE)
            x86_need = X86_NEED_VCPI;
        return ems_err(X86_EMM_BAD_FUNC);
    }
    }
}

/* EXPORTS FOR THE EMS40 MODULE (x86_ems_mod.h): aliases, so the core's own
   calls are unchanged. */
ems_handle_t *x86_ems_get(uint16_t handle) __attribute__((alias("ems_get")));
void x86_ems_account(void) __attribute__((alias("ems_account")));
uint32_t x86_ems_free_pages(void) __attribute__((alias("ems_free_pages")));
void x86_ems_unmap_window(uint32_t w) __attribute__((alias("ems_unmap_window")));
extern ems_handle_t x86_ems_h[X86_EMS_HANDLES] __attribute__((alias("ems_h")));
extern uint16_t x86_ems_win_handle[X86_EMS_WINDOWS] __attribute__((alias("win_handle")));
extern uint16_t x86_ems_win_lpage[X86_EMS_WINDOWS] __attribute__((alias("win_lpage")));
extern uint32_t x86_ems_pages __attribute__((alias("ems_pages")));
