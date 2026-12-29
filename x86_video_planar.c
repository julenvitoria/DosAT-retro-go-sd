/*
 * The planar VGA adapter -- EGA mode 0Dh and unchained 13h ("Mode Y").
 *
 * Every guest STORE that lands in the 64 KB aperture at 0xA0000 arrives here
 * instead of being written by the interpreter -- see the VGA_ST macro in
 * cpu_exec.S. The hook REPLACES the store; it is never a notification after
 * one. That is load-bearing: in an unchained write the byte the guest presents
 * is not the byte that reaches any plane, so letting the raw store happen first
 * would destroy a pixel written four stores earlier.
 *
 * ===========================================================================
 * WHAT THIS IS A PORT OF, AND THE TWO PLACES IT IMPROVES ON THE ORIGINAL
 * ===========================================================================
 *
 * The model, the arithmetic and every "do not re-propose this" note come from
 * references/8086tiny (dos_ega_cell, dos_ega_store, dos_vga_set_unchained) and
 * its design records, which are the thing to read before changing anything
 * here:
 *
 *   references/8086tiny/docs/video/11-ega-planar.md   the 0Dh write pipeline
 *   references/8086tiny/docs/video/15-mode-y.md       the unchained model
 *   docs/08_vga_mode13h.md                            our side of it
 *
 * TWO THINGS ARE BETTER HERE THAN IN THE REFERENCE, and both fall out of the
 * hook's shape rather than from cleverness:
 *
 *  1. THE LATCHES ARE EXACT FOR PLAIN READS, not only for read-modify-writes.
 *     The reference is a C interpreter whose read path never surfaced a plain
 *     load, so it could only latch where it could see a read: inside a
 *     read-modify-write store, from the DESTINATION. The APERTURE'S FOLD TRAP
 *     records the last guest read in `cpu->vga_latch` -- every load in the
 *     interpreter, at no cost to a title that never arms a planar mode, since
 *     the trap is the ADDS/BMI every access already runs (X86_FOLD_VGA_K in
 *     x86_cpu.h). It replaced VGA_LATCH, which was five instructions at 47
 *     load sites, armed or not. So `mov al,[si] / mov [di],al` -- the write
 *     mode 1 block copy that is most of the reason to unchain at all -- latches
 *     from SI, which is where the hardware latches from.
 *
 *  2. THERE IS NO SAVE/RESTORE DANCE. 15-mode-y.md section 5 ("the one thing
 *     with no analogue in 0Dh") describes saving the aperture bytes a raw store
 *     is about to destroy and putting them back, because in Mode Y the shadow
 *     address IS plane storage. We never write the raw byte at all -- the hook
 *     replaces the store -- so `dos_ega_wr_save[]` has no analogue here and is
 *     not needed. Do not reintroduce it.
 *
 * ===========================================================================
 * THE ADDRESS MODEL
 * ===========================================================================
 *
 * Planes are INTERLEAVED: plane p at plane offset a lives at `cell[4*a + p]`.
 * That is the QEMU/TinyEMU convention, reached via tiny386's vga.c, and it
 * earns its place twice -- you allocate four times what is USED rather than
 * four times the window, and all four planes of one group are a single aligned
 * 32-bit load, which is what makes the blit cheap on a Cortex-M7.
 *
 * Mode 0Dh: window offset == plane offset. A guest read is served from the
 * bottom 16 KB of the aperture, held permanently equal to what a read must
 * return (the "read shadow"), so reads cost nothing on the hot path.
 *
 * Mode Y: pixel (x,y) is plane x&3 at plane offset y*80 + (x>>2), and
 *
 *     4 * (y*80 + (x>>2)) + (x&3)  ==  320*y + x
 *
 * so the interleaved store IS what a chained blit already wanted, and the
 * de-interleaving blit is the identity at the standard geometry. The four
 * squashed copies were never in the blit; they were the core storing plane
 * data through a chained write path.
 *
 * A MODE-Y PAGE IS STILL 64,000 BYTES. Unchaining does not shrink a page, it
 * makes three more of them addressable -- and that is the thing that does not
 * fit. Two real pages is 195,072 bytes; a full card is 262,144. We have the
 * 64 KB aperture and 32 KB of arena. So plane offsets are FOLDED into one
 * page's worth of storage and a page flip is a no-op; see the fold in
 * vga_cell() and the limits recorded in docs/08_vga_mode13h.md section 4.
 *
 * DO NOT "FIX" THE ALIASING WITHOUT BRINGING ~192 KB WITH YOU.
 */

#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include "cutils.h"
#include "x86_cpu.h"
#include "x86_video_planar.h"
#include "x86_vprof.h"

/* ---------------------------------------------------------------------------
 * NEGATIVE CONTROLS. Each one compiles a specific bug back in and each is
 * REQUIRED to fail tests/test_video.py's Mode Y arm -- a check that still
 * passes with the bug present is not a check. Defaults are all 0; the two that
 * live in the blit are in x86_video.c.
 */
#ifndef X86_MODEY_CORE_NEGCTL
#define X86_MODEY_CORE_NEGCTL 0     /* chain-4 inert: the pre-fix core        */
#endif
#ifndef X86_MODEY_PAGE_NEGCTL
#define X86_MODEY_PAGE_NEGCTL 0     /* fixed 16 KB mask, cache inside the     */
#endif                              /* alias -- the state before the stride   */
                                    /* work                                   */
/* The presentation policy's control is the reference's own switch,
   -DX86_MODEY_PRESENT_ON_FLIP=0, defined with the policy further down. The
   three that used to live here -- TIMER, QUIET and BACKOFF -- were controls for
   three successive LOCAL inventions and went with them. */

/* The VGA aperture's fold trap. 0 is its NEGATIVE CONTROL: the sentinel is
   never installed, so no aperture read traps and cpu->vga_latch is never
   recorded -- every latch-fed write mode then draws from stale latches and
   tests/test_video.py's Mode Y and 0Dh arms must fail. See fold_trap_set(). */
#ifndef X86_VGA_FOLD_TRAP
#define X86_VGA_FOLD_TRAP 1
#endif

/* Plane offsets alias into one 16 KB page: 4 * 0x4000 == 0x10000, the aperture
   exactly. A 320x200 page needs 16,000 of those 16,384, so the top 384 are
   never displayed and act as scratch. */
#define X86_MODEY_PLANE  X86_MODEY_PLANE_OFFSETS
#define X86_MODEY_MASK   (X86_MODEY_PLANE - 1u)

/*
 * THE PAGE STRIDE IS NOT 16 KB, AND ASSUMING IT WAS IS WHAT BROKE WOLF3D.
 *
 * `a & 0x3FFF` aliases pages only if the guest spaces them 16,384 plane offsets
 * apart. Measured on the reference port, WOLF3D does not: its display start
 * cycles 0x0000 -> 0x4100 -> 0x8200, so its page is 80 x 208 = 16,640 offsets
 * -- the id Galaxy engine's SCREENSIZE -- and 0x4100 & 0x3FFF == 0x0100. Under
 * a mask every page lands 256 offsets (3.2 scanlines) off its neighbour, which
 * is both the "first frame was perfect and then it overwrote itself" report
 * (a full-page latch copy becomes a copy of the page onto itself, shifted) and
 * the "stepped vertical slabs" one (consecutive frames fold differently).
 *
 * So the stride is LEARNED from the only place a guest ever states it: the
 * distance between two display starts it programs. Bounded on both sides,
 * because a Sequencer-walking probe and a smooth-scroll title write that
 * register too. A page must hold the 200 displayed rows (16,000 offsets), and
 * past 20,480 we could not store the displayed part anyway -- which is what
 * rejects WOLF3D's own 0x0000 <-> 0x8000 signon pair while accepting 0x4100.
 * The SMALLEST accepted distance wins, so a first wrong guess is corrected
 * rather than latched.
 */
#define X86_MODEY_PGMIN  16000u     /* 200 rows x 80 offsets                  */
#define X86_MODEY_PGMAX  20480u     /* 256 rows; past this we could not store */

/*
 * THE OFF-SCREEN CACHE BASE IS A CONSTANT, AND THAT IS DELIBERATE.
 *
 * 0xC300 is 3 x 16,640 -- the first offset past a three-page 80x208 layout,
 * the number the Galaxy engines call FREESTART, and exactly where WOLF3D's
 * off-screen writes start. It is NOT derived from the learned stride: that was
 * built in the reference and it MANGLES THE STATUS BAR, because the tiles are
 * cached before the first flip and read back after, so the base moves under
 * stored data. And it is not 0xC000 either -- page 2 of a 16,640 layout runs to
 * 0xC300, so a cache starting at 0xC000 eats that page's last four displayed
 * rows, which the reference's own test caught as 512 wrong pixels.
 */
#define X86_MODEY_CACHE  0xC300u

/*
 * THE STRIDE ASSUMED UNTIL THE GUEST FLIPS, AND WHY IT IS 16,640.
 *
 * Learning is TOO LATE FOR THE FURNITURE. WOLF3D's DrawPlayScreen paints the
 * border and the status bar into all three pages BEFORE PlayLoop flips for the
 * first time, so whatever stride is assumed at that moment is baked into stored
 * pixels that are never redrawn. Measured on the reference: at 16,384 the
 * status bar comes out as three copies stepped 3 rows and 64 pixels apart and
 * stays that way for the level; at 16,640 the frame is pixel-identical to a
 * 256 KB reference card. That is a measurement, not a principle -- a title
 * spacing its pages 16,384 apart is displaced until its first flip corrects the
 * value downward. -DX86_MODEY_PAGE0=<n> overrides it, and the POSITIVE control
 * in tests/test_video.py builds 16384 to prove the learning actually runs.
 */
#ifndef X86_MODEY_PAGE0
#define X86_MODEY_PAGE0 16640u
#endif

/* ---- state ---------------------------------------------------------------
 *
 * Small on purpose: this is .bss on a target with ~4.5 KB of headroom.
 */

/* Host base of the guest 0xA0000 aperture, or NULL. Owned here rather than in
   x86_video.c so the hook has no dependency on the renderer, but SET there --
   x86_video_set_aperture() is the single place the aperture is decided. */
uint8_t *x86_vga_planar_aperture;

volatile uint32_t x86_vga_planar_stores;
/*
 * Stores by WRITE CLASS. Two jobs, and it needs both.
 *
 * On a target it says which idiom a title's frame is actually made of, which
 * is the only honest way to argue that a fast path is worth its risk. At tier
 * 1 it is COVERAGE: tests/test_video.py requires all three to be non-zero, so
 * "Mode Y 64000/64000 exact" is a statement about the fast paths and not only
 * about the general one that happened to run. A fast path the suite never
 * enters is a fast path with no oracle, and this area has shipped those.
 */
volatile uint32_t x86_vga_planar_cls_plane;
volatile uint32_t x86_vga_planar_cls_plane1;
volatile uint32_t x86_vga_planar_cls_copy;
volatile uint32_t x86_vga_planar_cls_general;
volatile uint32_t x86_vga_planar_lost;
volatile uint32_t x86_vga_modey_flips;
volatile uint32_t x86_vga_modey_page = X86_MODEY_PAGE0;

/* `[video] vga_stride` (src/main.c overrides this): the stride assumed from
   the arming until the title's flips state its own. */
__attribute__((weak)) uint32_t x86_video_modey_page0(void)
{
    return X86_MODEY_PAGE0;
}
volatile uint32_t x86_vga_modey_armed;
volatile uint32_t x86_vga_ega_armed;
volatile uint32_t x86_vga_ega_refused;
volatile uint32_t x86_vga_latch_loads;
/*
 * WHAT `x86_vga_planar_lost` IS ACTUALLY COUNTING. It conflated three unrelated
 * discards into one number, and 18,944 of them measured on hardware could not
 * be attributed to any of them. They are split now, because the reference's own
 * account of this region is a per-source measurement (15-mode-y.md, "Cost of
 * the discard: 2,688 of 59,616 cache latch loads, all in one cold one-off
 * region at 0xE100-0xECFF") and one lump sum cannot be compared with it.
 *
 *   _CACHE  a store past the end of the off-screen cache that was actually
 *           fitted (x86_vga_modey_cache_offs above 0xC300; 0xE300 with the old
 *           fixed 8,192). The reference measured this region as cold and
 *           one-off, and rebuilding with a 48 KB cache gave a byte-identical
 *           frame, so a LARGE number here that keeps CLIMBING during gameplay
 *           would contradict the reference and is the first thing to look at.
 *   _TAIL   a store in a page's rows 205+ (offsets 16,384..stride-1 of each of
 *           the three pages). 768 offsets per full pass over the card; never
 *           displayed by construction.
 *   _NOCACHE the arena refused the cache block, so the WHOLE 0xC300..0xE2FF
 *           region is being thrown away. This is a configuration failure, not a
 *           layout one, and it is silent without this counter.
 */
volatile uint32_t x86_vga_modey_lost_cache;
volatile uint32_t x86_vga_modey_lost_tail;
volatile uint32_t x86_vga_modey_lost_nocache;
/* Host-visible proof that the off-screen cache is CLAIMED and non-NULL: this is
   X86_MODEY_CACHE_OFFSETS when it is live and 0 when the arena refused it. */
volatile uint32_t x86_vga_modey_cache_offs;
/*
 * The HIGHEST window offset a store was thrown away at, and the lowest one
 * above the cache. "How much cache does this title need?" cannot be answered
 * by a discard COUNT -- 16,896 discards is the same number whether they are all
 * one offset past the end or spread over 8 KB -- and sizing the cache by
 * guessing is what left Wolf3D's pictures as noise through two attempts. These
 * two say exactly where to put the top of the cache: it must reach _hi + 1.
 */
/* How many of the three Mode Y display pages have storage of their OWN: 1 is
   the aliased fold (all three on top of each other), 3 is the real card. */
volatile uint32_t x86_vga_modey_pages = 1;
/* Cells resolved to page 1 or 2 that had to fall back onto page 0's storage.
   THE LOUD COUNTER: a run with x86_vga_modey_pages < 3 and this climbing is the
   guest drawing over the frame it is displaying, which is exactly the corrupted
   Wolf3D gameplay picture. Zero when the donation was funded. */
volatile uint32_t x86_vga_modey_alias_hits;
volatile uint32_t x86_vga_modey_lost_hi;
volatile uint32_t x86_vga_modey_lost_lo = 0xFFFFFFFFu;
volatile uint32_t x86_vga_latch_miss;

static uint8_t  *ega_planes;        /* 0Dh interleaved plane storage (arena) */
static uint32_t  ega_plane_size;    /* plane OFFSETS the card has fitted, total */
/* THE CARD MAY BE IN TWO PIECES. Offsets [0, ega_size1) live at ega_planes
   (the arena's own block), [ega_size1, ega_plane_size) at ega_planes2 (a
   block in frames the pager lent). An arena claim cannot span regions, so a
   one-piece 64 KB card had to come entirely out of donated frames -- 64 of
   them, more than a Galaxy-engine title's working set can spare -- while two
   pieces need only what the arena is short of (~29). */
static uint8_t  *ega_planes2;
static uint32_t  ega_size1;

/*
 * THE VIRTUAL CARD. A real EGA has 64 KB per plane; this card has whatever the
 * arena (plus a pager loan) could fit, ~46 K offsets on the shipping layouts.
 * A title that scrolls its pages round the whole plane -- the Galaxy engine,
 * Keen 4 -- therefore lost every store past the fitted size: measured at tier
 * 2, 30% of KEEN4's planar stores, seen as a white world map and a black top
 * half in the levels whenever the display start wandered up there.
 *
 * But it never USES 64 KB at once. Sampled at tier 2 in KEEN4's first level,
 * the pages (256 offsets) it touched in the last 4 s came to 92 -- 23.5 K
 * offsets -- in three windows that slide with the scroll. So the card is now
 * addressed through a page table: plane offset a lives in the 1 KB physical
 * page ega_ptab[a >> 8], or nowhere.
 *
 *   - It starts as the IDENTITY of the old layout: offsets below the card
 *     size map exactly where they always did, so a title whose footprint fits
 *     sees no change at all.
 *   - A store to an unmapped page RECYCLES the stalest mapped page -- one not
 *     written, latch-read or displayed for EGA_STALE_FRAMES presented frames.
 *     If none is that stale the store is discarded, as before. Within one
 *     frame nothing ages, which is why the harness's card-bound arm (a whole
 *     program run before the first blit) still sees its discards.
 *   - Recycled data is lost the way past-the-card data always was: it reads
 *     back as zero.
 *
 * The table (256 pointers) and the page stamps (256 x 16 bit) are 1.5 KB that
 * live in the TOP of the aperture, which 0Dh does not otherwise use: guest
 * reads above the 16 KB shadow already return nothing meaningful (zero), and
 * now return table bytes in that last 1.5 KB. Nothing in RAM_EMU pays for it.
 */
#define EGA_VPAGES        256u
#define EGA_VPAGE_BYTES   1024u           /* 256 cells of 4 plane bytes   */
#ifndef EGA_STALE_FRAMES
#define EGA_STALE_FRAMES  30u
#endif
/* Graded by scripts/run_planar_controls.py through tests/test_video.py
   --vcard-only, which must FAIL with each compiled in:
     1  the blit does not mark the displayed window, so a page the panel is
        showing can be recycled under it
     2  no staleness threshold, so a page still in use this frame is recycled
     3  no lossless reuse of an all-zero page, so a clear-then-draw inside one
        frame is discarded (Keen 4's black map)
     4  a returned second piece is dropped wholesale, not evacuated */
#ifndef X86_EGA_VCARD_NEGCTL
#define X86_EGA_VCARD_NEGCTL 0
#endif
#define EGA_VT_BYTES      (EGA_VPAGES * 4u + EGA_VPAGES * 2u)
/*
 * THE READ SHADOW COVERS THE WHOLE WINDOW BUT THE TABLE: 0..0xF9FF. It was the
 * bottom 16 KB only, and every guest read above that returned zero -- which is
 * where Keen 4's black boxes round its sprites came from: the Galaxy engine
 * draws a masked sprite by READING each plane of the background (`mov al,
 * es:[di] / and al,mask / or al,shape`), and up there the background read as
 * black. A full rebuild used to cost a byte computation per offset; it is now
 * a word per four offsets over the MAPPED pages only (see ega_shadow_rebuild),
 * so the cost follows the card, not the window.
 */
/*
 * AND NOW THE TABLE IS NOT IN THE WINDOW AT ALL (2026-11-21), when the host has
 * 1.5 KB for it. With it at the top of the aperture a guest READ of A000:FA00
 * and up returned the table's own bytes -- pointers -- and Keen 4's display
 * page wraps through there: whenever the page started above 0xC800 the masked
 * sprite draw read garbage for the rows that fell in the last 1.5 KB, and the
 * sprite got a black box with white fragments round it (owner, console; 6 to 9
 * captures of 24 while bouncing, on every core back to the oldest kept). The
 * table goes to the AHB heap (x86_io_alloc) and the shadow covers all 64 K;
 * with no allocator -- the bare-metal harness -- it stays where it was and the
 * shadow stops at 0xFA00 as before.
 *
 * ega_vt_ext must keep THIS SESSION's value across a savestate load, and
 * every region the image restores would overwrite it. ITCM is not in the
 * image, and it is RAM: the pointer lives there. (Its checksum is taken at
 * entry, before this is ever written.)
 */
#define EGA_SHADOW_TOP ((0x10000u - EGA_VT_BYTES) & ~0xFFu)       /* 0xFA00 */
static uint32_t ega_sh_offsets = EGA_SHADOW_TOP;
#define EGA_SHADOW_OFFSETS ega_sh_offsets
__attribute__((section(".itcram_hot.egavt"))) static uint8_t *ega_vt_ext = NULL;
static uint8_t ega_vt_stashed;      /* a savestate image carries the table at
                                       the top of the aperture (see below) */
static uint8_t  **ega_ptab;         /* NULL unless the card is mapped       */
static uint16_t  *ega_vstamp;       /* ega_epoch at a page's last use       */
static uint16_t   ega_epoch;        /* presented frames, mod 65,536         */
static uint16_t   ega_nofault_until;/* no fault is worth scanning before    */
static uint8_t    ega_zscan;        /* where the zero-page search resumes   */
volatile uint32_t x86_vga_ega_zero_reuse;  /* all-zero pages recycled losslessly */
volatile uint32_t x86_vga_ega_evacuated;   /* pages saved from a returned piece   */
static uint32_t   ega_shadow_zero;  /* what unmapped shadow pages hold; 0x100
                                       = unknown, so the next rebuild fills */
volatile uint32_t x86_vga_ega_remaps;
static uint8_t  *modey_cache;       /* Mode Y off-screen store (arena)       */
static uint32_t  modey_cache_offs;  /* plane offsets it holds                */
/* Real storage for Mode Y display pages 1 and 2. Page 0 is always the aperture.
   NULL means that page is still ALIASED onto page 0 -- the old behaviour, and
   the defect this whole path exists to remove. */
static uint8_t  *modey_pgstore[2];
static uint8_t  *modey_page3;      /* the flat card's fourth 16 K chunk     */

static uint32_t  modey_prev_start;
static int       modey_learned;
static uint8_t   modey_four;     /* the title has SHOWN a fourth page: MODEY_PAGE4 */

/* The Graphics Controller file, mirrored here because the write pipeline reads
   it on every store and an accessor call per byte is not free. x86_io.c remains
   the register file a GUEST reads back; this is fed from it and never the other
   way round, so there is one writer and no possibility of disagreement. */
static uint8_t   gc[16];
static uint8_t   map_mask = 0x0F;   /* Sequencer index 2                     */
static uint8_t   latch[4];

#define GC_SET_RESET     gc[0]
#define GC_EN_SET_RESET  gc[1]
#define GC_COLOR_CMP     gc[2]
#define GC_ROTATE        gc[3]
#define GC_READ_MAP      gc[4]
#define GC_MODE          gc[5]
#define GC_COLOR_DC      gc[7]
#define GC_BIT_MASK      gc[8]

/* ---------------------------------------------------------------------------
 * THE WRITE CLASS, DECIDED AT `OUT` TIME AND NOT PER STORE.
 *
 * The Sequencer and Graphics Controller only change on a port write, and a
 * guest changes them a few hundred times a frame against a few hundred
 * THOUSAND stores. The store path was re-reading five registers and branching
 * on them for every byte: measured under gwemu, WOLF3D's PC lands in
 * x86_vga_planar_store and its throughput halves the moment Mode Y arms
 * (11.6 M ips in the menus, 5.35 M in gameplay; on the device 3.0 M against
 * 1.4 M). So the whole register combination is collapsed into ONE index here,
 * recomputed only when something that feeds it is written.
 *
 * Two classes are worth naming, and they are the two idioms a planar title
 * actually spends its frame in:
 *
 *   PL_COPY   write mode 1, every plane enabled. The latched group goes back
 *             untouched -- `mov al,[si] / mov [di],al`, the page copy.
 *   PL_PLANE  write mode 0 with NO Set/Reset, Bit Mask 0xFF, no rotate and no
 *             ALU. Every plane's output is then just the CPU byte, so the
 *             store is a masked 32-bit merge of `v` into the enabled planes --
 *             and, crucially, it does not depend on the latches AT ALL, so it
 *             can skip latch_reload() and the vga_cell() lookup inside it.
 *             This is what Wolf3D's compiled scalers do, one plane at a time.
 *
 * Anything else is PL_GENERAL and goes through planar_byte() exactly as
 * before. That is the oracle: tests/test_video.py's Mode Y and 0Dh arms drive
 * all four write modes, set/reset, the ALU and partial bit masks through the
 * SAME 64,000 pixels, so a fast path that is wrong for a combination it should
 * not have claimed shows up as wrong pixels rather than as a silent win.
 */
enum { PL_GENERAL = 0, PL_COPY = 1, PL_PLANE = 2 };
static uint8_t  planar_class = PL_GENERAL;
static uint32_t planar_plane_mask32;    /* 0xFF per plane the Map Mask enables */
/*
 * THE PLANE INDEX WHEN THE MAP MASK SELECTS EXACTLY ONE, ELSE -1.
 *
 * The 32-bit masked merge below writes FOUR BYTES to produce, in the case that
 * dominates Wolf3D's frame, ONE byte of result. The plane layout is
 * pixel-major -- vga_cell() returns `base + 4*off`, so plane k of an offset is
 * a single byte at `p[k]` -- which means a single-plane write is an address
 * computation and one STRB, not a read-modify-write.
 *
 * The read half is what costs: a scaler writes a vertical column, so successive
 * stores are 80 plane offsets = 320 BYTES apart and every one of them is its
 * own cache line in AXI SRAM. The load MUST complete before the merged value
 * can be stored, so the core stalls on a line fill it did not need; a lone STRB
 * posts to the store buffer and the core walks away. That is the difference
 * between the two paths, and it is far larger than the ALU work they differ by.
 *
 * Derived at OUT time with the class, because the Map Mask is written a few
 * hundred times a frame against a few hundred thousand stores -- the same
 * argument that put planar_class here in the first place.
 */
static int8_t   planar_plane_single = -1;

static void modey_fast_update(void);
static void planar_reclass_core(void);
static void planar_reclass(void)
{
    planar_reclass_core();
    modey_fast_update();
}
static void planar_reclass_core(void)
{
    uint32_t m = 0;
    int i;

    for (i = 0; i < 4; i++)
        if (map_mask & (1u << i))
            m |= 0xFFu << (8 * i);
    planar_plane_mask32 = m;

    /* Exactly one plane: a power of two, and not zero. map_mask == 0 writes
       nothing and must NOT take the single-plane path -- it stays at -1, where
       the merge below is a no-op against a zero mask, which is correct. */
    planar_plane_single = -1;
    if (map_mask != 0u && (map_mask & (map_mask - 1u)) == 0u) {
        for (i = 0; i < 4; i++)
            if (map_mask & (1u << i))
                planar_plane_single = (int8_t)i;
    }

    if ((GC_MODE & 3u) == 1u && map_mask == 0x0Fu) {
        planar_class = PL_COPY;
        return;
    }
    if ((GC_MODE & 3u) == 0u && GC_EN_SET_RESET == 0u
        && GC_BIT_MASK == 0xFFu && (GC_ROTATE & 0x1Fu) == 0u) {
        /* Rotate AND the ALU select both live in GC_ROTATE: bits 2-0 are the
           rotate count and bits 4-3 the ALU. Testing only the rotate would
           claim an AND/OR/XOR write for a path that ignores the latch, which
           is a silent corruption of exactly the kind this area keeps
           producing. */
        planar_class = PL_PLANE;
        return;
    }
    planar_class = PL_GENERAL;
}

int x86_vga_is_unchained(void)   { return (int)x86_vga_modey_armed; }
int x86_vga_planar_active(void)  { return (int)(x86_vga_modey_armed | x86_vga_ega_armed); }

const uint8_t *x86_vga_ega_planes(void)      { return ega_planes; }
uint32_t       x86_vga_ega_plane_offsets(void) { return ega_plane_size; }
/* For the harness only: the fit arm scribbles the cache so a text buffer that
   came back holding cache bytes cannot pass by being incidentally zero. */
const uint8_t *x86_vga_modey_cache_ptr(void) { return modey_cache; }

static void ega_vmap_identity(void);
static void ega_vmap_add(uint8_t *base, uint32_t pages);
static void ega_vpage_drop(uint32_t vp);
static void ega_piece2_evacuate(void);

void x86_vga_ega_set_planes(void *p, uint32_t plane_offsets)
{
    ega_planes = (uint8_t *)p;
    ega_plane_size = p ? plane_offsets : 0u;
    ega_size1 = ega_plane_size;
    ega_planes2 = NULL;                 /* a new first piece drops the second */
    if (x86_vga_ega_armed)
        ega_vmap_identity();            /* the table must never outlive a piece */
}

/* Append the second piece (or drop it with p == NULL). Its bytes are ZEROED:
   nothing ever stored there, the offsets were past the card until now. */
void x86_vga_ega_set_planes2(void *p, uint32_t plane_offsets)
{
    if (!ega_planes)
        return;
    if (p && plane_offsets) {
        ega_planes2 = (uint8_t *)p;
        memset(ega_planes2, 0, 4u * plane_offsets);
        ega_plane_size = ega_size1 + plane_offsets;
        if (ega_ptab)                   /* armed: hand the pages out now */
            ega_vmap_add(ega_planes2, plane_offsets >> 8);
    } else {
        if (ega_ptab && ega_planes2)
            ega_piece2_evacuate();
        ega_planes2 = NULL;
        ega_plane_size = ega_size1;
    }
}

const uint8_t *x86_vga_ega_planes2(void)  { return ega_planes2; }
uint32_t       x86_vga_ega_split(void)    { return ega_size1; }

void x86_vga_modey_set_cache(void *p, uint32_t offsets)
{
    modey_cache = (uint8_t *)p;
    modey_cache_offs = p ? offsets : 0u;
    x86_vga_modey_cache_offs = modey_cache_offs;
}

/*
 * REAL PAGE STORAGE FOR PAGES 1 AND 2 -- what the alias never was.
 *
 * With one page's worth of storage, all three of WOLF3D's display starts fold
 * onto the same bytes: while the panel shows page N the raycaster is drawing
 * page N+1 over it, and the owner sees each wall rendered twice -- once in
 * perspective and once unstretched -- with the doors split and out of order.
 * The prior port measured the same thing against a real 256 KB card and wrote
 * the conclusion down: "the frame boundary composites a finished frame with a
 * half-drawn one. That is not tearing, and it is not fixed by getting the fold
 * right." Four rounds of presentation policy since have confirmed it from the
 * other side. It is not a presentation bug. It needs MEMORY, and the memory
 * comes from the pager's idle frames by way of x86_pager_donate_to_arena().
 *
 * Either or both may be NULL. A page with no storage keeps the old aliased
 * fold, which is a picture rather than a black screen -- but it is counted, in
 * x86_vga_modey_alias_hits, because "the guest silently got the alias again" is
 * indistinguishable from this defect returning.
 */
static void fold_trap_set(int on);
extern volatile uint32_t x86_vga_readfix;
void x86_vga_modey_set_pages(void *p1, void *p2)
{
    /* Page 2 without page 1 would give a layout whose middle page is the alias
       and whose last is real -- more surprising than the plain alias and no
       cheaper. Take them in order or not at all. */
    modey_pgstore[0] = (uint8_t *)p1;
    modey_pgstore[1] = p1 ? (uint8_t *)p2 : NULL;
    /* Arena memory carries whatever the last claim left in it, and these are
       displayed storage: a page that is never fully drawn would show it. */
    if (modey_pgstore[0]) memset(modey_pgstore[0], 0, 4u * X86_MODEY_PLANE);
    if (modey_pgstore[1]) memset(modey_pgstore[1], 0, 4u * X86_MODEY_PLANE);
    x86_vga_modey_pages = 1u + (modey_pgstore[0] != NULL)
                             + (modey_pgstore[1] != NULL);
    x86_vga_modey_alias_hits = 0;
    x86_vga_modey_flat = 0;            /* a new set of pages is a new layout */
    modey_page3 = NULL;                /* set after this, by its own call */
    /* THE READ FIX GOES WITH THE FLAT CARD. planar_store_flat() and the byte
       traps ask x86_vga_readfix alone and take modey_flat_cell()'s word for the
       cell: left on over pages that are gone, a store to offset a landed at
       address 4a' -- the interpreter itself, in ITCM. Hexen's loading screen
       drew its text there whenever the pager took the pages back (HardFault,
       PC 0x3E58, console 2026-12-28). */
    if (x86_vga_readfix)
        fold_trap_set(1);
    modey_fast_update();
}

/*
 * THE FLAT CARD (`[video] vga_pages = 3`).
 *
 * The page model above is Wolf3D's: three display pages 16,640 offsets apart,
 * each stored in 16,384, and an off-screen cache above 0xC300. A title that
 * SCROLLS through video memory instead -- Epic Pinball moves the display start
 * down a table taller than the screen -- treats the 64 K plane offsets as one
 * flat strip, and that model cuts it to pieces: every 16,640 offsets a band of
 * 256 is thrown away (the thin black lines across the table), and everything
 * past 0xC300 is "cache" the blit cannot show (the table went black when the
 * ball dropped to the flippers).
 *
 * Flat is the plain map, chunk = a >> 14: the aperture, the two extra pages
 * and the cache, in that order, 16,384 offsets each (X86_MODEY_CACHE_MAX; less
 * only if the arena was short, and then the top of the card has no storage). It
 * needs both extra pages; with fewer it is not turned on.
 */
volatile uint32_t x86_vga_modey_flat;

X86_UC_TEXT(x86_vga_modey_set_page3) void x86_vga_modey_set_page3(void *p)
{
    modey_page3 = (uint8_t *)p;
    if (modey_page3)
        memset(modey_page3, 0, 4u * X86_MODEY_PLANE);
    modey_fast_update();
}

static void fold_trap_set(int on);
extern volatile uint32_t x86_vga_fold_trap_armed;
static uint8_t *vga_cell(uint32_t a);
extern volatile uint32_t x86_vga_fold_trap_armed;

/* readfix's borrowed aperture bytes (see readfix_settle, below). */
static uint8_t  readfix_keep[8];
static uint32_t readfix_keep_a, readfix_keep_n;

/* Every plane byte the unchained card has, to zero: a planar mode set (12h)
   promises a blank card, and only page 0 is the aperture the 13h set clears. */
void x86_vga_modey_clear(void)
{
    readfix_keep_n = 0;                 /* the whole card is about to be zero */
    if (x86_vga_planar_aperture)
        memset(x86_vga_planar_aperture, 0, X86_VGA_APERTURE_BYTES);
    for (unsigned i = 0; i < 2u; i++)
        if (modey_pgstore[i])
            memset(modey_pgstore[i], 0, 4u * X86_MODEY_PLANE);
    if (modey_page3)
        memset(modey_page3, 0, 4u * X86_MODEY_PLANE);
    if (modey_cache)
        memset(modey_cache, 0, 4u * modey_cache_offs);
}

/* `on` 2 is the flat LAYOUT alone: no read fix-up (see fold_trap_set). */
static uint8_t modey_flat_noread;
/* ...and then the fix-up comes and goes BY ITSELF. Doom reads its screen back
   plane by plane for the melt between levels, and what it reads is what its
   status bar is repainted from: with no fix-up the bar's background came back
   as garbage (the "striped bar", 2026-12-03). A title cannot read a plane
   without choosing it, so a write to Read Map Select turns the fix-up on
   (x86_vga_planar_gc_write) and READFIX_IDLE stores in a row with no read
   turn it off again (x86_vga_slow_access). */
static uint8_t  modey_flat_auto;
static uint16_t readfix_idle;
#define READFIX_IDLE 4096u
volatile uint32_t x86_vga_readfix_enters;
void x86_vga_modey_set_flat(int on)
{
    x86_vga_modey_flat = (on && modey_pgstore[1]) ? 1u : 0u;
    modey_flat_auto = modey_flat_noread = (uint8_t)(on == 2);
    /* The flat card also READS right (below): re-install the aperture's fold
       entries in whichever form that needs. */
    if (x86_vga_fold_trap_armed)
        fold_trap_set(1);
}

/*
 * CPU READS OF THE FLAT CARD.
 *
 * A Mode Y data read of A000:a must return plane (Read Map Select) at offset a.
 * The aperture trap cannot: it hands the site the aperture byte at a, which in
 * the interleaved store is plane a&3 of offset a>>2 -- "the wrong plane, by
 * design and for want of 64 KB" (vga_cell's header). Wolf3D never reads its
 * screen; Epic Pinball does, to put back the table under the ball and under
 * its dot-matrix messages, and every restore drew yellow lines and dots along
 * the ball's path.
 *
 * So on the flat card the aperture's fold entries are a plain FOLD MISS, and
 * every access reaches x86_nor_slow_r/_w, which hand it here. A read gets a
 * pointer to eight STAGED bytes, plane rm of offsets a..a+7 (an access is at
 * most four; eight is the slack a seam check could look at), and the latch is
 * recorded as the trap would have. A write gets the plain aperture pointer, so
 * the site's VGA_ST hook runs exactly as before. Slower -- a C call per VRAM
 * access -- and only for the title whose .cfg asked for the flat card.
 */
volatile uint32_t x86_vga_readfix;
volatile uint32_t x86_vga_readfix_reads;
static uint8_t readfix_stage[8];

/*
 * A READ HANDS OUT THE WINDOW ADDRESS, NOT THE STAGE (2026-12-01).
 *
 * Every read-modify-write site in the interpreter -- `or [di],al`, ADD/AND/
 * XOR/SUB to memory, the shifts, INC/DEC, NOT/NEG -- resolves its operand with
 * the READ trap and then stores through the SAME pointer, finished by VGA_ST.
 * VGA_ST only recognises a pointer inside the aperture. Handing the site the
 * stage made the load right and the store vanish into the stage: Pinball
 * Fantasies draws the text of its options and hi-score lists with
 * `mov al,[si]` / `or [di],al`, one plane at a time, and every letter was
 * lost -- the lists stayed black (owner, 2026-12-01).
 *
 * So a read gets `ap + a`, the pointer a store would get, and the eight plane
 * bytes it must see are put THERE for the instruction. The bytes they cover
 * are interleaved storage of other offsets, so they are kept in readfix_keep
 * and put back by readfix_settle() before anything else touches the card: the
 * next aperture access (on the flat card EVERY access, store or load, comes
 * through here first), the blit and a mode-set clear. The store of the same
 * instruction runs the hook before that, which is safe because the borrowed
 * bytes are cells of offsets a/4..(a+7)/4 and the hook touches only the cells
 * of a..a+3 -- disjoint from offset 8 up. A store through the pointer never
 * lands raw -- VGA_ST replaces it with the hook -- so the stage bytes are only
 * ever read.
 */

static void readfix_settle(void)
{
    if (readfix_keep_n) {
        uint8_t *ap = x86_vga_planar_aperture;
        if (ap)
            for (uint32_t i = 0; i < readfix_keep_n; i++)
                ap[readfix_keep_a + i] = readfix_keep[i];
        readfix_keep_n = 0;
    }
}

static inline uint8_t *modey_flat_cell(uint32_t a);
static void ega_stale_access(uint32_t a);

/* What a read of offset `a` of the flat card returns: the plane Read Map Select
   names, or in read mode 1 the pixels whose colour is Color Compare's in the planes
   Color Don't Care leaves in. */
static uint8_t flat_read(uint32_t a)
{
    const uint8_t *c = vga_cell(a & 0xFFFFu);
    uint32_t i, d = 0;

    if (!c)
        return 0;
    if (!(gc[5] & 8u))
        return c[gc[4] & 3u];
    for (i = 0; i < 4u; i++)
        if (gc[7] >> i & 1u)
            d |= c[i] ^ (0u - (gc[2] >> i & 1u));
    return (uint8_t)~d;
}
int x86_vga_slow_access(uint32_t lin, int write)
{
    uint32_t a = lin - 0xA0000u;
    uint8_t *ap = x86_vga_planar_aperture;

    if (x86_vga_ega_stale && a < 0x10000u && ap && cpu_state_ptr) {
        /* 0Dh, a granule whose shadow is stale (ega_shadow_changed): rebuild
           it and hand the access the pointer the trap stub would have. A
           site that READS through it (write 0, or 2 for read-modify-write)
           records the latch, exactly as the inline stub does; a pure store
           must not. */
        const uint32_t ptr = (uint32_t)(uintptr_t)(ap + a);
        cpu_state_ptr->nor_ptr = ptr;
        if (write != 1)
            cpu_state_ptr->vga_latch = ptr;
        ega_stale_access(a);
        return 1;
    }
    if (!x86_vga_readfix || a >= 0x10000u || !ap || !cpu_state_ptr)
        return 0;
    readfix_settle();
    if (write == 1) {
        cpu_state_ptr->nor_ptr = (uint32_t)(uintptr_t)(ap + a);
        if (modey_flat_auto && ++readfix_idle >= READFIX_IDLE) {
            modey_flat_noread = 1;      /* drawing again: back to the trap */
            fold_trap_set(1);
        }
        return 1;
    }
    readfix_idle = 0;
    /* ONE BYTE (2026-12-08): mode 3 is a site that only LOADS it, and gets
       the plane byte's own cell -- nothing staged, nothing to put back; mode 4
       loads it and stores through the same pointer, and so gets the window
       address with the ONE plane byte borrowed under it. Below offset 8 the
       borrowed byte could be a cell the store hook touches (header above), so
       a mode 4 there takes the eight-byte path, as before. */
    if (write >= 3u) {
        const uint8_t *c = modey_flat_cell(a);
        const uint8_t v = flat_read(a);

        x86_vga_readfix_reads++;
        if (gc[5] & 8u)
            c = 0;                      /* no cell holds it: from the stage */
        cpu_state_ptr->vga_latch = (uint32_t)(uintptr_t)(ap + a);
        if (write == 3u) {
            readfix_stage[0] = v;
            cpu_state_ptr->nor_ptr = c ? (uint32_t)(uintptr_t)(c + (gc[4] & 3u))
                                       : (uint32_t)(uintptr_t)readfix_stage;
            return 1;
        }
        if (a >= 8u) {
            readfix_keep[0] = ap[a];
            ap[a] = v;
            readfix_keep_a = a;
            readfix_keep_n = 1;
            cpu_state_ptr->nor_ptr = (uint32_t)(uintptr_t)(ap + a);
            return 1;
        }
        x86_vga_readfix_reads--;        /* counted again below */
    }
    {
        const uint32_t rm = gc[4] & 3u;
        /* The flat card is contiguous within a 16 K-offset chunk, so a stage
           that does not cross one is ONE lookup and eight strided loads.
           Pinball Dreams reads VRAM twice as often as it writes it on a
           table, so eight vga_cell() calls per read were most of the cost. */
        const uint8_t *c0 = ((a & 0x3FFFu) <= 0x3FF8u && !(gc[5] & 8u)) ? modey_flat_cell(a) : 0;
        if (c0) {
            c0 += rm;
            readfix_stage[0] = c0[0];  readfix_stage[1] = c0[4];
            readfix_stage[2] = c0[8];  readfix_stage[3] = c0[12];
            readfix_stage[4] = c0[16]; readfix_stage[5] = c0[20];
            readfix_stage[6] = c0[24]; readfix_stage[7] = c0[28];
        } else {
            for (uint32_t i = 0; i < sizeof readfix_stage; i++)
                readfix_stage[i] = flat_read(a + i);
        }
    }
    x86_vga_readfix_reads++;
    /* Below offset 8 the borrowed bytes would include the CELL of the offset
       itself (cell a is ap + 4a), which the store hook and its latch reload
       read and write before anything settles -- the hook is in ITCM and has
       no room for the check. Those three offsets keep the old stage: a read
       is right there, a read-modify-write is not. */
    if (a < 8u) {
        cpu_state_ptr->vga_latch = (uint32_t)(uintptr_t)(ap + a);
        cpu_state_ptr->nor_ptr = (uint32_t)(uintptr_t)readfix_stage;
        return 1;
    }
    {
        const uint32_t n = (0x10000u - a < sizeof readfix_stage)
                         ? 0x10000u - a : (uint32_t)sizeof readfix_stage;
        for (uint32_t i = 0; i < n; i++) {
            readfix_keep[i] = ap[a + i];
            ap[a + i] = readfix_stage[i];
        }
        readfix_keep_a = a;
        readfix_keep_n = n;
    }
    cpu_state_ptr->vga_latch = (uint32_t)(uintptr_t)(ap + a);
    cpu_state_ptr->nor_ptr = (uint32_t)(uintptr_t)(ap + a);
    return 1;
}

/* Where flat offset `a` lives, or NULL. Plane-major cell pointer, as vga_cell.
   The fourth chunk is its own page when one was funded (vga_pages = 3), and
   the off-screen cache otherwise -- which was 768 offsets short until
   X86_MODEY_CACHE_MAX grew to the whole chunk. Epic Pinball parks the
   backgrounds of its dot-matrix messages exactly there (56 K lost stores, and
   the messages left their dots on the table), and Doom its disk icon's. */
__attribute__((always_inline)) static inline uint8_t *modey_flat_cell(uint32_t a)
{
    uint32_t c = (a >> 14) & 3u, o = a & 0x3FFFu;

    if (c == 3u) {
        if (modey_page3)
            return modey_page3 + 4u * o;
        return o < modey_cache_offs ? modey_cache + 4u * o : 0;
    }
    return (c ? modey_pgstore[c - 1u] : x86_vga_planar_aperture) + 4u * o;
}

/* The planar card seen by 13h: pixel A is byte A & ~3 of plane A & 3, not the A / 4 the
   aperture's own layout has. In place, upwards: the source is never behind. */
X86_UC_TEXT(x86_vga_modey_chain) void x86_vga_modey_chain(void)
{
    uint32_t *ap = (uint32_t *)(void *)x86_vga_planar_aperture;

    if (!ap || !x86_vga_modey_flat)
        return;
    readfix_settle();
    for (uint32_t a = 0; a < X86_VGA_APERTURE_BYTES; a += 4u) {
        const uint8_t *p = modey_flat_cell(a);
        ap[a / 4u] = p ? *(const uint32_t *)(const void *)p : 0u;
    }
}

/*
 * THE TRAPS OF A BYTE ON THE FLAT CARD, IN ITCM (2026-12-27).
 *
 * With the read fix armed the aperture is a fold miss, so every byte the title
 * stores on its screen comes through x86_nor_slow_w, every byte it loads
 * through _rb and every `or [di],al` through _rmwb. They used to reach
 * x86_vga_slow_access() past a test for watched pages (the aperture has none)
 * and three calls, the first of them into memory with no cache. Pinball
 * Fantasies puts up its letters and its table-select screen that way, and
 * those are the bursts where its music slowed down.
 *
 * What they do is x86_vga_slow_access()'s modes 1, 3 and 4, line for line.
 * Anything else goes on to x86_nor.c.
 */
#define FLAT_HOT __attribute__((section(".itcram_hot.flat"), noinline))

__attribute__((always_inline)) static inline uint32_t flat_trap(uint32_t bad)
{
    const uint32_t a = bad - 0x800A0000u;       /* 0x80000000 + lin - A0000 */

    if (a >= 0x10000u || !x86_vga_readfix || x86_vga_ega_stale
        || !x86_vga_planar_aperture || (gc[5] & 8u))
        return ~0u;
    if (readfix_keep_n == 1u) {
        x86_vga_planar_aperture[readfix_keep_a] = readfix_keep[0];
        readfix_keep_n = 0;
    } else if (readfix_keep_n) {
        readfix_settle();
    }
    return a;
}

FLAT_HOT void x86_nor_slow_w(uint32_t bad)
{
    const uint32_t a = flat_trap(bad);

    if (a == ~0u || modey_flat_auto) {
        x86_nor_trap_w(bad);
        return;
    }
    cpu_state_ptr->nor_ptr = (uint32_t)(uintptr_t)(x86_vga_planar_aperture + a);
}

FLAT_HOT void x86_nor_slow_rb(uint32_t bad)
{
    const uint32_t a = flat_trap(bad);
    const uint8_t *c;

    if (a == ~0u || !(c = modey_flat_cell(a))) {
        x86_nor_trap_rb(bad);
        return;
    }
    readfix_idle = 0;
    x86_vga_readfix_reads++;
    cpu_state_ptr->vga_latch = (uint32_t)(uintptr_t)(x86_vga_planar_aperture + a);
    cpu_state_ptr->nor_ptr = (uint32_t)(uintptr_t)(c + (gc[4] & 3u));
}

FLAT_HOT void x86_nor_slow_rmwb(uint32_t bad)
{
    const uint32_t a = flat_trap(bad);
    const uint8_t *c;
    uint8_t *p;

    if (a == ~0u || a < 8u || !(c = modey_flat_cell(a))) {
        x86_nor_trap_rmwb(bad);
        return;
    }
    p = x86_vga_planar_aperture + a;
    readfix_idle = 0;
    x86_vga_readfix_reads++;
    {
        const uint8_t v = c[gc[4] & 3u];
        readfix_keep[0] = *p;
        *p = v;
    }
    readfix_keep_a = a;
    readfix_keep_n = 1;
    cpu_state_ptr->vga_latch = (uint32_t)(uintptr_t)p;
    cpu_state_ptr->nor_ptr = (uint32_t)(uintptr_t)p;
}

/* ---------------------------------------------------------------------------
 * THE ONE PLACE THAT SAYS WHERE A PLANE BYTE LIVES.
 *
 * Aperture, off-screen cache, or nowhere. Every consumer -- the store, the
 * latch reload and the blit (through x86_vga_modey_row) -- goes through this,
 * so they cannot disagree about where a row is. The reference reached the same
 * shape only after deleting two rival helpers that had drifted apart.
 *
 * Returns a pointer to the FOUR interleaved plane bytes of `a`, or NULL when
 * this card has no memory there. NULL is not an error: a missing off-screen
 * tile must draw nothing, where an aliased one corrupts the picture.
 */
/*
 * FOUR PAGES, NOT THREE: A STRIDE OF EXACTLY 16,384 (2026-12-03).
 *
 * Dark Forces cuts the 64 K window into four equal pages -- display starts
 * 0x0000, 0x4000, 0x8000, 0xC000 -- and shows them in turn, drawing each one
 * while another is up. The three-page model put the fourth in the off-screen
 * cache, which the blit paints BLACK on purpose: the owner's console went black
 * for one game frame in four (0.4-1 s at that title's frame rate), and its
 * first 768 offsets, below the cache's base, had no storage at all
 * (x86_vga_modey_lost_tail 2,946) -- the status gauges winking on their own.
 * `[video] vga_pages = 2` did not help (still three pages); `= 3`, the flat
 * card, cost 50 pager frames and the title died loading its mission.
 *
 * So when the LEARNED stride is exactly one plane chunk, the fourth chunk is a
 * page, and it shares page 1's storage the way page 2 shares page 0's when it
 * has none of its own: two buffers under four page numbers, which is sound for
 * a title that never draws into the page it is showing -- 0 and 2 are never up
 * together, nor 1 and 3. No memory.
 *
 * ONLY ONCE THE TITLE HAS SHOWN THAT PAGE (modey_four, set by a display start
 * of 0xC000 under that stride): the same offsets are another title's
 * off-screen cache, and a page it never displays must stay one. The frame that
 * sets it is the last black one. WOLF3D's stride is 16,640 and Doom never
 * leaves three pages, so neither reaches this.
 */
#define MODEY_PAGE4(a) (modey_four && (a) >= 3u * X86_MODEY_PLANE)

/*
 * THE PAGE REDUCTION, factored out so the store path and the BLIT share it.
 *
 * Which of the three display pages window offset `a` is in, and where in that
 * page. Returns 0 when `a` has no page storage at all -- the off-screen cache,
 * or a page's tail rows 205+. Page-relative against the LEARNED stride, not an
 * AND mask: WOLF3D's is 16,640 and a mask puts every page 256 offsets off its
 * neighbour (see the stride block above).
 */
static int modey_split(uint32_t a, uint32_t *pg, uint32_t *off)
{
    uint32_t p = x86_vga_modey_page, n = 0;

    if (MODEY_PAGE4(a)) {
        /* THE FOURTH PAGE OF A FOUR-PAGE LAYOUT (see MODEY_PAGE4): page 1's
           storage, as page 2 already is page 0's when it has none of its own. */
        *pg = 1;
        *off = a - 3u * X86_MODEY_PLANE;
        return 1;
    }
    if (a >= X86_MODEY_CACHE)
        return 0;
    if (a >= 2u * p)      { a -= 2u * p; n = 2; }
    else if (a >= p)      { a -= p;      n = 1; }
    if (a >= X86_MODEY_PLANE)
        return 0;                       /* page tail, rows 205+: never shown */
    *pg = n;
    *off = a;
    return 1;
}

/* Where page `pg` actually lives. Page 0 is the aperture; 1 and 2 are their own
   storage when it was funded and page 0 again when it was not. */
static uint8_t *modey_page_base(uint32_t pg)
{
    if (pg && modey_pgstore[pg - 1u])
        return modey_pgstore[pg - 1u];
    return x86_vga_planar_aperture;
}

/* ---------------------------------------------------------------------------
 * ITCM PLACEMENT FOR THE HOT PLANAR PATH.
 *
 * MEASURED on hardware, Wolf3D in Mode Y: six of twenty-four PC samples landed
 * in x86_vga_planar_store / vga_cell / x86_vga_planar_active, all executing
 * from 0x2405xxxx -- AXI. CLAUDE.md says hot loops MUST be pinned to ITCM; the
 * interpreter is, and this path never was.
 *
 * The two move TOGETHER on purpose. ITCM is at 0x00000000 and AXI at
 * 0x24000000, far outside BL range, so every call across the boundary costs a
 * linker veneer. Moving the pair makes the interpreter's call INTO the store a
 * near call (the interpreter is already in ITCM) and keeps store -> vga_cell
 * near as well. Splitting them would trade one veneer for another.
 *
 * This is placement only: the PLANES stay in AXI, so it removes instruction
 * fetch cost, not data cost. If a measurement ever shows the remaining cost is
 * the plane accesses, this change is not the lever and should not be blamed.
 */
#define PLANAR_HOT __attribute__((section(".itcram_hot.planar")))

PLANAR_HOT static uint8_t *vga_cell(uint32_t a)
{
    uint32_t pg, off;

    if (!x86_vga_modey_armed) {
        /* Through the virtual card's page table; `a` is a 16-bit plane
           offset. An unmapped page has no storage: reads see nothing, and a
           store goes to ega_page_fault(). */
        uint8_t *pg;
        if (!ega_ptab)
            return 0;
        pg = ega_ptab[(a >> 8) & 0xFFu];
        return pg ? pg + 4u * (a & 0xFFu) : 0;
    }

#if X86_MODEY_PAGE_NEGCTL
    return x86_vga_planar_aperture + 4u * (a & X86_MODEY_MASK);
#else
    if (x86_vga_modey_flat)
        return modey_flat_cell(a & 0xFFFFu);
    if (a >= X86_MODEY_CACHE && !MODEY_PAGE4(a)) {
        a -= X86_MODEY_CACHE;
        if (a >= modey_cache_offs)
            return 0;                   /* no storage: draws nothing */
        return modey_cache + 4u * a;
    }
    /* Three pages, because that is what a Galaxy-engine layout uses; a title
       that spaces them differently loses its cache to the discard path above
       rather than corrupting a page, which is the direction to fail in. */
    if (!modey_split(a, &pg, &off))
        return 0;
    if (pg && !modey_pgstore[pg - 1u])
        x86_vga_modey_alias_hits++;     /* LOUD: drawing over the shown page */
    return modey_page_base(pg) + 4u * off;
#endif
}

uint32_t x86_vga_modey_row(uint32_t a)
{
    const uint8_t *base = x86_vga_planar_aperture;
    const uint8_t *c;

    if (readfix_keep_n)
        readfix_settle();

    if (!base)
        return ~0u;
    c = vga_cell(a);
    if (!c || c < base || c >= base + X86_VGA_APERTURE_BYTES)
        return ~0u;
    return (uint32_t)(c - base) / 4u;
}

/*
 * The blit's half of the address model, in POINTER form.
 *
 * x86_vga_modey_row() cannot serve a real page-1 or page-2 row: it answers in
 * offsets from the aperture, and those pages are not in the aperture any more.
 * This is the same reduction -- modey_split(), shared with vga_cell() -- so the
 * blit and the store path still cannot disagree about where a row is, which is
 * the whole reason the reference deleted its two rival helpers.
 *
 * Returns 0 when the row has no page storage (off-screen cache, or a page tail
 * that is never displayed), which the blit paints BLACK so a mis-learned layout
 * is visible rather than merely plausible.
 */
int x86_vga_modey_row_at(uint32_t a, const uint8_t **base, uint32_t *off)
{
    uint32_t pg, o;

    if (readfix_keep_n)
        readfix_settle();

    if (!x86_vga_planar_aperture || !x86_vga_modey_armed)
        return 0;
#if X86_MODEY_PAGE_NEGCTL
    /* The fixed-mask negative control has to reach the BLIT too, or the arm
       that requires it to fail is testing only the store path. */
    (void)pg; (void)o;
    *base = x86_vga_planar_aperture;
    *off  = a & X86_MODEY_MASK;
    return 1;
#else
    if (x86_vga_modey_flat) {
        /* `base` + 4*`off` is the cell; a row that crosses a 16 K chunk is
           finished by the blit through a second call (see blit_vga13). */
        uint8_t *c = modey_flat_cell(a & 0xFFFFu);
        if (!c)
            return 0;
        *base = c - 4u * (a & 0x3FFFu);
        *off  = a & 0x3FFFu;
        return 1;
    }
    if (!modey_split(a, &pg, &o))
        return 0;
    *base = modey_page_base(pg);
    *off  = o;
    return 1;
#endif
}

/* ---------------------------------------------------------------------------
 * READS (mode 0Dh only).
 *
 * What a guest read at plane offset `a` must return, for the CURRENT read mode.
 * This is the ONLY definition of what the shadow holds, so the shadow is
 * correct under read mode 1 (colour compare) rather than silently handing back
 * plane bytes.
 *
 * MODE Y HAS NO SHADOW and cannot have one: the planes ARE the aperture. A
 * guest data read of A000:a there returns aperture[a], i.e. plane a&3 at plane
 * offset a>>2 -- the wrong plane, by design and for want of 64 KB. Latch loads
 * stay exact, and latch copies are the idiom that matters; a title that reads
 * pixels back for collision detection would not be served.
 */
/*
 * WHAT A READ RETURNS, FROM A CELL ALREADY IN HAND -- three words of state
 * derived from the four read-affecting registers, so neither the shadow
 * rebuild nor the per-store shadow update re-decodes them per byte.
 *
 * Read mode 1 is the same AND over the planes that Colour Don't Care selects,
 * done on all four plane bytes of the 32-bit cell at once:
 *   x = (cell ^ rd_xor) | rd_or
 * where rd_xor inverts the planes whose Colour Compare bit is 0 and rd_or
 * forces the planes Don't Care deselects to 0xFF (they drop out of the AND).
 * The four bytes of x are then ANDed together. In read mode 0 the answer is
 * one plane byte, plane rd_plane.
 *
 * MEASURED, gwemu tier 2, KEEN4 gameplay: ~4.4 read-affecting changes per
 * guest frame, every one a full 16 KB shadow rebuild, and the rebuild called
 * ega_read_byte() -- in AXI, through a veneer into ITCM for vga_cell() -- once
 * per byte. One rebuild was measured on silicon at 846,000 cycles (docs/13).
 * A PC sample of KEEN4 gameplay landed in ega_read_byte / vga_cell / the
 * veneer in 13 of its 19 non-idle samples.
 *
 * Set by ega_read_prep() wherever ega_shadow_sig is assigned: the three are a
 * pure function of the signature, so they cannot disagree with it.
 */
static uint32_t rd_mode1, rd_plane, rd_xor, rd_or;

PLANAR_HOT static void ega_read_prep(void)
{
    uint32_t i;

    rd_mode1 = (GC_MODE & 8u) != 0u;
    rd_plane = GC_READ_MAP & 3u;
    rd_xor = rd_or = 0;
    for (i = 0; i < 4; i++) {
        if (!(GC_COLOR_CMP & (1u << i)))
            rd_xor |= 0xFFu << (8u * i);
        if (!(GC_COLOR_DC & (1u << i)))
            rd_or |= 0xFFu << (8u * i);
    }
}

static inline uint8_t cell_read_w(uint32_t w)
{
    if (rd_mode1) {
        uint32_t x = (w ^ rd_xor) | rd_or;
        x &= x >> 16;
        x &= x >> 8;
        return (uint8_t)x;
    }
    return (uint8_t)(w >> (8u * rd_plane));
}

static inline uint8_t cell_read(const uint8_t *p)
{
    uint32_t w;

    memcpy(&w, p, 4);                   /* cells are 4-byte aligned */
    return cell_read_w(w);
}

static uint8_t ega_read_byte(uint32_t a)
{
    const uint8_t *p = vga_cell(a);

    return p ? cell_read(p) : cell_read_w(0);    /* no cell reads as zeros */
}

/* ---- the virtual card's page management (see the block at ega_ptab) ---- */

#define EGA_SHADOW_PAGES  (EGA_SHADOW_OFFSETS >> 8)
/* Page management runs on a miss, a mode set or a card re-fit -- never per
   store -- and RAM_EMU is the budget it competes with, so it is built small. */
#define EGA_COLD __attribute__((cold, noinline, optimize("Os")))

/* Give `pages` physical pages from `base` to the lowest unmapped offsets.
   They hold no data yet, so nothing is displaced. */
EGA_COLD static void ega_vmap_add(uint8_t *base, uint32_t pages)
{
    uint32_t vp = 0;

    for (; pages; pages--, base += EGA_VPAGE_BYTES) {
        while (vp < EGA_VPAGES && ega_ptab[vp])
            vp++;
        if (vp >= EGA_VPAGES)
            return;
        ega_ptab[vp] = base;
        ega_vstamp[vp] = ega_epoch;
    }
}

/* Build the table at the top of the aperture as the IDENTITY of the old
   layout: the first piece from offset 0, the second piece after it. */
EGA_COLD static void ega_vmap_identity(void)
{
    uint8_t *top;

    ega_ptab = NULL;
    if (!x86_vga_planar_aperture || !ega_planes)
        return;
    if (!ega_vt_ext && x86_io_alloc)
        ega_vt_ext = (uint8_t *)x86_io_alloc(EGA_VT_BYTES);
    top = ega_vt_ext ? ega_vt_ext
        : x86_vga_planar_aperture + X86_VGA_APERTURE_BYTES - EGA_VT_BYTES;
    ega_sh_offsets = ega_vt_ext ? 0x10000u : EGA_SHADOW_TOP;
    ega_ptab = (uint8_t **)(void *)top;
    ega_vstamp = (uint16_t *)(void *)(top + EGA_VPAGES * 4u);
    memset(ega_ptab, 0, EGA_VPAGES * 4u);
    ega_vmap_add(ega_planes, ega_size1 >> 8);
    if (ega_planes2)
        ega_vmap_add(ega_planes2, (ega_plane_size - ega_size1) >> 8);
    ega_nofault_until = ega_epoch;
}

/*
 * SAVESTATES. The image holds the aperture and not the AHB heap, so the table
 * rides in the image at the top of the aperture, where it used to live: copied
 * there before the regions are written, copied back out after they are read.
 * The shadow bytes it lands on are regenerated by the lazy path -- granule 15
 * is marked stale, here for the session that goes on and in the image for the
 * one that resumes -- which is why the stash is only made when that path is
 * armed. Without it a resumed card gets the identity map, which is the right
 * one unless pages had been recycled.
 */
static uint8_t ega_stale_hits[16];
void x86_vga_ega_ss_save(void)
{
    ega_vt_stashed = 0;
    if (!x86_vga_ega_armed || !ega_vt_ext || (uint8_t *)(void *)ega_ptab != ega_vt_ext
        || !x86_vga_fold_trap_armed || x86_vga_readfix || x86_vga_modey_armed
        || !guest_page_table_ptr || !x86_vga_planar_aperture)
        return;
    memcpy(x86_vga_planar_aperture + X86_VGA_APERTURE_BYTES - EGA_VT_BYTES,
           ega_vt_ext, EGA_VT_BYTES);
    ega_vt_stashed = 1;
    x86_vga_ega_stale |= 0x8000u;
    ega_stale_hits[15] = 0;
    guest_page_table_ptr[(0xA0000u >> FOLD_SHIFT) + 15u] = FOLD_INVALID; x86_code_invalidate();
}

static void ega_vmap_identity(void);
void x86_vga_ega_ss_loaded(void)
{
    uint8_t *top;

    /* An image whose table was in the aperture all along points into it. */
    if (!x86_vga_ega_armed || !x86_vga_planar_aperture || ega_sh_offsets != 0x10000u)
        return;
    top = x86_vga_planar_aperture + X86_VGA_APERTURE_BYTES - EGA_VT_BYTES;
    if (!ega_vt_ext && x86_io_alloc)
        ega_vt_ext = (uint8_t *)x86_io_alloc(EGA_VT_BYTES);
    if (!ega_vt_stashed) {
        ega_vmap_identity();
        return;
    }
    if (ega_vt_ext)
        memcpy(ega_vt_ext, top, EGA_VT_BYTES);
    else
        ega_sh_offsets = EGA_SHADOW_TOP;        /* no room: it stays up there */
    ega_ptab = (uint8_t **)(void *)(ega_vt_ext ? ega_vt_ext : top);
    ega_vstamp = (uint16_t *)(void *)((uint8_t *)(void *)ega_ptab + EGA_VPAGES * 4u);
}

/* Unmap a page. What it held is gone; its shadow bytes become what a read of
   a page with no storage returns. */
PLANAR_HOT static void ega_vpage_drop(uint32_t vp)
{
    ega_ptab[vp] = NULL;
    if (vp < EGA_SHADOW_PAGES && x86_vga_planar_aperture)
        memset(x86_vga_planar_aperture + (vp << 8), cell_read_w(0), 256u);
}

/*
 * A STORE to a page with no storage: recycle the stalest page, or refuse.
 * Returns the cell for `a`, or NULL (the store is discarded and counted by the
 * caller exactly as a past-the-card store always was).
 *
 * The scan is 256 entries and runs only on a miss. When it finds nothing
 * stale it records the earliest frame at which something could be, so a
 * title hammering unmapped offsets inside one frame pays one scan, not one
 * per byte.
 */
/* Is this physical page all zero? Then dropping it loses nothing: a page
   with no storage reads as zeros too. */
static int ega_page_is_zero(const uint8_t *pg)
{
    const uint32_t *w = (const uint32_t *)(const void *)pg;
    uint32_t acc = 0;

    for (uint32_t i = 0; i < EGA_VPAGE_BYTES / 4u; i++)
        acc |= w[i];
    return acc == 0u;
}

/*
 * THE SECOND PIECE IS GOING BACK TO THE PAGER: keep what it holds that matters.
 *
 * MEASURED, gwemu tier 2, KEEN4: the card is lent its second piece at the
 * first 0Dh mode set (65,536 offsets), the pager's policy takes it back about a
 * second later while the game is still loading (31,744), and lends a smaller
 * one again ~1.5 s after that (48,128). Everything in the second piece used to
 * be dropped on the spot. Now its pages are moved, MOST RECENTLY USED FIRST,
 * into first-piece storage that is worth less: an all-zero page (free), or one
 * older than the page being saved. A page that is all zero itself, or that
 * nothing older can make room for, is dropped as before. One copy per page,
 * at the policy tick -- a safe point between guest slices.
 */
__attribute__((cold, noinline)) static void ega_piece2_evacuate(void)
{
    const uint8_t *lo = ega_planes2;
    const uint8_t *hi = lo + 4u * (ega_plane_size - ega_size1);
    uint32_t zero1[EGA_VPAGES / 32u], done[EGA_VPAGES / 32u];
    uint32_t v, u;

    for (v = 0; v < EGA_VPAGES / 32u; v++)
        zero1[v] = done[v] = 0;
    /* Which first-piece pages are free to take (all zero), computed once. */
    for (u = 0; u < EGA_VPAGES; u++) {
        const uint8_t *pg = ega_ptab[u];
        if (pg && !(pg >= lo && pg < hi) && ega_page_is_zero(pg))
            zero1[u >> 5] |= 1u << (u & 31u);
    }
    for (;;) {
        int32_t vbest = -1, vage = 0x7FFFFFFF;
        int32_t victim = -1, uage = -1;

        /* The freshest second-piece page not yet handled. */
        for (v = 0; v < EGA_VPAGES; v++) {
            const uint8_t *pg = ega_ptab[v];
            int32_t age;
            if (!pg || !(pg >= lo && pg < hi) || (done[v >> 5] & (1u << (v & 31u))))
                continue;
            age = (uint16_t)(ega_epoch - ega_vstamp[v]);
            if (age < vage) {
                vage = age;
                vbest = (int32_t)v;
            }
        }
        if (vbest < 0)
            break;
        v = (uint32_t)vbest;
        done[v >> 5] |= 1u << (v & 31u);
        if (X86_EGA_VCARD_NEGCTL == 4 || ega_page_is_zero(ega_ptab[v])) {
            ega_vpage_drop(v);          /* nothing to keep */
            continue;
        }
        /* Somewhere worth less to put it: a free page, else the stalest
           first-piece page that is older than this one. */
        for (u = 0; u < EGA_VPAGES; u++) {
            const uint8_t *pg = ega_ptab[u];
            int32_t age;
            if (!pg || (pg >= lo && pg < hi))
                continue;
            if (zero1[u >> 5] & (1u << (u & 31u))) {
                victim = (int32_t)u;
                break;
            }
            age = (uint16_t)(ega_epoch - ega_vstamp[u]);
            if (age > vage && age > uage) {
                uage = age;
                victim = (int32_t)u;
            }
        }
        if (victim < 0) {
            ega_vpage_drop(v);
            continue;
        }
        u = (uint32_t)victim;
        {
            uint8_t *dst = ega_ptab[u];
            zero1[u >> 5] &= ~(1u << (u & 31u));
            ega_vpage_drop(u);
            memcpy(dst, ega_ptab[v], EGA_VPAGE_BYTES);
            ega_ptab[v] = dst;          /* same data, same shadow, same stamp */
            x86_vga_ega_evacuated++;
        }
    }
}

__attribute__((noinline)) static uint8_t *ega_page_fault(uint32_t a)
{
    uint32_t vp = (a >> 8) & 0xFFu, best = EGA_VPAGES;
    int32_t best_age = -1;
    uint8_t *pg;

    if (!ega_ptab || x86_vga_modey_armed
        || (int16_t)(ega_epoch - ega_nofault_until) < 0)
        return 0;
    /* FIRST CHOICE: a page that holds nothing but zeros, however recently it
       was touched -- recycling it is lossless. A title that clears video
       memory and then draws (Keen 4 at every map and level load, inside one
       frame on the device) leaves exactly those, and the staleness rule alone
       could not use them: everything it had just cleared was fresh, so the
       draw was discarded and the map came up black. The scan resumes where
       the last one stopped, so a run of faults does not re-read the same
       non-zero pages. */
    for (uint32_t n = 0; n < EGA_VPAGES; n++) {
        uint32_t v = (ega_zscan + n) & (EGA_VPAGES - 1u);
        if (X86_EGA_VCARD_NEGCTL == 3)
            break;
        if (v != vp && ega_ptab[v] && ega_page_is_zero(ega_ptab[v])) {
            ega_zscan = (uint8_t)(v + 1u);
            best = v;
            best_age = (int32_t)EGA_STALE_FRAMES;  /* passes the test below */
            x86_vga_ega_zero_reuse++;
            break;
        }
    }
    /* SECOND CHOICE: the stalest page, if it is stale enough. */
    if (best == EGA_VPAGES) {
        for (uint32_t v = 0; v < EGA_VPAGES; v++) {
            int32_t age;
            if (!ega_ptab[v])
                continue;
            age = (uint16_t)(ega_epoch - ega_vstamp[v]);
            if (age > best_age) {       /* ties keep the lowest page */
                best_age = age;
                best = v;
            }
        }
    }
    if (best == EGA_VPAGES
        || (X86_EGA_VCARD_NEGCTL != 2 && best_age < (int32_t)EGA_STALE_FRAMES)) {
        /* Nothing until the next presented frame: a zero page can appear
           any time (more zero stores), a stale one only as frames pass. */
        ega_nofault_until = (uint16_t)(ega_epoch + 1u);
        return 0;
    }
    pg = ega_ptab[best];
    ega_vpage_drop(best);
    memset(pg, 0, EGA_VPAGE_BYTES);
    ega_ptab[vp] = pg;
    ega_vstamp[vp] = ega_epoch;
    x86_vga_ega_remaps++;
    return pg + 4u * (a & 0xFFu);
}

/*
 * vga_cell() for a STORE: a miss in 0Dh may recycle a page.
 *
 * `zero` says the store leaves the cell all zero. A page with no storage
 * already READS as zeros, so such a store to one is a no-op and must not cost
 * a page: it gets a scratch cell to write into instead. That is what keeps
 * Keen 4's `rep stosw` over the whole 64 KB plane at every map and level load
 * from claiming storage for 64 KB of nothing.
 */
static uint8_t ega_null_cell[4] __attribute__((aligned(4)));

__attribute__((always_inline)) static inline uint8_t *vga_cell_w(uint32_t a, int zero)
{
    uint8_t *p = vga_cell(a);

    if (p)
        return p;
    if (zero && !x86_vga_modey_armed)
        return ega_null_cell;
    return ega_page_fault(a);
}

/*
 * Once per presented frame, from the blit: age everything by one and mark the
 * pages the panel is showing as used now, so a displayed page is never the
 * stalest. The window is `rows` rows of `pitch` from `start`, plus the one
 * extra group the pel pan reads; it wraps at 64 KB like the CRTC.
 */
PLANAR_HOT void x86_vga_ega_frame(uint32_t start, uint32_t pitch, uint32_t rows)
{
    ega_epoch++;
    x86_vga_ega_shown(start, pitch, rows);
}

/* The marking half, for a window that is not one run of memory (0Dh wrapping at
   8 KB, or split: ega16_window). */
PLANAR_HOT __attribute__((noinline)) void x86_vga_ega_shown(uint32_t start, uint32_t pitch, uint32_t rows)
{
    uint32_t n, v;

    if (!ega_ptab || X86_EGA_VCARD_NEGCTL == 1)
        return;
    n = ((start & 0xFFu) + pitch * rows + 41u + 255u) >> 8;
    if (n > EGA_VPAGES)
        n = EGA_VPAGES;
    for (v = (start >> 8) & 0xFFu; n--; v = (v + 1u) & 0xFFu)
        ega_vstamp[v] = ega_epoch;
}

uint8_t *const *x86_vga_ega_ptab(void) { return ega_ptab; }

/*
 * Rebuild the whole read shadow -- the aperture below the virtual card's
 * table, which is what a guest read of A000:xxxx lands on.
 *
 * THE SHADOW IS AT THE BOTTOM OF THE APERTURE AND THAT IS LOAD-BEARING. A guest
 * access to the window has to reach it with NO change to the address fold, on
 * the single hottest path in the emulator. Putting the planes there instead
 * would make every guest memory access consult a global. Do not reorder this.
 *
 * Called only when something that changes what a read returns changes -- Read
 * Map Select, read mode, Colour Compare, Colour Don't Care -- and guarded on
 * the value ACTUALLY changing by its caller. The guard matters: the rebuild is
 * ega_plane_size byte computations, and in read mode 1 each is a four-plane
 * loop. On the reference this went unnoticed at 8 KB and then wedged a device
 * run at 64 KB.
 */

/* ---------------------------------------------------------------------------
 * X86_EGA_SHPROF=1 -- the EGA read-shadow rebuild instrument. OFF by default.
 *
 * WHY NOT x86_vprof.h, WHICH ALREADY HAS DWT BRACKETS AND A WINDOW CONTROL.
 * Because X86_VPROF=1 DOES NOT FIT any more, and it fails SILENTLY in exactly
 * the way STATUS.md warns about: the flag adds ~1,080 B of code+bss to
 * RAM_EMU, guest_ram then comes back NULL, core_ready stays 0,
 * guest_insns_total stays 0 and the frame loop runs on painting nothing. That
 * was reproduced at tier 2 on STOCK master with no local changes (KEEN4:
 * core_ready=0 at X86_VPROF=1, core_ready=1 and 157 M insns at X86_VPROF=0),
 * so it is not this branch's doing -- but it does mean the whole instrument
 * cannot be switched on to measure one function.
 *
 * So this is the same two-CYCCNT-reads bracket in five words of bss and one
 * call site. Same wrapping rule as x86_vprof.h: CYCCNT is 32-bit and wraps
 * every ~15 s at 280 MHz, so a DELTA is taken (exact across a wrap by modular
 * arithmetic) and accumulated 64-bit.
 *
 *   _rebuilds   rebuilds actually performed
 *   _gc_writes  writes to a read-affecting GC register (2/4/5/7) that CHANGED
 *               it, i.e. calls reaching the rebuild guard. gc_writes minus
 *               rebuilds is what a tighter guard would save, so one instrument
 *               grades both the bug and any fix
 *   _cyc/_hi    64-bit total cycles inside the rebuild
 *   _worst      worst single rebuild -- a stall is a TAIL property and a mean
 *               cannot contain one
 */
#ifndef X86_EGA_SHPROF
#define X86_EGA_SHPROF 0
#endif

#if X86_EGA_SHPROF
volatile uint32_t x86_ega_shadow_rebuilds;
volatile uint32_t x86_ega_shadow_gc_writes;
volatile uint32_t x86_ega_shadow_cyc;
volatile uint32_t x86_ega_shadow_hi;
volatile uint32_t x86_ega_shadow_worst;

#define SHPROF_CYCCNT (*(volatile uint32_t *)0xE0001004u)
#define SHPROF_BEGIN()  uint32_t shprof_t0 = SHPROF_CYCCNT
#define SHPROF_END()                                                    \
    do {                                                                \
        uint32_t d = SHPROF_CYCCNT - shprof_t0;                         \
        uint32_t lo = x86_ega_shadow_cyc + d;                           \
        if (lo < x86_ega_shadow_cyc)                                    \
            x86_ega_shadow_hi++;                                        \
        x86_ega_shadow_cyc = lo;                                        \
        x86_ega_shadow_rebuilds++;                                      \
        if (d > x86_ega_shadow_worst)                                   \
            x86_ega_shadow_worst = d;                                   \
    } while (0)
#define SHPROF_GC_WRITE()  (x86_ega_shadow_gc_writes++)
#else
#define SHPROF_BEGIN()     ((void)0)
#define SHPROF_END()       ((void)0)
#define SHPROF_GC_WRITE()  ((void)0)
#endif


/*
 * WHAT A READ RETURNS, reduced to one value -- the rebuild's real precondition.
 *
 * The four GC registers that can affect a read do not all affect it AT THE SAME
 * TIME, and "the register changed" was standing in for "a read changed" at a
 * cost of 16,384 byte computations a time:
 *
 *   read mode 0 (GC5 bit 3 clear)  a read is p[GC_READ_MAP & 3]. Colour Compare
 *                                  and Colour Don't Care are not consulted, so
 *                                  writing either changes NOTHING.
 *   read mode 1                    a read is the colour compare. GC_READ_MAP is
 *                                  not consulted, so writing it changes nothing.
 *   either mode                    only bit 3 of GC5 is read state. Bits 0-1 are
 *                                  the WRITE mode, and a title that alternates
 *                                  write mode 0 and 1 -- which is the latch-copy
 *                                  idiom, and is what KEEN4's scroll loop does --
 *                                  was rebuilding the whole shadow on every one.
 *
 * Colour Compare is folded through Don't Care because a compare bit whose Don't
 * Care bit is clear is never consulted either.
 *
 * MEASURED, silicon, KEEN4: one rebuild is 846,000 cycles = 3.0 ms at 280 MHz,
 * and the wedging slice spent 76 of them -- 230 ms, half of the ~472 ms WWDG
 * window -- inside this function. See docs/13.
 */
/* Graded by scripts/run_planar_controls.py, which compiles each bug back IN
   and requires the 0Dh read arm to notice:
     1  a CONSTANT signature -- the shadow is built at the mode set and never
        again, i.e. the guard is unconditionally too coarse
     2  the read-MODE bit is dropped, which is the plausible partial version:
        read mode 1 keeps answering with the read map's plane byte */
#ifndef X86_EGA_SIG_NEGCTL
#define X86_EGA_SIG_NEGCTL 0
#endif

static uint32_t ega_read_sig(void)
{
#if X86_EGA_SIG_NEGCTL == 1
    return 0u;
#elif X86_EGA_SIG_NEGCTL == 2
    return GC_READ_MAP & 3u;
#else
    if (GC_MODE & 8u)
        return 0x100u | ((uint32_t)GC_COLOR_DC << 4) | (GC_COLOR_CMP & GC_COLOR_DC);
    return GC_READ_MAP & 3u;
#endif
}

/* The signature the shadow currently HOLDS. Set wherever the shadow is built. */
static uint32_t ega_shadow_sig;
/* The pages the next ega_shadow_rebuild() covers: all of them, or the sixteen
   of one 4 KB granule when the lazy path below asks (x86_vga_ega_fresh). */
static uint32_t ega_rb_lo, ega_rb_hi;

/* NOT in ITCM any more (2026-11-21). It was, when every Read Map Select change
   rebuilt all 64 K; since the lazy shadow it runs for one 4 KB granule after
   EGA_STALE_PATCH patched reads, and its 272 B are worth more to the store
   path. Another World intro on the console, in and out of ITCM: 2.436 M and
   2.453 M insns/s, i.e. no difference (tests/budgets.json, 2026-11-21). */
static void ega_shadow_rebuild(void)
{
    uint8_t *sh = x86_vga_planar_aperture;
    uint32_t a;

    /* Mode Y has no shadow: "rebuilding" it would overwrite the picture with
       itself decoded as something else. */
    if (!sh || x86_vga_modey_armed || !x86_vga_ega_armed)
        return;
    SHPROF_BEGIN();
    /* Page by page through the table, four cells into one aligned shadow
       word per step. A page with no storage reads as a cell of zeros, and its
       shadow already says so unless that value itself changed (read mode 1
       can make it 0xFF): ega_vpage_drop() writes it whenever a page goes. */
    {
    const uint32_t z = cell_read_w(0);
    const int zchanged = z != ega_shadow_zero;
    ega_shadow_zero = z;
    for (uint32_t vp = ega_rb_lo; vp < ega_rb_hi; vp++) {
        const uint32_t *c = ega_ptab ? (const uint32_t *)(const void *)ega_ptab[vp] : NULL;
        uint8_t *d = sh + (vp << 8);

        if (!c) {
            if (zchanged)
                memset(d, (int)z, 256u);
            continue;
        }
        if (rd_mode1) {
            for (a = 0; a < 256u; a += 4) {
                uint32_t v = (uint32_t)cell_read_w(c[a])
                           | (uint32_t)cell_read_w(c[a + 1]) << 8
                           | (uint32_t)cell_read_w(c[a + 2]) << 16
                           | (uint32_t)cell_read_w(c[a + 3]) << 24;
                memcpy(d + a, &v, 4);
            }
        } else {
            const uint32_t sft = 8u * rd_plane;
            for (a = 0; a < 256u; a += 4) {
                uint32_t v = ((c[a] >> sft) & 0xFFu)
                           | ((c[a + 1] >> sft) & 0xFFu) << 8
                           | ((c[a + 2] >> sft) & 0xFFu) << 16
                           | ((c[a + 3] >> sft) & 0xFFu) << 24;
                memcpy(d + a, &v, 4);
            }
        }
    }
    }
    SHPROF_END();
}

/*
 * THE SHADOW IS REBUILT A GRANULE AT A TIME, WHEN IT IS TOUCHED (2026-11-20).
 *
 * A change of read state used to rebuild all 64,000 offsets on the spot.
 * Another World reads its 0Dh pages back plane by plane -- Read Map Select
 * moves several hundred times a second in some scenes -- and on the console
 * those scenes ran 100 K instructions a second with 70% of the machine
 * inside the guest: every one of those OUTs was a whole-window rebuild, the
 * regulator cut max_slice to its floor against the cost, and the title's
 * 4,992 Hz clock got 600 ticks. "Frozen at the start of the game."
 *
 * Now a change only marks the sixteen 4 KB granules of the window stale and
 * points their fold entries at FOLD_INVALID. The first access to a granule
 * then arrives at x86_vga_slow_access() by the path the flat card already
 * uses, which rebuilds THAT granule's sixteen pages, puts its fold entry
 * back, and hands the access its pointer. A scene that reads one sprite's
 * worth of screen per plane pays for one or two granules a switch instead
 * of sixteen.
 *
 * x86_vga_ega_stale is the mask (bit g = granule g stale); nonzero is also
 * what tells x86_nor_slow_r/_w and x86_seam.c that an aperture miss is ours.
 * It only exists while the fold trap is armed -- without the trap a read
 * never reaches C, and the rebuild stays eager, as before.
 */
volatile uint32_t x86_vga_ega_stale;
volatile uint32_t x86_vga_ega_lazy_rebuilds;
/* Reads served from a stale granule since the read state last moved. A title
   that only PROBES the screen -- Another World in play switches plane two
   thousand times a second and reads a byte or two each time -- gets those
   bytes patched into the shadow one access at a time (EGA_STALE_PATCH of
   them per granule) and the granule stays stale; only a reader that keeps
   going pays for the sixteen pages. */
#define EGA_STALE_PATCH 24u

static void ega_shadow_all(void)
{
    ega_rb_lo = 0;
    ega_rb_hi = EGA_SHADOW_PAGES;
    ega_shadow_rebuild();
}

/* Make granule g of the shadow true and reachable again. */
void x86_vga_ega_fresh(uint32_t g)
{
    uint8_t *ap = x86_vga_planar_aperture;
    const uint32_t bit = 1u << (g & 15u);

    if (!(x86_vga_ega_stale & bit) || !ap || !guest_page_table_ptr)
        return;
    g &= 15u;
    ega_rb_lo = g << 4;
    ega_rb_hi = (g << 4) + 16u;
    if (ega_rb_hi > EGA_SHADOW_PAGES)
        ega_rb_hi = EGA_SHADOW_PAGES;
    ega_shadow_zero = 0x100u;           /* fill this granule's unmapped pages */
    ega_shadow_rebuild();
    x86_vga_ega_stale &= ~bit;
    x86_vga_ega_lazy_rebuilds++;
    guest_page_table_ptr[(0xA0000u >> FOLD_SHIFT) + g] =
        X86_FOLD_VGA_K(ap + (g << FOLD_SHIFT), (0xA0000u >> FOLD_SHIFT) + g); x86_code_invalidate();
}

/* An access at window offset a, in a granule that is stale or was until a
   moment ago. The bytes it can reach are made true WHATEVER the site says it
   is: "write" is what a site that both reads and writes declares too
   (MEM_GET_PTR is the write trap, and XCHG, the ALU-to-memory forms and the
   string ops' destinations read through it), and Keen 4's masked tile draws
   came out black when a store-declared access was handed stale bytes. */
static void ega_stale_access(uint32_t a)
{
    uint8_t *ap = x86_vga_planar_aperture;
    const uint32_t g = (a >> FOLD_SHIFT) & 15u;

    if (!((x86_vga_ega_stale >> g) & 1u) || ++ega_stale_hits[g] > EGA_STALE_PATCH) {
        x86_vga_ega_fresh(g);
        return;
    }
    /* The bytes this access can reach (four, and four of slack for a seam),
       made true in place; the granule and its entry stay as they are, so the
       next read comes back here. */
    for (uint32_t i = 0; i < 8u; i++) {
        const uint32_t o = a + i;
        const uint8_t *c;
        if (o >= EGA_SHADOW_OFFSETS)
            break;
        c = vga_cell(o);
        ap[o] = c ? cell_read(c) : (uint8_t)cell_read_w(0);
    }
}

/* The read state moved: every granule is stale from here. */
static void ega_shadow_changed(void)
{
    if (!x86_vga_fold_trap_armed || x86_vga_readfix || !x86_vga_ega_armed
        || x86_vga_modey_armed || !guest_page_table_ptr) {
        ega_shadow_all();
        return;
    }
    memset(ega_stale_hits, 0, sizeof ega_stale_hits);
    if (x86_vga_ega_stale == 0xFFFFu)
        return;
    x86_vga_ega_stale = 0xFFFFu;
    for (uint32_t g = 0; g < 16u; g++)
        guest_page_table_ptr[(0xA0000u >> FOLD_SHIFT) + g] = FOLD_INVALID; x86_code_invalidate();
}

/*
 * RE-SEAT THE CARD UNDER A RUNNING GUEST -- the runtime refit's half.
 *
 * The donation policy re-fits the 0Dh card while a title is playing
 * (x86_video.c, x86_video_policy_tick). That used to go through
 * x86_vga_planar_arm(0) / (1), i.e. a MODE SET: planes zeroed, the GC/Sequencer
 * state reset to the BIOS defaults, latches cleared. A title that keeps its
 * tile set OFF-SCREEN and latch-copies it out every frame (write mode 1) lost
 * both the tiles and its write mode mid-game. MEASURED, gwemu, Rick Dangerous
 * in EGA: the card grew 0x8C00 -> 0xD800 offsets just after the hall of fame,
 * and from then on only the sprites (drawn from system RAM) were visible over a
 * black level.
 *
 * Nothing in the guest can observe a re-seat, so this preserves everything:
 * the plane bytes that fit are moved (memmove -- the new block may overlap the
 * old one, and neither the arena nor the pager writes frame contents while the
 * claim moves), offsets the old card never had read as zero, registers and
 * latches are untouched, and the read shadow is rebuilt because the aperture
 * may have moved.
 */
void x86_vga_ega_reseat(const void *old, uint32_t old_offsets)
{
    uint32_t keep;

    if (!ega_planes || !ega_plane_size)
        return;
    /* The FIRST piece only: a re-seat moves the arena's block, and a second
       piece is added or dropped on its own (x86_vga_ega_set_planes2) with the
       first left exactly where it is. */
    keep = old ? (old_offsets < ega_size1 ? old_offsets : ega_size1) : 0u;
    if (keep && (const void *)ega_planes != old)
        memmove(ega_planes, old, 4u * keep);
    if (ega_size1 > keep)
        memset(ega_planes + 4u * keep, 0, 4u * (ega_size1 - keep));
    if (x86_vga_ega_armed) {
        ega_shadow_sig = ega_read_sig();
        ega_read_prep();
        x86_vga_ega_stale = 0;
        ega_shadow_all();
        fold_trap_set((int)x86_vga_fold_trap_armed);    /* entries may be INVALID */
    }
}

/* ---------------------------------------------------------------------------
 * THE LATCHES.
 *
 * Reloaded from the offset of the last guest read that landed in the aperture,
 * which cpu->vga_latch carries exactly (see the header comment). The reference
 * could only do this on a read-modify-write; here it is right for a plain
 * `mov al,[si]` too, which is the whole of the write-mode-1 block copy.
 */
/* The latches are the bytes AT THE READ. They are fetched at the store instead, from
   where the read was, so a store over that very place leaves them held: the next one
   with no read in between draws with what was there before. */
#define LATCH_HELD 1u
static void latch_reload(void)
{
    const X86CPUState *cpu = cpu_state_ptr;
    const uint8_t *p;

    if (!cpu)
        return;
    x86_vga_latch_loads++;
    /* cpu->vga_latch is the HOST POINTER the trap recovered; the window offset
       is its distance from the aperture base. In 0Dh that offset is the plane
       offset; in Mode Y the window offset and the plane offset are the same
       number too, because the guest addresses planes directly there.
       A pointer from before the aperture existed, or from another mode, lands
       outside the window and is a latch MISS rather than a wild index. */
    {
        uint32_t off = cpu->vga_latch - (uint32_t)(uintptr_t)x86_vga_planar_aperture;
        if (!x86_vga_planar_aperture || off >= X86_VGA_APERTURE_BYTES) {
            if (cpu->vga_latch == LATCH_HELD)
                return;
            x86_vga_latch_miss++;
            if (x86_vga_modey_armed)
                latch[0] = latch[1] = latch[2] = latch[3] = 0;
            return;
        }
        p = vga_cell(off);
        if (p && !x86_vga_modey_armed)
            ega_vstamp[off >> 8] = ega_epoch;   /* a latch source is in use */
    }
    if (p) {
        latch[0] = p[0]; latch[1] = p[1];
        latch[2] = p[2]; latch[3] = p[3];
        return;
    }
    x86_vga_latch_miss++;
    if (x86_vga_modey_armed) {
        /* A latch load from an offset with no storage is a MISS on the
           off-screen cache, and the copy that follows must draw NOTHING rather
           than replicate whatever tile was copied last. 0Dh keeps the latches
           unchanged instead, deliberately -- that is the reference's behaviour
           and its tests pin it. */
        latch[0] = latch[1] = latch[2] = latch[3] = 0;
    }
}

/* Data Rotate register bits 4-3: how the source is combined with the latch. */
static inline uint8_t ega_alu(uint8_t src, uint8_t lat)
{
    switch ((GC_ROTATE >> 3) & 3u) {
    case 1:  return (uint8_t)(src & lat);
    case 2:  return (uint8_t)(src | lat);
    case 3:  return (uint8_t)(src ^ lat);
    default: return src;
    }
}

/* Of those, the bytes that were not zero: a title that DRAWS there, not one that
   clears all 256 KB on its way in. src/main.c's pages_learn() goes by it. */
volatile uint32_t x86_vga_modey_lost_drawn;

/* A store this card has nowhere to put. Counted by SOURCE -- see the block on
   x86_vga_modey_lost_cache -- because one lump sum cannot be reconciled with
   the reference's per-region measurement. */
static void modey_lost(uint32_t a, uint32_t v)
{
    x86_vga_planar_lost++;
    if (!x86_vga_modey_armed)
        return;                         /* 0Dh: past the fitted card */
    x86_vga_modey_lost_drawn += v != 0u;
    if (a >= X86_MODEY_CACHE) {
        if (!modey_cache_offs)
            x86_vga_modey_lost_nocache++;
        else
            x86_vga_modey_lost_cache++;
        if (a > x86_vga_modey_lost_hi)
            x86_vga_modey_lost_hi = a;
        if (a < x86_vga_modey_lost_lo)
            x86_vga_modey_lost_lo = a;
    } else {
        x86_vga_modey_lost_tail++;
    }
}

/* Apply one guest byte write at window offset `a`. The latches have already
   been reloaded for this instruction. */
static void planar_byte(uint32_t a, uint8_t v)
{
    uint8_t *p;
    uint8_t out[4], rot, bitmask, any;
    int i;

    switch (GC_MODE & 3u) {
    case 1:
        /* Write mode 1: the latches go back untouched. This is the fast block
           copy every planar title leans on and the reason the latch
           bookkeeping above has to be right. */
        out[0] = latch[0]; out[1] = latch[1];
        out[2] = latch[2]; out[3] = latch[3];
        break;

    case 2:
        /* Write mode 2: the low nibble of the CPU byte is a colour; bit i of it
           fills plane i, under the Bit Mask. */
        bitmask = GC_BIT_MASK;
        for (i = 0; i < 4; i++) {
            uint8_t src = (v & (1u << i)) ? 0xFFu : 0x00u;
            src = ega_alu(src, latch[i]);
            out[i] = (uint8_t)((src & bitmask) | (latch[i] & (uint8_t)~bitmask));
        }
        break;

    case 3:
        /* Write mode 3: Set/Reset supplies the colour and the rotated CPU byte
           ANDs into the Bit Mask. */
        rot = GC_ROTATE & 7u;
        v = (uint8_t)((v >> rot) | (v << (8 - rot)));
        bitmask = (uint8_t)(GC_BIT_MASK & v);
        for (i = 0; i < 4; i++) {
            uint8_t src = (GC_SET_RESET & (1u << i)) ? 0xFFu : 0x00u;
            src = ega_alu(src, latch[i]);
            out[i] = (uint8_t)((src & bitmask) | (latch[i] & (uint8_t)~bitmask));
        }
        break;

    default:
        /* Write mode 0: rotate, optionally substitute Set/Reset per plane,
           combine with the latch, then merge under the Bit Mask. */
        rot = GC_ROTATE & 7u;
        v = (uint8_t)((v >> rot) | (v << (8 - rot)));
        bitmask = GC_BIT_MASK;
        for (i = 0; i < 4; i++) {
            uint8_t src = (GC_EN_SET_RESET & (1u << i))
                        ? ((GC_SET_RESET & (1u << i)) ? 0xFFu : 0x00u)
                        : v;
            src = ega_alu(src, latch[i]);
            out[i] = (uint8_t)((src & bitmask) | (latch[i] & (uint8_t)~bitmask));
        }
        break;
    }

    /* The cell is looked up only now: whether the write leaves it all zero
       decides whether an unmapped page needs storage at all (vga_cell_w). */
    any = 0;
    for (i = 0; i < 4; i++)
        if (map_mask & (1u << i))
            any |= out[i];
    p = vga_cell_w(a, any == 0u);
    if (!p) {
        modey_lost(a, any);
        return;                         /* card has no memory there */
    }

    /* Map Mask decides which planes the write actually reaches. */
    for (i = 0; i < 4; i++)
        if (map_mask & (1u << i))
            p[i] = out[i];

    /* Keep the read shadow true. This is what buys the free read path.
       NOT IN MODE Y: there the shadow address IS plane storage -- byte `a` of
       the aperture is plane a&3 at plane offset a>>2 -- so this would scribble
       a decoded byte over a pixel four stores younger than itself. */
    if (!x86_vga_modey_armed) {
        ega_vstamp[a >> 8] = ega_epoch;
        if (a < EGA_SHADOW_OFFSETS)
            x86_vga_planar_aperture[a] = cell_read(p);
    }
}

/* The measured body. x86_vga_planar_store() below is the bracket; with
   X86_VPROF=0 it is a plain tail call the compiler folds away entirely. */
/* noinline: the byte leaf in x86_vga_planar_store() must not inherit this
   function's nine saved registers and stack frame. */
__attribute__((noinline)) PLANAR_HOT static void planar_store_body(uint32_t off, uint32_t val, uint32_t size)
{
    uint8_t *ap = x86_vga_planar_aperture;
    uint32_t i;

    x86_vga_planar_stores++;
    if (!ap)
        return;                         /* armed with no storage: drop it */
    off &= (X86_VGA_APERTURE_BYTES - 1u);

    if (!x86_vga_planar_active()) {
        /* Belt and braces. Nothing arms cpu->vga_base outside a planar mode, so
           a chained 13h store never reaches here at all and mode 13h keeps its
           original zero-cost store path -- but if it ever did, a plain store is
           what it must do. */
        for (i = 0; i < size; i++)
            ap[(off + i) & (X86_VGA_APERTURE_BYTES - 1u)] = (uint8_t)(val >> (8u * i));
        return;
    }

    /*
     * FAST PATH 1: the CPU byte straight into the enabled planes.
     *
     * Write mode 0, no Set/Reset, Bit Mask 0xFF, no rotate, no ALU -- decided
     * at OUT time, so this is one load of a byte rather than five register
     * tests. Every plane's output is then exactly `v`, which means THE LATCHES
     * DO NOT PARTICIPATE: latch_reload() is skipped entirely, and with it the
     * vga_cell() lookup and four loads it does. That is the single biggest
     * item in the old per-store cost, and skipping it is safe because the
     * latches are reloaded from cpu->vga_latch by whichever later store
     * actually needs them, not carried between stores.
     *
     * Wolf3D's compiled scalers write one plane at a time and this is their
     * whole inner loop.
     */
    if (planar_class == PL_PLANE) {
        const uint32_t m = planar_plane_mask32;
        const uint32_t mm = map_mask;
        const int      one = planar_plane_single;
        /* A word or dword store is still ONE ADAPTER OPERATION PER BYTE, each
           with its own cell -- folding them is how a `stosw` comes out half
           right. But it is the same operation each time, so the loop stays in
           the fast path rather than falling back to the general pipeline:
           measured on WOLF3D in gameplay, multi-byte stores were 20% of all
           planar stores and every one of them was paying the full chain. */
        for (i = 0; i < size; i++) {
            uint32_t a = (off + i) & (X86_VGA_APERTURE_BYTES - 1u);
            uint8_t *p = vga_cell_w(a, ((val >> (8u * i)) & 0xFFu) == 0u);
            uint32_t q;
            x86_vga_planar_cls_plane++;
            if (!p) {
                modey_lost(a, val);
                continue;
            }
            /* One masked 32-bit merge over the four interleaved plane bytes
               rather than a four-way test of the Map Mask. `p` is 4-byte
               aligned by construction (every cell is `base + 4*a`), but
               memcpy says so without relying on it. */
            /* VPROF: the CELL bracket -- the read-modify-write of the four
               interleaved plane bytes and NOTHING else. This is the one split
               that decides what the store path actually costs: everything
               outside it is code (the call, vga_cell's page reduction, the
               class test) and everything inside it is a single 4-byte access
               to plane storage. A scaler writes a vertical column, so
               consecutive stores are 80 plane offsets = 320 BYTES apart and
               each one is its own cache line. If the cost is here, no amount
               of moving code to ITCM can reach it -- and two such moves have
               already been measured as no help. */
            X86_VPROF_BEGIN(cl);
            /* NO READ, FOR ANY MASK. The merge this replaces preserved exactly
               the bytes the Map Mask does not enable -- and writing only the
               ENABLED bytes preserves them too, without ever loading the cell.
               Every plane the mask selects gets the same byte `v`, so there is
               nothing to compute from the old contents. */
            if (m == 0xFFFFFFFFu) {
                q = ((val >> (8u * i)) & 0xFFu) * 0x01010101u;
                memcpy(p, &q, 4);       /* all four: one aligned STR */
                x86_vga_planar_cls_plane1++;
            } else {
                const uint8_t v8 = (uint8_t)(val >> (8u * i));
                if (mm & 1u) p[0] = v8;
                if (mm & 2u) p[1] = v8;
                if (mm & 4u) p[2] = v8;
                if (mm & 8u) p[3] = v8;
                if (one >= 0)
                    x86_vga_planar_cls_plane1++;
            }
            X86_VPROF_END(cl, cell);
            if (!x86_vga_modey_armed) {
                ega_vstamp[a >> 8] = ega_epoch;
                if (a < EGA_SHADOW_OFFSETS)
                    ap[a] = cell_read(p);
            }
        }
        return;
    }

    latch_reload();

    /* FAST PATH 2: write mode 1 with every plane enabled, one byte. That is the
       page-copy idiom -- `mov al,[si] / mov [di],al` -- and it is what a Mode Y
       title spends its frame doing, so it is one 32-bit copy of the latched
       group rather than twenty instructions of register file. */
    if (planar_class == PL_COPY) {
        /* The latches are reloaded ONCE for the instruction, above, exactly as
           the general path does -- a multi-byte store latches from one source
           address, not from each destination byte in turn. */
        for (i = 0; i < size; i++) {
            uint32_t a = (off + i) & (X86_VGA_APERTURE_BYTES - 1u);
            uint8_t *p = vga_cell_w(a, (latch[0] | latch[1] | latch[2] | latch[3]) == 0u);
            x86_vga_planar_cls_copy++;
            if (!p) {
                modey_lost(a, latch[0] | latch[1] | latch[2] | latch[3]);
                continue;
            }
            p[0] = latch[0]; p[1] = latch[1];
            p[2] = latch[2]; p[3] = latch[3];
            if (!x86_vga_modey_armed) {
                ega_vstamp[a >> 8] = ega_epoch;
                if (a < EGA_SHADOW_OFFSETS)
                    ap[a] = cell_read(p);
            }
        }
        return;
    }

    /* A word or dword store covers CONSECUTIVE window offsets, and each of them
       is a separate adapter operation with its own cell, its own Map Mask pass
       and its own Bit Mask merge. Folding them into one is how a `stosw` comes
       out half right. */
    x86_vga_planar_cls_general++;
    for (i = 0; i < size; i++)
        planar_byte((off + i) & (X86_VGA_APERTURE_BYTES - 1u),
                    (uint8_t)(val >> (8u * i)));
    if (cpu_state_ptr->vga_latch - (uint32_t)(uintptr_t)ap - off < size)
        cpu_state_ptr->vga_latch = LATCH_HELD;
}

/*
 * The interpreter's entry point. This is the ONE bracket in the project that
 * fires per guest store rather than per frame or per service call -- ~180,000
 * times a second in Mode Y gameplay -- so its cost is not noise and the header
 * says exactly how it is reported (raw, corrected by x86_vprof_ovh, and graded
 * against guest_ips_achieved on a clean build).
 *
 * With X86_VPROF=0 this is a bare tail call into a static function that has
 * exactly one caller, which the compiler inlines away: the shipping path keeps
 * the code it had.
 */
/*
 * THE STORE LEAF (2026-11-20). A CPU byte, word or dword, write mode 0
 * straight into the enabled planes (PL_PLANE), Mode Y with its page layout:
 * that is `88` in WOLF3D's scalers and each element of its `rep stosw`, and on the console it was 30.6% of the guest's cycles at
 * 209 each (X86_PROFILE, gameplay, 2.41 M stores in 14 s) against ~66 for the
 * same MOV to ordinary memory.
 *
 * The general body pays for being general on every one of them: nine
 * registers and 36 B of stack saved, x86_vga_planar_active() and memcpy()
 * through veneers out of ITCM, vga_cell() as a call. This does the same
 * arithmetic inline and calls nothing, so it is a leaf.
 *
 * IT DECIDES NOTHING NEW. The cell is vga_cell()'s Mode Y arm, line for line,
 * and it only ever handles a store that arm resolves to real storage of the
 * page's OWN. Everything else -- no storage (page tail, cache overrun), a page
 * drawn over page 0 because its storage was not funded (the alias counter),
 * the flat card, EGA, a store that leaves its region, any other write mode --
 * returns 0 having
 * touched NOTHING, and the general body runs exactly as before. The three
 * counters move exactly as they did.
 */
#ifndef X86_PLANAR_LEAF_CHECK
#define X86_PLANAR_LEAF_CHECK 0
#endif
#if X86_PLANAR_LEAF_CHECK
volatile uint32_t x86_vga_planar_leaf_checked, x86_vga_planar_leaf_bad;
/* runs and elements the REP STOS fill took (planar_fill_run) */
volatile uint32_t x86_vga_planar_fill_runs, x86_vga_planar_fill_elems;
#endif
#if !X86_VPROF && !X86_MODEY_PAGE_NEGCTL
typedef uint32_t __attribute__((may_alias)) planar_u32a;

/*
 * WHERE A RUN OF `n` CONSECUTIVE WINDOW OFFSETS LIVES, in Mode Y, when it is one
 * region: the four interleaved plane bytes of offset a+i are then p + 4*i. NULL
 * when the run leaves its region part-way (the window's end, a page's end or
 * tail, the cache's end) or lands somewhere with no storage -- the caller then
 * takes the general body byte by byte. Shared by the store leaf (n = the store's
 * size) and the REP STOS run fill (n = the whole run), so the two cannot
 * disagree about the cell layout.
 */
/* The flat card's half of modey_run_cells(): contiguous inside one 16 K chunk,
   the short cache being the last one when there is no fourth page. Out of
   line and out of ITCM, which had 56 bytes less than the inline form needed. */
X86_UC_TEXT(modey_flat_run) __attribute__((noinline)) static uint8_t *modey_flat_run(uint32_t a, uint32_t last)
{
    if (last > 0xFFFFu || ((a ^ last) >> 14)
        || ((a >> 14) == 3u && !modey_page3 && (last & 0x3FFFu) >= modey_cache_offs))
        return 0;
    return modey_flat_cell(a);
}

__attribute__((always_inline)) static inline uint8_t *modey_run_cells(uint32_t a, uint32_t n, const int flat_ok)
{
    uint8_t *base = x86_vga_planar_aperture;
    const uint32_t last = a + n - 1u;

    if (flat_ok && x86_vga_modey_flat)      /* the run fill refuses the flat card itself */
        return modey_flat_run(a, last);
    if (MODEY_PAGE4(a)) {
        base = modey_pgstore[0];        /* the fourth page: page 1's storage */
        if (!base || last >= X86_VGA_APERTURE_BYTES)
            return 0;
        return base + 4u * (a - 3u * X86_MODEY_PLANE);
    }
    if (a >= X86_MODEY_CACHE) {
        if (last >= X86_VGA_APERTURE_BYTES)
            return 0;                   /* wraps the 64 KB window */
        a -= X86_MODEY_CACHE;
        if (a + n > modey_cache_offs)
            return 0;
        return modey_cache + 4u * a;
    } else {
        const uint32_t pg = x86_vga_modey_page;
        if (last >= X86_MODEY_CACHE)
            return 0;                   /* runs into the cache region */
        if (a >= pg) {
            uint32_t pi = 0;
            a -= pg;
            if (a >= pg) { a -= pg; pi = 1; }
            else if (a + n > pg)
                return 0;               /* page 1 into page 2 */
            base = modey_pgstore[pi];
            if (!base)
                return 0;               /* aliased over page 0: the loud path */
        } else if (a + n > pg) {
            return 0;                   /* page 0 into page 1 */
        }
        if (a + n > X86_MODEY_PLANE)
            return 0;                   /* the page tail has no storage */
        return base + 4u * a;
    }
}

__attribute__((always_inline)) static inline int planar_store_leaf(uint32_t off, uint32_t val, uint32_t size)
{
    uint8_t *base = x86_vga_planar_aperture;
    uint32_t a = off & (X86_VGA_APERTURE_BYTES - 1u);
    uint8_t *p;

    /* THE 0Dh LEAF (2026-11-21): one byte, into a page that has storage, in
       the two classes an EGA title spends its frame in -- the CPU byte into
       the enabled planes, and the write mode 1 copy of the latched group
       (Another World's and Keen 4's screen-to-screen moves: 90% of Another
       World's ~100 K stores a second in its intro, up to 212 K in the
       elevator scene). The same arithmetic as the general body, inline; a
       page with no storage, a latch from outside the window or from a page
       with none, a word or dword, any other write class -- all return 0
       having touched nothing, and the body runs as before. */
    if (!x86_vga_modey_armed) {
        uint8_t *pg;

        if (size != 1u || !x86_vga_ega_armed || !ega_ptab || !base)
            return 0;
        pg = ega_ptab[a >> 8];
        if (!pg)
            return 0;
        p = pg + 4u * (a & 0xFFu);
        if (planar_class == PL_PLANE) {
            const uint32_t mm = map_mask;
            const uint8_t v8 = (uint8_t)val;

            if (mm & 1u) p[0] = v8;
            if (mm & 2u) p[1] = v8;
            if (mm & 4u) p[2] = v8;
            if (mm & 8u) p[3] = v8;
            x86_vga_planar_cls_plane++;
            if (planar_plane_mask32 == 0xFFFFFFFFu || planar_plane_single >= 0)
                x86_vga_planar_cls_plane1++;
        } else if (planar_class == PL_COPY) {
            const X86CPUState *cpu = cpu_state_ptr;
            const uint8_t *lp;
            uint32_t lo;

            if (!cpu)
                return 0;
            lo = cpu->vga_latch - (uint32_t)(uintptr_t)base;
            if (lo >= X86_VGA_APERTURE_BYTES)
                return 0;               /* a latch MISS: the body counts it */
            lp = ega_ptab[lo >> 8];
            if (!lp)
                return 0;
            lp += 4u * (lo & 0xFFu);
            x86_vga_latch_loads++;
            ega_vstamp[lo >> 8] = ega_epoch;
            latch[0] = lp[0]; latch[1] = lp[1];
            latch[2] = lp[2]; latch[3] = lp[3];
            p[0] = latch[0]; p[1] = latch[1];
            p[2] = latch[2]; p[3] = latch[3];
            x86_vga_planar_cls_copy++;
        } else {
            return 0;
        }
        x86_vga_planar_stores++;
        ega_vstamp[a >> 8] = ega_epoch;
        if (a < EGA_SHADOW_OFFSETS)
            base[a] = cell_read(p);
        return 1;
    }
    if (planar_class != PL_PLANE || x86_vga_readfix || !base)
        return 0;

    /* A WORD OR DWORD IS STILL ONE ADAPTER OPERATION PER BYTE, each with its
       own cell -- but when every byte of it resolves into the SAME region the
       cells are consecutive (a cell is base + 4*offset), so it is one
       resolution and `size` stores. A store that leaves its region part-way
       (the window's end, a page's end or tail, the cache's end) is refused
       here and the general body takes it byte by byte, as before. */
    p = modey_run_cells(a, size, 1);
    if (!p)
        return 0;

#if X86_PLANAR_LEAF_CHECK
    /* DIAGNOSTIC BUILD ONLY (EXTRA_CFLAGS=-DX86_PLANAR_LEAF_CHECK=1): every
       cell this leaf resolved is compared with vga_cell(), the one place that
       says where a plane byte lives. x86_vga_planar_leaf_bad must stay 0. */
    for (uint32_t i = 0; i < size; i++) {
        x86_vga_planar_leaf_checked++;
        if (vga_cell((off + i) & (X86_VGA_APERTURE_BYTES - 1u)) != p + 4u * i)
            x86_vga_planar_leaf_bad++;
    }
#endif
    x86_vga_planar_stores++;
    x86_vga_planar_cls_plane += size;
    if (planar_plane_mask32 == 0xFFFFFFFFu) {
        /* every cell is base + 4*a with a 4-aligned base: aligned STRs */
        planar_u32a *q = (planar_u32a *)(void *)p;
        do {
            *q++ = (val & 0xFFu) * 0x01010101u;
            val >>= 8;
        } while (--size);
        x86_vga_planar_cls_plane1 += (uint32_t)(q - (planar_u32a *)(void *)p);
    } else {
        const uint32_t mm = map_mask;
        const uint32_t n = size;
        do {
            const uint8_t v8 = (uint8_t)val;
            if (mm & 1u) p[0] = v8;
            if (mm & 2u) p[1] = v8;
            if (mm & 4u) p[2] = v8;
            if (mm & 8u) p[3] = v8;
            p += 4;
            val >>= 8;
        } while (--size);
        if (planar_plane_single >= 0)
            x86_vga_planar_cls_plane1 += n;
    }
    return 1;
}
#endif

#if !X86_VPROF && !X86_MODEY_PAGE_NEGCTL
/*
 * ONE BYTE INTO THE ENABLED PLANES OF THE FLAT CARD WITH THE READ FIX ARMED
 * (2026-12-27): the store the leaf refuses. Apart from the leaf on purpose --
 * a flat-card arm inside it cost Wolf3D 6% -- so a title without the card runs
 * exactly the code it had, and this is reached only after the leaf said no.
 */
PLANAR_HOT __attribute__((noinline)) static void planar_store_flat(uint32_t off, uint32_t val, uint32_t size)
{
    if (x86_vga_readfix && size == 1u && planar_class == PL_PLANE
        && x86_vga_planar_aperture) {
        uint8_t *p = modey_flat_cell(off & 0xFFFFu);
        if (p) {
            const uint32_t mm = map_mask;
            if (mm & 1u) p[0] = (uint8_t)val;
            if (mm & 2u) p[1] = (uint8_t)val;
            if (mm & 4u) p[2] = (uint8_t)val;
            if (mm & 8u) p[3] = (uint8_t)val;
            x86_vga_planar_stores++;
            x86_vga_planar_cls_plane++;
            if (planar_plane_mask32 == 0xFFFFFFFFu || planar_plane_single >= 0)
                x86_vga_planar_cls_plane1++;
            return;
        }
    }
    planar_store_body(off, val, size);
}
#endif

/* The runs below: the one plane a byte's store goes to on the flat card, or -1
   for any other card or class; and that store (planar_store_flat's, inline). */
static inline int run_plane(void)
{
    return x86_vga_readfix && planar_class == PL_PLANE && x86_vga_planar_aperture
         ? planar_plane_single : -1;
}
static inline void run_put(uint32_t a, uint32_t v, int pl)
{
    uint8_t *p = pl >= 0 ? modey_flat_cell(a) : 0;
    if (!p) {
        x86_vga_planar_store(a, v, 1);
        return;
    }
    p[pl] = (uint8_t)v;
    x86_vga_planar_stores++;
    x86_vga_planar_cls_plane++;
    x86_vga_planar_cls_plane1++;
}

/*
 * A RUN OF A TILE'S PIXELS INTO THREE PAGES, ALL BUT THE LAST.
 *
 *     L: mov al,fs:[bx] / cmp al,ff / jz S / cmp al,7f / jnz W / mov al,ch
 *     W: mov es:[di],al / mov es:[di+3ABC],al / mov es:[di+7578],al
 *     S: add bx,4 / inc di / dec cl / jnz L
 *
 * or, a column with the backdrop's shade changing under it,
 *
 *     S: add bx,20 / add di,54 / rol ah,1 / adc ch,0 / jnz + / mov ch,9c / + dec cl / jnz L
 *
 * Jazz Jackrabbit's scrolling: 18% of the wall while it runs through a level
 * (console, 2026-12-27). On the flat card each of the three stores is a fold
 * miss, ~400 cycles, because that card's reads go through C. Called for a taken
 * JNZ back by exactly 34 or 45 bytes in 16-bit code (L(JCC_TAKEN)); `lin` is where it
 * lands. The guest's own bytes are read every time -- the two colours, the two
 * page offsets, the step and where the backdrop's colour comes from are its --
 * and every instruction is charged to pit_counter. The last pixel, and with it
 * the flags, stays with the interpreter; it starts by setting them all.
 */
volatile uint32_t x86_vga_tile_off;     /* the tests': 1 = the interpreter does it all */
X86_UC_BSS(x86_vga_tile_pixels) volatile uint32_t x86_vga_tile_pixels;
void x86_vga_tile_run(uint32_t lin)
{
    X86CPUState *cpu = cpu_state_ptr;
    uint32_t *const r = cpu->regs;
    uint32_t left = cpu->pit_counter, bx = r[3], di = r[7], al = r[0] & 0xFFu, tag = ~0u, k = 0, down = 1;
    const uint32_t cl = r[1] & 0xFFu, fs = cpu->segs[X86_CPU_SEG_FS].base;
    const uint32_t hc = lin + guest_page_table_ptr[(lin >> 12) & 0xFFFu];
    const uint8_t *c = (const uint8_t *)(uintptr_t)hc;
    uint32_t n = cl;

    if (x86_vga_tile_off || !cpu->vga_base || x86_vga_ega_stale || (lin >> 24) || (lin & 0xFFFu) > 0xFD0u
        || (hc >= 0x80000000u && (hc < 0x90000000u || hc >= 0xA0000000u))
        || (cpu->segs[X86_CPU_SEG_CS].flags & X86_DESC_D_FLAG)
        || cpu->segs[X86_CPU_SEG_ES].base != 0xA0000u)
        return;
    {
        static const uint8_t is[34] = {
            0x64,0x8A,0x07, 0x3C,0, 0x74,0x13, 0x3C,0, 0x75,0x02, 0,0,
            0x26,0x88,0x05, 0x26,0x88,0x85,0,0, 0x26,0x88,0x85,0,0,
            0x83,0xC3,0, 0x47, 0xFE,0xC9, 0x75,0xDE };
        static const uint8_t col[16] = {
            0x83,0xC7,0, 0xD0,0xC4, 0x80,0xD5,0xFF, 0x75,0x02, 0xB5,0, 0xFE,0xC9, 0x75,0xD3 };
        for (uint32_t i = 0; i < 29u; i++)
            if (is[i] ? c[i] != is[i] : 0)
                return;
        if (!(c[11] == 0xB0u || (c[11] == 0x8Au && c[12] == 0xC5u)))
            return;
        if (c[29] == 0x47u) {
            if (memcmp(c + 29, is + 29, 5))
                return;
        } else {
            for (uint32_t i = 0; i < 16u; i++)
                if (col[i] == 0xFFu ? c[29u + i] != 0 : col[i] ? c[29u + i] != col[i] : 0)
                    return;
            down = (uint32_t)(int32_t)(int8_t)c[31];
        }
    }
    const uint32_t clear = c[4], back = c[8], step = (uint32_t)(int32_t)(int8_t)c[28];
    uint32_t ah = (r[0] >> 8) & 0xFFu, ch = (r[1] >> 8) & 0xFFu;
    const uint32_t d1 = c[19] | (uint32_t)c[20] << 8, d2 = c[24] | (uint32_t)c[25] << 8;

    const int pl = run_plane();
    readfix_settle();
    while (n > 1u && left > 20u) {
        const uint32_t l = fs + (bx & 0xFFFFu);
        if ((l >> 12) != tag) {
            const uint32_t h = l + (k = guest_page_table_ptr[(l >> 12) & 0xFFFu]);
            if ((l >> 24) || (h >= 0x80000000u && (h < 0x90000000u || h >= 0xA0000000u)))
                break;
            tag = l >> 12;
        }
        al = *(const uint8_t *)(uintptr_t)(l + k);
        if (al == clear) {
            left -= 7u;
        } else {
            left -= 12u;
            if (al == back) {
                al = c[11] == 0xB0u ? c[12] : ch;
                left--;
            }
            run_put(di & 0xFFFFu, al, pl);
            run_put((di + d1) & 0xFFFFu, al, pl);
            run_put((di + d2) & 0xFFFFu, al, pl);
        }
        bx = (bx & 0xFFFF0000u) | ((bx + step) & 0xFFFFu);
        di = (di & 0xFFFF0000u) | ((di + down) & 0xFFFFu);
        if (c[29] != 0x47u) {
            left -= 3u;
            ch = (ch + (ah >> 7)) & 0xFFu;
            ah = ((ah << 1) | (ah >> 7)) & 0xFFu;
            if (!ch) {
                ch = c[40];
                left--;
            }
        }
        n--;
    }
    if (n == cl)
        return;
    r[0] = (r[0] & 0xFFFF0000u) | ah << 8 | al;
    r[1] = (r[1] & 0xFFFF0000u) | ch << 8 | n;
    r[3] = bx;
    r[7] = di;
    cpu->pit_counter = left;
    x86_vga_tile_pixels += cl - n;
}

/*
 * A SPRITE'S ROWS BEHIND THE SCENERY, ALL BUT THE LAST.
 *
 *     cmp es:[di],ah / jc S / mov al,[bx+n] / cmp al,ah / jz S / mov es:[di],al
 *     S: inc di                                   -- eight times, n = 0, 4 .. 28
 *     add bx,20 / add di,4d / dec cl / jz out / jmp back
 *
 * Jazz Jackrabbit again, 9.5% of the same wall: a byte of the screen read for
 * every pixel, each a fold miss. Called for a JMP back by exactly 139 bytes in
 * 16-bit code. The flat card's reads only; the latch is left where the last
 * read put it. Flags as above: the last row's are the interpreter's.
 */
void x86_vga_sprite_run(uint32_t lin)
{
    static const uint8_t px[16] = { 0x26,0x38,0x25, 0x72,0x0A, 0x8A,0x47,0, 0x38,0xE0, 0x74,0x03,
                                    0x26,0x88,0x05, 0x47 };
    static const uint8_t end[13] = { 0x83,0xC3,0x20, 0x83,0xC7,0x4D, 0xFE,0xC9, 0x74,0x03, 0xE9,0x75,0xFF };
    X86CPUState *cpu = cpu_state_ptr;
    uint32_t *const r = cpu->regs;
    uint32_t left = cpu->pit_counter, bx = r[3], di = r[7], al = r[0] & 0xFFu, tag = ~0u, k = 0;
    const uint32_t cl = r[1] & 0xFFu, ah = (r[0] >> 8) & 0xFFu, ds = cpu->segs[X86_CPU_SEG_DS].base;
    const uint32_t hc = lin + guest_page_table_ptr[(lin >> 12) & 0xFFFu];
    const uint8_t *c = (const uint8_t *)(uintptr_t)hc;
    uint32_t n = cl;

    if (x86_vga_tile_off || !cpu->vga_base || !x86_vga_readfix || x86_vga_ega_stale || (gc[5] & 8u)
        || (lin >> 24) || (lin & 0xFFFu) > 0x1000u - 139u
        || (hc >= 0x80000000u && (hc < 0x90000000u || hc >= 0xA0000000u))
        || (cpu->segs[X86_CPU_SEG_CS].flags & X86_DESC_D_FLAG)
        || cpu->segs[X86_CPU_SEG_ES].base != 0xA0000u || n < 2u || left <= 8u * 7u + 5u)
        return;
    /* the first pixel has no displacement (mov al,[bx]), the last no inc di */
    if (memcmp(c, px, 4) || c[4] != 9u || c[5] != 0x8Au || c[6] != 7u || memcmp(c + 7, px + 8, 8)
        || memcmp(c + 126, end, 13))
        return;
    for (uint32_t i = 1; i < 8u; i++) {
        const uint8_t *q = c + 16u * i - 1u;
        if (memcmp(q, px, 7) || q[7] != 4u * i || memcmp(q + 8, px + 8, i < 7u ? 8u : 7u))
            return;
    }
    const int pl = run_plane();
    const uint32_t rm = gc[4] & 3u;
    readfix_settle();
    while (n > 1u && left > 8u * 7u + 5u) {
        const uint32_t l = ds + (bx & 0xFFFFu);
        uint32_t i;
        if ((bx & 0xFFFFu) > 0xFFE0u || (l & 0xFFFu) > 0xFE0u)
            break;                              /* a row across a page: the interpreter's */
        if ((l >> 12) != tag) {
            const uint32_t h = l + (k = guest_page_table_ptr[(l >> 12) & 0xFFFu]);
            if ((l >> 24) || (h >= 0x80000000u && (h < 0x90000000u || h >= 0xA0000000u)))
                break;
            tag = l >> 12;
        }
        const uint8_t *t = (const uint8_t *)(uintptr_t)(l + k);
        for (i = 0; i < 8u; i++) {
            const uint32_t a = (di + i) & 0xFFFFu;
            const uint8_t *q = modey_flat_cell(a);
            left -= 3u;
            if ((q ? q[rm] : 0u) >= ah) {
                left -= 3u;
                al = t[4u * i];
                if (al != ah) {
                    left--;
                    run_put(a, al, pl);
                }
            }
        }
        left -= 4u;                             /* eight pixels, seven inc di; add add dec jz jmp */
        cpu->vga_latch = (uint32_t)(uintptr_t)(x86_vga_planar_aperture + ((di + 7u) & 0xFFFFu));
        bx = (bx & 0xFFFF0000u) | ((bx + 0x20u) & 0xFFFFu);
        di = (di & 0xFFFF0000u) | ((di + 7u + 0x4Du) & 0xFFFFu);
        n--;
    }
    if (n == cl)
        return;
    x86_vga_readfix_reads += 8u * (cl - n);
    readfix_idle = 0;
    r[0] = (r[0] & 0xFFFFFF00u) | al;
    r[1] = (r[1] & 0xFFFFFF00u) | n;
    r[3] = bx;
    r[7] = di;
    cpu->pit_counter = left;
    x86_vga_tile_pixels += 8u * (cl - n);
}

PLANAR_HOT void x86_vga_planar_store(uint32_t off, uint32_t val, uint32_t size)
{
#if !X86_VPROF && !X86_MODEY_PAGE_NEGCTL
    if (!planar_store_leaf(off, val, size))
        planar_store_flat(off, val, size);
    return;
#endif
    X86_VPROF_BEGIN(st);
    planar_store_body(off, val, size);
    X86_VPROF_END(st, store);
}

/*
 * REP STOS INTO THE APERTURE, THE REST OF THE BATCH IN ONE CALL (2026-11-19).
 *
 * A STOS site's hook. The element that trapped is stored exactly as any other
 * store is. Then, if a REP is running, the elements .str_exit would have come
 * back for one at a time -- re-entering the handler, re-walking the fold,
 * trapping, marshalling and calling here again, ~130 cycles each -- are
 * stored from here, each through the same x86_vga_planar_store, and CX, DI, the batch cap and the slice
 * budget are moved by exactly what those elements would have moved them.
 * Wolfenstein 3-D clears its ceiling and floor with `rep stosw`, ~40 words a
 * run: 6.1% of its guest cycles on the console, 5,195 a run.
 *
 * It takes only what the per-element path would have done identically:
 *   - forwards (DF clear) and a run that stays inside the 64 KB window and
 *     inside DI's low word, so 16- and 32-bit address sizes agree and
 *     nothing wraps;
 *   - a count with nothing above bit 15, so CX and ECX are the same number;
 *   - .str_exit's two bounds, unchanged: `rep_batch`, and a slice budget
 *     that keeps one tick, so an IRQ or a slice end lands on an element
 *     boundary as before and guest_insns_total counts every element.
 * Anything else returns after the one store and the interpreter carries on
 * element by element. The handler adds this element's own delta to DI after
 * we return; that commutes with the advance made here.
 */

#ifndef X86_PLANAR_FILL_NEGCTL
#define X86_PLANAR_FILL_NEGCTL 0
#endif
#if !X86_VPROF && !X86_MODEY_PAGE_NEGCTL
/*
 * k elements of `size` bytes, all the same value, from window offset `a`: the
 * rest of a REP STOS run in one pass, when the Map Mask enables every plane. Exactly what k calls of the store leaf
 * would have done -- same class test, same cells (modey_run_cells over the
 * whole run instead of per element), same counters -- or 0 having touched
 * nothing, when any element would not have been the leaf's.
 *
 * Wolfenstein 3-D clears its ceiling and floor with `rep stosw` every frame,
 * ~29 words a run with the Map Mask at 0x0F; each of those words was a call,
 * a re-test of the mode and class, a region resolution and three counter
 * updates for two 4-byte stores.
 */
PLANAR_HOT __attribute__((noinline)) static int planar_fill_run(uint32_t a, uint32_t val, uint32_t size, uint32_t k)
{
    const uint32_t n = k * size;
    uint8_t *p;
    uint32_t i;

    /* Every plane only (Map Mask 0x0F) -- the clear Wolf3D runs; a partial
       mask is left to the per-element leaf, which costs ITCM nothing extra. */
    if (!x86_vga_modey_armed || planar_class != PL_PLANE || x86_vga_modey_flat
        || planar_plane_mask32 != 0xFFFFFFFFu || !x86_vga_planar_aperture || !k)
        return 0;
    p = modey_run_cells(a, n, 0);
    if (!p)
        return 0;
#if X86_PLANAR_LEAF_CHECK
    x86_vga_planar_fill_runs++;
    x86_vga_planar_fill_elems += k;
    for (i = 0; i < n; i++) {
        x86_vga_planar_leaf_checked++;
        if (vga_cell((a + i) & (X86_VGA_APERTURE_BYTES - 1u)) != p + 4u * i)
            x86_vga_planar_leaf_bad++;
    }
#endif
    x86_vga_planar_stores += k;
    x86_vga_planar_cls_plane += n;
    x86_vga_planar_cls_plane1 += n;
    {
        /* every plane: a cell is one aligned word of the byte, four times */
        planar_u32a *q = (planar_u32a *)(void *)p;
        uint32_t w[4];

        for (i = 0; i < size; i++)
            w[i] = ((val >> (8u * i)) & 0xFFu) * 0x01010101u;
        while (k--)
            for (i = 0; i < size; i++)
                *q++ = w[i];
    }
    return 1;
}
#endif

void x86_vga_planar_stos(uint32_t off, uint32_t val, uint32_t size, uint32_t flags)
{
    X86CPUState *cpu = cpu_state_ptr;

    x86_vga_planar_store(off, val, size);
    if (!cpu || !cpu->rep_active || (flags & 0x400u))
        return;
    {
        const uint32_t rem = cpu->regs[1];          /* ECX: elements still to go */
        const uint32_t edi = cpu->regs[7];
        const uint32_t di = edi & 0xFFFFu;
        uint32_t k = rem, lim, i;

        if (!rem || (rem >> 16) || cpu->pit_counter < 2u)
            return;
        if (k > cpu->rep_batch)
            k = cpu->rep_batch;
        if (k > cpu->pit_counter - 1u)
            k = cpu->pit_counter - 1u;
        /* this element is at `off`/DI and not yet advanced past: k more must
           end inside the window and inside DI's 16 bits */
        lim = (0x10000u - (off > di ? off : di)) / size;
        if (lim < 2u)
            return;
        if (k > lim - 1u)
            k = lim - 1u;
        /* THE WHOLE RUN AT ONCE when it is the store leaf's case for every
           element -- Mode Y, the CPU byte into the enabled planes, one region
           with storage: k elements are k*size consecutive cells, written in
           one pass (planar_fill_run). Otherwise THE SAME HOOK, ONCE PER
           ELEMENT: whatever mode and write class is armed, each element is the
           store it would have been. */
#if !X86_VPROF && !X86_MODEY_PAGE_NEGCTL && !X86_PLANAR_FILL_NEGCTL
        if (!planar_fill_run((off + size) & (X86_VGA_APERTURE_BYTES - 1u),
                             val, size, k))
#endif
            for (i = 1; i <= k; i++)
                x86_vga_planar_store(off + i * size, val, size);
        cpu->regs[1] = rem - k;
        cpu->regs[7] = edi + k * size;
        cpu->rep_batch -= k;
        cpu->pit_counter -= k;
    }
}

/*
 * REP MOVSB FROM THE APERTURE TO THE APERTURE, THE REST OF THE BATCH IN ONE
 * CALL (2026-12-08).
 *
 * MOVSB's hook, x86_vga_planar_stos's twin. Pinball Dreams scrolls its table
 * with `rep movsb` inside the window -- the latch copy of write mode 1 -- and
 * on the flat card every element was a read trap into C (the readfix stage),
 * a write trap into C, and the store body: 23.7% of the guest's cycles in
 * play, ~4,700 cycles a batch (console profile, 2026-12-08).
 *
 * The element that trapped is stored as any other store is. Then, under a
 * REP whose source is in the window too (the read of this very element left
 * cpu->vga_latch at it, which is the proof), each further element is what the
 * per-element path would have done, in the same order: the READ -- the plane
 * Read Map Select names on the flat card with the read fix armed, the
 * aperture byte otherwise, exactly the two things the traps hand a site --
 * the latch record, and then the same x86_vga_planar_store. Element by
 * element, so a forward copy that overlaps itself reads what it just wrote,
 * as it would. The bounds are .str_exit's and x86_vga_planar_stos's: DF
 * clear, CX/ECX the same number, SI and DI and both window offsets inside
 * 16 bits with no wrap, `rep_batch` and a slice budget that keeps one tick.
 */
volatile uint32_t x86_vga_movsb_runs, x86_vga_movsb_elems;

void x86_vga_planar_movsb(uint32_t off, uint32_t val, uint32_t src_lin, uint32_t flags)
{
    X86CPUState *cpu = cpu_state_ptr;
    uint8_t *ap = x86_vga_planar_aperture;
    const uint32_t sa = src_lin - 0xA0000u;

    x86_vga_planar_store(off, val, 1);
#if !X86_VPROF
    if (!cpu || !cpu->rep_active || (flags & 0x400u) || !ap
        || !x86_vga_modey_armed || x86_vga_ega_stale || sa >= 0x10000u || (gc[5] & 8u)
        || cpu->vga_latch != (uint32_t)(uintptr_t)(ap + sa))
        return;
    {
        const uint32_t rem = cpu->regs[1];
        const uint32_t esi = cpu->regs[6], edi = cpu->regs[7];
        const uint32_t si = esi & 0xFFFFu, di = edi & 0xFFFFu;
        const uint32_t readfix = x86_vga_readfix, rm = gc[4] & 3u;
        uint32_t k = rem, hi, i;

        if (!rem || (rem >> 16) || cpu->pit_counter < 2u)
            return;
        if (k > cpu->rep_batch)
            k = cpu->rep_batch;
        if (k > cpu->pit_counter - 1u)
            k = cpu->pit_counter - 1u;
        hi = off > di ? off : di;
        if (sa > hi) hi = sa;
        if (si > hi) hi = si;
        if (0x10000u - hi < 2u)
            return;
        if (k > 0x10000u - hi - 1u)
            k = 0x10000u - hi - 1u;
        for (i = 1; i <= k; i++) {
            const uint32_t s = sa + i;
            uint8_t v;

            if (readfix) {
                const uint8_t *c = vga_cell(s);
                v = c ? c[rm] : 0u;
                x86_vga_readfix_reads++;
            } else {
                v = ap[s];
            }
            cpu->vga_latch = (uint32_t)(uintptr_t)(ap + s);
            x86_vga_planar_store(off + i, v, 1);
        }
        /* every element read (idle back to 0) and then stored (one write) */
        if (readfix)
            readfix_idle = modey_flat_auto ? 1u : 0u;
        x86_vga_movsb_runs++;
        x86_vga_movsb_elems += k;
        cpu->regs[1] = rem - k;
        cpu->regs[6] = esi + k;
        cpu->regs[7] = edi + k;
        cpu->rep_batch -= k;
        cpu->pit_counter -= k;
    }
#else
    (void)flags; (void)sa;
#endif
}

/* ---------------------------------------------------------------------------
 * ARMING
 */

/*
 * Arming, in two halves.
 *
 * THE STORE HALF is cpu->vga_base, tested per store site by VGA_ST: 0 disarms
 * it, and 0 is safe because host pointers are 0x24xxxxxx. One store, no
 * special case anywhere else.
 *
 * THE READ HALF IS THE FOLD TABLE. The sixteen entries covering 0xA0000 are
 * re-pointed at the sentinel X86_FOLD_VGA_K, so an aperture access resolves to
 * `0x80000000 | host` and trips the ADDS/BMI every access already runs; the
 * trap stub recovers the pointer and records the read latch. A title that
 * never enters a planar mode therefore pays NOTHING for the aperture -- the
 * old VGA_LATCH check was five instructions at every guest load in the
 * interpreter, armed or not.
 *
 * If the aperture is not where the sentinel encoding needs it (AXI or DTCM,
 * 0x2xxxxxxx), the sentinel is REFUSED and counted rather than installed: a
 * colliding tag would be read as a NOR address by x86_nor_slow_r. The store
 * half still arms, so a refusal costs the read latch on unhooked read sites,
 * not correctness of the picture.
 *
 * x86_seam.c's x86_pager_slack() already answers NULL for the aperture (it is
 * a fixed mapping, not a pager frame), so a straddling access is refused and
 * counted exactly as it was before.
 */
volatile uint32_t x86_vga_fold_trap_refused;
volatile uint32_t x86_vga_fold_trap_armed;

static void fold_trap_set(int on)
{
    const uint32_t first = 0xA0000u >> FOLD_SHIFT;
    const uint32_t n = X86_VGA_APERTURE_BYTES >> FOLD_SHIFT;
    uint8_t *ap = x86_vga_planar_aperture;

    if (!guest_page_table_ptr || !ap)
        return;
#if X86_VGA_FOLD_TRAP
    if (on && !X86_FOLD_VGA_OK(ap)) {
        x86_vga_fold_trap_refused++;
        on = 0;
    }
#else
    /* The NEGATIVE CONTROL for the whole mechanism: never install the
       sentinel, so no read ever traps and the latch is never recorded.
       tests/test_video.py's latch arms must FAIL under it. */
    on = 0;
#endif
    /* The flat card reads through C (x86_vga_slow_access): a fold MISS. */
    /* ...when the title asked for the card (`vga_pages = 3`: Epic Pinball and
       the Pinball Dreams read their screen back). The flat LAYOUT alone
       (`vga_stride = 16384`, the cache as chunk 3: Doom) keeps the trap and
       the store leaf -- a fold miss per pixel was 398 cycles a store, 16% of
       Doom's guest cycles on the console (2026-12-04) -- and reads as every
       other Mode Y title does. */
    x86_vga_readfix = (on && x86_vga_modey_armed && x86_vga_modey_flat && !modey_flat_noread) ? 1u : 0u;
    modey_fast_update();
    if (!on && x86_vga_ega_stale) {
        /* No trap, no lazy path: a read goes straight at the shadow. */
        x86_vga_ega_stale = 0;
        ega_shadow_all();
    }
    for (uint32_t i = 0; i < n; i++)
        guest_page_table_ptr[first + i] =
            (x86_vga_readfix || ((x86_vga_ega_stale >> i) & 1u)) ? FOLD_INVALID
            : on ? X86_FOLD_VGA_K(ap + (i << FOLD_SHIFT), first + i)
                 : FOLD_K(ap + (i << FOLD_SHIFT), first + i); x86_code_invalidate();
    x86_vga_fold_trap_armed = (uint32_t)on;
}

/* Re-install the sentinel after something has rewritten the aperture's fold
   entries. x86_map_fixed() calls this: a mode set or an arena re-claim maps
   0xA0000 afresh, and without this the sentinel is silently dropped while the
   store hook stays armed -- reads then stop trapping, cpu->vga_latch freezes
   and every latch-fed write mode draws from a stale latch. That is not a
   theoretical ordering worry: it is what took Wolfenstein 3-D's Mode Y screen
   out on the first attempt at this. */
void x86_vga_planar_fold_refresh(void)
{
    if (x86_vga_fold_trap_armed)
        fold_trap_set(1);
    modey_fast_update();
}

static void hook_set(int on)
{
    if (cpu_state_ptr)
        cpu_state_ptr->vga_base =
            (on && x86_vga_planar_aperture)
                ? (uint32_t)(uintptr_t)x86_vga_planar_aperture : 0u;
    fold_trap_set(on && x86_vga_planar_aperture != NULL);
    modey_fast_update();
}

/*
 * cpu->vga_fast[] (x86_cpu.h): the store the leaf below would make for ONE
 * byte into the flat card with ONE OR TWO planes enabled, resolved ahead of time so
 * the interpreter's MOV Eb,Gb makes it without the hook -- PUSH, a call into
 * C, a dozen loads of this file's state, a second call out of ITCM, POP: 205
 * cycles a pixel on the console and 9% of Doom's guest cycles (2026-12-04).
 *
 * Non-zero for a chunk exactly when planar_store_leaf() would store there
 * unconditionally: Mode Y armed and hooked, class PL_PLANE, no read fix-up, the
 * flat layout, one or two planes in the map mask, and the chunk has a whole 16 K of
 * storage (the short cache as chunk 3 does not: it keeps the hook). EVERY
 * writer of one of those calls this: planar_reclass(), hook_set(),
 * fold_trap_set(), the three page setters and x86_vga_modey_set_flat().
 * What the fast store does NOT do is count (x86_vga_planar_stores and the
 * class counters): they feed witnesses, not behaviour.
 */
#ifndef X86_MODEY_FAST_STORE
#define X86_MODEY_FAST_STORE 1
#endif
X86_UC_TEXT(modey_fast_update) static void modey_fast_update(void)
{
    X86CPUState *cpu = cpu_state_ptr;
    uint8_t *base = x86_vga_planar_aperture;
    uint32_t c;

    if (!cpu)
        return;
    cpu->vga_fast[0] = cpu->vga_fast[1] = cpu->vga_fast[2] = cpu->vga_fast[3] = 0;
    cpu->vga_fast[4] = 0;
    {
        const uint32_t mm = map_mask & 0x0Fu;
        const uint32_t lo = mm & (0u - mm);            /* lowest plane's bit */
        const uint32_t hi = mm & (mm - 1u);            /* the rest           */
        uint32_t p1, p2;

        if (!X86_MODEY_FAST_STORE || !x86_vga_modey_armed || !cpu->vga_base || !base
            || planar_class != PL_PLANE || x86_vga_readfix || !x86_vga_modey_flat
            || !mm || (hi & (hi - 1u)))                /* none, or three or four */
            return;
        p1 = (uint32_t)__builtin_ctz(lo);
        p2 = hi ? (uint32_t)__builtin_ctz(hi) : p1;
        cpu->vga_fast[4] = p2 - p1;
        for (c = 0; c < 4u; c++) {
            uint8_t *p = c == 0u ? base : c < 3u ? modey_pgstore[c - 1u] : modey_page3;
            if (p)
                cpu->vga_fast[c] = (uint32_t)(uintptr_t)p + p1 - 4u * (c << 14);
        }
    }
}

/*
 * Unchained 13h. Driven from Sequencer index 4 bit 3 by x86_io.c.
 *
 * Unlike 0Dh this is NOT keyed off the mode set -- it is the real register the
 * real hardware uses, because unchaining is something software does to itself
 * long after the BIOS mode set is over, without asking anyone. That is also why
 * the CALLER gates it on BDA 0040:0049 already being 0x13: a blind I/O probe
 * walking the Sequencer would otherwise reinterpret whatever mode is running as
 * planar.
 */
X86_UC_TEXT(x86_vga_modey_arm) void x86_vga_modey_arm(int on)
{
#if X86_MODEY_CORE_NEGCTL
    (void)on;
    return;                             /* chain-4 inert: the pre-Mode-Y core */
#else
    if (!on) {
        if (!x86_vga_modey_armed)
            return;
        x86_vga_modey_armed = 0;
        hook_set(x86_vga_ega_armed);
        return;
    }
    if (x86_vga_modey_armed)
        return;                         /* idempotent */

    /* Mode 13h's mode set leaves the Graphics Controller alone -- it has no
       reason to touch it -- so a game that unchains and draws immediately would
       otherwise write through a ZERO Bit Mask and paint nothing at all. Put the
       register file in the state a planar mode set guarantees. */
    memset(gc, 0, sizeof gc);
    GC_BIT_MASK = 0xFF;
    GC_COLOR_DC = 0x0F;
    map_mask = 0x0F;
    latch[0] = latch[1] = latch[2] = latch[3] = 0;

    /* The planes are NOT cleared. They ARE the aperture, and the mode 13h set
       that just ran already cleared it; clearing again is 64 KB of work to
       reach the state we are in. It also lets a title that sets its screen up
       chained and then unchains keep what it drew. */

    /* The stride is re-learned per arming: it is a property of the software
       that unchained, not of the adapter. */
    x86_vga_modey_page = x86_video_modey_page0();   /* `vga_stride`, or WOLF3D's */
    modey_prev_start = x86_vga_crtc_start();
    modey_learned = 0;
    modey_four = 0;

    /* The off-screen cache is separate storage and, unlike the aperture,
       nothing has just cleared it. Its contents as tiles would be noise. */
    if (modey_cache)
        memset(modey_cache, 0, 4u * modey_cache_offs);

    /* The presentation policy is per-arming state too: a stale quiet run from
       whatever ran before must not authorise a paint of a page this mode has
       not drawn yet. */
    x86_video_modey_policy_reset();

    x86_vga_modey_armed = 1;
    hook_set(1);
#endif
}

/*
 * EGA 0Dh. Keyed off the MODE SET, not off a write to Miscellaneous Output.
 *
 * The reference armed 0Dh by having its BIOS write port 0x3C2, and its own
 * design record calls that an abuse of a real register -- with the known limit
 * that a game programming the adapter directly never arms planar, and the
 * measured accident that FreeDOS walking 0x3C0-0x3CF with 0xFF armed it and
 * wiped VRAM. We have a mode table; the mode set is the honest edge, and it is
 * still before the first store.
 *
 * Returns 0 when there is no plane storage, so the mode can be REFUSED rather
 * than adopted-and-not-rendered.
 */
X86_UC_TEXT(x86_vga_planar_arm) int x86_vga_planar_arm(int on)
{
    if (!on) {
        if (!x86_vga_ega_armed)
            return 1;
        x86_vga_ega_armed = 0;
        ega_ptab = NULL;                /* the table lives in the aperture */
        hook_set(x86_vga_modey_armed);
        return 1;
    }
    if (x86_vga_ega_armed)
        return 1;                       /* idempotent */
    if (!ega_planes || !ega_plane_size || !x86_vga_planar_aperture) {
        x86_vga_ega_refused++;
        return 0;
    }

    /* Any 0Dh arm ends an unchained 13h; the two are mutually exclusive and
       share the arena block. */
    x86_vga_modey_armed = 0;

    memset(gc, 0, sizeof gc);
    GC_BIT_MASK = 0xFF;
    GC_COLOR_DC = 0x0F;
    map_mask = 0x0F;
    latch[0] = latch[1] = latch[2] = latch[3] = 0;
    memset(ega_planes, 0, 4u * ega_size1);
    if (ega_planes2)
        memset(ega_planes2, 0, 4u * (ega_plane_size - ega_size1));
    /* The WHOLE aperture, not just the shadow. An EGA in a planar mode decodes
       all 64 KB at A000:0000 and software uses it -- Keen 4's first act after
       the mode set is a `rep stosw` with CX=8000h over the lot. The shadow
       covers 0..0xF9FF (the top 1.5 KB holds the virtual card's table); an
       offset with no page must read back as ZERO, because a write there was
       discarded.
       Leaving stale bytes would have the guest read back data it never stored,
       which is exactly the `z`-marker failure tega2.asm exists to catch. */
    memset(x86_vga_planar_aperture, 0, X86_VGA_APERTURE_BYTES);
    ega_shadow_zero = 0x100u;           /* the next rebuild fills every page */
    ega_vmap_identity();

    x86_vga_ega_armed = 1;
    ega_shadow_sig = ega_read_sig();
    ega_read_prep();
    x86_vga_ega_stale = 0;
    ega_shadow_all();
    hook_set(1);
    return 1;
}

/* ---------------------------------------------------------------------------
 * REGISTER WRITES WITH AN EFFECT. x86_io.c owns the files; these are the
 * writes that change what the adapter DOES.
 */

void x86_vga_planar_seq_write(unsigned idx, uint8_t val)
{
    if ((idx & 7u) == 2u) {
        map_mask = (uint8_t)(val & 0x0Fu);
        planar_reclass();
        return;
    }
    if ((idx & 7u) == 4u) {
        /* Bit 3 is Chain-4. Clearing it is Mode Y; setting it is chained 13h.
           The CALLER has already checked we are in mode 13h. */
        x86_vga_modey_arm((val & 0x08u) == 0u);
    }
}

void x86_vga_planar_gc_write(unsigned idx, uint8_t val)
{
    uint8_t before;

    idx &= 15u;
    before = gc[idx];
    gc[idx] = val;
    if (idx == 4u && modey_flat_noread && x86_vga_modey_flat && x86_vga_modey_armed
        && x86_vga_fold_trap_armed) {
        modey_flat_noread = 0;          /* about to read a plane: see set_flat */
        readfix_idle = 0;
        x86_vga_readfix_enters++;
        fold_trap_set(1);
    }
    if (before == val)
        return;
    /* Every GC register can move the write class, so this is unconditional --
       unlike the read-shadow rebuild below, which only four of them affect. */
    planar_reclass();
    /* Only four registers change what a READ returns, and the rebuild is
       expensive enough that the guard is the point -- see ega_shadow_rebuild().
       2 Colour Compare, 4 Read Map Select, 5 Mode, 7 Colour Don't Care.
       "The register changed" is NOT the same question as "what a read returns
       changed", and the difference is the whole cost: see ega_read_sig(). */
    if (idx == 2u || idx == 4u || idx == 5u || idx == 7u) {
        uint32_t sig;

        SHPROF_GC_WRITE();
        sig = ega_read_sig();
        if (sig == ega_shadow_sig)
            return;
        ega_shadow_sig = sig;
        ega_read_prep();
        ega_shadow_changed();
    }
}

/*
 * The display start has been reprogrammed. Two consequences, and they are
 * separate: the stride learning, and the present edge.
 */
static uint8_t start_hi_pending;

/* CRTC 0x0C written: a start whose low byte may still be on its way. A
   second 0x0C with no 0x0D between them settles the first; a title that
   only ever writes the high byte (Wolf3D's pages are 0x4100 apart, low byte
   0) is settled at the top of the next frame by x86_vga_planar_start_flush. */
void x86_vga_planar_start_hi(void)
{
    if (start_hi_pending)
        x86_vga_planar_start_write();
    start_hi_pending = 1;
}

void x86_vga_planar_start_flush(void)
{
    if (start_hi_pending)
        x86_vga_planar_start_write();
}

void x86_vga_planar_start_write(void)
{
    uint32_t s, d;

    start_hi_pending = 0;
    if (!x86_vga_modey_armed)
        return;
    s = x86_vga_crtc_start();
    if (s == modey_prev_start)
        return;

    d = (s > modey_prev_start) ? s - modey_prev_start : modey_prev_start - s;
    modey_prev_start = s;
    if (!x86_vga_modey_flat && d >= X86_MODEY_PGMIN && d <= X86_MODEY_PGMAX
        && (!modey_learned || d < x86_vga_modey_page)) {
        modey_learned = 1;
        x86_vga_modey_page = d;
        modey_four = 0;                 /* a new stride is a new layout */
    }
    /* A fourth page, SHOWN: see MODEY_PAGE4. */
    if (s == 3u * X86_MODEY_PLANE && x86_vga_modey_page == X86_MODEY_PLANE
        && !x86_vga_modey_flat)
        modey_four = 1;

    /*
     * PRESENT ON THE GUEST'S PAGE FLIP.
     *
     * Aliasing the pages means the single page of storage holds, at any
     * instant, whatever the guest is drawing RIGHT NOW. Blitting at the
     * emulator's own frame boundary composites a finished frame with a
     * half-drawn one -- measured on the reference against a 256 KB card, and
     * reported as "vertical slabs from different frames". A display-start
     * change is the guest stating that the page it just left is COMPLETE, which
     * is the only instant an aliased page is known good.
     */
    x86_vga_modey_flips++;
    x86_video_page_flip();
    x86_video_modey_presented(1);
}

/* ---------------------------------------------------------------------------
 * WHEN THE FRAME LOOP MAY PAINT A MODE Y SCREEN BY ITSELF.
 *
 * THIS IS A PORT, NOT A DESIGN. It is references/dos_port_prior/dos_video.c
 * lines 1529-1656 -- `modey_presented`, `modey_idle` and DOS_MODEY_IDLE_FRAMES
 * -- transcribed, and 15-mode-y.md section 4 item 4 is its rationale. Four
 * rounds of local invention replaced it (an 8-frame timer, a 60-frame staleness
 * bound, a doubling back-off, then a cadence estimator with decay); each fixed
 * the bug the last one introduced, and the last one FLICKERED on hardware and
 * was reverted. What is left is the thing that was already known to work.
 *
 * The whole model is three lines of state:
 *
 *   - the screen is presented when the GUEST FLIPS (x86_vga_planar_start_write
 *     -> x86_video_page_flip), because a display-start change is the guest
 *     saying "the page I was displaying is complete", and with every page
 *     aliased into one page of storage that is the only instant it is known
 *     good. BOTH LCD buffers are painted there, or the firmware's unconditional
 *     swap alternates between this frame and the last one;
 *   - the frame after such a present the loop paints NOTHING, and starts the
 *     idle count over;
 *   - after DOS_MODEY_IDLE_FRAMES (8) frame-loop iterations with no flip, the
 *     hold is ABANDONED and the loop paints every frame exactly as every other
 *     mode does. ~130 ms at 60 Hz: long enough that a title pausing between
 *     frames does not flicker, short enough that a title which has stopped
 *     flipping altogether -- an intro screen or a menu drawn straight into the
 *     page it is displaying, which is what WOLF3D's do -- is not a frozen
 *     screen, and is REVEALED AS IT DRAWS rather than appearing all at once.
 *
 * WHAT THIS DELIBERATELY DOES NOT DO, and it is the point: it does not try to
 * infer whether the guest has finished drawing. Nothing observable separates
 * "quiet because the frame is finished" from "quiet in the middle of a frame",
 * so every rule built on that inference was wrong in one direction or the
 * other, and the elaborations needed to patch each case are what produced the
 * flicker. A title slower than 8 loop frames per flip TEARS here. That is the
 * reference's known, accepted trade -- 15-mode-y.md section 4, "the visible
 * artefact is TEARING" -- and x86_modey_mid_draw counts it rather than
 * pretending it is gone.
 *
 * -DX86_MODEY_PRESENT_ON_FLIP=0 is the reference's own -DDOS_MODEY_PRESENT_ON_
 * FLIP=0: no hold at all, paint every frame, the pure tearing model. It is the
 * negative control for this file (scripts/run_planar_controls.py, arm FLIP).
 */
#ifndef X86_MODEY_PRESENT_ON_FLIP
#define X86_MODEY_PRESENT_ON_FLIP 1
#endif

/* dos_video.c:1532. Frames with no page flip after which the hold is abandoned. */
#define X86_MODEY_IDLE_FRAMES   8u

volatile uint32_t x86_modey_fallbacks;    /* frames the LOOP painted          */
volatile uint32_t x86_modey_flip_gap;     /* frames between the last 2 flips  */
volatile uint32_t x86_modey_flip_gap_max;
/*
 * THE WITNESS, and under this policy it is a measurement rather than an alarm.
 * A loop paint inside a title that flips, with stores banked since that flip,
 * put a half-drawn page on the panel. The reference accepts those above 8 idle
 * frames; counting them is how "how much does this title tear" stops being an
 * argument and how a future change is graded against this baseline.
 */
volatile uint32_t x86_modey_mid_draw;     /* loop paints with stores pending  */
volatile uint32_t x86_modey_mid_draw_max; /* worst store count at such a paint*/

static uint32_t modey_presented;   /* a flip painted the screen last frame    */
static uint32_t modey_idle = X86_MODEY_IDLE_FRAMES;
static uint32_t modey_since_flip;  /* frames since the last flip -- witness   */
static uint32_t modey_flipped;     /* this title has flipped at least once    */
static uint32_t modey_stores_flip; /* x86_vga_planar_stores at the last flip  */

/* Per-ARMING policy state. The witnesses above are cumulative and host-visible;
   this is not. The reference gets this for free -- its `modey_idle` is forced
   to the limit by every non-Mode-Y blit -- but our paint_due() is only called
   at all while armed, so the arm does it explicitly. Starting AT the limit is
   what makes a title that never flips paint from its very first frame. */
void x86_video_modey_policy_reset(void)
{
    modey_presented = 0;
    modey_idle = X86_MODEY_IDLE_FRAMES;
    modey_since_flip = 0;
    modey_flipped = 0;
    modey_stores_flip = x86_vga_planar_stores;
}

void x86_video_modey_presented(int from_flip)
{
    if (!from_flip)
        return;         /* a loop paint changes no policy state: dos_video.c
                           falls through to the blit and leaves modey_idle at
                           the limit, so it keeps painting until the next flip */
    x86_modey_flip_gap = modey_since_flip;
    if (modey_since_flip > x86_modey_flip_gap_max)
        x86_modey_flip_gap_max = modey_since_flip;
    modey_since_flip = 0;
    modey_stores_flip = x86_vga_planar_stores;
    modey_flipped = 1;
    modey_presented = 1;
}

int x86_video_modey_paint_due(void)
{
    /* Every other mode owes a paint every frame: its storage is not aliased,
       so there is no half-drawn page to catch. dos_video.c spells this as the
       `else` that parks modey_idle at the limit. */
    if (!x86_vga_modey_armed) {
        modey_idle = X86_MODEY_IDLE_FRAMES;
        return 1;
    }

    modey_since_flip++;

#if !X86_MODEY_PRESENT_ON_FLIP
    return 1;                       /* THE NEGATIVE CONTROL: the tearing model */
#else
    /* dos_video.c:1645 */
    if (modey_presented) {
        modey_presented = 0;
        modey_idle = 0;
        return 0;
    }
    if (modey_idle < X86_MODEY_IDLE_FRAMES) {
        modey_idle++;
        return 0;
    }

    x86_modey_fallbacks++;
    /* Only meaningful for a title that FLIPS: "half-drawn" is measured against
       the last frame the guest called complete, and a title that never flips
       has never called one complete. Counting those would make the witness read
       high for exactly the screens the hatch is there to reveal. */
    if (modey_flipped && x86_vga_planar_stores != modey_stores_flip) {
        uint32_t n = x86_vga_planar_stores - modey_stores_flip;
        x86_modey_mid_draw++;
        if (n > x86_modey_mid_draw_max)
            x86_modey_mid_draw_max = n;
    }
    return 1;
#endif
}

/* The frame loop owes the Mode Y screen nothing now: what the next
   x86_video_modey_paint_due() will say, without its bookkeeping. */
int x86_video_modey_quiet(void)
{
    return x86_vga_modey_armed && X86_MODEY_PRESENT_ON_FLIP
        && (modey_presented || modey_idle < X86_MODEY_IDLE_FRAMES);
}

/* "The page you were displaying is finished; show it." Overridden by the
   frame loop on the device; a no-op in the tier-1 harness and anywhere else
   with no LCD, so every link resolves. */
__attribute__((weak)) void x86_video_page_flip(void) { }
