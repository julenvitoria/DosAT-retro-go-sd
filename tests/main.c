#include <stdint.h>
#include <string.h>
#include "../lib/FatFs/ff.h"

#include "../cutils.h"
#include "../x86_cpu.h"
#include "../x86_arena.h"
#include "../x86_video_planar.h"
#include "../x86_pager.h"
#include "../x86_pgfile.h"
#include "../x86_xms.h"
#include "../x86_ems.h"
#include "../x86_cd.h"
#include "../x86_mod.h"
#include "../x86_mouse.h"
#include "../x86_profile.h"
#include "../x86_osk.h"
#include "../x86_opl.h"

// Address-translation fold. Entries are OFFSETS (host = guest_linear + k), and
// every index the 12-bit lookup can produce must exist -- a short table meant
// the walk read past its end and a zero entry aliased address 0, which is ITCM.
uint32_t guest_page_table[FOLD_ENTRIES] __attribute__((section(".dtcm_bss")));
/* The pager's per-page state, in DTCM as it is in a real core -- there it is
   handed out by mem_ctl(GW_MEM_DTC), here it is placed. */
uint8_t pager_tables[X86_PG_TABLE_BYTES] __attribute__((section(".dtcm_bss")));
/* Mode records: four dispatch tables plus their headers. Over-allocated by one
   record so x86_build_mode_records can align the base up to 8 KB, which the
   66/67 EORs require. */
static uint8_t mode_record_block[X86_MODE_RECORDS_BYTES + X86_MODE_RECORDS_ALIGN]
    __attribute__((section(".dtcm_bss")));
extern uint32_t *guest_page_table_ptr;   // what the interpreter dereferences
extern X86CPUState cpu_state_dtcm;
extern void x86_cpu_interp_asm(void);
extern void vdisk_init(void *base, uint32_t size);

// We need to map up to 0xB8000 + 16KB (CGA memory)
// 0xB8000 + 16KB = 753664 bytes (736KB + 16KB = 752KB)
uint8_t test_ram[752 * 1024] __attribute__((aligned(4096)));

extern uint32_t _estack; // Typically defined in linker script, or we can just hardcode end of DTCM
#define DTCM_END 0x20020000

void Reset_Handler(void);
void Fault_Handler(void);

// Cortex-M Vector Table.
//
// This used to be two entries (SP + Reset). With no fault handler a bus error
// escalated to HardFault with nowhere to go, the device wedged, and the Python
// harness saw an indistinguishable timeout -- which is exactly how the
// unconfigured-OCTOSPI bug stayed invisible. Faults are now latched and readable.
__attribute__((section(".isr_vector"), used))
uint32_t vector_table[] = {
    DTCM_END,                   //  0 Initial SP
    (uint32_t)&Reset_Handler,   //  1 Reset
    (uint32_t)&Fault_Handler,   //  2 NMI
    (uint32_t)&Fault_Handler,   //  3 HardFault
    (uint32_t)&Fault_Handler,   //  4 MemManage
    (uint32_t)&Fault_Handler,   //  5 BusFault
    (uint32_t)&Fault_Handler,   //  6 UsageFault
    0, 0, 0, 0,                 //  7-10 reserved
    (uint32_t)&Fault_Handler,   // 11 SVCall
    (uint32_t)&Fault_Handler,   // 12 DebugMonitor
    0,                          // 13 reserved
    (uint32_t)&Fault_Handler,   // 14 PendSV
    (uint32_t)&Fault_Handler,   // 15 SysTick
};

volatile uint32_t run_flag = 0;
volatile uint32_t run_benchmark_flag = 0;
volatile uint32_t benchmark_cycles = 0;
volatile uint32_t benchmark_insns = 0;   // measured, not assumed by the host
volatile uint32_t benchmark_filesize = 0;
volatile uint32_t debug_log[256];
volatile uint32_t debug_log_idx = 0;

// Host-triggered. The guest image lives in memory-mapped external flash, which
// requires OCTOSPI setup this bare-metal firmware does not do, so loading it is
// NOT attempted at reset -- on silicon that bus-faults. The host sets this only
// on targets where extflash is known good. Opcode tests and the benchmark need
// no disk and run regardless.
volatile uint32_t load_guest_flag = 0;

/* Video self-test. The host writes a pattern into cga_test_vram, raises the
   flag, and reads cga_test_out back to check the expansion independently. */
/* DOS arena self-test. The host arms it and reads the results back; the MCB
   chain lives in guest memory so the host can also walk it independently. */
volatile uint32_t run_dos_flag = 0;
volatile uint32_t dos_r[32];

/* HLE stub planting. The stubs and the bare-IRET default sit in guest memory;
   the host checks they land BELOW the DOS arena, because anything at or above
   it is handed to a program and overwritten. */
volatile uint32_t run_hle_flag = 0;
volatile int32_t hle_r = -99;

/* Keyboard self-test: the BDA ring and INT 16h, driven from guest code.
   The producer is the SAME function INT 09h dispatches to, so this exercises
   the real path from a scancode on port 0x60 to a key in AX. */
volatile uint32_t run_kbd_flag = 0;
volatile uint32_t kbd_r[20];

/* On-screen keyboard self-test. The OSK is a front end over the SAME injection
   path the buttons use, so what has to be proved is that a grid press turns
   into the right SCANCODES and that the BIOS decodes them into the right BDA
   entry -- shift included, which is the part with no other witness. */
volatile uint32_t run_osk_flag = 0;
volatile uint32_t osk_r[32];

/* DOS file I/O self-test: INT 21h 3Dh/3Fh/42h/3Eh/43h/4Eh/4Fh, driven from
   GUEST code against a FAT12 volume the HOST built in dosfile_img.

   It needs its own disk rather than the shipped .dsk: the expected bytes have
   to be written by the test, not read out of a title's data file. 64 KB is the
   smallest valid FAT12 geometry (see scripts/common/fat12.py). */
#define DOSFILE_IMG_BYTES (128u * 512u)
uint8_t dosfile_img[DOSFILE_IMG_BYTES] __attribute__((aligned(4)));
volatile uint32_t run_dosfile_flag = 0;
volatile uint32_t dosfile_r[40];

/* MZ LOAD self-test: x86_dos_exec() end to end, against an .EXE the host built
   on dosfile_img.

   This is the gap that let a corrupted program load ship. Nothing else in the
   suite runs a real MZ image through the PSP/environment path, so every DOS
   test passed both before and after a change that loaded WOLF3D.EXE as
   garbage. What matters is not that exec RETURNS 0 -- it did, throughout -- it
   is that the IMAGE IS INTACT AT THE ENTRY POINT and that the PSP the program
   is about to read describes the block it was actually given. The host does
   the comparison: it wrote the file, so it knows every byte that must appear
   at load_seg, and it can walk the PSP fields itself rather than trusting a
   checksum computed by the code under test. */
volatile uint32_t run_dosexec_flag = 0;
volatile uint32_t dosexec_r[16];

/* EXEC self-test: INT 21h AH=4Bh, driven by a real parent program that EXECs a
   real child, both built by the host on dosfile_img.

   Nothing may be asserted from the host here except by reading what the GUESTS
   wrote. The load half is already covered above; what this arm exists for is
   the half that cannot be checked without running both programs -- that the
   child gets its own PSP with the parent's segment in it, that the child's
   relocations were applied, and above all THAT THE PARENT COMES BACK. A
   re-entrant exec that loads perfectly and never returns looks identical from
   the host to one that works, right up until the title derails into the IVT.

   The two programs leave their evidence at linear 0x500 -- the DOS scratch
   area, below the arena at 0x700, so no allocation can ever land on it. */
#define DOSEXEC2_MARK  0x0500u
volatile uint32_t run_dosexec2_flag = 0;
volatile uint32_t dosexec2_r[16];

/* OVERLAY self-test: INT 21h AH=4Bh AL=03h.

   The claim an overlay load makes is narrower than EXEC's and so is the test:
   the bytes landed at the segment THE CALLER CHOSE, the relocation table was
   applied with THE FACTOR THE CALLER SUPPLIED (which is not necessarily that
   segment -- that separation is the entire content of AL=03h), and control
   came straight back to the caller with CF clear.

   The host cannot assert any of that from a counter. So a real HOST.EXE picks
   a segment, overlay-loads a real OVL.EXE into it, and then FAR CALLS into the
   loaded image; the overlay computes a sentinel FROM ITS OWN RELOCATED WORD
   and returns it. A sentinel that comes back right proves the image is intact,
   correctly relocated and reachable -- three facts one byte can carry only
   because the overlay had to execute to produce it.

   Evidence goes at linear 0x520, above the EXEC arm's 32 bytes at 0x500 and
   still inside the DOS scratch area below the arena at 0x700. */
#define DOSOVL_MARK  0x0520u
volatile uint32_t run_dosovl_flag = 0;
volatile uint32_t dosovl_r[16];

volatile uint32_t run_nor_flag = 0;
volatile uint32_t nor_r[40];

volatile uint32_t run_norwd_flag = 0;
volatile uint32_t norwd_r[12];

volatile uint32_t run_a20_flag = 0;
volatile uint32_t a20_r[24];

/* IN DTCM, NOT .bss, AND THAT IS NOT A PREFERENCE. The harness's RAM_EMU has
   no slack at all -- 128 bytes of new result array overflowed it by 176 the
   first time this arm was built, the same 176 the pager's own table note
   records. DTCM is where the harness keeps its page table and CPU state and it
   has room; a result block is host-readable wherever it lives. */
volatile uint32_t run_hma_flag __attribute__((section(".dtcm_bss")));
volatile uint32_t hma_r[32] __attribute__((section(".dtcm_bss")));

/* The arena runs against a region of the harness's OWN choosing -- 40 pages,
   so every expected number below is arithmetic this test can state, not
   whatever the LCD bonus pool happened to release.
   It is carved out of the TOP of test_ram rather than declared: 160 KB of new
   .bss does not fit in any region of this harness (RAM_EMU, RAM_UC and AHBRAM
   were each tried and each overflowed), and the arena arm runs no guest code,
   so the guest's memory is idle while it does. test_ram is 4096-aligned, so
   the offset keeps the region page-aligned. */
#define ARENA_TEST_PAGES 40u
#define ARENA_TEST_OFF   (512u * 1024u)
#define arena_test_mem   (test_ram + ARENA_TEST_OFF)
volatile uint32_t run_arena_flag = 0;
volatile uint32_t arena_r[32];

volatile uint32_t run_pager_flag = 0;
volatile uint32_t pager_r[126];

/* The pagefile, as a plain RAM buffer.
 *
 * This is the whole point of x86_pg_read_fn/x86_pg_write_fn living in
 * x86_pager.h rather than the pager knowing what an SD card is: eviction and
 * page-in are exercised end to end at tier 1 with no card, no FatFs and no
 * firmware. Carved out of the TOP of test_ram for the same reason the arena
 * region is -- 32 KB of new .bss does not fit in any region of this harness.
 * 8 slots, one per page of the pager window. */
#define PGF_OFF    (720u * 1024u)
#define PGF_SLOTS  8u
static uint32_t pgf_first_slot;         /* slot 0 of the buffer, in pages */
static uint32_t pgf_writes, pgf_reads, pgf_fail;
static int pgf_read(uint32_t slot, void *dst)
{
    if (slot - pgf_first_slot >= PGF_SLOTS) { pgf_fail++; return -1; }
    memcpy(dst, test_ram + PGF_OFF + (slot - pgf_first_slot) * 4096u, 4096u);
    pgf_reads++;
    return 0;
}
static uint32_t pgf_room = ~0u;             /* writes until the card is full */
static int pgf_write(uint32_t slot, const void *src)
{
    if (slot - pgf_first_slot >= PGF_SLOTS) { pgf_fail++; return -1; }
    if (!pgf_room) return -1;
    if (pgf_room != ~0u) pgf_room--;
    memcpy(test_ram + PGF_OFF + (slot - pgf_first_slot) * 4096u, src, 4096u);
    pgf_writes++;
    return 0;
}


/* ===========================================================================
 * THE PAGEFILE SLOT RING -- x86_pgfile.c, driven against a RAM file.
 *
 * The allocator that decides WHERE an evicted page's bytes land is the one
 * part of the writeback path that used to live in src/main.c, where nothing
 * below tier 3 can reach it. It is here now, and this arm drives it the way
 * the pager does: claim a slot, write, commit -- and then read the page back
 * and compare, which is the only check that matters.
 *
 * The store is a plain array of slots, so a slot number that is wrong shows up
 * as WRONG BYTES rather than as a counter. THE TWO NEGATIVE CONTROLS ARE THE
 * POINT: one corrupts the bytes under the mapped slot, the other reads the
 * page from the slot it occupied BEFORE its last write -- exactly what a
 * read that overtook a pending write would see -- and both must be caught by
 * the same comparison that passes above them. A test that cannot fail is not
 * evidence.
 */
volatile uint32_t run_pgfile_flag = 0;
/* .test_bss (RAM_UC): this harness's RAM_EMU .bss has no room -- see TEST.ld. */
volatile uint32_t pgfile_r[24] __attribute__((section(".test_bss")));

#define PGR_SLOTS   X86_PGF_RING_SLOTS
#define PGR_OWN     8u
#define PGR_AUXF    64u
#define PGR_AUXN    4u

/* One byte per slot is enough to tell copies apart: every page writes a
   distinct pattern and the comparison is over that byte. It lives in the same
   corner of test_ram the pager arm's RAM pagefile uses -- .bss in this harness
   is 176 bytes from overflowing and a new array is not free. */
#define pgr_store  ((uint8_t *)(test_ram + PGF_OFF))
static uint32_t pgr_write_fail;         /* forces the next write to fail */

/* The writeback, exactly as src/main.c sequences it. */
static int pgr_write(uint32_t page, uint8_t val)
{
    uint32_t slot = x86_pgf_slot_claim(page);
    if (slot == X86_PGF_NO_SLOT)
        return -1;
    int ok = !pgr_write_fail;
    if (ok)
        pgr_store[slot] = val;          /* the 4 KB, in one byte */
    x86_pgf_commit(page, slot, ok);
    return ok ? (int)slot : -1;
}

/* The refill. -1 for a page with no copy at all. */
static int pgr_read(uint32_t page)
{
    uint32_t slot = x86_pgf_slot_of(page);
    if (slot == X86_PGF_NO_SLOT)
        return -1;
    return pgr_store[slot];
}

static void pgfile_test_run(void)
{
    for (uint32_t i = 0; i < 24; i++)
        pgfile_r[i] = 0;
    memset(pgr_store, 0, PGR_SLOTS);
    pgr_write_fail = 0;
    x86_pgf_map_init(PGR_OWN, PGR_AUXF, PGR_AUXN);

    /* ---- a page written, evicted and read back is byte-identical -------- */
    int s0 = pgr_write(3u, 0xA5);
    pgfile_r[0] = (s0 >= 0);                                  /* 1 */
    pgfile_r[1] = (pgr_read(3u) == 0xA5);                     /* 1 */

    /* ---- a REWRITE APPENDS: a different slot, and the old one freed ----- */
    int s1 = pgr_write(3u, 0x5A);
    pgfile_r[2] = (s1 >= 0 && s1 != s0);                      /* 1 */
    pgfile_r[3] = (x86_pgf_slot_live((uint32_t)s0) == 0);     /* 1 */
    pgfile_r[4] = (x86_pgf_slot_live((uint32_t)s1) == 1);     /* 1 */
    pgfile_r[5] = (pgr_read(3u) == 0x5A);                     /* 1 */

    /* NEGATIVE CONTROL 1 -- the bytes under the mapped slot are corrupted.
       If this does not read 1, the comparison above proves nothing. */
    pgr_store[s1] ^= 0xFFu;
    pgfile_r[6] = (pgr_read(3u) != 0x5A);                     /* 1 */
    pgr_store[s1] ^= 0xFFu;
    pgfile_r[7] = (pgr_read(3u) == 0x5A);                     /* 1: restored */

    /* NEGATIVE CONTROL 2 -- READ THE OLD COPY. This is what a refill that
       overtook a pending writeback would get, and it must NOT be what the map
       hands back. The old slot still holds the previous generation. */
    pgfile_r[8] = (pgr_store[s0] == 0xA5);                    /* 1 */
    pgfile_r[9] = (pgr_store[s0] != pgr_store[s1]);           /* 1: caught */

    /* ---- a FAILED write leaves the page on the copy it already had ------ */
    pgr_write_fail = 1;
    int sf = pgr_write(3u, 0x11);
    pgr_write_fail = 0;
    pgfile_r[10] = (sf < 0);                                  /* 1 */
    pgfile_r[11] = (x86_pgf_slot_of(3u) == (uint32_t)s1);     /* 1: unmoved */
    pgfile_r[12] = (pgr_read(3u) == 0x5A);                    /* 1: intact  */

    /* ---- a live slot is NEVER handed out, all the way round the ring ---- */
    /* Every pageable page gets a copy; then every page is rewritten four
       times, which is comfortably more claims than the ring has slots, so the
       cursor wraps and has to step over the live ones. */
    uint32_t collisions = 0, live_pages = 0;
    for (uint32_t pg = 0; pg < PGR_OWN; pg++)
        if (pgr_write(pg, (uint8_t)(0x40u + pg)) >= 0) live_pages++;
    for (uint32_t pg = 0; pg < PGR_AUXN; pg++)
        if (pgr_write(PGR_AUXF + pg, (uint8_t)(0x80u + pg)) >= 0) live_pages++;
    pgfile_r[13] = live_pages;                                /* 12 */

    for (uint32_t round = 0; round < 4u; round++) {
        for (uint32_t pg = 0; pg < PGR_OWN; pg++) {
            uint32_t before = x86_pgf_slot_of(pg);
            uint32_t claim = x86_pgf_slot_claim(pg);
            /* The claim may only be a slot no OTHER page owns. */
            for (uint32_t q = 0; q < PGR_OWN; q++)
                if (q != pg && x86_pgf_slot_of(q) == claim)
                    collisions++;
            for (uint32_t q = 0; q < PGR_AUXN; q++)
                if (x86_pgf_slot_of(PGR_AUXF + q) == claim)
                    collisions++;
            (void)before;
            pgr_store[claim] = (uint8_t)(0x40u + pg);
            x86_pgf_commit(pg, claim, 1);
        }
    }
    pgfile_r[14] = collisions;                                /* 0 */
    pgfile_r[15] = x86_pgf_slot_full;                         /* 0 */

    /* Every page still reads back its own pattern after all that churn. */
    uint32_t wrong = 0;
    for (uint32_t pg = 0; pg < PGR_OWN; pg++)
        if (pgr_read(pg) != (int)(0x40u + pg)) wrong++;
    for (uint32_t pg = 0; pg < PGR_AUXN; pg++)
        if (pgr_read(PGR_AUXF + pg) != (int)(0x80u + pg)) wrong++;
    pgfile_r[16] = wrong;                                     /* 0 */

    /* ---- the ring DID wrap, or the arm above proved nothing ------------- */
    pgfile_r[17] = (x86_pgf_slot_reuses > 0u);                /* 1 */

    /* ---- a page outside both windows is refused, loudly ----------------- */
    uint32_t before_unp = x86_pgf_unpageable;
    pgfile_r[18] = (x86_pgf_slot_claim(PGR_OWN + 1u) == X86_PGF_NO_SLOT);  /* 1 */
    pgfile_r[19] = (x86_pgf_unpageable == before_unp + 1u);   /* 1 */
    pgfile_r[20] = (x86_pgf_slot_of(PGR_OWN + 1u) == X86_PGF_NO_SLOT); /* 1 */

    /* ---- reset forgets every copy -------------------------------------- */
    x86_pgf_map_reset();
    pgfile_r[21] = (x86_pgf_slot_of(3u) == X86_PGF_NO_SLOT);  /* 1 */
    pgfile_r[22] = (pgr_read(3u) == -1);                      /* 1 */
    pgfile_r[23] = x86_pgf_slot_live(0u) ? 0u : 1u;           /* 1 */
}

volatile uint32_t run_seam_flag = 0;
volatile uint32_t seam_r[24];
/* Which fold the seam arm installs: 0 = NON-CONTIGUOUS (the defect), 1 = the
   two granules laid out back to back. The second is the NEGATIVE CONTROL --
   the same guest program, the same expectations, a fold in which no seam can
   exist. If it ever fails, the arm is wrong about something other than the
   seam. Driven from the host so one build answers both. */
volatile uint32_t seam_contiguous = 0;
/* THE CODE-STREAM SEAM. Which straddle the arm places at the granule boundary:
   0 = the displacement, 1 = the immediate, 2 = the opcode itself (so the ModRM
   and its displacement are both on the far side). Driven from the host so one
   build answers all three -- see code_seam_test_run(). */
volatile uint32_t code_seam_case = 0;
volatile uint32_t run_code_seam_flag = 0;
volatile uint32_t code_seam_r[16];

volatile uint32_t run_video_flag = 0;
volatile uint32_t video_blit_cycles = 0;
uint8_t cga_test_vram[X86_VRAM_BYTES] __attribute__((section(".test_bss")));
uint8_t cga_test_out[320 * 240] __attribute__((section(".test_bss")));
/* 32-bit ARGB entries, matching lcd_set_clut(). */
uint32_t cga_test_palette[32] __attribute__((section(".test_bss")));
                                /* X86_TEXT_CLUT_ENTRIES: 32 is what the
                                    firmware needs for its darkened twins to
                                    line up with LCD_DARKEN_BIT, and what the
                                    anti-aliased text path allocates from */
/* Text-mode arms. run_video_flag 4 selects a mode (so the host can put the
   renderer into mode 3 and get the CLUT reloaded), 5 runs a scroll. The cell
   pattern itself is written straight into cga_test_vram, which IS the text
   buffer -- that is the path a real DOS program takes, poking B800:0 rather
   than going through INT 10h. */
/* VGA mode 13h. The aperture and the host palette block come from the caller
   in the real core (the LCD bonus pool); here they are just two buffers, which
   is the whole point of taking them as arguments rather than as .bss.
   vga_dac_arg is streamed through the DAC PORTS by arm 6, not memcpy'd into
   the DAC -- 0x3C9 is a stream and a test that bypassed it would not see the
   failure that models it as a latch. */
uint8_t  vga_test_aperture[X86_VGA_APERTURE_BYTES] __attribute__((section(".ahb_bss")));
uint8_t  vga_test_pal[X86_VGA_PALETTE_BYTES] __attribute__((section(".ahb_bss")));
uint8_t  vga_dac_arg[768] __attribute__((section(".ahb_bss")));
uint32_t vga_clut_out[256] __attribute__((section(".ahb_bss")));
volatile uint32_t vga_dac_readback[6];
/* Filler bytes arm 9 pushes into 0x3C9 AFTER indexing and BEFORE the palette.
   1 is a deliberate one-byte PHASE error -- the negative control, because a
   palette check that cannot fail is not a check. 768 is Wolf3D's real shape:
   it streams TWO full palettes, and the second is indexed only by the write
   cursor having wrapped, so a wrap that does not land on a multiple of 3
   rotates every channel of the second palette. */
volatile uint32_t vga_dac_prewrite = 0;
volatile uint32_t vga_hud_arg = 0;      /* X86_HUD_* | now << 8 */
volatile uint32_t vga_regs_out[11];   /* CRTC/Seq/GC/Attr write-then-read-back */   /* first two entries, read back via 0x3C7/0x3C9 */

volatile uint32_t text_mode_arg = 0x03;
volatile uint32_t text_scroll_arg = 0;      /* (attr << 8) | lines */

/* ---------------------------------------------------------------------------
 * PLANAR VGA -- unchained 13h ("Mode Y") and EGA 0Dh.
 *
 * These arms run GUEST CODE, and that is the whole point. The planar pipeline
 * hangs off the store hook in cpu_exec.S and off word `OUT dx,ax` writes to the
 * Sequencer and the Graphics Controller; a host-side test that called
 * x86_vga_planar_store() directly would exercise neither, and the reference
 * port's record is exactly that -- a 64,000-pixel test that drove the adapter
 * the way a TEST does passed unchanged through all five bugs that made a real
 * game render garbage (11-ega-planar.md, "Why the first test passed").
 *
 * So the host writes a program into guest memory and this runs it. The program
 * itself lives in tests/test_video.py, where it can carry its own commentary
 * next to the expectation it is supposed to satisfy.
 */
#define PLANAR_CODE_BASE 0x3000u
volatile uint32_t run_planar_flag = 0;
volatile uint32_t planar_r[20];

/*
 * MODE Y PRESENTATION POLICY -- which frames the loop paints.
 *
 * This is not a pixel question and no pixel test can ask it: at 64000/64000
 * exact, WHICH FRAMES the loop paints is still free. The policy is a PORT of
 * references/dos_port_prior/dos_video.c:1529-1656 -- present on the guest's
 * page flip, hold for at most 8 frames, then paint every frame -- so these arms
 * grade that and nothing more.
 *
 * The harness drives x86_video_modey_paint_due() directly, one call per
 * modelled frame, against a modelled guest: a flip is x86_video_modey_presented
 * (1) and "the guest drew this frame" is an increment of x86_vga_planar_stores.
 * No LCD, no CPU, no timing -- five scenarios and a count of paints.
 */
volatile uint32_t run_present_flag = 0;
volatile uint32_t present_r[8];

// Latched fault state, for the host to read over the debug backend.
volatile uint32_t fault_active = 0;   // 0 = none, else VECTACTIVE
volatile uint32_t fault_cfsr = 0;
volatile uint32_t fault_hfsr = 0;
volatile uint32_t fault_bfar = 0;
volatile uint32_t fault_pc = 0;
volatile uint32_t fault_lr = 0;

#define SCB_ICSR (*(volatile uint32_t *)0xE000ED04)
#define SCB_CFSR (*(volatile uint32_t *)0xE000ED28)
#define SCB_HFSR (*(volatile uint32_t *)0xE000ED2C)
#define SCB_BFAR (*(volatile uint32_t *)0xE000ED38)

__attribute__((naked, used)) void Fault_Handler(void)
{
    // Recover the stacked frame pointer (EXC_RETURN bit 2 selects MSP/PSP),
    // then hand it to C so the faulting PC/LR can be latched.
    __asm__ volatile(
        "tst  lr, #4            \n"
        "ite  eq                \n"
        "mrseq r0, msp          \n"
        "mrsne r0, psp          \n"
        "b    Fault_Handler_C   \n");
}

__attribute__((used)) void Fault_Handler_C(uint32_t *frame)
{
    fault_cfsr = SCB_CFSR;
    fault_hfsr = SCB_HFSR;
    fault_bfar = SCB_BFAR;
    fault_lr = frame[5];
    fault_pc = frame[6];
    fault_active = SCB_ICSR & 0x1FF;

    // Release any pending host wait so the harness reports a fault rather than
    // timing out with no information.
    run_flag = 0;
    run_benchmark_flag = 0;
    while (1) {
    }
}

#define DWT_CTRL (*(volatile uint32_t *)0xE0001000)
#define DWT_CYCCNT (*(volatile uint32_t *)0xE0001004)
#define CoreDebug_DEMCR (*(volatile uint32_t *)0xE000EDFC)

typedef struct {
    uint16_t signature;
    uint16_t bytes_in_last_block;
    uint16_t blocks_in_file;
    uint16_t num_relocs;
    uint16_t header_paragraphs;
    uint16_t min_extra_paragraphs;
    uint16_t max_extra_paragraphs;
    uint16_t ss;
    uint16_t sp;
    uint16_t checksum;
    uint16_t ip;
    uint16_t cs;
    uint16_t reloc_table_offset;
    uint16_t overlay_number;
} MZHeader;

// Load MZ executable into test_ram (which we assume starts at linear address 0)
// We will place the PSP at segment 0x0100 (linear 0x1000)
// The code will be loaded at segment 0x0110 (linear 0x1100)
int load_mz_executable(FIL *file) {
    MZHeader mz;
    UINT br;
    if (f_read(file, &mz, sizeof(MZHeader), &br) != FR_OK) return -1;
    if (mz.signature != 0x5A4D && mz.signature != 0x4D5A) return -1; // "MZ" or "ZM"
    
    uint32_t header_size = mz.header_paragraphs * 16;
    uint32_t load_size = mz.blocks_in_file * 512;
    if (mz.bytes_in_last_block) {
        load_size -= (512 - mz.bytes_in_last_block);
    }
    load_size -= header_size;
    
    uint16_t psp_segment = 0x0100;
    uint16_t load_segment = psp_segment + 0x10;
    uint32_t load_linear = load_segment * 16;
    
    if (load_linear + load_size > sizeof(test_ram)) {
        return -2; // File too large for our test_ram (16KB? Wait, test_ram is 16KB! ALLEYCAT is 55KB!)
    }
    
    // Seek to start of code
    f_lseek(file, header_size);
    f_read(file, &test_ram[load_linear], load_size, &br);
    
    // Read and apply relocations
    f_lseek(file, mz.reloc_table_offset);
    for (int i = 0; i < mz.num_relocs; i++) {
        uint16_t reloc[2]; // [offset, segment]
        if (f_read(file, reloc, 4, &br) != FR_OK) break;
        uint32_t reloc_addr = load_linear + (reloc[1] * 16) + reloc[0];
        uint16_t *target = (uint16_t *)&test_ram[reloc_addr];
        *target += load_segment;
    }
    
    // Initialize CPU state
    memset(&cpu_state_dtcm, 0, sizeof(cpu_state_dtcm));
    cpu_state_dtcm.sp_wrap = X86_SP_WRAP_16;
    
    // Set segments (ES=0, CS=1, SS=2, DS=3, FS=4, GS=5)
    cpu_state_dtcm.segs[1].sel = mz.cs + load_segment;
    cpu_state_dtcm.segs[1].base = (mz.cs + load_segment) * 16;
    
    cpu_state_dtcm.segs[2].sel = mz.ss + load_segment;
    cpu_state_dtcm.segs[2].base = (mz.ss + load_segment) * 16;
    
    cpu_state_dtcm.segs[3].sel = psp_segment;
    cpu_state_dtcm.segs[3].base = psp_segment * 16;
    cpu_state_dtcm.segs[0].sel = psp_segment;
    cpu_state_dtcm.segs[0].base = psp_segment * 16;
    
    cpu_state_dtcm.eip = mz.ip;
    cpu_state_dtcm.regs[4] = mz.sp; // ESP=4
    
    // Set up PSP (CD 20 at offset 0)
    test_ram[psp_segment * 16] = 0xCD;
    test_ram[psp_segment * 16 + 1] = 0x20;
    
    return 0;
}

/* --------------------------------------------------------------------------
 * Keyboard / INT 16h self-test.
 *
 * A scancode is queued on the controller and handed to x86_bios_kbd_irq() --
 * the exact function INT 09h dispatches to -- so the producer side is the
 * shipping one, not a re-implementation. The consumer side is GUEST code:
 * INT 16h AH=01 (peek, ZF reports empty) and AH=00 (blocking read), with the
 * results and the FLAGS the IRET actually delivered stored into guest memory
 * where the host can read them.
 */
#define KBD_CODE_BASE   0x2000u
#define KBD_RES_BASE    0x4000u

static const uint8_t kbd_guest_code[] = {
    /* --- phase A at 0x2000: peek an EMPTY buffer ------------------------ */
    0xB8, 0x00, 0x00,             /* MOV AX,0000                            */
    0xB4, 0x01,                   /* MOV AH,01                              */
    0xCD, 0x16,                   /* INT 16h                                */
    0xA3, 0x00, 0x40,             /* MOV [4000],AX  r0: AX on an empty peek */
    0x9C,                         /* PUSHF                                  */
    0x58,                         /* POP AX                                 */
    0xA3, 0x02, 0x40,             /* MOV [4002],AX  r1: FLAGS, ZF must be 1 */
    0xF4,                         /* HLT                                    */
};

/* Phase B is placed at a fixed offset so the host and the harness agree. */
#define KBD_PHASE_B     0x2020u
static const uint8_t kbd_guest_code_b[] = {
    0xB4, 0x01,                   /* MOV AH,01   peek with a key waiting    */
    0xCD, 0x16,                   /* INT 16h                                */
    0xA3, 0x04, 0x40,             /* MOV [4004],AX  r2: the key             */
    0x9C, 0x58,                   /* PUSHF ; POP AX                         */
    0xA3, 0x06, 0x40,             /* MOV [4006],AX  r3: FLAGS, ZF must be 0 */
    0xB4, 0x01,                   /* MOV AH,01   peek again                 */
    0xCD, 0x16,                   /* INT 16h                                */
    0xA3, 0x08, 0x40,             /* MOV [4008],AX  r4: non-destructive     */
    0xB8, 0x00, 0x00,             /* MOV AX,0000                            */
    0xCD, 0x16,                   /* INT 16h AH=00: dequeue                 */
    0xA3, 0x0A, 0x40,             /* MOV [400A],AX  r5: the key             */
    0xB4, 0x01,                   /* MOV AH,01   drained now                */
    0xCD, 0x16,                   /* INT 16h                                */
    0x9C, 0x58,                   /* PUSHF ; POP AX                         */
    0xA3, 0x0C, 0x40,             /* MOV [400C],AX  r6: FLAGS, ZF must be 1 */
    0xF4,                         /* HLT                                    */
};

/* Phase C: the same read, used after the ring has been walked to its end so
   the push and the pop both have to wrap. */
#define KBD_PHASE_C     0x2080u
static const uint8_t kbd_guest_code_c[] = {
    0xB8, 0x00, 0x00,             /* MOV AX,0000                            */
    0xCD, 0x16,                   /* INT 16h AH=00                          */
    0xA3, 0x0E, 0x40,             /* MOV [400E],AX  r7: the wrapped key     */
    0xF4,                         /* HLT                                    */
};

static void kbd_test_reset_cpu(uint32_t eip)
{
    memset(&cpu_state_dtcm, 0, sizeof(cpu_state_dtcm));
    cpu_state_dtcm.sp_wrap = X86_SP_WRAP_16;
    for (int i = 0; i < 6; i++)
        cpu_state_dtcm.segs[i].limit = 0xFFFF;   /* real mode, CS.D clear */
    cpu_state_dtcm.eip = eip;
    cpu_state_dtcm.regs[4] = 0x1F00;             /* ESP */
    cpu_state_dtcm.eflags = 0x0002;
    cpu_state_dtcm.idtr_base = 0;
    cpu_state_dtcm.idtr_limit = 0x3FF;
    cpu_state_dtcm.hle_enabled = 1;
    cpu_state_dtcm.pit_counter = 20000;
    cpu_state_dtcm.pit_reload = 20000;
}

/* Run until the guest HLTs, servicing HLE exits the way the core's frame loop
   does. Returns the exit reason it stopped on. */
static uint32_t kbd_test_run_to_halt(void)
{
    /* Bounded: a guest that never halts must FAIL the test, not hang the
       harness. Every service is a round too, and test_lookups asks for 230. */
    for (int guard = 0; guard < 400; guard++) {
        x86_cpu_interp_asm();
        if (cpu_state_dtcm.exit_reason == X86_EXIT_HLE_INT) {
            /* CLEARED FIRST, exactly as the shipping frame loop does it
               (src/main.c). A service is allowed to set exit_reason itself --
               INT 21h AH=4Ch does, that is how a program stops the machine --
               and clearing it AFTERWARDS threw that away. The guest then ran
               straight past its own terminate into whatever followed it. No
               arm noticed because every other guest here ends in HLT; the EXEC
               arm ends in AH=4Ch, and saw its parent run a second time. */
            cpu_state_dtcm.exit_reason = 0;
            x86_hle_service();
            if (cpu_state_dtcm.exit_reason != 0)
                return cpu_state_dtcm.exit_reason;
            continue;
        }
        if (cpu_state_dtcm.exit_reason == X86_EXIT_TIMER) {
            cpu_state_dtcm.exit_reason = 0;
            cpu_state_dtcm.pit_counter = 20000;
            continue;
        }
        return cpu_state_dtcm.exit_reason;
    }
    return 0xFFFFFFFFu;
}

static uint16_t kbd_bda_r16(uint32_t off)
{
    return (uint16_t)(test_ram[0x400 + off] | (test_ram[0x401 + off] << 8));
}
static void kbd_bda_w16(uint32_t off, uint16_t v)
{
    test_ram[0x400 + off] = (uint8_t)v;
    test_ram[0x401 + off] = (uint8_t)(v >> 8);
}

/* ---------------------------------------------------------------------------
 * Mode switching, driven by GUEST code through INT 10h.
 *
 * The other video arms call x86_video_set_mode() from the host, which proves
 * the renderer but says nothing about the path a real program takes. Alley
 * Cat's defect lived on that path: the mode was set through the BIOS, followed
 * correctly, and the CHARACTERS printed afterwards were still stored as
 * char/attr pairs into pixel memory. So this arm executes the guest's own
 *
 *      MOV AX,000m / INT 10h        (set mode)
 *      MOV AH,0E / MOV AL,ch / INT 10h   (teletype one character)
 *
 * and the host then renders and compares. Only this can catch a regression in
 * which the mode is adopted and the character path is not told.
 */
#define MSW_CODE_BASE   0x2600u
#define MSW_TTY_BASE    0x2620u

volatile uint32_t run_modeswitch_flag = 0;
volatile uint32_t msw_mode_arg = 3;         /* AL for the mode set   */
volatile uint32_t msw_bx_arg = 0;           /* BX for the same call */
volatile uint32_t msw_char_arg = 'A';       /* AL for the teletype   */
volatile uint32_t msw_r[6];

/* 0: mode after   1: is_text   2: text cols   3: BDA 0x449   4: BDA 0x44A
   5: guest exit reason */
static void msw_snapshot(void)
{
    msw_r[0] = x86_video_mode();
    msw_r[1] = (uint32_t)x86_video_is_text();
    msw_r[2] = x86_video_text_cols();
    msw_r[3] = test_ram[0x449];
    msw_r[4] = (uint32_t)(test_ram[0x44A] | (test_ram[0x44B] << 8));
}

static void modeswitch_test_init(void)
{
    static const uint8_t hle_vectors[] = { 0x08, 0x09, 0x10, 0x16, 0x1A, 0x20, 0x21 };
    static const uint8_t set_mode_code[] = {
        0xB8, 0x03, 0x00,             /* MOV AX,0003 (patched by the host)    */
        0xBB, 0x00, 0x00,             /* MOV BX,0    (patched by the host)    */
        0xCD, 0x10,                   /* INT 10h                              */
        0xF4,                         /* HLT                                  */
    };
    static const uint8_t tty_code[] = {
        0xB4, 0x0E,                   /* MOV AH,0E                            */
        0xB0, 0x41,                   /* MOV AL,'A'  (patched by the host)    */
        0xB7, 0x00,                   /* MOV BH,0                             */
        0xB3, 0x03,                   /* MOV BL,3    (graphics fg colour)     */
        0xCD, 0x10,                   /* INT 10h                              */
        0xF4,                         /* HLT                                  */
    };

    x86_video_init(cga_test_vram, cga_test_palette);
    x86_video_dac_default((uint8_t *)vga_test_pal);
    x86_video_set_aperture(vga_test_aperture, vga_test_pal);
    x86_bios_init();
    x86_hle_install(hle_vectors, sizeof(hle_vectors));
    memcpy(&test_ram[MSW_CODE_BASE], set_mode_code, sizeof(set_mode_code));
    memcpy(&test_ram[MSW_TTY_BASE], tty_code, sizeof(tty_code));
    msw_snapshot();
}

/* AH comes from the host too: msw_mode_arg is the whole AX, msw_bx_arg the BX.
   Every older caller passes a bare mode number, which is AH=00. */
static void modeswitch_test_set(void)
{
    test_ram[MSW_CODE_BASE + 1] = (uint8_t)msw_mode_arg;
    test_ram[MSW_CODE_BASE + 2] = (uint8_t)(msw_mode_arg >> 8);
    test_ram[MSW_CODE_BASE + 4] = (uint8_t)msw_bx_arg;
    test_ram[MSW_CODE_BASE + 5] = (uint8_t)(msw_bx_arg >> 8);
    kbd_test_reset_cpu(MSW_CODE_BASE);
    msw_r[5] = kbd_test_run_to_halt();
    msw_snapshot();
}

/*
 * Bring the machine up the way the real core does for a planar mode.
 *
 * THE FOLD HAS TO BE REMAPPED, and forgetting it is the failure this comment
 * exists to prevent. test_ram is identity-mapped from guest 0, so guest
 * 0xA0000 lands in test_ram by default -- NOT in vga_test_aperture, which is
 * what x86_video_set_aperture() gave the store hook. The hook compares the
 * resolved host pointer against cpu->vga_base, so with the default mapping it
 * never fires and every planar store lands raw in plain RAM: a screen of
 * nothing, from a test that ran to completion. x86_video_map() is the same call
 * the core makes and it is what makes the two agree.
 *
 * THE ARENA HAS TO EXIST, for the same class of reason. Mode Y's off-screen
 * cache at 0xC300 is an arena claim; with no arena the claim is refused, the
 * cache-staged rows are discarded, and 25 rows come out wrong for a reason that
 * has nothing to do with the code under test.
 */
static void planar_test_init(void)
{
    static const uint8_t hle_vectors[] = { 0x08, 0x09, 0x10, 0x16, 0x1A, 0x20, 0x21 };

    x86_video_init(cga_test_vram, cga_test_palette);
    x86_video_set_aperture(vga_test_aperture, vga_test_pal);
    x86_video_map();
    x86_arena_reset();
    /* EXACTLY 8 PAGES, and the number is the point. The EGA card is sized from
       the arena now (x86_video.c, planar_storage_follow), so an arena of
       whatever size would give this arm whatever card -- and the arm's whole
       lower band, plus its read-back at window offset 0x5000, asserts that
       stores PAST the fitted card are discarded. 32,768 bytes is one block of
       4 x 8,192 offsets, the classic card these expectations are written
       against, and it is also exactly Mode Y's off-screen cache. The
       enlargement itself is tested by the egafit arm, against the layout the
       real core claims. */
    x86_arena_add_region(arena_test_mem, 8u * 4096u);
    x86_bios_init();
    x86_hle_install(hle_vectors, sizeof(hle_vectors));
    for (unsigned i = 0; i < 20; i++)
        planar_r[i] = 0;
    /* Reset the write-class mix with the arm, not with the process: the
       coverage assertion is about the stores THIS arm makes, and an earlier
       arm's leftovers would make it pass without entering anything. */
    x86_vga_planar_cls_plane = 0;
    x86_vga_planar_cls_copy = 0;
    x86_vga_planar_cls_general = 0;
}

static void planar_test_run(void)
{
    kbd_test_reset_cpu(PLANAR_CODE_BASE);
    planar_r[7] = kbd_test_run_to_halt();
    planar_r[0] = x86_video_mode();
    planar_r[1] = test_ram[0x449];
    planar_r[2] = (uint32_t)x86_vga_is_unchained();
    planar_r[3] = x86_vga_modey_page;
    planar_r[4] = x86_vga_planar_stores;
    planar_r[5] = x86_vga_planar_lost;
    planar_r[6] = x86_vga_modey_flips;
    planar_r[8] = x86_vga_latch_loads;
    planar_r[9] = x86_vga_latch_miss;
    planar_r[10] = x86_vga_ega_armed;
    planar_r[11] = x86_arena_free;
    /* The off-screen cache, in the only two terms that matter: how far up the
       window it reaches, and whether anything was thrown away past it. A
       discard COUNT alone cannot say how much bigger the cache needs to be --
       _hi and _lo can. */
    planar_r[12] = x86_vga_modey_cache_offs;
    planar_r[13] = x86_vga_modey_lost_cache;
    planar_r[14] = x86_vga_modey_lost_hi;
    planar_r[15] = x86_vga_modey_lost_lo;
    /* Write-class mix. The host asserts all three are non-zero: that is what
       makes "64000/64000 exact" a statement about the two FAST paths and not
       only about the general one. */
    planar_r[16] = x86_vga_planar_cls_plane;
    planar_r[17] = x86_vga_planar_cls_copy;
    planar_r[18] = x86_vga_planar_cls_general;
}

/*
 * Model one frame-loop iteration: the guest ran a slice (storing `stores`
 * bytes into the aperture and flipping or not), then the loop asked the policy.
 * Returns 1 if the loop would have painted.
 */
static int present_frame(unsigned stores, int flipped)
{
    int paint;

    x86_vga_planar_stores += stores;
    if (flipped)
        x86_video_modey_presented(1);   /* the device also paints both buffers */
    paint = x86_video_modey_paint_due();
    if (paint)
        x86_video_modey_presented(0);   /* exactly what src/main.c does */
    return paint;
}

/*
 * THE ARMS, AND WHAT EACH ONE PINS.
 *
 * The policy under test is the reference's (dos_video.c:1529-1656), so the
 * arms grade the reference's behaviour and not an invention's: present on the
 * guest's flip, hold for at most X86_MODEY_IDLE_FRAMES frames, then paint every
 * frame. There is no inference about whether the guest "has finished drawing"
 * -- that inference is what four rounds of local policy got wrong -- so no arm
 * asserts one.
 *
 * The previous suite's arms (a 300-frame flip gap, a bursty raycaster, a
 * six-screen intro ratchet) were models of the INVENTED rules' failure modes
 * and went with them. What survives is the property the hold actually has:
 * nothing is painted in the 8 frames after a flip, and everything after that.
 */
#define PRESENT_HOLD 8u     /* must equal X86_MODEY_IDLE_FRAMES */

static void present_test_run(uint32_t which)
{
    unsigned i, paints = 0;

    for (i = 0; i < 8; i++)
        present_r[i] = 0;
    /* The witnesses are cumulative on the device and must not be cumulative
       ACROSS scenarios here, or each arm reads the one before it. */
    x86_modey_fallbacks = 0;
    x86_modey_flip_gap = 0;
    x86_modey_flip_gap_max = 0;
    x86_modey_mid_draw = 0;
    x86_modey_mid_draw_max = 0;
    x86_vga_modey_arm(0);
    x86_vga_modey_arm(1);
    present_r[7] = x86_vga_modey_armed;

    if (which == 1) {
        /* GAMEPLAY, flipping every 20 frames with stores in every one. The
           guest is slower than the hold, so the reference tears: the 8 frames
           after each flip are held and the remaining 11 are painted. The HOLD
           is what is graded -- a paint inside it is a page the guest has only
           just started redrawing -- plus the tearing itself, as a number. */
        unsigned in_hold = 0;
        for (i = 0; i < 200; i++) {
            int flipped = (i % 20u) == 19u;
            int paint = present_frame(1000u, flipped);
            paints += (unsigned)paint;
            /* The 8 frames after a flip are i%20 == 0..7, once the first flip
               has happened at i == 19. */
            if (i > 19u && (i % 20u) < PRESENT_HOLD && paint)
                in_hold++;
        }
        present_r[0] = paints;
        present_r[1] = in_hold;                 /* must be 0                 */
        present_r[2] = x86_modey_fallbacks;     /* == paints                 */
        present_r[3] = x86_modey_flip_gap_max;  /* 20                        */
        present_r[4] = x86_modey_mid_draw;      /* the tearing, counted      */
    } else if (which == 4) {
        /* A TITLE FLIPPING FASTER THAN THE HOLD -- the case the hold exists
           for, and the one the FLIP negative control must fail. 5 frames per
           flip against a hold of 8, so the loop must paint EXACTLY NEVER and
           every frame on the panel is one the guest called complete. */
        /* One cycle of warm-up: before the FIRST flip the hold has never been
           armed and the loop correctly paints, which is the anti-freeze
           property, not a defect. Graded on the flipping steady state. */
        for (i = 0; i < 5; i++)
            (void)present_frame(1000u, (i % 5u) == 4u);
        x86_modey_fallbacks = 0;
        x86_modey_mid_draw = 0;
        for (i = 0; i < 200; i++)
            paints += (unsigned)present_frame(1000u, (i % 5u) == 4u);
        present_r[0] = paints;                  /* must be 0                 */
        present_r[1] = x86_modey_mid_draw;      /* must be 0                 */
        present_r[2] = x86_modey_flip_gap_max;  /* 5                         */
    } else if (which == 6) {
        /* PROMPTNESS. WOLF3D's intro and menus DO NOT FLIP -- flips=2 across
           the whole signon/title phase against 94 by the end of a level -- so
           they are drawn straight into the page being displayed and the hatch
           is their only presentation path. Its latency is their frame time,
           and a policy that refuses to paint them is the reported "press a
           button to skip and it freezes, then jumps to where you tried to get
           to". A level is played first, so the menu inherits whatever the level
           left behind: under the ported policy that is nothing but the hold,
           which is precisely the property being pinned. */
        for (i = 0; i < 100; i++)
            (void)present_frame(1000u, (i % 20u) == 19u);
        /* The guest stops flipping and keeps drawing in pieces. */
        present_r[0] = 0xFFFFFFFFu;
        for (i = 0; i < 60; i++)
            if (present_frame((i % 4u) < 2u ? 500u : 0u, 0)) {
                paints++;
                if (present_r[0] == 0xFFFFFFFFu)
                    present_r[0] = i + 1u;      /* frames to the first reveal */
            }
        present_r[1] = paints;                  /* it keeps being revealed    */
    } else if (which == 2) {
        /* A MENU: four frames of drawing, then quiet, and it never flips. The
           reference reveals it AS IT DRAWS (modey_idle starts at the limit, so
           the very first frame paints) and goes on repainting while it is
           quiet. Both halves matter: the first is the anti-freeze property,
           the second is that no state accumulates to suppress a later screen. */
        for (i = 0; i < 4; i++)
            paints += (unsigned)present_frame(500u, 0);
        present_r[0] = paints;              /* must be 4: revealed as drawn   */
        paints = 0;
        for (i = 0; i < 30; i++)
            paints += (unsigned)present_frame(0u, 0);
        present_r[1] = paints;              /* must be 30                     */
        present_r[2] = x86_modey_mid_draw;  /* must be 0: it never flipped    */
    } else {
        /* PATHOLOGICAL. A title that stores forever and never flips must not be
           a frozen screen -- under this policy it is simply painted every
           frame, which is what every non-Mode-Y mode does. */
        for (i = 0; i < 180; i++)
            paints += (unsigned)present_frame(1u, 0);
        present_r[0] = paints;              /* must be 180                    */
        present_r[1] = x86_modey_fallbacks; /* must be 180                    */
    }
    x86_vga_modey_arm(0);
}

/* ---------------------------------------------------------------------------
 * THE CARD COMES FIRST AT A MODE SET (x86_video.c, ega_card_extend()).
 *
 * The core's own layout (35 arena pages, CGA, the 13h aperture) with a pool of
 * 24 frames whose guest has touched 22 pages in both sampler windows: the
 * reserve is the whole pool, which is what Prehistorik 2 was at when its
 * player skipped the titles.
 *
 *   [0]  no cap: the card is the arena's piece alone           19,456
 *   [1]  the same mode set AGAIN, still no cap: no change      19,456
 *   [2]  set again with the guest kept to 8 frames: it GROWS   > 19,456
 *   [3]  a store past the first piece lands in the second      1
 *   [4]  set with AL bit 7 ("do not clear"): what was stored survives
 *   [5]  from text, the cap alone                              == [2]
 *   [6]  the frames are back with the guest in text            24
 *   [7]  control: no cap, but a guest that touched 4 pages     > 19,456
 */
volatile uint32_t run_egacap_flag = 0;
volatile uint32_t egacap_r[8];

#define EGACAP_FRAMES  24u
#define EGACAP_PAGES   22u
#define EGACAP_FIRST   (0xC0000u >> 12)
#define EGACAP_MEM_OFF (256u * 1024u)

static int egacap_read(uint32_t slot, void *dst)
{
    (void)slot;
    memset(dst, 0, 4096u);
    return 0;
}

static int egacap_write(uint32_t slot, const void *src)
{
    (void)slot;
    (void)src;
    return 0;
}

/* The pool, and a guest that touched `pages` of its pages in both windows. */
static void egacap_pool(uint32_t pages)
{
    x86_pager_reset();
    x86_livemap_clear();
    x86_pager_policy_enable(1);
    /* A floor under the pool's size: with the shipping 64 the floor refuses,
       and the working set decides nothing. */
    x86_pager_policy_config(2u, 2u, 3u);
    x86_pager_set_backing(egacap_read, egacap_write);
    x86_pager_own(EGACAP_FIRST, EGACAP_PAGES);
    x86_pager_add_frames(test_ram + EGACAP_MEM_OFF, X86_PG_POOL_BYTES(EGACAP_FRAMES));
    for (uint32_t i = 0; i < EGACAP_PAGES; i++)
        guest_page_table[EGACAP_FIRST + i] = FOLD_INVALID;
    for (unsigned w = 0; w < 2; w++) {
        for (uint32_t p = 0; p < pages; p++)
            (void)x86_pager_fault((EGACAP_FIRST + p) << 12, 1);
        x86_livemap_clear();
        x86_pager_wss_sample();
    }
}

static void egacap_test_run(void)
{
    void *cga = NULL, *v13 = NULL;
    const uint32_t keep = x86_vga_ega_guest_frames;

    for (unsigned i = 0; i < 8; i++)
        egacap_r[i] = 0;

    x86_arena_reset();
    x86_arena_add_region(arena_test_mem, 35u * 4096u);
    x86_arena_claim(X86_ARENA_ID_CGA, 1, X86_VRAM_BYTES, &cga);
    x86_arena_claim(X86_ARENA_ID_VGA13, 1, X86_VGA_APERTURE_BYTES, &v13);
    x86_video_init(cga, cga_test_palette);
    x86_video_set_aperture(v13, vga_test_pal);
    x86_video_map();
    x86_video_set_mode(0x03);

    x86_vga_ega_guest_frames = 0;               /* as it was before 2026-12-17 */
    egacap_pool(4u);
    x86_video_set_mode(0x0D);
    egacap_r[7] = x86_vga_ega_card_offsets;
    x86_video_set_mode(0x03);

    egacap_pool(EGACAP_PAGES);
    x86_video_set_mode(0x0D);
    egacap_r[0] = x86_vga_ega_card_offsets;
    x86_video_set_mode(0x0D);
    egacap_r[1] = x86_vga_ega_card_offsets;
    x86_vga_ega_guest_frames = 8u;
    x86_video_set_mode(0x0D);
    egacap_r[2] = x86_vga_ega_card_offsets;
    {
        const uint32_t a = 0x5000u;             /* 20,480: past the first piece */
        uint8_t *const *pt = x86_vga_ega_ptab();
        x86_vga_planar_seq_write(2, 0x0F);
        x86_vga_planar_store(a, 0x5A, 1);
        /* IN the second piece: a card without one would recycle a blank page
           of the first for this store, and read it back just as well. */
        const uint8_t *p2 = x86_vga_ega_planes2();
        const uint32_t n2 = 4u * (x86_vga_ega_card_offsets - x86_vga_ega_split());
        egacap_r[3] = p2 && pt && pt[a >> 8] >= p2 && pt[a >> 8] < p2 + n2
                      && pt[a >> 8][0] == 0x5A;
        x86_video_set_mode_ex(0x0D, 1);
        pt = x86_vga_ega_ptab();
        egacap_r[4] = x86_vga_ega_planes2() == p2 && pt && pt[a >> 8] >= p2
                      && pt[a >> 8] < p2 + n2 && pt[a >> 8][0] == 0x5A;
    }
    x86_video_set_mode(0x03);
    x86_video_set_mode(0x0D);
    egacap_r[5] = x86_vga_ega_card_offsets;
    x86_video_set_mode(0x03);
    egacap_r[6] = x86_pg_frames_total;

    x86_vga_ega_guest_frames = keep;
    x86_arena_reset();
    x86_pager_reset();
    x86_pager_set_backing(NULL, NULL);
    x86_pager_policy_config(X86_PG_RESERVE_FLOOR, X86_PG_RESERVE_MARGIN,
                            X86_PG_POLICY_QUIET);
    for (uint32_t i = 0; i < EGACAP_PAGES; i++)
        guest_page_table[EGACAP_FIRST + i] = FOLD_INVALID;
}

/* ---------------------------------------------------------------------------
 * THE ENLARGED EGA CARD: the loan, the compaction, and the refusal.
 *
 * Run against the layout the REAL core claims, not one this arm invents: 35
 * pages of arena, CGA (32,768) then the 13h aperture (65,536), in that order,
 * because the order is what leaves the free space fragmented and is therefore
 * half of what is under test. Expected, and every number is arithmetic:
 *
 *   before   143,360 - 32,768 - 65,536 = 45,056 free, all of it in one run
 *   0Dh      the CGA claim is lent out and the aperture is pulled down into
 *            the vacated bottom, leaving 77,824 contiguous = 19,456 offsets
 *   back     the CGA claim is returned and the cell buffer is blank
 *
 * The negative control is 24 pages -- exactly CGA plus the aperture, nothing
 * spare. 0Dh must be REFUSED and counted, not quietly given a card of zero:
 * a mode adopted with nowhere for a pixel to go is a black screen with no
 * cause, which is the failure the arena's all-or-nothing rule exists to stop.
 */
volatile uint32_t run_egafit_flag = 0;
volatile uint32_t egafit_r[16];

static void egafit_test_run(void)
{
    void *cga = NULL, *v13 = NULL;
    uint32_t refused0;

    for (unsigned i = 0; i < 16; i++)
        egafit_r[i] = 0;

    x86_arena_reset();
    x86_arena_add_region(arena_test_mem, 35u * 4096u);
    egafit_r[0] = (x86_arena_claim(X86_ARENA_ID_CGA, 1, X86_VRAM_BYTES,
                                   &cga) == 0);
    egafit_r[1] = (x86_arena_claim(X86_ARENA_ID_VGA13, 1,
                                   X86_VGA_APERTURE_BYTES, &v13) == 0);
    egafit_r[2] = x86_arena_largest;            /* 45,056 */
    x86_video_init(cga, cga_test_palette);
    x86_video_set_aperture(v13, vga_test_pal);
    x86_video_map();
    /* Text FIRST, always. mode_select() short-circuits a set to the mode
       already up, and the arm that ran before this one leaves 0Dh up -- so
       without this the whole test measures the PREVIOUS arm's card. */
    x86_video_set_mode(0x03);

    refused0 = x86_vga_ega_refused;
    x86_video_set_mode(0x0D);
    egafit_r[3] = x86_video_mode();                         /* 0x0D */
    egafit_r[4] = x86_vga_ega_card_offsets;                 /* 19,456 */
    egafit_r[5] = x86_arena_held(X86_ARENA_ID_CGA);         /* 0: lent */
    egafit_r[6] = x86_vga_ega_armed;                        /* 1 */
    egafit_r[7] = x86_vga_ega_refused - refused0;           /* 0 */

    /* Scribble the whole card, so a text buffer that came back holding plane
       bytes rather than blanks cannot pass by being incidentally zero. */
    if (x86_vga_ega_planes())
        memset((void *)x86_vga_ega_planes(), 0xEE,
               4u * x86_vga_ega_plane_offsets());

    x86_video_set_mode(0x03);
    egafit_r[8]  = x86_video_mode();                        /* 3 */
    egafit_r[9]  = x86_arena_held(X86_ARENA_ID_CGA);        /* 1: returned */
    egafit_r[10] = *(const uint16_t *)x86_video_vram();     /* 0x0720 */
    egafit_r[11] = x86_vga_ega_armed;                       /* 0 */

    /* ---- the negative control: no spare page anywhere. */
    x86_arena_reset();
    x86_arena_add_region(arena_test_mem, 24u * 4096u);
    x86_arena_claim(X86_ARENA_ID_CGA, 1, X86_VRAM_BYTES, &cga);
    x86_arena_claim(X86_ARENA_ID_VGA13, 1, X86_VGA_APERTURE_BYTES, &v13);
    x86_video_init(cga, cga_test_palette);
    x86_video_set_aperture(v13, vga_test_pal);
    x86_video_map();
    x86_video_set_mode(0x03);
    refused0 = x86_vga_ega_refused;
    x86_video_set_mode(0x0D);
    egafit_r[12] = x86_video_mode();                        /* NOT 0x0D */
    egafit_r[13] = x86_vga_ega_refused - refused0;          /* >= 1 */
    egafit_r[14] = x86_vga_ega_armed;                       /* 0 */
    egafit_r[15] = x86_arena_deficit;                       /* > 0 */

    /* Leave nothing behind: the standard buffers and an empty arena. */
    x86_arena_reset();
    x86_video_init(cga_test_vram, cga_test_palette);
    x86_video_set_aperture(vga_test_aperture, vga_test_pal);
    x86_video_map();
}

/*
 * THE VIRTUAL EGA CARD (x86_video_planar.c, at ega_ptab). On the harness's
 * 8-page arena the card is 8,192 offsets = 32 pages, mapped as the identity.
 * Pages 1..31 get one 0x77 each and page 0 a 0x11, so NO page is all zero
 * until the arm makes one. Every number below follows from the rules:
 *
 *   [0]  card offsets                                  8192
 *   [1]  a store to page 0x90 with nothing zero and nothing stale:
 *        discarded (lost +1)                           1
 *   [2]  ...and page 0x90 is still unmapped            1
 *   [12] a store of ZERO to unmapped page 0xD0: no storage claimed, nothing
 *        counted as lost (an unmapped page already reads zero)   1
 *   [13] page 5's only non-zero byte zeroed, one frame on, a store to 0xE000:
 *        page 5 is recycled at once although it is fresh -- it is all
 *        zero, so dropping it is lossless             1
 *   [3]  30 frames displayed at 0x4000 (unmapped), then a store to 0x9000:
 *        remaps +1                                     1
 *   [4]  ...page 0x90 now holds the byte (plane 0)      0x5A
 *   [5]  ...the victim was page 0, the stalest          1
 *   [6]  ...page 0's shadow byte reads as zeros, not 0x11   0
 *   [7]  page 1 written NOW, then a store to 0xA000:
 *        the victim skips page 1 (fresh) -> page 2      1
 *   [8]  pages 3..11 written now; one frame displayed from 0x0C00 (pages
 *        12..43); 29 more from 0x4000; then a store to 0xB000. Pages 12..31
 *        were last WRITTEN ~60 frames ago but the panel showed them 29 frames
 *        ago, so they must all survive                 1
 *   [9]  the blit's table sees the remapped page        1
 *   [10] recycles in all: [13], [3], [7], [8]           4
 *   [11] a guest READ of A000:9000 -- far above the old 16 KB shadow --
 *        returns the byte (read mode 0, map 0)          0x5A
 *   [14] a second piece taken back moves its written page into a free
 *        first-piece page instead of dropping it       1
 */
volatile uint32_t run_vcard_flag = 0;
volatile uint32_t vcard_r[16];

static void vcard_test_run(void)
{
    uint8_t *const *pt;
    uint32_t lost0, remap0;

    for (unsigned i = 0; i < 16; i++)
        vcard_r[i] = 0;
    planar_test_init();
    x86_video_set_mode(0x03);
    x86_video_set_mode(0x0D);
    x86_vga_planar_seq_write(2, 0x0F);          /* all planes, plain class */
    pt = x86_vga_ega_ptab();
    vcard_r[0] = x86_vga_ega_card_offsets;
    if (!pt || !x86_vga_ega_armed)
        return;

    x86_vga_planar_store(0x0000, 0x11, 1);      /* page 0, in the shadow */
    for (uint32_t pg = 1; pg < 32; pg++)
        x86_vga_planar_store(pg << 8, 0x77, 1);
    lost0 = x86_vga_planar_lost;
    remap0 = x86_vga_ega_remaps;
    x86_vga_planar_store(0x9000, 0x5A, 1);
    vcard_r[1] = x86_vga_planar_lost - lost0;
    vcard_r[2] = pt[0x90] == NULL;

    lost0 = x86_vga_planar_lost;
    x86_vga_planar_store(0xD000, 0x00, 1);
    vcard_r[12] = pt[0xD0] == NULL && x86_vga_planar_lost == lost0;

    x86_vga_planar_store(0x0500, 0x00, 1);      /* page 5 is all zero now */
    x86_vga_ega_frame(0x4000, 40, 200);
    x86_vga_planar_store(0xE000, 0x66, 1);
    vcard_r[13] = pt[5] == NULL && pt[0xE0] != NULL;

    for (unsigned f = 0; f < 30; f++)
        x86_vga_ega_frame(0x4000, 40, 200);
    x86_vga_planar_store(0x9000, 0x5A, 1);
    vcard_r[3] = pt[0x90] != NULL;
    vcard_r[4] = pt[0x90] ? pt[0x90][0] : 0xFFu;
    vcard_r[5] = pt[0] == NULL;
    vcard_r[6] = vga_test_aperture[0];

    x86_vga_planar_store(0x0100, 0x22, 1);      /* page 1: fresh now */
    x86_vga_planar_store(0xA000, 0x33, 1);
    vcard_r[7] = pt[2] == NULL && pt[1] != NULL && pt[0xA0] != NULL;

    for (uint32_t pg = 3; pg <= 11; pg++)
        if (pg != 5)                            /* recycled in [13] */
            x86_vga_planar_store(pg << 8, 0x55, 1);
    x86_vga_ega_frame(0x0C00, 40, 200);
    for (unsigned f = 0; f < 29; f++)
        x86_vga_ega_frame(0x4000, 40, 200);
    x86_vga_planar_store(0xB000, 0x44, 1);
    {
        uint32_t kept = pt[0xB0] != NULL;
        for (uint32_t pg = 12; pg < 32; pg++)
            kept &= pt[pg] != NULL;
        vcard_r[8] = kept;
    }

    {
        uint32_t q = pt[0x90] ? *(const uint32_t *)pt[0x90] : 0u;
        vcard_r[9] = q != 0u;
    }
    vcard_r[10] = x86_vga_ega_remaps - remap0;  /* 4 */
    vcard_r[11] = vga_test_aperture[0x9000];    /* 0x5A: read above 16 KB */

    /* [14] A RETURNED SECOND PIECE KEEPS WHAT MATTERS. A fresh card; one
       first-piece page (7) left all zero, the rest written; a 4-page second
       piece lent from a scratch corner of test_ram, mapped onto pages 32..35;
       page 33 written. Taking the piece back must MOVE page 33 into page 7's
       storage -- the free one -- with its byte intact, rather than drop it. */
    x86_video_set_mode(0x03);
    x86_video_set_mode(0x0D);
    x86_vga_planar_seq_write(2, 0x0F);
    pt = x86_vga_ega_ptab();
    if (pt) {
        uint8_t *p7;
        for (uint32_t pg = 0; pg < 32; pg++)
            if (pg != 7)
                x86_vga_planar_store(pg << 8, 0x77, 1);
        p7 = pt[7];
        x86_vga_ega_set_planes2(test_ram + 0xA0000u, 1024u);
        x86_vga_planar_store(0x2100, 0x5A, 1);  /* page 33, second piece */
        x86_vga_ega_set_planes2(NULL, 0);
        vcard_r[14] = pt[33] == p7 && pt[33] && pt[33][0] == 0x5A
                      && pt[7] == NULL && pt[32] == NULL && pt[34] == NULL;
    }

    x86_video_set_mode(0x03);
    x86_arena_reset();
}

/*
 * The Mode Y OFF-SCREEN CACHE, fitted against the layout the real core claims.
 *
 * The cache was a fixed 8,192 offsets covering 0xC300..0xE2FF, and Wolfenstein
 * 3D's cached pictures came out as noise because it writes them right up to
 * 0xFFFF: measured on the device, 16,896 stores discarded and 4,928 latch
 * loads reading an absent cell; measured under gwemu after the fit was made
 * adaptive, x86_vga_modey_lost_lo/_hi read 0xEF00 and 0xFFFF with 11,264
 * offsets fitted, which is what said the shortfall is the TAIL of the window
 * rather than some interior hole.
 *
 * This arm runs the same fit the core runs, on the same 143,360-byte arena,
 * and asserts the cache reaches 0x10000 -- because the ARITHMETIC working out
 * is not evidence that a contiguous run exists. It has its own negative
 * control (a small arena, where the fit must give something smaller and must
 * still not refuse), and -DX86_MODEY_CACHE_NEGCTL=1 grades the check itself.
 */
volatile uint32_t run_modeyfit_flag = 0;
volatile uint32_t modeyfit_r[16];

static void modeyfit_test_run(void)
{
    void *cga = NULL, *v13 = NULL;

    for (unsigned i = 0; i < 16; i++)
        modeyfit_r[i] = 0;

    x86_arena_reset();
    x86_arena_add_region(arena_test_mem, 35u * 4096u);
    modeyfit_r[0] = (x86_arena_claim(X86_ARENA_ID_CGA, 1, X86_VRAM_BYTES,
                                     &cga) == 0);
    modeyfit_r[1] = (x86_arena_claim(X86_ARENA_ID_VGA13, 1,
                                     X86_VGA_APERTURE_BYTES, &v13) == 0);
    modeyfit_r[2] = x86_arena_largest;              /* 45,056 */
    x86_video_init(cga, cga_test_palette);
    x86_video_set_aperture(v13, vga_test_pal);
    x86_video_map();
    /* Text FIRST: mode_select() short-circuits a set to the mode already up,
       and the arm before this one leaves a graphics mode behind. */
    x86_video_set_mode(0x03);

    x86_video_set_mode(0x13);
    modeyfit_r[3] = x86_video_mode();                       /* 0x13 */
    modeyfit_r[4] = x86_vga_modey_cache_offs;               /* 16,384 */
    modeyfit_r[5] = x86_arena_held(X86_ARENA_ID_CGA);       /* 0: lent */
    modeyfit_r[6] = x86_arena_largest;

    /* Scribble the cache, so a text buffer that came back holding cache bytes
       rather than blanks cannot pass by being incidentally zero. */
    if (x86_vga_modey_cache_offs)
        memset((void *)x86_vga_modey_cache_ptr(), 0xEE,
               4u * x86_vga_modey_cache_offs);

    x86_video_set_mode(0x03);
    modeyfit_r[7]  = x86_video_mode();                      /* 3 */
    modeyfit_r[8]  = x86_arena_held(X86_ARENA_ID_CGA);      /* 1: returned */
    modeyfit_r[9]  = *(const uint16_t *)x86_video_vram();   /* 0x0720 */
    modeyfit_r[10] = x86_vga_modey_cache_offs;              /* 0: released */

    /* ---- the negative control: an arena with no room for the full cache.
       A SMALLER cache is the right answer here, not a refusal -- 13h itself
       does not need the cache to render, only Mode Y's off-screen writes do,
       and refusing the mode over it would lose a whole mode to a cache. */
    x86_arena_reset();
    x86_arena_add_region(arena_test_mem, 26u * 4096u);
    x86_arena_claim(X86_ARENA_ID_CGA, 1, X86_VRAM_BYTES, &cga);
    x86_arena_claim(X86_ARENA_ID_VGA13, 1, X86_VGA_APERTURE_BYTES, &v13);
    x86_video_init(cga, cga_test_palette);
    x86_video_set_aperture(v13, vga_test_pal);
    x86_video_map();
    x86_video_set_mode(0x03);
    x86_video_set_mode(0x13);
    modeyfit_r[11] = x86_video_mode();                      /* still 0x13 */
    modeyfit_r[12] = x86_vga_modey_cache_offs;              /* < 16,384, > 0 */

    x86_arena_reset();
    x86_video_init(cga_test_vram, cga_test_palette);
    x86_video_set_aperture(vga_test_aperture, vga_test_pal);
    x86_video_map();
}

/* ===========================================================================
 * MODE Y REAL PAGE STORAGE -- the property a pixel test cannot see.
 *
 * Every pixel arm in this suite renders ONE frame from ONE page, and passes
 * 64000/64000 with all three of Wolf3D's pages folded onto the same bytes. The
 * defect is invisible to it by construction: it only shows when the guest DRAWS
 * page N+1 while the panel is showing page N, which is what the raycaster does
 * every frame and what the owner sees as walls rendered twice, once in
 * perspective and once unstretched.
 *
 * So the arm asserts the property directly and in both directions:
 *   with real pages   a write at page 1 leaves page 0's bytes alone;
 *   with the alias    the SAME write lands on top of page 0.
 * The second half is the negative control, and it is the half that makes the
 * first half a check rather than a tautology -- it is seen to fail here, in
 * the same run, rather than being reasoned about.
 *
 * Storage is carved out of test_ram (256 KB..384 KB) for the same reason the
 * arena region is: 128 KB of new .bss does not fit in any region of this
 * harness, and this arm runs no guest code above 64 KB.
 */
static void planar_test_unmap(void);

#define MODEYPG_OFF   (256u * 1024u)
volatile uint32_t run_modeypage_flag = 0;
volatile uint32_t modeypage_r[24];
volatile uint32_t modeypage4_r[8];
volatile uint32_t modeystride_r[4];

/* `[video] vga_stride` in the harness: the core's override lives in
   src/main.c and reads the .cfg; this one reads what the arm below sets. */
static uint32_t test_modey_page0;
uint32_t x86_video_modey_page0(void)
{
    return test_modey_page0 ? test_modey_page0 : 16640u;
}

/* One plane offset of page `pg`, read back through the SAME cell lookup the
   store used -- x86_vga_modey_row_at(), which is modey_split() and therefore
   the store path's own answer. Reading page 0 out of the aperture by hand
   would be a second opinion about where a row lives, which is the exact drift
   the reference deleted two helpers to stop. */
static uint32_t modeypg_peek(uint32_t win_off)
{
    const uint8_t *base;
    uint32_t off;
    if (!x86_vga_modey_row_at(win_off, &base, &off))
        return 0xFFFFFFFFu;
    return base[4u * off];      /* plane 0 of that cell */
}

static void modeypage_test_run(void)
{
    uint8_t *p1 = test_ram + MODEYPG_OFF;
    uint8_t *p2 = p1 + X86_MODEY_PAGE_BYTES;
    const uint32_t stride = 16640u;     /* WOLF3D's, and the shipping default */
    unsigned i;

    for (i = 0; i < 24; i++)
        modeypage_r[i] = 0;

    planar_test_init();
    /* Mode Y with no guest: the register file the arm needs is exactly what
       x86_vga_modey_arm() plants (write mode 0, bit mask 0xFF, map mask 0x0F),
       so a plain store is one byte into all four planes. */
    x86_vga_modey_arm(0);
    x86_vga_modey_set_pages(NULL, NULL);
    x86_vga_modey_arm(1);
    modeypage_r[0] = x86_vga_modey_page;         /* 16,640 */
    modeypage_r[1] = x86_vga_modey_pages;        /* 1: aliased */

    /* ---- NEGATIVE CONTROL FIRST, so a broken positive cannot be read as a
       pass on stale state. Page 0 gets 0x11, then page 1 gets 0x22 at the same
       offset within its page -- and page 0 must come back 0x22. */
    x86_vga_planar_store(0u, 0x11u, 1);
    x86_vga_planar_store(stride, 0x22u, 1);
    modeypage_r[2] = modeypg_peek(0u);           /* 0x22: CLOBBERED */
    modeypage_r[3] = modeypg_peek(stride);       /* 0x22 */
    modeypage_r[4] = x86_vga_modey_alias_hits;   /* > 0: the loud counter */

    /* ---- the positive: the same sequence with real storage. */
    x86_vga_modey_set_pages(p1, p2);
    modeypage_r[5] = x86_vga_modey_pages;        /* 3 */
    modeypage_r[6] = x86_vga_modey_alias_hits;   /* 0, reset by set_pages */

    x86_vga_planar_store(0u, 0x11u, 1);
    x86_vga_planar_store(stride, 0x22u, 1);
    x86_vga_planar_store(2u * stride, 0x33u, 1);
    modeypage_r[7]  = modeypg_peek(0u);          /* 0x11: UNDISTURBED */
    modeypage_r[8]  = modeypg_peek(stride);      /* 0x22 */
    modeypage_r[9]  = modeypg_peek(2u * stride); /* 0x33 */
    modeypage_r[10] = x86_vga_modey_alias_hits;  /* still 0 */

    /* The three pages must be three DIFFERENT places, not three names for one.
       Comparing the returned bases is the structural statement behind the byte
       checks above. */
    {
        const uint8_t *b0, *b1, *b2;
        uint32_t o;
        x86_vga_modey_row_at(0u, &b0, &o);
        x86_vga_modey_row_at(stride, &b1, &o);
        x86_vga_modey_row_at(2u * stride, &b2, &o);
        modeypage_r[11] = (b0 != b1) && (b1 != b2) && (b0 != b2);
        modeypage_r[12] = (b0 == x86_vga_planar_aperture);   /* page 0 is it */
    }

    /* A whole page of stores, the way a raycaster fills one: page 1 covered end
       to end must not touch one byte of page 0. A single-offset check passes
       against an off-by-a-few fold; this does not. */
    for (i = 0; i < X86_MODEY_PLANE_OFFSETS; i++)
        x86_vga_planar_store(stride + i, 0xA5u, 1);
    {
        uint32_t bad = 0;
        for (i = 0; i < X86_MODEY_PLANE_OFFSETS; i++)
            if (x86_vga_planar_aperture[4u * i] == 0xA5u)
                bad++;
        modeypage_r[13] = bad;                   /* 0 */
    }
    modeypage_r[14] = modeypg_peek(0u);          /* still 0x11 */
    modeypage_r[15] = x86_vga_modey_alias_hits;  /* still 0 */

    /* ---- HALF FUNDING. One real page is the rung that still removes the
       hazard WOLF3D actually hits: it never draws into the page it displays,
       only into the next one. Page 2 must then be the one that aliases, and it
       must SAY SO. */
    x86_vga_modey_set_pages(p1, NULL);
    modeypage_r[16] = x86_vga_modey_pages;       /* 2 */
    x86_vga_planar_store(0u, 0x44u, 1);
    x86_vga_planar_store(stride, 0x55u, 1);
    modeypage_r[17] = modeypg_peek(0u);          /* 0x44: undisturbed */
    modeypage_r[18] = x86_vga_modey_alias_hits;  /* 0 so far */
    x86_vga_planar_store(2u * stride, 0x66u, 1);
    modeypage_r[19] = modeypg_peek(0u);          /* 0x66: page 2 aliases */
    modeypage_r[20] = (x86_vga_modey_alias_hits > 0);   /* loud */
    /* Page 2 without page 1 is refused rather than half-adopted. */
    x86_vga_modey_set_pages(NULL, p2);
    modeypage_r[21] = x86_vga_modey_pages;       /* 1 */

    /* ---- FOUR PAGES (Dark Forces, 2026-12-03). A stride of exactly 16,384
       and a display start of 0xC000: the fourth chunk is then a PAGE, sharing
       page 1's storage. Before the title has shown it, the same offsets have
       no page storage (the negative control); after, a store there is seen by
       the blit's own lookup, lands on page 1's bytes and leaves page 0 alone. */
    x86_vga_modey_set_pages(p1, NULL);
    x86_vga_modey_arm(0);
    x86_vga_modey_arm(1);
    {
        static const uint8_t starts[] = { 0x40, 0x80 };
        uint32_t lost0;
        for (i = 0; i < 2; i++) {
            x86_port_write(0x3D4, 0x0C, 1);
            x86_port_write(0x3D5, starts[i], 1);
            x86_vga_planar_start_flush();
        }
        modeypage4_r[0] = x86_vga_modey_page;        /* 16,384 learned */
        x86_vga_planar_store(5u, 0x99u, 1);
        x86_vga_planar_store(0xC005u, 0x77u, 1);
        modeypage4_r[1] = modeypg_peek(0xC005u);     /* 0xFFFFFFFF: not a page yet */
        x86_port_write(0x3D4, 0x0C, 1);
        x86_port_write(0x3D5, 0xC0, 1);              /* the title SHOWS it */
        x86_vga_planar_start_flush();
        lost0 = x86_vga_planar_lost;
        x86_vga_planar_store(0xC005u, 0x88u, 1);
        x86_vga_planar_store(0xC000u + 15999u, 0x8Au, 1);   /* its last shown offset */
        modeypage4_r[2] = modeypg_peek(0xC005u);     /* 0x88 */
        modeypage4_r[3] = modeypg_peek(0x4005u);     /* 0x88: page 1's bytes */
        modeypage4_r[4] = modeypg_peek(5u);          /* 0x99: page 0 undisturbed */
        modeypage4_r[5] = modeypg_peek(0xC000u + 15999u);   /* 0x8A */
        modeypage4_r[6] = x86_vga_planar_lost - lost0;      /* 0: nothing dropped */
        /* A new arming forgets it: the next title's cache is a cache again. */
        x86_vga_modey_arm(0);
        x86_vga_modey_arm(1);
        modeypage4_r[7] = modeypg_peek(0xF000u);     /* 0xFFFFFFFF: cache, no page */
    }

    /* ---- `vga_stride` (Doom's status bar, 2026-12-03). Drawn BEFORE the
       first flip at window 0x4105 -- page 1 under a 16,384 stride -- it must
       read back from the same window offset once the flips confirm 16,384.
       Negative control first: under the assumed 16,640 it lands 256 cells
       early and the read after learning finds something else. */
    for (i = 0; i < 2; i++) {
        static const uint8_t starts2[] = { 0x40, 0x80 };
        uint32_t k;
        test_modey_page0 = i ? 16384u : 0u;
        x86_vga_modey_arm(0);
        x86_vga_modey_arm(1);
        modeystride_r[i * 2] = x86_vga_modey_page;          /* 16640, then 16384 */
        x86_vga_planar_store(0x4105u, 0x6Du, 1);
        for (k = 0; k < 2; k++) {
            x86_port_write(0x3D4, 0x0C, 1);
            x86_port_write(0x3D5, starts2[k], 1);
            x86_vga_planar_start_flush();
        }
        modeystride_r[i * 2 + 1] = modeypg_peek(0x4105u);   /* not 0x6D, then 0x6D */
        x86_port_write(0x3D4, 0x0C, 1);
        x86_port_write(0x3D5, 0x00, 1);
        x86_vga_planar_start_flush();
    }
    test_modey_page0 = 0;

    x86_vga_modey_set_pages(NULL, NULL);
    x86_vga_modey_arm(0);
    planar_test_unmap();
}

/* ===========================================================================
 * THE FLAT CARD'S READ-MODIFY-WRITE (2026-12-01).
 *
 * On the flat card (`vga_pages = 3`) every aperture access is a fold miss
 * served by x86_vga_slow_access(). The interpreter's read-modify-write sites
 * (`or [di],al`, ADD/AND/XOR to memory, shifts, INC/DEC, NOT/NEG) resolve
 * their operand with the READ trap and then store through the SAME pointer,
 * which VGA_ST hands to the planar hook only if it lies inside the aperture
 * (`ptr - cpu->vga_base < 0x10000`). The read used to return a private stage:
 * the load was right and the store vanished. Pinball Fantasies draws its
 * option and hi-score text with `mov al,[si]` / `or [di],al`, one plane at a
 * time, and the lists stayed black.
 *
 * The arm replays exactly what the site does, through the same entry points:
 * resolve for READ, load through the pointer, then VGA_ST's own test and
 * the hook it would call, then any later access. Asserted: the pointer is
 * the window address VGA_ST recognises, the load sees the Read Map plane,
 * the store reaches that plane, and the aperture bytes lent to the load are
 * back afterwards.
 */
volatile uint32_t run_flatrmw_flag = 0;
volatile uint32_t flatrmw_r[16];
extern volatile uint32_t x86_vga_tile_off, x86_vga_tile_pixels;

static void flatrmw_test_run(void)
{
    uint8_t *p1 = test_ram + MODEYPG_OFF;
    uint8_t *p2 = p1 + X86_MODEY_PAGE_BYTES;
    const uint32_t d = 0xAE40u;        /* a display page's offset, chunk 2   */
    const uint32_t s0 = 0x4B10u;       /* a font cell's offset, chunk 1      */
    uint8_t keep[8];
    unsigned i;

    for (i = 0; i < 16; i++)
        flatrmw_r[i] = 0;
    planar_test_init();
    x86_vga_modey_arm(0);
    x86_vga_modey_set_pages(p1, p2);
    x86_vga_modey_arm(1);
    x86_vga_modey_set_flat(1);
    x86_vga_planar_fold_refresh();
    flatrmw_r[0] = x86_vga_modey_flat;
    flatrmw_r[1] = x86_vga_readfix;

    /* Plane 2 only, read map 2: Pinball Fantasies' second pass. */
    x86_vga_planar_seq_write(2u, 0x04u);
    x86_vga_planar_gc_write(4u, 2u);
    x86_vga_planar_store(d, 0x0Fu, 1);      /* the destination's old pixels */
    x86_vga_planar_store(s0, 0xA0u, 1);     /* a glyph row in the "font"    */

    /* mov al,[si] -- a plain read, then put back by the next access */
    x86_vga_slow_access(0xA0000u + s0, 0);
    flatrmw_r[2] = *(const uint8_t *)(uintptr_t)cpu_state_ptr->nor_ptr;    /* 0xA0 */

    for (i = 0; i < 8u; i++)
        keep[i] = x86_vga_planar_aperture[d + i];

    /* or [di],al */
    x86_vga_slow_access(0xA0000u + d, 0);
    {
        uint8_t *ptr = (uint8_t *)(uintptr_t)cpu_state_ptr->nor_ptr;
        uint32_t rel = (uint32_t)(uintptr_t)ptr - cpu_state_ptr->vga_base;
        flatrmw_r[3] = rel;                             /* == d: VGA_ST sees it */
        flatrmw_r[4] = *ptr;                            /* 0x0F: plane 2 of d   */
        if (rel < 0x10000u)                             /* VGA_ST's own test    */
            x86_vga_planar_store(rel, (uint32_t)(*ptr | 0xA0u), 1);
        else
            *ptr = (uint8_t)(*ptr | 0xA0u);             /* the raw store: lost  */
    }

    x86_vga_slow_access(0xA0000u + 0x0100u, 0);         /* any later access     */
    {
        const uint8_t *base;
        uint32_t off;
        flatrmw_r[5] = x86_vga_modey_row_at(d, &base, &off)
                     ? base[4u * off + 2u] : 0xFFFFFFFFu;  /* 0xAF */
    }
    {
        uint32_t same = 1;
        for (i = 0; i < 8u; i++)
            if (x86_vga_planar_aperture[d + i] != keep[i])
                same = 0;
        flatrmw_r[6] = same;                            /* 1: lent bytes back   */
    }

    /* Jazz Jackrabbit's tile pixels (x86_vga_tile_run) and its sprites' rows
       (x86_vga_sprite_run): by the interpreter alone and with the hook, the
       same registers, flags, instructions, latch and card, for run lengths
       that stop them anywhere, into one plane and into two. */
    for (unsigned kind = 0; kind < 3; kind++) {
        static const uint8_t tile[] = {
            0x64,0x8A,0x07, 0x3C,0xFF, 0x74,0x13, 0x3C,0x7F, 0x75,0x02, 0x8A,0xC5,
            0x26,0x88,0x05, 0x26,0x88,0x85,0xBC,0x3A, 0x26,0x88,0x85,0x78,0x75,
            0x83,0xC3,0x04, 0x47, 0xFE,0xC9, 0x75,0xDE, 0xF4 };
        static const uint8_t column[] = {               /* after its add bx */
            0x83,0xC7,0x54, 0xD0,0xC4, 0x80,0xD5,0x00, 0x75,0x02, 0xB5,0x9C,
            0xFE,0xC9, 0x75,0xD3, 0xF4 };
        static const uint8_t px[] = { 0x26,0x38,0x25, 0x72,0x0A, 0x8A,0x47,0, 0x38,0xE0, 0x74,0x03,
                                      0x26,0x88,0x05, 0x47 };
        static const uint8_t end[] = { 0x83,0xC3,0x20, 0x83,0xC7,0x4D, 0xFE,0xC9, 0x74,0x03,
                                       0xE9,0x75,0xFF, 0xF4 };
        static const uint32_t pits[6] = { 20000u, 131u, 61u, 17u, 5u, 20000u };
        const uint32_t code = 0x2000u, tex = 0x2F40u;     /* the pixels cross a page */
        uint32_t h[2] = { 0, 0 };
        if (kind != 1u) {
            memcpy(&test_ram[code], tile, sizeof(tile));
            if (kind)
                memcpy(&test_ram[code + 29u], column, sizeof(column));
        } else {
            uint8_t *q = &test_ram[code];
            memcpy(q, px, 5); q[4] = 9; q[5] = 0x8A; q[6] = 7; memcpy(q + 7, px + 8, 8);
            for (i = 1; i < 8u; i++) {
                memcpy(q + 16u * i - 1u, px, 16);
                q[16u * i + 6u] = (uint8_t)(4u * i);
            }
            memcpy(q + 126, end, sizeof(end));
        }
        for (i = 0; i < 0x400u; i++)
            test_ram[tex + i] = i % 7u == 2u ? 0xFFu : i % 5u == 1u ? 0x7Fu : (uint8_t)(i * 29u);
        x86_vga_tile_pixels = 0;
        for (unsigned on = 0; on < 2; on++) {
            x86_vga_tile_off = !on;
            for (unsigned p = 0; p < 6; p++) {
                uint32_t x = 2166136261u;
                x86_vga_planar_seq_write(2u, 0x0Fu);
                for (i = 0; i < 0x900u; i++)
                    x86_vga_planar_store(0x1000u + i, i * 37u >> 2, 1);
                for (i = 0; i < 0x100u; i++) {
                    x86_vga_planar_store(0x1000u + 0x3ABCu + i, i, 1);
                    x86_vga_planar_store(0x1000u + 0x7578u + i, i, 1);
                }
                x86_vga_planar_seq_write(2u, p == 5u ? 0x0Cu : 0x04u);
                x86_vga_slow_access(0xA0000u + 0x1010u, 0);     /* bytes on loan meanwhile */
                kbd_test_reset_cpu(code);
                cpu_state_dtcm.vga_base = (uint32_t)(uintptr_t)x86_vga_planar_aperture;
                cpu_state_dtcm.segs[0].base = 0xA0000u;
                cpu_state_dtcm.segs[3].base = tex;
                cpu_state_dtcm.segs[4].base = tex;
                cpu_state_dtcm.regs[0] = 0x11227F33u;
                cpu_state_dtcm.regs[1] = (kind ? 0x5566FB1Cu : 0x55660093u) + 0x100u * p;
                cpu_state_dtcm.regs[7] = 0x33331008u;
                x86_vga_planar_fold_refresh();
                do {
                    cpu_state_dtcm.pit_counter = cpu_state_dtcm.pit_reload = pits[p];
                    cpu_state_dtcm.exit_reason = 0;
                    x86_cpu_interp_asm();
                    for (i = 0; i < 8u; i++)
                        x = (x ^ cpu_state_dtcm.regs[i]) * 16777619u;
                    x = (x ^ cpu_state_dtcm.eip) * 16777619u;
                    x = (x ^ cpu_state_dtcm.vga_latch) * 16777619u;
                } while (cpu_state_dtcm.exit_reason == X86_EXIT_TIMER);
                x = (x ^ (cpu_state_dtcm.eflags & 0x8D5u)) * 16777619u;
                x = (x ^ cpu_state_dtcm.pit_counter) * 16777619u;
                x86_vga_slow_access(0xA0000u + 0x0100u, 0);     /* and back */
                for (i = 0; i < 0xB00u; i++) {
                    const uint32_t at = i < 0x900u ? 0x1000u + i
                                      : 0x1000u + ((i - 0x800u) >> 8) * 0x3ABCu + (i & 0xFFu);
                    const uint8_t *base;
                    uint32_t off;
                    if (x86_vga_modey_row_at(at, &base, &off))
                        for (unsigned q = 0; q < 4; q++)
                            x = (x ^ base[4u * off + q]) * 16777619u;
                }
                h[on] = (h[on] ^ x) * 16777619u;
            }
        }
        flatrmw_r[7 + 2 * kind] = h[0] == h[1] && h[0] != 0;    /* 1 */
        flatrmw_r[8 + 2 * kind] = x86_vga_tile_pixels;  /* all but the last twice, less and less */
        x86_vga_tile_off = 0;
    }

    /* The pages go back to the pager under a running title, and nobody says a
       word about the layout: a store to chunk 2 must not land at address 4a'. */
    {
        volatile uint32_t *const low = (volatile uint32_t *)(uintptr_t)(4u * (d & 0x3FFFu));
        const uint32_t was = *low;

        x86_vga_planar_fold_refresh();
        flatrmw_r[13] = x86_vga_readfix;                /* 1: it was on         */
        x86_vga_modey_set_pages(NULL, NULL);
        flatrmw_r[14] = x86_vga_readfix;                /* 0: gone with them    */
        x86_vga_planar_store(d, (was >> 16 & 0xFFu) ^ 0xFFu, 1);     /* plane 2 */
        flatrmw_r[15] = *low == was;                    /* 1: the code is whole */
        *low = was;
    }
    x86_vga_modey_set_flat(0);
    x86_vga_planar_fold_refresh();
    x86_vga_modey_set_pages(NULL, NULL);
    x86_vga_modey_arm(0);
    planar_test_unmap();
}

/* Put guest 0xA0000/0xB8000 back on test_ram, so an arm that runs after this
   one sees the identity map the harness set up at reset. */
static void planar_test_unmap(void)
{
    for (uint32_t g = 0xA0000u; g < 0xC0000u; g += 4096u) {
        uint32_t i = g >> FOLD_SHIFT;
        guest_page_table[i] = FOLD_K((uint32_t)test_ram + g, i);
    }
}

static void modeswitch_test_tty(void)
{
    test_ram[MSW_TTY_BASE + 3] = (uint8_t)msw_char_arg;
    kbd_test_reset_cpu(MSW_TTY_BASE);
    msw_r[5] = kbd_test_run_to_halt();
    msw_snapshot();
}

/* ---------------------------------------------------------------------------
 * The machine DESCRIPTION services, driven by guest code.
 *
 * INT 11h (equipment), INT 12h (conventional KB) and INT 15h AH=88h (extended
 * KB) are how a DOS program asks what machine it is on, and every one of them
 * was reaching the bare IRET stub -- which does not clear a register, so the
 * guest read back its OWN poison value and believed it. That failure has no
 * symptom the host can see: the call "returns", the counters all move, and the
 * program simply configures itself for a machine that does not exist.
 *
 * So the arm POISONS AX before every call and sets CF the wrong way round
 * before the two that carry one. An unserviced vector then reads back the
 * poison, which is the only way to tell "answered 0xFFFF" from "answered
 * nothing" -- and 0xFFFF KB of conventional memory is exactly the shape of
 * answer a program cannot survive.
 *
 * CF comes off the IRET FRAME (PUSHF after the INT), not from a live register,
 * for the same reason the INT 16h arm reads ZF that way.
 */
#define SYS_CODE_BASE   0x2700u
#define SYS_RES_BASE    0x4C00u

volatile uint32_t run_sysinfo_flag = 0;
volatile uint32_t sys_r[16];

static const uint8_t sys_guest_code[] = {
    /* INT 11h -- equipment list. AX poisoned; a bare IRET returns the poison. */
    0xB8, 0xFF, 0xFF,                   /* MOV AX,FFFF                     */
    0xCD, 0x11,                         /* INT 11h                         */
    0xA3, 0x00, 0x4C,                   /* MOV [4C00],AX                   */

    /* INT 12h -- conventional memory in KB. */
    0xB8, 0xFF, 0xFF,                   /* MOV AX,FFFF                     */
    0xCD, 0x12,                         /* INT 12h                         */
    0xA3, 0x02, 0x4C,                   /* MOV [4C02],AX                   */

    /* INT 15h AH=88h -- extended memory in KB. CF poisoned SET; a machine
       with no extended memory answers AX=0 with CF CLEAR. */
    0xB8, 0x00, 0x88,                   /* MOV AX,8800                     */
    0xF9,                               /* STC                             */
    0xCD, 0x15,                         /* INT 15h                         */
    0xA3, 0x04, 0x4C,                   /* MOV [4C04],AX                   */
    0x9C,                               /* PUSHF                           */
    0x58,                               /* POP AX                          */
    0xA3, 0x06, 0x4C,                   /* MOV [4C06],AX                   */

    /* INT 15h AH=C0h -- get system configuration. We have no configuration
       table, and the honest answer is the one a PC/XT BIOS gives: CF SET,
       AH=86h "unsupported function". CF poisoned CLEAR. */
    0xB8, 0x00, 0xC0,                   /* MOV AX,C000                     */
    0xF8,                               /* CLC                             */
    0xCD, 0x15,                         /* INT 15h                         */
    0xA3, 0x08, 0x4C,                   /* MOV [4C08],AX                   */
    0x9C,                               /* PUSHF                           */
    0x58,                               /* POP AX                          */
    0xA3, 0x0A, 0x4C,                   /* MOV [4C0A],AX                   */

    /*
     * The PC speaker, probed the way a program CONFIRMS one is there: program
     * PIT channel 2, ungate it, and watch port 0x61 report back. Bit 5 is the
     * channel's OUT line and bit 4 the DRAM refresh toggle, and both used to
     * be whatever the guest last WROTE to 0x61 -- so both were constants, and
     * a constant is not a wrong value here, it is a hang: the standard idiom
     * is "read 0x61 until the bit flips".
     *
     * BL accumulates OR of every sample and BH accumulates AND, so one word
     * says whether each bit was ever high AND ever low. A stuck bit fails
     * whichever way it is stuck; a single sample could not tell.
     */
    0xB0, 0xB6, 0xE6, 0x43,             /* MOV AL,B6 / OUT 43,AL (ch2 mode3)*/
    0xB0, 0xFB, 0xE6, 0x42,             /* MOV AL,FB / OUT 42,AL (lo)       */
    0xB0, 0x11, 0xE6, 0x42,             /* MOV AL,11 / OUT 42,AL (hi)       */
    0xE4, 0x61, 0x0C, 0x03, 0xE6, 0x61, /* IN 61 / OR AL,3 / OUT 61 (ungate)*/
    0xBB, 0x00, 0xFF,                   /* MOV BX,FF00  BL=OR 0, BH=AND FF  */
    /*
     * THE SAMPLE COUNT IS A TIME, and it was 1024 while bit 5 was a SHAPE
     * fitted to the instruction budget rather than a counter. It is a counter
     * now (x86_io.c), so the loop has to be long enough to cover a full period
     * of the divisor it just programmed: 0x11FB = 4603 PIT ticks, and a PIT
     * tick is worth ~4.6 guest instructions at the emulated CPU's nominal
     * speed. 8192 iterations x 4 instructions is ~7100 ticks -- more than one
     * whole period, so the bit is seen both high and low whatever phase the
     * loop starts in. This is the emulated machine being FAST, not the probe
     * being wrong: real detection code loops until the bit flips.
     */
    0xB9, 0x00, 0x20,                   /* MOV CX,2000h (8192)              */
    0xE4, 0x61,                         /* .loop: IN AL,61                  */
    0x08, 0xC3,                         /*        OR BL,AL                  */
    0x20, 0xC7,                         /*        AND BH,AL                 */
    0xE2, 0xF8,                         /*        LOOP .loop                */
    0x89, 0x1E, 0x0C, 0x4C,             /* MOV [4C0C],BX                    */
    0xE4, 0x61, 0x24, 0xFC, 0xE6, 0x61, /* gate the speaker back off        */

    /* INT 10h AH=1Ah -- the display combination code, which is how a VGA
       program asks WHICH adapter it is talking to. AL=1Ah back means "this
       BIOS has the call"; BL is the active display's code and BH the
       alternate's. BX is poisoned FFFF, because a BIOS that answers AL=1Ah
       and leaves BX alone has told the caller it has a display type of
       0xFF -- and the table lookup that follows is off the end of the
       caller's own array. Both halves have to be checked. */
    0xB8, 0x00, 0x1A,                   /* MOV AX,1A00                     */
    0xBB, 0xFF, 0xFF,                   /* MOV BX,FFFF                     */
    0xCD, 0x10,                         /* INT 10h                         */
    0xA3, 0x0E, 0x4C,                   /* MOV [4C0E],AX                   */
    0x89, 0x1E, 0x10, 0x4C,             /* MOV [4C10],BX                   */

    /* INT 15h AH=86h -- WAIT CX:DX us, used as the DELAY in an AdLib
       detection, which is exactly how Monkey Island (VGA) uses it: reset the
       timers, preset timer 1 to FFh (80 us), start it, wait 976 us, read the
       status. A card is "present" when it reads C0h in the top three bits.
       The wait must ANSWER (CF clear, poisoned SET) and must let guest time
       pass; answered "unsupported" with no time passing, the flag never came
       up and the game decided there was no card. */
    0xBA, 0x88, 0x03,                   /* MOV DX,0388                     */
    0xB0, 0x04, 0xEE, 0x42, 0xB0, 0x60, 0xEE, 0x4A, /* reg 4 = 60h (reset) */
    0xB0, 0x04, 0xEE, 0x42, 0xB0, 0x80, 0xEE, 0x4A, /* reg 4 = 80h (IRQ)   */
    0xB0, 0x02, 0xEE, 0x42, 0xB0, 0xFF, 0xEE, 0x4A, /* reg 2 = FFh         */
    0xB0, 0x04, 0xEE, 0x42, 0xB0, 0x21, 0xEE, 0x4A, /* reg 4 = 21h (start) */
    0xB8, 0x00, 0x86,                   /* MOV AX,8600                     */
    0x31, 0xC9,                         /* XOR CX,CX                       */
    0xBA, 0xD0, 0x03,                   /* MOV DX,03D0  (976 us)           */
    0xF9,                               /* STC                             */
    0xCD, 0x15,                         /* INT 15h                         */
    0x9C,                               /* PUSHF                           */
    0xBA, 0x88, 0x03,                   /* MOV DX,0388                     */
    0xEC,                               /* IN AL,DX   (status)             */
    0xA2, 0x12, 0x4C,                   /* MOV [4C12],AL                   */
    0x58,                               /* POP AX     (flags)              */
    0xA2, 0x13, 0x4C,                   /* MOV [4C13],AL                   */

    0xF4,                               /* HLT                             */
};

static void sysinfo_test_run(void)
{
    static const uint8_t hle_vectors[] = {
        0x08, 0x09, 0x10, 0x11, 0x12, 0x15, 0x16, 0x1A, 0x20, 0x21,
    };
    memset(&test_ram[SYS_RES_BASE], 0, 20);   /* 4C00..4C13 */
    x86_video_init(cga_test_vram, cga_test_palette);
    x86_video_set_aperture(vga_test_aperture, vga_test_pal);
    x86_bios_init();
    x86_hle_install(hle_vectors, sizeof(hle_vectors));
    memcpy(&test_ram[SYS_CODE_BASE], sys_guest_code, sizeof(sys_guest_code));

    kbd_test_reset_cpu(SYS_CODE_BASE);
    sys_r[8] = kbd_test_run_to_halt();

    for (unsigned i = 0; i < 8; i++)
        sys_r[i] = (uint16_t)(test_ram[SYS_RES_BASE + i * 2] |
                              (test_ram[SYS_RES_BASE + i * 2 + 1] << 8));
    /* sys_r[8] is the exit reason, so the AH=1Ah BX lands at the top. */
    sys_r[14] = (uint16_t)(test_ram[SYS_RES_BASE + 16] |
                           (test_ram[SYS_RES_BASE + 17] << 8));
    /* AH=86h as an AdLib delay: low byte the OPL status, high byte FLAGS. */
    sys_r[15] = (uint16_t)(test_ram[SYS_RES_BASE + 18] |
                           (test_ram[SYS_RES_BASE + 19] << 8));

    /* The same facts as MEMORY, which is the other half of the contract: a
       program is free to peek the BDA instead of calling, and the two must not
       be able to disagree. */
    sys_r[9]  = kbd_bda_r16(0x10);     /* equipment word            */
    sys_r[10] = kbd_bda_r16(0x13);     /* conventional memory in KB */
    sys_r[11] = kbd_bda_r16(0x63);     /* CRTC base port            */
    sys_r[12] = kbd_bda_r16(0x80);     /* keyboard ring start       */
    sys_r[13] = kbd_bda_r16(0x82);     /* keyboard ring end         */
}

/* ---------------------------------------------------------------------------
 * PIT channel 0 -- the SYSTEM TIMER's divisor, programmed by GUEST code.
 *
 * Channel 0 decides how fast the guest's clock runs, and until it was modelled
 * every write to it was dropped: a title that programmed 140 Hz got 18.2 Hz and
 * its whole sense of time -- movement, animation, menu key-repeat -- ran at 13%
 * of real. Wolfenstein 3D is exactly that title (OUT 43h,36h then 4Bh/21h).
 *
 * The arm executes the guest's own OUTs rather than calling the port handler
 * from the host, because the question is what a program's instruction stream
 * does to the machine. Four phases, each ending in HLT:
 *
 *   A  36h + lo/hi   -> 0x214B, the real Wolf3D program
 *   B  14h + one lo  -> lo-byte-only access must leave the HIGH byte alone
 *   C  a channel 2   -> programming the SPEAKER must not touch the timer
 *   D  36h + 00/00   -> a reload of 0 is 65536, not a divide by zero
 */
#define PIT_CODE_A      0x2A00u
#define PIT_CODE_B      0x2A20u
#define PIT_CODE_C      0x2A40u
#define PIT_CODE_D      0x2A60u

volatile uint32_t run_pit_flag = 0;
volatile uint32_t pit_r[10];
/* Phase E's results, read back out of GUEST memory. A separate array so the
   published pit_r[10] layout tests/test_pit.py already reads stays untouched. */
volatile uint32_t ztimer_r[8];
volatile uint32_t idle_r[8];             /* phase G, x86_idle_spin */
volatile uint32_t unr_r[4];              /* phase H, x86_unrolled */
static void unr_test(void);
extern volatile uint32_t x86_idle_skips, x86_idle_skip_insns;
void x86_idle_spin(uint32_t lin);

static const uint8_t pit_code_a[] = {
    0xB0, 0x36,                   /* MOV AL,36h  ch0, lo/hi, mode 3         */
    0xE6, 0x43,                   /* OUT 43h,AL                             */
    0xB0, 0x4B,                   /* MOV AL,4Bh  divisor low                */
    0xE6, 0x40,                   /* OUT 40h,AL                             */
    0xB0, 0x21,                   /* MOV AL,21h  divisor high -> 0x214B     */
    0xE6, 0x40,                   /* OUT 40h,AL                             */
    0xF4,                         /* HLT                                    */
};
static const uint8_t pit_code_b[] = {
    0xB0, 0x14,                   /* MOV AL,14h  ch0, LO BYTE ONLY, mode 2  */
    0xE6, 0x43,                   /* OUT 43h,AL                             */
    0xB0, 0xFF,                   /* MOV AL,FFh                             */
    0xE6, 0x40,                   /* OUT 40h,AL  -> 0x21FF, high byte kept  */
    0xF4,                         /* HLT                                    */
};
static const uint8_t pit_code_c[] = {
    0xB0, 0xB6,                   /* MOV AL,B6h  ch2, lo/hi, mode 3         */
    0xE6, 0x43,                   /* OUT 43h,AL                             */
    0xB0, 0x34,                   /* MOV AL,34h                             */
    0xE6, 0x42,                   /* OUT 42h,AL                             */
    0xB0, 0x12,                   /* MOV AL,12h                             */
    0xE6, 0x42,                   /* OUT 42h,AL  -> speaker 0x1234          */
    0xF4,                         /* HLT                                    */
};
static const uint8_t pit_code_d[] = {
    0xB0, 0x36,                   /* MOV AL,36h                             */
    0xE6, 0x43,                   /* OUT 43h,AL                             */
    0xB0, 0x00,                   /* MOV AL,00                              */
    0xE6, 0x40,                   /* OUT 40h,AL                             */
    0xE6, 0x40,                   /* OUT 40h,AL  -> reload 0 == 65536       */
    0xF4,                         /* HLT                                    */
};

/*
 * PHASE E -- THE PRECISION ZEN TIMER'S ACTUAL SEQUENCE.
 *
 * This is not a paraphrase of what a timing library might do: it is what
 * references/TOPBENCH/ZTIMER11/PZTIMER.ASM does, in the order it does it, and
 * it is what TOPBENCH runs five times per benchmark. Reading it wrong is what
 * put 65535 microseconds in every sub-timing on the panel.
 *
 *   ch2  program mode 2 / count 0 (= 65536), ungate at port 0x61 bit 0, then
 *        LATCH (OUT 43h,80h) and read the pair back off 0x42 -- three times,
 *        with work in between. The counter must MOVE, and move DOWN.
 *   ch0  PZTimerOn: OUT 43h,34h then a 0/0 count (PZTIMER.ASM:186-224).
 *        PZTimerOff: latch with OUT 43h,00h, read lo/hi off 0x40 and NEG AX to
 *        turn "counts remaining" into "counts elapsed" (PZTIMER.ASM:246-266).
 *   PIC  PZTimerOff's OVERFLOW test: OCW3 0x0A to port 0x20 selects the IRR,
 *        and IN AL,20h reads it. Bit 0 set means IRQ 0 is pending, which
 *        PZTimerCount() reports as 0xFFFFFFFF (PZTIMER.ASM:488-493) -- 65535
 *        once TOPBENCH truncates it to a word (TOPB_DAT.PAS:31-35). An
 *        unmodelled port floats to 0xFF and declares overflow every time.
 */
#define PIT_CODE_E      0x2A80u
#define ZT_RES          0x2B00u

static const uint8_t pit_code_e[] = {
    /* -- channel 2: mode 2, count 65536, gate on ------------------------- */
    0xB0, 0xB4,                   /* MOV AL,B4h   ch2, lo/hi, mode 2        */
    0xE6, 0x43,                   /* OUT 43h,AL                             */
    0xB0, 0x00,                   /* MOV AL,0                               */
    0xE6, 0x42,                   /* OUT 42h,AL   count lo                  */
    0xE6, 0x42,                   /* OUT 42h,AL   count hi -> 65536         */
    0xB0, 0x01,                   /* MOV AL,1     gate on, speaker data off */
    0xE6, 0x61,                   /* OUT 61h,AL                             */
    /* -- latch + read pair #1 -------------------------------------------- */
    0xB0, 0x80,                   /* MOV AL,80h   latch ch2                 */
    0xE6, 0x43,                   /* OUT 43h,AL                             */
    0xE4, 0x42,                   /* IN  AL,42h   lsb                       */
    0x8A, 0xE0,                   /* MOV AH,AL                              */
    0xE4, 0x42,                   /* IN  AL,42h   msb                       */
    0x86, 0xE0,                   /* XCHG AH,AL   -> AX = count             */
    0xA3, 0x00, 0x2B,             /* MOV [2B00h],AX                         */
    /* -- work ------------------------------------------------------------ */
    0xB9, 0xA0, 0x0F,             /* MOV CX,4000                            */
    0xE2, 0xFE,                   /* LOOP $                                 */
    /* -- latch + read pair #2 -------------------------------------------- */
    0xB0, 0x80,                   /* MOV AL,80h                             */
    0xE6, 0x43,                   /* OUT 43h,AL                             */
    0xE4, 0x42,                   /* IN  AL,42h                             */
    0x8A, 0xE0,                   /* MOV AH,AL                              */
    0xE4, 0x42,                   /* IN  AL,42h                             */
    0x86, 0xE0,                   /* XCHG AH,AL                             */
    0xA3, 0x02, 0x2B,             /* MOV [2B02h],AX                         */
    /* -- PZTimerOn, on channel 0 ----------------------------------------- */
    0xB0, 0x34,                   /* MOV AL,34h   ch0, lo/hi, mode 2        */
    0xE6, 0x43,                   /* OUT 43h,AL                             */
    0xB0, 0x00,                   /* MOV AL,0                               */
    0xE6, 0x40,                   /* OUT 40h,AL                             */
    0xE6, 0x40,                   /* OUT 40h,AL   -> 65536                  */
    0xB9, 0x40, 0x1F,             /* MOV CX,8000                            */
    0xE2, 0xFE,                   /* LOOP $       the "timed" code          */
    /* -- PZTimerOff ------------------------------------------------------ */
    0xB0, 0x00,                   /* MOV AL,0     latch ch0                 */
    0xE6, 0x43,                   /* OUT 43h,AL                             */
    0xE4, 0x40,                   /* IN  AL,40h   lsb                       */
    0x8A, 0xE0,                   /* MOV AH,AL                              */
    0xE4, 0x40,                   /* IN  AL,40h   msb                       */
    0x86, 0xE0,                   /* XCHG AH,AL                             */
    0xF7, 0xD8,                   /* NEG AX       remaining -> elapsed      */
    0xA3, 0x04, 0x2B,             /* MOV [2B04h],AX                         */
    /* -- the overflow test ----------------------------------------------- */
    0xB0, 0x0A,                   /* MOV AL,0Ah   OCW3: read the IRR        */
    0xE6, 0x20,                   /* OUT 20h,AL                             */
    0xE4, 0x20,                   /* IN  AL,20h                             */
    0x30, 0xE4,                   /* XOR AH,AH                              */
    0xA3, 0x06, 0x2B,             /* MOV [2B06h],AX                         */
    /* -- a third ch2 read: the clock must still be running ---------------- */
    0xB9, 0xA0, 0x0F,             /* MOV CX,4000                            */
    0xE2, 0xFE,                   /* LOOP $                                 */
    0xB0, 0x80,                   /* MOV AL,80h                             */
    0xE6, 0x43,                   /* OUT 43h,AL                             */
    0xE4, 0x42,                   /* IN  AL,42h                             */
    0x8A, 0xE0,                   /* MOV AH,AL                              */
    0xE4, 0x42,                   /* IN  AL,42h                             */
    0x86, 0xE0,                   /* XCHG AH,AL                             */
    0xA3, 0x08, 0x2B,             /* MOV [2B08h],AX                         */
    0xF4,                         /* HLT                                    */
};

/*
 * PHASE F -- A MODE 0 ONE-SHOT KEEPS COUNTING PAST TERMINAL COUNT.
 *
 * Channel 0 in mode 0 with a count of 16, then ~4000 LOOPs (~860 ticks at the
 * nominal rate), then a latched read. A real 8254 is not reloaded at terminal
 * count but its counting element keeps decrementing -- 0, 0xFFFF, ... -- so
 * the read is far past the wrap. The core used to read 0 there for ever, and
 * Pinball Dreams 2's Adlib driver, which waits for two reads of such a channel
 * to differ by 3050, hung on reaching the table.
 */
#define PIT_CODE_F      0x2B20u
#define PIT_CODE_G      0x2B80u   /* phase G: the idle spin; its flag at 2BF0h */

static const uint8_t pit_code_f[] = {
    0xB0, 0x30,                   /* MOV AL,30h   ch0, lo/hi, MODE 0        */
    0xE6, 0x43,                   /* OUT 43h,AL                             */
    0xB0, 0x10,                   /* MOV AL,10h                             */
    0xE6, 0x40,                   /* OUT 40h,AL   count lo                  */
    0xB0, 0x00,                   /* MOV AL,0                               */
    0xE6, 0x40,                   /* OUT 40h,AL   count hi -> 16            */
    0xB9, 0xA0, 0x0F,             /* MOV CX,4000                            */
    0xE2, 0xFE,                   /* LOOP $                                 */
    0xB0, 0x00,                   /* MOV AL,0     latch ch0                 */
    0xE6, 0x43,                   /* OUT 43h,AL                             */
    0xE4, 0x40,                   /* IN  AL,40h   lsb                       */
    0x8A, 0xE0,                   /* MOV AH,AL                              */
    0xE4, 0x40,                   /* IN  AL,40h   msb                       */
    0x86, 0xE0,                   /* XCHG AH,AL                             */
    0xA3, 0x0A, 0x2B,             /* MOV [2B0Ah],AX                         */
    0xF4,                         /* HLT                                    */
};

static uint32_t zt_r16(uint32_t off)
{
    return (uint32_t)(test_ram[ZT_RES + off] |
                      ((uint32_t)test_ram[ZT_RES + off + 1] << 8));
}

static void pit_test_run(void)
{
    static const uint8_t hle_vectors[] = { 0x08, 0x09, 0x10, 0x16, 0x1A, 0x20, 0x21 };

    /* x86_bios_init() puts the renderer into mode 3, which needs a VRAM
       pointer -- the real core calls x86_video_init() first and so must this.
       Omitting it is a fault inside the arm, which reads as "never completed". */
    x86_video_init(cga_test_vram, cga_test_palette);
    x86_video_set_aperture(vga_test_aperture, vga_test_pal);
    x86_bios_init();
    x86_hle_install(hle_vectors, sizeof(hle_vectors));
    memcpy(&test_ram[PIT_CODE_A], pit_code_a, sizeof(pit_code_a));
    memcpy(&test_ram[PIT_CODE_B], pit_code_b, sizeof(pit_code_b));
    memcpy(&test_ram[PIT_CODE_C], pit_code_c, sizeof(pit_code_c));
    memcpy(&test_ram[PIT_CODE_D], pit_code_d, sizeof(pit_code_d));

    /* A cold machine: the boot divisor, which is 0 stored and 65536 meant. */
    x86_io.pit0_reload = 0;
    x86_io.pit0_access = 0;
    x86_io.pit0_latched = 0;
    x86_pit0_writes = 0;
    pit_r[0] = x86_pit0_divisor();          /* expect 65536 before anything */

    kbd_test_reset_cpu(PIT_CODE_A);
    pit_r[8] = kbd_test_run_to_halt();
    pit_r[1] = x86_pit0_divisor();          /* expect 0x214B = 8523         */
    pit_r[2] = x86_pit0_writes;             /* expect 2                     */

    kbd_test_reset_cpu(PIT_CODE_B);
    pit_r[9] = kbd_test_run_to_halt();
    pit_r[3] = x86_pit0_divisor();          /* expect 0x21FF = 8703         */

    kbd_test_reset_cpu(PIT_CODE_C);
    (void)kbd_test_run_to_halt();
    pit_r[4] = x86_pit0_divisor();          /* UNCHANGED: still 0x21FF      */
    /* The RELOAD, not x86_speaker_divisor(): that answers 0 while the gate at
       port 0x61 is shut, which it is here -- this arm programs a tone, it does
       not sound one. The question is only whether channel 2 still latched. */
    pit_r[5] = x86_io.pit2_reload;          /* expect 0x1234 = 4660         */

    kbd_test_reset_cpu(PIT_CODE_D);
    (void)kbd_test_run_to_halt();
    pit_r[6] = x86_pit0_divisor();          /* expect 65536, never 0        */
    pit_r[7] = x86_pit0_writes;             /* expect 5 across the run      */

    /* ---- phase E: the Zen Timer's own sequence ------------------------- */
    memcpy(&test_ram[PIT_CODE_E], pit_code_e, sizeof(pit_code_e));
    memset(&test_ram[ZT_RES], 0, 16);
    x86_io.port61 = 0;
    kbd_test_reset_cpu(PIT_CODE_E);
    ztimer_r[5] = kbd_test_run_to_halt();
    ztimer_r[0] = zt_r16(0);                /* ch2 count, read 1            */
    ztimer_r[1] = zt_r16(2);                /* ch2 count, read 2            */
    ztimer_r[2] = zt_r16(4);                /* ch0 elapsed counts (NEG AX)  */
    ztimer_r[3] = zt_r16(6);                /* the 8259 IRR                 */
    ztimer_r[4] = zt_r16(8);                /* ch2 count, read 3            */
    ztimer_r[6] = x86_pit_ticks();

    /* ---- phase F: a mode 0 count runs on through zero ------------------ */
    memcpy(&test_ram[PIT_CODE_F], pit_code_f, sizeof(pit_code_f));
    kbd_test_reset_cpu(PIT_CODE_F);
    (void)kbd_test_run_to_halt();
    ztimer_r[7] = zt_r16(0x0A);             /* far past the wrap, never 0   */

    /* ---- phase G: the wait-for-an-interrupt spin (x86_idle_spin) -------
     * Pinball Dreams 2's own loop, byte for byte, and nothing here ever sets
     * the flag: with the skip ON one slice must end after three guest
     * instructions with the rest taken off pit_counter; with it OFF the hook
     * must do nothing. Then the C side directly, against every way a loop
     * can FAIL to be this one. */
    {
        static const uint8_t spin[] = {
            0xC6, 0x06, 0xF0, 0x2B, 0x00,   /* MOV  BYTE [2BF0h],0        */
            0xF6, 0x06, 0xF0, 0x2B, 0xFF,   /* TEST BYTE [2BF0h],0FFh     */
            0x74, 0xF9,                     /* JZ   $-5                   */
            0xF4,                           /* HLT (never reached)        */
        };
        const uint32_t lin = PIT_CODE_G + 5u;
        uint32_t kips0 = x86_pit_kips, rt0 = x86_pit_rt_kips;
        uint32_t untouched = 1;
        memcpy(&test_ram[PIT_CODE_G], spin, sizeof(spin));
        for (unsigned i = 0; i < 8; i++)
            idle_r[i] = 0;

        x86_pit_kips = x86_pit_rt_kips = 1000;  /* paced */
        x86_retrace_skip = 1;
        x86_idle_skips = x86_idle_skip_insns = 0;
        kbd_test_reset_cpu(PIT_CODE_G);         /* pit_counter 20,000 */
        x86_cpu_interp_asm();
        idle_r[0] = (cpu_state_dtcm.exit_reason == X86_EXIT_TIMER);
        idle_r[1] = x86_idle_skips;             /* 1 */
        idle_r[2] = x86_idle_skip_insns;        /* ~19,996 of 20,000 */

        x86_retrace_skip = 0;                   /* the switch is off */
        x86_idle_skips = 0;
        kbd_test_reset_cpu(PIT_CODE_G);
        x86_cpu_interp_asm();
        idle_r[3] = x86_idle_skips;             /* 0 */

        /* Direct: the positive, then one change at a time. */
        x86_retrace_skip = 1;
        cpu_state_dtcm.pit_counter = 1000;
        x86_idle_spin(lin);
        idle_r[4] = cpu_state_dtcm.pit_counter; /* 2: 998 taken, even */
#define IDLE_NEG(setup, undo) do { setup; cpu_state_dtcm.pit_counter = 1000; \
        x86_idle_spin(lin); if (cpu_state_dtcm.pit_counter != 1000) untouched = 0; \
        undo; } while (0)
        IDLE_NEG(test_ram[lin + 6u] = 0xF8, test_ram[lin + 6u] = 0xF9);  /* not $-5   */
        IDLE_NEG(test_ram[lin] = 0x8A,      test_ram[lin] = 0xF6);       /* not a test */
        IDLE_NEG(test_ram[lin + 1u] = 0x07, test_ram[lin + 1u] = 0x06);  /* [bx], 2 B  */
        IDLE_NEG(test_ram[lin + 5u] = 0x72, test_ram[lin + 5u] = 0x74);  /* jb         */
        IDLE_NEG(x86_pit_kips = 0,          x86_pit_kips = 1000);        /* Max        */
        IDLE_NEG(x86_retrace_skip = 0,      x86_retrace_skip = 1);       /* off        */
#undef IDLE_NEG
        cpu_state_dtcm.pit_counter = 3;         /* a stop is due: leave it */
        x86_idle_spin(lin);
        if (cpu_state_dtcm.pit_counter != 3) untouched = 0;
        idle_r[5] = untouched;                  /* 1 */

        /* The joystick, port 201h (x86_pad.h): what the axes and the buttons read, by
           the number of reads since the trigger and whatever the time. Bit n = the n-th
           answer is right. */
        {
            extern uint8_t x86_joy;
            static const struct { uint8_t joy, fire, skip; uint16_t us; uint8_t want; } J[] = {
                { 0x00, 1, 0, 0, 0xFF },        /* no stick: nothing ever ends */
                { 0x00, 0, 255, 5000, 0xFF },
                { 0x80, 1, 0, 0, 0xFF },        /* the middle: 128 reads each */
                { 0x80, 0, 126, 5000, 0xFF },   /* the 128th, 5 ms later: still up */
                { 0x80, 0, 0, 0, 0xFC },
                { 0x96, 1, 7, 0, 0xEF },        /* left, down and button 1: the 8th */
                { 0x96, 0, 0, 0, 0xEE },        /* left: 8 reads */
                { 0x96, 0, 238, 5000, 0xEE },   /* the 248th */
                { 0x96, 0, 0, 0, 0xEC },        /* down: 248 */
            };
            idle_r[6] = 0;
            for (unsigned i = 0; i < sizeof J / sizeof J[0]; i++) {
                x86_joy = J[i].joy;
                if (J[i].fire)
                    x86_port_write(0x201, 0, 1);
                for (unsigned k = J[i].skip; k; k--)
                    (void)x86_port_read(0x201, 1);
                x86_pit_advance_us(J[i].us);
                if ((x86_port_read(0x201, 1) & 0xFFu) == J[i].want)
                    idle_r[6] |= 1u << i;
            }
            x86_joy = 0;
        }

        x86_retrace_skip = 0;
        x86_pit_kips = kips0; x86_pit_rt_kips = rt0;
    }

    /* ---- phase H: a mixer's unrolled loop (x86_unrolled) ---------------
     * The five bodies of Jazz Jackrabbit's sound system, 32 copies each and
     * three turns, by the interpreter alone and with the hook: the same
     * registers and EIP at every stop of the run, whatever its length, the same
     * flags at the end and the same memory. Buffers, samples and code all cross
     * a page. Then with one byte of the ninth copy changed. */
    unr_test();
}

extern volatile uint32_t x86_unrolled_off, x86_unrolled_insns;

/* One run of body `k` to its HLT, `pit` instructions at a time; a hash of all that shows. */
static uint32_t unr_run(int k, uint32_t pit)
{
    enum { CODE = 0x60000, IP = 0x0D10, DATA = 0x62080, SRC = 0x64080 };
    uint32_t h = 2166136261u, x = 12345u + (uint32_t)k;
#define UNR_H(v) (h = (h ^ (uint32_t)(v)) * 16777619u)
    for (uint32_t i = 0; i < 0x1F00; i++) {
        x = x * 1103515245u + 12345u;
        test_ram[DATA + i] = (uint8_t)(x >> 16);
        test_ram[SRC + i] = (uint8_t)(x >> 21);
    }
    for (uint32_t i = 0; i < 0x100; i += 2)
        test_ram[DATA + 0xC01u + i] &= 3u;      /* body 4's words stay in its table */
    test_ram[DATA + 0x10] = 3; test_ram[DATA + 0x11] = 0;
    kbd_test_reset_cpu(IP);
    cpu_state_dtcm.segs[1].base = CODE; cpu_state_dtcm.segs[1].sel = CODE >> 4;
    cpu_state_dtcm.segs[3].base = DATA; cpu_state_dtcm.segs[3].sel = DATA >> 4;
    cpu_state_dtcm.segs[4].base = DATA; cpu_state_dtcm.segs[4].sel = DATA >> 4;
    cpu_state_dtcm.segs[0].base = SRC;  cpu_state_dtcm.segs[0].sel = SRC >> 4;
    cpu_state_dtcm.regs[0] = 0xA5A51234u;
    cpu_state_dtcm.regs[1] = 0x00000300u;       /* volumes: tables at 400h and 600h */
    cpu_state_dtcm.regs[3] = k == 4 ? 0x77770000u : 0x00000200u;
    cpu_state_dtcm.regs[2] = 0x5C290004u;       /* a step's fraction, and 4 */
    cpu_state_dtcm.regs[5] = k == 4 ? 3u : 0x9E370001u;
    cpu_state_dtcm.regs[6] = k == 4 ? 0x12340C00u : 0x40000F00u;
    cpu_state_dtcm.regs[7] = 0x80000EC0u;
    for (;;) {
        cpu_state_dtcm.pit_counter = cpu_state_dtcm.pit_reload = pit;
        cpu_state_dtcm.exit_reason = 0;
        x86_cpu_interp_asm();
        for (int i = 0; i < 8; i++)
            UNR_H(cpu_state_dtcm.regs[i]);
        UNR_H(cpu_state_dtcm.eip);
        if (cpu_state_dtcm.exit_reason != X86_EXIT_TIMER)
            break;
    }
    UNR_H(cpu_state_dtcm.exit_reason);
    UNR_H(cpu_state_dtcm.eflags & 0x8D5u);
    UNR_H(cpu_state_dtcm.pit_counter);
    for (uint32_t i = 0; i < 0x2000; i++)
        UNR_H(test_ram[0x62000 + i]);
#undef UNR_H
    return h;
}

static void unr_test(void)
{
    static const uint8_t body[5][24] = {
        { 0x26,0x8A,0x1C, 0x67,0x8B,0x04,0x1B, 0x01,0x05, 0x66,0x03,0xFA, 0x66,0x13,0xF5 },
        { 0x26,0x8A,0x1C, 0x67,0x8B,0x04,0x1B, 0x01,0x05, 0x01,0x45,0x02, 0x66,0x03,0xFA, 0x66,0x13,0xF5 },
        { 0x26,0x8A,0x1C, 0x67,0x8B,0x04,0x1B, 0x01,0x05, 0x29,0x45,0x02, 0x66,0x03,0xFA, 0x66,0x13,0xF5 },
        { 0x26,0x8A,0x1C, 0x8A,0xCB, 0x67,0x8B,0x04,0x1B, 0x01,0x05, 0x67,0x8B,0x04,0x09, 0x01,0x45,0x02,
          0x66,0x03,0xFA, 0x66,0x13,0xF5 },
        { 0x8B,0x1C, 0x8A,0x87,0x00,0x08, 0x88,0x05, 0x47, 0x83,0xC6,0x02 },
    };
    static const uint8_t len[5] = { 15, 18, 18, 24, 12 };
    static const uint32_t pits[4] = { 20000u, 333u, 97u, 7u };

    unr_r[0] = unr_r[1] = unr_r[2] = unr_r[3] = 0;
    for (int k = 0; k < 5; k++) {
        const uint32_t top = 0x60000u + 0x0D10u;
        uint8_t *q = &test_ram[top];
        for (int i = 0; i < 32; i++, q += len[k])
            memcpy(q, body[k], len[k]);
        if (k == 4) {
            *q++ = 0x66; *q++ = 0x4D;                           /* dec ebp */
        } else {
            memcpy(q, "\x64\xFF\x0E\x10\x00", 5); q += 5;       /* dec word fs:[10h] */
        }
        const uint32_t rel = (uint32_t)(top - (uint32_t)(q + 4 - test_ram));
        *q++ = 0x0F; *q++ = 0x85; *q++ = (uint8_t)rel; *q++ = (uint8_t)(rel >> 8);
        *q = 0xF4;
        for (int bad = 0; bad < 2; bad++) {
            if (bad)                                            /* add di,dx becomes sub, or 47 48 */
                test_ram[top + 8u * len[k] + (k == 4 ? 8u : len[k] - 5u)] ^= k == 4 ? 0x0Fu : 0x28u;
            for (int p = 0; p < 4; p++) {
                x86_unrolled_off = 1;
                const uint32_t ref = unr_run(k, pits[p]);
                x86_unrolled_off = 0;
                x86_unrolled_insns = 0;
                const uint32_t got = unr_run(k, pits[p]);
                if (got == ref)
                    unr_r[0]++;
                else
                    unr_r[2] |= 1u << (k * 4 + p);
                if (p == 0)
                    unr_r[bad ? 3 : 1] += x86_unrolled_insns;
            }
        }
    }
}

/* ---------------------------------------------------------------------------
 * SOUND CARD DETECTION -- the Sound Blaster DSP reset handshake and the AdLib
 * timer test, run as GUEST INSTRUCTIONS because that is how a title asks.
 *
 * These are the two sequences measured on this tree's own titles: Prince of
 * Persia writes 0x226 and then polls 0x22E for the 0xAA at 0x22A (32 polls, 33
 * reads, in the run where nothing answered), and Wolfenstein 3D and Keen 4 read
 * 0x388 348 times around six writes to 0x388/0x389 -- an AdLib timer test.
 *
 * Results at SND_RES, one word each, read back out of GUEST memory:
 *   0  data-available status polled at 0x22E (bit 7 must come up)
 *   2  polls left in CX (0 means it timed out)
 *   4  the byte at 0x22A               MUST BE 0xAA
 *   6  the write-buffer status at 0x22C (bit 7 must be CLEAR = ready)
 *   8  DSP version major               2
 *  10  DSP version minor               1
 *  12  OPL status after both timers masked and the flags reset  &0xE0 == 0
 *  14  OPL status after timer 1 has expired                     &0xE0 == 0xC0
 *  16  OPL status after the flags are reset again               &0xE0 == 0
 */
#define SND_CODE        0x2C00u
#define SND_RES         0x2D00u

volatile uint32_t run_sound_flag = 0;
volatile uint32_t snd_r[16];

static const uint8_t sound_code[] = {
    /* -- the DSP reset handshake: write 1, write 0, expect 0xAA ---------- */
    0xBA, 0x26, 0x02,             /* MOV DX,0226h  DSP reset               */
    0xB0, 0x01,                   /* MOV AL,1                              */
    0xEE,                         /* OUT DX,AL                             */
    0xB0, 0x00,                   /* MOV AL,0                              */
    0xEE,                         /* OUT DX,AL                             */
    0xBA, 0x2E, 0x02,             /* MOV DX,022Eh  read-buffer status      */
    0xB9, 0x64, 0x00,             /* MOV CX,100    a BOUNDED poll          */
    0xEC,                         /* IN  AL,DX   <-+                       */
    0xA8, 0x80,                   /* TEST AL,80h   |                       */
    0x75, 0x02,                   /* JNZ  +2 ------|--> ready              */
    0xE2, 0xF9,                   /* LOOP ---------+                       */
    0xA2, 0x00, 0x2D,             /* MOV [2D00h],AL   the status byte      */
    0x89, 0x0E, 0x02, 0x2D,       /* MOV [2D02h],CX   polls left           */
    0xBA, 0x2A, 0x02,             /* MOV DX,022Ah  DSP read data           */
    0xEC,                         /* IN  AL,DX                             */
    0xA2, 0x04, 0x2D,             /* MOV [2D04h],AL   MUST BE 0xAA         */
    /* -- E1h: the DSP version, the next thing every driver asks ---------- */
    0xBA, 0x2C, 0x02,             /* MOV DX,022Ch  write-buffer status     */
    0xEC,                         /* IN  AL,DX                             */
    0xA2, 0x06, 0x2D,             /* MOV [2D06h],AL   bit 7 clear = ready  */
    0xB0, 0xE1,                   /* MOV AL,E1h                            */
    0xEE,                         /* OUT DX,AL                             */
    0xBA, 0x2A, 0x02,             /* MOV DX,022Ah                          */
    0xEC,                         /* IN  AL,DX                             */
    0xA2, 0x08, 0x2D,             /* MOV [2D08h],AL   major                */
    0xEC,                         /* IN  AL,DX                             */
    0xA2, 0x0A, 0x2D,             /* MOV [2D0Ah],AL   minor                */
    /* -- the AdLib timer test: mask both timers, reset the flags --------- */
    0xBA, 0x88, 0x03,             /* MOV DX,0388h                          */
    0xB0, 0x04, 0xEE,             /* MOV AL,4  / OUT DX,AL   index 4       */
    0xBA, 0x89, 0x03,             /* MOV DX,0389h                          */
    0xB0, 0x60, 0xEE,             /* MOV AL,60h / OUT DX,AL  mask T1+T2    */
    0xBA, 0x88, 0x03,             /* MOV DX,0388h                          */
    0xB0, 0x04, 0xEE,             /* MOV AL,4  / OUT DX,AL                 */
    0xBA, 0x89, 0x03,             /* MOV DX,0389h                          */
    0xB0, 0x80, 0xEE,             /* MOV AL,80h / OUT DX,AL  IRQ reset     */
    0xBA, 0x88, 0x03,             /* MOV DX,0388h                          */
    0xEC,                         /* IN  AL,DX                             */
    0xA2, 0x0C, 0x2D,             /* MOV [2D0Ch],AL   status 1: &E0h == 0  */
    /* -- preset timer 1 to FFh (one 80 us step) and start it ------------- */
    0xB0, 0x02, 0xEE,             /* MOV AL,2  / OUT DX,AL   index 2       */
    0xBA, 0x89, 0x03,             /* MOV DX,0389h                          */
    0xB0, 0xFF, 0xEE,             /* MOV AL,FFh / OUT DX,AL                */
    0xBA, 0x88, 0x03,             /* MOV DX,0388h                          */
    0xB0, 0x04, 0xEE,             /* MOV AL,4  / OUT DX,AL                 */
    0xBA, 0x89, 0x03,             /* MOV DX,0389h                          */
    0xB0, 0x21, 0xEE,             /* MOV AL,21h / OUT DX,AL  start T1      */
    /* -- spin on the status port, which is what the real driver does ----- */
    0xBA, 0x88, 0x03,             /* MOV DX,0388h                          */
    0xB9, 0x00, 0x08,             /* MOV CX,2048                           */
    0xEC,                         /* IN  AL,DX   <-+                       */
    0xE2, 0xFD,                   /* LOOP ---------+                       */
    0xA2, 0x0E, 0x2D,             /* MOV [2D0Eh],AL   status 2: &E0h == C0 */
    /* -- and the flags must CLEAR again, or they are not flags ----------- */
    0xB0, 0x04, 0xEE,             /* MOV AL,4  / OUT DX,AL                 */
    0xBA, 0x89, 0x03,             /* MOV DX,0389h                          */
    0xB0, 0x60, 0xEE,             /* MOV AL,60h / OUT DX,AL  mask both     */
    0xBA, 0x88, 0x03,             /* MOV DX,0388h                          */
    0xB0, 0x04, 0xEE,             /* MOV AL,4  / OUT DX,AL                 */
    0xBA, 0x89, 0x03,             /* MOV DX,0389h                          */
    0xB0, 0x80, 0xEE,             /* MOV AL,80h / OUT DX,AL  IRQ reset     */
    0xBA, 0x88, 0x03,             /* MOV DX,0388h                          */
    0xEC,                         /* IN  AL,DX                             */
    0xA2, 0x10, 0x2D,             /* MOV [2D10h],AL   status 3: &E0h == 0  */
    0xF4,                         /* HLT                                   */
};

static uint32_t snd_r8(uint32_t off)
{
    return (uint32_t)test_ram[SND_RES + off];
}

static void sound_test_run(void)
{
    static const uint8_t hle_vectors[] = { 0x08, 0x09, 0x10, 0x16, 0x1A, 0x20, 0x21 };

    x86_video_init(cga_test_vram, cga_test_palette);
    x86_video_set_aperture(vga_test_aperture, vga_test_pal);
    x86_bios_init();
    x86_hle_install(hle_vectors, sizeof(hle_vectors));

    memset(&test_ram[SND_RES], 0, 32);
    memcpy(&test_ram[SND_CODE], sound_code, sizeof(sound_code));
    kbd_test_reset_cpu(SND_CODE);
    snd_r[15] = kbd_test_run_to_halt();

    for (unsigned i = 0; i < 9; i++)
        snd_r[i] = snd_r8(i * 2);
    snd_r[9]  = x86_sb_resets;
    snd_r[10] = x86_sb_cmds;
    snd_r[11] = x86_sb_dma_refused;
    snd_r[12] = x86_opl_writes;
    snd_r[13] = x86_opl_status_reads;
    snd_r[14] = x86_opl_timer_expiry;
}

/* ---------------------------------------------------------------------------
 * SOUND BLASTER DIGITISED PLAYBACK -- the DMA transfer, the terminal count, the
 * IRQ 5 that closes it, and the samples that come out the other end.
 *
 * The arm above proves a card is FOUND. This one proves it PLAYS, and it is
 * written so that no part of that claim rests on a counter alone:
 *
 *   the guest WRITES a 256-byte ramp into its own memory, programs the 8237 to
 *   point at it, programs the DSP for 6,000 Hz 8-bit single-cycle, starts the
 *   transfer, and then WAITS FOR THE INTERRUPT -- which is exactly the wait
 *   that hangs a title today, so if the interrupt does not arrive this arm
 *   spins to its bound and fails rather than quietly passing.
 *
 *   the host then checks the AUDIO. 6,000 Hz into a 48,000 Hz buffer is exactly
 *   eight output samples per source byte, so sample k must be the guest's byte
 *   k/8, decoded from unsigned 8-bit. That single assertion covers the DMA
 *   address walk, the page register, the decode and the rate conversion at
 *   once, and no counter can fake it.
 *
 * The host loop here IS the frame loop in miniature and deliberately so: the
 * engine has no other clock (x86_io.c), so a harness that never rendered would
 * see a transfer that never advances -- which is a real property of the design
 * and not a defect to work around.
 */
#define SBD_CODE    0x3000u
#define SBD_ISR     0x3200u
#define SBD_RES     0x3300u
#define SBD_BUF     0x4000u
#define SBD_FRAMES  64u              /* small on purpose: this harness has
                                         176 BYTES of RAM_EMU slack and a
                                         800-sample buffer overflows it */
#define SBD_RATE    48000u

volatile uint32_t run_sbdma_flag = 0;
volatile uint32_t sbd_r[29];
volatile uint32_t sbd_mix[9];      /* the mixer's gains, voice | FM << 16, after each write */
/* The first 64 rendered samples, PACKED TWO PER WORD. This harness has a few
   hundred bytes of RAM_EMU and an int32 per sample overflows the region -- see
   TEST.ld. Low half is the even sample. */
volatile uint32_t sbd_pcm[32] __attribute__((section(".test_bss")));
/* HOST scratch, not guest memory -- so it belongs in .test_bss (RAM_UC),
   which is exactly the lesson TEST.ld's comment records: RAM_EMU has no
   slack and a new object in front of the 4 KB-aligned test_ram costs a
   whole page. */
static int16_t sbd_audio[SBD_FRAMES] __attribute__((section(".test_bss")));
/* The SB output ring (x86_io.c) comes from the host's allocator, which this
   harness otherwise does not provide: hand it one static 4 KB block. */
extern void *(*x86_io_alloc)(uint32_t bytes);
static int16_t sbd_ring[2048] __attribute__((section(".test_bss")));
static void *sbd_alloc(uint32_t bytes)
{
    return bytes <= sizeof(sbd_ring) ? (void *)sbd_ring : (void *)0;
}

static const uint8_t sbdma_code[] = {
    /* -- fill 4000h..40FFh with a ramp: the guest's OWN data -------------- */
    0xBF, 0x00, 0x40,             /* MOV DI,4000h                          */
    0xB0, 0x00,                   /* MOV AL,0                              */
    0xB9, 0x00, 0x01,             /* MOV CX,256                            */
    0x88, 0x05,                   /* fill: MOV [DI],AL                     */
    0x47,                         /*       INC DI                          */
    0xFE, 0xC0,                   /*       INC AL                          */
    0xE2, 0xF9,                   /*       LOOP fill                       */
    /* -- DSP reset ------------------------------------------------------- */
    0xBA, 0x26, 0x02,             /* MOV DX,0226h                          */
    0xB0, 0x01, 0xEE,             /* MOV AL,1  / OUT DX,AL                 */
    0xB0, 0x00, 0xEE,             /* MOV AL,0  / OUT DX,AL                 */
    0xBA, 0x2A, 0x02,             /* MOV DX,022Ah                          */
    0xEC,                         /* IN AL,DX                              */
    0xA2, 0x00, 0x33,             /* MOV [3300h],AL   MUST BE 0xAA         */
    /* -- E1h: the version. 4.05 is what puts a title on the SB16 path ---- */
    0xBA, 0x2C, 0x02,             /* MOV DX,022Ch                          */
    0xB0, 0xE1, 0xEE,             /* MOV AL,E1h / OUT DX,AL                */
    0xBA, 0x2A, 0x02,             /* MOV DX,022Ah                          */
    0xEC, 0xA2, 0x01, 0x33,       /* IN AL,DX / MOV [3301h],AL  major = 4  */
    0xEC, 0xA2, 0x02, 0x33,       /* IN AL,DX / MOV [3302h],AL  minor = 5  */
    /* -- the mixer's IRQ and DMA select registers ------------------------ */
    0xBA, 0x24, 0x02,             /* MOV DX,0224h                          */
    0xB0, 0x80, 0xEE,             /* MOV AL,80h / OUT DX,AL   IRQ select   */
    0x42, 0xEC,                   /* INC DX / IN AL,DX                     */
    0xA2, 0x0C, 0x33,             /* MOV [330Ch],AL   expect 02h = IRQ 5   */
    0x4A,                         /* DEC DX                                */
    0xB0, 0x81, 0xEE,             /* MOV AL,81h / OUT DX,AL   DMA select   */
    0x42, 0xEC,                   /* INC DX / IN AL,DX                     */
    0xA2, 0x0D, 0x33,             /* MOV [330Dh],AL   expect 22h = D1 + H5 */
    /* -- install the INT 0Dh (IRQ 5) vector ------------------------------ */
    0xC7, 0x06, 0x34, 0x00, 0x00, 0x32,   /* MOV WORD [0034h],3200h        */
    0xC7, 0x06, 0x36, 0x00, 0x00, 0x00,   /* MOV WORD [0036h],0000h        */
    /* -- unmask IRQ 5 at the 8259, then enable interrupts ---------------- */
    0xE4, 0x21,                   /* IN AL,21h                             */
    0x24, 0xDF,                   /* AND AL,DFh                            */
    0xE6, 0x21,                   /* OUT 21h,AL                            */
    0xFB,                         /* STI                                   */
    /* -- DSP F2h: ASK FOR AN IRQ WITH NO TRANSFER BEHIND IT.
          This is how a driver finds which vector the card is wired to, and it
          is a LATENCY test, not just a delivery test: the window below is TEN
          iterations of a five-instruction loop, about the few hundred
          microseconds a real detect routine allows before it re-masks the
          line. The host loop under this harness only offers IRQ 5 when the
          interpreter EXITS (every 1,200 PIT ticks), so an F2 that is merely
          queued for the next slice boundary CANNOT be seen here -- which is
          the point. PRINCE OF PERSIA's entire DSP conversation is E0 E0 E1 F2
          and then silence, because the answer arrived after it had given up. */
    0xBA, 0x2C, 0x02,             /* MOV DX,022Ch                          */
    0xB0, 0xF2, 0xEE,             /* MOV AL,F2h / OUT DX,AL                */
    0xB9, 0x0A, 0x00,             /* MOV CX,10       the SHORT window      */
    0xA0, 0x08, 0x33,             /* f2w: MOV AL,[3308h]  the ISR's count  */
    0x84, 0xC0,                   /*      TEST AL,AL                       */
    0x75, 0x02,                   /*      JNZ f2done                       */
    0xE2, 0xF7,                   /*      LOOP f2w                         */
    0x89, 0x0E, 0x11, 0x33,       /* f2done: MOV [3311h],CX  polls left    */
    0xA0, 0x08, 0x33,             /* MOV AL,[3308h]                        */
    0xA2, 0x10, 0x33,             /* MOV [3310h],AL   the ISR entry count  */
    0xC6, 0x06, 0x08, 0x33, 0x00, /* MOV BYTE [3308h],0  rearm for the DMA */
    /* -- program 8237 channel 1 for a 256-byte read at 0:4000 ------------ */
    0xB0, 0x05, 0xE6, 0x0A,       /* MOV AL,05h / OUT 0Ah,AL   mask ch1    */
    0xB0, 0x00, 0xE6, 0x0C,       /* MOV AL,00h / OUT 0Ch,AL   clear ff    */
    0xB0, 0x49, 0xE6, 0x0B,       /* MOV AL,49h / OUT 0Bh,AL   single/inc/ */
                                  /*                           read/ch1    */
    0xB0, 0x00, 0xE6, 0x02,       /* MOV AL,00h / OUT 02h,AL   addr lo     */
    0xB0, 0x40, 0xE6, 0x02,       /* MOV AL,40h / OUT 02h,AL   addr hi     */
    0xB0, 0x00, 0xE6, 0x83,       /* MOV AL,00h / OUT 83h,AL   page (ch1!) */
    0xB0, 0xFF, 0xE6, 0x03,       /* MOV AL,FFh / OUT 03h,AL   count-1 lo  */
    0xB0, 0x00, 0xE6, 0x03,       /* MOV AL,00h / OUT 03h,AL   count-1 hi  */
    0xB0, 0x01, 0xE6, 0x0A,       /* MOV AL,01h / OUT 0Ah,AL   unmask ch1  */
    /* -- speaker on, 6,000 Hz, and GO ------------------------------------ */
    0xBA, 0x2C, 0x02,             /* MOV DX,022Ch                          */
    0xB0, 0xD1, 0xEE,             /* MOV AL,D1h / OUT DX,AL   speaker on   */
    0xB0, 0x41, 0xEE,             /* MOV AL,41h / OUT DX,AL   set rate     */
    0xB0, 0x17, 0xEE,             /* MOV AL,17h / OUT DX,AL   6000 >> 8    */
    0xB0, 0x70, 0xEE,             /* MOV AL,70h / OUT DX,AL   6000 & FF    */
    0xB0, 0x14, 0xEE,             /* MOV AL,14h / OUT DX,AL   8-bit single */
    0xB0, 0xFF, 0xEE,             /* MOV AL,FFh / OUT DX,AL   len-1 lo     */
    0xB0, 0x00, 0xEE,             /* MOV AL,00h / OUT DX,AL   len-1 hi     */
    /* -- WAIT FOR THE COMPLETION INTERRUPT. This is the wait that hangs a
          title today; it is BOUNDED so a missing IRQ fails instead of hanging
          the harness, and the residual count says how close it came. ----- */
    0xB9, 0x40, 0x9C,             /* MOV CX,40000                          */
    0xA0, 0x08, 0x33,             /* wait: MOV AL,[3308h]  the ISR's count */
    0x84, 0xC0,                   /*       TEST AL,AL                      */
    0x75, 0x02,                   /*       JNZ done                        */
    0xE2, 0xF7,                   /*       LOOP wait                       */
    0x89, 0x0E, 0x04, 0x33,       /* done: MOV [3304h],CX  polls left      */
    /* -- the 8237's own view: TC for channel 1 in the status register ---- */
    0xE4, 0x08,                   /* IN AL,08h                             */
    0xA2, 0x09, 0x33,             /* MOV [3309h],AL                        */
    /* -- and the DSP's, after the handler acknowledged it ---------------- */
    0xBA, 0x2E, 0x02,             /* MOV DX,022Eh                          */
    0xEC,                         /* IN AL,DX                              */
    0xA2, 0x0A, 0x33,             /* MOV [330Ah],AL                        */
    0xF4,                         /* HLT                                   */
};

/* The IRQ 5 handler. It does the two acknowledgements a real one does -- the
   DSP's (a read of 0x22E) and the 8259's (an EOI) -- and records the mixer's
   IRQ-status byte on the way, which is what an SB16 driver reads to find out
   whether the 8-bit or the 16-bit line fired. */
static const uint8_t sbdma_isr[] = {
    0x50, 0x52,                   /* PUSH AX / PUSH DX                     */
    0xFE, 0x06, 0x08, 0x33,       /* INC BYTE [3308h]                      */
    0xBA, 0x24, 0x02,             /* MOV DX,0224h                          */
    0xB0, 0x82, 0xEE,             /* MOV AL,82h / OUT DX,AL                */
    0x42, 0xEC,                   /* INC DX / IN AL,DX                     */
    0xA2, 0x0B, 0x33,             /* MOV [330Bh],AL   expect bit 0 set     */
    0xBA, 0x2E, 0x02,             /* MOV DX,022Eh                          */
    0xEC,                         /* IN AL,DX      the DSP acknowledge     */
    0xB0, 0x20, 0xE6, 0x20,       /* MOV AL,20h / OUT 20h,AL   the EOI     */
    0x5A, 0x58,                   /* POP DX / POP AX                       */
    0xCF,                         /* IRET                                  */
};

static void sbdma_test_run(void)
{
    x86_io_alloc = sbd_alloc;   /* before the DSP starts a transfer */
    /* 0x0D is DELIBERATELY NOT in this list: IRQ 5 must go through the guest's
       own vector, which is the path being graded. */
    static const uint8_t hle_vectors[] = { 0x08, 0x09, 0x10, 0x16, 0x1A, 0x20, 0x21 };

    x86_video_init(cga_test_vram, cga_test_palette);
    x86_video_set_aperture(vga_test_aperture, vga_test_pal);
    x86_bios_init();
    x86_hle_install(hle_vectors, sizeof(hle_vectors));

    memset(&test_ram[SBD_RES], 0, 64);
    memset(&test_ram[SBD_BUF], 0, 256);
    memcpy(&test_ram[SBD_CODE], sbdma_code, sizeof(sbdma_code));
    memcpy(&test_ram[SBD_ISR],  sbdma_isr,  sizeof(sbdma_isr));
    for (unsigned i = 0; i < 32; i++)
        sbd_pcm[i] = 0;

    kbd_test_reset_cpu(SBD_CODE);
    cpu_state_dtcm.pit_counter = cpu_state_dtcm.pit_reload = 1200;

    unsigned captured = 0;
    uint32_t reason = 0xFFFFFFFFu;
    int guard;
    for (guard = 0; guard < 600; guard++) {
        x86_cpu_interp_asm();
        uint32_t er = cpu_state_dtcm.exit_reason;
        if (er == X86_EXIT_HLE_INT) {
            cpu_state_dtcm.exit_reason = 0;
            x86_hle_service();
            if (cpu_state_dtcm.exit_reason != 0) {
                reason = cpu_state_dtcm.exit_reason;
                break;
            }
        } else if (er == X86_EXIT_TIMER) {
            cpu_state_dtcm.exit_reason = 0;
            cpu_state_dtcm.pit_counter = 1200;
        } else {
            reason = er;
            break;
        }
        /* THE FRAME LOOP, in miniature: render (which is what advances the
           transfer) and then offer the interrupt, in that order and at every
           boundary -- exactly what src/main.c does. */
        memset(sbd_audio, 0, sizeof(sbd_audio));
        unsigned got = x86_sb_render_mix(sbd_audio, SBD_FRAMES, SBD_RATE, 32767);
        if (got && !captured) {
            for (unsigned i = 0; i < 32; i++)
                sbd_pcm[i] = (uint32_t)(uint16_t)sbd_audio[i * 2] |
                             ((uint32_t)(uint16_t)sbd_audio[i * 2 + 1] << 16);
            captured = 1;
        }
        x86_sb_raise_irq(&cpu_state_dtcm);
    }

    sbd_r[0]  = test_ram[SBD_RES + 0];                  /* the 0xAA        */
    sbd_r[1]  = test_ram[SBD_RES + 1];                  /* version major   */
    sbd_r[2]  = test_ram[SBD_RES + 2];                  /* version minor   */
    sbd_r[3]  = (uint32_t)(test_ram[SBD_RES + 4] |
                           (test_ram[SBD_RES + 5] << 8));   /* polls left  */
    sbd_r[4]  = test_ram[SBD_RES + 8];                  /* ISR entry count */
    sbd_r[5]  = test_ram[SBD_RES + 9];                  /* 8237 status     */
    sbd_r[6]  = test_ram[SBD_RES + 10];                 /* 0x22E, post-ack */
    sbd_r[7]  = test_ram[SBD_RES + 11];                 /* mixer 0x82      */
    sbd_r[8]  = test_ram[SBD_RES + 12];                 /* mixer 0x80      */
    sbd_r[9]  = test_ram[SBD_RES + 13];                 /* mixer 0x81      */
    sbd_r[24] = test_ram[SBD_RES + 0x10];               /* F2: ISR count   */
    sbd_r[25] = (uint32_t)(test_ram[SBD_RES + 0x11] |
                           (test_ram[SBD_RES + 0x12] << 8)); /* polls left */
    sbd_r[26] = x86_sb_irq_requests;
    sbd_r[27] = x86_sb_cmds_unknown;
    sbd_r[10] = x86_sb_starts;
    sbd_r[11] = x86_sb_blocks;
    sbd_r[12] = x86_sb_dma_bytes;
    sbd_r[13] = x86_sb_samples;
    sbd_r[14] = x86_sb_irqs;
    sbd_r[15] = x86_sb_irqs_delivered;
    sbd_r[16] = x86_sb_irqs_acked;
    sbd_r[17] = x86_sb_eois;
    sbd_r[18] = x86_sb_underruns;
    sbd_r[19] = x86_sb_rate;
    sbd_r[20] = x86_sb_dma_maps;
    sbd_r[21] = (uint32_t)guard;
    sbd_r[22] = captured;
    sbd_r[23] = reason;
    /* The write-status port must read BUSY some of the time: Prince of
       Persia's sound driver waits to SEE bit 7 set before it halts a playing
       sound, and a port that is never busy froze it for the rest of each
       sound. Thirty-two reads; some must be busy and some ready. */
    {
        uint32_t busy = 0;
        for (unsigned i = 0; i < 32; i++)
            if (x86_port_read(0x22C, 1) & 0x80u)
                busy++;
        sbd_r[28] = busy;
        static const uint8_t mix[8][2] = { { 0x00, 0 }, { 0x04, 0xCC }, { 0x22, 0xCC }, { 0x00, 0 },
                                           { 0x35, 0x00 }, { 0x26, 0x00 }, { 0x31, 0x90 },
                                           { 0x44, 0x00 } };   /* treble: no volume */
        for (unsigned i = 0; i < 8u; i++) {
            x86_port_write(0x224, mix[i][0], 1);
            x86_port_write(0x225, mix[i][1], 1);
            sbd_mix[i] = x86_mix_gain[0] | (uint32_t)x86_mix_gain[1] << 16;
        }
        x86_port_write(0x224, 0x22, 1);
        sbd_mix[8] = x86_port_read(0x225, 1);
        x86_port_write(0x224, 0x00, 1);
        x86_port_write(0x225, 0, 1);
    }
}


/* ---------------------------------------------------------------------------
 * CREATIVE ADPCM PLAYBACK -- the same transport as the arm above, with the
 * DSP command byte and the block length chosen BY THE HOST so one guest
 * program grades all three formats and both reference spellings.
 *
 * The source bytes are generated here by a closed formula, (i * 37 + 11) & 255,
 * so the Python side can re-derive the exact same input and run its own
 * reference decoder over it without shipping a buffer across the debug link.
 * 24,000 Hz into 48,000 Hz is exactly TWO output samples per decoded sample,
 * so the expected waveform is arithmetic and the hold is itself checkable.
 */
#define APC_CMD     0x3320u          /* host-written: the DSP command byte  */
#define APC_LENLO   0x3321u
#define APC_LENHI   0x3322u
#define APC_BYTES   20u              /* the DMA block, in BYTES             */

volatile uint32_t run_sbadpcm_flag __attribute__((section(".test_bss")));
volatile uint32_t apc_in[4] __attribute__((section(".test_bss")));
volatile uint32_t apc_r[12] __attribute__((section(".test_bss")));
volatile uint32_t apc_pcm[32] __attribute__((section(".test_bss")));

static const uint8_t sbadpcm_code[] = {
    /* -- DSP reset ------------------------------------------------------- */
    0xBA, 0x26, 0x02,             /* MOV DX,0226h                          */
    0xB0, 0x01, 0xEE,             /* MOV AL,1  / OUT DX,AL                 */
    0xB0, 0x00, 0xEE,             /* MOV AL,0  / OUT DX,AL                 */
    0xBA, 0x2A, 0x02,             /* MOV DX,022Ah                          */
    0xEC,                         /* IN AL,DX                              */
    0xA2, 0x00, 0x33,             /* MOV [3300h],AL   MUST BE 0xAA         */
    /* -- install the INT 0Dh (IRQ 5) vector ------------------------------ */
    0xC7, 0x06, 0x34, 0x00, 0x00, 0x32,   /* MOV WORD [0034h],3200h        */
    0xC7, 0x06, 0x36, 0x00, 0x00, 0x00,   /* MOV WORD [0036h],0000h        */
    0xE4, 0x21, 0x24, 0xDF, 0xE6, 0x21,   /* unmask IRQ 5 at the 8259      */
    0xFB,                         /* STI                                   */
    /* -- 8237 channel 1, count taken from the HOST-written length -------- */
    0xB0, 0x05, 0xE6, 0x0A,       /* mask ch1                              */
    0xB0, 0x00, 0xE6, 0x0C,       /* clear the flip-flop                   */
    0xB0, 0x49, 0xE6, 0x0B,       /* single / increment / read / ch1       */
    0xB0, 0x00, 0xE6, 0x02,       /* addr lo                               */
    0xB0, 0x40, 0xE6, 0x02,       /* addr hi  -> 0:4000                    */
    0xB0, 0x00, 0xE6, 0x83,       /* page (channel 1's port is 83h)        */
    0xA0, 0x21, 0x33, 0xE6, 0x03, /* MOV AL,[3321h] / OUT 03h,AL  count lo */
    0xA0, 0x22, 0x33, 0xE6, 0x03, /* MOV AL,[3322h] / OUT 03h,AL  count hi */
    0xB0, 0x01, 0xE6, 0x0A,       /* unmask ch1                            */
    /* -- speaker on, 24,000 Hz ------------------------------------------- */
    0xBA, 0x2C, 0x02,             /* MOV DX,022Ch                          */
    0xB0, 0xD1, 0xEE,             /* speaker on                            */
    0xB0, 0x41, 0xEE,             /* 41h: set output rate                  */
    0xB0, 0x5D, 0xEE,             /* 24000 >> 8                            */
    0xB0, 0xC0, 0xEE,             /* 24000 & FF                            */
    /* -- THE ADPCM COMMAND, chosen by the host --------------------------- */
    0xA0, 0x20, 0x33, 0xEE,       /* MOV AL,[3320h] / OUT DX,AL            */
    0xA0, 0x21, 0x33, 0xEE,       /* MOV AL,[3321h] / OUT DX,AL   len-1 lo */
    0xA0, 0x22, 0x33, 0xEE,       /* MOV AL,[3322h] / OUT DX,AL   len-1 hi */
    /* -- the bounded wait for the completion interrupt ------------------- */
    0xB9, 0x40, 0x9C,             /* MOV CX,40000                          */
    0xA0, 0x08, 0x33,             /* wait: MOV AL,[3308h]                  */
    0x84, 0xC0,                   /*       TEST AL,AL                      */
    0x75, 0x02,                   /*       JNZ done                        */
    0xE2, 0xF7,                   /*       LOOP wait                       */
    0x89, 0x0E, 0x04, 0x33,       /* done: MOV [3304h],CX  polls left      */
    0xE4, 0x08,                   /* IN AL,08h   the 8237 status           */
    0xA2, 0x09, 0x33,             /* MOV [3309h],AL                        */
    0xF4,                         /* HLT                                   */
};

static void sbadpcm_test_run(void)
{
    x86_io_alloc = sbd_alloc;   /* before the DSP starts a transfer */
    static const uint8_t hle_vectors[] = { 0x08, 0x09, 0x10, 0x16, 0x1A, 0x20, 0x21 };

    x86_video_init(cga_test_vram, cga_test_palette);
    x86_video_set_aperture(vga_test_aperture, vga_test_pal);
    x86_bios_init();
    x86_hle_install(hle_vectors, sizeof(hle_vectors));

    memset(&test_ram[SBD_RES], 0, 64);
    memset(&test_ram[SBD_BUF], 0, 256);
    for (unsigned i = 0; i < APC_BYTES; i++)
        test_ram[SBD_BUF + i] = (uint8_t)((i * 37u + 11u) & 0xFFu);
    test_ram[APC_CMD]   = (uint8_t)apc_in[0];
    test_ram[APC_LENLO] = (uint8_t)((APC_BYTES - 1u) & 0xFFu);
    test_ram[APC_LENHI] = (uint8_t)(((APC_BYTES - 1u) >> 8) & 0xFFu);
    memcpy(&test_ram[SBD_CODE], sbadpcm_code, sizeof(sbadpcm_code));
    memcpy(&test_ram[SBD_ISR],  sbdma_isr,  sizeof(sbdma_isr));
    for (unsigned i = 0; i < 32; i++)
        apc_pcm[i] = 0;

    kbd_test_reset_cpu(SBD_CODE);
    cpu_state_dtcm.pit_counter = cpu_state_dtcm.pit_reload = 1200;

    /* The engine's counters are FREE-RUNNING and this arm runs four times on
       one target, after the digitised-playback arm has already used them. So
       snapshot and report DELTAS: an absolute reading here would grow with the
       order the arms happen to run in, which is not a property of anything. */
    uint32_t b_starts = x86_sb_starts, b_blocks = x86_sb_blocks;
    uint32_t b_bytes = x86_sb_dma_bytes, b_samples = x86_sb_samples;
    uint32_t b_under = x86_sb_underruns, b_silent = x86_sb_adpcm_silenced;

    unsigned captured = 0;
    uint32_t reason = 0xFFFFFFFFu;
    int guard;
    for (guard = 0; guard < 600; guard++) {
        x86_cpu_interp_asm();
        uint32_t er = cpu_state_dtcm.exit_reason;
        if (er == X86_EXIT_HLE_INT) {
            cpu_state_dtcm.exit_reason = 0;
            x86_hle_service();
            if (cpu_state_dtcm.exit_reason != 0) {
                reason = cpu_state_dtcm.exit_reason;
                break;
            }
        } else if (er == X86_EXIT_TIMER) {
            cpu_state_dtcm.exit_reason = 0;
            cpu_state_dtcm.pit_counter = 1200;
        } else {
            reason = er;
            break;
        }
        memset(sbd_audio, 0, sizeof(sbd_audio));
        unsigned got = x86_sb_render_mix(sbd_audio, SBD_FRAMES, SBD_RATE, 32767);
        if (got && !captured) {
            for (unsigned i = 0; i < 32; i++)
                apc_pcm[i] = (uint32_t)(uint16_t)sbd_audio[i * 2] |
                             ((uint32_t)(uint16_t)sbd_audio[i * 2 + 1] << 16);
            captured = 1;
        }
        x86_sb_raise_irq(&cpu_state_dtcm);
    }

    apc_r[0]  = test_ram[SBD_RES + 0];                  /* the 0xAA        */
    apc_r[1]  = test_ram[SBD_RES + 8];                  /* ISR entry count */
    apc_r[2]  = (uint32_t)(test_ram[SBD_RES + 4] |
                           (test_ram[SBD_RES + 5] << 8));   /* polls left  */
    apc_r[3]  = test_ram[SBD_RES + 9];                  /* 8237 status     */
    apc_r[4]  = x86_sb_starts - b_starts;
    apc_r[5]  = x86_sb_blocks - b_blocks;
    apc_r[6]  = x86_sb_dma_bytes - b_bytes;
    apc_r[7]  = x86_sb_samples - b_samples;
    apc_r[8]  = x86_sb_underruns - b_under;
    apc_r[9]  = x86_sb_adpcm_silenced - b_silent;
    apc_r[10] = captured;
    apc_r[11] = reason;
}


/* ---------------------------------------------------------------------------
 * HOW A TRANSFER IS SERVED (2026-12-27). Driven at the ports from C, with no guest
 * in between: what is under test is WHEN the engine takes a byte and ends a block.
 *
 *   0..2  the channel masked in the middle of a block, then open again: the block
 *         must reach its end (blocks, DMA bytes, pauses). It used to be dropped.
 *   3..5  auto-init blocks a little shorter than a refill, answered once a refill:
 *         no block may end while the last one's interrupt waits (blocks, answers,
 *         samples).
 *   6..9  a 64 KB block over a 256-byte ring: the position moves with the clock
 *         between refills (bytes for 0 and for 32 samples), is silent when nobody
 *         has read it for a quarter of a second, and is heard again when read.
 *   10    ... and goes on at its own pace meanwhile (samples in twenty refills).
 */
volatile uint32_t run_sbserve_flag __attribute__((section(".test_bss")));
volatile uint32_t sbs_r[22] __attribute__((section(".test_bss")));

static void sbs_out(const uint16_t *pv, unsigned n)
{
    for (unsigned i = 0; i < n; i++)
        x86_port_write(pv[i] >> 8 ? 0x200u + (pv[i] >> 8) : 0, pv[i] & 0xFFu, 1);
}

static void sbs_dma(uint8_t mode, uint32_t count)
{
    const uint8_t pv[][2] = { { 0x0A, 5 }, { 0x0C, 0 }, { 0x0B, mode }, { 0x02, 0 }, { 0x02, SBD_BUF >> 8 },
                              { 0x83, 0 }, { 0x03, (uint8_t)count }, { 0x03, (uint8_t)(count >> 8) }, { 0x0A, 1 } };
    for (unsigned i = 0; i < sizeof(pv) / 2; i++)
        x86_port_write(pv[i][0], pv[i][1], 1);
}

static uint32_t sbs_pos(void)
{
    x86_port_write(0x0C, 0, 1);
    uint32_t lo = x86_port_read(0x02, 1) & 0xFFu;
    return lo | (x86_port_read(0x02, 1) & 0xFFu) << 8;
}

static unsigned sbs_half(void)          /* one refill; how many of its samples sound */
{
    unsigned loud = 0;
    memset(sbd_audio, 0, sizeof(sbd_audio));
    x86_sb_render_mix(sbd_audio, SBD_FRAMES, SBD_RATE, 32767);
    for (unsigned i = 0; i < SBD_FRAMES; i++)
        loud += sbd_audio[i] != 0;
    return loud;
}

/* A square wave of `half` samples a half period at 24,000 Hz, with and without
   `hiss_filter`: the mean level of what is mixed. */
static uint32_t sbs_level(unsigned half, int soft)
{
    static const uint16_t open_dsp[] = { 0x2601, 0x2600, 0x2C41, 0x2C5D, 0x2CC0 };
    static const uint16_t halves[]   = { 0x2C48, 0x2CFF, 0x2C00, 0x2C1C };
    uint32_t sum = 0;
    for (unsigned i = 0; i < 512u; i++)
        test_ram[SBD_BUF + i] = (i / half) & 1u ? 0xA0 : 0x60;
    x86_sb_soft = (uint8_t)soft;
    sbs_out(open_dsp, 5);
    sbs_dma(0x59, 511);
    sbs_out(halves, 4);
    for (unsigned n = 0; n < 48u; n++) {    /* the first ones: its slack */
        x86_port_read(0x22E, 1);
        sbs_half();
        for (unsigned i = 0; n >= 32u && i < SBD_FRAMES; i++)
            sum += (uint32_t)(sbd_audio[i] < 0 ? -sbd_audio[i] : sbd_audio[i]);
    }
    x86_sb_soft = 0;
    return sum / (16u * SBD_FRAMES);
}

static void sbserve_test_run(void)
{
    /* 0x2xx port in the high byte, value in the low one: reset, 24,000 Hz */
    static const uint16_t open_dsp[] = { 0x2601, 0x2600, 0x2C41, 0x2C5D, 0x2CC0 };
    static const uint16_t single[]   = { 0x2C14, 0x2CFF, 0x2C00 };                  /* 256       */
    static const uint16_t autoin[]   = { 0x2C48, 0x2C1D, 0x2C00, 0x2C1C };          /* 30 a time */
    static const uint16_t halves[]   = { 0x2C48, 0x2CFF, 0x2C00, 0x2C1C };          /* 256       */
    static const uint16_t longone[]  = { 0x2C14, 0x2CFF, 0x2CFF };                  /* 65,536    */

    x86_io_alloc = sbd_alloc;
    memset(&test_ram[SBD_BUF], 0xC0, 512);
    x86_port_write(0x21, 0x18, 1);      /* IRQ 5 open */

    sbs_out(open_dsp, 5);
    sbs_dma(0x49, 255);
    uint32_t blocks = x86_sb_blocks, bytes = x86_sb_dma_bytes, dry = x86_sb_underruns;
    sbs_out(single, 3);
    sbs_half();
    x86_port_write(0x0A, 5, 1);
    for (unsigned i = 0; i < 4; i++)
        sbs_half();
    x86_port_write(0x0A, 1, 1);
    for (unsigned i = 0; i < 12; i++)
        sbs_half();
    sbs_r[0] = x86_sb_blocks - blocks;
    sbs_r[1] = x86_sb_dma_bytes - bytes;
    sbs_r[2] = x86_sb_underruns - dry;
    x86_port_read(0x22E, 1);

    sbs_out(open_dsp, 5);
    sbs_dma(0x59, 59);
    blocks = x86_sb_blocks;
    uint32_t acks = x86_sb_irqs_acked, samples = x86_sb_samples;
    sbs_out(autoin, 4);
    for (unsigned i = 0; i < 60; i++) {
        sbs_half();
        x86_port_read(0x22E, 1);
        x86_sb_tick(SBD_FRAMES / 2u, SBD_FRAMES, SBD_RATE);
        x86_port_read(0x22E, 1);
    }
    sbs_r[3] = x86_sb_blocks - blocks;
    sbs_r[4] = x86_sb_irqs_acked - acks;
    sbs_r[5] = x86_sb_samples - samples;

    sbs_out(open_dsp, 5);
    sbs_dma(0x59, 511);
    blocks = x86_sb_blocks;
    sbs_out(halves, 4);
    x86_sb_tick(0, SBD_FRAMES, SBD_RATE);
    sbs_r[11] = x86_sb_blocks - blocks;
    x86_port_read(0x22E, 1);
    x86_sb_tick(0, SBD_FRAMES, SBD_RATE);
    sbs_r[12] = x86_sb_blocks - blocks;

    for (unsigned i = 0; i < 40; i++)   /* nobody answers, and the guest's clock stands still */
        sbs_half();
    sbs_r[13] = x86_sb_blocks - blocks;
    x86_port_read(0x22E, 1);
    sbs_half();
    for (unsigned i = 0; i < 8; i++)
        sbs_half();
    sbs_r[14] = x86_sb_blocks - blocks;
    x86_pit_advance_us(150000u);        /* ...and the guest runs, and does not answer */
    for (unsigned i = 0; i < 40; i++)
        sbs_half();
    sbs_r[15] = x86_sb_blocks - blocks;

    sbs_out(open_dsp, 5);
    sbs_dma(0x59, 255);
    sbs_out(longone, 3);
    sbs_half();
    x86_sb_tick(0, SBD_FRAMES, SBD_RATE);
    uint32_t at = sbs_pos();
    x86_sb_tick(0, SBD_FRAMES, SBD_RATE);
    sbs_r[6] = (sbs_pos() - at) & 0xFFu;
    x86_sb_tick(32, SBD_FRAMES, SBD_RATE);
    sbs_r[7] = (sbs_pos() - at) & 0xFFu;
    samples = x86_sb_samples;
    for (unsigned i = 0; i < 20; i++)
        sbs_r[8] = sbs_half();
    sbs_r[10] = x86_sb_samples - samples;
    sbs_pos();
    sbs_half();
    sbs_pos();
    sbs_r[9] = sbs_half();
    sbs_r[16] = sbs_level(2, 0);        /* 6,000 Hz */
    sbs_r[17] = sbs_level(2, 1);
    sbs_r[18] = sbs_level(16, 0);       /*   750 Hz */
    sbs_r[19] = sbs_level(16, 1);

    /* 8-bit stereo, 512 a block: left and right counted apart, 512 bytes */
    static const uint16_t pairs[] = { 0x2CC6, 0x2C20, 0x2CFF, 0x2C01 };
    sbs_out(open_dsp, 5);
    sbs_dma(0x59, 1023);
    blocks = x86_sb_blocks;
    bytes = x86_sb_dma_bytes;
    sbs_out(pairs, 4);
    for (unsigned i = 0; i < 80; i++) {
        sbs_half();
        x86_port_read(0x22E, 1);
    }
    sbs_r[20] = x86_sb_blocks - blocks;
    sbs_r[21] = x86_sb_dma_bytes - bytes;
    sbs_out(open_dsp, 2);
}


/* ---------------------------------------------------------------------------
 * OPL2 FM SYNTHESIS -- and this arm grades the SAMPLES, not a counter.
 *
 * The guest programs one voice through its own OUT instructions to 0x388 /
 * 0x389, so the whole chain is under test: the port decode in x86_io.c, the
 * forward into x86_opl.c, the register parse, the envelope, the phase
 * generator and the resampler. Then the host loop renders, exactly as
 * src/main.c's audio phase does, and 512 output samples are shipped back for
 * tests/test_sound.py to measure.
 *
 * THE VOICE IS CHOSEN SO THE ANSWER IS ARITHMETIC. Operator 1's total level is
 * 63 (silent), so with CON=0 the carrier is modulated by nothing and the
 * output is a pure sine at the channel's own frequency:
 *
 *     f = f_num * 49716 / 2^(20 - block) = 512 * 49716 / 2^13 = 3107.25 Hz
 *
 * which the test computes from the register bytes IT chose and NOT from a
 * second copy of this core's synthesis. EG-TYPE is 1 (sustaining) so the note
 * holds instead of decaying out from under the measurement, and the release
 * rate is 15 so the key-off half of the arm completes inside twenty frames.
 */
#define FM_CODE      0x3000u
#define FM_CODE_OFF  0x3100u
#define FM_FRAMES    512u
#define FM_RATE      48000u
#define FM_FNUM      0x200u
#define FM_BLOCK     7u

/* emu8950 (lib/emu8950/, vendored BYTE-IDENTICAL -- see its README) names
   free(), puts() and __assert_func() from three paths this build never takes:
   OPL_delete(), its OPL_DEBUG slot dump, and its assert()s. They are satisfied
   HERE rather than edited out of the vendored file, because newlib's free()
   drags in _sbrk and a heap and TEST.ld deliberately provides neither -- the
   bare-metal harness having no heap is a property worth keeping, and patching
   a vendored file is how it stops being the file that was tested on the
   owner's hardware. The CORE build needs none of this: it links against
   retro-go's libc. */
void free(void *p) { (void)p; }
int puts(const char *s) { (void)s; return 0; }
void __assert_func(const char *file, int line, const char *fn, const char *e)
{
    (void)file; (void)line; (void)fn; (void)e;
    for (;;) { }
}

volatile uint32_t run_fm_flag = 0;
/* `[sblaster] oplrate` for the FM arm, written by test_sound.py --opl-rate.
   0 = the default (full chip rate). */
volatile uint32_t fm_rate_req = 0;
volatile uint32_t fm_r[12];
/* Cycles and operator updates for the ONE captured render call; see below. */
volatile uint32_t fm_cycles = 0, fm_slots = 0;
/* 512 samples, PACKED TWO PER WORD, for the same RAM reason sbd_pcm is. */
volatile uint32_t fm_pcm[FM_FRAMES / 2] __attribute__((section(".test_bss")));
static int16_t fm_audio[FM_FRAMES] __attribute__((section(".test_bss")));

/* MOV DX,388h then, per register, MOV AL,reg / OUT DX,AL / MOV AL,val /
   INC DX / OUT DX,AL / DEC DX. Written out rather than looped so the bytes
   below ARE the register list and can be read against the comment. */
static const uint8_t fm_code[] = {
    0xBA, 0x88, 0x03,                                /* MOV DX,0388h       */
    0xB0, 0x01, 0xEE, 0xB0, 0x20, 0x42, 0xEE, 0x4A,  /* 01 <- 20 wavesel   */
    0xB0, 0x20, 0xEE, 0xB0, 0x21, 0x42, 0xEE, 0x4A,  /* 20 <- 21 op1 EGT/M1*/
    0xB0, 0x23, 0xEE, 0xB0, 0x21, 0x42, 0xEE, 0x4A,  /* 23 <- 21 op2 EGT/M1*/
    0xB0, 0x40, 0xEE, 0xB0, 0x3F, 0x42, 0xEE, 0x4A,  /* 40 <- 3F op1 SILENT*/
    0xB0, 0x43, 0xEE, 0xB0, 0x00, 0x42, 0xEE, 0x4A,  /* 43 <- 00 op2 FULL  */
    0xB0, 0x60, 0xEE, 0xB0, 0xF0, 0x42, 0xEE, 0x4A,  /* 60 <- F0 AR15 DR0  */
    0xB0, 0x63, 0xEE, 0xB0, 0xF0, 0x42, 0xEE, 0x4A,  /* 63 <- F0           */
    0xB0, 0x80, 0xEE, 0xB0, 0x0F, 0x42, 0xEE, 0x4A,  /* 80 <- 0F SL0 RR15  */
    0xB0, 0x83, 0xEE, 0xB0, 0x0F, 0x42, 0xEE, 0x4A,  /* 83 <- 0F           */
    0xB0, 0xC0, 0xEE, 0xB0, 0x00, 0x42, 0xEE, 0x4A,  /* C0 <- 00 FB0 CON0  */
    0xB0, 0xA0, 0xEE, 0xB0, 0x00, 0x42, 0xEE, 0x4A,  /* A0 <- 00 fnum lo   */
    0xB0, 0xB0, 0xEE, 0xB0, 0x3E, 0x42, 0xEE, 0x4A,  /* B0 <- 3E KEY ON,   */
                                                     /*    block 7, fnum hi*/
    0xF4,                                            /* HLT                */
};

/* KEY OFF: the same B0h byte with bit 5 clear. */
static const uint8_t fm_code_off[] = {
    0xBA, 0x88, 0x03,                                /* MOV DX,0388h       */
    0xB0, 0xB0, 0xEE, 0xB0, 0x1E, 0x42, 0xEE, 0x4A,  /* B0 <- 1E KEY OFF   */
    0xF4,                                            /* HLT                */
};

static uint32_t fm_render_peak(unsigned frames)
{
    uint32_t peak = 0;
    for (unsigned i = 0; i < frames && i < FM_FRAMES; i++)
        fm_audio[i] = 0;
    x86_opl_render_mix(fm_audio, frames, FM_RATE, 4080);
    for (unsigned i = 0; i < frames && i < FM_FRAMES; i++) {
        int32_t a = fm_audio[i] < 0 ? -fm_audio[i] : fm_audio[i];
        if ((uint32_t)a > peak)
            peak = (uint32_t)a;
    }
    return peak;
}

static void fm_test_run(void)
{
    static const uint8_t hle_vectors[] = { 0x08, 0x09, 0x10, 0x16, 0x1A, 0x20, 0x21 };

    x86_video_init(cga_test_vram, cga_test_palette);
    x86_video_set_aperture(vga_test_aperture, vga_test_pal);
    x86_bios_init();
    x86_hle_install(hle_vectors, sizeof(hle_vectors));

    /* Independent of whatever the detection arm left in the chip. */
    x86_opl_reset();
    x86_opl_set_rate(fm_rate_req);
    for (unsigned i = 0; i < FM_FRAMES / 2; i++)
        fm_pcm[i] = 0;

    memcpy(&test_ram[FM_CODE], fm_code, sizeof(fm_code));
    memcpy(&test_ram[FM_CODE_OFF], fm_code_off, sizeof(fm_code_off));

    kbd_test_reset_cpu(FM_CODE);
    fm_r[0] = kbd_test_run_to_halt();

    /* Four frames of warm-up so the attack is over, then ONE captured block.
       Capturing during the attack would grade the envelope's ramp as if it
       were the tone. */
    for (unsigned f = 0; f < 4; f++)
        (void)fm_render_peak(800u > FM_FRAMES ? FM_FRAMES : 800u);

    for (unsigned i = 0; i < FM_FRAMES; i++)
        fm_audio[i] = 0;
    /* THE COST, IN CYCLES, ON WHATEVER THIS IS RUNNING ON. Bracketing the
       render with DWT->CYCCNT is the only way to get a cycles-per-operator
       number that is the DEVICE's rather than the host's: gwemu will report
       something here and it must not be quoted (docs/04). Divided by the
       operator updates the same call performed, it is the one number the FM
       rate decision rests on -- see docs/03 4g. */
    {
        uint32_t s0 = x86_opl_slots_run;
        uint32_t c0 = DWT_CYCCNT;
        fm_r[1] = x86_opl_render_mix(fm_audio, FM_FRAMES, FM_RATE, 4080);
        fm_cycles = DWT_CYCCNT - c0;
        fm_slots = x86_opl_slots_run - s0;
    }
    {
        uint32_t peak = 0;
        for (unsigned i = 0; i < FM_FRAMES; i++) {
            int32_t a = fm_audio[i] < 0 ? -fm_audio[i] : fm_audio[i];
            if ((uint32_t)a > peak)
                peak = (uint32_t)a;
        }
        fm_r[2] = peak;
        for (unsigned i = 0; i < FM_FRAMES / 2; i++)
            fm_pcm[i] = (uint32_t)(uint16_t)fm_audio[i * 2] |
                        ((uint32_t)(uint16_t)fm_audio[i * 2 + 1] << 16);
    }
    fm_r[3] = (uint32_t)x86_opl_active();

    /* KEY OFF, then twenty frames for a release rate of 15 to finish. */
    kbd_test_reset_cpu(FM_CODE_OFF);
    fm_r[4] = kbd_test_run_to_halt();
    for (unsigned f = 0; f < 20; f++)
        (void)fm_render_peak(FM_FRAMES);
    fm_r[5] = fm_render_peak(FM_FRAMES);
    fm_r[6] = (uint32_t)x86_opl_active();

    fm_r[7]  = x86_opl_keyons;
    fm_r[8]  = x86_opl_chip_steps;
    fm_r[9]  = x86_opl_slots_run;
    fm_r[10] = x86_opl_rhythm_muted;
    fm_r[11] = x86_opl_writes;
}

static void kbd_test_run(void)
{
    static const uint8_t hle_vectors[] = {
        0x08, 0x09, 0x10, 0x16, 0x1A, 0x20, 0x21,
    };

    memset(&test_ram[KBD_RES_BASE], 0, 32);
    /* x86_bios_init() puts the renderer into mode 3, which needs a VRAM
       pointer -- the real core calls x86_video_init() first and so must this. */
    x86_video_init(cga_test_vram, cga_test_palette);
    x86_video_set_aperture(vga_test_aperture, vga_test_pal);
    x86_bios_init();
    x86_hle_install(hle_vectors, sizeof(hle_vectors));

    memcpy(&test_ram[KBD_CODE_BASE], kbd_guest_code, sizeof(kbd_guest_code));
    memcpy(&test_ram[KBD_PHASE_B], kbd_guest_code_b, sizeof(kbd_guest_code_b));
    memcpy(&test_ram[KBD_PHASE_C], kbd_guest_code_c, sizeof(kbd_guest_code_c));

    /* What a freshly initialised BDA says. Zero here means the first key is
       written over the IVT and INT 16h compares head==tail forever. */
    kbd_r[8] = kbd_bda_r16(0x1A);
    kbd_r[9] = kbd_bda_r16(0x1C);

    /* Phase A: nothing buffered. */
    kbd_test_reset_cpu(KBD_CODE_BASE);
    kbd_r[19] = 0xC0DE0003;   /* progress marker: a hang must say WHERE */
    kbd_r[16] = kbd_test_run_to_halt();

    /* Inject a key exactly as INT 09h does: a scancode on the controller,
       then the BIOS keyboard interrupt handler. 0x1C is Enter. */
    x86_kbd_scancode(0x1C);
    x86_kbd_latch_next();
    kbd_r[10] = (uint32_t)x86_bios_kbd_irq();
    kbd_r[11] = kbd_bda_r16(0x1A);
    kbd_r[12] = kbd_bda_r16(0x1C);
    /* The word the producer left in the ring, read straight out of guest
       memory at the offset the head points to -- head is an offset within
       segment 0x40, not an index. */
    kbd_r[13] = (uint16_t)(test_ram[0x400 + kbd_r[11]] |
                           (test_ram[0x401 + kbd_r[11]] << 8));
    /* Drain the break code the controller still holds, so it cannot leak into
       a later phase. */
    x86_kbd_scancode(0x9C);
    x86_kbd_latch_next();
    x86_bios_kbd_irq();

    /* Phase B: peek, peek again, read, peek empty. */
    kbd_test_reset_cpu(KBD_PHASE_B);
    kbd_r[19] = 0xC0DE0004;
    kbd_r[17] = kbd_test_run_to_halt();

    /* Phase C: walk head and tail to the LAST entry of the ring so the push
       and the pop each have to wrap back to 0x1E. */
    kbd_bda_w16(0x1A, 0x3C);
    kbd_bda_w16(0x1C, 0x3C);
    x86_kbd_scancode(0x39);          /* Space */
    x86_kbd_latch_next();
    x86_bios_kbd_irq();
    kbd_r[14] = kbd_bda_r16(0x1C);   /* tail must have wrapped to 0x1E */
    kbd_r[15] = (uint16_t)(test_ram[0x400 + 0x3C] |
                           (test_ram[0x401 + 0x3C] << 8));
    x86_kbd_scancode(0xB9);
    x86_kbd_latch_next();
    x86_bios_kbd_irq();
    kbd_test_reset_cpu(KBD_PHASE_C);
    kbd_r[19] = 0xC0DE0005;
    kbd_r[18] = kbd_test_run_to_halt();
    kbd_r[19] = kbd_bda_r16(0x1A);   /* head must have wrapped to 0x1E */

    /* The seven words the guest stored. */
    for (int i = 0; i < 8; i++)
        kbd_r[i] = (uint16_t)(test_ram[KBD_RES_BASE + i * 2] |
                              (test_ram[KBD_RES_BASE + i * 2 + 1] << 8));
}


/* --------------------------------------------------------------------------
 * On-screen keyboard.
 *
 * Driven exactly as src/main.c drives it: a button BITMASK per frame, then the
 * BIOS keyboard interrupt for every code the controller holds -- so this covers
 * the OSK, x86_kbd_scancode(), the 8042 queue and INT 09h's shift decode in one
 * chain. Nothing is asserted against the OSK's own state; the answers come out
 * of the guest's BDA ring, which is where a program looks.
 */
static void osk_drain_irqs(void)
{
    /* Bounded: a controller that never empties must fail, not hang. */
    for (int guard = 0; guard < 32 && x86_kbd_pending(); guard++) {
        x86_kbd_latch_next();
        x86_bios_kbd_irq();
    }
}

static uint16_t osk_ring_pop(void)
{
    uint16_t head = kbd_bda_r16(0x1A);
    if (head == kbd_bda_r16(0x1C))
        return 0xFFFF;                  /* empty */
    uint16_t w = (uint16_t)(test_ram[0x400 + head] |
                            (test_ram[0x401 + head] << 8));
    head = (uint16_t)(head + 2);
    if (head >= 0x3E)
        head = 0x1E;
    kbd_bda_w16(0x1A, head);
    return w;
}

/* One frame of buttons, then whatever the controller produced. */
static uint16_t osk_frame(uint32_t buttons)
{
    x86_osk_input(buttons);
    osk_drain_irqs();
    return osk_ring_pop();
}

/* Paint at host time `ms`: bit 0 = ink in the top band, bit 1 = in the bottom one. */
static uint32_t osk_bands(uint32_t ms)
{
    uint32_t r = 0;
    x86_osk_set_now_ms(ms);
    x86_video_render(cga_test_out, 320);
    x86_osk_draw(cga_test_out, 320);
    for (unsigned i = 0; i < 20u * 320u; i++) {
        r |= cga_test_out[i] ? 1u : 0u;
        r |= cga_test_out[220u * 320u + i] ? 2u : 0u;
    }
    return r;
}

static void osk_test_run(void)
{
    static const uint8_t hle_vectors[] = {
        0x08, 0x09, 0x10, 0x16, 0x1A, 0x20, 0x21,
    };
    x86_video_init(cga_test_vram, cga_test_palette);
    x86_video_set_aperture(vga_test_aperture, vga_test_pal);
    x86_bios_init();
    x86_hle_install(hle_vectors, sizeof(hle_vectors));
    x86_osk_reset();

    /* The layout's own arithmetic. draw_glyph() clips silently, so an
       over-long row loses its OFF key with no fault to notice. */
    osk_r[0] = x86_osk_row_px_max;
    osk_r[1] = x86_osk_row_overflow;

    /* GAME opens it. The press is consumed by the transition -- the frame the
       OSK opens on emits nothing. */
    osk_r[2] = (uint32_t)x86_osk_visible();      /* expect 0 */
    x86_osk_cycle();
    osk_r[3] = (uint32_t)x86_osk_visible();      /* expect 1 */

    /* The cursor opens on the home row, on 'a'. A presses it. Two frames: the
       release of the buttons has to be seen or the next press is not an edge. */
    (void)osk_frame(0);
    osk_r[4] = osk_frame(X86_OSK_A);             /* expect 0x1E1E ('a')      */
    (void)osk_frame(0);

    /* RIGHT then A is 's' -- navigation, not just the first cell. */
    (void)osk_frame(X86_OSK_RIGHT);
    (void)osk_frame(0);
    osk_r[5] = osk_frame(X86_OSK_A);             /* expect 0x1F73 ('s')      */
    (void)osk_frame(0);

    /* B is Backspace wherever the cursor is. */
    osk_r[6] = osk_frame(X86_OSK_B);             /* expect 0x0E08            */
    (void)osk_frame(0);

    /* TIME latches a sticky Shift; two UPs walk to the cap nearest in x on
       each row: 's' (x 40..51) -> 'w' -> '2'. Shift+2 is '@': the BDA must
       show the shifted ASCII, which is only possible if a real Left Shift make
       reached INT 09h ahead of the key -- and the nearest-cap row step is
       what lands on '2' and not '1' or '3'. */
    (void)osk_frame(X86_OSK_TIME);
    (void)osk_frame(0);
    (void)osk_frame(X86_OSK_UP);
    (void)osk_frame(0);
    (void)osk_frame(X86_OSK_UP);
    (void)osk_frame(0);
    osk_r[7] = osk_frame(X86_OSK_A);             /* expect 0x0340 ('@')      */
    (void)osk_frame(0);                          /* the break waits for this */
    osk_r[8] = (uint32_t)test_ram[0x400 + 0x17]; /* BDA shift flags: 0 again */

    /* The ':' cap (same layout as the XTulator core's keyboard): Shift+';' in
       ONE press, with no sticky Shift latched first. From '2' two DOWNs land on
       'S' again ('2' -> 'W' -> 'S'), and ':' is nine caps to its right
       (D F G H J K L ; :). The BDA must show ':' on scancode 0x27 -- a ';' there
       means the cap sent its scancode without the Shift make -- and the shift
       flags must be clear again afterwards. */
    {
        int i;
        (void)osk_frame(X86_OSK_DOWN);
        (void)osk_frame(0);
        (void)osk_frame(X86_OSK_DOWN);
        (void)osk_frame(0);
        for (i = 0; i < 9; i++) {
            (void)osk_frame(X86_OSK_RIGHT);
            (void)osk_frame(0);
        }
        osk_r[20] = osk_frame(X86_OSK_A);        /* expect 0x273A (':')      */
        (void)osk_frame(0);
        osk_r[21] = (uint32_t)test_ram[0x400 + 0x17];   /* 0 again          */
    }

    /* Shift's three states, from TIME (the Shf cap shares the code): one press
       latches it for the next key, a second LOCKS it (caps lock: every key
       shifted until a third press), a third lets go. From ':' one LEFT is ';',
       which shows the Shift as ':' -- so ':' twice while locked, ';' after. */
    {
        int i;
        (void)osk_frame(X86_OSK_LEFT);
        (void)osk_frame(0);
        (void)osk_frame(X86_OSK_TIME);
        (void)osk_frame(0);
        (void)osk_frame(X86_OSK_TIME);
        (void)osk_frame(0);
        osk_r[22] = osk_frame(X86_OSK_A);        /* expect 0x273A (':')      */
        (void)osk_frame(0);
        osk_r[23] = osk_frame(X86_OSK_A);        /* expect 0x273A, still on  */
        (void)osk_frame(0);
        (void)osk_frame(X86_OSK_TIME);
        (void)osk_frame(0);
        osk_r[24] = osk_frame(X86_OSK_A);        /* expect 0x273B (';')      */
        (void)osk_frame(0);
        osk_r[25] = (uint32_t)test_ram[0x400 + 0x17];   /* 0 again          */

        /* The A: cap opens the disk menu (mode 3) -- empty here, the harness
           has no frontend list -- and B goes back to the keyboard without
           sending a Backspace. ';' -> A: is eight caps right. */
        for (i = 0; i < 8; i++) {
            (void)osk_frame(X86_OSK_RIGHT);
            (void)osk_frame(0);
        }
        (void)osk_frame(X86_OSK_A);
        osk_r[26] = x86_osk_mode;                /* expect 3 (disk menu)     */
        (void)osk_frame(0);
        osk_r[27] = (uint32_t)((osk_frame(X86_OSK_B) == 0xFFFF) << 8 | x86_osk_mode);
                                                 /* expect 0x101: kbd, no key */
        (void)osk_frame(0);
    }

    /* Drawing must not touch the guest's framebuffer, in either mode, and must
       put ink in the bars. Rendered into the harness's own output buffer. */
    memset(cga_test_out, 0, 320 * 240);
    {
        uint32_t vram_before = 0, vram_after = 0;
        for (unsigned i = 0; i < X86_VRAM_BYTES; i += 64)
            vram_before += cga_test_vram[i];
        x86_video_render(cga_test_out, 320);
        x86_osk_draw(cga_test_out, 320);
        for (unsigned i = 0; i < X86_VRAM_BYTES; i += 64)
            vram_after += cga_test_vram[i];
        osk_r[9] = (vram_before == vram_after) ? 1 : 0;

        uint32_t top = 0, bottom = 0, picture = 0;
        for (unsigned y = 0; y < 20; y++)
            for (unsigned x = 0; x < 320; x++)
                top += cga_test_out[y * 320 + x] ? 1 : 0;
        for (unsigned y = 220; y < 240; y++)
            for (unsigned x = 0; x < 320; x++)
                bottom += cga_test_out[y * 320 + x] ? 1 : 0;
        for (unsigned y = 20; y < 220; y++)
            for (unsigned x = 0; x < 320; x++)
                picture += cga_test_out[y * 320 + x] ? 1 : 0;
        osk_r[10] = top;
        osk_r[11] = bottom;
        osk_r[12] = picture;
    }

    /* GAME again: mouse mode still owns the buttons; a third closes it. */
    x86_osk_cycle();
    osk_r[13] = x86_osk_mode;                    /* expect 2 (mouse)         */
    osk_r[14] = (uint32_t)x86_osk_visible();     /* expect 1                 */
    /* Its help covers the top band for three seconds and the bottom one never;
       closing it says so for two and a half. Four paints, one bit a band. */
    osk_r[30] = osk_bands(0);                    /* expect 1: help up        */
    osk_r[30] |= osk_bands(2999) << 4;           /* expect 1                 */
    osk_r[30] |= osk_bands(3000) << 8;           /* expect 0: gone by itself */
    x86_osk_cycle();
    osk_r[15] = (uint32_t)x86_osk_visible();     /* expect 0                 */
    osk_r[31] = osk_bands(5499);                 /* expect 1: "MOUSE OFF"    */
    osk_r[31] |= osk_bands(5500) << 4;           /* expect 0                 */
    x86_osk_set_now_ms(0);

    /* ---- IRQ 1 arming, which is what decides WHEN a cell press is visible.
     *
     * The grid checks above prove a code reaches the guest's ring; they cannot
     * see the defect that made an OSK keypress take SECONDS, because they call
     * x86_bios_kbd_irq() themselves instead of going through the frame loop's
     * arming rule. That rule is x86_kbd_raise_irq(), and both of its guards
     * were measured failures under gwemu -- see the comment on the definition.
     *
     * The IF=0 case is the one that mattered: the guest is inside its own INT
     * 09h handler, so pulling the instruction boundary in cannot deliver
     * anything and only ends the slice. Doing it once a frame ran the guest at
     * one instruction per frame and the OSK's codes piled up in the queue
     * until the keyboard was closed. */
    while (x86_kbd_pending())
        { x86_kbd_latch_next(); (void)x86_bios_kbd_irq(); }

    cpu_state_dtcm.hard_int_pending = 0;
    cpu_state_dtcm.pit_counter = 0x5A5A;
    cpu_state_dtcm.eflags = 0x0002;              /* IF CLEAR */
    x86_kbd_scancode(0x1E);
    osk_r[16] = (uint32_t)x86_kbd_raise_irq(&cpu_state_dtcm);
    osk_r[17] = cpu_state_dtcm.pit_counter;      /* expect 0x5A5A, untouched */

    /* The one-deep pending slot belongs to whoever got there first. An
       unguarded store here discarded the 18.2 Hz tick every time a key was
       held. */
    cpu_state_dtcm.hard_int_pending = 0x08;
    osk_r[18] = (uint32_t)((x86_kbd_raise_irq(&cpu_state_dtcm) << 8) |
                           cpu_state_dtcm.hard_int_pending);  /* expect 0x08 */

    /* With IF set the boundary CAN deliver, so it is pulled in -- the property
       that makes a keypress land this frame rather than at the end of a slice. */
    cpu_state_dtcm.hard_int_pending = 0;
    /* The controller loads a code when it RAISES, and will not raise again
       until the last one is EOI'd (x86_kbd_raise_irq): give it a fresh code
       and the EOI a handler would have sent. */
    x86_kbd_scancode(0x9E);
    x86_pic_eoi_level(1);
    cpu_state_dtcm.pit_counter = 0x5A5A;
    cpu_state_dtcm.eflags = 0x0202;              /* IF SET */
    osk_r[19] = (uint32_t)((x86_kbd_raise_irq(&cpu_state_dtcm) << 16) |
                           (cpu_state_dtcm.hard_int_pending << 8) |
                           (cpu_state_dtcm.pit_counter == 1u));  /* 0x10901 */

    /* An E0 read again and again inside its own interrupt becomes the byte after
       it (Turbo Out Run); read twice, as a handler and the BIOS do, it does not. */
    while (x86_kbd_pending())
        x86_kbd_latch_next();
    cpu_state_dtcm.hard_int_pending = 0;
    x86_pic_eoi_level(1);
    x86_kbd_scancode(0xE0);
    x86_kbd_scancode(0x48);
    (void)x86_kbd_raise_irq(&cpu_state_dtcm);
    osk_r[28] = x86_port_read(0x60, 1) << 8;
    osk_r[28] |= x86_port_read(0x60, 1);
    osk_r[29] = 0;
    for (unsigned i = 0; i < 64u && x86_port_read(0x60, 1) == 0xE0u; i++)
        osk_r[29]++;
    osk_r[29] = osk_r[29] << 8 | x86_port_read(0x60, 1);
    x86_pic_eoi_level(1);
    cpu_state_dtcm.hard_int_pending = 0;

    while (x86_kbd_pending())
        { x86_kbd_latch_next(); (void)x86_bios_kbd_irq(); }
}

/* --------------------------------------------------------------------------
 * DOS file I/O, from guest code.
 *
 * Every call goes through INT 21h the way a DOS program issues it, so the CF
 * and AX the test reads are the ones the guest's IRET actually delivered --
 * calling x86_dos_int21() from the host would miss the whole flags-on-stack
 * half of the contract, which is where "file not found" lives.
 */
#define DOSF_CODE   0x3000u
#define DOSF_STR    0x4000u
#define DOSF_RES    0x4100u     /* 24 result words                          */
#define DOSF_NAME1  0x4900u     /* FindFirst's name, copied out of the DTA   */
#define DOSF_NAME2  0x4910u     /* FindNext's                                */
#define DOSF_DTA    0x4800u
#define DOSF_BUF    0x5000u     /* whole-file read                           */
#define DOSF_BUF3   0x6100u     /* 16 bytes read after a seek                */

static const uint8_t dosfile_guest_code[] = {
    /* open TEST.INI, AL=0 read-only */
    0xB8, 0x00, 0x3D,  0xBA, 0x00, 0x40,  0xCD, 0x21,
    0x89, 0xC3,                       /* handle -> BX, before FLAGS eats AX */
    0xA3, 0x00, 0x41,  0x9C, 0x58, 0xA3, 0x02, 0x41,
    /* read 0x400 bytes: the file is shorter, so this is the EOF short read */
    0xB4, 0x3F,  0xB9, 0x00, 0x04,  0xBA, 0x00, 0x50,  0xCD, 0x21,
    0xA3, 0x04, 0x41,  0x9C, 0x58, 0xA3, 0x06, 0x41,
    /* read again, now AT eof: 0 bytes and CF CLEAR, not an error */
    0xB4, 0x3F,  0xB9, 0x00, 0x04,  0xBA, 0x00, 0x60,  0xCD, 0x21,
    0xA3, 0x08, 0x41,  0x9C, 0x58, 0xA3, 0x0A, 0x41,
    /* seek to 0x0100 from the start */
    0xB8, 0x00, 0x42,  0xB9, 0x00, 0x00,  0xBA, 0x00, 0x01,  0xCD, 0x21,
    0xA3, 0x0C, 0x41,  0x89, 0x16, 0x0E, 0x41,
    /* 16 bytes from there */
    0xB4, 0x3F,  0xB9, 0x10, 0x00,  0xBA, 0x00, 0x61,  0xCD, 0x21,
    0xA3, 0x10, 0x41,
    /* seek to end: DX:AX is the file size */
    0xB8, 0x02, 0x42,  0xB9, 0x00, 0x00,  0xBA, 0x00, 0x00,  0xCD, 0x21,
    0xA3, 0x12, 0x41,  0x89, 0x16, 0x14, 0x41,
    /* close */
    0xB4, 0x3E,  0xCD, 0x21,  0x9C, 0x58, 0xA3, 0x16, 0x41,
    /* open a file that is not there: CF set, AX = 02 */
    0xB8, 0x00, 0x3D,  0xBA, 0x10, 0x40,  0xCD, 0x21,
    0xA3, 0x18, 0x41,  0x9C, 0x58, 0xA3, 0x1A, 0x41,
    /* AH=43h get attributes */
    0xB8, 0x00, 0x43,  0xBA, 0x00, 0x40,  0xCD, 0x21,
    0x89, 0x0E, 0x1C, 0x41,  0x9C, 0x58, 0xA3, 0x1E, 0x41,
    /* DTA, then FindFirst "*.INI" */
    0xB4, 0x1A,  0xBA, 0x00, 0x48,  0xCD, 0x21,
    0xB8, 0x00, 0x4E,  0xB9, 0x00, 0x00,  0xBA, 0x20, 0x40,  0xCD, 0x21,
    0xA3, 0x20, 0x41,  0x9C, 0x58, 0xA3, 0x22, 0x41,
    0xBE, 0x1E, 0x48,  0xBF, 0x00, 0x49,  0xB9, 0x0D, 0x00, 0xFC, 0xF3, 0xA4,
    /* FindNext */
    0xB4, 0x4F,  0xCD, 0x21,
    0xA3, 0x24, 0x41,  0x9C, 0x58, 0xA3, 0x26, 0x41,
    0xBE, 0x1E, 0x48,  0xBF, 0x10, 0x49,  0xB9, 0x0D, 0x00, 0xFC, 0xF3, 0xA4,
    /* the same file behind a drive letter: "A:TEST.INI" */
    0xB8, 0x00, 0x3D,  0xBA, 0x30, 0x40,  0xCD, 0x21,
    0x89, 0xC3,  0xA3, 0x28, 0x41,  0x9C, 0x58, 0xA3, 0x2A, 0x41,
    0xB4, 0x3E,  0xCD, 0x21,
    /* and in lower case: "test.ini" */
    0xB8, 0x00, 0x3D,  0xBA, 0x40, 0x40,  0xCD, 0x21,
    0x89, 0xC3,  0xA3, 0x2C, 0x41,  0x9C, 0x58, 0xA3, 0x2E, 0x41,
    0xB4, 0x3E,  0xCD, 0x21,
    /*
     * The same FindFirst/FindNext again, with the DTA STRADDLING a 4 KB
     * granule boundary (0x6FE0: the 43-byte result record ends at 0x700B).
     *
     * This is not a corner case dressed up as one. x86_guest_ptr() refuses any
     * span that crosses a granule, dos_find_report() asked it for all 43 bytes
     * at once, and a refusal there was indistinguishable from "no more files"
     * -- so a program whose DTA happens to sit near the end of a page sees an
     * EMPTY DISK. WOLF3D's DTA is at DS:0xFFBA and that is exactly what
     * happened to its findfirst("*.WL1").
     */
    0xB4, 0x1A,  0xBA, 0xE0, 0x6F,  0xCD, 0x21,
    0xB8, 0x00, 0x4E,  0xB9, 0x00, 0x00,  0xBA, 0x20, 0x40,  0xCD, 0x21,
    0xA3, 0x30, 0x41,  0x9C, 0x58, 0xA3, 0x32, 0x41,
    0xBE, 0xFE, 0x6F,  0xBF, 0x20, 0x49,  0xB9, 0x0D, 0x00, 0xFC, 0xF3, 0xA4,
    0xB4, 0x4F,  0xCD, 0x21,
    0xA3, 0x34, 0x41,  0x9C, 0x58, 0xA3, 0x36, 0x41,
    0xBE, 0xFE, 0x6F,  0xBF, 0x30, 0x49,  0xB9, 0x0D, 0x00, 0xFC, 0xF3, 0xA4,
    /*
     * AH=42h on handle 0 -- a CHARACTER DEVICE, not a file. DOS succeeds with
     * DX:AX = 0; it does not report "invalid handle". 3Eh/3Fh/40h/44h all
     * route through dos_handle_device() and 42h did not, so a seek on stdin
     * failed, and a program that treats that as retryable never leaves the
     * retry. WOLF3D issued 81 in a row.
     */
    0xB8, 0x00, 0x42,  0xBB, 0x00, 0x00,  0xB9, 0x00, 0x00,  0xBA, 0x00, 0xFC,
    0xCD, 0x21,
    0xA3, 0x38, 0x41,  0x89, 0x16, 0x3A, 0x41,  0x9C, 0x58, 0xA3, 0x3C, 0x41,
    /* Open "NUL": a DEVICE handle comes back in AX (0xF2). A stray `if` left
       by a removed counter once skipped that store for every device but EMS,
       so the guest got its own AX=3D00h back as a "handle". */
    0xB8, 0x00, 0x3D,  0xBA, 0x50, 0x40,  0xCD, 0x21,
    0xA3, 0x3E, 0x41,  0x9C, 0x58, 0xA3, 0x40, 0x41,
    /* Open "COMSPR.INI": a FILE whose stem merely STARTS like a device. The
       device test read four characters, saw "COMS", matched COMx and handed
       Pool of Radiance the NUL device for its sprite file. Not on the disk,
       so DOS must answer CF=1 AX=2, not the device handle 0xF2. */
    0xB8, 0x00, 0x3D,  0xBA, 0x60, 0x40,  0xCD, 0x21,
    0xA3, 0x42, 0x41,  0x9C, 0x58, 0xA3, 0x44, 0x41,
    /* FCB FindFirst/FindNext (AH=11h/12h) on "????????INI": two matches
       (TEST.INI, DATA.INI) then AL=FFh; then FindFirst "NOPE    INI", FFh.
       Unanswered, AL came back 01 -- neither "found" nor "none" -- and
       MicroProse's loader (Civilization, Railroad Tycoon) ran into it. One AL
       per byte at 0x414C..0x414F. */
    0xB4, 0x11,  0xBA, 0x70, 0x40,  0xCD, 0x21,  0xA2, 0x4C, 0x41,
    0xB4, 0x12,  0xBA, 0x70, 0x40,  0xCD, 0x21,  0xA2, 0x4D, 0x41,
    0xB4, 0x12,  0xBA, 0x70, 0x40,  0xCD, 0x21,  0xA2, 0x4E, 0x41,
    0xB4, 0x11,  0xBA, 0x90, 0x40,  0xCD, 0x21,  0xA2, 0x4F, 0x41,
    0xF4,                                                       /* HLT */
};

static FATFS dosfile_fs;

/* THE GUEST RUNS FROM A FOLDER, as on the console. The image a test wrote
   into dosfile_img is the SD CARD (tests/hostio_card.c, lib/FatFs mounted on
   it), and its root is the title's folder: the guest's C:, served by the
   core's own x86_hostfs.c through dsk_f_mount (Makefile: the code under test
   has its f_* renamed dsk_f_*, as in the core). */
extern FRESULT dsk_f_mount(FATFS *fs, const TCHAR *path, BYTE opt);
extern void x86_hostfs_set_root(const char *r);
extern void x86_hostfs_set_a(const char *d);
extern uint8_t x86_dos_cur_drive;
extern void *(*x86_io_alloc)(uint32_t bytes);
extern void *hostio_card_alloc(uint32_t bytes);
static FATFS dos_vol;

static FRESULT card_mount(void)
{
    FRESULT r = f_mount(&dosfile_fs, "", 1);
    if (r != FR_OK)
        return r;
    if (!x86_io_alloc)
        x86_io_alloc = hostio_card_alloc;
    x86_hostfs_set_root("");
    x86_hostfs_set_a("");
    x86_dos_cur_drive = 2;
    return dsk_f_mount(&dos_vol, "", 1);
}

/* --------------------------------------------------------------------------
 * AH=52h (list of lists) and AH=29h (parse filename into FCB), from GUEST code.
 *
 * Both are pointer-producing calls, and that is why the guest has to drive
 * them. AH=52h's answer is a FAR POINTER in ES:BX and the only thing that
 * proves it is a real one is dereferencing it -- so the guest reads the first
 * MCB segment out of ES:BX-2 and then WALKS THE CHAIN from it, with DS pointed
 * at each header in turn. The host walks the same chain independently and the
 * two must agree; a host-side call to x86_dos_int21() would never touch ES at
 * all. AH=29h's answer is half in AL and half in an ADVANCED SI, and a caller
 * that parses argument after argument off one line depends entirely on the
 * second half, so every case records both.
 */
#define DOSS_CODE   0x3000u
#define DOSS_STR    0x4000u     /* the command lines, planted by the host  */
#define DOSS_RES    0x4100u     /* 7 words from AH=52h, then 9 parse pairs */
#define DOSS_PRES   0x4110u     /* per-case (AL word, SI word)             */
#define DOSS_FCB    0x4200u     /* eight 16-byte FCBs                      */
#define DOSS_SPLIT  0x4FF8u     /* a ninth, STRADDLING the 4 KB granule    */
#define DOSS_SYS    0x4400u     /* the whole SysVars block, copied by guest */
#define DOSS_SYS_BYTES 0x70u
#define DOSS_CASES  9u

/* One AH=29h case: DS:SI = string, ES:DI = FCB, AL = parse control. */
#define DOSS_PARSE(str, fcb, al, res)                                     \
    0xBE, (uint8_t)(str), (uint8_t)((str) >> 8),        /* mov si,str  */ \
    0xBF, (uint8_t)(fcb), (uint8_t)((fcb) >> 8),        /* mov di,fcb  */ \
    0xB8, (al), 0x29,                                   /* mov ax,29xx */ \
    0xCD, 0x21,                                         /* int 21h     */ \
    0xA2, (uint8_t)(res), (uint8_t)((res) >> 8),        /* mov [res],al */ \
    0x89, 0x36, (uint8_t)((res) + 2), (uint8_t)(((res) + 2) >> 8)

static const uint8_t dossys_guest_code[] = {
    /* ---- AH=52h. Record BX, ES and the returned FLAGS. ---- */
    0xB8, 0x00, 0x52,                       /* mov ax,5200h            */
    0xCD, 0x21,                             /* int 21h                 */
    0x9C, 0x58, 0xA3, 0x04, 0x41,           /* pushf/pop ax/mov [4104],ax */
    0x89, 0x1E, 0x00, 0x41,                 /* mov [4100h],bx          */
    0x8C, 0xC0,  0xA3, 0x02, 0x41,          /* mov ax,es/mov [4102],ax */

    /*
     * Copy the whole block, ES:BX-0x22 for 0x70 bytes, down to DS:4400 so the
     * HOST can check every field against the reference layout. MOVSB's
     * destination is ES:DI and cannot be overridden, so DS and ES are swapped
     * for the copy rather than an override being used on the source.
     */
    0x8C, 0xC0,                             /* mov ax,es  (SysVars seg) */
    0x31, 0xD2,                             /* xor dx,dx               */
    0x8E, 0xC2,                             /* mov es,dx  (ES = 0)     */
    0x8E, 0xD8,                             /* mov ds,ax  (DS = SysVars) */
    0x89, 0xDE,                             /* mov si,bx               */
    0x81, 0xEE, 0x22, 0x00,                 /* sub si,22h              */
    0xBF, 0x00, 0x44,                       /* mov di,4400h            */
    0xB9, 0x70, 0x00,                       /* mov cx,70h              */
    0xFC,  0xF3, 0xA4,                      /* cld / rep movsb         */
    0x31, 0xC0,  0x8E, 0xD8,                /* xor ax,ax / mov ds,ax   */

    /* ---- Walk the MCB chain from the copied firstMCB word (block +0x20). */
    0xA1, 0x20, 0x44,                       /* mov ax,[4420h]          */
    0xA3, 0x06, 0x41,                       /* mov [4106h],ax          */
    0x89, 0xC5,                             /* mov bp,ax   (cursor)    */
    0x31, 0xC9,                             /* xor cx,cx   (count)     */
    0x31, 0xFF,                             /* xor di,di   (last type) */
    /* .walk: */
    0x8E, 0xDD,                             /* mov ds,bp               */
    0x31, 0xF6,                             /* xor si,si               */
    0x8A, 0x04,                             /* mov al,[si]   type      */
    0x8B, 0x54, 0x03,                       /* mov dx,[si+3] size      */
    0x41,                                   /* inc cx                  */
    0xB4, 0x00,  0x89, 0xC7,                /* mov ah,0 / mov di,ax    */
    0x3C, 0x5A,  0x74, 0x0C,                /* cmp al,'Z' / je .done   */
    0x3C, 0x4D,  0x75, 0x08,                /* cmp al,'M' / jne .done  */
    0x01, 0xD5,  0x45,                      /* add bp,dx / inc bp      */
    0x83, 0xF9, 0x40,  0x72, 0xE2,          /* cmp cx,64 / jb .walk    */
    /* .done: */
    0x31, 0xC0,  0x8E, 0xD8,                /* xor ax,ax / mov ds,ax   */
    0x89, 0x0E, 0x08, 0x41,                 /* mov [4108h],cx  blocks  */
    0x89, 0x2E, 0x0A, 0x41,                 /* mov [410Ah],bp  last seg */
    0x89, 0x3E, 0x0C, 0x41,                 /* mov [410Ch],di  last type */

    /* ---- AH=29h. Nine cases; the strings are at DOSS_STR, planted by the
     *      host, and every expected answer is computed there too.
     *
     *  0  "TEST.INI"          plain
     *  1  "*.TXT"             star expansion, AL=1
     *  2  "B:FOO.BAR baz"     drive letter, and a space terminates
     *  3  " ;X.Y"   AL=01     bit 0 scans ONE leading separator off
     *  4  " ;X.Y"   AL=00     ... and without it the ';' stops the parse dead
     *  5  "1:FOO.TXT"         a non-alphabetic drive: AL=0FFh
     *  6  "VERYLONGNAME.EXT"  the deliberate over-long-name behaviour
     *  7  ";"       AL=0Eh    every "leave the field" bit, over a filled FCB
     *  8  "TEST.INI"          the same as case 0 with the FCB STRADDLING 4 KB
     */
    DOSS_PARSE(0x4000, 0x4200, 0x00, 0x4110),
    DOSS_PARSE(0x4010, 0x4210, 0x00, 0x4114),
    DOSS_PARSE(0x4020, 0x4220, 0x00, 0x4118),
    DOSS_PARSE(0x4030, 0x4230, 0x01, 0x411C),
    DOSS_PARSE(0x4030, 0x4240, 0x00, 0x4120),
    DOSS_PARSE(0x4040, 0x4250, 0x00, 0x4124),
    DOSS_PARSE(0x4050, 0x4260, 0x00, 0x4128),
    DOSS_PARSE(0x4070, 0x4270, 0x0E, 0x412C),
    DOSS_PARSE(0x4000, 0x4FF8, 0x00, 0x4130),

    0xF4,                                                       /* HLT */
};

volatile uint32_t run_dossys_flag = 0;
volatile uint32_t dossys_r[8];

static void dossys_test_run(void)
{
    static const uint8_t hle_vectors[] = { 0x20, 0x21 };

    for (int i = 0; i < 8; i++)
        dossys_r[i] = 0;
    memset(&test_ram[DOSS_STR], 0, 0x100);
    memset(&test_ram[DOSS_RES], 0, 0x100);
    memset(&test_ram[DOSS_FCB], 0, 0x100);
    memset(&test_ram[DOSS_SYS], 0, DOSS_SYS_BYTES);
    memset(&test_ram[DOSS_SPLIT], 0, 16);

    x86_hle_install(hle_vectors, sizeof(hle_vectors));
    x86_dos_arena_init();

    /* Two allocations, so the chain the guest walks has more than one link and
       "walked to the end" is a real claim rather than a single 'Z' header. */
    uint16_t largest = 0;
    dossys_r[2] = dos_test_alloc(0x100, &largest);
    dossys_r[3] = dos_test_alloc(0x200, &largest);

    memcpy(&test_ram[DOSS_STR + 0x00], "TEST.INI", 9);
    memcpy(&test_ram[DOSS_STR + 0x10], "*.TXT", 6);
    memcpy(&test_ram[DOSS_STR + 0x20], "B:FOO.BAR baz", 14);
    memcpy(&test_ram[DOSS_STR + 0x30], " ;X.Y", 6);
    memcpy(&test_ram[DOSS_STR + 0x40], "1:FOO.TXT", 10);
    memcpy(&test_ram[DOSS_STR + 0x50], "VERYLONGNAME.EXT", 17);
    memcpy(&test_ram[DOSS_STR + 0x70], ";", 2);

    /* Case 7's FCB is pre-filled: with AL=0Eh nothing in the first twelve
       bytes may change, and the two words after them must be zeroed anyway. */
    memset(&test_ram[DOSS_FCB + 7 * 16], 0x5A, 16);

    memcpy(&test_ram[DOSS_CODE], dossys_guest_code, sizeof(dossys_guest_code));

    uint32_t sv0 = x86_dos_sysvars_calls, p0 = x86_dos_parse_calls;
    kbd_test_reset_cpu(DOSS_CODE);
    dossys_r[0] = kbd_test_run_to_halt();
    dossys_r[1] = X86_DOS_ARENA_SEG;        /* what -2 has to come back as */
    dossys_r[4] = x86_dos_sysvars_calls - sv0;
    dossys_r[5] = x86_dos_parse_calls - p0;
    dossys_r[6] = x86_xms_total_kb;
    dossys_r[7] = (uint32_t)sizeof(dossys_guest_code);
}

/* ---------------------------------------------------------------------- *
 * NOR cold-page backing, driven by GUEST code.
 *
 * The "NOR" here is the extflash window at 0x90000000 itself, written with
 * plain stores. Under gwemu that region is real backing memory, which is
 * exactly what makes this a tier-1 test: no flash programming, no OCTOSPI, no
 * SD card and no firmware -- but the ADDRESS is genuine, so bit 31 is set and
 * the interpreter's fold check traps for the real reason it will on silicon.
 * A buffer in .bss would have bit 31 CLEAR and would never trap at all, so it
 * would test nothing.
 *
 * The guest program is what exercises it. Reading the counters after a host-C
 * memcpy would only prove that C works; a read served out of NOR and a write
 * that pulls a page back into AXI are properties of the trap stubs, and only
 * executing guest instructions can show them.
 * ---------------------------------------------------------------------- */
#define NOR_TEST_PAGES  8u
#define NOR_TEST_BYTES  (NOR_TEST_PAGES * 4096u)
#define NOR_TEST_FIRST  200u                       /* guest page, clear of test_ram */
#define NOR_TEST_SEG    (NOR_TEST_FIRST * 4096u / 16u)   /* 0xC800 */
#define NOR_FAKE_BASE   ((uint8_t *)0x90000000u)

/* A window for the NOR-TIER EVICTION arm (section 4 below). Distinct from the
   COW window above: that one is x86_nor.c's, this one is the pager's, and
   sharing them would make a failure ambiguous between two mechanisms. */
#define NORPG_FIRST     (0xC0000u >> 12)
#define NORPG_PAGES     4u
#define NORPG_MEM_OFF   (700u * 1024u)

/* HARNESS-ONLY: a RAM stand-in for the NOR part, 32 KB. It belongs in
   .test_bss (RAM_UC, the firmware's framebuffer pool, which the bare-metal
   harness never uses) for the same reason the video test's buffers do — it is
   the HOST's scratch, not guest memory, and leaving it in RAM_EMU spends space
   the pager's frames are measured against. RAM_EMU overflowed by 176 bytes
   when a session's work landed together; this is where the slack lives. */
static uint8_t nor_test_ram[NOR_TEST_BYTES]
    __attribute__((aligned(4096), section(".test_bss")));

static uint8_t nor_pattern_byte(uint32_t off)
{
    return (uint8_t)(off * 7u + (off >> 8) * 31u + 1u);   /* never 0, never uniform */
}

/* ---------------------------------------------------------------------- *
 * The WATCHDOG HEARTBEAT across x86_nor_attach()'s readback.
 *
 * Separate arm, separate flag, separate buffer, and deliberately NOT built on
 * NOR_FAKE_BASE. nor_test_run() below cannot run in this firmware at all: it
 * opens by storing to 0x90000000, nothing here configures OCTOSPI
 * memory-mapped mode, and the store takes a precise bus fault (BFAR
 * 0x90000000) into the spin in Fault_Handler_C -- which is why test_nor.py
 * reports "target never ran" rather than a failure. That is a pre-existing
 * defect in the harness's premise, and hanging a NEW check off it would make
 * the new check untestable for an unrelated reason.
 *
 * What this arm needs is not the TRAP behaviour but the READBACK LOOP, and
 * that runs against any pointer. So "NOR" here is an ordinary aligned .bss
 * buffer: bit 31 is clear, nothing traps, and the loop that has to kick the
 * watchdog once per page is exercised exactly as it is on silicon.
 *
 * The property under test: on silicon this loop is 160 memcmps of 4 KB each
 * out of memory-mapped OCTOSPI, it is the one stretch of the snapshot that
 * neither the flash driver nor the SD driver kicks the watchdog inside of
 * (gw_flash.c's OSPI_Program kicks per 256-byte page and says why: the ~472 ms
 * WWDG window), and the frame loop is not running because the snapshot is a
 * menu callback. A hook that is silently never called is the failure that
 * matters, so the COUNT is what is asserted.
 * ---------------------------------------------------------------------- */
/* NO NEW .bss. RAM_EMU in this harness has under 4 KB of headroom -- a pair of
   fresh 32 KB buffers overflows the region by 61,616 bytes and the link fails.
   nor_test_ram is already allocated, already 4096-aligned, and is 8 pages; it
   is split down the middle to play both sides here. 16384 is a multiple of
   4096, so the "NOR" half is aligned too, which x86_nor_attach() checks. */
#define NORWD_PAGES  4u
#define NORWD_BYTES  (NORWD_PAGES * 4096u)
#define NORWD_FIRST  220u              /* guest page, clear of the other arms */

#define norwd_ram  (nor_test_ram)
#define norwd_nor  (nor_test_ram + NORWD_BYTES)

static uint32_t norwd_hook_calls;
static void norwd_hook(void) { norwd_hook_calls++; }

static void norwd_test_run(void)
{
    for (uint32_t i = 0; i < 12; i++)
        norwd_r[i] = 0;

    for (uint32_t i = 0; i < NORWD_BYTES; i++)
        norwd_ram[i] = nor_pattern_byte(i);
    memcpy(norwd_nor, norwd_ram, NORWD_BYTES);

    for (uint32_t i = 0; i < NORWD_PAGES; i++) {
        guest_page_table[NORWD_FIRST + i] =
            FOLD_K((uint32_t)norwd_ram + i * 4096u, NORWD_FIRST + i);
    }

    /* 1. A REFUSED attach must still have kicked for every page it read.
     * The refusal path is the SLOW one -- it walks the whole readback before
     * it can know the bytes disagree -- so a heartbeat that only ran on
     * success would leave the longest stretch uncovered. Corrupt the LAST
     * page so the mismatch is found as late as possible. */
    norwd_hook_calls = 0;
    x86_nor_heartbeat = norwd_hook;
    norwd_nor[NORWD_BYTES - 1] ^= 0xFFu;
    norwd_r[0] = (uint32_t)x86_nor_attach(norwd_nor, NORWD_BYTES,
                                          norwd_ram, NORWD_BYTES, NORWD_FIRST);
    norwd_r[1] = x86_nor_attach_err;        /* 7 = readback disagreed */
    norwd_r[2] = x86_nor_heartbeats;        /* must be NORWD_PAGES */
    norwd_r[3] = norwd_hook_calls;          /* the hook really ran */
    norwd_r[4] = x86_nor_attached;          /* 0: nothing moved */

    /* 2. And on the ACCEPTED path, once per page, with the hook installed. */
    norwd_nor[NORWD_BYTES - 1] ^= 0xFFu;    /* put it back */
    norwd_hook_calls = 0;
    norwd_r[5] = (uint32_t)x86_nor_attach(norwd_nor, NORWD_BYTES,
                                          norwd_ram, NORWD_BYTES, NORWD_FIRST);
    norwd_r[6] = x86_nor_heartbeats;
    norwd_r[7] = norwd_hook_calls;
    norwd_r[8] = x86_nor_attached;

    /* 3. A NULL hook is the tier-1 default and must be a no-op, not a branch
     * to zero -- the exact shape that has cost this project days elsewhere
     * (retro-go's unguarded repaint callback, docs/04). The counter still
     * advances, which is what lets coverage be asserted with no hook at all. */
    x86_nor_heartbeat = NULL;
    x86_nor_attached = 0;                   /* allow one more attach */
    norwd_hook_calls = 0;
    norwd_r[9]  = (uint32_t)x86_nor_attach(norwd_nor, NORWD_BYTES,
                                           norwd_ram, NORWD_BYTES, NORWD_FIRST);
    norwd_r[10] = x86_nor_heartbeats;       /* still counted */
    norwd_r[11] = norwd_hook_calls;         /* 0: no hook installed */

    /* Leave nothing attached: later arms share the fold table. */
    x86_nor_attached = 0;
}

/*
 * OCTOSPI1 MEMORY-MAPPED, for gwemu. The extflash window at 0x90000000 answers
 * only while OCTOSPI1.CR has EN set and FMODE = 11 -- RM0455 24.4.17, and the
 * gwemu this tree is tested on (gnw-h7b0 3bfce5f) models it: anything else is
 * an AXI slave error, i.e. the precise bus fault at BFAR 0x90000000 that
 * test_game and test_nor both died on. Older gwemu treated the window as plain
 * RAM, which is the only reason those tests ever passed.
 *
 * This is NOT the silicon setup (no RCC clock, no command phase, no prescaler:
 * retro-go's gw_flash.c does that). On silicon the CR store lands on an
 * unclocked peripheral and changes nothing, so the window stays exactly as
 * unusable as before -- these two arms remain tier-1 only, as documented.
 */
static void ospi_memmap_for_gwemu(void)
{
    volatile uint32_t *cr = (volatile uint32_t *)0x52005000u;   /* OCTOSPI1_CR */
    *cr = (*cr & ~(3u << 28)) | (3u << 28) | 1u;                 /* FMODE=11, EN */
    __asm volatile ("dsb\n isb" ::: "memory");
}

static void nor_test_run(void)
{
    for (uint32_t i = 0; i < 24; i++)
        nor_r[i] = 0;

    for (uint32_t i = 0; i < NOR_TEST_BYTES; i++)
        nor_test_ram[i] = nor_pattern_byte(i);

    for (uint32_t i = 0; i < NOR_TEST_PAGES; i++) {
        guest_page_table[NOR_TEST_FIRST + i] =
            FOLD_K((uint32_t)nor_test_ram + i * 4096u, NOR_TEST_FIRST + i);
    }

    /* ---- 1. A snapshot that does not match must be REFUSED outright.
     * This is the invariant the whole design turns on: a half-applied remap
     * must be impossible, so the fold table is not touched until the bytes in
     * NOR have been read back and verified. Corrupt one byte and the attach
     * has to fail with the guest still running out of AXI. */
    ospi_memmap_for_gwemu();
    memcpy(NOR_FAKE_BASE, nor_test_ram, NOR_TEST_BYTES);
    NOR_FAKE_BASE[0x2345] ^= 0xFF;
    nor_r[0] = (uint32_t)x86_nor_attach(NOR_FAKE_BASE, NOR_TEST_BYTES,
                                        nor_test_ram, NOR_TEST_BYTES,
                                        NOR_TEST_FIRST);
    nor_r[1] = x86_nor_attach_err;
    nor_r[2] = x86_nor_attached;
    nor_r[3] = (guest_page_table[NOR_TEST_FIRST]
                == FOLD_K((uint32_t)nor_test_ram, NOR_TEST_FIRST));

    /* ---- 2. The real thing. */
    NOR_FAKE_BASE[0x2345] ^= 0xFF;
    nor_r[4] = (uint32_t)x86_nor_attach(NOR_FAKE_BASE, NOR_TEST_BYTES,
                                        nor_test_ram, NOR_TEST_BYTES,
                                        NOR_TEST_FIRST);
    nor_r[5] = x86_nor_attached;
    nor_r[6] = x86_nor_pages_total;
    nor_r[7] = x86_nor_pages_nor;
    nor_r[8] = x86_nor_axi_free;

    /* ---- 3. Guest code. 16-bit real mode, CS = 0, DS = the snapshot.
     *
     *   MOV AX, NOR_TEST_SEG      B8 lo hi
     *   MOV DS, AX                8E D8
     *   MOV AL, [3000h]           A0 00 30     read, served out of NOR
     *   MOV [5000h], AL           A2 00 50     write, pulls page 5 into AXI
     *   INC AL                    FE C0
     *   MOV [5001h], AL           A2 01 50     write again, now the fast path
     *   MOV AL, [5000h]           A0 00 50     read back through the fold
     *   HLT                       F4
     *
     * The read-back lands in AL and is checked there. An extra store to park
     * it somewhere would have gone through DS -- i.e. into the snapshot -- and
     * COWed a SECOND page, which is exactly what the first version of this
     * test did and why its counters read 2 instead of 1.
     */
    static const uint8_t prog[] = {
        0xB8, (uint8_t)(NOR_TEST_SEG & 0xFF), (uint8_t)(NOR_TEST_SEG >> 8),
        0x8E, 0xD8,
        0xA0, 0x00, 0x30,
        0xA2, 0x00, 0x50,
        0xFE, 0xC0,
        0xA2, 0x01, 0x50,
        0xA0, 0x00, 0x50,
        0xF4,
    };
    memcpy(test_ram, prog, sizeof(prog));

    memset(&cpu_state_dtcm, 0, sizeof(cpu_state_dtcm));

    cpu_state_dtcm.sp_wrap = X86_SP_WRAP_16;
    for (int i = 0; i < 6; i++)
        cpu_state_dtcm.segs[i].limit = 0xFFFFFFFF;
    cpu_state_dtcm.pit_reload = 0xFFFFFFFF;
    cpu_state_dtcm.pit_counter = 0xFFFFFFFF;
    cpu_state_dtcm.regs[4] = 0x3000;

    uint32_t reads0 = x86_nor_reads;
    x86_cpu_interp_asm();

    nor_r[9]  = cpu_state_dtcm.exit_reason;      /* 6 = HLT, i.e. it finished */
    nor_r[10] = x86_nor_reads - reads0;
    nor_r[11] = x86_nor_writes;
    nor_r[12] = x86_nor_cow_pulls;
    nor_r[13] = x86_nor_cow_failures;
    nor_r[14] = x86_nor_pages_nor;
    nor_r[15] = x86_nor_pages_axi;
    nor_r[16] = x86_nor_axi_free;
    nor_r[17] = x86_nor_unmapped;

    /* What the guest actually moved. The byte at 0x3000 came out of NOR, was
       stored into page 5 and read straight back; AL must hold it. */
    nor_r[18] = nor_pattern_byte(0x3000);
    nor_r[19] = cpu_state_dtcm.regs[0] & 0xFFu;

    /* The COW page took the write; the NOR copy must be UNTOUCHED. If a store
       ever reached NOR this is the only thing that would notice. */
    nor_r[20] = NOR_FAKE_BASE[0x5000];
    nor_r[21] = NOR_FAKE_BASE[0x5001];
    nor_r[22] = nor_pattern_byte(0x5000);

    /* Page 5 is on the fast path now: its fold entry must be an AXI address
       from the COW pool, i.e. bit 31 CLEAR. */
    {
        uint32_t idx = NOR_TEST_FIRST + 5;
        uint32_t host = guest_page_table[idx] + (idx << 12);
        nor_r[23] = (host >> 31) & 1u;
    }

    /*
     * ---- 4. NOR-TIER EVICTION: the compare against the snapshot ------------
     *
     * The other half of x86_nor.c's life. Sections 1-3 cover a page coming OUT
     * of NOR by copy-on-write; this covers a page that was pulled into a pager
     * FRAME and is then evicted -- where the snapshot is the authoritative
     * copy, so the eviction is a memcmp and a page that still matches costs no
     * SD I/O at all. It is the branch of the dirty test that x86_pager.h's
     * "a NOR-tier page is compared against its snapshot" names, and nothing
     * else in the tree exercises it.
     *
     * The pager's own window, not the COW pool: two mechanisms, two pools, and
     * the point here is the pager's.
     */
    x86_pager_reset();
    x86_livemap_clear();
    x86_pager_own(NORPG_FIRST, NORPG_PAGES);
    x86_pager_add_frames(test_ram + NORPG_MEM_OFF, X86_PG_POOL_BYTES(2));
    x86_pager_set_nor(NOR_FAKE_BASE, NORPG_PAGES * 4096u, NORPG_FIRST);
    for (uint32_t i = 0; i < NORPG_PAGES; i++)
        guest_page_table[NORPG_FIRST + i] = FOLD_INVALID;
    {
        uint32_t fn0 = x86_pg_fill_nor, ev0 = x86_pg_evictions;
        uint32_t dc0 = x86_pg_drop_clean, wf0 = x86_pg_wb_file;

        uint32_t h0 = x86_pager_fault(NORPG_FIRST << 12, 0);
        uint32_t h1 = x86_pager_fault((NORPG_FIRST + 1u) << 12, 0);
        nor_r[24] = x86_pg_fill_nor - fn0;              /* 2: both from NOR */
        /* The frame really holds the snapshot's bytes. */
        nor_r[25] = (h0 && memcmp((void *)(uintptr_t)h0, NOR_FAKE_BASE,
                                  4096u) == 0);
        nor_r[26] = (h1 && memcmp((void *)(uintptr_t)h1,
                                  NOR_FAKE_BASE + 4096u, 4096u) == 0);

        /* Neither was written, so the victim still equals its snapshot and
           must be DROPPED. */
        x86_livemap_clear();
        x86_pager_fault((NORPG_FIRST + 2u) << 12, 0);
        nor_r[27] = x86_pg_evictions - ev0;             /* 1 */
        nor_r[28] = x86_pg_drop_clean - dc0;            /* 1 */
        nor_r[29] = x86_pg_wb_file - wf0;               /* 0: no SD I/O */
    }

    /* The negative control: one byte differs from the snapshot, so neither
       page can be dropped -- and with no pagefile wired there is nowhere to
       put it. The fault must be REFUSED, loudly, rather than the page being
       evicted and lost. Same setup, same pressure, one byte changed. */
    x86_pager_reset();
    x86_livemap_clear();
    x86_pager_own(NORPG_FIRST, NORPG_PAGES);
    x86_pager_add_frames(test_ram + NORPG_MEM_OFF, X86_PG_POOL_BYTES(2));
    x86_pager_set_nor(NOR_FAKE_BASE, NORPG_PAGES * 4096u, NORPG_FIRST);
    for (uint32_t i = 0; i < NORPG_PAGES; i++)
        guest_page_table[NORPG_FIRST + i] = FOLD_INVALID;
    {
        uint32_t ev0 = x86_pg_evictions, dc0 = x86_pg_drop_clean;
        uint32_t io0 = x86_pg_io_errors, ex1 = x86_pg_exhausted;
        uint32_t h0 = x86_pager_fault(NORPG_FIRST << 12, 1);
        uint32_t h1 = x86_pager_fault((NORPG_FIRST + 1u) << 12, 1);
        if (h0) *(uint8_t *)(uintptr_t)(h0 + 4095u) ^= 0xFF;
        if (h1) *(uint8_t *)(uintptr_t)(h1 + 4095u) ^= 0xFF;
        x86_livemap_clear();
        nor_r[30] = (x86_pager_fault((NORPG_FIRST + 2u) << 12, 0) == 0);
        nor_r[31] = x86_pg_evictions - ev0;             /* 0: nothing went */
        nor_r[32] = x86_pg_drop_clean - dc0;            /* 0: NOT clean */
        nor_r[33] = x86_pg_io_errors - io0;             /* 0: nothing was lost */
        nor_r[34] = x86_pg_exhausted - ex1;             /* 1: loud instead */
        /* The pages the guest modified are STILL THERE. That is the property
           the whole check exists for -- a MEM_FAULT the guest can see beats a
           page it cannot. */
        nor_r[35] = (h0 && *(uint8_t *)(uintptr_t)(h0 + 4095u)
                     == (uint8_t)~NOR_FAKE_BASE[4095]);
    }

    /* Leave nothing behind for the arms that run after this one. */
    x86_pager_set_nor(NULL, 0, 0);
    for (uint32_t i = 0; i < NORPG_PAGES; i++)
        guest_page_table[NORPG_FIRST + i] = FOLD_INVALID;
    x86_livemap_clear();
    x86_pager_reset();
    nor_r[36] = x86_pg_frames_total;                    /* 0 */
}

/*
 * The A20 gate and the wrap it controls.
 *
 * Two properties are being separated here, and no existing test could see
 * either. First, the wrap must cover exactly the 64 KB above 1 MB that
 * segment:offset can reach -- the old code aliased all 15 MB above 1 MB onto
 * the low megabyte, which is an 8086's address space and means there is no
 * memory above 1 MB at all. Second, the wrap must be CONDITIONAL: while A20 is
 * masked the HMA reads the bottom of memory, and while it is open it does not.
 *
 * The wrap arms are driven by GUEST code through a segment override, because
 * that is the only way an address above 0xFFFF is formed in real mode and it is
 * the path a program that relies on the wrap actually takes. The gate arms go
 * through the PORTS -- all three doors -- for the same reason: a guest opens
 * A20 by talking to hardware, and a host-side call to x86_a20_set() would test
 * the function while leaving the ports, which is where every real failure is,
 * completely uncovered.
 */

/* =========================================================================
 * PROTECTED MODE: the descriptor walk.
 *
 * Every arm below runs GUEST CODE, and that is not decoration. The walk is
 * reached from exactly one place -- L(SET_SREG) in cpu_exec_handlers.S -- and
 * only when a guest instruction loads a segment register with CR0.PE set. A
 * host-side call to x86_pmode_load_seg() would test the function while leaving
 * the path that reaches it, which is where a register-contract violation or a
 * wrong branch target would live, completely uncovered.
 *
 * The guests stay in 16-bit code and switch PE on with MOV CR0. That is the
 * real entry sequence's first half and it is enough to exercise every data
 * segment load: between the MOV CR0 and a far jump, CS keeps its real-mode
 * cache and 16-bit code keeps running, which both references implement
 * deliberately (references/tiny386/i386.c:2251-2255 -- writing CR0 does not
 * touch the segment caches). Far transfers are a later step and are not
 * tested here because they are not built.
 *
 * GUEST MEMORY MAP for these arms (test_ram is identity-mapped from 0):
 *   0x00000  code
 *   0x01000  the LGDT/LIDT six-byte operands
 *   0x02000  GDT, 8 entries, limit 0x3F
 *   0x02800  LDT, 2 entries, limit 0x0F
 *   0x03010  0x77  -- reached in REAL mode through DS=0x0300
 *   0x30010  0x5A  -- reached through GDT selector 0x08 (base 0x30000)
 *   0x32010  0xA5  -- reached through LDT selector 0x0C (base 0x32000)
 * ========================================================================= */
volatile uint32_t run_pmode_flag = 0;
volatile uint32_t pmode_r[192];

#define PM_GDT   0x2000u
#define PM_LDT   0x2800u
#define PM_OPND  0x1000u
#define PM_IDT   0x4000u

/* Build one 8-byte descriptor. `access` is the byte at offset 5 (P/DPL/S/type)
   and `gran` the high nibble of the byte at offset 6 (G/D/AVL) -- both written
   in raw descriptor terms so the table below reads like the manual, not like
   our flags layout. */
static void pm_desc(uint32_t at, uint32_t base, uint32_t limit,
                    uint8_t access, uint8_t gran)
{
    uint8_t *d = test_ram + at;
    d[0] = (uint8_t)(limit & 0xFF);
    d[1] = (uint8_t)((limit >> 8) & 0xFF);
    d[2] = (uint8_t)(base & 0xFF);
    d[3] = (uint8_t)((base >> 8) & 0xFF);
    d[4] = (uint8_t)((base >> 16) & 0xFF);
    d[5] = access;
    d[6] = (uint8_t)(((limit >> 16) & 0x0F) | (gran & 0xF0));
    d[7] = (uint8_t)((base >> 24) & 0xFF);
}

/* Build one 8-byte GATE. `access` is byte 5 (P/DPL/S/type) exactly as for a
   segment descriptor; the rest of the layout is the gate's own -- offset low
   at 0-1, SELECTOR at 2-3, the parameter-count byte at 4, offset high at 6-7.
   Written raw, like pm_desc, so the tables below read like the manual. */
static void pm_gate(uint32_t at, uint16_t sel, uint32_t off, uint8_t access)
{
    uint8_t *d = test_ram + at;
    d[0] = (uint8_t)(off & 0xFF);
    d[1] = (uint8_t)((off >> 8) & 0xFF);
    d[2] = (uint8_t)(sel & 0xFF);
    d[3] = (uint8_t)((sel >> 8) & 0xFF);
    d[4] = 0;
    d[5] = access;
    d[6] = (uint8_t)((off >> 16) & 0xFF);
    d[7] = (uint8_t)((off >> 24) & 0xFF);
}

/* Reset the CPU and run a program placed at guest 0, with the descriptor
   tables sized by `gdt_limit`/`idt_limit`. Returns exit_reason. */
static uint32_t pm_run_lim(const uint8_t *prog, uint32_t len,
                           uint32_t gdt_limit, uint32_t idt_limit)
{
    memcpy(test_ram, prog, len);
    memset(&cpu_state_dtcm, 0, sizeof(cpu_state_dtcm));
    cpu_state_dtcm.sp_wrap = X86_SP_WRAP_16;
    for (int i = 0; i < 6; i++)
        cpu_state_dtcm.segs[i].limit = 0xFFFFu;
    cpu_state_dtcm.pit_reload = 0xFFFFFFFF;
    cpu_state_dtcm.pit_counter = 0xFFFFFFFF;
    /* The GDT is normally installed by the guest's own LGDT, and one arm below
       proves LGDT does that. The rest start with it already in place so a
       failure in a later arm cannot be an LGDT failure wearing a disguise.
       The IDT is here for the same reason -- arm A proves LIDT parses its
       operand, and no interrupt arm should be able to fail for LIDT. */
    cpu_state_dtcm.gdt_base = PM_GDT;
    cpu_state_dtcm.gdt_limit = gdt_limit;
    cpu_state_dtcm.idtr_base = PM_IDT;
    cpu_state_dtcm.idtr_limit = (uint16_t)idt_limit;
    x86_cpu_interp_asm();
    return cpu_state_dtcm.exit_reason;
}

static uint32_t pm_run(const uint8_t *prog, uint32_t len)
{
    return pm_run_lim(prog, len, 0x3F, 0x1FF);
}

/* The interrupt arms need descriptors the walk arms' 0x3F limit cannot hold,
   and they must not disturb it: arms E and M grade that very bound. So they
   run with a larger GDT and put everything new at 0x48 and above, past the
   0x40 entry arm M deliberately leaves outside. */
static uint32_t pm_run_int(const uint8_t *prog, uint32_t len)
{
    return pm_run_lim(prog, len, 0x7F, 0x1FF);
}

/* The three instructions that turn PE on, and the three that turn it off.
     0F 20 C0   MOV EAX,CR0
     0C 01      OR AL,1          (24 FE = AND AL,0FEh to leave)
     0F 22 C0   MOV CR0,EAX                                            */
#define PM_ENTER  0x0F, 0x20, 0xC0,  0x0C, 0x01,  0x0F, 0x22, 0xC0
#define PM_LEAVE  0x0F, 0x20, 0xC0,  0x24, 0xFE,  0x0F, 0x22, 0xC0

static void pmode_test_run(void)
{
    for (uint32_t i = 0; i < 192; i++)
        pmode_r[i] = 0;

    /* Undo whatever the A20 and pager arms left behind: they unmap everything
       above the HMA and hand frames around. These arms need the harness's
       plain identity map back. */
    for (uint32_t i = 0; i < FOLD_ENTRIES; i++)
        guest_page_table[i] = FOLD_INVALID;
    for (uint32_t i = 0; i < sizeof(test_ram) / 4096; i++)
        guest_page_table[i] = FOLD_K((uint32_t)test_ram + i * 4096, i);

    /* ---- the tables ---------------------------------------------------- */
    memset(test_ram + PM_GDT, 0, 0x40);
    memset(test_ram + PM_LDT, 0, 0x10);
    /* 0x08  data RW, base 0x30000, limit 0xFFFF, DPL 0, present, G=0     */
    pm_desc(PM_GDT + 0x08, 0x30000, 0xFFFF, 0x92, 0x00);
    /* 0x10  the SAME but G=1 with a limit FIELD of 0 -- the cached limit
       must come back 0xFFF, which is the whole granularity rule           */
    pm_desc(PM_GDT + 0x10, 0x31000, 0x00000, 0x92, 0x80);
    /* 0x18  data RW, DPL 0, limit 0x100 -- the plain limit, and the target
       of the wrong-DPL arm (loaded with RPL 3)                            */
    pm_desc(PM_GDT + 0x18, 0x00000, 0x00100, 0x92, 0x00);
    /* 0x20  data RW but NOT PRESENT                                       */
    pm_desc(PM_GDT + 0x20, 0x30000, 0xFFFF, 0x12, 0x00);
    /* 0x28  an LDT descriptor: S=0, type 2, present                       */
    pm_desc(PM_GDT + 0x28, PM_LDT, 0x000F, 0x82, 0x00);
    /* 0x30  EXECUTE-ONLY code (type 8): unreadable, so #GP into DS        */
    pm_desc(PM_GDT + 0x30, 0x30000, 0xFFFF, 0x98, 0x00);
    /* 0x38  READ-ONLY data (type 0): not writable, so #GP into SS         */
    pm_desc(PM_GDT + 0x38, 0x30000, 0xFFFF, 0x90, 0x00);
    /* LDT entry 1 -> selector 0x0C (index 1, TI set)                      */
    pm_desc(PM_LDT + 0x08, 0x32000, 0xFFFF, 0x92, 0x00);
    /* 0x40  A PERFECTLY VALID DESCRIPTOR, ONE ENTRY PAST THE LIMIT.
       This is what makes the table-bound check gradeable. With junk or zeros
       up here, removing the bound merely moves the fault to the S-bit check
       and the arm still "passes" -- which is exactly what the first version of
       this test did, and the negative control caught it. */
    pm_desc(PM_GDT + 0x40, 0x33000, 0xFFFF, 0x92, 0x00);

    /* ---- and the descriptors the INTERRUPT arms need ------------------
       All at 0x48 and above, so the walk arms' GDT limit of 0x3F -- which
       arms E and M grade -- is untouched and the 0x40 entry arm M puts
       deliberately out of bounds stays out of bounds. */
    memset(test_ram + PM_GDT + 0x48, 0, 0x38);
    /* 0x48  READABLE code, DPL 0, base 0x30000: the gate target, and the
       segment the IRET arms return INTO                                  */
    pm_desc(PM_GDT + 0x48, 0x30000, 0xFFFF, 0x9A, 0x00);
    /* 0x50  READABLE code, DPL 3, base 0x31000: reaching it makes CPL 3,
       which is the only way to grade the software-interrupt gate DPL rule,
       and it is also the wrong-DPL target the IRET rule must refuse       */
    pm_desc(PM_GDT + 0x50, 0x31000, 0xFFFF, 0xFA, 0x00);

    /* ---- the IDT --------------------------------------------------------
       Limit 0x1FF: vectors 0 to 0x3F, so 0x40 is exactly one gate past the
       end. The gate PUT there is well-formed, for the reason arm M's
       descriptor is: with junk at that address, removing the bound would
       merely move the fault to the type check and the arm would still
       "pass". */
    memset(test_ram + PM_IDT, 0, 0x208);
    pm_gate(PM_IDT + 0x21 * 8, 0x48, 0x20, 0x8E);   /* 386 INT gate, DPL 0  */
    pm_gate(PM_IDT + 0x22 * 8, 0x48, 0x20, 0x8F);   /* 386 TRAP gate        */
    pm_gate(PM_IDT + 0x23 * 8, 0x48, 0x20, 0x9E);   /* S=1: not a gate      */
    pm_gate(PM_IDT + 0x24 * 8, 0x48, 0x20, 0x0E);   /* NOT PRESENT          */
    pm_gate(PM_IDT + 0x25 * 8, 0x48, 0x30, 0x86);   /* 286 INT gate: 16-bit */
    pm_gate(PM_IDT + 0x26 * 8, 0x48, 0x20, 0x8E);   /* DPL 0, taken at CPL 3 */
    pm_gate(PM_IDT + 0x27 * 8, 0x50, 0x00, 0xEE);   /* DPL 3, CS DPL 3      */
    pm_gate(PM_IDT + 0x40 * 8, 0x48, 0x20, 0x8E);   /* valid, PAST the limit */

    /* A HLT at the base of the code descriptor at selector 0x30, so a far
       jump that installs it has somewhere to land. */
    test_ram[0x30000] = 0xF4;

    test_ram[0x03010] = 0x77;
    test_ram[0x30010] = 0x5A;
    test_ram[0x32010] = 0xA5;

    x86_pmode_loads = 0;
    x86_pmode_faults = 0;

    /* ==================================================================
     * A. LGDT and LIDT actually PARSE their operand.
     *
     * LGDT parsed nothing at all before this work -- it checked CPL and
     * branched to the fetch loop -- so the GDT stayed at base 0 limit 0
     * however many times a guest loaded it. Nothing could see that until
     * something walked the table.
     * ================================================================== */
    {
        /* limit 0x0027, base 0x00002000 at 0x1000; and 0x1006 for the IDT */
        uint8_t *o = test_ram + PM_OPND;
        o[0] = 0x27; o[1] = 0x00;
        o[2] = 0x00; o[3] = 0x20; o[4] = 0x00; o[5] = 0x00;
        o[6] = 0xFF; o[7] = 0x01;
        o[8] = 0x00; o[9] = 0x40; o[10] = 0x00; o[11] = 0x00;
        static const uint8_t prog[] = {
            0x0F, 0x01, 0x16, 0x00, 0x10,   /* LGDT [0x1000] */
            0x0F, 0x01, 0x1E, 0x06, 0x10,   /* LIDT [0x1006] */
            0xF4,
        };
        pmode_r[0] = pm_run(prog, sizeof(prog));            /* 6 = HLT */
        pmode_r[1] = cpu_state_dtcm.gdt_base;               /* 0x2000  */
        pmode_r[2] = cpu_state_dtcm.gdt_limit;              /* 0x27    */
        pmode_r[3] = cpu_state_dtcm.idtr_base;              /* 0x4000  */
        pmode_r[4] = cpu_state_dtcm.idtr_limit;             /* 0x1FF   */
        /* Real mode ran an LGDT and did NOT walk a descriptor. */
        pmode_r[5] = x86_pmode_loads;                       /* 0       */
    }

    /* ==================================================================
     * B. The BASE takes effect. A load through selector 0x08 must read
     *    linear 0x30010, not 0x00010 and not 0x00080.
     * ================================================================== */
    {
        static const uint8_t prog[] = {
            PM_ENTER,
            0xB8, 0x08, 0x00,               /* MOV AX,0x08      */
            0x8E, 0xD8,                     /* MOV DS,AX        */
            0x8A, 0x06, 0x10, 0x00,         /* MOV AL,[0x0010]  */
            0xF4,
        };
        pmode_r[6] = pm_run(prog, sizeof(prog));            /* 6 = HLT  */
        pmode_r[7] = cpu_state_dtcm.regs[0] & 0xFF;         /* 0x5A     */
        pmode_r[8] = cpu_state_dtcm.segs[X86_CPU_SEG_DS].base;   /* 0x30000 */
        pmode_r[9] = cpu_state_dtcm.segs[X86_CPU_SEG_DS].limit;  /* 0xFFFF  */
        pmode_r[10] = cpu_state_dtcm.segs[X86_CPU_SEG_DS].sel;   /* 0x08    */
        /* The rights the descriptor carried, decoded. */
        pmode_r[11] = X86_SEG_USABLE(&cpu_state_dtcm.segs[X86_CPU_SEG_DS]);
        pmode_r[12] = X86_DESC_TYPE(cpu_state_dtcm.segs[X86_CPU_SEG_DS].flags);
        pmode_r[13] = X86_DESC_DPL(cpu_state_dtcm.segs[X86_CPU_SEG_DS].flags);
        pmode_r[14] = x86_pmode_loads;                      /* exactly 1 */
        pmode_r[15] = x86_pmode_faults;                     /* 0         */
    }

    /* ==================================================================
     * C. The LIMIT takes effect, and the G bit expands it.
     *    Selector 0x18 has a raw limit of 0x100 and G=0 -> 0x100.
     *    Selector 0x10 has a raw limit of 0 and G=1     -> 0xFFF.
     *    A G that was ignored gives 0 for the second, which is exactly
     *    the value a null selector leaves, so both are read.
     * ================================================================== */
    {
        static const uint8_t prog[] = {
            PM_ENTER,
            0xB8, 0x18, 0x00,  0x8E, 0xD8,  /* MOV DS,0x18 */
            0xB8, 0x10, 0x00,  0x8E, 0xC0,  /* MOV ES,0x10 */
            0xF4,
        };
        pmode_r[16] = pm_run(prog, sizeof(prog));
        pmode_r[17] = cpu_state_dtcm.segs[X86_CPU_SEG_DS].limit;  /* 0x100 */
        pmode_r[18] = cpu_state_dtcm.segs[X86_CPU_SEG_ES].limit;  /* 0xFFF */
        pmode_r[19] = cpu_state_dtcm.segs[X86_CPU_SEG_ES].base;   /* 0x31000 */
    }

    /* ==================================================================
     * D. NULL SELECTORS. Three different behaviours; collapsing them is
     *    a real bug and neither reference records the DS case cleanly.
     * ================================================================== */
    {
        static const uint8_t prog_ds[] = {
            PM_ENTER,
            0x31, 0xC0,                     /* XOR AX,AX  */
            0x8E, 0xD8,                     /* MOV DS,AX  */
            0xF4,
        };
        pmode_r[20] = pm_run(prog_ds, sizeof(prog_ds));     /* 6 = HLT: legal */
        pmode_r[21] = X86_SEG_USABLE(&cpu_state_dtcm.segs[X86_CPU_SEG_DS]);
        pmode_r[22] = cpu_state_dtcm.segs[X86_CPU_SEG_DS].limit;  /* 0 */

        static const uint8_t prog_ss[] = {
            PM_ENTER,
            0x31, 0xC0,
            0x8E, 0xD0,                     /* MOV SS,AX  */
            0xF4,
        };
        pmode_r[23] = pm_run(prog_ss, sizeof(prog_ss));     /* 13 = GPF exit */
        pmode_r[24] = cpu_state_dtcm.pmode_excp;            /* 13 = #GP  */
        pmode_r[25] = cpu_state_dtcm.pmode_err;             /* 0, not the sel */
    }

    /* ==================================================================
     * E. A selector past the DESCRIPTOR TABLE LIMIT. GDT limit is 0x3F,
     *    so 0x38 is the last legal selector and 0x40 is one past it.
     * ================================================================== */
    {
        static const uint8_t prog[] = {
            PM_ENTER,
            0xB8, 0x40, 0x00,  0x8E, 0xD8,  /* MOV DS,0x40 */
            0xF4,
        };
        pmode_r[26] = pm_run(prog, sizeof(prog));           /* 13 */
        pmode_r[27] = cpu_state_dtcm.pmode_excp;            /* 13 = #GP */
        pmode_r[28] = cpu_state_dtcm.pmode_err;             /* 0x40 */

        /* And the one INSIDE the table: 0x38 is legal. */
        static const uint8_t prog_ok[] = {
            PM_ENTER,
            0xB8, 0x38, 0x00,  0x8E, 0xC0,  /* MOV ES,0x38 (read-only data) */
            0xF4,
        };
        pmode_r[29] = pm_run(prog_ok, sizeof(prog_ok));     /* 6 = HLT */
    }

    /* ==================================================================
     * F. WRONG DPL. Selector 0x18 has DPL 0; CPL is 0; loading it with
     *    RPL 3 makes max(CPL,RPL) = 3 > DPL, which is #GP(0x18).
     *    This is the check tiny386 does not have at all.
     * ================================================================== */
    {
        static const uint8_t prog[] = {
            PM_ENTER,
            0xB8, 0x1B, 0x00,  0x8E, 0xD8,  /* MOV DS,0x1B (0x18|RPL3) */
            0xF4,
        };
        pmode_r[30] = pm_run(prog, sizeof(prog));           /* 13 */
        pmode_r[31] = cpu_state_dtcm.pmode_excp;            /* 13 */
        pmode_r[32] = cpu_state_dtcm.pmode_err;             /* 0x18: RPL cleared */
        /* ...and the same descriptor at RPL 0 is fine, so the arm above
           failed for the PRIVILEGE and not for the descriptor. */
        static const uint8_t prog_ok[] = {
            PM_ENTER,
            0xB8, 0x18, 0x00,  0x8E, 0xD8,
            0xF4,
        };
        pmode_r[33] = pm_run(prog_ok, sizeof(prog_ok));     /* 6 = HLT */
    }

    /* ==================================================================
     * G. NOT PRESENT -> #NP, and it is a different vector from #GP.
     * ================================================================== */
    {
        static const uint8_t prog[] = {
            PM_ENTER,
            0xB8, 0x20, 0x00,  0x8E, 0xD8,
            0xF4,
        };
        pmode_r[34] = pm_run(prog, sizeof(prog));           /* 13 = the exit */
        pmode_r[35] = cpu_state_dtcm.pmode_excp;            /* 11 = #NP     */
        pmode_r[36] = cpu_state_dtcm.pmode_err;             /* 0x20         */
    }

    /* ==================================================================
     * H. TYPE rules.
     *      - a SYSTEM descriptor (S=0) into DS is #GP
     *      - EXECUTE-ONLY code into DS is #GP (unreadable)
     *      - READ-ONLY data into SS is #GP (unwritable)
     * ================================================================== */
    {
        static const uint8_t sysd[] = {
            PM_ENTER, 0xB8, 0x28, 0x00, 0x8E, 0xD8, 0xF4,
        };
        pmode_r[37] = pm_run(sysd, sizeof(sysd));
        pmode_r[38] = cpu_state_dtcm.pmode_excp;            /* 13 */
        pmode_r[39] = cpu_state_dtcm.pmode_err;             /* 0x28 */

        static const uint8_t xonly[] = {
            PM_ENTER, 0xB8, 0x30, 0x00, 0x8E, 0xD8, 0xF4,
        };
        pmode_r[40] = pm_run(xonly, sizeof(xonly));
        pmode_r[41] = cpu_state_dtcm.pmode_excp;            /* 13 */
        pmode_r[42] = cpu_state_dtcm.pmode_err;             /* 0x30 */

        static const uint8_t rossp[] = {
            PM_ENTER, 0xB8, 0x38, 0x00, 0x8E, 0xD0, 0xF4,   /* MOV SS,0x38 */
        };
        pmode_r[43] = pm_run(rossp, sizeof(rossp));
        pmode_r[44] = cpu_state_dtcm.pmode_excp;            /* 13 */
        pmode_r[45] = cpu_state_dtcm.pmode_err;             /* 0x38 */

        /* SS with a WRITABLE data selector at the right privilege works, so
           the three above failed for their types and not for being SS. */
        static const uint8_t ssok[] = {
            PM_ENTER, 0xB8, 0x08, 0x00, 0x8E, 0xD0, 0xF4,
        };
        pmode_r[46] = pm_run(ssok, sizeof(ssok));           /* 6 = HLT */
        pmode_r[47] = cpu_state_dtcm.segs[X86_CPU_SEG_SS].base;  /* 0x30000 */
    }

    /* ==================================================================
     * I. LLDT, and a selector resolved through the LDT.
     *    Reaching 0xA5 at linear 0x32010 means the LDT descriptor was
     *    read out of the GDT, its base cached, and selector 0x0C's TI bit
     *    routed the second walk through it.
     * ================================================================== */
    {
        static const uint8_t prog[] = {
            PM_ENTER,
            0xB8, 0x28, 0x00,               /* MOV AX,0x28       */
            0x0F, 0x00, 0xD0,               /* LLDT AX           */
            0xB8, 0x0C, 0x00,               /* MOV AX,0x0C (TI)  */
            0x8E, 0xD8,                     /* MOV DS,AX         */
            0x8A, 0x06, 0x10, 0x00,         /* MOV AL,[0x0010]   */
            0xF4,
        };
        pmode_r[48] = pm_run(prog, sizeof(prog));           /* 6 = HLT */
        pmode_r[49] = cpu_state_dtcm.ldt_base;              /* 0x2800  */
        pmode_r[50] = cpu_state_dtcm.ldt_limit;             /* 0x0F    */
        pmode_r[51] = cpu_state_dtcm.regs[0] & 0xFF;        /* 0xA5    */
        pmode_r[52] = cpu_state_dtcm.segs[X86_CPU_SEG_DS].base;  /* 0x32000 */

        /* LLDT with a NON-LDT descriptor is #GP. 0x08 is a data segment. */
        static const uint8_t bad[] = {
            PM_ENTER,
            0xB8, 0x08, 0x00,  0x0F, 0x00, 0xD0,
            0xF4,
        };
        pmode_r[53] = pm_run(bad, sizeof(bad));             /* 13 */
        pmode_r[54] = cpu_state_dtcm.pmode_err;             /* 0x08 */
    }

    /* ==================================================================
     * J. LEAVING protected mode.
     *
     *    Load DS in protected mode, clear PE, load DS again in real mode
     *    and read through it. Two things must hold and both were broken
     *    before this work: the real-mode base must be sel<<4 again, and
     *    the cached FLAGS must be cleared -- the real-mode store was an
     *    STRH that wrote only the selector, so a stale D bit from the
     *    protected-mode descriptor survived and would have left the
     *    interpreter decoding 32-bit operands against 16-bit code.
     * ================================================================== */
    {
        static const uint8_t prog[] = {
            PM_ENTER,
            0xB8, 0x08, 0x00,  0x8E, 0xD8,  /* MOV DS,0x08 (base 0x30000) */
            PM_LEAVE,
            0xB8, 0x00, 0x03,  0x8E, 0xD8,  /* MOV DS,0x0300 -> 0x3000    */
            0x8A, 0x06, 0x10, 0x00,         /* MOV AL,[0x0010] -> 0x3010  */
            0xF4,
        };
        pmode_r[55] = pm_run(prog, sizeof(prog));           /* 6 = HLT */
        pmode_r[56] = cpu_state_dtcm.regs[0] & 0xFF;        /* 0x77    */
        pmode_r[57] = cpu_state_dtcm.segs[X86_CPU_SEG_DS].base;  /* 0x3000 */
        pmode_r[58] = cpu_state_dtcm.segs[X86_CPU_SEG_DS].flags; /* 0      */
        pmode_r[59] = cpu_state_dtcm.cr0 & 1u;              /* 0       */
    }

    /* ==================================================================
     * K. The segment-limit predicate. Host-side, because it is NOT on the
     *    access path yet -- see x86_pmode.c. Settling the semantics now
     *    is the point; the plumbing that calls it is a later step.
     * ================================================================== */
    {
        X86CPUSeg s;
        /* expand-up, limit 0x100: the last legal byte is at 0x100 */
        s.flags = X86_DESC_P_FLAG | X86_DESC_S_FLAG | (2u << 8);
        s.base = 0; s.limit = 0x100; s.sel = 8;
        pmode_r[60] = (uint32_t)(x86_pmode_limit_ok(&s, 0x100, 1) == 1 &&
                                 x86_pmode_limit_ok(&s, 0x101, 1) == 0 &&
                                 /* a 4-byte access ENDING past the limit */
                                 x86_pmode_limit_ok(&s, 0x0FE, 4) == 0 &&
                                 x86_pmode_limit_ok(&s, 0x0FD, 4) == 1);
        /* the wrap: an offset near 2^32 must not pass by overflowing */
        s.limit = 0xFFFFFFFFu;
        pmode_r[61] = (uint32_t)(x86_pmode_limit_ok(&s, 0xFFFFFFFEu, 4) == 0);
        /* expand-down, B=0: valid is (limit, 0xFFFF] */
        s.flags = X86_DESC_P_FLAG | X86_DESC_S_FLAG | (6u << 8);
        s.limit = 0x1000;
        pmode_r[62] = (uint32_t)(x86_pmode_limit_ok(&s, 0x1000, 1) == 0 &&
                                 x86_pmode_limit_ok(&s, 0x1001, 1) == 1 &&
                                 x86_pmode_limit_ok(&s, 0xFFFF, 1) == 1 &&
                                 x86_pmode_limit_ok(&s, 0xFFFF, 2) == 0);
        /* ...and B=1 raises the ceiling, which DOSBox-X's version ignores */
        s.flags |= X86_DESC_D_FLAG;
        pmode_r[63] = (uint32_t)(x86_pmode_limit_ok(&s, 0x10000, 1) == 1);
    }

    /* ==================================================================
     * L. The SS PRIVILEGE rule, on its own.
     *
     * Selector 0x08 is writable data and present, so it passes every OTHER
     * rule SS has; the only thing wrong with 0x0B is its RPL. Arm H's
     * read-only and code selectors cannot grade this -- they fail on TYPE
     * first, so removing the privilege rule leaves them still failing.
     * The negative control caught precisely that.
     * ================================================================== */
    {
        static const uint8_t prog[] = {
            PM_ENTER,
            0xB8, 0x0B, 0x00,  0x8E, 0xD0,  /* MOV SS,0x0B (0x08|RPL3) */
            0xF4,
        };
        pmode_r[64] = pm_run(prog, sizeof(prog));           /* 13 */
        pmode_r[65] = cpu_state_dtcm.pmode_excp;            /* 13 = #GP */
        pmode_r[66] = cpu_state_dtcm.pmode_err;             /* 0x08 */
    }

    /* ==================================================================
     * M. THE TABLE BOUND, graded against a VALID descriptor past the end.
     *    Selector 0x40 names a well-formed present data segment at
     *    GDT + 0x40, which the limit of 0x3F puts outside the table.
     * ================================================================== */
    {
        static const uint8_t prog[] = {
            PM_ENTER,
            0xB8, 0x40, 0x00,  0x8E, 0xD8,
            0xF4,
        };
        pmode_r[67] = pm_run(prog, sizeof(prog));           /* 13 */
        pmode_r[68] = cpu_state_dtcm.pmode_excp;            /* 13 */
        pmode_r[69] = cpu_state_dtcm.pmode_err;             /* 0x40 */
        /* The base it WOULD have loaded, so a survivor is unambiguous. */
        pmode_r[70] = cpu_state_dtcm.segs[X86_CPU_SEG_DS].base;  /* NOT 0x33000 */
        /* Raise the limit and the very same selector loads: the arm above
           failed for the BOUND and not for the descriptor. */
        {
            static const uint8_t prog2[] = {
                PM_ENTER,
                0xB8, 0x40, 0x00,  0x8E, 0xD8,
                0xF4,
            };
            memcpy(test_ram, prog2, sizeof(prog2));
            memset(&cpu_state_dtcm, 0, sizeof(cpu_state_dtcm));
            cpu_state_dtcm.sp_wrap = X86_SP_WRAP_16;
            for (int i = 0; i < 6; i++)
                cpu_state_dtcm.segs[i].limit = 0xFFFFu;
            cpu_state_dtcm.pit_reload = 0xFFFFFFFF;
            cpu_state_dtcm.pit_counter = 0xFFFFFFFF;
            cpu_state_dtcm.gdt_base = PM_GDT;
            cpu_state_dtcm.gdt_limit = 0x47;       /* one entry further */
            x86_cpu_interp_asm();
            pmode_r[71] = cpu_state_dtcm.exit_reason;            /* 6 */
            pmode_r[72] = cpu_state_dtcm.segs[X86_CPU_SEG_DS].base;  /* 0x33000 */
        }
    }

    /* ==================================================================
     * N. THE FAR JUMP -- the transfer that installs CS and flushes the
     *    pipeline, which is the last step of every real entry sequence.
     *
     *    Positive: JMP 0x30:0x0000 with 0x30 a code descriptor based at
     *    0x30000, where a HLT is waiting. Reaching it means CS was
     *    installed from the descriptor and the linear EIP rebuilt from
     *    the new base.
     *
     *    Negative: the same jump to selector 0x08, which is DATA. Without
     *    the CS type check that loads and executes the data segment --
     *    and since 0x08 is based at 0x30000 too, it would find the same
     *    HLT and look like a success. That is why the two selectors share
     *    a base: it makes the control unambiguous rather than accidental.
     *
     *    NOTE what is NOT tested here, because it is NOT BUILT: call
     *    gates, privilege changes, stack switches and IRET across rings.
     *    A far jump between same-privilege segments is the whole scope.
     * ================================================================== */
    {
        static const uint8_t prog[] = {
            PM_ENTER,
            0xEA, 0x00, 0x00, 0x30, 0x00,   /* JMP FAR 0x0030:0x0000 */
        };
        pmode_r[73] = pm_run(prog, sizeof(prog));           /* 6 = HLT */
        pmode_r[74] = cpu_state_dtcm.segs[X86_CPU_SEG_CS].base;  /* 0x30000 */
        pmode_r[75] = cpu_state_dtcm.segs[X86_CPU_SEG_CS].sel;   /* 0x30    */
        pmode_r[76] = cpu_state_dtcm.eip;                   /* 0 -- the HLT */
        pmode_r[77] = cpu_state_dtcm.cpl;                   /* 0 = CS.RPL   */

        static const uint8_t bad[] = {
            PM_ENTER,
            0xEA, 0x00, 0x00, 0x08, 0x00,   /* JMP FAR 0x0008:0x0000 -- DATA */
        };
        pmode_r[78] = pm_run(bad, sizeof(bad));             /* 13 */
        pmode_r[79] = cpu_state_dtcm.pmode_err;             /* 0x08 */
    }

    /* ==================================================================
     * PROTECTED-MODE INTERRUPT DELIVERY, arms O to U.
     *
     * WHY THESE EXIST NOW. The walk above shipped with no guest in the tree
     * exercising it. That is no longer true: Dark Forces AND Mortal Kombat
     * both reach CR0.PE=1 through LMSW, come out with CS=0x0070 and
     * SS=0x0020, and both stop on the SAME instruction -- `INT imm8` with
     * PE set, which L(HANDLE_INTERRUPT) refused for want of a gate walk.
     * These arms grade the walk that answers it, and the IRET that returns
     * from it, at the SAME PRIVILEGE only. Call gates, ring changes, stack
     * switches, task gates and paging are NOT built and are NOT tested --
     * a test that passes over unbuilt code is worse than no test.
     *
     * THE CODE THE GATES POINT AT, and where it lives. Selector 0x48 is
     * based at 0x30000 and 0x50 at 0x31000, so an offset in a gate is a
     * linear address 0x30000 higher. Nothing here writes 0x30000 or
     * 0x30010 themselves: those belong to arms B and N, which have already
     * run, and leaving them alone keeps an ordering accident from becoming
     * a passing test.
     *
     *   0x48:0x0020   HLT       the delivery arms' landing site
     *   0x48:0x0030   IRET      the round trip's handler
     *   0x48:0x0060   HLT       where the good IRET returns to
     *   0x48:0x0100   STI / INT 0x25 / HLT     the round trip itself
     *   0x48:0x0200   a hand-built IRET frame naming a WRONG-DPL selector
     *   0x48:0x0220   ... and the same frame naming a right one
     *   0x50:0x0000   HLT       vector 0x27's target, at DPL 3
     *   0x50:0x0010   INT 0x26 / HLT           run at CPL 3
     * ================================================================== */
    test_ram[0x30020] = 0xF4;                       /* HLT               */
    test_ram[0x30030] = 0xCF;                       /* IRET              */
    test_ram[0x30060] = 0xF4;                       /* HLT               */
    {
        /* STI first, so "the gate cleared IF" and "the IRET put it back"
           are both gradeable. With IF already 0 -- which is what a zeroed
           context gives -- neither check can fail and both look live. */
        static const uint8_t body[] = { 0xFB, 0xCD, 0x25, 0xF4 };
        memcpy(test_ram + 0x30100, body, sizeof(body));
        /* PUSH imm16 x3 builds an IRET frame by hand: FLAGS, then CS, then
           IP, because IRET pops them in the opposite order. CS 0x0050 is a
           DPL 3 code selector loaded at RPL 0, so RPL == CPL (the return is
           same-privilege and legal on that count) and DPL != RPL (which is
           the rule this arm exists for). Selector 0x50 is based at 0x31000
           where a HLT is waiting, so if the rule is removed the IRET
           SUCCEEDS and lands on a halt -- an unambiguous survivor rather
           than a hang that could be anything. */
        static const uint8_t bad_iret[] = {
            0x68, 0x00, 0x00,       /* PUSH 0x0000   FLAGS */
            0x68, 0x50, 0x00,       /* PUSH 0x0050   CS    */
            0x68, 0x00, 0x00,       /* PUSH 0x0000   IP    */
            0xCF,                   /* IRET                */
        };
        memcpy(test_ram + 0x30200, bad_iret, sizeof(bad_iret));
        /* The twin: the identical frame naming selector 0x48, whose DPL 0
           does equal its RPL. It returns, so the arm above failed for the
           DPL rule and not merely for being a hand-built frame. */
        static const uint8_t good_iret[] = {
            0x68, 0x00, 0x00,       /* PUSH 0x0000   FLAGS */
            0x68, 0x48, 0x00,       /* PUSH 0x0048   CS    */
            0x68, 0x60, 0x00,       /* PUSH 0x0060   IP    */
            0xCF,                   /* IRET                */
        };
        memcpy(test_ram + 0x30220, good_iret, sizeof(good_iret));
    }
    test_ram[0x31000] = 0xF4;                       /* HLT, at DPL 3     */
    {
        static const uint8_t at_cpl3[] = { 0xCD, 0x26, 0xF4 };
        memcpy(test_ram + 0x31010, at_cpl3, sizeof(at_cpl3));
    }

    /* ---- O. INT through a 386 INTERRUPT GATE -------------------------
     * The frame width is the GATE's -- three 4-byte words -- and NOT the
     * operand size, which is 16 here because CS.D is 0 throughout. That is
     * NEGATIVE CONTROL 15, and ESP is what grades it: 12 bytes of frame
     * leave SP at 0x7FF4, six bytes leave it at 0x7FFA.
     *
     *   BC 00 80   MOV SP,8000h     3 bytes
     *   PM_ENTER                    8 bytes
     *   CD 21      INT 21h          2 bytes, at offset 0x0B
     *                               so the pushed IP is 0x0D
     */
    {
        static const uint8_t prog[] = {
            0xBC, 0x00, 0x80,
            PM_ENTER,
            0xCD, 0x21,
        };
        x86_pmode_gates = 0;
        pmode_r[80] = pm_run_int(prog, sizeof(prog));       /* 6 = HLT   */
        pmode_r[81] = cpu_state_dtcm.segs[X86_CPU_SEG_CS].sel;   /* 0x48 */
        pmode_r[82] = cpu_state_dtcm.segs[X86_CPU_SEG_CS].base;  /* 0x30000 */
        pmode_r[83] = cpu_state_dtcm.eip;                  /* 0x21: past HLT */
        pmode_r[84] = cpu_state_dtcm.regs[4];              /* 0x7FF4    */
        pmode_r[85] = *(uint32_t *)(test_ram + 0x7FF4);    /* pushed EIP */
        pmode_r[86] = *(uint32_t *)(test_ram + 0x7FF8);    /* pushed CS  */
        /* An INTERRUPT gate clears IF; STI is not in this program, so the
           TRAP arm below is what makes this number mean anything. */
        pmode_r[87] = (cpu_state_dtcm.eflags >> 9) & 1u;   /* 0         */
        pmode_r[88] = x86_pmode_gates;                     /* 1         */
    }

    /* ---- P. a TRAP gate leaves IF alone ------------------------------
     * The ONLY difference between vector 0x21 and 0x22 is bit 0 of the gate
     * type. With STI in front, IF must survive 0x22 and must not survive
     * 0x21 -- and the pair is what makes either number a check.
     */
    {
        static const uint8_t trap[] = {
            0xBC, 0x00, 0x80,
            PM_ENTER,
            0xFB,                       /* STI          */
            0xCD, 0x22,                 /* INT 22h      */
        };
        pmode_r[89] = pm_run_int(trap, sizeof(trap));      /* 6 = HLT   */
        pmode_r[90] = (cpu_state_dtcm.eflags >> 9) & 1u;   /* 1: kept   */

        static const uint8_t intr[] = {
            0xBC, 0x00, 0x80,
            PM_ENTER,
            0xFB,                       /* STI          */
            0xCD, 0x21,                 /* INT 21h      */
        };
        pmode_r[91] = pm_run_int(intr, sizeof(intr));      /* 6 = HLT   */
        pmode_r[92] = (cpu_state_dtcm.eflags >> 9) & 1u;   /* 0: cleared */
    }

    /* ---- Q. a 286 gate builds a 16-BIT frame -------------------------
     * Same instruction, same operand size, same code segment -- only the
     * gate's type differs, and the frame is six bytes instead of twelve.
     * Vector 0x25's handler is the IRET at 0x48:0x0030, so this arm also
     * says the 16-bit frame is the one arm T's IRET pops back.
     */
    {
        static const uint8_t prog[] = {
            0xBC, 0x00, 0x80,
            PM_ENTER,
            0xEA, 0x00, 0x01, 0x48, 0x00,   /* JMP FAR 0x48:0x0100 */
        };
        pmode_r[93] = pm_run_int(prog, sizeof(prog));      /* 6 = HLT   */
        /* The IRET at the far end put SP back, so read the frame from the
           memory it was built in rather than from ESP. */
        pmode_r[94] = *(uint16_t *)(test_ram + 0x7FFA);    /* pushed IP: 0x103 */
        pmode_r[95] = *(uint16_t *)(test_ram + 0x7FFC);    /* pushed CS: 0x48 */
    }

    /* ---- R. the gate's own three refusals ----------------------------
     * NEGATIVE CONTROLS 12, 13 and 11. Each of the three gates is
     * well-formed in every respect but the one being tested, so removing
     * that check DELIVERS -- exit 6 rather than 13 -- instead of merely
     * moving the fault somewhere else. That is the failure mode the walk's
     * controls caught three of on their first run.
     *
     * The error code is the IDT form, `vec*8 + 2`, and NOT a selector:
     * 0x23*8+2 = 282, 0x24*8+2 = 290, 0x40*8+2 = 514. A selector-shaped
     * number here would send whoever read it to the wrong table.
     */
    {
        static const uint8_t sysd[] = {                 /* S=1: not a gate */
            0xBC, 0x00, 0x80, PM_ENTER, 0xCD, 0x23,
        };
        pmode_r[96] = pm_run_int(sysd, sizeof(sysd));      /* 13        */
        pmode_r[97] = cpu_state_dtcm.pmode_excp;           /* 13 = #GP  */
        pmode_r[98] = cpu_state_dtcm.pmode_err;            /* 282       */

        static const uint8_t np[] = {                   /* P = 0          */
            0xBC, 0x00, 0x80, PM_ENTER, 0xCD, 0x24,
        };
        pmode_r[99] = pm_run_int(np, sizeof(np));          /* 13        */
        pmode_r[100] = cpu_state_dtcm.pmode_excp;          /* 11 = #NP  */
        pmode_r[101] = cpu_state_dtcm.pmode_err;           /* 290       */

        static const uint8_t past[] = {                 /* one gate past   */
            0xBC, 0x00, 0x80, PM_ENTER, 0xCD, 0x40,
        };
        pmode_r[102] = pm_run_int(past, sizeof(past));     /* 13        */
        pmode_r[103] = cpu_state_dtcm.pmode_excp;          /* 13 = #GP  */
        pmode_r[104] = cpu_state_dtcm.pmode_err;           /* 514       */
        /* Raise the IDT limit by one gate and the very same vector
           delivers, so the arm above failed for the BOUND and not for the
           gate. This is arm M's shape, for arm M's reason. */
        pmode_r[105] = pm_run_lim(past, sizeof(past), 0x7F, 0x207);  /* 6 */
    }

    /* ---- S. a SOFTWARE interrupt may not reach a more privileged gate
     * NEGATIVE CONTROL 14, and it is the only arm that needs CPL != 0.
     *
     * CPL is reached the way a guest reaches it: a far JMP to selector
     * 0x53 -- index 0x50, RPL 3 -- whose descriptor is DPL 3 code. CPL
     * becomes CS.RPL, which is the rule x86_pmode_load_seg already
     * implements and arm N already grades.
     *
     * At CPL 3, INT 0x26 names a DPL 0 gate and must be refused with
     * #GP(0x26*8+2 = 306). INT 0x27 names a DPL 3 gate whose CS is also
     * DPL 3 and must be DELIVERED -- without that twin, "refused" cannot
     * be told from "protected mode broke at CPL 3".
     *
     * NEITHER ARM IS GRADED ON ITS EXIT REASON, and the reason is worth
     * writing down because it cost a pass here: the twin's handler cannot
     * end in a HLT. HLT is a PRIVILEGED instruction, so at CPL 3 it is
     * itself a #GP -- the twin delivered perfectly and then exited 13 on
     * the halt, which reads exactly like a refusal. There is no
     * ring-3-legal way to stop the interpreter, so what is graded instead
     * is the DELIVERY: x86_pmode_gates, which the refused arm must leave
     * at 0 and the delivered arm must leave at 1. That is a sharper check
     * than the exit code anyway -- with the DPL rule compiled out, the
     * refused arm delivers and its counter goes to 1.
     */
    {
        static const uint8_t prog[] = {
            0xBC, 0x00, 0x80,
            PM_ENTER,
            0xEA, 0x10, 0x00, 0x53, 0x00,   /* JMP FAR 0x53:0x0010 */
        };
        x86_pmode_gates = 0;
        pmode_r[106] = pm_run_int(prog, sizeof(prog));     /* 13        */
        pmode_r[107] = cpu_state_dtcm.cpl;                 /* 3         */
        pmode_r[108] = cpu_state_dtcm.pmode_excp;          /* 13 = #GP  */
        pmode_r[109] = cpu_state_dtcm.pmode_err;           /* 306       */
        pmode_r[110] = x86_pmode_gates;                    /* 0: refused */

        /* The twin: the identical program with the vector changed. */
        test_ram[0x31011] = 0x27;
        x86_pmode_gates = 0;
        pm_run_int(prog, sizeof(prog));
        pmode_r[111] = x86_pmode_gates;                    /* 1: delivered */
        pmode_r[112] = cpu_state_dtcm.segs[X86_CPU_SEG_CS].sel;  /* 0x53 */
        test_ram[0x31011] = 0x26;                          /* put it back */
    }

    /* ---- T. THE ROUND TRIP: gate in, IRET out ------------------------
     * Task 1 is useless without task 2 and this is the arm that says so.
     * A far JMP puts CS in a real selector first, because after PM_ENTER
     * alone CS.sel is still 0 -- and a frame carrying a null CS is one an
     * IRET must refuse, correctly, for a reason that has nothing to do
     * with the return path.
     *
     * The gate is the 286 one, so the frame the interrupt PUSHES and the
     * frame the 16-bit IRET POPS are the same width. They need not be --
     * the gate decides one and the operand size the other -- and a guest
     * that mismatches them is wrong on silicon too.
     */
    {
        static const uint8_t prog[] = {
            0xBC, 0x00, 0x80,
            PM_ENTER,
            0xEA, 0x00, 0x01, 0x48, 0x00,   /* JMP FAR 0x48:0x0100 */
        };
        x86_pmode_gates = 0;
        x86_pmode_irets = 0;
        pmode_r[113] = pm_run_int(prog, sizeof(prog));     /* 6 = HLT   */
        /* Offset 0x100 is STI, 0x101 the INT, 0x103 the HLT: the IRET
           returned to 0x103 and the HLT retired, so EIP is 0x104. Any
           other number means the popped IP was not the pushed one. */
        pmode_r[114] = cpu_state_dtcm.eip;                 /* 0x104     */
        pmode_r[115] = cpu_state_dtcm.regs[4];             /* 0x8000    */
        pmode_r[116] = cpu_state_dtcm.segs[X86_CPU_SEG_CS].sel;  /* 0x48 */
        pmode_r[117] = x86_pmode_gates;                    /* 1         */
        pmode_r[118] = x86_pmode_irets;                    /* 1         */
        /* STI set IF, the INTERRUPT gate cleared it, the IRET restored it
           from the frame. Three separate things have to be right for this
           to read 1. */
        pmode_r[119] = (cpu_state_dtcm.eflags >> 9) & 1u;  /* 1         */
    }

    /* ---- U. IRET's OWN CS rule ---------------------------------------
     * NEGATIVE CONTROL 16. A non-conforming target must have DPL == RPL,
     * which is stricter than the "is it code, is it present" that
     * L(SET_SREG)'s CS arm applies -- so this cannot be graded by reusing
     * the far-jump arms and it is not.
     */
    {
        static const uint8_t bad[] = {
            0xBC, 0x00, 0x80,
            PM_ENTER,
            0xEA, 0x00, 0x02, 0x48, 0x00,   /* JMP FAR 0x48:0x0200 */
        };
        pmode_r[120] = pm_run_int(bad, sizeof(bad));       /* 13        */
        pmode_r[121] = cpu_state_dtcm.pmode_excp;          /* 13 = #GP  */
        pmode_r[122] = cpu_state_dtcm.pmode_err;           /* 0x50      */
        /* And ESP is back where it started: the three pops are
           SPECULATIVE until the CS is known good, and a fault must not
           leave the stack half-consumed. */
        pmode_r[123] = cpu_state_dtcm.regs[4];             /* 0x7FFA    */

        static const uint8_t good[] = {
            0xBC, 0x00, 0x80,
            PM_ENTER,
            0xEA, 0x20, 0x02, 0x48, 0x00,   /* JMP FAR 0x48:0x0220 */
        };
        pmode_r[124] = pm_run_int(good, sizeof(good));     /* 6 = HLT   */
        pmode_r[125] = cpu_state_dtcm.eip;                 /* 0x61      */
    }

    /* ==================================================================
     * V-Z. THE DESCRIPTOR-INSPECTION INSTRUCTIONS.
     *
     * LAR, LSL, VERR, VERW, STR, LTR and CLTS. Every one of them reached
     * .exit_loop before this, and every one of them is in DOS4GW.EXE:
     * 58 LAR sites, 28 LSL, 5 CLTS, 5 STR, 2 LTR (scripts/opcode_demand.py).
     *
     * EVERY "ZF=0" ARM SETS ZF FIRST, with an XOR AX,AX. Without that the
     * arm cannot fail: PM_ENTER's `OR AL,1` already leaves ZF clear, so a
     * handler that never ran would read exactly like one that correctly
     * refused the selector. The ZF=1 arms need no such preparation for the
     * same reason in reverse.
     * ================================================================== */
    /* 0x58  an AVAILABLE 386 TSS (access 0x89): what LTR must accept     */
    pm_desc(PM_GDT + 0x58, 0x35000, 0x0067, 0x89, 0x00);
    /* 0x60  a BUSY 386 TSS (0x8B). Present, S=0, and a TSS -- so a rule of
       "any present system descriptor" would take it. Only the AVAILABLE
       rule refuses it, which is what makes it the control's target.      */
    pm_desc(PM_GDT + 0x60, 0x36000, 0x0067, 0x8B, 0x00);
    /* 0x68  a 386 INTERRUPT GATE sitting in the GDT (0x8E): present and
       well-formed, and NOT accessible to LAR                             */
    pm_desc(PM_GDT + 0x68, 0x00000, 0x0000, 0x8E, 0x00);
    /* 0x70  a 386 CALL GATE (0x8C). THE ONE DESCRIPTOR LAR AND LSL
       DISAGREE ABOUT: LAR reads it, LSL refuses it because a gate has no
       limit. Nothing else in this file can separate the two type lists.  */
    pm_desc(PM_GDT + 0x70, 0x00000, 0x0000, 0x8C, 0x00);
    /* 0x78  READ-ONLY data (0x90): VERR yes, VERW no                     */
    pm_desc(PM_GDT + 0x78, 0x30000, 0xFFFF, 0x90, 0x00);

    x86_pmode_faults = 0;

    /* ---- V. LAR ------------------------------------------------------ */
    {
        static const uint8_t ok[] = {
            PM_ENTER,
            0xBB, 0x08, 0x00,               /* MOV BX,0x08 */
            0x0F, 0x02, 0xC3,               /* LAR AX,BX   */
            0xF4,
        };
        pmode_r[126] = pm_run_int(ok, sizeof(ok));          /* 6 = HLT   */
        pmode_r[127] = (cpu_state_dtcm.eflags >> 6) & 1u;   /* ZF = 1    */
        /* The ACCESS BYTE at bits 8-15 and the granularity byte at 16-23:
           0x92 with G=0, so 0x9200. Our flags packing puts the access byte
           somewhere else entirely (docs/14 Sec.4) and this number is what
           says the conversion happened. */
        pmode_r[128] = cpu_state_dtcm.regs[0] & 0xFFFFu;    /* 0x9200    */

        /* NEGATIVE CONTROL 18: selector 0x08 loaded at RPL 3 against its
           DPL 0. The descriptor is the very one that just succeeded, so
           the ONLY thing wrong is the privilege. */
        static const uint8_t priv[] = {
            PM_ENTER,
            0x31, 0xC0,                     /* XOR AX,AX -> ZF=1 */
            0xB8, 0xAD, 0xDE,               /* MOV AX,0xDEAD     */
            0xBB, 0x0B, 0x00,               /* MOV BX,0x0B       */
            0x0F, 0x02, 0xC3,
            0xF4,
        };
        pmode_r[129] = (pm_run_int(priv, sizeof(priv)) == 6)
                       ? ((cpu_state_dtcm.eflags >> 6) & 1u) : 99u;
        /* ZF=0 leaves the DESTINATION UNMODIFIED, which is architectural
           and is a second, independent thing the arm proves. */
        pmode_r[130] = cpu_state_dtcm.regs[0] & 0xFFFFu;    /* 0xDEAD    */

        /* NEGATIVE CONTROL 19: an INTERRUPT GATE is not accessible. */
        static const uint8_t gate[] = {
            PM_ENTER,
            0x31, 0xC0,
            0xBB, 0x68, 0x00,
            0x0F, 0x02, 0xC3,
            0xF4,
        };
        pm_run_int(gate, sizeof(gate));
        pmode_r[131] = (cpu_state_dtcm.eflags >> 6) & 1u;   /* 0         */

        /* ... and a CALL GATE is. The twin of the LSL arm below. */
        static const uint8_t call[] = {
            PM_ENTER,
            0x31, 0xC0,
            0xBB, 0x70, 0x00,
            0x0F, 0x02, 0xC3,
            0xF4,
        };
        pm_run_int(call, sizeof(call));
        pmode_r[132] = (cpu_state_dtcm.eflags >> 6) & 1u;   /* 1         */

        static const uint8_t nul[] = {
            PM_ENTER,
            0x31, 0xC0,
            0xBB, 0x00, 0x00,
            0x0F, 0x02, 0xC3,
            0xF4,
        };
        pm_run_int(nul, sizeof(nul));
        pmode_r[133] = (cpu_state_dtcm.eflags >> 6) & 1u;   /* 0         */

        /* AND IN REAL MODE IT IS NOT AN INSTRUCTION AT ALL. LAR/LSL/VERR/
           VERW are invalid outside protected mode, and the guard keeps a
           real-mode title that lands on 0F 02 exiting LOUDLY with the
           opcode named rather than walking a GDT it never installed. */
        static const uint8_t real[] = {
            0xBB, 0x08, 0x00,
            0x0F, 0x02, 0xC3,
            0xF4,
        };
        pmode_r[134] = pm_run_int(real, sizeof(real));      /* 4         */
        pmode_r[135] = cpu_state_dtcm.exit_info;            /* 0x0F02    */
    }

    /* ---- W. LSL ------------------------------------------------------ */
    {
        static const uint8_t ok[] = {
            PM_ENTER,
            0xBB, 0x08, 0x00,
            0x0F, 0x03, 0xC3,               /* LSL AX,BX */
            0xF4,
        };
        pmode_r[136] = (pm_run_int(ok, sizeof(ok)) == 6)
                       ? ((cpu_state_dtcm.eflags >> 6) & 1u) : 99u;
        pmode_r[137] = cpu_state_dtcm.regs[0] & 0xFFFFu;    /* 0xFFFF    */

        /* The G bit again, and through LSL this time: selector 0x10 has a
           limit FIELD of zero with G set, so 0xFFF is the granularity rule
           and 0 is the rule ignored (negative control 8). */
        static const uint8_t gran[] = {
            PM_ENTER,
            0xBB, 0x10, 0x00,
            0x0F, 0x03, 0xC3,
            0xF4,
        };
        pm_run_int(gran, sizeof(gran));
        pmode_r[138] = cpu_state_dtcm.regs[0] & 0xFFFFu;    /* 0xFFF     */

        /* NEGATIVE CONTROL 20: the call gate LAR accepted above. This is
           the ONLY difference between the two type lists, so with LSL's
           list replaced by LAR's, this arm and nothing else moves. */
        static const uint8_t call[] = {
            PM_ENTER,
            0x31, 0xC0,
            0xBB, 0x70, 0x00,
            0x0F, 0x03, 0xC3,
            0xF4,
        };
        pm_run_int(call, sizeof(call));
        pmode_r[139] = (cpu_state_dtcm.eflags >> 6) & 1u;   /* 0         */

        /* A TSS, on the other hand, has a limit and LSL reads it. */
        static const uint8_t tss[] = {
            PM_ENTER,
            0xBB, 0x58, 0x00,
            0x0F, 0x03, 0xC3,
            0xF4,
        };
        pmode_r[140] = (pm_run_int(tss, sizeof(tss)) == 6)
                       ? ((cpu_state_dtcm.eflags >> 6) & 1u) : 99u;
        pmode_r[141] = cpu_state_dtcm.regs[0] & 0xFFFFu;    /* 0x67      */
    }

    /* ---- X. VERR and VERW -------------------------------------------- */
    {
        static const uint8_t rr[] = {
            PM_ENTER,
            0xBB, 0x08, 0x00,
            0x0F, 0x00, 0xE3,               /* VERR BX */
            0xF4,
        };
        pmode_r[142] = (pm_run_int(rr, sizeof(rr)) == 6)
                       ? ((cpu_state_dtcm.eflags >> 6) & 1u) : 99u;

        /* NEGATIVE CONTROL 21: execute-only code cannot be read. */
        static const uint8_t rx[] = {
            PM_ENTER,
            0x31, 0xC0,
            0xBB, 0x30, 0x00,
            0x0F, 0x00, 0xE3,
            0xF4,
        };
        pm_run_int(rx, sizeof(rx));
        pmode_r[143] = (cpu_state_dtcm.eflags >> 6) & 1u;   /* 0         */

        static const uint8_t ww[] = {
            PM_ENTER,
            0xBB, 0x08, 0x00,
            0x0F, 0x00, 0xEB,               /* VERW BX */
            0xF4,
        };
        pmode_r[144] = (pm_run_int(ww, sizeof(ww)) == 6)
                       ? ((cpu_state_dtcm.eflags >> 6) & 1u) : 99u;

        /* NEGATIVE CONTROL 22, twice over. Read-only DATA is readable and
           not writable; readable CODE is readable and not writable either,
           because no code segment is ever writable. Removing the rule
           turns VERW into VERR and BOTH of these move. */
        static const uint8_t wro[] = {
            PM_ENTER,
            0x31, 0xC0,
            0xBB, 0x78, 0x00,
            0x0F, 0x00, 0xEB,
            0xF4,
        };
        pm_run_int(wro, sizeof(wro));
        pmode_r[145] = (cpu_state_dtcm.eflags >> 6) & 1u;   /* 0         */

        static const uint8_t wcode[] = {
            PM_ENTER,
            0x31, 0xC0,
            0xBB, 0x48, 0x00,
            0x0F, 0x00, 0xEB,
            0xF4,
        };
        pm_run_int(wcode, sizeof(wcode));
        pmode_r[146] = (cpu_state_dtcm.eflags >> 6) & 1u;   /* 0         */
    }

    /* ---- Y. LTR and STR ---------------------------------------------- */
    {
        /* LTR loads the register, STR reads it straight back out, and the
           descriptor is left marked BUSY in guest memory. The XOR between
           them is not decoration: without it AX still holds the selector
           LTR was given and STR could write nothing at all and pass. */
        static const uint8_t ok[] = {
            PM_ENTER,
            0xB8, 0x58, 0x00,               /* MOV AX,0x58 */
            0x0F, 0x00, 0xD8,               /* LTR AX      */
            0x31, 0xC0,                     /* XOR AX,AX   */
            0x0F, 0x00, 0xC8,               /* STR AX      */
            0xF4,
        };
        x86_pmode_ltrs = 0;
        pmode_r[147] = pm_run_int(ok, sizeof(ok));          /* 6 = HLT   */
        pmode_r[148] = cpu_state_dtcm.tr_sel;               /* 0x58      */
        pmode_r[149] = cpu_state_dtcm.tr_base;              /* 0x35000   */
        pmode_r[150] = cpu_state_dtcm.tr_limit;             /* 0x67      */
        pmode_r[151] = cpu_state_dtcm.regs[0] & 0xFFFFu;    /* 0x58      */
        /* 0x89 -> 0x8B: the descriptor is marked busy in GUEST MEMORY,
           which is what a loader that reads its own GDT back would see. */
        pmode_r[152] = test_ram[PM_GDT + 0x58 + 5];         /* 0x8B      */
        pmode_r[153] = x86_pmode_ltrs;                      /* 1         */

        /* NEGATIVE CONTROL 17: a BUSY TSS. Present, S=0 and a TSS type, so
           every weaker rule admits it; only "available" refuses it. */
        static const uint8_t busy[] = {
            PM_ENTER,
            0xB8, 0x60, 0x00,
            0x0F, 0x00, 0xD8,
            0xF4,
        };
        pmode_r[154] = pm_run_int(busy, sizeof(busy));      /* 13        */
        pmode_r[155] = cpu_state_dtcm.pmode_excp;           /* 13 = #GP  */
        pmode_r[156] = cpu_state_dtcm.pmode_err;            /* 0x60      */

        /* ... and a plain DATA segment, which is the same rule from the
           other side: S=1 is not a TSS however present it is. */
        static const uint8_t data[] = {
            PM_ENTER,
            0xB8, 0x08, 0x00,
            0x0F, 0x00, 0xD8,
            0xF4,
        };
        pmode_r[157] = pm_run_int(data, sizeof(data));      /* 13        */
        pmode_r[158] = cpu_state_dtcm.pmode_err;            /* 0x08      */
    }

    /* ---- Z. CLTS ------------------------------------------------------
     * LMSW is the only instruction in the tree that can SET TS, so the
     * twin without the CLTS is what proves the bit was ever set: an arm
     * that reads 0 with nothing having set it grades nothing at all.
     */
    {
        static const uint8_t setts[] = {
            PM_ENTER,
            0xB8, 0x09, 0x00,               /* MOV AX,9  (TS|PE) */
            0x0F, 0x01, 0xF0,               /* LMSW AX           */
            0xF4,
        };
        pm_run_int(setts, sizeof(setts));
        pmode_r[159] = cpu_state_dtcm.cr0 & 8u;             /* 8         */

        static const uint8_t clts[] = {
            PM_ENTER,
            0xB8, 0x09, 0x00,
            0x0F, 0x01, 0xF0,
            0x0F, 0x06,                     /* CLTS */
            0xF4,
        };
        pmode_r[160] = pm_run_int(clts, sizeof(clts));      /* 6 = HLT   */
        pmode_r[161] = cpu_state_dtcm.cr0 & 8u;             /* 0         */
        /* CLTS clears TS and NOTHING ELSE -- PE above it must survive, or
           the guest has just been thrown out of protected mode. */
        pmode_r[162] = cpu_state_dtcm.cr0 & 1u;             /* 1         */
    }

    /* NOT ONE of the arms above may have raised. LAR, LSL, VERR and VERW
       report an inaccessible selector in ZF and NEVER fault -- they go
       through read_desc_raw for exactly that reason -- so this counter
       reads the LTR arms' three refusals and nothing else. */
    pmode_r[163] = x86_pmode_faults;                        /* 2         */

    /* ---- 16-bit code on a BIG (B=1) stack ------------------------------
       The stack address size is SS's, not the code's. DOS/16M's 16-bit kernel
       pops an interrupted frame off a DOS/4GW program's flat stack; a 16-bit
       push/pop that wrapped SP threw ESP's top half away and read below 64 KB.
       Runs last: it rewrites GDT 0x78 after every arm above has used it.
         PM_ENTER
         B8 78 00            MOV AX,0x78        big flat data, B=1
         8E D0               MOV SS,AX
         66 BC 00 20 01 00   MOV ESP,0x12000
         68 34 12            PUSH 0x1234
         68 78 56            PUSH 0x5678
         5B                  POP BX
         59                  POP CX
         F4                  HLT                                          */
    {
        static const uint8_t big[] = {
            PM_ENTER,
            0xB8, 0x78, 0x00, 0x8E, 0xD0,
            0x66, 0xBC, 0x00, 0x20, 0x01, 0x00,
            0x68, 0x34, 0x12, 0x68, 0x78, 0x56,
            0x5B, 0x59, 0xF4,
        };
        pm_desc(PM_GDT + 0x78, 0x00000, 0xFFFFF, 0x92, 0xC0);
        test_ram[0x11FFC] = test_ram[0x11FFD] = 0;
        pmode_r[164] = pm_run_int(big, sizeof(big));        /* 6 = HLT   */
        pmode_r[165] = cpu_state_dtcm.regs[4];              /* 0x12000   */
        pmode_r[166] = (cpu_state_dtcm.regs[3] & 0xFFFFu)
                     | (cpu_state_dtcm.regs[1] << 16);      /* 0x12345678 */
        pmode_r[167] = test_ram[0x11FFC] | (test_ram[0x11FFD] << 8); /* 0x5678 */
    }

    /* ---- VIRTUAL-8086 mode ---------------------------------------------
       A V86 monitor's two halves: a 32-bit IRET at CPL 0 with VM set enters
       V86, and an INT there comes back to ring 0 through the IDT with the V86
       frame. FrontLine Design's SETSOUND.EXE (Pinball Fantasies Deluxe) is
       the guest that needs it. Runs after the BIG-stack arm, whose GDT 0x78
       (flat data, B=1) is the ring-0 stack here.
         BC 00 80                 MOV SP,8000h
         PM_ENTER
         B8 58 00 0F 00 D8        MOV AX,0x58 / LTR AX
         66 6A 00 (x2)            PUSH dword 0           GS, FS
         66 68 10 34 00 00        PUSH dword 0x3410      DS
         66 6A 00                 PUSH dword 0           ES
         66 68 20 34 00 00        PUSH dword 0x3420      SS
         66 68 00 01 00 00        PUSH dword 0x0100      ESP
         66 68 02 F0 02 00        PUSH dword EFLAGS      VM | IOPL n
         66 68 00 34 00 00        PUSH dword 0x3400      CS
         66 6A 00                 PUSH dword 0           EIP
         66 CF                    IRETD
       V86 code at 3400:0000 -- real-mode addressing, or the byte lands
       somewhere else:
         B0 5A  A2 10 00          MOV AL,5Ah / MOV [0010],AL   -> 0x34110
         CD 21                    INT 21h, at IP 5
       #GP's gate (DPL 0) goes to a HLT at 0x30080. */
    {
        uint8_t v86[] = {
            0xBC, 0x00, 0x80,                       /* MOV SP,8000h */
            PM_ENTER,
            0xB8, 0x58, 0x00, 0x0F, 0x00, 0xD8,
            0x66, 0x6A, 0x00, 0x66, 0x6A, 0x00,
            0x66, 0x68, 0x10, 0x34, 0x00, 0x00,
            0x66, 0x6A, 0x00,
            0x66, 0x68, 0x20, 0x34, 0x00, 0x00,
            0x66, 0x68, 0x00, 0x01, 0x00, 0x00,
            0x66, 0x68, 0x02, 0x00, 0x02, 0x00,     /* EFLAGS: IOPL in [47] */
            0x66, 0x68, 0x00, 0x34, 0x00, 0x00,
            0x66, 0x6A, 0x00,
            0x66, 0xCF,
        };
        static const uint8_t body[] = { 0xB0, 0x5A, 0xA2, 0x10, 0x00,
                                        0xCD, 0x21 };
        const uint32_t fr = 0x12800u - 40u;     /* err EIP CS FL ESP SS ES DS FS GS */
        uint32_t *f = (uint32_t *)(test_ram + fr);

        memcpy(test_ram + 0x34000, body, sizeof(body));
        test_ram[0x30080] = 0xF4;
        pm_gate(PM_IDT + 13 * 8, 0x48, 0x80, 0x8E);     /* #GP, DPL 0 */
        memset(test_ram + 0x35000, 0, 0x68);
        test_ram[0x35004] = 0x00; test_ram[0x35005] = 0x28;   /* ESP0 0x12800 */
        test_ram[0x35006] = 0x01;
        test_ram[0x35008] = 0x78;                             /* SS0 0x78 */

        /* IOPL 0: INT n is #GP(0), EIP ON the instruction. */
        pm_desc(PM_GDT + 0x58, 0x35000, 0x0067, 0x89, 0x00);
        test_ram[0x34110] = 0;
        memset(f, 0, 40);
        x86_v86_entries = 0;
        pmode_r[168] = pm_run_int(v86, sizeof(v86));        /* 6 = HLT   */
        pmode_r[169] = test_ram[0x34110];                   /* 0x5A      */
        pmode_r[170] = x86_v86_entries;                     /* 1         */
        pmode_r[171] = f[0];                                /* err 0     */
        pmode_r[172] = f[1];                                /* EIP 5     */
        pmode_r[173] = f[2];                                /* CS 0x3400 */
        pmode_r[174] = (f[3] >> 17) & 1u;                   /* VM 1      */
        pmode_r[175] = f[4] | (f[5] << 16);                 /* 0x34200100 */
        pmode_r[176] = f[7];                                /* DS 0x3410 */
        pmode_r[177] = cpu_state_dtcm.regs[4];              /* 0x127D8   */
        pmode_r[178] = cpu_state_dtcm.segs[X86_CPU_SEG_DS].sel
                     | (cpu_state_dtcm.v86 << 16)
                     | (cpu_state_dtcm.cpl << 20);          /* 0         */
        pmode_r[179] = cpu_state_dtcm.cr0 & 1u;             /* 1         */

        /* IOPL 3: the INT goes to its gate, whose DPL 0 is #GP with the
           IDT error code (0x21 * 8 + 2), still on the instruction. */
        v86[47] = 0x30;                                     /* IOPL 3 */
        pm_desc(PM_GDT + 0x58, 0x35000, 0x0067, 0x89, 0x00);
        memset(f, 0, 40);
        pmode_r[180] = pm_run_int(v86, sizeof(v86));        /* 6 = HLT   */
        pmode_r[181] = f[0];                                /* 0x10A     */
        pmode_r[182] = f[1];                                /* EIP 5     */
    }

    /* ---- the INT 33h event handler of a protected-mode program ----------
     * The pointer moves while the program is on a stack whose segment HAS A
     * BASE: DOS/4GW's own (00C8h), inside a timer interrupt of a flat program.
     * The stub in the BIOS page loads DS from SS for the handler, so the far
     * pointer it calls through is not at DS. Read there it was a null selector,
     * #GP(0), and Gabriel Knight stopped, one start in five. */
    {
        extern volatile uint32_t x86_mouse_ev_done;
        static const uint8_t vec[] = { 0x33 };
        static const uint8_t handler[] = {
            0xA3, 0x00, 0x01, 0x00, 0x00,                   /* MOV [100h],EAX  */
            0x89, 0x0D, 0x04, 0x01, 0x00, 0x00,             /* MOV [104h],ECX  */
            0xCB,                                           /* RETF            */
        };
        static const uint8_t hlt[] = { 0xF4 };
        const uint32_t keep = guest_page_table_ptr[0xFF], done = x86_mouse_ev_done;
        X86CPUState *c = &cpu_state_dtcm;
        uint32_t er = 0;

        pm_desc(PM_GDT + 0x58, 0x00000, 0xFFFFF, 0x9A, 0xC0);   /* flat code, 32-bit  */
        pm_desc(PM_GDT + 0x60, 0x10000, 0x07FFF, 0x92, 0x40);   /* a stack with a base */
        memcpy(test_ram + 0x20000, handler, sizeof(handler));
        test_ram[0x21000] = 0xF4;
        x86_map_fixed(0xFF000u, test_ram + 0x90000, 4096u);
        pm_run_int(hlt, sizeof(hlt));
        x86_mouse_enabled = 1;
        x86_mouse_reset_state();
        x86_hle_install(vec, sizeof(vec));
        c->cr0 |= 1u;
        x86_pmode_load_seg(c, X86_CPU_SEG_CS, 0x58);
        x86_pmode_load_seg(c, X86_CPU_SEG_SS, 0x60);
        x86_pmode_load_seg(c, X86_CPU_SEG_DS, 0x60);
        x86_pmode_sync_mode(c);
        c->eip = 0x21000;
        c->regs[4] = 0x7000;
        c->eflags = 0x202;
        c->hard_int_pending = 0;
        c->exit_reason = 0;
        x86_pmode_gates = 1;                                /* it has been in PM */
        c->regs[0] = 0x0Cu; c->regs[1] = 1u; c->regs[2] = 0x20000u;
        c->segs[X86_CPU_SEG_ES].sel = 0x58;
        x86_hle_dispatch(0x33);
        c->segs[X86_CPU_SEG_ES].sel = 0;
        x86_mouse_move(4, 2);
        x86_mouse_events();
        for (int i = 0; i < 16; i++) {
            x86_cpu_interp_asm();
            er = c->exit_reason;
            c->exit_reason = 0;
            if (er == X86_EXIT_HLE_INT) x86_hle_service();
            else if (er != X86_EXIT_TIMER) break;
            c->pit_counter = 0x10000;
        }
        pmode_r[183] = er;                                  /* 6 = HLT   */
        pmode_r[184] = *(uint32_t *)(test_ram + 0x10100);   /* 1: moved  */
        pmode_r[185] = *(uint32_t *)(test_ram + 0x10104) != 0;  /* its x */
        pmode_r[186] = c->eip;                              /* 0x21001   */
        pmode_r[187] = c->regs[4];                          /* 0x7000    */
        pmode_r[188] = x86_mouse_ev_done - done;            /* 1         */
        x86_mouse_enabled = 0;
        guest_page_table_ptr[0xFF] = keep;
        x86_code_invalidate();
    }
}

static void a20_test_run(void)
{
    for (uint32_t i = 0; i < 24; i++)
        a20_r[i] = 0;

    /* Start from the state a machine boots in: gate masked, low memory mapped,
       everything above the HMA unmapped -- and NO PAGER, so the arms below see
       the HMA with nothing behind it. The HMA is backed now (hma_test_run());
       what this arm still grades is the WRAP, and a pool left over from
       another arm would hand it a frame and change the question. */
    x86_pager_reset();
    x86_io.a20_open = 0;
    x86_io.kbd_cmd = 0;
    x86_io.port92 = 0;
    x86_a20_changes = 0;
    for (uint32_t i = X86_HMA_FIRST_PAGE; i < FOLD_ENTRIES; i++)
        guest_page_table[i] = FOLD_INVALID;
    x86_mem_wrap_1mb();

    a20_r[0] = x86_io.a20_open;                       /* masked at boot */
    /* The alias, at both ends of the window. */
    a20_r[1] = (guest_page_table[X86_HMA_FIRST_PAGE]
                == guest_page_table[0] - (X86_HMA_FIRST_PAGE << FOLD_SHIFT));
    a20_r[2] = (guest_page_table[X86_HMA_FIRST_PAGE + X86_HMA_PAGES - 1]
                == guest_page_table[X86_HMA_PAGES - 1]
                   - (X86_HMA_FIRST_PAGE << FOLD_SHIFT));
    /* And the page just PAST it, which is the arm the old whole-space wrap
       fails: 0x110000 is extended memory and must not alias anything. */
    a20_r[3] = (guest_page_table[X86_HMA_FIRST_PAGE + X86_HMA_PAGES]
                == FOLD_INVALID);
    /* Nor may anything further up. 2 MB is where an 8086-style wrap would put
       another copy of low memory and a 286+ puts real RAM. */
    a20_r[4] = (guest_page_table[0x200000u >> FOLD_SHIFT] == FOLD_INVALID);

    /*
     * Guest arm 1: write a byte at 0000:0400 and read it back through
     * FFFF:0410, which is linear 0x100400. With the gate masked those are the
     * same byte.
     *
     * The marker is at 0x400 and not at 0x10 for a reason worth keeping: the
     * first version of this put it at 0x10, which is INSIDE this program, so
     * the store overwrote the 0x26 segment-override prefix of the very
     * instruction being tested. The read then ran unprefixed against DS and
     * returned a byte of the program -- a test that failed for a reason that
     * had nothing to do with A20.
     *
     *   MOV AX,0         B8 00 00      MOV AX,0FFFFh    B8 FF FF
     *   MOV ES,AX        8E C0         MOV ES,AX        8E C0
     *   MOV AL,5Ah       B0 5A         MOV AL,ES:[410h] 26 A0 10 04
     *   MOV ES:[400h],AL 26 A2 00 04   HLT              F4
     */
    static const uint8_t prog_wrap[] = {
        0xB8, 0x00, 0x00,  0x8E, 0xC0,
        0xB0, 0x5A,        0x26, 0xA2, 0x00, 0x04,
        0xB8, 0xFF, 0xFF,  0x8E, 0xC0,
        0x26, 0xA0, 0x10, 0x04,
        0xF4,
    };
    memcpy(test_ram, prog_wrap, sizeof(prog_wrap));
    memset(&cpu_state_dtcm, 0, sizeof(cpu_state_dtcm));
    cpu_state_dtcm.sp_wrap = X86_SP_WRAP_16;
    for (int i = 0; i < 6; i++)
        cpu_state_dtcm.segs[i].limit = 0xFFFFFFFF;
    cpu_state_dtcm.pit_reload = 0xFFFFFFFF;
    cpu_state_dtcm.pit_counter = 0xFFFFFFFF;
    x86_cpu_interp_asm();
    a20_r[5] = cpu_state_dtcm.exit_reason;            /* 6 = HLT: it finished */
    /* AL is read straight out of the CPU state rather than stored somewhere in
       guest memory first: a store would go through DS and could only confuse
       the question this arm asks. */
    a20_r[6] = cpu_state_dtcm.regs[0] & 0xFFu;        /* must be 0x5A */
    a20_r[7] = test_ram[0x400];

    /*
     * Guest arm 2: open A20 through the FAST GATE at port 0x92, then reach for
     * the same HMA address. The alias is gone, nothing owns the HMA yet, so
     * this is a clean X86_EXIT_MEM_FAULT rather than a silent read of the
     * interrupt vector table.
     *
     *   MOV AL,2        B0 02
     *   OUT 92h,AL      E6 92
     *   MOV AX,0FFFFh   B8 FF FF
     *   MOV ES,AX       8E C0
     *   MOV AL,ES:[20h] 26 A0 20 00
     *   HLT             F4
     */
    static const uint8_t prog_open[] = {
        0xB0, 0x02,  0xE6, 0x92,
        0xB8, 0xFF, 0xFF,  0x8E, 0xC0,
        0x26, 0xA0, 0x20, 0x00,
        0xF4,
    };
    memcpy(test_ram, prog_open, sizeof(prog_open));
    memset(&cpu_state_dtcm, 0, sizeof(cpu_state_dtcm));
    cpu_state_dtcm.sp_wrap = X86_SP_WRAP_16;
    for (int i = 0; i < 6; i++)
        cpu_state_dtcm.segs[i].limit = 0xFFFFFFFF;
    cpu_state_dtcm.pit_reload = 0xFFFFFFFF;
    cpu_state_dtcm.pit_counter = 0xFFFFFFFF;
    x86_cpu_interp_asm();
    a20_r[8]  = x86_io.a20_open;                      /* the OUT took */
    a20_r[9]  = x86_a20_changes;                      /* exactly one transition */
    a20_r[10] = cpu_state_dtcm.exit_reason;           /* 5 = MEM_FAULT */
    a20_r[11] = (guest_page_table[X86_HMA_FIRST_PAGE] == FOLD_INVALID);
    a20_r[12] = x86_port_read(0x92, 1) & 0x02u;       /* reads back as open */

    /* Masking it again must RESTORE the alias -- a gate that only works in one
       direction passes every test written in the opening direction only. */
    x86_port_write(0x92, 0x00, 1);
    a20_r[13] = x86_io.a20_open;
    a20_r[14] = x86_a20_changes;                      /* two transitions now */
    a20_r[15] = (guest_page_table[X86_HMA_FIRST_PAGE]
                 == guest_page_table[0] - (X86_HMA_FIRST_PAGE << FOLD_SHIFT));

    /* The 8042 output-port door: 0x64 = D1, then the value to 0x60. */
    x86_port_write(0x64, 0xD1, 1);
    x86_port_write(0x60, 0x02, 1);
    a20_r[16] = x86_io.a20_open;
    /* ... and read it back through 0x64 = D0, whose answer arrives on 0x60. */
    x86_port_write(0x64, 0xD0, 1);
    a20_r[17] = x86_port_read(0x60, 1) & 0x02u;

    /* The 0xDD / 0xDF shortcuts. */
    x86_port_write(0x64, 0xDD, 1);
    a20_r[18] = x86_io.a20_open;                      /* masked */
    x86_port_write(0x64, 0xDF, 1);
    a20_r[19] = x86_io.a20_open;                      /* open */

    /* A command that is NOT an output-port write must clear the pending latch.
       A stale 0xD1 turns the guest's next keyboard command byte into an
       output-port write and masks A20 in the middle of a running program --
       silently, which is the whole reason this arm exists. */
    x86_port_write(0x64, 0xD1, 1);
    x86_port_write(0x64, 0xAE, 1);       /* enable keyboard: not D1 */
    x86_port_write(0x60, 0x00, 1);       /* would mask A20 if the latch stuck */
    a20_r[20] = x86_io.a20_open;                      /* still open */

    /* Probing an already-open gate is not a transition. */
    uint32_t changes = x86_a20_changes;
    x86_port_write(0x92, 0x02, 1);
    a20_r[21] = (x86_a20_changes == changes);

    /* Leave the machine as the rest of the harness expects to find it. */
    x86_a20_set(0);
    a20_r[22] = x86_io.a20_open;
    a20_r[23] = x86_a20_state;
}

/*
 * The VRAM arena, its all-or-nothing rule, and the pin state the pager will
 * consult.
 *
 * The rule under test is the one that unblocks EGA: a claim that cannot be
 * fully placed must change NOTHING and must say by how much it missed. The
 * previous port measured a partial EGA card as producing worse output than no
 * EGA at all -- 8 KB per plane truncates cleanly, but 16 KB and 32 KB alias
 * the floating pages onto each other and fill the screen with noise that
 * reads as a rendering defect rather than a memory shortage. So "refused, and
 * here is the deficit" is the behaviour, and a half-placed claim is the bug.
 */
#define KB(n) ((n) * 1024u)
static void arena_test_run(void)
{
    for (uint32_t i = 0; i < 32; i++)
        arena_r[i] = 0;

    void *cga = NULL, *v13 = NULL, *ega[4] = { NULL, NULL, NULL, NULL };

    x86_arena_reset();
    arena_r[0] = (x86_arena_add_region(arena_test_mem,
                                       ARENA_TEST_PAGES * 4096u) == 0);
    arena_r[1] = x86_arena_bytes;                       /* 163,840 */
    arena_r[2] = x86_arena_free;

    /* ---- the two claims a real core makes at boot */
    arena_r[3] = (x86_arena_claim(X86_ARENA_ID_CGA, 1, KB(32), &cga) == 0);
    arena_r[4] = x86_arena_used;                        /* 32,768 */
    arena_r[5] = (x86_arena_claim(X86_ARENA_ID_VGA13, 1, KB(64), &v13) == 0);
    arena_r[6] = x86_arena_used;                        /* 98,304 */
    arena_r[7] = x86_arena_free;                        /* 65,536 */
    /* The two blocks must not overlap, which is the one way a bitmap
       allocator fails silently: both callers write and each sees the other's
       bytes appear in its own buffer. */
    arena_r[8] = (((uint8_t *)v13 >= (uint8_t *)cga + KB(32))
                  || ((uint8_t *)cga >= (uint8_t *)v13 + KB(64)));

    /* ---- EGA: four planes of 64 KB against 64 KB free. REFUSED. */
    uint32_t used_before = x86_arena_used;
    arena_r[9] = (x86_arena_claim(X86_ARENA_ID_EGA, 4, KB(64), ega) != 0);
    arena_r[10] = x86_arena_deficit;                    /* 3 planes: 196,608 */
    arena_r[11] = (x86_arena_used == used_before);      /* nothing moved */
    arena_r[12] = (ega[0] == NULL);                     /* out untouched */
    /* And the arena still WORKS after a refusal -- a failed claim that left
       the bitmap half-marked would show up here and nowhere else. */
    void *probe = NULL;
    arena_r[13] = (x86_arena_claim(X86_ARENA_ID_SPARE, 1, KB(64), &probe) == 0);
    x86_arena_release(X86_ARENA_ID_SPARE);

    /* ---- release the display claims and try again. Still refused: 163,840
       bytes cannot hold 262,144, and the deficit says so exactly. */
    x86_arena_release(X86_ARENA_ID_CGA);
    x86_arena_release(X86_ARENA_ID_VGA13);
    arena_r[14] = x86_arena_free;                       /* the whole region */
    arena_r[15] = (x86_arena_claim(X86_ARENA_ID_EGA, 4, KB(64), ega) != 0);
    arena_r[16] = x86_arena_deficit;                    /* 2 planes: 131,072 */

    /* ---- would_fit agrees with claim and does not change anything. Two
       answers that can disagree is how a mode gets ADOPTED and then fails to
       allocate, which is the exact failure the refusal rule exists to stop. */
    arena_r[17] = (x86_arena_would_fit(X86_ARENA_ID_EGA, 4, KB(64)) == 0);
    arena_r[18] = (x86_arena_would_fit(X86_ARENA_ID_EGA, 2, KB(64)) == 1);
    arena_r[19] = x86_arena_used;                       /* still 0 */

    /* ---- a re-claim releases the old one rather than leaking it */
    arena_r[20] = (x86_arena_claim(X86_ARENA_ID_CGA, 1, KB(32), &cga) == 0);
    arena_r[21] = (x86_arena_claim(X86_ARENA_ID_CGA, 1, KB(32), &cga) == 0);
    arena_r[22] = x86_arena_used;                       /* 32,768, not 65,536 */

    /* ---- pins, which is what the victim picker will test */
    uint32_t pinned0 = x86_pinned_pages;
    x86_pin_pages(0xB8000u >> 12, 8);
    arena_r[23] = (x86_pinned_pages - pinned0);         /* 8 */
    arena_r[24] = x86_page_is_pinned(0xB8000u >> 12);
    arena_r[25] = x86_page_is_pinned((0xB8000u >> 12) - 1u);   /* 0 */
    x86_pin_pages(0xB8000u >> 12, 8);                   /* idempotent */
    arena_r[26] = (x86_pinned_pages - pinned0);         /* still 8 */
    x86_unpin_pages(0xB8000u >> 12, 8);
    arena_r[27] = (x86_pinned_pages - pinned0);         /* 0 */

    /* ---- the live-pointer ring.
     *
     * The first check is the one that matters and it is not obvious: the ring
     * is .bss, so it starts as a row of zeroes, and page 0 is a real and
     * constantly used page. Without an armed flag every eviction of page 0
     * would be vetoed from boot by a pointer that was never handed out. */
    x86_livemap_clear();
    arena_r[28] = (x86_livemap_holds(0) == 0);
    x86_livemap_note(0x42);
    x86_livemap_note(0x43);
    arena_r[29] = (x86_livemap_holds(0x42) && x86_livemap_holds(0x43)
                   && !x86_livemap_holds(0x44));
    x86_livemap_clear();
    arena_r[30] = (x86_livemap_holds(0x42) == 0);
    /* With A20 masked, page 105h IS page 5: that is the frame a pointer made
       through the alias points into, and the one the picker asks about. */
    const int gate = x86_io.a20_open;
    x86_io.a20_open = 0;
    x86_livemap_note(X86_HMA_FIRST_PAGE + 5u);
    arena_r[30] &= x86_livemap_holds(5);
    x86_livemap_clear();
    x86_io.a20_open = 1;
    x86_livemap_note(X86_HMA_FIRST_PAGE + 5u);
    arena_r[30] &= x86_livemap_holds(X86_HMA_FIRST_PAGE + 5u) && !x86_livemap_holds(5);
    x86_livemap_clear();
    x86_io.a20_open = gate;

    /* Leave the arena empty so nothing downstream inherits a claim. */
    x86_arena_reset();
    arena_r[31] = x86_arena_used;
}

/*
 * Demand paging, driven by GUEST instructions.
 *
 * The window is 0xC0000-0xC7FFF -- eight pages that the harness leaves
 * unmapped, inside what real-mode segment:offset can reach -- and the pager is
 * given FOUR frames for it. That 2:1 overcommit is the point: the first four
 * pages fault in and the fifth cannot, so both the working case and the
 * exhaustion case are exercised by one program.
 *
 * Exhaustion has to be LOUD. A pool that silently eats stores is
 * indistinguishable from one that works, and this project has hit silent
 * allocation failure five times; here the guest takes a clean
 * X86_EXIT_MEM_FAULT and x86_pg_exhausted says exactly why.
 */
#define PGT_SEG    0xC000u
#define PGT_FIRST  (0xC0000u >> 12)
#define PGT_PAGES  8u
#define PGT_FRAMES 4u
#define PGT_MEM_OFF (700u * 1024u)      /* page-aligned inside test_ram */

/*
 * KEEN4's measured peak, in frames, out of the 160 the shipping pool has. It
 * is quoted in docs/13 and in x86_pager.h's donation comment, and it is the
 * number X86_PG_DONATE_RESERVE has to clear -- see pager_donate_working_set()
 * below for why a reserve under it is a HANG and not a slow frame.
 */
#define KEEN4_PEAK_FRAMES 134u

/*
 * ---- A DONATION MAY NOT BE FUNDED OUT OF THE WORKING SET -------------------
 *
 * Donate with `reserve` frames held back, then run a `wset`-page working set
 * that is DIRTY -- every page written, twice round, exactly what a title does
 * between frames -- and return how many pagefile writes it cost.
 *
 * The answer must be ZERO. A reserve at or above the working set means every
 * page stays resident and nothing is ever written; a reserve below it means
 * each pass round the set evicts and re-reads, and each of those evictions is
 * a 4 KB SD write. Under gwemu, and here, that write is free and the run looks
 * healthy -- which is exactly how the shipping reserve of 100 against KEEN4's
 * 134-frame peak survived: x86_pg_exhausted stayed 0, the title reached its
 * MAIN MENU, and the only witness was a counter nobody was reading.
 *
 * On silicon the same write costs up to 433,509 us (x86_pg_wb_us_worst,
 * measured on hardware), it happens inside the emulator slice with no return
 * to the frame loop, and MAX_SLICE_CEIL cannot bound it because it bounds
 * INSTRUCTIONS and this time is spent in f_write. At reserve 100 KEEN4 paid 84
 * evictions and 82 such writes in its first 15 seconds; at 134 it pays none,
 * on hardware as well as under gwemu.
 *
 * This does NOT fix KEEN4's watchdog wedge -- that was tested on silicon with
 * the pagefile provably untouched and the wedge still happens. See
 * x86_pager.h. What it fixes is the guest running 34 frames short of its own
 * measured working set, which is a defect whether or not anything else is.
 *
 * So this returns a WRITE COUNT and not a pass/fail: the caller asserts 0 for
 * a reserve that covers the set and NON-ZERO for one that does not, and the
 * second is the negative control for the first inside the same test.
 */
static uint32_t pager_donate_working_set(uint32_t pool, uint32_t wset,
                                         uint32_t reserve, uint32_t ask)
{
    uint32_t wf0;

    x86_arena_reset();
    x86_pager_reset();
    x86_livemap_clear();
    x86_pager_set_donate_reserve(reserve);
    x86_pager_set_backing(pgf_read, pgf_write);
    pgf_first_slot = PGT_FIRST;
    x86_pager_own(PGT_FIRST, PGT_PAGES);
    x86_pager_add_frames(test_ram + PGT_MEM_OFF, X86_PG_POOL_BYTES(pool));
    for (uint32_t i = 0; i < PGT_PAGES; i++)
        guest_page_table[PGT_FIRST + i] = FOLD_INVALID;

    /* The donation the 0Dh mode set makes: take what the reserve allows. */
    x86_pager_donate_upto(ask, X86_PG_SIZE);

    /* Now the working set, dirty, twice. One pass could be served by frames
       that happened to be free; two cannot. */
    wf0 = x86_pg_wb_file;
    for (uint32_t pass = 0; pass < 2u; pass++) {
        for (uint32_t p = 0; p < wset; p++) {
            uint32_t h = x86_pager_fault(0xC0000u + (p << 12), 1);
            x86_livemap_clear();
            if (h)
                *(uint8_t *)(uintptr_t)(h + 4095u) = (uint8_t)(p + 1u);
        }
    }
    return x86_pg_wb_file - wf0;
}

/*
 * ---- A LENT BLOCK THAT MOVES (slot 3, the AHB heap's: src/main.c) ----------
 *
 * A savestate takes it back, writes over it and lends it again; after a load in
 * another launch it is somewhere else and may be smaller. Eight dirty pages in
 * 4 + 4 frames have to come through all of it. And a donation to the arena must
 * not take its run out of there, free as it is: the block could not be taken
 * back whole.
 */
static uint32_t lend_walk(int write)
{
    uint32_t bad = 0;
    for (uint32_t p = 0; p < PGT_PAGES; p++) {
        uint8_t *h = (uint8_t *)(uintptr_t)x86_pager_fault(0xC0000u + (p << 12), write);
        x86_livemap_clear();
        if (!h)
            bad++;
        else if (write) {
            h[0] = (uint8_t)(p + 1u);
            h[4095] = (uint8_t)~p;
        } else if (h[0] != (uint8_t)(p + 1u) || h[4095] != (uint8_t)~p)
            bad++;
    }
    return bad;
}

static void lend_pool(void)
{
    x86_arena_reset();
    x86_pager_reset();
    x86_livemap_clear();
    x86_pager_set_donate_reserve(1u);
    x86_pager_set_backing(pgf_read, pgf_write);
    pgf_first_slot = PGT_FIRST;
    x86_pager_own(PGT_FIRST, PGT_PAGES);
    x86_pager_add_frames(test_ram + PGT_MEM_OFF, X86_PG_POOL_BYTES(4u));
    for (uint32_t i = 0; i < PGT_PAGES; i++)
        guest_page_table[PGT_FIRST + i] = FOLD_INVALID;
}

static void pager_lend_arm(void)
{
    uint8_t *const a = test_ram + PGT_MEM_OFF - 0x7FF8u;     /* the file is above it */
    uint8_t *const b = test_ram + PGT_MEM_OFF - 0x2F00u;
    const uint32_t an = 4u * X86_PG_STRIDE + 100u, bn = 2u * X86_PG_STRIDE + 50u;
    uint32_t bad = 0;

    lend_pool();
    x86_pager_lend_slot(3, a, an);
    pager_r[104] = x86_pg_frames_total;                 /* 8 */
    bad += lend_walk(1);
    x86_pager_unlend_slot(3);
    pager_r[105] = x86_pg_frames_total;                 /* 4 */
    memset(a, 0xEE, an);
    bad += lend_walk(0);
    x86_pager_lend_slot(3, b, bn);                      /* elsewhere, and smaller */
    pager_r[106] = x86_pg_frames_total;                 /* 6 */
    bad += lend_walk(0) + lend_walk(1);
    memset(a, 0x55, an);
    bad += lend_walk(0);
    x86_pager_unlend_slot(3);
    memset(b, 0xEE, bn);
    pager_r[107] = bad + lend_walk(0);                  /* 0 */

    for (unsigned s = 0; s < 4u; s += 3u) {             /* the second screen, a save's buffer */
        lend_pool();
        for (uint32_t p = 0; p < 4u; p++)
            (void)x86_pager_fault(0xC0000u + (p << 12), 1);
        x86_livemap_clear();
        x86_pager_lend_slot(s, a, an);                  /* idle frames, three or four */
        pager_r[108] += (x86_pager_donate_to_arena(4096u) != 0u);           /* 1 + 1 */
        x86_pager_unlend_slot(s);
        pager_r[109] += x86_pg_frames_total;            /* 1 + 1: three of the pool's went */
        if (x86_pager_reclaim_from_arena() == 0)
            pager_r[110] += x86_pg_frames_total;        /* 4 + 4 */
    }

    /* The loan written out ahead of an unlend (x86_pager_flush_slot): refused by a
       file with room for one page of the four, it lets nothing go; with room for
       all, the unlend that follows has nothing left to write. */
    lend_pool();
    x86_pager_lend_slot(3, a, an);
    bad = lend_walk(1);
    uint32_t wb = x86_pg_evictions;
    pgf_room = 1u;
    pager_r[119] = (uint32_t)-x86_pager_flush_slot(3) | (x86_pg_evictions - wb) << 8;     /* 1 */
    pgf_room = ~0u;
    wb = x86_pg_wb_file;
    pager_r[120] = (uint32_t)-x86_pager_flush_slot(3) | (x86_pg_wb_file - wb) << 8; /* 300h */
    wb = x86_pg_wb_file;
    x86_pager_unlend_slot(3);
    pager_r[121] = x86_pg_wb_file - wb;                 /* 0 */
    memset(a, 0xEE, an);
    pager_r[122] = bad + lend_walk(0);                  /* 0 */
}


/* Which page goes (x86_pager.c, evict_by_price): four frames, eight pages, all of
   them in the file; the flash holds page 1. */
static const uint8_t *price_direct(uint32_t page)
{
    return page == PGT_FIRST + 1u ? test_ram : NULL;
}
static uint8_t *price_touch(uint32_t p, int write)
{
    x86_livemap_clear();
    uint8_t *h = (uint8_t *)(uintptr_t)x86_pager_fault(0xC0000u + (p << 12), write);
    x86_livemap_clear();
    return h;
}
static uint32_t price_in(void)                      /* bit p: page p is resident */
{
    uint32_t m = 0;
    for (uint32_t p = 0; p < 8u; p++)
        m |= (uint32_t)(x86_pager_slack(PGT_FIRST + p) != NULL) << p;
    return m;
}
static void price_note(uint32_t m)                  /* a look goes by; these were used */
{
    x86_pager_decay();
    for (uint32_t p = 0; p < 8u; p++)
        if (m >> p & 1u)
            x86_pager_note_eip(0xC0000u + (p << 12));
}
static void price_setup(void)
{
    lend_pool();
    for (uint32_t p = 0; p < 8u; p++)
        memset(price_touch(p, 1), 0x40 + (int)p, 4096);
    for (uint32_t i = 0; i < 12u; i++)
        x86_pager_decay();                          /* 4-7 are old: they go, written */
    for (uint32_t p = 0; p < 4u; p++)
        (void)price_touch(p, 0);
}
static void pager_price_arm(void)
{
    const uint32_t rule = x86_pg_rule, direct = x86_pg_direct_on;
    uint32_t wb, miss;

    x86_pg_direct_on = 0;                           /* every page takes a frame */
    x86_pager_set_direct(price_direct);
    x86_pg_rule = 0;                                /* the control: the hand's first */
    price_setup();
    (void)price_touch(4u, 0);
    pager_r[111] = price_in();                      /* 1Eh: page 0 went */
    x86_pg_rule = 1;
    price_setup();
    pager_r[112] = price_in();                      /* 0Fh */
    price_touch(2u, 0)[100] = 0xA5;                 /* changed, and nobody was told */
    wb = x86_pg_wb_file;
    miss = x86_pg_clean_miss;
    (void)price_touch(4u, 0);                       /* same age: the flash page goes */
    pager_r[113] = price_in();                      /* 1Dh */
    price_note(0x11u);
    (void)price_touch(5u, 0);                       /* 2 is first, is found changed: 3 */
    pager_r[114] = price_in() | (x86_pg_clean_miss - miss) << 8;    /* 135h */
    (void)price_touch(6u, 0);                       /* a clean one, though newer */
    pager_r[115] = price_in() >> 2 & 1u;            /* 1 */
    pager_r[116] = x86_pg_wb_file - wb;             /* 0: nothing written so far */
    for (uint32_t i = 0; i < 4u; i++)
        price_note(price_in() & ~4u);
    (void)price_touch(7u, 0);                       /* four looks unused: now it goes */
    pager_r[117] = (price_in() >> 2 & 1u) | (x86_pg_wb_file - wb) << 8;     /* 100h */
    const uint8_t *h = price_touch(2u, 0);
    pager_r[118] = h[100] == 0xA5 && h[99] == 0x42 && h[101] == 0x42 && price_touch(1u, 0)[7] == 0x41;
    x86_pager_set_direct(NULL);
    x86_pg_rule = rule;
    x86_pg_direct_on = direct;
}

/* The sweep for it stops early and must find the page that a whole one does
   (price_top): twelve frames for 32 pages, 28 of them with a copy in the flash,
   touched and now and then changed at random, with a look every 64 or so. */
#define SWEEP_PAGES 32u
static int sweep_read(uint32_t slot, void *dst)
{
    memset(dst, (int)slot | 1, 4096);
    return 0;
}
static int sweep_write(uint32_t slot, const void *src)
{
    (void)slot; (void)src;
    return 0;
}
static const uint8_t *sweep_direct(uint32_t page)
{
    return page & 7u ? test_ram : NULL;
}
static void pager_sweep_arm(void)
{
    const uint32_t rule = x86_pg_rule, direct = x86_pg_direct_on;
    uint32_t was[SWEEP_PAGES], r = 1;

    x86_arena_reset();
    x86_pager_reset();
    x86_pager_set_backing(sweep_read, sweep_write);
    x86_pager_set_direct(sweep_direct);
    x86_pager_own(PGT_FIRST, SWEEP_PAGES);
    x86_pager_add_frames(test_ram + PGT_MEM_OFF, X86_PG_POOL_BYTES(12u));
    for (uint32_t i = 0; i < SWEEP_PAGES; i++) {
        was[i] = guest_page_table[PGT_FIRST + i];
        guest_page_table[PGT_FIRST + i] = FOLD_INVALID;
    }
    x86_pg_rule = 1;
    x86_pg_direct_on = 0;
    for (uint32_t p = 0; p < SWEEP_PAGES; p++)
        memset(price_touch(p, 1), 0x40, 4096);      /* in the file from now on */
    x86_pg_sweep_n = x86_pg_sweep_bad = x86_pg_sweep_len[0] = x86_pg_sweep_len[1] = 0;
    for (uint32_t i = 0; i < 3000u; i++) {
        r = r * 1103515245u + 12345u;
        const uint32_t n = r >> 20;             /* two in three: a window that moves */
        uint8_t *h = price_touch(((r >> 16) % 3u ? n % 14u + i / 200u : n) % SWEEP_PAGES, 0);
        if (h && !(r >> 26))
            h[n]++;                             /* changed, and nobody was told */
        if (!(r >> 10 & 63u))
            x86_pager_decay();
    }
    pager_r[123] = x86_pg_sweep_bad;                                    /* 0 */
    pager_r[124] = x86_pg_sweep_n > 1000u;                              /* 1 */
    pager_r[125] = x86_pg_sweep_len[0] * 10u / x86_pg_sweep_len[1];     /* tenths */
    x86_pager_reset();
    for (uint32_t i = 0; i < SWEEP_PAGES; i++)
        guest_page_table[PGT_FIRST + i] = was[i];
    x86_pager_set_direct(NULL);
    x86_pg_rule = rule;
    x86_pg_direct_on = direct;
}


/* ===========================================================================
 * THE DONATION POLICY -- the loop, both ways, and its negative controls.
 *
 * Everything above this point tests the MECHANISM against a FIXED reserve.
 * What is graded here is the DECISION: frames borrowed while they are
 * genuinely idle, and handed back under pressure BEFORE the guest starts
 * evicting. The pool is 8 frames rather than 160 and the floor/margin are
 * scaled to it, but the shape is KEEN4's -- an idle phase that wants a big
 * card, a working set that then grows into the frames it lent.
 *
 * The two negative controls are RUN, not argued: the same walk with the shrink
 * IGNORED must produce evictions (and does), and the same walk with the policy
 * off must produce no donation at all.
 */
#define POL_FLOOR   2u
#define POL_MARGIN  2u
#define POL_QUIET   3u

/* The eviction counter is CUMULATIVE across every arm in this file, so the
   policy arms read deltas from here. An absolute read passes or fails on what
   an unrelated arm did earlier, which is not a test of anything. */
static uint32_t pol_ev0, pol_wb0;

static void pol_setup(uint32_t pool)
{
    x86_arena_reset();
    x86_pager_reset();
    x86_livemap_clear();
    x86_pager_policy_enable(1);
    x86_pager_policy_config(POL_FLOOR, POL_MARGIN, POL_QUIET);
    x86_pager_set_backing(pgf_read, pgf_write);
    pgf_first_slot = PGT_FIRST;
    x86_pager_own(PGT_FIRST, PGT_PAGES);
    x86_pager_add_frames(test_ram + PGT_MEM_OFF, X86_PG_POOL_BYTES(pool));
    for (uint32_t i = 0; i < PGT_PAGES; i++)
        guest_page_table[PGT_FIRST + i] = FOLD_INVALID;
    x86_pager_policy_reset();
    pol_ev0 = x86_pg_evictions;
    pol_wb0 = x86_pg_wb_file;
}

/* Dirty pages [0,n) of the window, the way a guest would. */
static void pol_touch(uint32_t n)
{
    for (uint32_t p = 0; p < n; p++) {
        uint32_t h = x86_pager_fault(0xC0000u + (p << 12), 1);
        x86_livemap_clear();
        if (h)
            *(uint8_t *)(uintptr_t)(h + 4095u) = (uint8_t)(p + 1u);
    }
}

/* Quiet ticks until the policy offers to lend, bounded so a policy that never
   grows fails the arm rather than hanging the harness. */
static int pol_tick_until_grow(void)
{
    for (uint32_t i = 0; i < POL_QUIET + 4u; i++) {
        if (x86_pager_policy_tick() == X86_PG_POLICY_GROW)
            return 1;
    }
    return 0;
}

/* One sampler window of a guest that does not fit its frames. */
static void pol_thrash_window(void)
{
    uint32_t ev0 = x86_pg_evictions;

    for (uint32_t i = 0; i < 400u && x86_pg_evictions - ev0 <= X86_PG_THRASH_EV; i++)
        pol_touch(PGT_PAGES);
    x86_pager_wss_sample();
}

static void pager_policy_arms(void)
{
    uint32_t donated_first, ev_at_shrink;

    /* ---- 1. GROW WHILE IDLE ------------------------------------------- */
    pol_setup(8u);
    pol_touch(2u);                      /* a small working set: peak = 2 */
    pager_r[77] = pol_tick_until_grow();                        /* 1 */
    pager_r[78] = (x86_pager_policy_headroom() > 0u);           /* 1 */
    /* Borrow ONLY on the policy's permission, exactly as the video path does.
       Donating unconditionally here would leave the grow's negative control
       with nothing to catch -- the card would still get built. */
    if (pager_r[77])
        x86_pager_donate_upto(4u * 4096u, 4096u);
    donated_first = x86_pg_donated;
    pager_r[79] = (donated_first > 0u);                         /* 1 */
    pager_r[80] = x86_pg_evictions - pol_ev0;  /* idle frames cost NOTHING */
    pager_r[81] = (x86_pg_frames_total < 8u);                   /* 1 */

    /* ---- 2. HAND THEM BACK ONLY FOR THRASH THAT LASTS ------------------ */
    /* The rule changed on 2026-11-21 (x86_pager_policy_tick). A SHRINK costs
       the card's second piece its contents, so the working set growing into
       the loan -- which is all a level load is -- must NOT take one; it takes
       more than X86_PG_THRASH_EV evictions in two sampler windows running.
       (a) the set grows over the whole window, evictions begin, the loan
           holds;
       (b) two windows of that, and the SHRINK comes on the second -- a
           policy that gave it on the first would have wiped Keen 4's level. */
    {
        int early = 0, shrank = 0;
        for (uint32_t p = 2u; p < PGT_PAGES; p++) {
            pol_touch(p + 1u);
            if (x86_pager_policy_tick() == X86_PG_POLICY_SHRINK)
                early = 1;
        }
        pager_r[82] = (!early && x86_pg_donated == donated_first);  /* 1 */
        for (uint32_t w = 0; w < 2u && !early && !shrank; w++) {
            uint32_t ev0 = x86_pg_evictions;
            for (uint32_t i = 0; i < 400u
                     && x86_pg_evictions - ev0 <= X86_PG_THRASH_EV; i++)
                pol_touch(PGT_PAGES);
            x86_pager_wss_sample();
            if (x86_pager_policy_tick() == X86_PG_POLICY_SHRINK) {
                if (w == 0u)
                    early = 1;
                else
                    shrank = 1;
            }
        }
        pager_r[83] = (shrank && !early);                           /* 1 */
    }
    ev_at_shrink = x86_pg_evictions - pol_ev0;
    (void)ev_at_shrink;
    pager_r[84] = x86_pg_shrink_signals;                        /* 1 */
    /* What the video path does with a SHRINK: release, then reclaim. */
    x86_arena_release(X86_ARENA_ID_EGA);
    pager_r[85] = (x86_pager_reclaim_from_arena() == 0);        /* 1 */
    pager_r[86] = x86_pg_frames_total;                          /* 8: whole */
    pager_r[87] = (x86_pg_policy_ratchet
                   >= x86_pg_resident_peak + POL_MARGIN);       /* 1 */
    /* THE RE-EVALUATION ITSELF: the second time round, the same call lends
       FEWER frames, because the reserve now carries a working set that has
       been measured rather than guessed. A policy that re-lent the same amount
       would pass every arm above this one. */
    x86_pager_donate_upto(4u * 4096u, 4096u);
    pager_r[88] = (x86_pg_donated < donated_first);             /* 1 */
    x86_arena_release(X86_ARENA_ID_EGA);
    x86_pager_reclaim_from_arena();

    /* ---- 3. NEGATIVE CONTROL: the shrink IGNORED ----------------------- */
    /* Identical walk, and the SHRINK is thrown away instead of acted on. The
       evictions the arm above proves absent must now appear, or that arm is
       measuring nothing. */
    pol_setup(8u);
    pol_touch(2u);
    (void)pol_tick_until_grow();
    x86_pager_donate_upto(4u * 4096u, 4096u);
    for (uint32_t pass = 0; pass < 2u; pass++)
        pol_touch(PGT_PAGES);
    pager_r[89] = (x86_pg_evictions - pol_ev0 > 0u);                      /* 1 */
    pager_r[90] = (x86_pg_wb_file > pol_wb0);                        /* 1 */

    /* ---- 4. NEGATIVE CONTROL: the grow DISABLED ------------------------ */
    /* The policy off, with the static reserve at the pool size -- which is
       what the tree did before this work whenever the constant was set for
       the working set. Nothing is lent and the card stays the arena's. */
    pol_setup(8u);
    x86_pager_policy_enable(0);
    x86_pager_set_donate_reserve(8u);
    pol_touch(2u);
    (void)pol_tick_until_grow();
    x86_pager_donate_upto(4u * 4096u, 4096u);
    pager_r[91] = x86_pg_donated;                               /* 0 */
    pager_r[92] = x86_pg_frames_total;                          /* 8 */

    /* ---- 5. THE CAP: a card placed while the guest is at its peak ------- */
    /* Prehistorik 2, its titles skipped (x86_video.c, X86_EGA_GUEST_FRAMES).
       Eight pages over SEVEN frames, so both windows before the loan are real
       thrash and the peak is in the ratchet too: the reserve is the whole pool
       and (96) lends nothing. Under a cap of four the same ask is met (97).
       Then the grace. What ran BEFORE the loan must not take it back at the
       next tick (98), and one window of thrash after it is not thrash that
       lasts either (99) -- but the second is (100), so the cap has not switched
       the valve off. By then the ratchet is what the guest had since the loan,
       4 frames + the margin (102), not the peak of 7: that is what the SHRINK
       lends again by. */
    pol_setup(7u);
    pol_thrash_window();
    pol_thrash_window();
    (void)x86_pager_policy_tick();
    pager_r[103] = x86_pg_policy_ratchet;                       /* 9: the peak */
    pager_r[96] = x86_pager_donate_upto(2u * 4096u, 4096u);     /* 0 */
    x86_pager_set_donate_cap(4u);
    pager_r[97] = (x86_pager_donate_upto(2u * 4096u, 4096u) > 0u);  /* 1 */
    x86_pager_set_donate_cap(0u);
    pager_r[98] = (x86_pager_policy_tick() != X86_PG_POLICY_SHRINK);    /* 1 */
    pol_thrash_window();
    pager_r[99] = (x86_pager_policy_tick() != X86_PG_POLICY_SHRINK);    /* 1 */
    pol_thrash_window();
    pager_r[100] = (x86_pager_policy_tick() == X86_PG_POLICY_SHRINK);   /* 1 */
    pager_r[102] = x86_pg_policy_ratchet;                       /* 6 */
    x86_pager_reclaim_from_arena();
    /* The cap is the caller's and not a setting: the next ask is refused. */
    pager_r[101] = x86_pager_donate_upto(2u * 4096u, 4096u);    /* 0 */

    x86_pager_policy_enable(1);
    x86_pager_policy_config(X86_PG_RESERVE_FLOOR, X86_PG_RESERVE_MARGIN,
                            X86_PG_POLICY_QUIET);
    x86_arena_reset();
    x86_pager_reset();
}

static void pager_test_run(void)
{
    for (uint32_t i = 0; i < 104; i++)
        pager_r[i] = 0;

    /* THE STATIC ARMS RUN WITH THE POLICY OFF, and that is the header's own
       rule: with it on, the reserve is the pager's MEASURED working set and
       every arm below that states the arithmetic of a fixed reserve would be
       asserting the policy's answer instead of its own. The policy has its own
       arm at the end of this function, and it turns it back on itself. */
    x86_pager_policy_enable(0);
    x86_pager_reset();
    pgf_first_slot = PGT_FIRST;
    pgf_writes = pgf_reads = pgf_fail = 0;
    memset(test_ram + PGF_OFF, 0xEE, PGF_SLOTS * 4096u);
    x86_pager_set_backing(pgf_read, pgf_write);
    x86_livemap_clear();
    x86_pager_own(PGT_FIRST, PGT_PAGES);
    pager_r[0] = (x86_pager_add_frames(test_ram + PGT_MEM_OFF,
                                       X86_PG_POOL_BYTES(PGT_FRAMES)) == 0);
    pager_r[1] = x86_pg_frames_total;
    pager_r[2] = x86_pg_frames_free;
    for (uint32_t i = 0; i < PGT_PAGES; i++)
        guest_page_table[PGT_FIRST + i] = FOLD_INVALID;

    uint32_t fr0 = x86_pg_faults_r, fw0 = x86_pg_faults_w;
    uint32_t fz0 = x86_pg_fill_zero, ex0 = x86_pg_exhausted;

    /*
     *   MOV AX,0C000h    B8 00 C0
     *   MOV DS,AX        8E D8
     *   MOV BYTE [0],5Ah C6 06 00 00 5A     <- write fault, page fills as ZERO
     *   MOV AL,[0]       A0 00 00           <- resident now: no second fault
     *   HLT              F4
     */
    static const uint8_t prog_one[] = {
        0xB8, 0x00, 0xC0,  0x8E, 0xD8,
        0xC6, 0x06, 0x00, 0x00, 0x5A,
        0xA0, 0x00, 0x00,
        0xF4,
    };
    memcpy(test_ram, prog_one, sizeof(prog_one));
    memset(&cpu_state_dtcm, 0, sizeof(cpu_state_dtcm));
    cpu_state_dtcm.sp_wrap = X86_SP_WRAP_16;
    for (int i = 0; i < 6; i++)
        cpu_state_dtcm.segs[i].limit = 0xFFFFFFFF;
    cpu_state_dtcm.pit_reload = 0xFFFFFFFF;
    cpu_state_dtcm.pit_counter = 0xFFFFFFFF;
    x86_cpu_interp_asm();

    pager_r[3] = cpu_state_dtcm.exit_reason;             /* 6 = HLT */
    pager_r[4] = cpu_state_dtcm.regs[0] & 0xFFu;         /* 0x5A read back */
    pager_r[5] = x86_pg_faults_w - fw0;                  /* exactly one */
    pager_r[6] = x86_pg_faults_r - fr0;                  /* zero: it is resident */
    pager_r[7] = x86_pg_fill_zero - fz0;                 /* filled from ZERO */
    pager_r[8] = x86_pg_resident;                        /* 1 */
    pager_r[9] = x86_pg_frames_free;                     /* 3 */
    /* The fold entry now points into the frame pool, i.e. the page really is
       on the FAST path and the next access will not trap at all. */
    {
        uint32_t k = guest_page_table[PGT_FIRST];
        uint32_t host = (PGT_FIRST << 12) + k;
        pager_r[10] = (k != FOLD_INVALID)
                      && (host >= (uint32_t)(uintptr_t)(test_ram + PGT_MEM_OFF))
                      && (host <  (uint32_t)(uintptr_t)(
                                        test_ram + PGT_MEM_OFF
                                        + X86_PG_POOL_BYTES(PGT_FRAMES)));
    }

    /*
     * Five pages against four frames. The fifth used to be a hard
     * X86_EXIT_MEM_FAULT; with a victim picker it is an EVICTION, and the page
     * that leaves is written to the pagefile because the guest put 0x5A in it.
     *
     *   MOV AX,0C000h  / MOV DS,AX
     *   MOV [1000h],AL   A2 00 10
     *   MOV [2000h],AL   A2 00 20
     *   MOV [3000h],AL   A2 00 30    <- the last free frame
     *   MOV [4000h],AL   A2 00 40    <- evicts one
     *   HLT
     */
    uint32_t ev0 = x86_pg_evictions, dc0 = x86_pg_drop_clean;
    uint32_t wf0 = x86_pg_wb_file,   wb0 = x86_pg_wb_bytes;
    uint32_t ff0 = x86_pg_fill_file, io0 = x86_pg_io_errors;
    static const uint8_t prog_full[] = {
        0xB8, 0x00, 0xC0,  0x8E, 0xD8,
        0xB0, 0x5A,                         /* MOV AL,5Ah -- every page DIRTY */
        0xA2, 0x00, 0x10,
        0xA2, 0x00, 0x20,
        0xA2, 0x00, 0x30,
        0xA2, 0x00, 0x40,
        0xF4,
    };
    memcpy(test_ram, prog_full, sizeof(prog_full));
    memset(&cpu_state_dtcm, 0, sizeof(cpu_state_dtcm));
    cpu_state_dtcm.sp_wrap = X86_SP_WRAP_16;
    for (int i = 0; i < 6; i++)
        cpu_state_dtcm.segs[i].limit = 0xFFFFFFFF;
    cpu_state_dtcm.pit_reload = 0xFFFFFFFF;
    cpu_state_dtcm.pit_counter = 0xFFFFFFFF;
    x86_cpu_interp_asm();

    pager_r[11] = cpu_state_dtcm.exit_reason;            /* 6 = HLT, not 5 */
    pager_r[12] = x86_pg_resident;                       /* 4: the pool size */
    pager_r[13] = x86_pg_frames_free;                    /* 0 */
    pager_r[14] = x86_pg_exhausted - ex0;                /* 0: nothing faulted */
    pager_r[15] = x86_pg_evictions - ev0;                /* exactly one */
    /* It held 0x5A, so it was DIRTY and had to be written. A drop here would
       be the bug the whole compare-at-eviction rule exists to avoid getting
       wrong in the other direction. */
    pager_r[16] = x86_pg_wb_file - wf0;                  /* 1 */
    pager_r[17] = x86_pg_drop_clean - dc0;               /* 0 */
    pager_r[18] = x86_pg_wb_bytes - wb0;                 /* 4096 */
    pager_r[19] = pgf_writes;                            /* 1 */
    pager_r[20] = x86_pg_io_errors - io0;                /* 0 */
    /* The victim really is unmapped -- a page still on the fast path would be
       a frame handed to two pages at once. */
    /* Frames come off the free list from the top, so page C0 took frame 3 and
       page C3 took frame 0 -- and frame 0 is where the clock hand starts. The
       victim is C3, and naming it is the point: a check against "some page"
       cannot tell an eviction from a frame handed out twice. */
    pager_r[21] = (guest_page_table[PGT_FIRST + 3u] == FOLD_INVALID
                   && guest_page_table[PGT_FIRST] != FOLD_INVALID);

    /*
     * The ROUND TRIP. Read the evicted page back through the guest and the
     * byte the guest wrote must still be there. This is the arm that fails if
     * the writeback wrote the wrong slot, the fill read the wrong slot, or the
     * tier was moved to FILE before the write succeeded.
     */
    static const uint8_t prog_back[] = {
        0xB8, 0x00, 0xC0,  0x8E, 0xD8,
        0xA0, 0x00, 0x30,                   /* MOV AL,[3000h] -- the victim */
        0xF4,
    };
    memcpy(test_ram, prog_back, sizeof(prog_back));
    memset(&cpu_state_dtcm, 0, sizeof(cpu_state_dtcm));
    cpu_state_dtcm.sp_wrap = X86_SP_WRAP_16;
    for (int i = 0; i < 6; i++)
        cpu_state_dtcm.segs[i].limit = 0xFFFFFFFF;
    cpu_state_dtcm.pit_reload = 0xFFFFFFFF;
    cpu_state_dtcm.pit_counter = 0xFFFFFFFF;
    x86_cpu_interp_asm();
    pager_r[22] = cpu_state_dtcm.exit_reason;            /* 6 = HLT */
    pager_r[23] = cpu_state_dtcm.regs[0] & 0xFFu;        /* 0x5A, from the file */
    pager_r[24] = x86_pg_fill_file - ff0;                /* 1: it came from FILE */
    pager_r[25] = pgf_reads;                             /* 1 */

    /*
     * A ZERO-TIER PAGE THAT IS STILL ZERO IS DROPPED WITH NO WRITE.
     *
     * This is the rule the whole design is for. A fresh pool, one page touched
     * by a READ (so it fills from ZERO and is never modified), then enough
     * pressure to evict it: the pagefile must not be touched at all.
     */
    x86_pager_reset();
    x86_livemap_clear();
    x86_pager_own(PGT_FIRST, PGT_PAGES);
    x86_pager_add_frames(test_ram + PGT_MEM_OFF, X86_PG_POOL_BYTES(2));
    for (uint32_t i = 0; i < PGT_PAGES; i++)
        guest_page_table[PGT_FIRST + i] = FOLD_INVALID;
    pgf_writes = pgf_reads = 0;
    ev0 = x86_pg_evictions; dc0 = x86_pg_drop_clean; wf0 = x86_pg_wb_file;

    /* Two reads fill two frames from ZERO and leave them untouched; the third
       read has to evict one of them. */
    x86_pager_fault(0xC0000u, 0);
    x86_pager_fault(0xC1000u, 0);
    x86_livemap_clear();
    x86_pager_fault(0xC2000u, 0);
    pager_r[26] = x86_pg_evictions - ev0;                /* 1 */
    pager_r[27] = x86_pg_drop_clean - dc0;               /* 1: dropped */
    pager_r[28] = x86_pg_wb_file - wf0;                  /* 0 */
    pager_r[29] = pgf_writes;                            /* 0: no SD I/O AT ALL */

    /* ...and the NEGATIVE CONTROL for exactly that arm. Same pool, same
       pressure, but one byte of the page is non-zero. A dirty-detection that
       always said "clean" would pass the arm above; it cannot pass this one. */
    x86_pager_reset();
    x86_livemap_clear();
    x86_pager_own(PGT_FIRST, PGT_PAGES);
    x86_pager_add_frames(test_ram + PGT_MEM_OFF, X86_PG_POOL_BYTES(2));
    for (uint32_t i = 0; i < PGT_PAGES; i++)
        guest_page_table[PGT_FIRST + i] = FOLD_INVALID;
    pgf_writes = 0;
    ev0 = x86_pg_evictions; dc0 = x86_pg_drop_clean; wf0 = x86_pg_wb_file;
    {
        /* BOTH pages, so the arm does not depend on which one the clock picks
           -- and the LAST byte of each, not the first: a scan that only looked
           at the head would still call these clean. */
        uint32_t h = x86_pager_fault(0xC0000u, 1);
        if (h)
            *(uint8_t *)(uintptr_t)(h + 4095u) = 0x01;
        h = x86_pager_fault(0xC1000u, 1);
        if (h)
            *(uint8_t *)(uintptr_t)(h + 4095u) = 0x01;
    }
    x86_livemap_clear();
    x86_pager_fault(0xC2000u, 0);
    pager_r[30] = x86_pg_evictions - ev0;                /* 1 */
    pager_r[31] = x86_pg_drop_clean - dc0;               /* 0: NOT clean */
    pager_r[32] = x86_pg_wb_file - wf0;                  /* 1 */
    pager_r[33] = pgf_writes;                            /* 1 */

    /*
     * A FILE PAGE THAT DID NOT CHANGE IS NOT WRITTEN AGAIN (x86_pager.c,
     * file_hash). Three pages over two frames, cycled READ-ONLY: C0 and C1
     * carry a byte each, C2 stays zero. Each of C0/C1 must reach the pagefile
     * exactly ONCE however many times it is evicted afterwards, and come back
     * with its byte. Then C0 is changed and must cost exactly one more write
     * -- the half that fails if "unchanged" is ever answered wrongly.
     */
    x86_pager_reset();
    x86_livemap_clear();
    x86_pager_own(PGT_FIRST, PGT_PAGES);
    x86_pager_add_frames(test_ram + PGT_MEM_OFF, X86_PG_POOL_BYTES(2));
    for (uint32_t i = 0; i < PGT_PAGES; i++)
        guest_page_table[PGT_FIRST + i] = FOLD_INVALID;
    {
        static const uint32_t cyc[3] = { 0xC2000u, 0xC0000u, 0xC1000u };
        uint32_t h, ok = 1;
        h = x86_pager_fault(0xC0000u, 1);
        if (h) *(uint8_t *)(uintptr_t)(h + 100u) = 0x77;
        h = x86_pager_fault(0xC1000u, 1);
        if (h) *(uint8_t *)(uintptr_t)(h + 100u) = 0x78;
        wf0 = x86_pg_wb_file;
        uint32_t ds0 = x86_pg_drop_same;
        for (uint32_t i = 0; i < 18u; i++) {
            x86_livemap_clear();
            x86_pager_fault(cyc[i % 3u], 0);
        }
        pager_r[93] = x86_pg_wb_file - wf0;              /* 2: once each */
        x86_livemap_clear();
        h = x86_pager_fault(0xC0000u, 0);
        ok &= (h && *(uint8_t *)(uintptr_t)(h + 100u) == 0x77);
        x86_livemap_clear();
        h = x86_pager_fault(0xC1000u, 0);
        ok &= (h && *(uint8_t *)(uintptr_t)(h + 100u) == 0x78);
        pager_r[94] = (ok && (x86_pg_drop_same - ds0) >= 3u);  /* 1 (4 seen) */

        /* Change C0 and cycle again: one more write, and the new byte back. */
        x86_livemap_clear();
        h = x86_pager_fault(0xC0000u, 1);
        if (h) *(uint8_t *)(uintptr_t)(h + 100u) = 0x79;
        wf0 = x86_pg_wb_file;
        for (uint32_t i = 0; i < 12u; i++) {
            x86_livemap_clear();
            x86_pager_fault(cyc[i % 3u], 0);
        }
        x86_livemap_clear();
        h = x86_pager_fault(0xC0000u, 0);
        pager_r[95] = ((x86_pg_wb_file - wf0) == 1u
                       && h && *(uint8_t *)(uintptr_t)(h + 100u) == 0x79);
    }

    /*
     * The two VETOES, which are the reason x86_livemap_holds() exists. The
     * prior port measured 5 evictions of a live-mapped page producing 26,329
     * wrong bytes with cow_lost == 0 green throughout.
     */
    x86_pager_reset();
    x86_livemap_clear();
    x86_pager_own(PGT_FIRST, PGT_PAGES);
    x86_pager_add_frames(test_ram + PGT_MEM_OFF, X86_PG_POOL_BYTES(2));
    for (uint32_t i = 0; i < PGT_PAGES; i++)
        guest_page_table[PGT_FIRST + i] = FOLD_INVALID;
    ex0 = x86_pg_exhausted;
    uint32_t lh0 = x86_livemap_hits;
    x86_pager_fault(0xC0000u, 0);
    x86_pager_fault(0xC1000u, 0);
    /* Pin one, hand a host pointer into the other: no legal victim exists. */
    x86_pin_pages(PGT_FIRST, 1);
    x86_livemap_clear();
    x86_livemap_note(PGT_FIRST + 1u);
    pager_r[34] = (x86_pager_fault(0xC2000u, 0) == 0);   /* refused */
    pager_r[35] = x86_pg_exhausted - ex0;                /* 1: loud */
    pager_r[36] = (x86_livemap_hits > lh0);              /* the ring vetoed */
    pager_r[37] = x86_pg_resident;                       /* still 2 */
    /* Lift ONE veto and the same fault succeeds -- which is what says the two
       arms above measured the veto and not a broken pool. */
    x86_unpin_pages(PGT_FIRST, 1);
    pager_r[38] = (x86_pager_fault(0xC2000u, 0) != 0);
    pager_r[39] = x86_pg_exhausted - ex0;                /* still 1 */

    /* The HOST side faults the same way. DOS loads a program by copying into
       memory the guest has never touched, so this path carries every program
       load in the system. */
    x86_livemap_clear();
    pager_r[40] = (x86_guest_ptr(0xC5000u, 16) != NULL);

    /* An address outside the window is NOT a page fault -- it is a genuinely
       unmapped address, and conflating the two would turn a guest's own wild
       pointer into a silent allocation. */
    uint32_t un0 = x86_pg_unmapped;
    pager_r[41] = (x86_pager_fault(0x00500000u, 1) == 0);
    pager_r[42] = (x86_pg_unmapped - un0);               /* 1 */

    /* Leave nothing behind: the window goes back to unmapped and the pager
       lets go of the frames it was lent out of test_ram. */
    x86_unpin_pages(PGT_FIRST, PGT_PAGES);
    x86_livemap_clear();
    x86_pager_set_backing(NULL, NULL);
    for (uint32_t i = 0; i < PGT_PAGES; i++)
        guest_page_table[PGT_FIRST + i] = FOLD_INVALID;
    x86_pager_reset();
    pager_r[43] = x86_pg_frames_total;
    pager_r[44] = pgf_fail;                              /* 0: no stray slot */

    /*
     * ---- DONATION: spare guest frames become an EGA card --------------------
     *
     * Five frames, a reserve of one. 8,192 bytes needs a run of four (each end
     * of a run can lose a page to inward rounding), which is 16,416 bytes of
     * stride and yields 16,384 usable -- the donation says what it GOT rather
     * than what it was asked for, and the arithmetic is the test's own.
     */
    x86_arena_reset();
    x86_pager_reset();
    x86_livemap_clear();
    x86_pager_set_donate_reserve(1);
    x86_pager_set_backing(pgf_read, pgf_write);
    pgf_first_slot = PGT_FIRST;
    x86_pager_own(PGT_FIRST, PGT_PAGES);
    x86_pager_add_frames(test_ram + PGT_MEM_OFF, X86_PG_POOL_BYTES(5));
    for (uint32_t i = 0; i < PGT_PAGES; i++)
        guest_page_table[PGT_FIRST + i] = FOLD_INVALID;

    /* PINNED pages inside every candidate run refuse the whole donation.
       Frames are handed out from the top of the free list, so these two land
       in frames 4 and 3 -- and both runs of four contain frame 3. */
    uint32_t dr0 = x86_pg_donate_refused;
    x86_pager_fault(0xC0000u, 0);
    x86_pager_fault(0xC1000u, 0);
    x86_pin_pages(PGT_FIRST, 2);
    x86_livemap_clear();
    pager_r[45] = (x86_pager_donate_to_arena(8192u) == 0);
    pager_r[46] = x86_pg_donate_refused - dr0;           /* 1: loud */
    pager_r[47] = x86_pg_frames_total;                   /* 5: nothing moved */
    x86_unpin_pages(PGT_FIRST, 2);

    /* Asking for more than the reserve leaves is refused OUTRIGHT, not shrunk.
       Half a donation is a shrunken guest for a card that was never placed --
       the arena's own never-partially-satisfy rule. */
    pager_r[48] = (x86_pager_donate_to_arena(200000u) == 0);
    pager_r[49] = x86_pg_donate_refused - dr0;           /* 2 */

    /* WITH NO PAGEFILE, ONLY FREE FRAMES MAY BE DONATED. src/main.c wires no
       backing store today, so on the target this is the rule that actually
       governs: evicting a dirty page with nowhere to put it is data loss, and
       a bigger EGA card is not worth the guest's memory. */
    x86_pager_set_backing(NULL, NULL);
    pager_r[50] = (x86_pager_donate_to_arena(8192u) == 0);
    pager_r[51] = x86_pg_donate_refused - dr0;           /* 3 */
    x86_pager_set_backing(pgf_read, pgf_write);

    /* And now the real thing. The run with the FEWEST resident frames wins, so
       it takes frames 0-3 and evicts the one live page in it. */
    x86_livemap_clear();
    ev0 = x86_pg_evictions;
    pager_r[52] = x86_pager_donate_to_arena(8192u);      /* 16384 */
    pager_r[53] = x86_pg_donated;                        /* 4 frames */
    pager_r[54] = x86_pg_evictions - ev0;                /* 1: the cheapest run */
    pager_r[55] = x86_pg_frames_total;                   /* 1 left for the guest */
    pager_r[56] = x86_arena_bytes;                       /* 16384 */
    /* The guest still WORKS on what is left -- which is the whole safety
       argument for donating at all. */
    pager_r[57] = (x86_pager_fault(0xC3000u, 1) != 0);
    {
        void *blk = NULL;
        pager_r[58] = (x86_arena_claim(X86_ARENA_ID_EGA, 1, 16384u, &blk) == 0);
        /* The claim really lands in the donated extent -- an arena that grew
           its byte count without the memory being there would pass every
           check above. */
        pager_r[59] = (blk != NULL
                       && (uint8_t *)blk >= test_ram + PGT_MEM_OFF
                       && (uint8_t *)blk <  test_ram + PGT_MEM_OFF
                                            + X86_PG_POOL_BYTES(5));
        /* Reclaiming while the display holds it must FAIL, not take the pages
           out from under the blitter. */
        uint32_t rb0 = x86_pg_reclaim_busy;
        pager_r[60] = (x86_pager_reclaim_from_arena() != 0);
        pager_r[61] = x86_pg_reclaim_busy - rb0;         /* 1 */
        pager_r[62] = x86_pg_frames_total;               /* still 1 */
        x86_arena_release(X86_ARENA_ID_EGA);
    }
    /* Released: it comes back, and guest RAM is whole again. */
    pager_r[63] = (x86_pager_reclaim_from_arena() == 0);
    pager_r[64] = x86_pg_frames_total;                   /* 5 */
    pager_r[65] = x86_arena_bytes;                       /* 0 */
    pager_r[66] = x86_pg_donated;                        /* 0 */
    /* One extent again, not two: a mode change donates and reclaims every time
       0Dh comes and goes, and without the merge the pool would fragment into
       its four slots and refuse to take its own memory back. */
    pager_r[67] = (x86_pager_donate_to_arena(8192u) == 16384u);
    pager_r[68] = (x86_pager_reclaim_from_arena() == 0);
    pager_r[69] = (x86_pager_donate_to_arena(8192u) == 16384u);
    pager_r[70] = (x86_pager_reclaim_from_arena() == 0);
    pager_r[71] = x86_pg_frames_total;                   /* still 5 */

    /*
     * ---- THE RESERVE IS THE WORKING SET, NOT A CARD SIZE -------------------
     *
     * The KEEN4 wedge, scaled to what test_ram can hold: 8 frames, a 6-page
     * dirty working set, and a donation that asks for everything. The pool is
     * small and the numbers are not KEEN4's, but the RATIO is and so is the
     * failure -- a reserve under the working set turns every pass round it
     * into pagefile writes, which cost nothing here and up to 433 ms each on
     * silicon. See pager_donate_working_set().
     */
    pager_r[72] = pager_donate_working_set(8u, 6u, 6u, 200000u);   /* 0 */
    pager_r[73] = x86_pg_frames_total;                             /* 8 */
    /* THE NEGATIVE CONTROL, in the test rather than in a reviewer's head: the
       same pool and the same working set, with the reserve set BELOW it the
       way the shipping constant used to be. If this reads 0 the arm above is
       measuring nothing. */
    pager_r[74] = (pager_donate_working_set(8u, 6u, 4u, 200000u) > 0u);  /* 1 */
    pager_r[75] = (x86_pg_frames_total < 6u);                      /* 1 */
    /*
     * And the SHIPPING constant against the title that reaches this path. This
     * is the check that was absent: everything above passed with
     * X86_PG_DONATE_RESERVE at 100 because nothing compared it to the peak
     * recorded three paragraphs away from it in x86_pager.h.
     */
    pager_r[76] = (X86_PG_DONATE_RESERVE >= KEEN4_PEAK_FRAMES);    /* 1 */

    pager_lend_arm();
    pager_price_arm();
    pager_sweep_arm();
    pager_policy_arms();

    x86_pager_set_backing(NULL, NULL);
    x86_pager_set_donate_reserve(X86_PG_DONATE_RESERVE);
    for (uint32_t i = 0; i < PGT_PAGES; i++)
        guest_page_table[PGT_FIRST + i] = FOLD_INVALID;
    x86_arena_reset();
    x86_pager_reset();
}

/* ==========================================================================
 * THE HMA, AND WHO OWNS IT ACROSS AN A20 TOGGLE.
 *
 * x86_mem_wrap_1mb() used to write FOLD_INVALID over the sixteen pages at 1 MB
 * whenever the gate was OPEN -- the HMA existed as an address range and as
 * nothing else. Two shipped titles stop exactly there: DOS4GW's memory hunt
 * opens A20 itself and reads through ES=0xFFFF, and Mortal Kombat's C runtime
 * runs the classic wrap test (REPE CMPSW against FFFF:0030) which on a 286+
 * with the gate open REQUIRES the two locations to differ. Both took
 * X86_EXIT_MEM_FAULT.
 *
 * What is graded here is not "the HMA is readable" -- that is one arm of six.
 * It is the OWNERSHIP RULE, which is the part that corrupts memory silently if
 * it is wrong:
 *
 *   gate OPEN    the sixteen pages are the pager's, through the same second
 *                window EMS uses. Ordinary pageable pages, filled from the
 *                ZERO tier on first touch, evictable, NOT pinned.
 *   gate MASKED  the ALIAS is the truth and the pager may not touch those
 *                entries at all -- not even to unmap a page it is evicting.
 *                The frames keep their HMA data behind the alias.
 *   reopened     every page that was resident goes back to ITS OWN frame.
 *
 * A guest that writes the HMA, masks A20 and reads low memory must see the
 * ALIAS. Getting that backwards is not a fault, it is wrong data, so the arm
 * that grades it reads a byte the two stories disagree about.
 *
 * AND THE SEAM APPLIES INSIDE THE HMA. Sixteen pages in FAULT order are
 * sixteen unrelated frames, so a 16-bit access straddling a boundary inside
 * the window is exactly docs/10's defect. The 1 MB line ITSELF is the other
 * half: page 255 is a FIXED mapping with no slack of its own, so a straddle
 * there is REFUSED and counted in x86_seam_overflow rather than served -- the
 * honest degradation, and the arm below proves the counter moves rather than
 * the access being silently wrong.
 * ========================================================================== */
#define HMA_FRAMES 4u

static uint32_t hma_run(const uint8_t *prog, uint32_t len)
{
    memcpy(test_ram, prog, len);
    memset(&cpu_state_dtcm, 0, sizeof(cpu_state_dtcm));
    cpu_state_dtcm.sp_wrap = X86_SP_WRAP_16;
    for (int i = 0; i < 6; i++)
        cpu_state_dtcm.segs[i].limit = 0xFFFFFFFF;
    cpu_state_dtcm.pit_reload = 0xFFFFFFFF;
    cpu_state_dtcm.pit_counter = 0xFFFFFFFF;
    x86_cpu_interp_asm();
    return cpu_state_dtcm.exit_reason;
}

static void hma_test_run(void)
{
    for (uint32_t i = 0; i < 32; i++)
        hma_r[i] = 0;

    /* A machine at boot: gate masked, low memory identity-mapped, nothing
       above the HMA mapped at all. */
    x86_io.a20_open = 0;
    x86_io.kbd_cmd = 0;
    x86_io.port92 = 0;
    for (uint32_t i = X86_HMA_FIRST_PAGE; i < FOLD_ENTRIES; i++)
        guest_page_table[i] = FOLD_INVALID;

    x86_pager_reset();
    x86_livemap_clear();
    pgf_first_slot = X86_HMA_FIRST_PAGE;
    pgf_writes = pgf_reads = pgf_fail = 0;
    x86_pager_set_backing(pgf_read, pgf_write);
    /* Low memory stays the harness's fixed identity mapping; only the HMA is
       the pager's here, which is what the shipping wiring does too (the 640 KB
       window is x86_pager_own()'s and is not what this arm is about). */
    x86_pager_add_frames(test_ram + PGT_MEM_OFF, X86_PG_POOL_BYTES(HMA_FRAMES));
    x86_mem_wrap_1mb();

    uint32_t fw0 = x86_pg_faults_w, fz0 = x86_pg_fill_zero;

    /*
     *   MOV AL,11h / MOV [200h],AL      the low-memory marker -- and it is at
     *                                   0x200 because that is the byte
     *                                   0x100200 ALIASES ONTO when the gate is
     *                                   masked. The two arms must name the
     *                                   same byte through the two routes or
     *                                   the corruption arm grades nothing.
     *   MOV AL,2   / OUT 92h,AL         open the gate
     *   MOV AX,0FFFFh / MOV ES,AX
     *   MOV AL,22h / MOV ES:[210h],AL   linear 0x100200 -- the HMA
     *   MOV AL,ES:[210h] / MOV [201h],AL read it back
     *   HLT
     */
    static const uint8_t prog_open[] = {
        0xB0, 0x11,  0xA2, 0x00, 0x02,
        0xB0, 0x02,  0xE6, 0x92,
        0xB8, 0xFF, 0xFF,  0x8E, 0xC0,
        0xB0, 0x22,  0x26, 0xA2, 0x10, 0x02,
        0x26, 0xA0, 0x10, 0x02,  0xA2, 0x01, 0x02,
        0xF4,
    };
    hma_r[0] = hma_run(prog_open, sizeof(prog_open));      /* 6 = HLT, not 5 */
    hma_r[1] = test_ram[0x201];                            /* 0x22: it stuck */
    /* THE CORRUPTION ARM. If the HMA were still aliased with the gate OPEN,
       this byte would now be 0x22 instead of the 0x11 the guest wrote. */
    hma_r[2] = test_ram[0x200];                            /* 0x11 */
    hma_r[3] = x86_pg_faults_w - fw0;                      /* 1 */
    hma_r[4] = x86_pg_fill_zero - fz0;                     /* 1: ZERO tier */
    hma_r[5] = x86_pg_resident;                            /* 1 */
    hma_r[6] = (guest_page_table[X86_HMA_FIRST_PAGE] != FOLD_INVALID);
    hma_r[7] = x86_a20_state;                              /* 1 */

    /*
     * Mask the gate again. The alias must be back -- and a write through it
     * must land in LOW memory, not in the HMA frame sitting behind it.
     *
     *   MOV AL,0 / OUT 92h,AL
     *   MOV AX,0FFFFh / MOV ES,AX
     *   MOV AL,ES:[210h] / MOV [202h],AL    must read 0x11, the ALIAS
     *   MOV AL,33h / MOV ES:[210h],AL       write through the alias
     *   MOV AL,[200h] / MOV [203h],AL       must read 0x33: it went to low RAM
     *   HLT
     */
    fw0 = x86_pg_faults_w;
    static const uint8_t prog_mask[] = {
        0xB0, 0x00,  0xE6, 0x92,
        0xB8, 0xFF, 0xFF,  0x8E, 0xC0,
        0x26, 0xA0, 0x10, 0x02,  0xA2, 0x02, 0x02,
        0xB0, 0x33,  0x26, 0xA2, 0x10, 0x02,
        0xA0, 0x00, 0x02,  0xA2, 0x03, 0x02,
        0xF4,
    };
    hma_r[8]  = hma_run(prog_mask, sizeof(prog_mask));     /* 6 = HLT */
    hma_r[9]  = test_ram[0x202];                           /* 0x11 -- the ALIAS */
    hma_r[10] = test_ram[0x203];                           /* 0x33 */
    hma_r[11] = x86_pg_faults_w - fw0;                     /* 0: nothing faulted */
    hma_r[12] = x86_pg_resident;                           /* 1: the frame stays */

    /*
     * Reopen. The HMA page goes back to ITS OWN frame with the byte still in
     * it -- not refilled, not lost, and not the 0x33 the alias took.
     *
     *   MOV AL,2 / OUT 92h,AL / ES=0FFFFh / MOV AL,ES:[210h] / MOV [204h],AL
     */
    fz0 = x86_pg_fill_zero;
    static const uint8_t prog_reopen[] = {
        0xB0, 0x02,  0xE6, 0x92,
        0xB8, 0xFF, 0xFF,  0x8E, 0xC0,
        0x26, 0xA0, 0x10, 0x02,  0xA2, 0x04, 0x02,
        0xF4,
    };
    hma_r[13] = hma_run(prog_reopen, sizeof(prog_reopen));
    hma_r[14] = test_ram[0x204];                           /* 0x22, still */
    hma_r[15] = x86_pg_fill_zero - fz0;                    /* 0: never refilled */
    hma_r[16] = test_ram[0x200];                           /* 0x33 -- low RAM kept
                                                              what the alias wrote */

    /*
     * THE SEAM, INSIDE THE HMA. A 16-bit access at linear 0x100FFF spans pages
     * 256 and 257, which hold two unrelated frames (frames come off the free
     * list from the top, so 257's host is BELOW 256's -- genuinely not
     * contiguous, which is the only condition under which the seam is visible).
     *
     *   ES=0FFFFh / MOV AX,1234h / MOV ES:[100Fh],AX     -> 0x100FFF
     *   MOV AX,0 / MOV AX,ES:[100Fh] / MOV [205h],AX
     *   MOV AL,ES:[1010h] / MOV [207h],AL                -> 0x101000, page 257
     */
    uint32_t s0 = x86_seam_syncs, o0 = x86_seam_overflow;
    static const uint8_t prog_seam[] = {
        0xB8, 0xFF, 0xFF,  0x8E, 0xC0,
        0xB8, 0x34, 0x12,  0x26, 0xA3, 0x0F, 0x10,
        0xB8, 0x00, 0x00,  0x26, 0xA1, 0x0F, 0x10,  0xA3, 0x05, 0x02,
        0x26, 0xA0, 0x10, 0x10,  0xA2, 0x07, 0x02,
        0xF4,
    };
    hma_r[17] = hma_run(prog_seam, sizeof(prog_seam));
    hma_r[18] = (uint32_t)(test_ram[0x205] | (test_ram[0x206] << 8)); /* 0x1234 */
    /* The high byte physically in the NEXT page's frame, read back through a
       separate byte access: a straddle "served" out of the low frame's slack
       and never pushed would pass the arm above and fail this one. */
    hma_r[19] = test_ram[0x207];                           /* 0x12 */
    hma_r[20] = (x86_seam_syncs > s0);                     /* it was SERVED */
    hma_r[21] = x86_seam_overflow - o0;                    /* 0: and not refused */
    hma_r[22] = x86_pg_resident;                           /* 2 */

    /*
     * THE 1 MB LINE ITSELF. Page 255 is a FIXED mapping on the real machine
     * (BIOS/open-bus), so it has no slack of its own and its neighbour is not
     * the seam's to write. A 16-bit read at 0xFFFFF is therefore REFUSED and
     * COUNTED -- the honest degradation docs/10 specifies, and the arm exists
     * so that "counted" is a fact rather than an assumption.
     */
    guest_page_table[255] = FOLD_K((uint32_t)test_ram + 100u * 4096u, 255);
    test_ram[100u * 4096u + 0xFFFu] = 0xA5;
    o0 = x86_seam_overflow;
    static const uint8_t prog_line[] = {
        0xB8, 0x00, 0xF0,  0x8E, 0xC0,
        0x26, 0xA1, 0xFF, 0xFF,  0xA3, 0x08, 0x02,
        0xF4,
    };
    hma_r[23] = hma_run(prog_line, sizeof(prog_line));     /* 6 = HLT, degraded */
    hma_r[24] = x86_seam_overflow - o0;                    /* 1: refused, LOUDLY */
    hma_r[25] = test_ram[0x208];                           /* 0xA5: the low byte
                                                              is still right */

    /* The window itself, asked directly. Open: the HMA is ours. Masked: it is
       not, and a fault there is x86_pg_unmapped, not a frame. */
    hma_r[26] = (x86_pager_fault(0x101000u, 0) != 0);      /* 1 */
    x86_a20_set(0);
    uint32_t um0 = x86_pg_unmapped;
    hma_r[27] = (x86_pager_fault(0x101000u, 0) == 0);      /* 1 */
    hma_r[28] = x86_pg_unmapped - um0;                     /* 1 */
    /* And the alias survived every one of those transitions. */
    hma_r[29] = (guest_page_table[X86_HMA_FIRST_PAGE]
                 == guest_page_table[0] - (X86_HMA_FIRST_PAGE << FOLD_SHIFT));

    /* Put the machine back the way the rest of the harness expects it. */
    guest_page_table[255] = FOLD_INVALID;
    x86_pager_reset();
    x86_livemap_clear();
    x86_pager_set_backing(NULL, NULL);
    for (uint32_t i = X86_HMA_FIRST_PAGE; i < FOLD_ENTRIES; i++)
        guest_page_table[i] = FOLD_INVALID;
    x86_mem_wrap_1mb();
    hma_r[30] = x86_io.a20_open;                           /* 0 */
    hma_r[31] = x86_a20_state;                             /* 0 */
}


/* ===========================================================================
 * XMS, driven by GUEST CODE doing the real sequence.
 *
 * INT 2Fh AX=4300h -> AX=4310h -> CALL FAR the entry point -> allocate -> move
 * a pattern up -> move it back down -> free -> query. Nothing here calls
 * x86_xms_control() directly, because the thing most likely to be wrong is not
 * the arithmetic inside a function -- it is the entry point being a real
 * address with a stub that returns by RETF, and a guest is the only witness to
 * that.
 *
 * THE BUFFERS STRADDLE A GRANULE BOUNDARY, IN BOTH DIRECTIONS, and they are in
 * PAGER-OWNED pages whose frames are primed OUT OF ORDER on purpose. `host =
 * lin + k` with one k per granule, so with the frames shuffled guest page N+1
 * is genuinely not the host memory after page N -- which is the only condition
 * under which the seam can be seen at all (see the seam arm's note below on why
 * every other tier-1 fold hides it). The source of the up-move spans one
 * boundary and the destination of the down-move spans another.
 *
 * The store is a plain RAM buffer standing in for the pagefile, exactly as the
 * pager arm's pgf_read/pgf_write do, and for the same reason: the whole
 * interface is provable with no card, no FatFs and no firmware.
 * ===========================================================================
 */
volatile uint32_t run_xms_flag = 0;
volatile uint32_t xms_r[64];

/* Reuses the pagefile buffer's 32 KB -- the arms never run at the same time,
   and test_ram has no spare region (it is 752 KB and fully spoken for). */
#define XMS_STORE_OFF  PGF_OFF
#define XMS_STORE_KB   32u
#define XMS_STORE_BYTES (XMS_STORE_KB * 1024u)

static uint32_t xmsb_opens, xmsb_fail;
/* Yields between the pieces of a move (x86_xms_set_yield); test_xms.py
   reads it. With XMS_IO_PIECE 16 every 64-byte move is four pieces. */
volatile uint32_t xmsb_yields;
static void xmsb_yield(void)      { xmsb_yields++; }
static int xmsb_open(int write)   { (void)write; xmsb_opens++; return 0; }
static void xmsb_close(void)      { }
static int xmsb_read(uint32_t off, void *dst, uint32_t bytes)
{
    if (off > XMS_STORE_BYTES || XMS_STORE_BYTES - off < bytes)
        { xmsb_fail++; return -1; }
    memcpy(dst, test_ram + XMS_STORE_OFF + off, bytes);
    return 0;
}
static int xmsb_write(uint32_t off, const void *src, uint32_t bytes)
{
    if (off > XMS_STORE_BYTES || XMS_STORE_BYTES - off < bytes)
        { xmsb_fail++; return -1; }
    memcpy(test_ram + XMS_STORE_OFF + off, src, bytes);
    return 0;
}

#define XMS_CODE_A   0x3000u
#define XMS_CODE_B   0x3100u
#define XMS_CODE_C   0x3800u
#define XMS_RES      0x3200u        /* guest result words */
#define XMS_ENTRY    0x3300u        /* the far pointer the guest CALLs         */
#define XMS_S1       0x3310u        /* move: conventional -> XMS               */
#define XMS_S2       0x3330u        /* move: XMS -> conventional               */
#define XMS_S3       0x3350u        /* the two moves that must FAIL            */

/* The guest buffers. 0xC0FE0 runs into page 0xC1, 0xC2FE0 into page 0xC3. */
#define XMS_SRC_LIN  0xC0FE0u
#define XMS_DST_LIN  0xC2FE0u
#define XMS_PAT_LEN  64u

static const uint8_t xms_code_a[] = {
    0xB8, 0x00, 0x43,             /* MOV AX,4300h                            */
    0xCD, 0x2F,                   /* INT 2Fh    -- detect                    */
    0xA3, 0x00, 0x32,             /* MOV [3200],AX   r0: AL must be 80h      */
    0xB8, 0x10, 0x43,             /* MOV AX,4310h                            */
    0xCD, 0x2F,                   /* INT 2Fh    -- get the entry point       */
    0x89, 0x1E, 0x00, 0x33,       /* MOV [3300],BX   the far pointer we CALL */
    0x8C, 0x06, 0x02, 0x33,       /* MOV [3302],ES                           */
    0x8C, 0x06, 0x02, 0x32,       /* MOV [3202],ES   r1                      */
    0x89, 0x1E, 0x04, 0x32,       /* MOV [3204],BX   r2                      */
    0xB4, 0x00,                   /* MOV AH,00h -- version                   */
    0xFF, 0x1E, 0x00, 0x33,       /* CALL FAR [3300]                         */
    0xA3, 0x06, 0x32,             /* r3: 0200h                               */
    0x89, 0x16, 0x08, 0x32,       /* r4: HMA flag, 0                         */
    0xB4, 0x08,                   /* MOV AH,08h -- free memory BEFORE        */
    0xFF, 0x1E, 0x00, 0x33,
    0xA3, 0x0A, 0x32,             /* r5: largest KB                          */
    0x89, 0x16, 0x0C, 0x32,       /* r6: total KB                            */
    0xB4, 0x09,                   /* MOV AH,09h -- allocate 8 KB             */
    0xBA, 0x08, 0x00,
    0xFF, 0x1E, 0x00, 0x33,
    0xA3, 0x0E, 0x32,             /* r7: 1                                   */
    0x89, 0x16, 0x10, 0x32,       /* r8: the handle                          */
    0x89, 0x16, 0x1A, 0x33,       /* patch S1 destination handle             */
    0x89, 0x16, 0x34, 0x33,       /* patch S2 source handle                  */
    0xB4, 0x0B,                   /* MOV AH,0Bh -- move UP                   */
    0xBE, 0x10, 0x33,             /* MOV SI,3310h                            */
    0xFF, 0x1E, 0x00, 0x33,
    0xA3, 0x12, 0x32,             /* r9: 1                                   */
    0x88, 0x1E, 0x14, 0x32,       /* r10: BL, 0                              */
    0xB4, 0x0B,                   /* MOV AH,0Bh -- move DOWN                 */
    0xBE, 0x30, 0x33,             /* MOV SI,3330h                            */
    0xFF, 0x1E, 0x00, 0x33,
    0xA3, 0x16, 0x32,             /* r11: 1                                  */
    0x88, 0x1E, 0x18, 0x32,       /* r12: BL, 0                              */
    0xB4, 0x0E,                   /* MOV AH,0Eh -- handle information        */
    0x8B, 0x16, 0x10, 0x32,
    0xFF, 0x1E, 0x00, 0x33,
    0xA3, 0x1A, 0x32,             /* r13: 1                                  */
    0x89, 0x1E, 0x1C, 0x32,       /* r14: BH locks, BL free handles          */
    0x89, 0x16, 0x1E, 0x32,       /* r15: block size, 8 KB                   */
    0xB4, 0x08,                   /* MOV AH,08h -- free memory WHILE held    */
    0xFF, 0x1E, 0x00, 0x33,
    0xA3, 0x20, 0x32,             /* r16                                     */
    0x89, 0x16, 0x22, 0x32,       /* r17                                     */
    0xB4, 0x03,                   /* MOV AH,03h -- global enable A20         */
    0xFF, 0x1E, 0x00, 0x33,
    0xB4, 0x07,                   /* MOV AH,07h -- query A20                 */
    0xFF, 0x1E, 0x00, 0x33,
    0xA3, 0x24, 0x32,             /* r18: 1                                  */
    0xB4, 0x04,                   /* MOV AH,04h -- global disable A20        */
    0xFF, 0x1E, 0x00, 0x33,
    0xB4, 0x07,
    0xFF, 0x1E, 0x00, 0x33,
    0xA3, 0x26, 0x32,             /* r19: 0                                  */
    0xF4,                         /* HLT                                     */
};

/* Phase B: the SAME down-move again, after the host has corrupted one byte of
   the store. The negative control -- it must come back different. */
static const uint8_t xms_code_b[] = {
    0xB4, 0x0B,
    0xBE, 0x30, 0x33,
    0xFF, 0x1E, 0x00, 0x33,
    0xA3, 0x28, 0x32,             /* r20: still reports success              */
    0xF4,
};

/* Phase C: the refusals, then free, then the queries that must show the memory
   come back, then an allocation bigger than the store. */
static const uint8_t xms_code_c[] = {
    0xC7, 0x06, 0x50, 0x33, 0x03, 0x00,   /* S3 length = 3 -- ODD           */
    0xB4, 0x0B,
    0xBE, 0x50, 0x33,
    0xFF, 0x1E, 0x00, 0x33,
    0xA3, 0x2A, 0x32,             /* r21: 0                                  */
    0x88, 0x1E, 0x2C, 0x32,       /* r22: A7h invalid length                 */
    0xC7, 0x06, 0x50, 0x33, 0x40, 0x00,   /* S3 length = 64                  */
    0xC7, 0x06, 0x54, 0x33, 0x09, 0x00,   /* S3 source handle = 9, unissued  */
    0xB4, 0x0B,
    0xBE, 0x50, 0x33,
    0xFF, 0x1E, 0x00, 0x33,
    0xA3, 0x2E, 0x32,             /* r23: 0                                  */
    0x88, 0x1E, 0x30, 0x32,       /* r24: A3h invalid source handle          */
    0xB4, 0x0C,                   /* MOV AH,0Ch -- lock and get alias        */
    0x8B, 0x16, 0x10, 0x32,
    0xFF, 0x1E, 0x00, 0x33,
    0xA3, 0x80, 0x32,             /* r40: AX success                         */
    0x89, 0x16, 0x82, 0x32,       /* r41: alias high                         */
    0x89, 0x1E, 0x84, 0x32,       /* r42: alias low                          */
    0x8B, 0x16, 0x10, 0x32,
    0xB4, 0x0E, 0xFF, 0x1E, 0x00, 0x33,
    0x89, 0x1E, 0x86, 0x32,       /* r43: locks/free                         */
    0xC7, 0x06, 0x50, 0x33, 0x40, 0x00,
    0xC7, 0x06, 0x54, 0x33, 0x01, 0x00, /* locked move source = handle 1 */
    0xB4, 0x0B, 0xBE, 0x50, 0x33, 0xFF, 0x1E, 0x00, 0x33,
    0xA3, 0x88, 0x32,             /* locked move AX                         */
    0x88, 0x1E, 0x8A, 0x32,       /* locked move BL                         */
    0x8B, 0x16, 0x10, 0x32,
    0xB4, 0x0D, 0xFF, 0x1E, 0x00, 0x33,
    0xA3, 0x8C, 0x32,             /* r46: unlock succeeded                 */
    0xB4, 0x0C, 0x8B, 0x16, 0x10, 0x32,
    0xFF, 0x1E, 0x00, 0x33,
    0xA3, 0x8E, 0x32,             /* r47: relock succeeded                 */
    0x8B, 0x16, 0x10, 0x32,
    0xB4, 0x0D, 0xFF, 0x1E, 0x00, 0x33,
    0xB4, 0x0A,                   /* MOV AH,0Ah -- free                      */
    0x8B, 0x16, 0x10, 0x32,
    0xFF, 0x1E, 0x00, 0x33,
    0xA3, 0x36, 0x32,             /* r27: 1                                  */
    0xB4, 0x08,                   /* MOV AH,08h -- free memory AFTER         */
    0xFF, 0x1E, 0x00, 0x33,
    0xA3, 0x38, 0x32,             /* r28: largest, back to the whole store   */
    0x89, 0x16, 0x3A, 0x32,       /* r29: total                              */
    0xB4, 0x09,                   /* MOV AH,09h -- ask for more than exists  */
    0xBA, 0x00, 0x10,             /* MOV DX,4096                             */
    0xFF, 0x1E, 0x00, 0x33,
    0xA3, 0x3C, 0x32,             /* r30: 0                                  */
    0x88, 0x1E, 0x3E, 0x32,       /* r31: A0h all extended memory allocated  */
    0xF4,
};

/* Phase P (2026-12-21): the RESUMABLE move (x86_xms.c, "A MOVE THAT LETS THE
   MUSIC PLAY"). The host's pause callback says yes after every piece, so with
   IF set each 64-byte move stops three times and is picked up again by the
   re-executed stub; with IF clear (P2) it must never stop. Its own handle, and
   run last, so the counters every check above reads are untouched. */
#define XMS_CODE_P1  0x3A00u
#define XMS_CODE_P2  0x3A80u
static const uint8_t xms_code_p1[] = {
    0xB4, 0x09, 0xBA, 0x08, 0x00,         /* AH=09h, 8 KB                    */
    0xFF, 0x1E, 0x00, 0x33,
    0x89, 0x16, 0x96, 0x32,               /* keep the handle                 */
    0x89, 0x16, 0x1A, 0x33,               /* S1 destination handle           */
    0x89, 0x16, 0x34, 0x33,               /* S2 source handle                */
    0xFB,                                 /* STI: the move may stop          */
    0xB4, 0x0B, 0xBE, 0x10, 0x33, 0xFF, 0x1E, 0x00, 0x33,
    0xA3, 0x90, 0x32,                     /* up: AX                          */
    0xB4, 0x0B, 0xBE, 0x30, 0x33, 0xFF, 0x1E, 0x00, 0x33,
    0xA3, 0x92, 0x32,                     /* down: AX                        */
    0xF4,
};
static const uint8_t xms_code_p2[] = {
    0xFA,                                 /* CLI: the move must not stop     */
    0xB4, 0x0B, 0xBE, 0x30, 0x33, 0xFF, 0x1E, 0x00, 0x33,
    0xA3, 0x94, 0x32,
    0xB4, 0x0A, 0x8B, 0x16, 0x96, 0x32,   /* free the handle                 */
    0xFF, 0x1E, 0x00, 0x33,
    0xF4,
};
static int xmsb_pause(void) { return 1; }

static void xms_put32(uint32_t off, uint32_t v)
{
    test_ram[off + 0] = (uint8_t)v;
    test_ram[off + 1] = (uint8_t)(v >> 8);
    test_ram[off + 2] = (uint8_t)(v >> 16);
    test_ram[off + 3] = (uint8_t)(v >> 24);
}
static void xms_put16(uint32_t off, uint16_t v)
{
    test_ram[off + 0] = (uint8_t)v;
    test_ram[off + 1] = (uint8_t)(v >> 8);
}

/* Fault a page in, in an order the caller chooses. Frames are handed out in
   FAULT order, so this is how the shuffle is arranged. */
static void xms_prime(uint32_t lin)
{
    uint8_t *p = (uint8_t *)x86_guest_ptr(lin, 1);
    if (p)
        *p = 0;
}

static void xms_test_run(void)
{
    static const uint8_t hle_vectors[] = {
        0x08, 0x09, 0x10, 0x11, 0x12, 0x15, 0x16, 0x1A, 0x20, 0x21, 0x2F,
    };
    uint8_t pat[XMS_PAT_LEN], got[XMS_PAT_LEN];

    /* The bare-metal harness's identity RAM ends below 1 MB. The XMS linear
       alias lives at 8 MB, so direct it into the same RAM-backed store used by
       the XMS callbacks for this test arm. */
    for (uint32_t i = 0; i < 64; i++)
        xms_r[i] = 0;

    /* ---- the store, and the guest pages the moves run against ---------- */
    memset(test_ram + XMS_STORE_OFF, 0xEE, XMS_STORE_BYTES);
    xmsb_opens = xmsb_fail = 0;
    xmsb_yields = 0;
    x86_xms_set_backing(xmsb_open, xmsb_close, xmsb_read, xmsb_write,
                        XMS_STORE_KB);
    x86_xms_set_yield(xmsb_yield);

    x86_pager_reset();
    x86_pager_set_backing(NULL, NULL);    /* four frames, four pages: no
                                             eviction is possible, so nothing
                                             can reach the store but XMS */
    x86_livemap_clear();
    x86_pager_own(PGT_FIRST, PGT_PAGES);
    for (uint32_t i = 0; i < XMS_STORE_BYTES / X86_PG_SIZE; i++) {
        uint32_t lin_page = (8u * 1024u * 1024u) / X86_PG_SIZE + i;
        guest_page_table[lin_page] = FOLD_K((uint32_t)(test_ram + XMS_STORE_OFF)
                                             + i * X86_PG_SIZE, lin_page);
    }
    x86_pager_own_aux(8u * 1024u * 1024u / X86_PG_SIZE,
                      XMS_STORE_BYTES / X86_PG_SIZE);
    x86_pager_add_frames(test_ram + PGT_MEM_OFF, X86_PG_POOL_BYTES(4));
    for (uint32_t i = 0; i < PGT_PAGES; i++)
        guest_page_table[PGT_FIRST + i] = FOLD_INVALID;

    /* OUT OF ORDER, deliberately: 0xC1 before 0xC0 and 0xC3 before 0xC2, so
       each buffer's second granule sits BELOW its first in host memory. */
    xms_prime(0xC1000u);
    xms_prime(0xC0000u);
    xms_prime(0xC3000u);
    xms_prime(0xC2000u);
    /* The premise this whole arm rests on, asserted rather than assumed. */
    xms_r[32] = (guest_page_table[0xC0] != guest_page_table[0xC1]
                 && guest_page_table[0xC2] != guest_page_table[0xC3]);

    for (uint32_t i = 0; i < XMS_PAT_LEN; i++)
        pat[i] = (uint8_t)(i * 7u + 3u);
    memset(got, 0, sizeof(got));
    x86_guest_copy_in(XMS_SRC_LIN, pat, XMS_PAT_LEN);
    x86_guest_copy_in(XMS_DST_LIN, got, XMS_PAT_LEN);

    /* ---- low memory: the stubs, the structures, the code --------------- */
    memset(test_ram + XMS_RES, 0, 0x180);
    x86_video_init(cga_test_vram, cga_test_palette);
    x86_video_set_aperture(vga_test_aperture, vga_test_pal);
    x86_bios_init();
    x86_hle_install(hle_vectors, sizeof(hle_vectors));

    /* S1: 64 bytes, conventional 0xC0FE:0000 -> handle (patched), offset 0. */
    xms_put32(XMS_S1 + 0,  XMS_PAT_LEN);
    xms_put16(XMS_S1 + 4,  0);
    xms_put32(XMS_S1 + 6,  ((XMS_SRC_LIN >> 4) << 16));
    xms_put16(XMS_S1 + 10, 0);
    xms_put32(XMS_S1 + 12, 0);
    /* S2: 64 bytes, handle (patched) offset 0 -> conventional 0xC2FE:0000. */
    xms_put32(XMS_S2 + 0,  XMS_PAT_LEN);
    xms_put16(XMS_S2 + 4,  0);
    xms_put32(XMS_S2 + 6,  0);
    xms_put16(XMS_S2 + 10, 0);
    xms_put32(XMS_S2 + 12, ((XMS_DST_LIN >> 4) << 16));
    /* S3: filled in by the guest for each refusal it provokes. */
    memset(test_ram + XMS_S3, 0, 16);
    xms_put32(XMS_S3 + 12, ((XMS_DST_LIN >> 4) << 16));

    memcpy(&test_ram[XMS_CODE_A], xms_code_a, sizeof(xms_code_a));
    memcpy(&test_ram[XMS_CODE_B], xms_code_b, sizeof(xms_code_b));
    memcpy(&test_ram[XMS_CODE_C], xms_code_c, sizeof(xms_code_c));

    uint32_t a20_0 = x86_a20_changes;

    /* ---- phase A ------------------------------------------------------- */
    kbd_test_reset_cpu(XMS_CODE_A);
    xms_r[33] = 0;
    if (kbd_test_run_to_halt() != X86_EXIT_HALT)
        return;                            /* every result stays 0: LOUD */

    /* THE ASSERTION THIS ARM EXISTS FOR: the pattern went up and came back
       down byte for byte, across a granule boundary at each end. */
    x86_guest_copy_out(got, XMS_DST_LIN, XMS_PAT_LEN);
    xms_r[33] = (memcmp(got, pat, XMS_PAT_LEN) == 0);
    /* And nothing outside the 64 bytes was written -- a move that overran its
       block would pass the compare above and still be wrong. */
    {
        int clean = 1;
        for (uint32_t i = XMS_PAT_LEN; i < 256u; i++)
            if (test_ram[XMS_STORE_OFF + i] != 0xEE)
                clean = 0;
        xms_r[44] = clean;
    }

    /* ---- phase B: the negative control --------------------------------- */
    /* One byte of the store, flipped. If the compare in xms_r[33] is real,
       the same move must now bring back something that does NOT match. */
    test_ram[XMS_STORE_OFF + 40] ^= 0xFF;
    kbd_test_reset_cpu(XMS_CODE_B);
    if (kbd_test_run_to_halt() == X86_EXIT_HALT) {
        x86_guest_copy_out(got, XMS_DST_LIN, XMS_PAT_LEN);
        xms_r[34] = (memcmp(got, pat, XMS_PAT_LEN) != 0);
    }

    test_ram[XMS_STORE_OFF + 40] ^= 0xFF;

    /* ---- phase C ------------------------------------------------------- */
    kbd_test_reset_cpu(XMS_CODE_C);
    (void)kbd_test_run_to_halt();

    /*
     * THE SECOND NEGATIVE CONTROL, and it is the bug this implementation had to
     * avoid: resolve ONE host pointer for the whole 64 bytes and memcpy through
     * it, exactly as `memcpy(guest_ram + offset, ...)` would. With the frames
     * shuffled the tail of that copy lands in another page's frame, so reading
     * the range back through the granule-aware accessor CANNOT match. If this
     * ever reports a match, the arm's fold is contiguous and every seam claim
     * above it is vacuous.
     */
    {
        uint8_t zero[XMS_PAT_LEN];
        memset(zero, 0, sizeof(zero));
        x86_guest_copy_in(XMS_DST_LIN, zero, XMS_PAT_LEN);
        uint8_t *p = (uint8_t *)x86_guest_ptr(XMS_DST_LIN, 1);
        if (p) {
            memcpy(p, pat, XMS_PAT_LEN);
            x86_guest_copy_out(got, XMS_DST_LIN, XMS_PAT_LEN);
            xms_r[35] = (memcmp(got, pat, XMS_PAT_LEN) != 0);
        }
    }

    for (uint32_t i = 0; i < 32; i++)
        xms_r[i] = (uint32_t)(test_ram[XMS_RES + i * 2]
                              | (test_ram[XMS_RES + i * 2 + 1] << 8));

    xms_r[48] = (uint16_t)(test_ram[XMS_RES + 0x80] | (test_ram[XMS_RES + 0x81] << 8));
    xms_r[49] = (uint16_t)(test_ram[XMS_RES + 0x82] | (test_ram[XMS_RES + 0x83] << 8));
    xms_r[50] = (uint16_t)(test_ram[XMS_RES + 0x84] | (test_ram[XMS_RES + 0x85] << 8));
    xms_r[51] = (uint16_t)(test_ram[XMS_RES + 0x86] | (test_ram[XMS_RES + 0x87] << 8));
    xms_r[52] = (uint16_t)(test_ram[XMS_RES + 0x88] | (test_ram[XMS_RES + 0x89] << 8));
    xms_r[53] = (uint16_t)(test_ram[XMS_RES + 0x8A] | (test_ram[XMS_RES + 0x8B] << 8));
    xms_r[54] = (uint16_t)(test_ram[XMS_RES + 0x8C] | (test_ram[XMS_RES + 0x8D] << 8));
    xms_r[55] = (uint16_t)(test_ram[XMS_RES + 0x8E] | (test_ram[XMS_RES + 0x8F] << 8));

    xms_r[36] = x86_xms_moves;
    xms_r[37] = x86_xms_move_up;
    xms_r[38] = x86_xms_move_down;
    xms_r[39] = x86_xms_io_errors + xmsb_fail;
    xms_r[40] = x86_xms_guest_errors;
    xms_r[41] = xmsb_opens;
    xms_r[42] = x86_a20_changes - a20_0;
    xms_r[43] = x86_xms_total_kb;
    xms_r[47] = x86_xms_handles_used;
    xms_r[45] = x86_xms_detects;
    xms_r[46] = x86_xms_entry_reqs;

    /* AH=10h, the upper memory block: Terminator 2's request, then one that
       no longer fits (BL=B0h and the size that does), then AH=11h. */
    {
        uint32_t save[4];
        for (int i = 0; i < 4; i++) save[i] = cpu_state_dtcm.regs[i];
        cpu_state_dtcm.regs[0] = 0x1000; cpu_state_dtcm.regs[2] = 0x0C3C;
        x86_xms_control();
        xms_r[56] = cpu_state_dtcm.regs[0] & 0xFFFF;
        xms_r[57] = cpu_state_dtcm.regs[3] & 0xFFFF;
        xms_r[58] = cpu_state_dtcm.regs[2] & 0xFFFF;
        cpu_state_dtcm.regs[0] = 0x1000; cpu_state_dtcm.regs[2] = 0x1000;
        x86_xms_control();
        xms_r[59] = cpu_state_dtcm.regs[0] & 0xFFFF;
        xms_r[60] = cpu_state_dtcm.regs[3] & 0xFF;
        xms_r[61] = cpu_state_dtcm.regs[2] & 0xFFFF;
        cpu_state_dtcm.regs[0] = 0x1100; cpu_state_dtcm.regs[2] = 0xD000;
        x86_xms_control();
        xms_r[62] = cpu_state_dtcm.regs[0] & 0xFFFF;
        x86_pager_own_aux(X86_UMB_FIRST_PAGE, 0);
        for (int i = 0; i < 4; i++) cpu_state_dtcm.regs[i] = save[i];
    }

    /* ---- phase P: the resumable move (see xms_code_p1) ------------------ */
    {
        uint32_t y0 = xmsb_yields, p0 = x86_xms_pauses, ok = 0;
        uint8_t zero[XMS_PAT_LEN];
        memset(zero, 0, sizeof(zero));
        memcpy(&test_ram[XMS_CODE_P1], xms_code_p1, sizeof(xms_code_p1));
        memcpy(&test_ram[XMS_CODE_P2], xms_code_p2, sizeof(xms_code_p2));
        x86_guest_copy_in(XMS_DST_LIN, zero, XMS_PAT_LEN);
        x86_xms_set_pause(xmsb_pause);
        kbd_test_reset_cpu(XMS_CODE_P1);
        if (kbd_test_run_to_halt() == X86_EXIT_HALT) {
            uint32_t p1 = x86_xms_pauses - p0;
            x86_guest_copy_out(got, XMS_DST_LIN, XMS_PAT_LEN);
            ok = (memcmp(got, pat, XMS_PAT_LEN) == 0);
            x86_guest_copy_in(XMS_DST_LIN, zero, XMS_PAT_LEN);
            p0 = x86_xms_pauses;
            kbd_test_reset_cpu(XMS_CODE_P2);
            if (kbd_test_run_to_halt() == X86_EXIT_HALT) {
                uint32_t p2 = x86_xms_pauses - p0;
                x86_guest_copy_out(got, XMS_DST_LIN, XMS_PAT_LEN);
                uint32_t ok2 = (memcmp(got, pat, XMS_PAT_LEN) == 0);
                uint32_t ax = (test_ram[XMS_RES + 0x90] == 1)
                            + (test_ram[XMS_RES + 0x92] == 1)
                            + (test_ram[XMS_RES + 0x94] == 1);
                xms_r[63] = (p1 & 0xFFu) | ((p2 & 0xFFu) << 8) | (ok << 16)
                          | (ok2 << 17) | (ax << 20);
            }
        }
        x86_xms_set_pause(NULL);
        x86_xms_yield_req = 0;
        xmsb_yields = y0;            /* the audio-yield check counts phase A-C */
    }

    x86_xms_set_backing(NULL, NULL, NULL, NULL, 0);
    x86_xms_set_yield(NULL);
    for (uint32_t i = 0; i < PGT_PAGES; i++)
        guest_page_table[PGT_FIRST + i] = FOLD_INVALID;
    x86_pager_reset();
}

/* ===========================================================================
 * EMS -- the MAPPED interface, driven by GUEST CODE doing the real sequence.
 *
 * x86_ems.h states the design point: XMS is a COPY interface and its bytes are
 * never in the fold table, EMS is a MAPPED one and the four windows' bytes must
 * be. This arm is the proof of the second half, and the only witness that can
 * give it is a guest executing ordinary STOSW and MOV AX,ES:[SI] against
 * E000:0000 -- nothing here calls x86_ems_int67() directly.
 *
 * THE PINNING PROPERTY IS ASSERTED, NOT ASSUMED, AND IT HAS A CONTROL. The pool
 * is twelve frames for twenty-four backing pages, so pressure MUST evict. With
 * logical page 0 mapped into window 0 its four granules are pinned and must
 * come through untouched; logical page 1 is allocated but UNMAPPED, so it is an
 * ordinary pager page and must be evicted by the same pressure. If the pin were
 * a no-op the two would behave the same, which is what makes ems_r[32] a
 * control rather than a restatement of ems_r[31].
 * ===========================================================================
 */
volatile uint32_t run_ems_flag = 0;
volatile uint32_t ems_r[83];

/* All three regions come out of the arena arm's 160 KB (512-672 KB): the arms
   never run at the same time and test_ram has no spare, which is the same
   trade the XMS arm makes with the pagefile buffer. */
#define EMS_FILL_OFF    (496u * 1024u)      /* the open-bus filler page      */
#define EMS_POOL_OFF    (512u * 1024u)
#define EMS_LENT_OFF    (440u * 1024u + 8u)
#define EMS_FRAMES      12u
#define EMS_STORE_OFF   (576u * 1024u)
#define EMS_TEST_PAGES  6u                  /* logical pages advertised      */
#define EMS_SUBS        X86_EMS_SUBPAGES
#define EMS_STORE_SLOTS (EMS_TEST_PAGES * EMS_SUBS)           /* 24 */
#define EMS_FRAME_IDX   (X86_EMS_FRAME_LIN >> 12)

static uint32_t emsb_fail;
static int emsb_read(uint32_t slot, void *dst)
{
    uint32_t i = slot - X86_EMS_BACK_PAGE;
    if (i >= EMS_STORE_SLOTS) { emsb_fail++; return -1; }
    memcpy(dst, test_ram + EMS_STORE_OFF + i * 4096u, 4096u);
    return 0;
}
static int emsb_write(uint32_t slot, const void *src)
{
    uint32_t i = slot - X86_EMS_BACK_PAGE;
    if (i >= EMS_STORE_SLOTS) { emsb_fail++; return -1; }
    memcpy(test_ram + EMS_STORE_OFF + i * 4096u, src, 4096u);
    return 0;
}

#define EMS_RES     0x5000u
#define EMS_NAME    0x4F00u
#define EMS_CODE_A  0x4000u
#define EMS_CODE_B  0x4400u
#define EMS_CODE_C  0x4600u
#define EMS_CODE_D  0x4800u
#define EMS_CODE_E  0x4A00u
#define EMS_CODE_F  0x4C00u
#define EMS_CODE_G  0x4D00u
#define EMS_CODE_F2 0x4E00u
#define EMS_CODE_F3 0x4E80u

/* ---- phase A: detect, allocate, map, WRITE THROUGH THE WINDOW, remap ----
 * Results are words at EMS_RES + 2*n; the index in each comment is that n.
 */
static const uint8_t ems_code_a[] = {
    0xB4, 0x3D, 0xB0, 0x00,             /* MOV AH,3Dh / MOV AL,0            */
    0xBA, 0x00, 0x4F,                   /* MOV DX,EMS_NAME                  */
    0xCD, 0x21,                         /* INT 21h -- open EMMXXXX0         */
    0xA3, 0x00, 0x50,                   /* 0: the DOS handle                */
    0x19, 0xC0,                         /* SBB AX,AX -- capture CF          */
    0xA3, 0x02, 0x50,                   /* 1: 0 = CF clear = it opened      */
    0xB4, 0x3E, 0x8B, 0x1E, 0x00, 0x50, /* MOV AH,3Eh / MOV BX,[handle]     */
    0xCD, 0x21,                         /* INT 21h -- close it again        */

    0xB4, 0x40, 0xCD, 0x67,             /* AH=40h manager status            */
    0x88, 0x26, 0x04, 0x50,             /* 2: status, must be 0             */
    0xB4, 0x41, 0xCD, 0x67,             /* AH=41h page frame segment        */
    0x89, 0x1E, 0x06, 0x50,             /* 3: BX -- the frame               */
    0x88, 0x26, 0x08, 0x50,             /* 4: status                        */
    0xB4, 0x42, 0xCD, 0x67,             /* AH=42h pages free / total        */
    0x89, 0x1E, 0x0A, 0x50,             /* 5: free                          */
    0x89, 0x16, 0x0C, 0x50,             /* 6: total                         */
    0xB4, 0x43, 0xBB, 0x04, 0x00,       /* AH=43h allocate 4 pages          */
    0xCD, 0x67,
    0x88, 0x26, 0x0E, 0x50,             /* 7: status                        */
    0x89, 0x16, 0x10, 0x50,             /* 8: the EMS handle                */

    /* map logical page 0 into physical window 0 */
    0xB8, 0x00, 0x44, 0xBB, 0x00, 0x00,
    0x8B, 0x16, 0x10, 0x50, 0xCD, 0x67,
    0x88, 0x26, 0x12, 0x50,             /* 9: status                        */

    /* ---- THE POINT OF THE ARM: 16 KB written with ORDINARY STORES ----
       The value at each offset is (offset & 3FFFh) ^ key, so the same loop
       verifies it in ANY window -- which is what phase C needs. 16 KB is four
       granules, so this crosses three seams in each direction. */
    0xB8, 0x00, 0xE0, 0x8E, 0xC0,       /* MOV AX,E000h / MOV ES,AX         */
    0xBF, 0x00, 0x00,                   /* MOV DI,0                         */
    0xB9, 0x00, 0x20,                   /* MOV CX,8192                      */
    0x8B, 0xC7, 0x25, 0xFF, 0x3F,       /* MOV AX,DI / AND AX,3FFFh         */
    0x35, 0x5A, 0x5A, 0xAB,             /* XOR AX,5A5Ah / STOSW             */
    0xE2, 0xF5,                         /* LOOP                             */

    /* remap the SAME window to logical page 1 and write a different key */
    0xB8, 0x00, 0x44, 0xBB, 0x01, 0x00,
    0x8B, 0x16, 0x10, 0x50, 0xCD, 0x67,
    0x88, 0x26, 0x14, 0x50,             /* 10: status                       */
    0xBF, 0x00, 0x00, 0xB9, 0x00, 0x20,
    0x8B, 0xC7, 0x25, 0xFF, 0x3F,
    0x35, 0xA3, 0xA3, 0xAB,
    0xE2, 0xF5,

    /* map logical page 0 BACK, and read it with ordinary loads */
    0xB8, 0x00, 0x44, 0xBB, 0x00, 0x00,
    0x8B, 0x16, 0x10, 0x50, 0xCD, 0x67,
    0x88, 0x26, 0x16, 0x50,             /* 11: status                       */
    0xBE, 0x00, 0x00,                   /* MOV SI,0                         */
    0xB9, 0x00, 0x20,                   /* MOV CX,8192                      */
    0xBB, 0x00, 0x00,                   /* MOV BX,0 -- the accumulator      */
    0x26, 0x8B, 0x04,                   /* MOV AX,ES:[SI]                   */
    0x8B, 0xEE, 0x81, 0xE5, 0xFF, 0x3F, /* MOV BP,SI / AND BP,3FFFh         */
    0x33, 0xC5, 0x35, 0x5A, 0x5A,       /* XOR AX,BP / XOR AX,5A5Ah         */
    0x0B, 0xD8, 0x46, 0x46,             /* OR BX,AX / INC SI / INC SI       */
    0xE2, 0xEC,                         /* LOOP                             */
    0x89, 0x1E, 0x18, 0x50,             /* 12: 0 iff every word matched     */
    0xF4,
};

/* ---- phase B: the same verify, re-run after the pool has been squeezed --- */
static const uint8_t ems_code_b[] = {
    0xB8, 0x00, 0xE0, 0x8E, 0xC0,
    0xBE, 0x00, 0x00, 0xB9, 0x00, 0x20, 0xBB, 0x00, 0x00,
    0x26, 0x8B, 0x04,
    0x8B, 0xEE, 0x81, 0xE5, 0xFF, 0x3F,
    0x33, 0xC5, 0x35, 0x5A, 0x5A,
    0x0B, 0xD8, 0x46, 0x46,
    0xE2, 0xEC,
    0x89, 0x1E, 0x1A, 0x50,             /* 13                               */
    0xF4,
};

/* ---- phase C: logical page 1 into window 1, and it must have SURVIVED ----
 * It was unmapped throughout the pressure above, so it was evicted to the
 * store and has to come back from it. That is the whole cost curve this design
 * exists for: cold pages pay, mapped ones do not.
 */
static const uint8_t ems_code_c[] = {
    0xB8, 0x01, 0x44, 0xBB, 0x01, 0x00,
    0x8B, 0x16, 0x10, 0x50, 0xCD, 0x67,
    0x88, 0x26, 0x1C, 0x50,             /* 14: status                       */
    0xB8, 0x00, 0xE0, 0x8E, 0xC0,
    0xBE, 0x00, 0x40,                   /* MOV SI,4000h -- window 1         */
    0xB9, 0x00, 0x20, 0xBB, 0x00, 0x00,
    0x26, 0x8B, 0x04,
    0x8B, 0xEE, 0x81, 0xE5, 0xFF, 0x3F,
    0x33, 0xC5, 0x35, 0xA3, 0xA3,
    0x0B, 0xD8, 0x46, 0x46,
    0xE2, 0xEC,
    0x89, 0x1E, 0x1E, 0x50,             /* 15                               */
    0xF4,
};

/* ---- phase D: the refusals, the queries, and the memory coming back ----- */
static const uint8_t ems_code_d[] = {
    0xB8, 0x04, 0x44,                   /* AH=44h AL=4 -- no such window    */
    0x8B, 0x16, 0x10, 0x50, 0xBB, 0x00, 0x00, 0xCD, 0x67,
    0x88, 0x26, 0x20, 0x50,             /* 16: 8Bh physical page out of range */
    0xB8, 0x00, 0x44,                   /* AH=44h BX=99 -- no such page     */
    0x8B, 0x16, 0x10, 0x50, 0xBB, 0x63, 0x00, 0xCD, 0x67,
    0x88, 0x26, 0x22, 0x50,             /* 17: 8Ah logical page out of range */
    0xB4, 0x4C, 0xBA, 0x09, 0x00, 0xCD, 0x67,
    0x88, 0x26, 0x24, 0x50,             /* 18: 83h invalid handle           */
    0xB4, 0x46, 0xCD, 0x67,
    0xA3, 0x26, 0x50,                   /* 19: AX -- 0032h, LIM 3.2         */
    0xB4, 0x4B, 0xCD, 0x67,
    0x89, 0x1E, 0x28, 0x50,             /* 20: handles, incl. the driver's  */
    0xB4, 0x4C, 0x8B, 0x16, 0x10, 0x50, 0xCD, 0x67,
    0x89, 0x1E, 0x2A, 0x50,             /* 21: pages owned                  */
    0xB4, 0x42, 0xCD, 0x67,
    0x89, 0x1E, 0x2C, 0x50,             /* 22: free while held              */
    0xB4, 0x45, 0x8B, 0x16, 0x10, 0x50, 0xCD, 0x67,
    0x88, 0x26, 0x2E, 0x50,             /* 23: deallocate status            */
    0xB4, 0x42, 0xCD, 0x67,
    0x89, 0x1E, 0x30, 0x50,             /* 24: free after                   */
    0xB4, 0x99, 0xCD, 0x67,
    0x88, 0x26, 0x32, 0x50,             /* 25: 84h -- loud, not silent      */
    0xF4,
};

/* Phase E: the EMS 4.0 calls that live in the EMS40 module (mods/ems40.c;
   linked in statically here) -- allocate 2, name the handle, find it by name,
   count handles, count windows, raw page counts, shrink it to 1, read its
   attribute, free it. Then IOCTL 4402h on EMMXXXX0 (the DOS21 module): the
   EMM's control channel. Words at EMS_RES+0x60.., ems_r[41..55]. */
static const uint8_t ems_code_e[] = {
    0xB4, 0x43, 0xBB, 0x02, 0x00, 0xCD, 0x67,   /* AH=43h BX=2              */
    0x89, 0x16, 0x60, 0x50, 0xA3, 0x62, 0x50,   /* 41: handle, 42: AX       */
    0x89, 0xD5,                                 /* BP = handle              */
    0xB8, 0x01, 0x53, 0xBE, 0x40, 0x4F, 0xCD, 0x67,  /* AX=5301h DS:SI name */
    0xA3, 0x64, 0x50,                           /* 43: AX                   */
    0xB8, 0x01, 0x54, 0xBE, 0x40, 0x4F, 0xCD, 0x67,  /* AX=5401h: find it   */
    0x89, 0x16, 0x66, 0x50, 0xA3, 0x68, 0x50,   /* 44: DX, 45: AX           */
    0xB8, 0x02, 0x54, 0xCD, 0x67,               /* AX=5402h total handles   */
    0x89, 0x1E, 0x6A, 0x50,                     /* 46: BX                   */
    0xB8, 0x01, 0x58, 0xCD, 0x67,               /* AX=5801h mappable count  */
    0x89, 0x0E, 0x6C, 0x50,                     /* 47: CX                   */
    0xB8, 0x01, 0x59, 0xCD, 0x67,               /* AX=5901h raw pages       */
    0x89, 0x1E, 0x6E, 0x50, 0x89, 0x16, 0x70, 0x50,  /* 48: BX free, 49: DX */
    0x89, 0xEA, 0xB8, 0x00, 0x51, 0xBB, 0x01, 0x00, 0xCD, 0x67,  /* 5100h BX=1 */
    0xA3, 0x72, 0x50, 0x89, 0x1E, 0x74, 0x50,   /* 50: AX, 51: BX           */
    0x89, 0xEA, 0xB8, 0x00, 0x52, 0xCD, 0x67,   /* AX=5200h attribute       */
    0xA3, 0x76, 0x50,                           /* 52: AX                   */
    0x89, 0xEA, 0xB4, 0x45, 0xCD, 0x67,         /* AH=45h free it           */
    0xA3, 0x78, 0x50,                           /* 53: AX                   */
    0xB8, 0x00, 0x3D, 0xBA, 0x00, 0x4F, 0xCD, 0x21,  /* open EMMXXXX0       */
    0x89, 0xC3,                                 /* BX = its handle          */
    0xBF, 0x80, 0x4F, 0xC6, 0x05, 0x00,         /* DI = buffer, [DI] = 00h  */
    0x89, 0xFA, 0xB9, 0x06, 0x00,               /* DX = DI, CX = 6          */
    0xB8, 0x02, 0x44, 0xCD, 0x21,               /* AX=4402h read channel    */
    0xA3, 0x7A, 0x50,                           /* 54: AX, 6 bytes          */
    0xA1, 0x80, 0x4F, 0xA3, 0x7C, 0x50,         /* 55: the ID word          */
    0xB4, 0x3E, 0xCD, 0x21,                     /* close it                 */
    0xF4,
};

/* Phase F: ONE logical page in TWO windows, then the window slides on.
   Allocate 3; window 0 <- 0, window 1 <- 1, window 0 <- 1 (both show page 1),
   window 1 <- 2 -- the step whose unmap of page 1 used to clear the pin window
   0 still relied on. Every AH ORed into CL -> EMS_RES+0x40 (ems_r[72]), the
   handle -> EMS_RES+0x42 for phase G. */
static const uint8_t ems_code_f[] = {
    0x30, 0xC9,                                 /* XOR CL,CL                */
    0xB4, 0x43, 0xBB, 0x03, 0x00, 0xCD, 0x67,   /* AH=43h BX=3              */
    0x08, 0xE1, 0x89, 0xD5,                     /* OR CL,AH; BP = handle    */
    0xB8, 0x00, 0x44, 0x31, 0xDB, 0x89, 0xEA, 0xCD, 0x67,  /* w0 <- 0      */
    0x08, 0xE1,
    0xB8, 0x01, 0x44, 0xBB, 0x01, 0x00, 0x89, 0xEA, 0xCD, 0x67,  /* w1 <- 1 */
    0x08, 0xE1,
    0xB8, 0x00, 0x44, 0xBB, 0x01, 0x00, 0x89, 0xEA, 0xCD, 0x67,  /* w0 <- 1 */
    0x08, 0xE1,
    0xB8, 0x01, 0x44, 0xBB, 0x02, 0x00, 0x89, 0xEA, 0xCD, 0x67,  /* w1 <- 2 */
    0x08, 0xE1,
    0x88, 0x0E, 0x40, 0x50,                     /* [5040h] = CL             */
    0x89, 0x2E, 0x42, 0x50,                     /* [5042h] = BP             */
    0xF4,
};

/* Phases F2/F3: the key is the GLOBAL page. A second handle has a logical
   page 1 too; show it in window 2 while window 0 shows the first handle's
   page 1, then unmap window 2 (AH=44h BX=FFFFh): that page is shown nowhere
   and must be unpinned. Two runs, the live-pointer ring cleared between them
   as the core's frame loop clears it at every return to the guest. AH ORed
   into CL -> EMS_RES+0x46 / +0x4C, the handle -> EMS_RES+0x48. */
static const uint8_t ems_code_f2[] = {
    0x30, 0xC9,                                 /* XOR CL,CL                */
    0xB4, 0x43, 0xBB, 0x02, 0x00, 0xCD, 0x67,   /* AH=43h BX=2              */
    0x08, 0xE1, 0x89, 0xD6,                     /* OR CL,AH; SI = handle    */
    0xB8, 0x02, 0x44, 0xBB, 0x01, 0x00, 0x89, 0xF2, 0xCD, 0x67,  /* w2 <- 1 */
    0x08, 0xE1,
    0x88, 0x0E, 0x46, 0x50,                     /* [5046h] = CL             */
    0x89, 0x36, 0x48, 0x50,                     /* [5048h] = SI             */
    0xF4,
};
static const uint8_t ems_code_f3[] = {
    0x8B, 0x36, 0x48, 0x50,                     /* SI = [5048h]             */
    0x30, 0xC9,                                 /* XOR CL,CL                */
    0xB8, 0x02, 0x44, 0xBB, 0xFF, 0xFF, 0x89, 0xF2, 0xCD, 0x67,  /* w2 off  */
    0x08, 0xE1,
    0x88, 0x0E, 0x4C, 0x50,                     /* [504Ch] = CL             */
    0xF4,
};

/* Phase G: free both handles. AX -> EMS_RES+0x44 (ems_r[78]) and +0x4A
   (ems_r[81]). */
static const uint8_t ems_code_g[] = {
    0x8B, 0x16, 0x42, 0x50,                     /* DX = [5042h]             */
    0xB4, 0x45, 0xCD, 0x67,                     /* AH=45h                   */
    0xA3, 0x44, 0x50,                           /* [5044h] = AX             */
    0x8B, 0x16, 0x48, 0x50,                     /* DX = [5048h]             */
    0xB4, 0x45, 0xCD, 0x67,                     /* AH=45h                   */
    0xA3, 0x4A, 0x50,                           /* [504Ah] = AX             */
    0xF4,
};

/* Squeeze the pool. Logical pages 2..5 only: 0 is the one under test and 1 is
   the unpinned control, and touching either would rewrite the very bytes the
   arm is about to check. */
static void ems_pressure(void)
{
    for (uint32_t p = 2u * EMS_SUBS; p < EMS_TEST_PAGES * EMS_SUBS; p++) {
        /* The ring is the victim picker's OTHER veto and it would mask the pin
           we are trying to prove, so it is cleared before every touch. */
        x86_livemap_clear();
        uint8_t *q = (uint8_t *)x86_guest_ptr((X86_EMS_BACK_PAGE + p) << 12, 1);
        if (q)
            *q = (uint8_t)(p + 1u);     /* non-zero: it must really be written */
    }
    x86_livemap_clear();
}

/* ---- phase F: blocks that have to move to grow (x86_ems_make_room) -------- */
static uint32_t emsf_call(uint32_t ax, uint32_t bx, uint32_t dx)
{
    cpu_state_ptr->regs[0] = ax;
    cpu_state_ptr->regs[3] = bx;
    cpu_state_ptr->regs[2] = dx;
    (void)x86_ems_int67();
    return (cpu_state_ptr->regs[0] >> 8) & 0xFFu;
}

/* Write (or count what is wrong in) handle `h`'s page `lp`, through window 3. */
static uint32_t emsf_page(uint32_t h, uint32_t lp, int put)
{
    uint32_t bad = 0, w[64];
    if (emsf_call(0x4403u, lp, h))
        return 0xFFFFu;
    for (uint32_t o = 0; o < X86_EMS_PAGE_SIZE; o += sizeof(w)) {
        const uint32_t lin = X86_EMS_FRAME_LIN + 3u * X86_EMS_PAGE_SIZE + o;
        if (!put)
            x86_guest_copy_out(w, lin, sizeof(w));
        for (uint32_t k = 0; k < 64u; k++) {
            const uint32_t v = (h << 28) ^ (lp << 20) ^ ((o + k * 4u) * 0x9E3779B1u);
            if (put)
                w[k] = v;
            else
                bad += w[k] != v;
        }
        if (put)
            x86_guest_copy_in(lin, w, sizeof(w));
    }
    (void)emsf_call(0x4403u, 0xFFFFu, h);
    return bad;
}

/* The two windows left mapped must still show their pages: first dword each. */
static uint32_t emsf_window(uint32_t w, uint32_t h, uint32_t lp)
{
    uint32_t v = 0;
    x86_guest_copy_out(&v, X86_EMS_FRAME_LIN + w * X86_EMS_PAGE_SIZE + 4u, 4);
    return v != ((h << 28) ^ (lp << 20) ^ (4u * 0x9E3779B1u));
}

static void emsf_run(void)
{
    uint32_t h[4], bad = 0;
    for (uint32_t i = 0; i < 3u; i++) {             /* A = 2 pages, B = 1, C = 1 */
        bad += emsf_call(0x4300u, i ? 1u : 2u, 0);
        h[i] = cpu_state_ptr->regs[2] & 0xFFFFu;
    }
    bad += emsf_page(h[0], 0, 1) + emsf_page(h[0], 1, 1)
           + emsf_page(h[1], 0, 1) + emsf_page(h[2], 0, 1);
    bad += emsf_call(0x4400u, 1, h[0]) + emsf_call(0x4401u, 0, h[2]);
    ems_r[60] = bad;

    ems_r[61] = emsf_call(0x5100u, 3, h[1]);        /* C is right after B */
    bad = emsf_window(0, h[0], 1) + emsf_window(1, h[2], 0);
    bad += emsf_page(h[1], 1, 1) + emsf_page(h[1], 2, 1);
    bad += emsf_page(h[0], 0, 0) + emsf_page(h[0], 1, 0) + emsf_page(h[1], 0, 0)
           + emsf_page(h[1], 1, 0) + emsf_page(h[1], 2, 0) + emsf_page(h[2], 0, 0);
    ems_r[62] = bad;
    ems_r[63] = emsf_call(0x5100u, 4, h[1]);        /* none left: 88h */

    /* Free A, shrink B: two free pages below B and one above, C at the top. */
    bad = emsf_call(0x4500u, 0, h[0]) + emsf_call(0x5100u, 2, h[1]);
    ems_r[64] = bad ? 0xBADu : emsf_call(0x4300u, 3, 0);
    h[3] = cpu_state_ptr->regs[2] & 0xFFFFu;
    bad = emsf_window(1, h[2], 0);
    for (uint32_t i = 0; i < 3u; i++)
        bad += emsf_page(h[3], i, 1);
    for (uint32_t i = 0; i < 3u; i++)
        bad += emsf_page(h[3], i, 0);
    bad += emsf_page(h[1], 0, 0) + emsf_page(h[1], 1, 0) + emsf_page(h[2], 0, 0);
    ems_r[65] = bad;

    bad = 0;
    for (uint32_t i = 1; i < 4u; i++)
        bad += emsf_call(0x4500u, 0, h[i]);
    ems_r[66] = bad;
    (void)emsf_call(0x4200u, 0, 0);
    ems_r[67] = cpu_state_ptr->regs[3] & 0xFFFFu;   /* all six free again */
    ems_r[68] = x86_ems_pinned_pages;
}

static void ems_test_run(void)
{
    static const uint8_t hle_vectors[] = {
        0x08, 0x09, 0x10, 0x11, 0x12, 0x15, 0x16, 0x1A, 0x20, 0x21, 0x2F,
    };
    uint32_t r13_clean = 0xFFFFu;

    for (uint32_t i = 0; i < 40; i++)
        ems_r[i] = 0;
    emsb_fail = 0;

    /* ---- the machine: a page frame region that looks like the real one ---
       Sixteen fold entries over 0xE0000 all pointing at ONE 0xFF page, which is
       exactly what src/main.c's open-bus filler does, and exactly what
       x86_ems_set_backing() checks for before it claims the region. */
    memset(test_ram + EMS_FILL_OFF, 0xFF, 4096);
    for (uint32_t i = 0; i < X86_EMS_FRAME_BYTES / 4096u; i++)
        guest_page_table[EMS_FRAME_IDX + i] =
            FOLD_K((uint32_t)test_ram + EMS_FILL_OFF, EMS_FRAME_IDX + i);

    /* ---- the pager: TWELVE frames for TWENTY-FOUR backing pages ---------- */
    memset(test_ram + EMS_STORE_OFF, 0, EMS_STORE_SLOTS * 4096u);
    x86_pager_reset();
    x86_livemap_clear();
    x86_pager_own(0, 0);                 /* only the aux window is ours here */
    x86_pager_own_aux(X86_EMS_BACK_PAGE, EMS_TEST_PAGES * EMS_SUBS);
    x86_pager_set_backing(emsb_read, emsb_write);
    x86_pager_add_frames(test_ram + EMS_POOL_OFF, X86_PG_POOL_BYTES(EMS_FRAMES));
    for (uint32_t i = 0; i < EMS_TEST_PAGES * EMS_SUBS; i++)
        guest_page_table[X86_EMS_BACK_PAGE + i] = FOLD_INVALID;

    /* ---- low memory: the stubs, the name, the code ---------------------- */
    x86_video_init(cga_test_vram, cga_test_palette);
    x86_video_set_aperture(vga_test_aperture, vga_test_pal);
    x86_bios_init();
    x86_hle_install(hle_vectors, sizeof(hle_vectors));
    /* AFTER the frame is mapped and after the IVT is planted -- both are
       preconditions x86_ems_set_backing() checks or writes. */
    ems_r[34] = (x86_ems_set_backing(EMS_TEST_PAGES) == 0);
    ems_r[35] = x86_ems_frame_refused;

    /* The DIRECT detection route, which some titles use instead of opening the
       device: the INT 67h vector's SEGMENT, then eight bytes at offset 0x0A. */
    {
        uint8_t v[4], nm[8];
        x86_guest_copy_out(v, 0x67u * 4u, 4);
        uint32_t seg = (uint32_t)(v[2] | (v[3] << 8));
        x86_guest_copy_out(nm, (seg << 4) + 0x0Au, 8);
        ems_r[36] = (memcmp(nm, "EMMXXXX0", 8) == 0);
    }

    memcpy(&test_ram[EMS_NAME], "EMMXXXX0", 9);
    memset(&test_ram[EMS_RES], 0, 0x80);
    memcpy(&test_ram[EMS_CODE_A], ems_code_a, sizeof(ems_code_a));
    memcpy(&test_ram[EMS_CODE_B], ems_code_b, sizeof(ems_code_b));
    memcpy(&test_ram[EMS_CODE_C], ems_code_c, sizeof(ems_code_c));
    memcpy(&test_ram[EMS_CODE_D], ems_code_d, sizeof(ems_code_d));
    memcpy(&test_ram[EMS_CODE_E], ems_code_e, sizeof(ems_code_e));
    memcpy(&test_ram[EMS_CODE_F], ems_code_f, sizeof(ems_code_f));
    memcpy(&test_ram[EMS_CODE_G], ems_code_g, sizeof(ems_code_g));
    memcpy(&test_ram[EMS_CODE_F2], ems_code_f2, sizeof(ems_code_f2));
    memcpy(&test_ram[EMS_CODE_F3], ems_code_f3, sizeof(ems_code_f3));
    memcpy(&test_ram[EMS_NAME + 0x40], "TESTNAME", 8);

    /* ---- phase A -------------------------------------------------------- */
    kbd_test_reset_cpu(EMS_CODE_A);
    if (kbd_test_run_to_halt() != X86_EXIT_HALT)
        return;                             /* every result stays 0: LOUD */

    /* The premise the pinning claim rests on: the four granules of one logical
       page are NOT contiguous host memory, so a pin that protected only the
       first would be visible. Frames come off a LIFO free list, so they
       descend -- asserted rather than assumed. */
    ems_r[28] = (guest_page_table[EMS_FRAME_IDX + 0]
                 != guest_page_table[EMS_FRAME_IDX + 1]);
    ems_r[26] = (x86_page_is_pinned(X86_EMS_BACK_PAGE)
                 && x86_page_is_pinned(X86_EMS_BACK_PAGE + 1)
                 && x86_page_is_pinned(X86_EMS_BACK_PAGE + 2)
                 && x86_page_is_pinned(X86_EMS_BACK_PAGE + 3));
    ems_r[27] = x86_ems_pinned_pages;

    /* A 32-bit access straddling two granules of a MAPPED window. A window
       granule is not a pager page of its own, so it has no slack -- the seam
       has to use the backing frame's (x86_ems_frame_back). Refused, X-Wing's
       straddles came out as 13,652 overflows and broken cutscenes. The four
       bytes are planted, read through the window's own fold pointer after
       the pull, and the page's original bytes put back for the verify below. */
    {
        uint32_t lin = (EMS_FRAME_IDX << 12) + 0xFFEu;
        static const uint8_t pat[4] = { 0x11, 0x22, 0x33, 0x44 };
        uint8_t keep[4];
        x86_guest_copy_out(keep, lin, 4);
        x86_guest_copy_in(lin, pat, 4);
        uint32_t ov0 = x86_seam_overflow;
        x86_seam_sync(lin);
        const uint8_t *hp = (const uint8_t *)
            x86_fold_ptr(lin, guest_page_table[lin >> 12]);
        ems_r[40] = (x86_seam_overflow == ov0) && memcmp(hp, pat, 4) == 0;
        x86_seam_flush();
        x86_guest_copy_in(lin, keep, 4);
    }

    /* ---- squeeze the pool, with window 0 still mapped -------------------- */
    {
        uint32_t fold0[EMS_SUBS];
        for (uint32_t i = 0; i < EMS_SUBS; i++)
            fold0[i] = guest_page_table[EMS_FRAME_IDX + i];
        uint32_t ev0 = x86_pg_evictions;

        ems_pressure();

        ems_r[29] = (x86_pg_evictions > ev0);
        ems_r[30] = (x86_pg_exhausted == 0);
        int held = 1;
        for (uint32_t i = 0; i < EMS_SUBS; i++)
            if (guest_page_table[EMS_FRAME_IDX + i] != fold0[i]
                || guest_page_table[X86_EMS_BACK_PAGE + i] == FOLD_INVALID)
                held = 0;
        ems_r[31] = held;

        /* THE CONTROL. Logical page 1's four granules are allocated but NOT
           mapped, so nothing pins them and the same pressure must have taken at
           least one. If this reads 0 the pressure never bit and ems_r[31] above
           is proving nothing. */
        int lost = 0;
        for (uint32_t i = 0; i < EMS_SUBS; i++)
            if (guest_page_table[X86_EMS_BACK_PAGE + EMS_SUBS + i]
                == FOLD_INVALID)
                lost = 1;
        ems_r[32] = lost;
    }

    /* ---- phase B: the mapped page still reads back byte for byte -------- */
    kbd_test_reset_cpu(EMS_CODE_B);
    (void)kbd_test_run_to_halt();
    r13_clean = (uint32_t)(test_ram[EMS_RES + 26]
                           | (test_ram[EMS_RES + 27] << 8));

    /* ---- THE NEGATIVE CONTROL ON THE COMPARE ITSELF ---------------------
       One byte of the mapped page, flipped through the window, and the same
       verify re-run. If phase B's accumulator were vacuous this would still
       come back zero. */
    {
        uint8_t *p = (uint8_t *)x86_guest_ptr(X86_EMS_FRAME_LIN + 100u, 1);
        if (p) {
            *p ^= 0xFF;
            kbd_test_reset_cpu(EMS_CODE_B);
            (void)kbd_test_run_to_halt();
            ems_r[33] = ((test_ram[EMS_RES + 26]
                          | (test_ram[EMS_RES + 27] << 8)) != 0);
            p = (uint8_t *)x86_guest_ptr(X86_EMS_FRAME_LIN + 100u, 1);
            if (p)
                *p ^= 0xFF;
        }
        x86_livemap_clear();
    }

    /* ---- phase C: the evicted, unmapped page comes back from the store --- */
    uint8_t *const lent = test_ram + EMS_LENT_OFF;
    x86_pager_lend_slot(3, lent, 4u * X86_PG_STRIDE);   /* the only idle frames */
    kbd_test_reset_cpu(EMS_CODE_C);
    (void)kbd_test_run_to_halt();

    /* ---- ...into LENT frames, whose owner now wants them back (a savestate and
       the AHB block, src/main.c). Pinned pages go too: the window has to show
       them from where they are next. The same verify, without the mapping. */
    {
        const uint8_t r15[2] = { test_ram[EMS_RES + 30], test_ram[EMS_RES + 31] };
        uint32_t in = 0, valid = 0;
        for (int after = 0; after < 2; after++) {
            for (uint32_t i = 0; i < EMS_SUBS; i++) {
                const uint32_t g = EMS_FRAME_IDX + EMS_SUBS + i;
                const uint8_t *h = (const uint8_t *)x86_fold_ptr(g << 12, guest_page_table[g]);
                in += h >= lent && h < lent + 4u * X86_PG_STRIDE;
                valid += h >= test_ram + EMS_POOL_OFF
                         && h < test_ram + EMS_POOL_OFF + X86_PG_POOL_BYTES(EMS_FRAMES);
            }
            if (!after) {
                ems_r[56] = in;                 /* 4: all of it in the loan */
                x86_pager_unlend_slot(3);
                memset(lent, 0xEE, 4u * X86_PG_STRIDE);
                in = 0;
            }
        }
        ems_r[57] = in ? 0u : valid;            /* 4: all of it in the pool */
        ems_r[58] = x86_ems_pinned_pages;       /* 8: both windows */
        kbd_test_reset_cpu(EMS_CODE_C + 16u);
        (void)kbd_test_run_to_halt();
        ems_r[59] = (uint32_t)(test_ram[EMS_RES + 30] | (test_ram[EMS_RES + 31] << 8));
        test_ram[EMS_RES + 30] = r15[0];
        test_ram[EMS_RES + 31] = r15[1];
    }

    /* ---- phase D: the refusals and the accounting ------------------------ */
    ems_r[37] = x86_ems_maps;
    kbd_test_reset_cpu(EMS_CODE_D);
    (void)kbd_test_run_to_halt();

    /* ---- phase E: the EMS 4.0 module's calls ------------------------------ */
    kbd_test_reset_cpu(EMS_CODE_E);
    (void)kbd_test_run_to_halt();
    for (uint32_t i = 0; i < 15; i++)
        ems_r[41 + i] = (uint32_t)(test_ram[EMS_RES + 0x60 + i * 2]
                                   | (test_ram[EMS_RES + 0x61 + i * 2] << 8));

    emsf_run();

    for (uint32_t i = 0; i < 26; i++)
        ems_r[i] = (uint32_t)(test_ram[EMS_RES + i * 2]
                              | (test_ram[EMS_RES + i * 2 + 1] << 8));
    /* The loop above has just re-read slot 13 from the guest's LAST run of
       phase B -- the CORRUPTED one. The clean reading was saved before the
       byte was flipped; the corrupted one is ems_r[33]'s business alone. */
    ems_r[13] = r13_clean;

    /* ---- phase F: one page in two windows, then the window slides on ----
       The pin is ONE BIT per backing page and AH=44h may show a page in two
       windows. After the slide window 0 shows logical page 1 and window 1 has
       just let go of it; page 1 must still be pinned (ems_r[73]), page 0 --
       which no window shows any more -- must not be (ems_r[74], the control
       that the unmap still unpins at all), and two squeezes later window 0's
       fold entries must still resolve to page 1's backing frames (ems_r[75]),
       with the squeeze seen to bite (ems_r[76]) and nothing exhausted
       (ems_r[77]). Then F2/F3 (ems_r[79], [80]) and G, which frees both
       handles (ems_r[78], [81]) and must leave NO backing page pinned
       (ems_r[82]): x86_ems_pinned_pages counts mapped window granules, so it
       cannot see a pin that was kept and never released. Sentinels first: a
       phase that never ran fails loudly. */
    for (uint32_t i = 72; i < 83; i++)
        ems_r[i] = 0xFFFFFFFFu;
    kbd_test_reset_cpu(EMS_CODE_F);
    if (kbd_test_run_to_halt() == X86_EXIT_HALT) {
        ems_r[72] = test_ram[EMS_RES + 0x40];
        int pinned = 1, freed = 1, shows = 1;
        for (uint32_t s = 0; s < EMS_SUBS; s++) {
            uint32_t b = x86_ems_frame_back(EMS_FRAME_IDX + s);
            if (b == 0 || !x86_page_is_pinned(b))
                pinned = 0;
            if (b < X86_EMS_BACK_PAGE + EMS_SUBS
                || x86_page_is_pinned(b - EMS_SUBS))
                freed = 0;
        }
        ems_r[73] = pinned;
        ems_r[74] = freed;

        uint32_t ev0 = x86_pg_evictions, ex0 = x86_pg_exhausted;
        ems_pressure();
        ems_pressure();
        for (uint32_t s = 0; s < EMS_SUBS; s++) {
            uint32_t page = EMS_FRAME_IDX + s;
            uint32_t b = x86_ems_frame_back(page);
            uint32_t eb = b ? guest_page_table[b] : FOLD_INVALID;
            if (eb == FOLD_INVALID
                || x86_fold_ptr(b << 12, eb)
                   != x86_fold_ptr(page << 12, guest_page_table[page]))
                shows = 0;
        }
        ems_r[75] = shows;
        ems_r[76] = (x86_pg_evictions > ev0);
        ems_r[77] = (x86_pg_exhausted == ex0);

        x86_livemap_clear();
        kbd_test_reset_cpu(EMS_CODE_F2);
        if (kbd_test_run_to_halt() == X86_EXIT_HALT) {
            uint32_t b2 = x86_ems_frame_back(EMS_FRAME_IDX + 2u * EMS_SUBS);
            int held = (b2 != 0);
            for (uint32_t s = 0; s < EMS_SUBS && held; s++)
                if (!x86_page_is_pinned(b2 + s))
                    held = 0;
            x86_livemap_clear();
            kbd_test_reset_cpu(EMS_CODE_F3);
            if (kbd_test_run_to_halt() == X86_EXIT_HALT) {
                ems_r[79] = test_ram[EMS_RES + 0x46] | test_ram[EMS_RES + 0x4C];
                int gone = 1;
                for (uint32_t s = 0; s < EMS_SUBS; s++)
                    if (x86_page_is_pinned(b2 + s))
                        gone = 0;
                ems_r[80] = (uint32_t)(held && gone);
            }
        }
    }
    x86_livemap_clear();
    kbd_test_reset_cpu(EMS_CODE_G);
    if (kbd_test_run_to_halt() == X86_EXIT_HALT) {
        ems_r[78] = (uint32_t)(test_ram[EMS_RES + 0x44]
                               | (test_ram[EMS_RES + 0x45] << 8));
        ems_r[81] = (uint32_t)(test_ram[EMS_RES + 0x4A]
                               | (test_ram[EMS_RES + 0x4B] << 8));
        int none = 1;
        for (uint32_t i = 0; i < EMS_STORE_SLOTS; i++)
            if (x86_page_is_pinned(X86_EMS_BACK_PAGE + i))
                none = 0;
        ems_r[82] = (uint32_t)none;
    }

    ems_r[38] = x86_ems_pinned_pages;   /* deallocate released every pin */
    ems_r[39] = x86_pg_io_errors + emsb_fail;

    x86_ems_set_backing(0);
    x86_pager_own_aux(0, 0);
    x86_pager_set_backing(NULL, NULL);
    for (uint32_t i = 0; i < EMS_TEST_PAGES * EMS_SUBS; i++)
        guest_page_table[X86_EMS_BACK_PAGE + i] = FOLD_INVALID;
    for (uint32_t i = 0; i < X86_EMS_FRAME_BYTES / 4096u; i++)
        guest_page_table[EMS_FRAME_IDX + i] = FOLD_INVALID;
    x86_pager_reset();
}

/* ---- the granule seam ----------------------------------------------------
 *
 * host = lin + k, and k is per 4 KB granule. Two adjacent guest granules are
 * therefore only adjacent in HOST memory by luck -- the pager hands out frames
 * in fault order, copy-on-write moves a granule into the pool, and a fixed
 * mapping (VRAM, the 13h aperture, the open-bus filler) has neighbours that are
 * not memory at all. An access whose bytes span the boundary resolves ONE
 * pointer, from the LOW granule's k, and then reads or writes straight past the
 * top of that host page -- into whatever happens to follow it.
 *
 * The prior DOS port called this "the seam" and it is the same bug: a
 * straddling 16-bit DATA read is what made KEEN4 and TOPBENCH diverge there
 * (references/8086tiny/8086tiny.c:7176-7183).
 *
 * WHY THE EXISTING TIER-1 ARMS CANNOT SEE IT. Everything else here runs on a
 * fold that is either identity over test_ram or a pager whose four frames come
 * out of one extent in order -- in both, granule N+1 IS the memory after
 * granule N, so the defect is invisible by construction. This arm installs the
 * fold BY HAND, with the two granules deliberately 48 KB apart, and paints the
 * eight bytes after the low granule with 0xEE so a broken access returns
 * something recognisable rather than a plausible zero.
 */
#define SEAM_LOW_OFF   (672u * 1024u)   /* page-aligned, past the arena's 160K */
#define SEAM_HIGH_OFF  (720u * 1024u)   /* deliberately NOT low + 4096         */
#define SEAM_SEG       0xC000u
#define SEAM_FIRST     (0xC0000u >> 12)

/* Put one byte into guest memory through the host accessor, which faults the
   page in exactly as a program load does. */
static void seam_poke(uint32_t lin, uint8_t v)
{
    uint8_t *p = (uint8_t *)x86_guest_ptr(lin, 1);
    if (p)
        *p = v;
}

static uint32_t seam_peek(uint32_t lin)
{
    uint8_t *p = (uint8_t *)x86_guest_ptr(lin, 1);
    return p ? *p : 0xFFFFFFFFu;
}

static void seam_test_run(void)
{
    for (uint32_t i = 0; i < 24; i++)
        seam_r[i] = 0;

    uint32_t s0 = x86_seam_syncs, w0 = x86_seam_writes, o0 = x86_seam_overflow;

    x86_pager_reset();
    guest_page_table[SEAM_FIRST]     = FOLD_INVALID;
    guest_page_table[SEAM_FIRST + 1] = FOLD_INVALID;

    if (seam_contiguous) {
        /* THE CONTIGUITY CONTROL, and it CANNOT use the pager. A frame is
           4,104 bytes now -- 4,096 of guest space and eight of slack -- so no
           two pager frames are ever contiguous, by construction. What is
           contiguous is a FIXED mapping: identity over test_ram, which is what
           every other arm in this harness runs on and what x86_map_fixed()
           installs for VRAM and the aperture. The fold entries then compare
           EQUAL, x86_seam_sync() takes its early-out, and the straddling
           accesses are correct with no seam machinery involved at all.
           This arm must therefore pass in BOTH builds -- including
           -DX86_SEAM_FIX=0 -- and a failure here is the guest program or the
           harness, never the seam. */
        guest_page_table[SEAM_FIRST] =
            FOLD_K((uint32_t)(uintptr_t)(test_ram + SEAM_LOW_OFF), SEAM_FIRST);
        guest_page_table[SEAM_FIRST + 1] =
            FOLD_K((uint32_t)(uintptr_t)(test_ram + SEAM_LOW_OFF + 4096u),
                   SEAM_FIRST + 1);
        memset(test_ram + SEAM_LOW_OFF, 0, 2u * 4096u);
    } else {
        /* THE DEFECT. Two extents 48 KB apart and one frame each, so granule
           N+1 is emphatically not the memory after granule N -- which is what
           the shipping pager produces anyway, because it hands frames out in
           FAULT order over a single pool. This is that shape, made explicit
           and made deterministic. */
        x86_pager_own(SEAM_FIRST, 2);
        x86_pager_add_frames(test_ram + SEAM_LOW_OFF,  X86_PG_POOL_BYTES(1));
        x86_pager_add_frames(test_ram + SEAM_HIGH_OFF, X86_PG_POOL_BYTES(1));
        seam_poke(SEAM_FIRST << 12, 0);
        seam_poke((SEAM_FIRST + 1u) << 12, 0);
    }

    uint32_t lo = SEAM_FIRST << 12;
    uint32_t hi = (SEAM_FIRST + 1u) << 12;
    seam_poke(lo + 0xFFE, 0x99);
    seam_poke(lo + 0xFFF, 0xAA);
    seam_poke(hi + 0,     0xBB);
    seam_poke(hi + 1,     0xCC);
    seam_poke(hi + 2,     0xDD);

    /* Paint the low granule's slack with something recognisable. A broken
       access reads or writes THESE eight bytes instead of the neighbour, and
       0xEE is visible on sight where a zero would read as plausible data. */
    uint8_t *slack = x86_pager_slack(SEAM_FIRST);
    seam_r[11] = (slack != NULL);
    if (slack)
        memset(slack, 0xEE, X86_PG_SLACK);
    seam_r[12] = (guest_page_table[SEAM_FIRST]
                  != guest_page_table[SEAM_FIRST + 1]);   /* NOT contiguous */

    /*
     *   mov ax,0C000h        B8 00 C0
     *   mov ds,ax            8E D8
     *   mov bx,0FFFh         BB FF 0F
     *   mov ax,[bx]          8B 07        <- 16-bit read across the seam
     *   mov [0010h],ax       A3 10 00
     *   mov eax,[bx-1]       66 8B 47 FF  <- 32-bit read at 0FFEh, 2 bytes over
     *   mov [0012h],eax      66 A3 12 00
     *   mov ax,1234h         B8 34 12
     *   mov [bx],ax          89 07        <- 16-bit WRITE across the seam
     *   hlt                  F4
     *
     * The results land at offsets 10h/12h, well inside the low granule, so
     * reading them back cannot itself straddle anything.
     */
    static const uint8_t prog[] = {
        0xB8, 0x00, 0xC0,  0x8E, 0xD8,
        0xBB, 0xFF, 0x0F,
        0x8B, 0x07,
        0xA3, 0x10, 0x00,
        0x66, 0x8B, 0x47, 0xFF,
        0x66, 0xA3, 0x12, 0x00,
        0xB8, 0x34, 0x12,
        0x89, 0x07,
        0xF4,
    };
    memcpy(test_ram, prog, sizeof(prog));
    memset(&cpu_state_dtcm, 0, sizeof(cpu_state_dtcm));
    cpu_state_dtcm.sp_wrap = X86_SP_WRAP_16;
    for (int i = 0; i < 6; i++)
        cpu_state_dtcm.segs[i].limit = 0xFFFFFFFF;
    cpu_state_dtcm.pit_reload = 0xFFFFFFFF;
    cpu_state_dtcm.pit_counter = 0xFFFFFFFF;
    x86_cpu_interp_asm();

    seam_r[0] = cpu_state_dtcm.exit_reason;                 /* 6 = HLT       */
    seam_r[1] = seam_peek(lo + 0x10) | (seam_peek(lo + 0x11) << 8);
                                                            /* 0xBBAA        */
    seam_r[2] = seam_peek(lo + 0x12) | (seam_peek(lo + 0x13) << 8)
                | (seam_peek(lo + 0x14) << 16) | (seam_peek(lo + 0x15) << 24);
                                                            /* 0xCCBBAA99    */
    seam_r[3] = seam_peek(lo + 0xFFF);                      /* 0x34          */
    seam_r[4] = seam_peek(hi + 0);                          /* 0x12          */
    seam_r[5] = seam_peek(hi + 1);                          /* 0xCC          */
    slack = x86_pager_slack(SEAM_FIRST);
    seam_r[6] = slack ? slack[0] : 0xFFFFFFFFu;
    seam_r[7] = seam_contiguous;
    /* ---- THE STACK STRADDLE -----------------------------------------------
     *
     * PUSH_V and POP_V (cpu_exec_handlers.S) carry NO SEAM_CHECK. There are
     * ZERO occurrences, and they are multi-byte fold sites -- the same shape
     * docs/10 says is silently wrong at one address in 2,048.
     *
     * Nothing aligns SP on x86. SS.base + SP can land on 0xFFF with a 16-bit
     * push, or 0xFFD-0xFFF with a 32-bit one, and this arm does exactly that:
     * SS = 0xC000, SP = 0x1001, so `PUSH AX` writes the low byte at the last
     * byte of one granule and the high byte at the first byte of the NEXT --
     * which, with the pager handing frames out in fault order, is not the
     * host memory after it.
     *
     * THE GUEST'S OWN VIEW CANNOT SEE THIS, which is why it went unnoticed:
     * the matching POP walks off the top of the same frame in the same
     * direction and reads back what the PUSH wrote, so AX comes home intact.
     * What is graded instead is the NEIGHBOUR: the high byte must land at
     * hi+0 in the other granule, and NOT in the low frame's eight bytes of
     * slack. r[16] and r[17] are the whole of the question.
     *
     * The bytes are repainted first: the operand program above already wrote
     * 0x34/0x12 at these two addresses, and reusing those values would make a
     * pass indistinguishable from the previous arm's leftovers.
     */
    seam_poke(lo + 0xFFF, 0xAA);
    seam_poke(hi + 0,     0xBB);
    if (slack)
        memset(slack, 0xEE, X86_PG_SLACK);
    {
        /*   mov ax,0C000h    B8 00 C0
         *   mov ds,ax        8E D8
         *   mov ss,ax        8E D0
         *   mov sp,1001h     BC 01 10
         *   mov ax,5678h     B8 78 56
         *   push ax          50            <- writes 0FFFh and 1000h
         *   mov ax,0         B8 00 00
         *   pop ax           58            <- reads them back
         *   mov [0010h],ax   A3 10 00
         *   hlt              F4
         */
        static const uint8_t sprog[] = {
            0xB8, 0x00, 0xC0,  0x8E, 0xD8,  0x8E, 0xD0,
            0xBC, 0x01, 0x10,
            0xB8, 0x78, 0x56,
            0x50,
            0xB8, 0x00, 0x00,
            0x58,
            0xA3, 0x10, 0x00,
            0xF4,
        };
        memcpy(test_ram, sprog, sizeof(sprog));
        memset(&cpu_state_dtcm, 0, sizeof(cpu_state_dtcm));
        cpu_state_dtcm.sp_wrap = X86_SP_WRAP_16;
        for (int i = 0; i < 6; i++)
            cpu_state_dtcm.segs[i].limit = 0xFFFFFFFF;
        cpu_state_dtcm.pit_reload = 0xFFFFFFFF;
        cpu_state_dtcm.pit_counter = 0xFFFFFFFF;
        x86_cpu_interp_asm();
        seam_r[13] = cpu_state_dtcm.exit_reason;            /* 6 = HLT     */
        /* The round trip. This passes EITHER WAY and is here to say so. */
        seam_r[14] = seam_peek(lo + 0x10) | (seam_peek(lo + 0x11) << 8);
        seam_r[15] = seam_peek(lo + 0xFFF);                 /* 0x78        */
        seam_r[16] = seam_peek(hi + 0);                     /* 0x56 -- or
                                                               0xBB, the hole */
        slack = x86_pager_slack(SEAM_FIRST);
        seam_r[17] = slack ? slack[0] : 0xFFFFFFFFu;        /* 0xEE        */
        seam_r[18] = cpu_state_dtcm.regs[4] & 0xFFFFu;      /* 0x1001      */
    }

    /* ---- arm 1c: THE STRADDLING POP ---------------------------------------
     *
     * The push arm above cannot grade the pop, because the two make the same
     * mistake symmetrically. So this one builds the straddling stack slot
     * from the HOST -- 0x78 at the low granule's last byte, 0x56 at the
     * neighbour's first -- and asks the guest to POP it. A pop with no
     * SEAM_CHECK reads the low frame's SLACK for its high byte and comes back
     * with 0xEE78 instead of 0x5678. The value is written where a later,
     * non-straddling read can fetch it.
     */
    seam_poke(lo + 0xFFF, 0x78);
    seam_poke(hi + 0,     0x56);
    slack = x86_pager_slack(SEAM_FIRST);
    if (slack)
        memset(slack, 0xEE, X86_PG_SLACK);
    {
        /*   mov ax,0C000h    B8 00 C0
         *   mov ds,ax        8E D8
         *   mov ss,ax        8E D0
         *   mov sp,0FFFh     BC FF 0F
         *   pop ax           58            <- reads 0FFFh and 1000h
         *   mov [0014h],ax   A3 14 00
         *   hlt              F4
         */
        static const uint8_t pprog[] = {
            0xB8, 0x00, 0xC0,  0x8E, 0xD8,  0x8E, 0xD0,
            0xBC, 0xFF, 0x0F,
            0x58,
            0xA3, 0x14, 0x00,
            0xF4,
        };
        memcpy(test_ram, pprog, sizeof(pprog));
        memset(&cpu_state_dtcm, 0, sizeof(cpu_state_dtcm));
        cpu_state_dtcm.sp_wrap = X86_SP_WRAP_16;
        for (int i = 0; i < 6; i++)
            cpu_state_dtcm.segs[i].limit = 0xFFFFFFFF;
        cpu_state_dtcm.pit_reload = 0xFFFFFFFF;
        cpu_state_dtcm.pit_counter = 0xFFFFFFFF;
        x86_cpu_interp_asm();
        seam_r[19] = seam_peek(lo + 0x14) | (seam_peek(lo + 0x15) << 8);
                                                            /* 0x5678      */
    }

    /* ---- arm 1d: A FAR TRANSFER'S FRAME -----------------------------------
     *
     * A fix that covers PUSH_V and misses the RETF/IRET frame is a fix that
     * will be believed and still be wrong, so this arm straddles the boundary
     * with the IP word of a FAR RETURN frame rather than with a plain push.
     * The frame is laid down by the host: IP = 0x0100 with its low byte at
     * the low granule's last address and its high byte in the NEIGHBOUR, then
     * CS = 0x0000 entirely inside the neighbour.
     *
     * A correct RETF lands at linear 0x100, where a HLT is waiting. A pop
     * that reads the low frame's slack gets IP = 0xEE00 and executes whatever
     * is at linear 0xEE00 -- so the PIT budget is finite here, and an arm
     * that derails exits X86_EXIT_TIMER rather than hanging the harness.
     */
    seam_poke(lo + 0xFFF, 0x00);        /* IP low                            */
    seam_poke(hi + 0,     0x01);        /* IP high -- the straddling byte    */
    seam_poke(hi + 1,     0x00);        /* CS low                            */
    seam_poke(hi + 2,     0x00);        /* CS high                           */
    slack = x86_pager_slack(SEAM_FIRST);
    if (slack)
        memset(slack, 0xEE, X86_PG_SLACK);
    {
        /*   mov ax,0C000h    B8 00 C0
         *   mov ss,ax        8E D0
         *   mov sp,0FFFh     BC FF 0F
         *   retf             CB
         *   ... (linear 0100h)  hlt   F4
         */
        static const uint8_t fprog[] = {
            0xB8, 0x00, 0xC0,  0x8E, 0xD0,
            0xBC, 0xFF, 0x0F,
            0xCB,
        };
        memcpy(test_ram, fprog, sizeof(fprog));
        test_ram[0x100] = 0xF4;                 /* the far return's target */
        memset(&cpu_state_dtcm, 0, sizeof(cpu_state_dtcm));
        cpu_state_dtcm.sp_wrap = X86_SP_WRAP_16;
        for (int i = 0; i < 6; i++)
            cpu_state_dtcm.segs[i].limit = 0xFFFFFFFF;
        cpu_state_dtcm.pit_reload = 200000;
        cpu_state_dtcm.pit_counter = 200000;
        x86_cpu_interp_asm();
        seam_r[20] = cpu_state_dtcm.exit_reason;            /* 6 = HLT     */
        seam_r[21] = cpu_state_dtcm.eip;                    /* 0x101       */
        seam_r[22] = cpu_state_dtcm.segs[1].base;           /* CS base, 0  */
    }
    seam_r[8] = x86_seam_syncs - s0;
    seam_r[9] = x86_seam_writes - w0;
    seam_r[10] = x86_seam_overflow - o0;

    /* Put the two granules back the way the rest of the harness leaves them --
       0xC0000 is past the end of test_ram, so UNMAPPED, exactly as the pager
       arm restores them. Leaving our scratch mapped there would hand the next
       arm this one's buffers as guest memory. */
    x86_pager_reset();
    guest_page_table[SEAM_FIRST]     = FOLD_INVALID;
    guest_page_table[SEAM_FIRST + 1] = FOLD_INVALID;
}

/* ---- DIRECT PAGES: a flash-tier page read in place (x86_pager.c) ----------
 *
 * Two FILE pages whose bytes are also in memory-mapped flash. A read fault
 * must map them INTO the flash with no frame; the interpreter must then read
 * the flash's bytes through both kinds of read site (the inline fast path of
 * MEM_TRAP_RF and the helper), a straddling read must come out right, and a
 * store must bring the page into a frame with its contents intact. The
 * negative control is the same read fault with the switch off: a frame.
 */
volatile uint32_t run_direct_flag = 0;
volatile uint32_t direct_r[34] __attribute__((section(".test_bss")));
#define DIRECT_F0_OFF (672u * 1024u)
#define DIRECT_F1_OFF (688u * 1024u)
static const uint8_t *direct_flash;

static const uint8_t *direct_fn(uint32_t page)
{
    if (page - SEAM_FIRST >= 2u)
        return NULL;
    return direct_flash + (page - SEAM_FIRST) * 4096u;
}

/* Two other pages take both frames: A and B go to the file. */
static void direct_evict_ab(void)
{
    for (uint32_t i = 2; i < 4; i++) {
        uint32_t h = x86_pager_fault((SEAM_FIRST + i) << 12, 1);
        x86_livemap_clear();
        if (h)
            *(uint8_t *)(uintptr_t)h = (uint8_t)i;
    }
}

static void direct_run(const uint8_t *prog, uint32_t n)
{
    memcpy(test_ram, prog, n);
    memset(&cpu_state_dtcm, 0, sizeof(cpu_state_dtcm));
    cpu_state_dtcm.sp_wrap = X86_SP_WRAP_16;
    for (int i = 0; i < 6; i++)
        cpu_state_dtcm.segs[i].limit = 0xFFFFFFFF;
    cpu_state_dtcm.pit_reload = 0xFFFFFFFF;
    cpu_state_dtcm.pit_counter = 0xFFFFFFFF;
    x86_cpu_interp_asm();
}

static void direct_test_run(void)
{
    const uint32_t lo = SEAM_FIRST << 12, hi = (SEAM_FIRST + 1u) << 12;
    const uint8_t *f = (const uint8_t *)0x90000000u;
    uint32_t on0 = x86_pg_direct_on, h;

    for (uint32_t i = 0; i < 34; i++)
        direct_r[i] = 0;

    /* The "flash" is the extflash window, written with a pattern: gwemu lets
       the harness store to it once OCTOSPI is memory-mapped (see the NOR arm).
       Every byte is odd, so none is 0 and none is the 5Ah the arm stores. */
    ospi_memmap_for_gwemu();
    f += 0x200000u;
    for (uint32_t i = 0; i < 2u * 4096u; i++)
        ((uint8_t *)(uintptr_t)f)[i] = (uint8_t)(((i * 31u + (i >> 8) * 5u + 7u) & 0xFFu) | 1u);
    /* Page B, C100:0100 -- a far routine: inc bx / mov dx,cs:[0005h] /
       jmp short over a HLT / retf. It counts its calls and reads its own page. */
    static const uint8_t callee[] = {
        0x43, 0x2E, 0x8B, 0x16, 0x05, 0x00, 0xEB, 0x01, 0xF4, 0xCB,
    };
    memcpy((void *)(uintptr_t)(f + 0x1100u), callee, sizeof(callee));
    direct_flash = f;
    direct_r[0] = (uint32_t)(uintptr_t)f;

    x86_arena_reset();
    x86_pager_reset();
    x86_livemap_clear();
    x86_pager_set_backing(pgf_read, pgf_write);
    pgf_first_slot = SEAM_FIRST;
    x86_pager_own(SEAM_FIRST, 4);
    x86_pager_add_frames(test_ram + DIRECT_F0_OFF, X86_PG_POOL_BYTES(1));
    x86_pager_add_frames(test_ram + DIRECT_F1_OFF, X86_PG_POOL_BYTES(1));
    for (uint32_t i = 0; i < 4; i++)
        guest_page_table[SEAM_FIRST + i] = FOLD_INVALID;

    /* The pages' truth is the flash's bytes, and it goes to the file. */
    for (uint32_t i = 0; i < 2; i++) {
        h = x86_pager_fault((SEAM_FIRST + i) << 12, 1);
        x86_livemap_clear();
        if (h)
            memcpy((void *)(uintptr_t)h, f + i * 4096u, 4096u);
    }
    direct_evict_ab();

    /* NEGATIVE CONTROL: switch off, a read fault takes a frame. */
    x86_pager_set_direct(direct_fn);
    x86_pg_direct_on = 0;
    h = x86_pager_fault(hi + 5u, 0);
    x86_livemap_clear();
    direct_r[1] = (h != 0 && h < 0x90000000u);              /* 1 */
    direct_r[2] = !x86_pager_is_direct(SEAM_FIRST + 1u);    /* 1 */
    direct_evict_ab();

    /* On: the same fault answers with the flash address and no frame. */
    x86_pg_direct_on = 1;
    h = x86_pager_fault(lo + 5u, 0);
    x86_livemap_clear();
    direct_r[3] = (h == (uint32_t)(uintptr_t)f + 5u);       /* 1 */
    direct_r[4] = x86_pager_is_direct(SEAM_FIRST) != 0;     /* 1 */
    direct_r[5] = (guest_page_table[SEAM_FIRST] + lo == (uint32_t)(uintptr_t)f);

    /*
     *   mov ax,0C000h           B8 00 C0
     *   mov ds,ax               8E D8
     *   mov bl,[0005h]          8A 1E 05 00     <- fast site, byte
     *   mov cx,[0010h]          8B 0E 10 00     <- fast site, word
     *   movzx dx,byte [0020h]   0F B6 16 20 00  <- fast site
     *   mov ax,[0030h]          A1 30 00        <- helper site
     *   hlt                     F4
     */
    static const uint8_t p1[] = {
        0xB8, 0x00, 0xC0,  0x8E, 0xD8,
        0x8A, 0x1E, 0x05, 0x00,
        0x8B, 0x0E, 0x10, 0x00,
        0x0F, 0xB6, 0x16, 0x20, 0x00,
        0xA1, 0x30, 0x00,
        0xF4,
    };
    direct_run(p1, sizeof(p1));
    direct_r[6]  = cpu_state_dtcm.exit_reason;                              /* 6 */
    direct_r[7]  = ((cpu_state_dtcm.regs[3] & 0xFFu) == f[5]);
    direct_r[8]  = ((cpu_state_dtcm.regs[1] & 0xFFFFu) == (f[0x10] | (f[0x11] << 8)));
    direct_r[9]  = ((cpu_state_dtcm.regs[2] & 0xFFFFu) == f[0x20]);
    direct_r[10] = ((cpu_state_dtcm.regs[0] & 0xFFFFu) == (f[0x30] | (f[0x31] << 8)));
    direct_r[11] = x86_pager_is_direct(SEAM_FIRST) != 0;    /* still in place */

    /*
     *   mov ax,0C000h           B8 00 C0
     *   mov ds,ax               8E D8
     *   mov si,[0FFFh]          8B 36 FF 0F     <- straddles A|B, both in flash
     *   mov byte [0040h],5Ah    C6 06 40 00 5A  <- a store: into a frame
     *   hlt                     F4
     */
    static const uint8_t p2[] = {
        0xB8, 0x00, 0xC0,  0x8E, 0xD8,
        0x8B, 0x36, 0xFF, 0x0F,
        0xC6, 0x06, 0x40, 0x00, 0x5A,
        0xF4,
    };
    direct_run(p2, sizeof(p2));
    direct_r[12] = cpu_state_dtcm.exit_reason;                              /* 6 */
    direct_r[13] = ((cpu_state_dtcm.regs[6] & 0xFFFFu) == (f[0xFFF] | (f[0x1000] << 8)));
    direct_r[14] = !x86_pager_is_direct(SEAM_FIRST);        /* promoted */
    direct_r[15] = (seam_peek(lo + 0x40u) == 0x5Au);
    direct_r[16] = (seam_peek(lo + 0x41u) == f[0x41]);      /* the rest came along */
    direct_r[17] = (seam_peek(lo + 0xFFFu) == f[0xFFF]);

    /* drop_all: a page in place is simply unmapped, and faults again. */
    direct_evict_ab();
    h = x86_pager_fault(hi + 7u, 0);
    x86_livemap_clear();
    direct_r[18] = x86_pager_is_direct(SEAM_FIRST + 1u) != 0;
    x86_pager_direct_drop_all();
    direct_r[19] = !x86_pager_is_direct(SEAM_FIRST + 1u)
                   && guest_page_table[SEAM_FIRST + 1u] == FOLD_INVALID;
    direct_r[20] = (seam_peek(hi + 7u) == f[0x1007]);       /* host access: a frame */
    direct_r[21] = !x86_pager_is_direct(SEAM_FIRST + 1u);

    /* CODE IN PLACE (x86_pg_code_promote). `mov cx,N / call C100:0100 / loop /
       hlt`: every call folds the code page again, so N calls are N accesses.
       Below the count the page stays in the flash and runs right from there;
       past it, it is in a frame and the same routine still runs right; and at
       1, the control, the first fetch brings it in. */
    {
        static const uint8_t p3[] = {
            0xB9, 0x00, 0x00, 0x9A, 0x00, 0x01, 0x00, 0xC1, 0xE2, 0xF9, 0xF4,
        };
        static const struct { uint8_t promote, calls; } arm[3] = {
            { 64, 40 }, { 64, 200 }, { 1, 3 },
        };
        const uint32_t cp0 = x86_pg_code_promote;
        for (uint32_t i = 0; i < 3; i++) {
            uint8_t prog[sizeof(p3)];
            memcpy(prog, p3, sizeof(p3));
            prog[1] = arm[i].calls;
            direct_evict_ab();
            x86_pg_code_promote = arm[i].promote;
            direct_run(prog, sizeof(prog));
            x86_livemap_clear();
            direct_r[22 + 4 * i] = cpu_state_dtcm.exit_reason;              /* 6 */
            direct_r[23 + 4 * i] = cpu_state_dtcm.regs[3] & 0xFFFFu;        /* calls */
            direct_r[24 + 4 * i] = ((cpu_state_dtcm.regs[2] & 0xFFFFu)
                                    == (f[0x1005] | (f[0x1006] << 8)));
            direct_r[25 + 4 * i] = x86_pager_is_direct(SEAM_FIRST + 1u) != 0; /* 1 0 0 */
        }
        x86_pg_code_promote = cp0;
    }

    x86_pg_direct_on = on0;
    x86_pager_set_direct(NULL);
    x86_pager_set_backing(NULL, NULL);
    x86_pager_reset();
    for (uint32_t i = 0; i < 4; i++)
        guest_page_table[SEAM_FIRST + i] = FOLD_INVALID;
}

/* ---- A RUN THAT ENDS AT A PAGE FAULT (x86_run_cut(), x86_io.c) ------------
 *
 * The frame loop refills the sound between two runs of the guest, so the pager
 * ends the run when a fault finds a half of the DMA buffer free. The program
 * writes, copies (REP MOVSD) and adds up eight pages in six frames. Played here
 * as src/main.c does, with a run no budget would end: with the half never free it
 * is one run; with one free at EVERY fault it ends at each of them, and what the
 * guest computed, what is in the pages and the instructions counted must be the
 * same.
 *
 * An interrupt waits from before the first instruction, behind an IF of 0: the
 * first end after the STI delivers it, and must end the run all the same.
 */
volatile uint32_t run_cut_flag = 0;
volatile uint32_t cut_r[20] __attribute__((section(".test_bss")));
extern uint32_t x86_pit_cut_left;
extern volatile uint32_t x86_run_cuts;

struct cut_play { uint32_t why, calls, cuts, faults, insns, books, bx, dx, sum, ints; };
static void cut_play(uint32_t free_half, struct cut_play *r)
{
    static const uint8_t prog[] = {             /* at 0400h */
        0xB8, 0x00, 0xC0,  0x8E, 0xD8,  0x8E, 0xC0,  0xFC,  /* ds = es = C000h ; cld   */
        0x31, 0xFF,  0xB9, 0x00, 0x20,          /* xor di,di ; mov cx,2000h            */
        0x89, 0xF8,  0x6B, 0xC0, 0x1F,  0xAB,  0xE2, 0xF8,  /* mov ax,di ; imul ax,ax,31 ; stosw ; loop */
        0xFB,                                   /* sti                                 */
        0x31, 0xF6,  0xBF, 0x00, 0x40,  0xB9, 0x00, 0x10,  0x66, 0xF3, 0xA5, /* 16 KB: rep movsd */
        0x31, 0xF6,  0x31, 0xDB,  0xB9, 0x00, 0x40,
        0xAD,  0x01, 0xC3,  0xD1, 0xC3,  0xE2, 0xF9,        /* lodsw ; add bx,ax ; rol bx,1 ; loop */
        0xFF, 0x06, 0xFE, 0x7F,  0x8B, 0x16, 0xFE, 0x0F,    /* inc word [7FFEh] ; mov dx,[0FFEh] */
        0xF4,
    };
    static const uint8_t isr[] = { 0x2E, 0xFF, 0x06, 0xF0, 0x03, 0xCF };    /* inc word [cs:03F0h] ; iret */
    const uint32_t clock = 1;
    uint32_t i0, c0, f0;

    x86_arena_reset();
    x86_pager_reset();
    x86_livemap_clear();
    x86_pager_set_backing(pgf_read, pgf_write);
    pgf_first_slot = PGT_FIRST;
    x86_pager_own(PGT_FIRST, PGT_PAGES);
    /* Six: what one run's REP has handed out stays put until the run is over.
       Not at PGT_MEM_OFF, where the pagefile begins behind the fifth. */
    x86_pager_add_frames(test_ram + 640u * 1024u, X86_PG_POOL_BYTES(6));
    for (uint32_t i = 0; i < PGT_PAGES; i++)
        guest_page_table[PGT_FIRST + i] = FOLD_INVALID;
    memcpy(test_ram + 0x400, prog, sizeof prog);
    memcpy(test_ram + 0x500, isr, sizeof isr);
    *(uint32_t *)(test_ram + 0x20) = 0x500u;
    *(uint32_t *)(test_ram + 0x3F0) = 0;
    memset(&cpu_state_dtcm, 0, sizeof(cpu_state_dtcm));
    cpu_state_dtcm.sp_wrap = X86_SP_WRAP_16;
    for (int i = 0; i < 6; i++)
        cpu_state_dtcm.segs[i].limit = 0xFFFFFFFF;
    cpu_state_dtcm.regs[4] = 0x3000;
    cpu_state_dtcm.eip = 0x400;
    cpu_state_dtcm.hard_int_pending = 0x08;
    x86_pit_cut_left = 0;
    x86_pit_counter_forced(2);
    memset(r, 0, sizeof *r);
    i0 = x86_pit_insns;
    c0 = x86_run_cuts;
    f0 = x86_pg_faults_r + x86_pg_faults_w + x86_pg_unmapped;
    x86_run_clock_seen = clock - free_half;
    for (r->calls = 0; r->calls < 500u;) {
        uint32_t run = 900000u;                 /* x86_pit_sync() banks a million at most */

        cpu_state_dtcm.pit_reload = run;
        x86_pit_counter_forced(run);
        x86_run_clock = &clock;
        x86_cpu_interp_asm();
        x86_run_clock = 0;
        r->calls++;
        r->why = cpu_state_dtcm.exit_reason;
        if (r->why == X86_EXIT_TIMER)
            cpu_state_dtcm.pit_counter = 0;
        x86_pit_sync();
        if (r->why != X86_EXIT_TIMER) {
            r->books += run - cpu_state_dtcm.pit_counter;
            break;
        }
        cpu_state_dtcm.exit_reason = 0;
        if (x86_pit_cut_left) {                 /* src/main.c, "WHAT RAN" */
            run -= x86_pit_cut_left - 1u;
            x86_pit_cut_left = 0;
        }
        r->books += run;
        x86_livemap_clear();
    }
    r->cuts = x86_run_cuts - c0;
    /* With the ones that found nobody's page: a word at the very end of the eight
       asks for the next one (x86_seam.c), and that ends a run too. */
    r->faults = x86_pg_faults_r + x86_pg_faults_w + x86_pg_unmapped - f0;
    r->insns = x86_pit_insns - i0;
    r->bx = cpu_state_dtcm.regs[3] & 0xFFFFu;
    r->dx = cpu_state_dtcm.regs[2] & 0xFFFFu;
    r->ints = *(uint16_t *)(test_ram + 0x3F0);
    for (uint32_t i = 0; i < PGT_PAGES; i++) {
        const uint8_t *h = (const uint8_t *)(uintptr_t)x86_pager_fault((PGT_FIRST + i) << 12, 0);
        for (uint32_t k = 0; h && k < 4096u; k++)
            r->sum = r->sum * 31u + h[k];
        x86_livemap_clear();
    }
    x86_pager_reset();
    x86_pager_set_backing(NULL, NULL);
    for (uint32_t i = 0; i < PGT_PAGES; i++)
        guest_page_table[PGT_FIRST + i] = FOLD_INVALID;
}

static void cut_test_run(void)
{
    struct cut_play a, b;
    uint32_t bx = 0;

    cut_play(0, &a);
    cut_play(1, &b);
    for (uint32_t i = 0; i < 0x4000u; i++) {    /* 8192 words, twice over */
        bx = (bx + ((2u * (i & 0x1FFFu) * 31u) & 0xFFFFu)) & 0xFFFFu;
        bx = (bx << 1 | bx >> 15) & 0xFFFFu;
    }
    cut_r[0] = a.why;                   /* 6 */
    cut_r[1] = a.calls;                 /* 1 */
    cut_r[2] = a.cuts;                  /* 0 */
    cut_r[3] = a.bx == bx;              /* 1 */
    cut_r[4] = a.ints;                  /* 0: the run never came to an end */
    cut_r[5] = a.books == a.insns;      /* 1 */
    cut_r[6] = b.why;                   /* 6 */
    cut_r[7] = b.faults - b.cuts;       /* 2: the REP's last, and MOV DX across two missing pages */
    cut_r[8] = b.calls - b.cuts;        /* 1: every one of them ended a run */
    cut_r[9] = b.bx == bx && b.dx == a.dx;          /* 1 */
    cut_r[10] = b.sum == a.sum;         /* 1 */
    cut_r[11] = b.ints;                 /* 1 */
    /* A run's last count is an instruction that has not run: one for each end,
       one more where the interrupt took it, and the three of its handler. */
    cut_r[12] = b.insns - a.insns - b.cuts;         /* 1 + 2 */
    cut_r[13] = b.insns - b.books;      /* 1: the interrupt's, which the loop does not see */
    cut_r[14] = b.cuts;
    cut_r[15] = a.insns;
}

/* ---- the CODE-STREAM seam -------------------------------------------------
 *
 * The arm above straddles the boundary with an OPERAND. This one straddles it
 * with the INSTRUCTION, which is a different mechanism and, until the dispatch
 * started threading cpu->code_k, a case no tier-1 arm could reach.
 *
 * The threading is what makes it matter. The dispatch folds the opcode byte's
 * granule and hands that one k to every later fetch of the same instruction --
 * ModRM, SIB, displacement, immediate. `host = lin + k` holds for ONE granule,
 * so an instruction that crosses the boundary would take its displacement or
 * its immediate out of the LOW granule's frame: eight bytes of slack, and then
 * an unrelated guest page. The dispatch proves the instruction fits before it
 * threads anything and stages it into DTCM when it does not (x86_code_reloc).
 *
 * THIS ARM IS THE ONLY THING THAT CAN SEE EITHER BEHAVIOUR. Every other tier-1
 * fold is identity over test_ram or a pager walking one extent in order, and
 * under both `ptr + 1` is right across a boundary by accident. Here the two
 * granules are 48 KB apart and the low one's slack is painted 0xEE, so a
 * threaded-but-unproven fetch reads 0xEE and says so.
 *
 * Three cases, one per position the straddle can occupy, plus the fourth shape
 * folded into case 2 -- an opcode that is the LAST byte of its granule, whose
 * ModRM and displacement are therefore both on the far side.
 *
 *   0  DISPLACEMENT.  8B 06 20 00  mov ax,[0020h]   at 0FFDh
 *                     disp16 lands on 0FFFh/1000h.
 *   1  IMMEDIATE.     B8 34 12     mov ax,1234h     at 0FFEh
 *                     imm16 lands on 0FFFh/1000h.
 *   2  OPCODE.        89 06 40 00  mov [0040h],ax   at 0FFFh
 *                     the opcode is the granule's last byte; ModRM and disp16
 *                     are all in the neighbour.
 *   3  MOFFS.         A1 20 00     mov ax,[0020h]   at 0FFEh
 *                     A0-A3 fetch their offset through MOFFS_ADDR, which
 *                     re-folded R10 privately instead of using CODE_PTR, so the
 *                     offset's high byte came out of the slack. Prince of
 *                     Persia's `mov ax,[409Eh]` at lin 0xBFFE read 0xFFFF.
 *
 * Each stores its answer at 0040h, well inside the low granule, so reading it
 * back cannot itself straddle. Run tests/test_seam.py --code-negative for the
 * build that threads without proving, in which every one of these must fail.
 */
static void code_seam_emit(uint32_t lin, const uint8_t *b, uint32_t n)
{
    for (uint32_t i = 0; i < n; i++)
        seam_poke(lin + i, b[i]);
}

static void code_seam_payload(uint32_t lin, uint16_t v)
{
    const uint8_t p[11] = { 0xB8, (uint8_t)v, (uint8_t)(v >> 8), 0, 0,
                            0xA3, 0x40, 0, 0, 0, 0xF4 };
    code_seam_emit(lin, p, 11);
}

static void code_seam_poke_prog(void)
{
    uint32_t lo = SEAM_FIRST << 12;

    /* The word the displacement case loads, and a known-clear result slot. */
    seam_poke(lo + 0x0020, 0x78);
    seam_poke(lo + 0x0021, 0x56);
    seam_poke(lo + 0x0040, 0x00);
    seam_poke(lo + 0x0041, 0x00);

    switch (code_seam_case) {
    case 0:                                  /* displacement across */
        seam_poke(lo + 0x0FFD, 0x8B);        /* mov ax,[disp16]     */
        seam_poke(lo + 0x0FFE, 0x06);
        seam_poke(lo + 0x0FFF, 0x20);        /* disp low  -- last byte  */
        seam_poke(lo + 0x1000, 0x00);        /* disp high -- NEIGHBOUR  */
        seam_poke(lo + 0x1001, 0xA3);        /* mov [0040h],ax */
        seam_poke(lo + 0x1002, 0x40);
        seam_poke(lo + 0x1003, 0x00);
        seam_poke(lo + 0x1004, 0xF4);        /* hlt */
        break;
    case 1:                                  /* immediate across */
        seam_poke(lo + 0x0FFE, 0xB8);        /* mov ax,imm16 */
        seam_poke(lo + 0x0FFF, 0x34);        /* imm low  -- last byte  */
        seam_poke(lo + 0x1000, 0x12);        /* imm high -- NEIGHBOUR  */
        seam_poke(lo + 0x1001, 0xA3);
        seam_poke(lo + 0x1002, 0x40);
        seam_poke(lo + 0x1003, 0x00);
        seam_poke(lo + 0x1004, 0xF4);
        break;
    case 3:                                  /* moffs across        */
        seam_poke(lo + 0x0FFE, 0xA1);        /* mov ax,[moffs16]    */
        seam_poke(lo + 0x0FFF, 0x20);        /* moffs low  -- last byte */
        seam_poke(lo + 0x1000, 0x00);        /* moffs high -- NEIGHBOUR */
        seam_poke(lo + 0x1001, 0xA3);
        seam_poke(lo + 0x1002, 0x40);
        seam_poke(lo + 0x1003, 0x00);
        seam_poke(lo + 0x1004, 0xF4);
        break;
    /* ---- JUMPS, in a 32-bit code segment (2026-12-05). R10 is a host pointer
       and a jump that stays in the granule does not fold (JUMP_NEAR/JUMP_LIN,
       cpu_exec.S). The window is "target at granule offset <= 0xFF0": one byte
       further and the instruction at the target may not fit, so the dispatch
       must fold and stage it. Each payload is mov eax,imm32 / mov [40h],eax /
       hlt, eleven bytes. */
    case 4:                                  /* to 0xFF0: last in-window start */
        code_seam_emit(lo + 0x0F80, (const uint8_t[]){0xEB, 0x6E}, 2);
        code_seam_payload(lo + 0x0FF0, 0x4444);
        break;
    case 5:                                  /* to 0xFF1: must fold and stage */
        code_seam_emit(lo + 0x0F80, (const uint8_t[]){0xEB, 0x6F}, 2);
        code_seam_payload(lo + 0x0FF1, 0x5555);
        break;
    case 6:                                  /* forward, out of the granule */
        code_seam_emit(lo + 0x0FE0, (const uint8_t[]){0xEB, 0x22}, 2);
        code_seam_payload(lo + 0x1004, 0x6666);
        break;
    case 7:                                  /* backward to offset 0 */
        code_seam_emit(lo + 0x0200, (const uint8_t[]){0xE9, 0xFB, 0xFD, 0xFF, 0xFF}, 5);
        code_seam_payload(lo + 0x0000, 0x7777);
        break;
    case 8:                                  /* backward, out of the HIGH granule */
        code_seam_emit(lo + 0x1010, (const uint8_t[]){0xE9, 0xEB, 0xFD, 0xFF, 0xFF}, 5);
        code_seam_payload(lo + 0x0E00, 0x8888);
        break;
    case 9:                                  /* call rel32 / ret, in the granule */
        code_seam_emit(lo + 0x0D00, (const uint8_t[]){0xE8, 0x3B, 0, 0, 0,
                                                      0xA3, 0x40, 0, 0, 0, 0xF4}, 11);
        code_seam_emit(lo + 0x0D40, (const uint8_t[]){0xB8, 0x99, 0x99, 0, 0, 0xC3}, 6);
        break;
    /* ---- the same window in a 16-BIT code segment (JUMP_NEAR's other body).
       Payload: mov ax,imm16 / mov [40h],ax / hlt, seven bytes. */
    case 10:                                 /* to 0xFF0 */
        code_seam_emit(lo + 0x0F80, (const uint8_t[]){0xEB, 0x6E}, 2);
        code_seam_emit(lo + 0x0FF0, (const uint8_t[]){0xB8, 0xAA, 0xAA, 0xA3, 0x40, 0, 0xF4}, 7);
        break;
    case 11:                                 /* to 0xFF1: must fold and stage */
        code_seam_emit(lo + 0x0F80, (const uint8_t[]){0xEB, 0x6F}, 2);
        code_seam_emit(lo + 0x0FF1, (const uint8_t[]){0xB8, 0xBB, 0xBB, 0xA3, 0x40, 0, 0xF4}, 7);
        break;
    case 12:                                 /* jnz backward, taken, in the granule */
        code_seam_emit(lo + 0x0300, (const uint8_t[]){0xB8, 0xCC, 0xCC, 0xEB, 0x10}, 5);
        code_seam_emit(lo + 0x0315, (const uint8_t[]){0x85, 0xC0, 0x75, 0xEC}, 4);   /* test ax,ax / jnz 0305h */
        code_seam_emit(lo + 0x0305, (const uint8_t[]){0xA3, 0x40, 0, 0xF4}, 4);
        break;
    default:                                 /* opcode is the last byte */
        seam_poke(lo + 0x0FFF, 0x89);        /* mov [disp16],ax        */
        seam_poke(lo + 0x1000, 0x06);        /* ModRM    -- NEIGHBOUR  */
        seam_poke(lo + 0x1001, 0x40);        /* disp low -- NEIGHBOUR  */
        seam_poke(lo + 0x1002, 0x00);
        seam_poke(lo + 0x1003, 0xF4);
        break;
    }
}

/* ---- case 13: THE CODE GRANULE'S FRAME, taken by a fault INSIDE the
 * instruction ---------------------------------------------------------------
 *
 * A fold-site read that traps runs the pager in the middle of the instruction,
 * and some handlers fetch the rest of it -- an immediate -- through R10 only
 * after that access: 69/6B IMUL, C0/C1, F6/F7 TEST, 0F A4/AC. A picker that
 * hands R10's frame to the faulting page gives the immediate that page's bytes
 * at the same offset. Dark Forces' mission 1 load, 2026-12-22/23: imul
 * eax,[eax+1Ch],0A4h multiplied by 0x7D2400BF out of its sector table and the
 * walk stopped at a MEM_FAULT, in three loads of six on the console.
 *
 * Two frames, three pages: code C, data D, other O. D is written and pushed to
 * the pagefile, C and O are resident, and C is made strictly COLDER than O --
 * so the picker's first choice for D's fault is the code frame. The guest runs
 * imul eax,[eax+1Ch],0A4h / hlt in a 32-bit segment with [eax+1Ch] = 19 in D,
 * and D holds 0x7D2400BF at the immediate's own offset. Right: 19 * 0A4h.
 * The old picker: 19 * 7D2400BFh. -DX86_PG_CODE_VETO=0 is that picker
 * (tests/test_seam.py --frame-negative). */
static uint32_t frames_ex0, frames_pf0;
static void frames_setup(uint32_t pages, uint32_t frames)
{
    for (uint32_t i = 0; i < 16; i++)
        code_seam_r[i] = 0;
    frames_ex0 = x86_pg_exhausted;
    frames_pf0 = pgf_fail;
    x86_pager_reset();
    x86_livemap_clear();
    x86_pager_set_backing(pgf_read, pgf_write);
    pgf_first_slot = SEAM_FIRST;
    x86_pager_own(SEAM_FIRST, pages);
    x86_pager_add_frames(test_ram + SEAM_LOW_OFF, X86_PG_POOL_BYTES(frames));
    for (uint32_t i = 0; i < 5; i++)
        guest_page_table[SEAM_FIRST + i] = FOLD_INVALID;
}
/* The pages that are in memory, by bit. */
static uint32_t frames_in(void)
{
    uint32_t in = 0;
    for (uint32_t i = 0; i < 5; i++)
        in |= (uint32_t)(x86_pager_slack(SEAM_FIRST + i) != NULL) << i;
    return in;
}
/* The guest, from eip in a 32-bit segment to its HLT; then no pager again. */
static void frames_run(uint32_t eip, uint32_t eax, uint32_t ecx)
{
    memset(&cpu_state_dtcm, 0, sizeof(cpu_state_dtcm));
    cpu_state_dtcm.sp_wrap = X86_SP_WRAP_16;
    for (int i = 0; i < 6; i++)
        cpu_state_dtcm.segs[i].limit = 0xFFFFFFFF;
    cpu_state_dtcm.segs[X86_CPU_SEG_CS].flags |= 0x40;      /* D: 32-bit */
    cpu_state_dtcm.regs[0] = eax;
    cpu_state_dtcm.regs[1] = ecx;
    cpu_state_dtcm.eip = eip;
    cpu_state_dtcm.pit_reload  = 0xFFFFFFFF;
    cpu_state_dtcm.pit_counter = 0xFFFFFFFF;
    x86_livemap_clear();
    x86_cpu_interp_asm();

    code_seam_r[0] = cpu_state_dtcm.exit_reason;            /* 6 = HLT */
    code_seam_r[1] = cpu_state_dtcm.regs[0];
    code_seam_r[5] = x86_pg_exhausted - frames_ex0;
    code_seam_r[8] = code_seam_case;
    code_seam_r[9] = pgf_fail - frames_pf0;
    code_seam_r[10] = cpu_state_dtcm.eip;
}
static void frames_done(void)
{
    x86_pager_set_backing(NULL, NULL);
    x86_pager_reset();
    for (uint32_t i = 0; i < 5; i++)
        guest_page_table[SEAM_FIRST + i] = FOLD_INVALID;
}

static void code_frame_test_run(void)
{
    const uint32_t c = SEAM_FIRST << 12, d = (SEAM_FIRST + 1u) << 12,
                   o = (SEAM_FIRST + 2u) << 12;
    static const uint8_t prog[8] = { 0x69, 0x40, 0x1C, 0xA4, 0, 0, 0, 0xF4 };
    static const uint8_t wrong[4] = { 0xBF, 0x00, 0x24, 0x7D };
    const uint32_t ev0 = x86_pg_evictions, ve0 = x86_pg_code_veto;

    frames_setup(3, 2);
    /* D: the operand, and what a fetch off the wrong page returns. */
    seam_poke(d + 0x2C, 19);
    code_seam_emit(d + 0x103, wrong, 4);
    /* C: the program, its immediate at +103h. */
    code_seam_emit(c + 0x100, prog, 8);
    /* D colder than C, then O in: D goes to the pagefile. Every poke noted
       its page in the live-pointer ring (eight slots), which would veto C and
       D by accident; the core clears it before every entry to the guest. */
    x86_pager_decay();
    x86_pager_note_eip(c);
    x86_livemap_clear();
    seam_poke(o, 0x55);
    /* C colder than O: the picker's first choice is the code frame. */
    x86_pager_decay();
    x86_pager_note_eip(o);
    code_seam_r[6] = frames_in() == 5u;

    frames_run(c + 0x100, d + 0x10, 0);                     /* [eax+1Ch] = D+2Ch */
    code_seam_r[2] = 19u * 0xA4u;
    code_seam_r[3] = 19u * 0x7D2400BFu;                     /* off D's page */
    code_seam_r[4] = x86_pg_evictions - ev0;
    code_seam_r[7] = x86_pg_code_veto - ve0;
    frames_done();
}

/* ---- case 14: AN ACCESS THAT ENDS WHERE THE MEMORY DOES -------------------
 *
 * SEAM_CHECK fires for a dword that only touches the end of its page, so one at
 * the end of a region asks for a page that is nobody's. That fault fails and says
 * nothing about frames; taken for "the pool is empty" it had every later straddle
 * refused, silently, until a frame was free -- which with a full pool is never.
 * Four frames, five pages: code C, A and B that a dword lies across, O that can
 * go, L the last of the region. The guest reads L's last dword, then the one across
 * A and B, then writes it. */
static void region_end_test_run(void)
{
    const uint32_t c = SEAM_FIRST << 12, l = c + 0x4000u;
    static const uint8_t prog[19] = {
        0x8B, 0x05, 0xFC, 0x0F + ((SEAM_FIRST + 4u) << 4 & 0xF0), (SEAM_FIRST + 4u) >> 4, 0,   /* mov eax,[L+FFCh] */
        0x8B, 0x1D, 0xFE, 0x0F + ((SEAM_FIRST + 1u) << 4 & 0xF0), (SEAM_FIRST + 1u) >> 4, 0,   /* mov ebx,[A+FFEh] */
        0x89, 0x0D, 0xFE, 0x0F + ((SEAM_FIRST + 1u) << 4 & 0xF0), (SEAM_FIRST + 1u) >> 4, 0,   /* mov [A+FFEh],ecx */
        0xF4 };
    static const uint8_t want[4] = { 0x11, 0x22, 0x33, 0x44 };

    frames_setup(5, 4);
    code_seam_emit(c + 0x2000u, want + 2, 2);
    x86_pager_decay();
    code_seam_emit(c + 0x1FFEu, want, 2);
    code_seam_emit(l + 0xFFC, want, 4);
    seam_poke(c + 0x3000u, 0x55);
    x86_livemap_clear();
    code_seam_emit(c + 0x100, prog, sizeof prog);           /* B, the oldest, goes */
    code_seam_r[6] = frames_in() | x86_pg_frames_free << 8; /* all but B: 1Bh */
    *(uint32_t *)(void *)x86_pager_slack(SEAM_FIRST + 1u) = 0;

    frames_run(c + 0x100, 0, 0xA5B6C7D8);
    code_seam_r[2] = cpu_state_dtcm.regs[3];
    code_seam_r[3] = seam_peek(c + 0x2000u);                /* B6h */
    frames_done();
}

static void code_seam_test_run(void)
{
    if (code_seam_case == 13) {
        code_frame_test_run();
        return;
    }
    if (code_seam_case == 14) {
        region_end_test_run();
        return;
    }
    static const uint16_t start_ip[13] = { 0x0FFD, 0x0FFE, 0x0FFF, 0x0FFE,
                                           0x0F80, 0x0F80, 0x0FE0, 0x0200, 0x1010, 0x0D00,
                                           0x0F80, 0x0F80, 0x0300 };
    static const uint16_t expect[13]   = { 0x5678, 0x1234, 0xABCD, 0x5678,
                                           0x4444, 0x5555, 0x6666, 0x7777, 0x8888, 0x9999,
                                           0xAAAA, 0xBBBB, 0xCCCC };
    uint32_t c = code_seam_case < 13 ? code_seam_case : 2;

    for (uint32_t i = 0; i < 16; i++)
        code_seam_r[i] = 0;

    uint32_t rel0 = x86_code_relocs, o0 = x86_seam_overflow;

    /* The same deliberately non-contiguous fold the operand arm installs: one
       frame from each of two extents 48 KB apart, so granule N+1 is emphatically
       not the host memory after granule N. */
    x86_pager_reset();
    guest_page_table[SEAM_FIRST]     = FOLD_INVALID;
    guest_page_table[SEAM_FIRST + 1] = FOLD_INVALID;
    x86_pager_own(SEAM_FIRST, 2);
    x86_pager_add_frames(test_ram + SEAM_LOW_OFF,  X86_PG_POOL_BYTES(1));
    x86_pager_add_frames(test_ram + SEAM_HIGH_OFF, X86_PG_POOL_BYTES(1));
    seam_poke(SEAM_FIRST << 12, 0);
    seam_poke((SEAM_FIRST + 1u) << 12, 0);

    code_seam_poke_prog();

    /* Paint the low granule's slack. An instruction fetched with an unproven
       threaded k reads THESE bytes for everything past the boundary, and 0xEE
       is visible on sight where a zero would read as a plausible encoding. */
    uint8_t *slack = x86_pager_slack(SEAM_FIRST);
    code_seam_r[6] = (slack != NULL);
    if (slack)
        memset(slack, 0xEE, X86_PG_SLACK);
    code_seam_r[7] = (guest_page_table[SEAM_FIRST]
                      != guest_page_table[SEAM_FIRST + 1]);

    memset(&cpu_state_dtcm, 0, sizeof(cpu_state_dtcm));

    cpu_state_dtcm.sp_wrap = X86_SP_WRAP_16;
    for (int i = 0; i < 6; i++) {
        cpu_state_dtcm.segs[i].limit = 0xFFFFFFFF;
        cpu_state_dtcm.segs[i].sel   = SEAM_SEG;
        cpu_state_dtcm.segs[i].base  = (uint32_t)SEAM_SEG << 4;
    }
    cpu_state_dtcm.regs[0] = 0xABCD;   /* EAX -- case 2's stored value */
    if (c >= 4 && c <= 9) {            /* the jump cases: a 32-bit code segment */
        cpu_state_dtcm.segs[X86_CPU_SEG_CS].flags |= 0x40;      /* D */
        cpu_state_dtcm.regs[4] = 0x0800;                        /* ESP, case 9 */
    }
    cpu_state_dtcm.eip = start_ip[c];
    cpu_state_dtcm.pit_reload  = 0xFFFFFFFF;
    cpu_state_dtcm.pit_counter = 0xFFFFFFFF;
    x86_cpu_interp_asm();

    uint32_t lo = SEAM_FIRST << 12;
    code_seam_r[0] = cpu_state_dtcm.exit_reason;                 /* 6 = HLT */
    code_seam_r[1] = seam_peek(lo + 0x0040)
                     | (seam_peek(lo + 0x0041) << 8);
    code_seam_r[2] = expect[c];
    code_seam_r[3] = cpu_state_dtcm.regs[0] & 0xFFFF;   /* AX */
    code_seam_r[4] = x86_code_relocs - rel0;
    code_seam_r[5] = x86_seam_overflow - o0;
    code_seam_r[8] = code_seam_case;
    code_seam_r[9] = slack ? slack[0] : 0xFFFFFFFFu;
    code_seam_r[10] = cpu_state_dtcm.eip;

    /* Leave the two granules the way the rest of the harness expects them --
       0xC0000 is past the end of test_ram, so UNMAPPED. */
    x86_pager_reset();
    guest_page_table[SEAM_FIRST]     = FOLD_INVALID;
    guest_page_table[SEAM_FIRST + 1] = FOLD_INVALID;
}

static void dosfile_test_run(void)
{
    static const uint8_t hle_vectors[] = {
        0x08, 0x09, 0x10, 0x16, 0x1A, 0x20, 0x21,
    };

    for (int i = 0; i < 40; i++)
        dosfile_r[i] = 0;
    memset(&test_ram[DOSF_RES], 0, 128);
    memset(&test_ram[DOSF_BUF], 0, 1024);
    memset(&test_ram[DOSF_NAME1], 0, 64);
    memset(&test_ram[0x6FE0], 0, 64);

    x86_video_init(cga_test_vram, cga_test_palette);
    x86_video_set_aperture(vga_test_aperture, vga_test_pal);
    x86_bios_init();
    x86_hle_install(hle_vectors, sizeof(hle_vectors));

    /* The image the host wrote into dosfile_img IS the guest's floppy. */
    x86_disk_set_memory(dosfile_img, DOSFILE_IMG_BYTES);
    dosfile_r[36] = (uint32_t)card_mount();

    memcpy(&test_ram[DOSF_STR + 0x00], "TEST.INI", 9);
    memcpy(&test_ram[DOSF_STR + 0x10], "NOPE.INI", 9);
    memcpy(&test_ram[DOSF_STR + 0x20], "*.INI", 6);
    memcpy(&test_ram[DOSF_STR + 0x30], "A:TEST.INI", 11);
    memcpy(&test_ram[DOSF_STR + 0x40], "test.ini", 9);
    memcpy(&test_ram[DOSF_STR + 0x50], "NUL", 4);
    memcpy(&test_ram[DOSF_STR + 0x60], "COMSPR.INI", 11);
    memcpy(&test_ram[DOSF_STR + 0x71], "????????INI", 11);  /* FCB, drive 0 */
    memcpy(&test_ram[DOSF_STR + 0x91], "NOPE    INI", 11);
    memcpy(&test_ram[DOSF_CODE], dosfile_guest_code,
           sizeof(dosfile_guest_code));

    kbd_test_reset_cpu(DOSF_CODE);
    dosfile_r[37] = kbd_test_run_to_halt();

    for (int i = 0; i < 35; i++)
        dosfile_r[i] = (uint16_t)(test_ram[DOSF_RES + i * 2] |
                                  (test_ram[DOSF_RES + i * 2 + 1] << 8));
    for (int i = 38; i < 40; i++)               /* 36/37: mount, exit reason */
        dosfile_r[i] = (uint16_t)(test_ram[DOSF_RES + i * 2] |
                                  (test_ram[DOSF_RES + i * 2 + 1] << 8));
}

/* --------------------------------------------------------------------------
 * DOS FCB file I/O (AH=0Fh/10h/13h-16h/21h/23h/27h), from guest code, on the
 * same host-built floppy as the handle arm (run_dosfile_flag == 2).
 *
 * Stunt Driver (1990) reads its data through FCBs; with every one of these
 * answered "invalid function" it never left its first screen. The results are
 * AL (and CX / the random record where the call moves them) at DOSB_RES, the
 * DTA copies at 0x5000+; tests/test_dos.py fcb_test() holds the expectations.
 */
#define DOSB_RES    0x4100u
#define DOSB_FCB1   0x4200u     /* TEST.INI, the reader                    */
#define DOSB_FCB2   0x4240u     /* TEST.INI, size only (record size 1)     */
#define DOSB_FCB3   0x4280u     /* NOPE.INI, not on the disk               */
#define DOSB_FCB4   0x42C0u     /* NEW.DAT, created, written, deleted      */

#define B_LO(a) (uint8_t)(a), (uint8_t)((a) >> 8)
#define B_CALL(ah, fcb) 0xB4, (ah), 0xBA, B_LO(fcb), 0xCD, 0x21
#define B_AL(res)       0xA2, B_LO(res)                      /* mov [res],al */
#define B_W(addr, v)    0xC7, 0x06, B_LO(addr), B_LO(v)      /* mov word     */
#define B_COPY(src, dst, n) 0xBE, B_LO(src), 0xBF, B_LO(dst), \
                            0xB9, B_LO(n), 0xFC, 0xF3, 0xA4  /* rep movsb    */

static const uint8_t dosfcb_guest_code[] = {
    0xB4, 0x1A, 0xBA, B_LO(0x4800), 0xCD, 0x21,              /* DTA 0x4800  */
    B_CALL(0x0F, DOSB_FCB1), B_AL(DOSB_RES + 0x00),          /* open        */
    B_CALL(0x14, DOSB_FCB1), B_AL(DOSB_RES + 0x02),          /* seq read r0 */
    B_COPY(0x4800, 0x5000, 128),
    B_W(DOSB_FCB1 + 0x21, 5), B_W(DOSB_FCB1 + 0x23, 0),      /* random = 5  */
    B_CALL(0x21, DOSB_FCB1), B_AL(DOSB_RES + 0x04),          /* partial     */
    B_COPY(0x4800, 0x5100, 128),
    B_W(DOSB_FCB1 + 0x21, 1),                                /* random = 1  */
    0xB9, B_LO(2),                                           /* CX = 2      */
    B_CALL(0x27, DOSB_FCB1), B_AL(DOSB_RES + 0x06),          /* block read  */
    0x89, 0x0E, B_LO(DOSB_RES + 0x08),                       /* CX          */
    0xA1, B_LO(DOSB_FCB1 + 0x21), 0xA3, B_LO(DOSB_RES + 0x0A),
    B_COPY(0x4800, 0x5200, 256),
    B_W(DOSB_FCB2 + 0x0E, 1),                                /* recsize 1   */
    B_CALL(0x23, DOSB_FCB2), B_AL(DOSB_RES + 0x0C),          /* file size   */
    0xA1, B_LO(DOSB_FCB2 + 0x21), 0xA3, B_LO(DOSB_RES + 0x0E),
    0xA1, B_LO(DOSB_FCB2 + 0x23), 0xA3, B_LO(DOSB_RES + 0x10),
    B_CALL(0x10, DOSB_FCB1), B_AL(DOSB_RES + 0x12),          /* close       */
    B_CALL(0x0F, DOSB_FCB3), B_AL(DOSB_RES + 0x14),          /* missing     */
    0xB4, 0x1A, 0xBA, B_LO(0x5200), 0xCD, 0x21,              /* DTA = rec 1 */
    B_CALL(0x16, DOSB_FCB4), B_AL(DOSB_RES + 0x16),          /* create      */
    B_CALL(0x15, DOSB_FCB4), B_AL(DOSB_RES + 0x18),          /* seq write   */
    B_CALL(0x10, DOSB_FCB4),
    B_W(DOSB_FCB4 + 0x0E, 1),
    B_CALL(0x23, DOSB_FCB4),
    0xA1, B_LO(DOSB_FCB4 + 0x21), 0xA3, B_LO(DOSB_RES + 0x1A), /* its size  */
    0xB4, 0x1A, 0xBA, B_LO(0x4A00), 0xCD, 0x21,              /* DTA 0x4A00  */
    B_CALL(0x0F, DOSB_FCB4),
    0xC6, 0x06, B_LO(DOSB_FCB4 + 0x20), 0x00,                /* record 0    */
    B_CALL(0x14, DOSB_FCB4), B_AL(DOSB_RES + 0x1C),          /* read back   */
    B_CALL(0x10, DOSB_FCB4),
    B_CALL(0x13, DOSB_FCB4), B_AL(DOSB_RES + 0x1E),          /* delete      */
    B_CALL(0x0F, DOSB_FCB4), B_AL(DOSB_RES + 0x20),          /* gone        */
    0xF4,                                                    /* HLT         */
};

/* The FCB arm WRITES (create, write, delete), and the plain memory backing is
   read-only, so the same image is served through the reader/writer pair. */
static int dosfcb_rd(void *ctx, void *dst, uint32_t off, uint32_t n)
{
    (void)ctx;
    memcpy(dst, &dosfile_img[off], n);
    return 0;
}

static int dosfcb_wr(void *ctx, const void *src, uint32_t off, uint32_t n)
{
    (void)ctx;
    memcpy(&dosfile_img[off], src, n);
    return 0;
}

static void dosfcb_plant(uint32_t at, const char *name11)
{
    memset(&test_ram[at], 0, 37);
    memcpy(&test_ram[at + 1], name11, 11);
}

static void dosfcb_test_run(void)
{
    static const uint8_t hle_vectors[] = {
        0x08, 0x09, 0x10, 0x16, 0x1A, 0x20, 0x21,
    };

    for (int i = 0; i < 40; i++)
        dosfile_r[i] = 0;
    memset(&test_ram[DOSB_RES], 0, 64);
    memset(&test_ram[0x4800], 0, 0x600);
    memset(&test_ram[0x5000], 0, 0x300);

    x86_video_init(cga_test_vram, cga_test_palette);
    x86_video_set_aperture(vga_test_aperture, vga_test_pal);
    x86_bios_init();
    x86_hle_install(hle_vectors, sizeof(hle_vectors));

    x86_disk_set_reader(dosfcb_rd, dosfile_img, DOSFILE_IMG_BYTES);
    x86_disk_set_writer(dosfcb_wr);
    dosfile_r[36] = (uint32_t)card_mount();

    dosfcb_plant(DOSB_FCB1, "TEST    INI");
    dosfcb_plant(DOSB_FCB2, "TEST    INI");
    dosfcb_plant(DOSB_FCB3, "NOPE    INI");
    dosfcb_plant(DOSB_FCB4, "NEW     DAT");
    memcpy(&test_ram[DOSF_CODE], dosfcb_guest_code, sizeof(dosfcb_guest_code));

    kbd_test_reset_cpu(DOSF_CODE);
    dosfile_r[37] = kbd_test_run_to_halt();
    x86_disk_set_writer(NULL);

    for (int i = 0; i < 17; i++)
        dosfile_r[i] = (uint16_t)(test_ram[DOSB_RES + i * 2] |
                                  (test_ram[DOSB_RES + i * 2 + 1] << 8));
    /* What open left in the FCB: record size and file size. */
    dosfile_r[20] = (uint16_t)(test_ram[DOSB_FCB1 + 0x0E] |
                               (test_ram[DOSB_FCB1 + 0x0F] << 8));
    dosfile_r[21] = (uint32_t)(test_ram[DOSB_FCB1 + 0x10] |
                               (test_ram[DOSB_FCB1 + 0x11] << 8) |
                               (test_ram[DOSB_FCB1 + 0x12] << 16) |
                               ((uint32_t)test_ram[DOSB_FCB1 + 0x13] << 24));
}

/*
 * CD-ROM self-test (tests/test_cd.py): drive D: and MSCDEX from GUEST code.
 *
 * The host writes three things before arming the flag: an ISO 9660 image (or
 * its raw 2,352-byte form) into cdtest_img, a FAT12 floppy into dosfile_img
 * (so the hard-disk path is live underneath and a C: request can be told
 * apart from a D: one), and an assembled guest program at CDT_CODE. The
 * program writes its results into guest memory; the host reads them there.
 */
/* The image lives in guest RAM the program never touches (0x80000 up): the
   harness's own RAM_EMU has no 64 KB to spare. */
#define CDT_IMG_OFF   0x80000u
#define CDT_IMG_BYTES (64u * 1024u)
volatile uint32_t cdtest_img_len;
volatile uint32_t run_cdtest_flag = 0;
volatile uint32_t cdtest_r[4];
/* Nonzero: the floppy takes writes (the FCB arm's RAM writer), for guests that
   create files -- tests/test_dosbox_p1.py. test_cd leaves it 0. */
volatile uint32_t cdtest_writable;
#define CDT_CODE 0x3000u

static int cdtest_read(uint32_t off, void *dst, uint32_t n)
{
    if (off > cdtest_img_len || n > cdtest_img_len - off || cdtest_img_len > CDT_IMG_BYTES)
        return -1;
    memcpy(dst, test_ram + CDT_IMG_OFF + off, n);
    return 0;
}

static void cdtest_run(void)
{
    static const uint8_t hle_vectors[] = {
        0x08, 0x09, 0x10, 0x15, 0x16, 0x1A, 0x20, 0x21, 0x2F, 0x33,
    };
    /* The driver is on for this arm (test_dosbox_p1's mouse calls); nothing
       moves it, so no event is ever raised. */
    x86_mouse_enabled = 1;
    x86_mouse_reset_state();
    x86_video_init(cga_test_vram, cga_test_palette);
    x86_video_set_aperture(vga_test_aperture, vga_test_pal);
    x86_bios_init();
    x86_hle_install(hle_vectors, sizeof(hle_vectors));
    x86_map_fixed(0xFF000u, test_ram + 0x90000, 4096u);    /* AH=0Dh runs in it */
    x86_bios_rom_install();
    if (cdtest_writable) {
        x86_disk_set_reader(dosfcb_rd, dosfile_img, DOSFILE_IMG_BYTES);
        x86_disk_set_writer(dosfcb_wr);
    } else {
        x86_disk_set_memory(dosfile_img, DOSFILE_IMG_BYTES);
    }
    cdtest_r[0] = (uint32_t)card_mount();
    cdtest_r[1] = (uint32_t)x86_cd_mount(cdtest_read, 3);
    kbd_test_reset_cpu(CDT_CODE);
    cdtest_r[2] = kbd_test_run_to_halt();
    cdtest_r[3] = x86_cd_reads;
    x86_cd_unmount();
    x86_disk_set_writer(NULL);
    x86_mouse_enabled = 0;
}

/* --------------------------------------------------------------------------
 * A TEXT SCREEN IN THE PROGRAM'S OWN CHARACTERS (x86_video.c, text_card_render),
 * run_owntext_flag: 1 = run the guest at CDT_CODE to its HLT and paint, 2 = paint
 * again (the host has changed registers or cells in between). Guest and expected
 * picture come from tests/test_owntext.py.
 */
volatile uint32_t run_owntext_flag = 0;
volatile uint32_t owntext_r[2];

static void owntext_run(int run)
{
    static const uint8_t hle_vectors[] = { 0x08, 0x09, 0x10, 0x16, 0x1A, 0x20, 0x21 };

    if (run) {
        const uint32_t keep = guest_page_table_ptr[0xFF];

        x86_video_init(cga_test_vram, cga_test_palette);
        x86_video_set_aperture(vga_test_aperture, vga_test_pal);
        x86_video_map();
        x86_bios_init();
        x86_hle_install(hle_vectors, sizeof(hle_vectors));
        x86_map_fixed(0xFF000u, test_ram + 0x90000, 4096u);
        x86_bios_rom_install();         /* the font INT 10h AX=1130h points at */
        kbd_test_reset_cpu(CDT_CODE);
        owntext_r[0] = kbd_test_run_to_halt();
        guest_page_table_ptr[0xFF] = keep;
        x86_code_invalidate();
    }
    memset(cga_test_out, 0xEE, 320 * 240);
    {
        uint32_t t0 = DWT_CYCCNT;
        x86_video_render(cga_test_out, 320);
        owntext_r[1] = DWT_CYCCNT - t0;
    }
}

/* --------------------------------------------------------------------------
 * THE BIOS ROM TAKES NO STORE (x86_mem.c, x86_rom_protect), run_romtest_flag:
 * 1 = protected, 2 = the same guest with the two pages mapped like RAM, which
 * is the negative control. The pages are laid out as src/main.c lays them: the
 * BIOS page, then the open-bus page whose first eight bytes it borrows for a
 * straddle at FFFFF/100000. The guest code at CDT_CODE and the routine at
 * F000:F900 come from tests/test_rom.py.
 */
volatile uint32_t run_romtest_flag = 0;
volatile uint32_t romtest_r[4];
uint8_t romtest_code[16];                   /* goes to F000:F900 */

static void romtest_run(int protect)
{
    uint8_t *id = vga_test_aperture, *bus = vga_test_aperture + 4096;
    uint32_t keep[16];

    memcpy(keep, &guest_page_table_ptr[0xF0], sizeof(keep));
    memset(bus, 0xFF, 4096);
    for (uint32_t lin = 0xF0000u; lin < 0x100000u; lin += 4096u)
        x86_map_fixed(lin, bus, 4096u);
    x86_map_fixed(0xFF000u, id, 4096u);
    x86_seam_fixed_slack(0xFFu, bus);
    x86_bios_rom_install();
    if (protect)
        x86_rom_protect(bus, id);
    /* After the protection: host-side code still writes the ROM. */
    x86_guest_copy_in(0xFF900u, romtest_code, sizeof(romtest_code));
    x86_rom_stores = 0;
    kbd_test_reset_cpu(CDT_CODE);
    romtest_r[0] = kbd_test_run_to_halt();
    romtest_r[1] = x86_rom_stores;
    romtest_r[2] = id[0xFFEu] | ((uint32_t)id[0xFF5u] << 8)
                 | ((uint32_t)id[0x900u] << 16);
    romtest_r[3] = x86_seam_overflow;
    x86_seam_fixed_slack(0, NULL);
    memcpy(&guest_page_table_ptr[0xF0], keep, sizeof(keep));
    x86_code_invalidate();
}

/* --------------------------------------------------------------------------
 * THE MODULE LOADER (x86_mod.c), run_modtest_flag == 1. The host writes a
 * module FILE (header + image) into modtest_img; the reader serves it as
 * TESTMOD, the slot is a buffer here, and the guest code at CDT_CODE makes the
 * call the table routes to it (INT 21h AH=EEh) -- twice, so a second load
 * would show. tests/test_mod.py builds good and bad files and reads modtest_r.
 */
#define MODT_IMG_BYTES 9000u
uint8_t modtest_img[MODT_IMG_BYTES] __attribute__((aligned(8)));
volatile uint32_t modtest_img_len;
volatile uint32_t run_modtest_flag = 0;
volatile uint32_t modtest_r[8];
static uint8_t modtest_slot[X86_MOD_SLOT_BYTES] __attribute__((aligned(8)));

static int modtest_read(const char *name, void *dst, uint32_t off, uint32_t n)
{
    if (strcmp(name, "TESTMOD") != 0 || modtest_img_len > MODT_IMG_BYTES
        || off > modtest_img_len || n > modtest_img_len - off)
        return -1;
    memcpy(dst, modtest_img + off, n);
    return 0;
}

static void modtest_run(void)
{
    static const uint8_t hle_vectors[] = {
        0x08, 0x09, 0x10, 0x16, 0x1A, 0x20, 0x21,
    };
    x86_video_init(cga_test_vram, cga_test_palette);
    x86_video_set_aperture(vga_test_aperture, vga_test_pal);
    x86_bios_init();
    x86_hle_install(hle_vectors, sizeof(hle_vectors));
    memset(modtest_slot, 0, sizeof(modtest_slot));
    x86_mod_reset();
    x86_mod_set_reader(modtest_read);
    x86_mod_set_slot(modtest_slot, sizeof(modtest_slot), 0);
    x86_mod_loads = x86_mod_calls = 0;
    kbd_test_reset_cpu(CDT_CODE);
    modtest_r[0] = kbd_test_run_to_halt();
    modtest_r[1] = x86_mod_loads;
    modtest_r[2] = x86_mod_calls;
    modtest_r[3] = x86_mod_refused;
    modtest_r[4] = (uint32_t)(uintptr_t)modtest_slot;
    modtest_r[5] = x86_mod_build_id;
    modtest_r[6] = (uint32_t)x86_mod_resident;
}

/*
 * Load a real MZ .EXE through x86_dos_exec() and report where everything went.
 *
 * Deliberately reports rather than asserts: the host built the file, so the
 * host is the only side that can say what the loaded image MUST contain, and a
 * check computed by the same code that did the load proves nothing about it.
 */
static void dosexec_test_run(void)
{
    static const uint8_t hle_vectors[] = {
        0x08, 0x09, 0x10, 0x16, 0x1A, 0x20, 0x21,
    };
    for (int i = 0; i < 16; i++)
        dosexec_r[i] = 0;

    x86_video_init(cga_test_vram, cga_test_palette);
    x86_video_set_aperture(vga_test_aperture, vga_test_pal);
    x86_bios_init();
    x86_hle_install(hle_vectors, sizeof(hle_vectors));

    x86_disk_set_memory(dosfile_img, DOSFILE_IMG_BYTES);
    dosexec_r[0] = (uint32_t)card_mount();

    kbd_test_reset_cpu(0);
    x86_dos_arena_init();
    dosexec_r[1] = (uint32_t)x86_dos_exec("LOAD.EXE", "-x");

    dosexec_r[2]  = cpu_state_dtcm.segs[1].sel;      /* CS  */
    dosexec_r[3]  = cpu_state_dtcm.eip;              /* IP  */
    dosexec_r[4]  = cpu_state_dtcm.segs[2].sel;      /* SS  */
    dosexec_r[5]  = cpu_state_dtcm.regs[4] & 0xFFFF; /* SP  */
    dosexec_r[6]  = cpu_state_dtcm.segs[3].sel;      /* DS, which DOS sets to
                                                        the PSP on entry */
    dosexec_r[7]  = cpu_state_dtcm.segs[0].sel;      /* ES, likewise */
    dosexec_r[8]  = x86_dos_psp();
    dosexec_r[9]  = dos_test_walk();                 /* chain still consistent */
    dosexec_r[10] = cpu_state_dtcm.segs[1].base;
}

/*
 * AH=4Bh, end to end: PARENT.EXE EXECs CHILD.EXE, the child writes its
 * sentinels and exits with a code, and the parent has to resume after its own
 * INT 21h to read that code back with AH=4Dh.
 *
 * Run to HALT, once: the child's AH=4Ch must NOT stop the machine (it returns
 * to the parent), and the parent's must. A run that stops on the first AH=4Ch
 * reports exit_reason 1 with the parent's sentinels still zero, which is
 * exactly the failure this arm is for.
 */
static void dosexec2_test_run(void)
{
    static const uint8_t hle_vectors[] = {
        0x08, 0x09, 0x10, 0x16, 0x1A, 0x20, 0x21,
    };
    for (int i = 0; i < 16; i++)
        dosexec2_r[i] = 0;
    memset(&test_ram[DOSEXEC2_MARK], 0, 64);

    x86_video_init(cga_test_vram, cga_test_palette);
    x86_video_set_aperture(vga_test_aperture, vga_test_pal);
    x86_bios_init();
    x86_hle_install(hle_vectors, sizeof(hle_vectors));

    x86_disk_set_memory(dosfile_img, DOSFILE_IMG_BYTES);
    dosexec2_r[0] = (uint32_t)card_mount();

    kbd_test_reset_cpu(0);
    x86_dos_arena_init();
    x86_dos_execs = 0;
    x86_dos_exec_fails = 0;
    x86_dos_exec_depth_max = 0;
    x86_dos_exec_last_err = 0;

    dosexec2_r[1] = (uint32_t)x86_dos_exec("PARENT.EXE", "");
    dosexec2_r[2] = x86_dos_psp();              /* the parent's PSP */
    dosexec2_r[3] = kbd_test_run_to_halt();     /* 1 = the PARENT terminated */
    dosexec2_r[4] = x86_dos_execs;
    dosexec2_r[5] = x86_dos_exec_fails;
    dosexec2_r[6] = x86_dos_exec_last_err;
    dosexec2_r[7] = x86_dos_exec_depth_max;
    dosexec2_r[8] = dos_test_walk();            /* chain still consistent */
    dosexec2_r[9] = x86_dos_psp();              /* the PARENT's again */
    /* The arena after the child is gone. A child that leaks its block leaves
       this well below what the same chain offered before the EXEC. */
    {
        uint16_t largest = 0;
        (void)dos_test_alloc(0xFFFF, &largest);
        dosexec2_r[10] = largest;
    }
}

/*
 * AH=4Bh AL=03h. Same shape as the EXEC arm: mount, load a real HOST.EXE with
 * x86_dos_exec(), run to HLT, and read back what the guests wrote. The arena
 * is checked afterwards because an overlay that allocated anything at all is
 * already wrong -- AL=03h has no MCB of its own.
 */
static void dosovl_test_run(void)
{
    static const uint8_t hle_vectors[] = {
        0x08, 0x09, 0x10, 0x16, 0x1A, 0x20, 0x21,
    };
    for (int i = 0; i < 16; i++)
        dosovl_r[i] = 0;
    memset(&test_ram[DOSOVL_MARK], 0, 32);

    x86_video_init(cga_test_vram, cga_test_palette);
    x86_video_set_aperture(vga_test_aperture, vga_test_pal);
    x86_bios_init();
    x86_hle_install(hle_vectors, sizeof(hle_vectors));

    x86_disk_set_memory(dosfile_img, DOSFILE_IMG_BYTES);
    dosovl_r[0] = (uint32_t)card_mount();

    kbd_test_reset_cpu(0);
    x86_dos_arena_init();
    x86_dos_execs = 0;
    x86_dos_exec_fails = 0;
    x86_dos_exec_last_err = 0;
    x86_dos_overlays = 0;
    x86_dos_overlay_seg = 0;
    x86_dos_overlay_reloc = 0;

    dosovl_r[1] = (uint32_t)x86_dos_exec("HOST.EXE", "");
    dosovl_r[2] = x86_dos_psp();                /* the host program's PSP */
    dosovl_r[3] = kbd_test_run_to_halt();       /* 1 = HOST.EXE terminated */
    dosovl_r[4] = x86_dos_overlays;
    dosovl_r[5] = x86_dos_exec_fails;
    dosovl_r[6] = x86_dos_exec_last_err;
    dosovl_r[7] = x86_dos_overlay_seg;
    dosovl_r[8] = x86_dos_overlay_reloc;
    dosovl_r[9] = dos_test_walk();              /* chain still consistent */
    /* An overlay allocates NOTHING, so the arena must be exactly what it was
       with only HOST.EXE resident. A load that quietly took a block shows up
       here and nowhere else. */
    {
        uint16_t largest = 0;
        (void)dos_test_alloc(0xFFFF, &largest);
        dosovl_r[10] = largest;
    }
    dosovl_r[11] = x86_dos_execs;               /* must stay 0: no process */
}

// External arrays from x86_cpu.c
extern uint32_t (*io_port_read_table[1024])(void *opaque, uint32_t offset, int size_log2);
extern void *io_port_opaque_table[1024];

uint32_t cga_status_read(void *opaque, uint32_t offset, int size_log2) {
    static uint32_t vblank = 0;
    vblank ^= 8; // Toggle bit 3 (VBLANK)
    return vblank;
}

// Dummy Reset_Handler for QEMU execution
void Reset_Handler(void) {
    // Copy .data from its flash load address (nothing did this before, so any
    // non-zero initializer silently read as garbage).
    extern uint32_t _sidata, _sdata, _edata;
    for (uint32_t *src = &_sidata, *dst = &_sdata; dst < &_edata; src++, dst++) {
        *dst = *src;
    }

    // Copy the hot execution loop into ITCM before anything branches into it.
    extern uint32_t _sitcm_load, _sitcm, _eitcm;
    for (uint32_t *src = &_sitcm_load, *dst = &_sitcm; dst < &_eitcm; src++, dst++) {
        *dst = *src;
    }

    // Zero out BSS
    extern uint32_t _sbss;
    extern uint32_t _ebss;
    for (uint32_t *p = &_sbss; p < &_ebss; p++) {
        *p = 0;
    }

    // The harness's own scratch lives in RAM_UC, outside .bss, so it needs
    // zeroing here or a test reads whatever the previous run left.
    extern uint32_t _stestbss, _etestbss;
    for (uint32_t *p = &_stestbss; p < &_etestbss; p++) {
        *p = 0;
    }
    // Same for the mode 13h buffers, which are in AHBRAM for want of room in
    // either AXI region. AHB SRAM's clock is on -- SystemInit enables it.
    extern uint32_t _sahbbss, _eahbbss;
    for (uint32_t *p = &_sahbbss; p < &_eahbbss; p++) {
        *p = 0;
    }

    // Enable DWT Cycle Counter
    CoreDebug_DEMCR |= (1 << 24); 
    DWT_CYCCNT = 0;
    DWT_CTRL |= 1;

#if X86_PROFILE
    /* After DWT is running, before anything dispatches: the profiler reads
       CYCCNT on every dispatch and calibrates itself here. */
    x86_profile_init(0);
#endif

    io_port_read_table[0x3DA] = cga_status_read;

    // Initialize BDA at 0x0400
    // 0x0413: Memory size in KB (uint16_t)
    uint16_t *bda_mem_size = (uint16_t *)&test_ram[0x0413];
    *bda_mem_size = 640;
    
    // Point the interpreter at our statically-placed DTCM state. A retro-go
    // core sets these to dtc_malloc'd memory instead; the assembly is the same.
    guest_page_table_ptr = guest_page_table;
    x86_pager_set_tables(pager_tables, sizeof(pager_tables));
    x86_build_mode_records(mode_record_block);

    // Every page starts unmapped, so a stray access faults loudly instead of
    // landing in ITCM. test_ram is identity-mapped from guest 0, which makes
    // every k identical -- k = host - (idx << 12) = test_ram.
    for (uint32_t i = 0; i < FOLD_ENTRIES; i++) {
        guest_page_table[i] = FOLD_INVALID;
    }
    for (uint32_t i = 0; i < sizeof(test_ram) / 4096; i++) {
        guest_page_table[i] = FOLD_K((uint32_t)test_ram + i * 4096, i);
    }

    // Disable PIT during opcode tests to prevent unexpected IRQs
    cpu_state_dtcm.pit_reload = 0xFFFFFFFF;
    cpu_state_dtcm.pit_counter = 0xFFFFFFFF;

    while (1) {
        // Load the guest from memory-mapped external flash. Host-triggered
        // because reaching 0x90000000 needs OCTOSPI configuration this firmware
        // does not perform -- doing it unconditionally at reset bus-faults on
        // silicon while passing under gwemu, which models extflash as plain RAM.
        if (load_guest_flag) {
            ospi_memmap_for_gwemu();
            vdisk_init((void*)0x90000000, 1474560);

            FATFS fs;
            FRESULT res = f_mount(&fs, "0:", 1);
            if (res == FR_OK) {
                FIL file;
                res = f_open(&file, "0:CAT.EXE", FA_READ);
                if (res == FR_OK) {
                    int load_res = load_mz_executable(&file);
                    benchmark_filesize =
                        (load_res == 0) ? 0x1337 : (0xDD000000 | -load_res);
                    f_close(&file);
                } else {
                    benchmark_filesize = 0xEEEE0000 | res;
                }
            } else {
                benchmark_filesize = 0xFFFF0000 | res;
            }
            load_guest_flag = 0;
        }

        if (run_flag) {
            /* The 8042 hands port 0x60 its byte from an OUTPUT BUFFER, loaded
               by the controller and not by the guest's read (kbd_read_data in
               x86_io.c). A case that queues scancodes therefore needs the
               controller's half run once before the guest looks; with an
               empty queue this does nothing. */
            x86_kbd_latch_next();
            x86_cpu_interp_asm();
            run_flag = 0;
        }

        if (run_benchmark_flag == 2) {
            // Run the game!
            // Set limits for all segments to 0xFFFF
            for (int i = 0; i < 6; i++) {
                cpu_state_dtcm.segs[i].limit = 0xFFFF;
            }
            
            // Set a dummy IDTR
            cpu_state_dtcm.idtr_base = 0x0000;
            cpu_state_dtcm.idtr_limit = 0x3FF;
            
            // Limit execution to 1,000,000 instructions before yielding
            cpu_state_dtcm.pit_counter = 1000000;
            cpu_state_dtcm.pit_reload = 1000000;
            
            while (1) {
                x86_cpu_interp_asm();
                if (cpu_state_dtcm.exit_reason == 2) {
                    uint32_t int_num = cpu_state_dtcm.exit_info;
                    uint32_t ah = (cpu_state_dtcm.regs[0] >> 8) & 0xFF; // EAX=0
                    uint32_t al = cpu_state_dtcm.regs[0] & 0xFF;
                    
                    if (debug_log_idx < 256) {
                        debug_log[debug_log_idx++] = (int_num << 16) | (ah << 8) | al;
                    }
                    
                    if (int_num == 0x20) {
                        // Terminate
                        break;
                    } else if (int_num == 0x21) {
                        if (ah == 0x4C || ah == 0x00) {
                            // Terminate
                            break; 
                        } else if (ah == 0x09) {
                            // Print string (DS:DX)
                        }
                    } else if (int_num == 0x10) {
                        if (ah == 0x00) {
                            // Set video mode
                        }
                    } else if (int_num == 0x08) {
                        // Timer tick
                        uint32_t *bda_timer = (uint32_t *)&test_ram[0x046C];
                        *bda_timer += 1;
                        // Clear pending
                        cpu_state_dtcm.regs[2192/4] = 0; // wait, hard_int_pending is offset 2192, so we need to clear it! Wait, cpu_state_dtcm is a struct, let's just use the pointer
                        *(uint32_t*)((uint8_t*)&cpu_state_dtcm + 2192) = 0;
                    }
                    
                    // After handling, reset exit_reason and resume
                    cpu_state_dtcm.exit_reason = 0;
                } else if (cpu_state_dtcm.exit_reason == 3) { // timer exit
                    cpu_state_dtcm.exit_reason = 0;
                    cpu_state_dtcm.pit_counter = 1000000;
                    // Allow python script to read EIP!
                } else {
                    // Halting or other exit reason
                    break;
                }
            }
            run_benchmark_flag = 0;
        }
        
        if (run_nor_flag == 1) {
            nor_test_run();
            run_nor_flag = 0;
        }

        if (run_norwd_flag == 1) {
            norwd_test_run();
            run_norwd_flag = 0;
        }

        if (run_a20_flag == 1) {
            a20_test_run();
            run_a20_flag = 0;
        }

        if (run_pmode_flag == 1) {
            pmode_test_run();
            run_pmode_flag = 0;
        }

        if (run_arena_flag == 1) {
            arena_test_run();
            run_arena_flag = 0;
        }

        if (run_xms_flag == 1) {
            xms_test_run();
            run_xms_flag = 0;
        }

        if (run_ems_flag == 1) {
            ems_test_run();
            run_ems_flag = 0;
        }

        if (run_pager_flag == 1) {
            pager_test_run();
            run_pager_flag = 0;
        }

        if (run_hma_flag == 1) {
            hma_test_run();
            run_hma_flag = 0;
        }

        if (run_pgfile_flag == 1) {
            pgfile_test_run();
            run_pgfile_flag = 0;
        }

        if (run_seam_flag == 1) {
            seam_test_run();
            run_seam_flag = 0;
        }

        if (run_direct_flag == 1) {
            direct_test_run();
            run_direct_flag = 0;
        }

        if (run_cut_flag == 1) {
            cut_test_run();
            run_cut_flag = 0;
        }

        if (run_code_seam_flag == 1) {
            code_seam_test_run();
            run_code_seam_flag = 0;
        }

        if (run_dos_flag == 1) {
            /* Exercise the arena the way a program does: allocate, allocate,
               free the first, allocate something that only fits if the freed
               block was really reclaimed, then resize. */
            x86_dos_arena_init();
            uint16_t largest0 = 0;
            uint16_t a = dos_test_alloc(0x100, &largest0);
            uint16_t b = dos_test_alloc(0x100, &largest0);
            dos_r[0] = a;
            dos_r[1] = b;
            dos_r[2] = (b > a) ? (b - a) : 0;      /* spacing: 0x101 paras */
            dos_r[3] = dos_test_free(a);
            uint16_t c = dos_test_alloc(0x80, &largest0);
            dos_r[4] = c;
            dos_r[5] = (c == a) ? 1 : 0;           /* reused the hole */
            uint16_t largest = 0;
            dos_r[6] = dos_test_resize(b, 0x40, &largest);
            dos_r[7] = dos_test_alloc(0xFFFF, &largest);
            dos_r[8] = largest;                    /* must report a real size */
            dos_r[9] = dos_test_walk();            /* chain still consistent */
            run_dos_flag = 0;
        }

        /*
         * Arena hardening, driven in STAGES so the host can photograph the
         * whole chain between them. A failed grow has to leave the chain
         * byte-identical, and the only way to prove that is to compare the
         * bytes on either side of the one call -- which means the call has to
         * be a stage of its own.
         *
         * Layout after stage 2:  A(0x100 owned) B(0x100 FREE) C(0x100 owned)
         *                        then the rest of conventional memory, free.
         */
        if (run_dos_flag >= 2 && run_dos_flag <= 7) {
            static uint16_t A, B, C;
            uint16_t l = 0;
            switch (run_dos_flag) {
            case 2:
                x86_dos_arena_init();
                A = dos_test_alloc(0x100, &l);
                B = dos_test_alloc(0x100, &l);
                C = dos_test_alloc(0x100, &l);
                dos_test_free(B);
                dos_r[10] = A;
                dos_r[11] = B;
                dos_r[12] = C;
                break;
            case 3:
                /* THE failed grow. A is followed by free B (0x100) and then by
                   OWNED C, so 0xFFFF cannot be satisfied. It must fail without
                   swallowing B, and report what A could actually grow to:
                   0x100 + 1 + 0x100 = 0x201. */
                dos_r[13] = dos_test_resize(A, 0xFFFF, &l);
                dos_r[14] = l;
                break;
            case 4:
                /* A failed AH=48h must name the TRUE largest free block. The
                   host cross-checks this against its own walk of the chain. */
                dos_r[15] = dos_test_alloc(0xFFFF, &l);
                dos_r[16] = l;
                break;
            case 5:
                /* Coalescing: free C, so B and C and the tail are three
                   adjacent free blocks. A request for exactly B+header+C must
                   land at B -- it only fits if they were merged. */
                dos_r[17] = dos_test_free(C);
                dos_r[18] = dos_test_alloc(0x201, &l);
                dos_r[19] = (dos_r[18] == B) ? 1 : 0;
                break;
            case 6: {
                /* owner 0 is FREE. A block allocated by a caller that passes 0
                   must NOT be recorded as free, and must not be handed out
                   again by the next allocation. */
                x86_dos_arena_init();
                uint16_t z = dos_test_alloc_owner(0x40, 0, &l);
                dos_r[20] = z;
                dos_r[21] = dos_test_owner_of(z);      /* must not be 0 */
                uint16_t y = dos_test_alloc(0x40, &l);
                dos_r[22] = y;
                dos_r[23] = (y != z) ? 1 : 0;
                dos_r[24] = dos_test_walk();
                /* Shrinking a block to ZERO paragraphs puts the new free
                   header on the block's own first paragraph. DOS writes 5
                   bytes there (type, owner, size) and nothing else; we cleared
                   all 16, and on a PSP that wiped PSP:000Ah -- Alone in the
                   Dark's sound driver then went resident to 0000:0000. */
                {
                    uint8_t *q = &test_ram[(uint32_t)y << 4];
                    memset(q + 5, 0xA5, 11);
                    (void)dos_test_resize(y, 0, &l);
                    unsigned kept = 0;
                    for (int i = 5; i < 16; i++)
                        kept += (q[i] == 0xA5);
                    dos_r[25] = kept;                  /* must be 11 */
                }
                break;
            }
            case 7: {
                /* The DOS/4GW shape, in miniature: probe for the largest block
                   with 4Ah BX=0xFFFF, then try 48h for it, over and over,
                   never freeing. This is the loop Dark Forces was measured in
                   -- 17,114 allocations and 34,234 resizes, zero frees, the
                   arena marched to segment 0x896A. What must be true is that
                   the loop is a fixed point: the same answer every time, the
                   chain no size bigger, and a bounded number of header reads
                   per call. */
                x86_dos_arena_init();
                uint16_t P = dos_test_alloc(0x100, &l);
                uint16_t Q = dos_test_alloc(0x100, &l);
                (void)dos_test_alloc(0x100, &l);        /* the wall */
                dos_test_free(Q);
                uint16_t blocks0 = dos_test_walk();
                x86_mcb_reads = 0;
                uint16_t big = 0, first = 0;
                int stable = 1;
                for (int i = 0; i < 256; i++) {
                    big = 0;
                    (void)dos_test_resize(P, 0xFFFF, &big);
                    if (i == 0)
                        first = big;
                    else if (big != first)
                        stable = 0;
                    (void)dos_test_alloc(0xFFFF, &big);
                }
                dos_r[25] = x86_mcb_reads;              /* for 512 calls */
                dos_r[26] = blocks0;
                dos_r[27] = dos_test_walk();            /* must equal blocks0 */
                dos_r[28] = stable;
                dos_r[29] = first;
                break;
            }
            }
            run_dos_flag = 0;
        }

        if (run_hle_flag == 1) {
            /* Plant the same vector set the real core does, so the host can
               check every IVT entry lands in memory DOS will never hand out. */
            static const uint8_t hle_vectors[] = {
                0x08, 0x09, 0x10, 0x16, 0x1A, 0x20, 0x21,
            };
            hle_r = x86_hle_install(hle_vectors, sizeof(hle_vectors));
            run_hle_flag = 0;
        }

        if (run_kbd_flag == 1) {
            kbd_test_run();
            run_kbd_flag = 0;
        }

        if (run_pit_flag == 1) {
            pit_test_run();
            run_pit_flag = 0;
        }

        if (run_sound_flag == 1) {
            sound_test_run();
            run_sound_flag = 0;
        }

        if (run_sbdma_flag == 1) {
            sbdma_test_run();
            run_sbdma_flag = 0;
        }

        if (run_sbadpcm_flag == 1) {
            sbadpcm_test_run();
            run_sbadpcm_flag = 0;
        }

        if (run_sbserve_flag == 1) {
            sbserve_test_run();
            run_sbserve_flag = 0;
        }

        if (run_fm_flag == 1) {
            fm_test_run();
            run_fm_flag = 0;
        }

        if (run_sysinfo_flag == 1) {
            sysinfo_test_run();
            run_sysinfo_flag = 0;
        }

        if (run_osk_flag == 1) {
            osk_test_run();
            run_osk_flag = 0;
        }

        if (run_dosfile_flag == 1) {
            dosfile_test_run();
            run_dosfile_flag = 0;
        }
        if (run_dosfile_flag == 2) {
            dosfcb_test_run();
            run_dosfile_flag = 0;
        }

        if (run_cdtest_flag == 1) {
            cdtest_run();
            run_cdtest_flag = 0;
        }

        if (run_owntext_flag) {
            owntext_run(run_owntext_flag == 1);
            run_owntext_flag = 0;
        }

        if (run_romtest_flag) {
            romtest_run(run_romtest_flag == 1);
            run_romtest_flag = 0;
        }

        if (run_modtest_flag == 1) {
            modtest_run();
            run_modtest_flag = 0;
        }

        if (run_dossys_flag == 1) {
            dossys_test_run();
            run_dossys_flag = 0;
        }

        if (run_dosexec_flag == 1) {
            dosexec_test_run();
            run_dosexec_flag = 0;
        }

        if (run_dosexec2_flag == 1) {
            dosexec2_test_run();
            run_dosexec2_flag = 0;
        }

        if (run_dosovl_flag == 1) {
            dosovl_test_run();
            run_dosovl_flag = 0;
        }

        if (run_video_flag == 1) {
            x86_video_init(cga_test_vram, cga_test_palette);
            x86_video_set_aperture(vga_test_aperture, vga_test_pal);
            /* init clears VRAM; the host's pattern is written after the flag
               is armed, so re-arm ordering matters -- see tests/test_video.py */
            run_video_flag = 2;
        }
        if (run_modeswitch_flag == 1) {
            modeswitch_test_init();
            run_modeswitch_flag = 0;
        }
        if (run_modeswitch_flag == 2) {
            modeswitch_test_set();
            run_modeswitch_flag = 0;
        }
        if (run_modeswitch_flag == 3) {
            modeswitch_test_tty();
            run_modeswitch_flag = 0;
        }
        if (run_planar_flag == 1) {
            planar_test_init();
            run_planar_flag = 0;
        }
        if (run_planar_flag == 2) {
            planar_test_run();
            run_planar_flag = 0;
        }
        if (run_egacap_flag == 1) {
            egacap_test_run();
            run_egacap_flag = 0;
        }
        if (run_egafit_flag == 1) {
            egafit_test_run();
            run_egafit_flag = 0;
        }
        if (run_vcard_flag == 1) {
            vcard_test_run();
            run_vcard_flag = 0;
        }
        if (run_modeyfit_flag == 1) {
            modeyfit_test_run();
            run_modeyfit_flag = 0;
        }
        if (run_modeypage_flag == 1) {
            modeypage_test_run();
            run_modeypage_flag = 0;
        }
        if (run_flatrmw_flag == 1) {
            flatrmw_test_run();
            run_flatrmw_flag = 0;
        }
        if (run_planar_flag == 3) {
            planar_test_unmap();
            run_planar_flag = 0;
        }
        if (run_present_flag) {
            present_test_run(run_present_flag);
            run_present_flag = 0;
        }
        if (run_video_flag == 4) {
            x86_video_set_mode((uint8_t)text_mode_arg);
            run_video_flag = 0;
        }
        if (run_video_flag == 5) {
            x86_video_scroll((uint8_t)text_scroll_arg,
                             (uint8_t)(text_scroll_arg >> 8));
            run_video_flag = 0;
        }
        if (run_video_flag == 6) {
            /* Stream the palette exactly as a guest does: index once to
               0x3C8, then 768 consecutive bytes to 0x3C9. Then read the first
               two entries back through 0x3C7/0x3C9, which is what a fade loop
               does and what a write-only DAC would fail. */
            unsigned i;
            x86_port_write(0x3C8, 0, 1);
            for (i = 0; i < 768; i++)
                x86_port_write(0x3C9, vga_dac_arg[i], 1);
            x86_port_write(0x3C7, 0, 1);
            for (i = 0; i < 6; i++)
                vga_dac_readback[i] = x86_port_read(0x3C9, 1);
            run_video_flag = 0;
        }
        if (run_video_flag == 9) {
            /* Index once, push vga_dac_prewrite filler bytes, then the 768.
               No second 0x3C8: where the palette lands is decided entirely by
               the auto-incrementing write cursor, which is the only thing that
               can rotate r/g/b into each other. */
            unsigned i;
            x86_port_write(0x3C8, 0, 1);
            for (i = 0; i < vga_dac_prewrite; i++)
                x86_port_write(0x3C9, 0, 1);
            for (i = 0; i < 768; i++)
                x86_port_write(0x3C9, vga_dac_arg[i], 1);
            run_video_flag = 0;
        }
        if (run_video_flag == 8) {
            /* The VGA register FILES, probed the way a DOS program detects a
               display: write a register, read it back. WOLF3D does exactly
               `OUT 3D4,0F / OUT 3D5,66 / IN 3D5` and then repeats it against
               the mono alias 3B4/3B5 -- measured off x86_io_log. With no
               register file both readbacks were 0xFF and its detection walked
               off into its own heap. */
            x86_port_write(0x3D4, 0x0F, 1);
            x86_port_write(0x3D5, 0x66, 1);
            vga_regs_out[0] = x86_port_read(0x3D5, 1);        /* 0x66 */
            /* The mono pair must be SILENT while Misc Output bit 0 selects
               the colour addresses -- a card decodes one pair, not both, and
               that silence is what tells a probe which display it has. */
            x86_port_write(0x3B4, 0x0F, 1);
            vga_regs_out[1] = x86_port_read(0x3B5, 1);        /* 0xFF: silent */
            x86_port_write(0x3C4, 0x04, 1);
            x86_port_write(0x3C5, 0x06, 1);
            vga_regs_out[2] = x86_port_read(0x3C5, 1);        /* 0x06 */
            x86_port_write(0x3CE, 0x05, 1);
            x86_port_write(0x3CF, 0x40, 1);
            vga_regs_out[3] = x86_port_read(0x3CF, 1);        /* 0x40 */
            /* The attribute controller: ONE port, sequenced by a flip-flop
               that a read of 0x3DA resets to "index". Without that reset the
               two halves swap roles permanently. */
            (void)x86_port_read(0x3DA, 1);
            x86_port_write(0x3C0, 0x10, 1);                   /* index */
            x86_port_write(0x3C0, 0x41, 1);                   /* data  */
            (void)x86_port_read(0x3DA, 1);
            x86_port_write(0x3C0, 0x10, 1);
            vga_regs_out[4] = x86_port_read(0x3C1, 1);        /* 0x41 */
            /* And the index latch itself reads back, which is what a probe
               that writes only the index relies on. */
            vga_regs_out[5] = x86_port_read(0x3C4, 1);        /* 0x04 */
            /* Clear Misc Output bit 0 and the mono pair takes over. */
            x86_port_write(0x3C2, 0x66, 1);
            x86_port_write(0x3B4, 0x0F, 1);
            vga_regs_out[6] = x86_port_read(0x3B5, 1);        /* 0x66 now */
            vga_regs_out[7] = x86_port_read(0x3D5, 1);        /* same file */
            x86_port_write(0x3C2, 0x67, 1);                   /* colour again */
            vga_regs_out[8] = x86_port_read(0x3B5, 1);        /* silent again */
            /* PAST THE LAST REGISTER: Graphics 0Fh forgets the 20h an Ahead
               V5000 would hand back, and CRTC 33h is not 13h, the row pitch. */
            x86_port_write(0x3CE, 0x200F, 2);
            vga_regs_out[9] = x86_port_read(0x3CF, 1);        /* 0 */
            x86_port_write(0x3D4, 0x2813, 2);
            x86_port_write(0x3D4, 0x0A33, 2);
            x86_port_write(0x3D4, 0x13, 1);
            vga_regs_out[10] = x86_port_read(0x3D5, 1);       /* 0x28 */
            run_video_flag = 0;
        }
        if (run_video_flag == 10) {
            /* RETRO-GO's nine colours: hud_checks() in tests/test_video.py. */
            x86_video_hud_set(vga_hud_arg & 0xFFu, (int)(vga_hud_arg >> 8));
            run_video_flag = 0;
        }
        if (run_video_flag == 12) {          /* screen_off_checks(): index port, index, data port, data */
            if (vga_hud_arg >> 24 == 3u) {           /* read 3C0h, off, and what it read back */
                const uint32_t was = x86_port_read(0x3C0, 1);
                x86_port_write(0x3C0, 0, 1);
                (void)x86_port_read(0x3DA, 1);
                x86_port_write(0x3C0, was, 1);
                (void)x86_port_read(0x3DA, 1);
                run_video_flag = 0;
                continue;
            }
            if (vga_hud_arg >> 24 == 2u) {           /* INT 10h AX=10xxh, BX=0011h */
                cpu_state_dtcm.regs[0] = vga_hud_arg & 0xFFFFu;
                cpu_state_dtcm.regs[3] = 0x0011u;
                (void)x86_hle_dispatch(0x10);
                run_video_flag = 0;
                continue;
            }
            (void)x86_port_read(0x3DA, 1);           /* the flip-flop to the index */
            x86_port_write(vga_hud_arg >> 24 ? 0x3C4 : 0x3C0, vga_hud_arg & 0xFFu, 1);
            if (vga_hud_arg >> 24)
                x86_port_write(0x3C5, (vga_hud_arg >> 8) & 0xFFu, 1);
            else
                (void)x86_port_read(0x3DA, 1);       /* the flip-flop back to the index */
            run_video_flag = 0;
        }
        if (run_video_flag == 11) {
            /* A CGA mode set with the ports alone: by_hand_checks() in tests/test_video.py.
               vga_hud_arg: 0 3D8h and no more, 1 320x200, 2 text of 40 columns. */
            static const uint8_t t[2][10] = {
                { 0x38, 0x28, 0x2C, 0x0A, 0x7F, 0x06, 0x64, 0x70, 0x02, 0x01 },
                { 0x38, 0x28, 0x2D, 0x0A, 0x1F, 0x06, 0x19, 0x1C, 0x02, 0x07 },
            };
            for (unsigned i = 0; vga_hud_arg && i < 10; i++) {
                x86_port_write(0x3D4, i, 1);
                x86_port_write(0x3D5, t[vga_hud_arg - 1u][i], 1);
            }
            x86_port_write(0x3D8, vga_hud_arg == 2u ? 0x08 : 0x0A, 1);
            run_video_flag = 0;
        }
        if (run_video_flag == 7) {
            const uint32_t *c = x86_video_clut256();
            unsigned i;
            for (i = 0; i < 256; i++)
                vga_clut_out[i] = c ? c[i] : 0xDEADBEEFu;
            run_video_flag = 0;
        }
        if (run_video_flag == 3) {
            uint32_t t0 = DWT_CYCCNT;
            x86_video_render(cga_test_out, 320);
            video_blit_cycles = DWT_CYCCNT - t0;
            run_video_flag = 0;
        }

        if (run_benchmark_flag == 1) {
            // Setup benchmark state
            memset(&cpu_state_dtcm, 0, sizeof(cpu_state_dtcm));
            cpu_state_dtcm.sp_wrap = X86_SP_WRAP_16;
            for (int i = 0; i < 6; i++) {
                cpu_state_dtcm.segs[i].limit = 0xFFFFFFFF;
            }
            /* This benchmark's guest code is 32-bit flat. A zeroed struct
               leaves CS.D clear, which now really means a 16-bit code
               segment. */
            cpu_state_dtcm.segs[1].flags |= X86_DESC_D_FLAG;
            
            // Setup IDT at guest 0x1000
            uint16_t idt_base = 0x1000;
            cpu_state_dtcm.idtr_base = idt_base;
            cpu_state_dtcm.idtr_limit = 0x3FF;
            
            // Set EFLAGS.IF
            cpu_state_dtcm.eflags = 0x200; // IF enabled
            
            // Write IDT entry for INT 8 (PIT) -> ISR at 0x2000
            // cpu_exec.S uses 8-byte gate descriptors
            uint16_t isr_addr = 0x2000;
            uint32_t idt_entry_addr = idt_base + 8 * 8;
            test_ram[idt_entry_addr + 0] = isr_addr & 0xFF;
            test_ram[idt_entry_addr + 1] = (isr_addr >> 8) & 0xFF;
            test_ram[idt_entry_addr + 2] = 0x00;
            test_ram[idt_entry_addr + 3] = 0x00;
            test_ram[idt_entry_addr + 4] = 0x00;
            test_ram[idt_entry_addr + 5] = 0x00;
            test_ram[idt_entry_addr + 6] = 0x00;
            test_ram[idt_entry_addr + 7] = 0x00;
            
            // Write ISR: INC EBX (0x43), IRET (0xCF)
            test_ram[isr_addr + 0] = 0x43;
            test_ram[isr_addr + 1] = 0xCF;
            
            // Write execution loop at 0: 
            // 0: DEC EAX (0x48)
            // 1: JNZ rel8 (0x75 0xFD)
            // 3: HLT (0xF4)
            test_ram[0] = 0x48;
            test_ram[1] = 0x75;
            test_ram[2] = 0xFD;
            test_ram[3] = 0xF4;
            
            // The PIT is held off so the guest loop runs to its own HLT and the
            // instruction count is a real number. It used to be set to 20,
            // which exited after ~20 instructions -- while the Python side
            // divided by a hardcoded 1,000,000 and printed the result as MIPS.
            // (20 was necessary back when DEC/JNZ could not terminate, because
            // JNZ read a ZF that nothing ever set. The flag layer fixed that.)
            cpu_state_dtcm.pit_reload = 0xFFFFFFFF;
            cpu_state_dtcm.pit_counter = 0xFFFFFFFF;
            
            // Initialize EAX (iterations)
            cpu_state_dtcm.regs[0] = 500000; 
            // Initialize EBX (interrupt counter)
            cpu_state_dtcm.regs[3] = 0;
            // Initialize ESP (Stack Pointer) for INT 8 to push onto
            cpu_state_dtcm.regs[4] = 0x3000;
            
            uint32_t start_cycles = DWT_CYCCNT;
            x86_cpu_interp_asm();
            uint32_t end_cycles = DWT_CYCCNT;

            benchmark_cycles = end_cycles - start_cycles;
            // Report what actually executed rather than letting the host assume:
            // each loop iteration is DEC EAX + JNZ, plus the terminating HLT.
            benchmark_insns = 2u * (500000u - cpu_state_dtcm.regs[0]) + 1u;
            run_benchmark_flag = 0;
        }
        __asm__ volatile ("nop");
    }
}
