/*
 * Cold guest pages backed by memory-mapped NOR, with copy-on-write back to AXI.
 *
 * The problem this exists for: guest RAM is 640 KB of AXI SRAM and AXI is the
 * scarcest thing on this part (TOOLING.md: RAM_EMU headroom is measured in
 * single-digit kilobytes and running out is QUIET). Most of a DOS guest's
 * memory is never written after it settles -- the program image, its data
 * tables, the BIOS areas. Those pages do not need to be in SRAM at all.
 *
 * WHAT THIS FILE IS NOT. It does not talk to the flash. Programming NOR needs
 * the firmware's erase/program path, which is reachable only through the ABI,
 * and the ABI is src/main.c's business -- keeping it out of here is what lets
 * the whole mechanism be tested at tier 1 against a plain RAM buffer standing
 * in for "NOR", with no flash, no SD card and no firmware. It is also the seam
 * a real savestate system would attach to later: x86_nor_attach() takes bytes
 * that are already durable and says whether they may be trusted.
 *
 * ---- Why every NOR access traps, and why that is correct ------------------
 *
 * The fold check is `ADDS Rh, Rk, Rlin; BMI` -- bit 31 of the RESULT means
 * "not mapped". NOR is at 0x90000000, so bit 31 is SET and a NOR-backed page
 * traps on EVERY access, read or write. That is not a defect to engineer
 * around: the fast path is the hottest code in the project and the sentinel
 * encoding pays for itself on every one of the ~10 M guest instructions a
 * second that DO hit AXI. A cold page paying a slow path is the trade.
 *
 * The trap stubs in cpu_exec.S call in here. A READ is served straight out of
 * NOR -- XIP is normal memory to a load instruction. A WRITE cannot be, so it
 * takes a page from the COW pool, copies the NOR contents in, repoints the
 * fold entry and hands back the AXI address; the store that trapped then
 * completes against AXI and every later access to that page is on the fast
 * path again. That is minimal copy-on-write, and it is REQUIRED for
 * correctness rather than an optimisation.
 *
 * ---- Selection policy: there is none, deliberately ------------------------
 *
 * After the snapshot EVERY guest page points at NOR. Pages the guest writes
 * pull themselves back into AXI; pages it never writes stay in NOR forever at
 * no AXI cost. No sampler, no heuristic, no eviction ladder -- and as a side
 * effect the counters below MEASURE the thing that was previously guessed at:
 * what fraction of guest RAM is genuinely read-only once a title has settled.
 * Read-hot-but-never-written pages sit in NOR paying the slow path on every
 * read, which is a real cost and is exactly why it is counted rather than
 * assumed away.
 */
#include <stdint.h>
#include <string.h>

#include "cutils.h"
#include "x86_video_planar.h"
#include "x86_cpu.h"
#include "x86_pager.h"

#define PAGE_SIZE   4096u

/* ---- host-readable state and counters ---------------------------------- *
 *
 * All volatile and all global on purpose: probe.py reads them off a running
 * target, and they are the deliverable as much as the feature is. See
 * TOOLING.md for what each one answers.
 */
volatile uint32_t x86_nor_attached      = 0;  /* 1 = guest is running out of NOR */
volatile uint32_t x86_nor_base_addr     = 0;  /* XIP address of the snapshot    */
volatile uint32_t x86_nor_bytes         = 0;  /* bytes snapshotted              */
volatile uint32_t x86_nor_pages_total   = 0;  /* pages snapshotted              */
volatile uint32_t x86_nor_pages_nor     = 0;  /* still served out of NOR        */
volatile uint32_t x86_nor_pages_axi     = 0;  /* pulled back by COW             */
volatile uint32_t x86_nor_axi_free      = 0;  /* AXI bytes reclaimed, i.e. free */
volatile uint32_t x86_nor_reads         = 0;  /* slow-path READS                */
volatile uint32_t x86_nor_writes        = 0;  /* slow-path WRITES (COW hits)    */
volatile uint32_t x86_nor_cow_pulls     = 0;  /* pages copied NOR -> AXI        */
volatile uint32_t x86_nor_cow_failures  = 0;  /* COW pool empty: loud, not silent */
volatile uint32_t x86_nor_slow_cycles   = 0;  /* DWT cycles spent in here       */
volatile uint32_t x86_nor_unmapped      = 0;  /* traps that were a real fault   */
volatile uint32_t x86_nor_attach_err    = 0;  /* why the last attach was refused */
volatile uint32_t x86_nor_host_cow      = 0;  /* pull-backs forced by HOST writes */
volatile uint32_t x86_nor_heartbeats    = 0;  /* heartbeat ticks the attach made */

/*
 * The watchdog heartbeat, and why it is a HOOK rather than a wdog_refresh().
 *
 * x86_nor_attach()'s readback loop is 640 KB of memcmp against the XIP window:
 * 160 pages, and on silicon every byte of it is an OCTOSPI read rather than an
 * AXI one. It is also the ONE long stretch of the whole snapshot with no
 * incidental watchdog kick anywhere inside it -- the firmware's flash path
 * refreshes per 256-byte program page (gw_flash.c OSPI_Program, whose comment
 * names the ~472 ms WWDG window outright) and the SD driver refreshes in its
 * busy-waits, but a memcmp out of memory-mapped flash touches neither driver.
 * A loop that can outrun the window and cannot be interrupted is exactly what
 * a window watchdog exists to shoot.
 *
 * It is a function pointer because this file deliberately does not know the
 * firmware ABI (see the header comment): wdog_refresh() lives behind
 * gw_firmware_abi(), and calling it from here would drag the whole ABI into a
 * file whose entire testability argument is that it can be exercised at tier 1
 * with no flash, no SD card and no firmware. src/main.c installs it; a NULL
 * hook is the tier-1 case and is simply a no-op.
 *
 * The COUNTER is incremented whether or not a hook is installed, so a test can
 * assert the coverage without owning a watchdog to observe.
 */
void (*x86_nor_heartbeat)(void);

static void nor_heartbeat(void)
{
#if !X86_NOR_WDOG_NEGCTL
    x86_nor_heartbeats++;
    if (x86_nor_heartbeat)
        x86_nor_heartbeat();
#endif
}

/* The COW pool. It IS the block that used to be guest RAM: once every page is
 * in NOR that 640 KB is free, and the only useful thing to do with it is hand
 * it back one page at a time as writes demand. It cannot be returned to
 * ram_malloc() -- that allocator has no free() -- so "AXI reclaimed" is
 * measured as what is still unclaimed here, which is the honest number. */
static uint8_t  *pool_base;
static uint32_t  pool_bytes;
static uint8_t  *pool_free_head;    /* singly linked through the pages themselves */

static uint8_t  *nor_base;
static uint32_t  nor_len;
static uint32_t  nor_first_page;    /* fold index the snapshot starts at */

#define DWT_CYCCNT (*(volatile uint32_t *)0xE0001004)

static void pool_reset(uint8_t *base, uint32_t bytes)
{
    pool_base = base;
    pool_bytes = bytes & ~(PAGE_SIZE - 1u);
    pool_free_head = NULL;
    /* Build the list back to front so the first allocation is the lowest page,
       which keeps a dump of the pool readable. */
    for (uint32_t off = pool_bytes; off >= PAGE_SIZE; off -= PAGE_SIZE) {
        uint8_t *p = base + off - PAGE_SIZE;
        *(uint8_t **)p = pool_free_head;
        pool_free_head = p;
    }
    x86_nor_axi_free = pool_bytes;
}

static uint8_t *pool_take(void)
{
    uint8_t *p = pool_free_head;
    if (!p)
        return NULL;
    pool_free_head = *(uint8_t **)p;
    x86_nor_axi_free -= PAGE_SIZE;
    return p;
}

/*
 * Repoint one guest page, and the real-mode 1 MB aliases that shadow it.
 *
 * x86_mem_wrap_1mb() aliases the HMA onto the bottom of memory while the A20
 * gate is masked, so a COW that only fixed the primary entry would leave a
 * stale alias still pointing into NOR -- and a guest that reached the same
 * page through a wrapped address would read the PRE-write bytes. The alias is
 * only touched when it still holds exactly the value the wrap would have given
 * it, so an index that was independently mapped to something else is never
 * disturbed.
 *
 * The wrap is sixteen pages now, not the whole space above 1 MB, so there is
 * at most ONE alias per page and only for the lowest 64 KB of guest memory.
 */
static void fold_repoint(uint32_t idx, uint8_t *host, const uint8_t *was)
{
    guest_page_table_ptr[idx] = FOLD_K(host, idx); x86_code_invalidate();
    if (idx >= X86_HMA_PAGES || x86_io.a20_open)
        return;
    uint32_t i = X86_HMA_FIRST_PAGE + idx;
    if (i < FOLD_ENTRIES && guest_page_table_ptr[i] == FOLD_K(was, i))
        guest_page_table_ptr[i] = FOLD_K(host, i); x86_code_invalidate();
}

/*
 * Take the guest's memory over to NOR.
 *
 * `nor` must already hold a byte-exact copy of [ram, ram+bytes) -- this
 * function VERIFIES that before it moves anything, and refuses the whole
 * operation if the readback disagrees. That ordering is the point: the fold
 * table is not touched until the bytes are known good, so a failed or
 * half-finished flash write leaves the guest running unchanged out of AXI.
 * There is no state in which some pages moved and others did not.
 *
 * Returns 0 on success; on failure nothing has changed and x86_nor_attach_err
 * says which check refused it.
 */
int x86_nor_attach(void *nor, uint32_t nor_bytes, void *ram, uint32_t ram_bytes,
                   uint32_t first_page)
{
    uint8_t *n = (uint8_t *)nor;
    uint8_t *r = (uint8_t *)ram;

    x86_nor_attach_err = 0;

    if (x86_nor_attached)              { x86_nor_attach_err = 1; return -1; }
    if (!n || !r)                      { x86_nor_attach_err = 2; return -1; }
    if (!ram_bytes || (ram_bytes & (PAGE_SIZE - 1u)))
                                       { x86_nor_attach_err = 3; return -1; }
    if (nor_bytes < ram_bytes)         { x86_nor_attach_err = 4; return -1; }
    /* The trap stubs recover the page index from the trapping ADDRESS, which
       only works if the snapshot is page-aligned. flash_alloc places files on
       an erase block, so this holds -- but it is load-bearing, so check it. */
    if ((uint32_t)n & (PAGE_SIZE - 1u)) { x86_nor_attach_err = 5; return -1; }
    if (first_page + (ram_bytes >> FOLD_SHIFT) > FOLD_ENTRIES)
                                       { x86_nor_attach_err = 6; return -1; }
    /* Readback. Under gwemu this is exact; on silicon it is the only thing
       that distinguishes a good program from an OCTOSPI that came back in the
       wrong mode. Either way it costs one pass and buys the whole invariant. */
    uint32_t pages = ram_bytes / PAGE_SIZE;
    x86_nor_heartbeats = 0;
    for (uint32_t i = 0; i < pages; i++) {
        /* Once per page, so the longest un-kicked stretch in the whole attach
           is one 4 KB memcmp out of XIP rather than all 640 KB of them. */
        nor_heartbeat();
        uint32_t idx = first_page + i;
        uint32_t k = guest_page_table_ptr[idx];
        /* Compare against what the guest can actually SEE at this page, which
           is not `r + i*4096` once guest RAM is demand paged. A page with no
           mapping contributed nothing to the snapshot either, so it is skipped
           on both sides rather than compared against stale block contents. */
        if (k == FOLD_INVALID)
            continue;
        const uint8_t *host = (const uint8_t *)(uintptr_t)((idx << FOLD_SHIFT) + k);
        if (memcmp(n + i * PAGE_SIZE, host, PAGE_SIZE) != 0) {
            x86_nor_attach_err = 7;
            return -1;
        }
    }

    /* Only now. Every entry that currently points into the AXI block moves to
       the matching NOR page; anything else (VRAM, the open-bus filler, the
       BIOS id page) is left exactly as it was. */
    /*
     * Every entry that currently points ANYWHERE INSIDE the AXI block moves to
     * its matching NOR page.
     *
     * It used to test `guest_page_table_ptr[idx] == FOLD_K(r + i*4096, idx)`,
     * i.e. it assumed guest RAM was mapped 1:1. Demand paging broke that
     * assumption -- a page lives in whichever frame was free when it was first
     * touched -- and the old test would have matched almost nothing, quietly
     * leaving the guest on AXI while every counter said it had moved. The host
     * address is derived from the fold entry itself now, so the check is
     * "does this page live in the block we are replacing", which is the
     * question that was always meant.
     */
    for (uint32_t i = 0; i < pages; i++) {
        uint8_t *nor_page = n + i * PAGE_SIZE;
        uint32_t idx = first_page + i;
        uint32_t k = guest_page_table_ptr[idx];
        if (k == FOLD_INVALID)
            continue;               /* not resident: nothing to repoint */
        uint8_t *axi = (uint8_t *)(uintptr_t)((idx << FOLD_SHIFT) + k);
        if (axi < r || axi >= r + ram_bytes)
            continue;               /* not ours to move */
        fold_repoint(idx, nor_page, axi);
    }

    nor_base = n;
    nor_len  = ram_bytes;
    nor_first_page = first_page;
    pool_reset(r, ram_bytes);

    x86_nor_base_addr   = (uint32_t)n;
    x86_nor_bytes       = ram_bytes;
    x86_nor_pages_total = pages;
    x86_nor_pages_nor   = pages;
    x86_nor_pages_axi   = 0;
    x86_nor_attached    = 1;
    return 0;
}

/*
 * The trap stubs' two entry points.
 *
 * `bad` is the value the fold check produced, i.e. host_base + guest_linear.
 * For a NOR-backed page that IS the exact XIP address of the byte, and because
 * the snapshot is a linear image of guest RAM the page index falls straight
 * out of it -- no faulting address needs to be plumbed down from the site.
 * Anything outside the snapshot is a genuinely unmapped page and gets the old
 * behaviour: nor_ptr = 0, and the stub takes .mem_fault.
 *
 * Both are called with R0-R3/R12/LR already saved by the stub, so they are
 * ordinary AAPCS functions and may not touch R4-R11 -- which the compiler
 * guarantees.
 */
static inline uint32_t nor_offset(uint32_t bad)
{
    return (uint32_t)(bad - (uint32_t)nor_base);
}

/* The copy-on-write itself. `off` is an offset into the snapshot and has
   already been range-checked. Returns the host address of that byte in the
   fresh AXI page, or 0 if the pool is empty. */
static uint32_t nor_cow_locked(uint32_t off)
{
#if defined(X86_NOR_SNAP) && X86_NOR_SNAP == 0
    /* The core is built without the snapshot (Makefile.core): nothing ever
       attaches one, so no access can trap into NOR. The body's 144 bytes are
       RAM_UC the card path needed (sd_xfer, src/main.c). Tier 1 leaves the
       macro undefined and keeps the real thing. */
    (void)off;
    x86_nor_cow_failures++;
    return 0;
#else
    uint32_t pg = off >> FOLD_SHIFT;
    uint32_t idx = nor_first_page + pg;
    uint8_t *nor_page = nor_base + (pg << FOLD_SHIFT);

    uint8_t *axi = pool_take();
    if (!axi) {
        /* Structurally impossible -- the pool is exactly as large as the
         * snapshot, so it cannot empty before every page is back in AXI. It is
         * checked anyway, and it is LOUD: a silent NULL here would be a store
         * through address 0, which is ITCM, i.e. the interpreter overwriting
         * its own code. That exact shape has cost this project days. */
        x86_nor_cow_failures++;
        return 0;
    }
    memcpy(axi, nor_page, PAGE_SIZE);
    fold_repoint(idx, axi, nor_page);

    x86_nor_cow_pulls++;
    x86_nor_pages_nor--;
    x86_nor_pages_axi++;
    return (uint32_t)axi + (off & (PAGE_SIZE - 1u));
#endif
}

/*
 * Is this trap a fold MISS rather than a NOR access?
 *
 * `bad` is host_base + guest_linear. An unmapped page holds
 * FOLD_INVALID = 0x80000000, so a miss arrives as 0x80000000 + lin with lin
 * below 16 MB -- i.e. 0x80000000-0x80FFFFFF. NOR is at 0x90000000. The two are
 * separable by inspection, and the FAULTING LINEAR ADDRESS falls straight out
 * of a miss, which is what lets the pager be reached from ~181 trap sites
 * without plumbing a fault address down from any of them.
 */
static inline int is_fold_miss(uint32_t bad, uint32_t *lin)
{
    if ((bad & 0xFF000000u) != 0x80000000u)
        return 0;
    *lin = bad - 0x80000000u;
    return 1;
}

/*
 * THE TRAPS THEMSELVES ARE HOT (2026-12-27). This file is in the RAM_UC segment
 * (dos_core.ld), which has no cache, because the NOR snapshot is rare. But every
 * access to a page whose fold entry is negative ends here: a watched page, a
 * ROM, a stale 0Dh granule -- and, on the flat card, EVERY read and write of
 * the screen. A console sample of Pinball Illusions on the table had 4% of the
 * wall in these few instructions. dos_core.ld takes this section to RAM_EMU.
 */
#define NOR_HOT __attribute__((section(".text.nor_trap"), noinline))

/* A page with translated code in it (x86_jit.h) is resident with its fold entry
   invalid on purpose. Its accesses are answered here: x86_pager_fault() would
   count, age and charge time to every one of them. */
__attribute__((always_inline)) static inline int watched_hit(uint32_t bad, uint32_t wr)
{
    uint32_t lin;
    uint8_t *p;

    if (!is_fold_miss(bad, &lin))
        return 0;
#if X86_JIT
    if (!wr && (p = x86_jit_known(lin)) != 0) {
        cpu_state_ptr->nor_ptr = (uint32_t)(uintptr_t)p;
        return 1;
    }
#endif
    if (!(p = x86_pager_watched(lin, wr)))
        return 0;
#if X86_JIT
    /* Code is fetched from it again and again: next time without C
       (MEM_TRAP_R_CODE). Page 0 and an alias are answered without being in the
       translator's table, and stay out of it. */
    const uint32_t page = lin >> FOLD_SHIFT, i = page & (X86_JIT_WPAGES - 1u);
    if (x86_jit_wpage[i] == page) {
        x86_jit_wpg[i].tag = page;
        x86_jit_wpg[i].k = (uint32_t)(uintptr_t)p - lin;
    }
#endif
    cpu_state_ptr->nor_ptr = (uint32_t)(uintptr_t)p;
    return 1;
}

NOR_HOT void x86_nor_slow_r(uint32_t bad)
{
    uint32_t t0 = DWT_CYCCNT;
    uint32_t lin;

    if (watched_hit(bad, 0))            /* _x and _rb end here too */
        return;

    /* The VGA aperture's fold sentinel. The interpreter's own trap stubs
       recognise it inline and never get here; this is for the paths that
       reach the C helpers instead -- and it must exist, because otherwise a
       0xAxxxxxxx pointer would be read as a NOR offset and answered with
       nonsense. See X86_FOLD_VGA_K in x86_cpu.h. */
    if (X86_FOLD_IS_VGA(bad)) {
        cpu_state_ptr->nor_ptr = X86_FOLD_VGA_HOST(bad);
        cpu_state_ptr->vga_latch = cpu_state_ptr->nor_ptr;
        return;
    }

    if (is_fold_miss(bad, &lin)) {
        if ((x86_vga_readfix | x86_vga_ega_stale) && x86_vga_slow_access(lin, 0))
            return;
        cpu_state_ptr->nor_ptr = x86_pager_fault(lin, 0);
        if (!cpu_state_ptr->nor_ptr)
            x86_nor_unmapped++;
        return;
    }

    if (X86_FOLD_IS_ROM(bad)) {
        cpu_state_ptr->nor_ptr = x86_rom_slow(bad - X86_FOLD_ROM_K, 0);
        return;
    }

    if (!x86_nor_attached) {            /* a flash-tier page read in place */
        cpu_state_ptr->nor_ptr = x86_pager_direct_hit(bad, 0);
        if (!cpu_state_ptr->nor_ptr)
            x86_nor_unmapped++;
        return;
    }

    uint32_t off = nor_offset(bad);

    if (off >= nor_len) {
        x86_nor_unmapped++;
        cpu_state_ptr->nor_ptr = 0;
        return;
    }
    x86_nor_reads++;
    /* Nothing to do: XIP is memory. The load that trapped re-issues against
       the same address and reads the snapshot. */
    cpu_state_ptr->nor_ptr = bad;
    x86_nor_slow_cycles += DWT_CYCCNT - t0;
}

/* Code on a flash-tier page runs in place, out of the flash, and is brought into
   a frame after this many folds of it (docs/12 9m). 1: at its first fetch.
   0: it counts like a data read (x86_pg_direct_promote). From the probe. */
volatile uint32_t x86_pg_code_promote = 64;
#if X86_PG_PROF         /* who brings direct pages into frames: fetch, store (host = the rest) */
volatile uint32_t x86_pgd_xhit, x86_pgd_x, x86_pgd_w;
#endif

NOR_HOT void x86_nor_slow_x(uint32_t bad)
{
    uint32_t lin;
    if (!X86_FOLD_IS_VGA(bad) && !is_fold_miss(bad, &lin)
        && !X86_FOLD_IS_ROM(bad) && !x86_nor_attached) {
        cpu_state_ptr->nor_ptr = x86_pager_direct_hit(bad, (int)x86_pg_code_promote);
#if X86_PG_PROF
        x86_pgd_xhit++;
        if (cpu_state_ptr->nor_ptr != bad) x86_pgd_x++;
#endif
        if (!cpu_state_ptr->nor_ptr)
            x86_nor_unmapped++;
        return;
    }
    x86_nor_slow_r(bad);
}

/*
 * Pull one page back into AXI and return the host address of `bad` within it.
 * Returns 0 if `bad` is not a NOR-backed address at all.
 *
 * Shared by the interpreter's write trap and by the HOST side. The host side
 * matters more than it looks: every HLE service that writes into guest memory
 * -- the BDA tick, INT 21h filling a DTA, a disk read landing in a buffer --
 * goes through x86_guest_ptr(), which resolves the fold ITSELF and never
 * touches the trap stubs. Without this those stores would go straight at the
 * XIP window. Under gwemu that silently appears to work, because its OCTOSPI
 * model backs the region with ordinary memory; on silicon the store is dropped
 * or faults, and the guest would diverge with nothing anywhere saying why.
 * This is the exact class of bug the counters exist to expose, and it was
 * found by reading x86_nor_pages_axi = 1 after 25 s of a real title.
 */
uint32_t x86_nor_cow(uint32_t bad)
{
    uint32_t off = nor_offset(bad);

    if (!x86_nor_attached || off >= nor_len)
        return 0;
    x86_nor_host_cow++;
    return nor_cow_locked(off);
}

/* A READ-MODIFY-WRITE site's trap. The same as the write trap except on the
   video card, where the site READS first (flat card: see below) -- and for one
   case: a stale 0Dh shadow granule, where the site is about to READ through
   the pointer and so must get the latch record its inline stub would have
   made (x86_vga_slow_access, mode 2). */
NOR_HOT void x86_nor_slow_rmw(uint32_t bad)
{
    uint32_t lin;

    if ((x86_vga_readfix | x86_vga_ega_stale) && is_fold_miss(bad, &lin)) {
        if (x86_vga_ega_stale && x86_vga_slow_access(lin, 2))
            return;
        /* The flat card (2026-12-07). The site LOADS through this pointer
           before it stores, so it needs what a read gets: the window address
           with the plane bytes of Read Map Select put there for the
           instruction, and the latch. The write trap's plain aperture pointer
           made `or [di],al` read interleaved storage of other offsets --
           Pinball Dreams' ball lost its top and the dot-matrix sign its
           letters. The store still ends in VGA_ST, as x86_vga_slow_access's
           own header says. */
        if (x86_vga_readfix && x86_vga_slow_access(lin, 0))
            return;
    }
    x86_nor_trap_w(bad);
}

/* The BYTE forms of the read and read-modify-write traps (MEM_TRAP_R8,
   _RF8, _RMW8). On the flat card with the read fix armed one byte needs
   neither the eight-byte stage nor its put-back: a read is handed the plane
   byte's own cell, a read-modify-write borrows the one aperture byte under it
   (x86_vga_slow_access, modes 3 and 4). Everything else is the word form. */
NOR_HOT void x86_nor_trap_rb(uint32_t bad)
{
    uint32_t lin;

    if (x86_vga_readfix && is_fold_miss(bad, &lin) && x86_vga_slow_access(lin, 3))
        return;
    x86_nor_slow_r(bad);
}

NOR_HOT void x86_nor_trap_rmwb(uint32_t bad)
{
    uint32_t lin;

    if (x86_vga_readfix && is_fold_miss(bad, &lin) && x86_vga_slow_access(lin, 4))
        return;
    x86_nor_slow_rmw(bad);
}

NOR_HOT void x86_nor_trap_w(uint32_t bad)
{
    uint32_t t0 = DWT_CYCCNT;
    uint32_t lin;

    if (watched_hit(bad, 16))           /* and so do _rmw and _rmwb */
        return;                         /* no single store is longer than 16 */

    /* The aperture sentinel, as above -- but NO latch record: the adapter
       loads its read latches on a READ, and a store that overwrote the latch
       with its own destination would break the `mov al,[si] / mov [di],al`
       copy Mode Y is built on. */
    if (X86_FOLD_IS_VGA(bad)) {
        cpu_state_ptr->nor_ptr = X86_FOLD_VGA_HOST(bad);
        return;
    }

    if (is_fold_miss(bad, &lin)) {
        if ((x86_vga_readfix | x86_vga_ega_stale) && x86_vga_slow_access(lin, 1))
            return;
        cpu_state_ptr->nor_ptr = x86_pager_fault(lin, 1);
        if (!cpu_state_ptr->nor_ptr)
            x86_nor_unmapped++;
        return;
    }

    if (X86_FOLD_IS_ROM(bad)) {
        cpu_state_ptr->nor_ptr = x86_rom_slow(bad - X86_FOLD_ROM_K, 1);
        return;
    }

    if (!x86_nor_attached) {            /* a store to one: into a frame first */
        cpu_state_ptr->nor_ptr = x86_pager_direct_hit(bad, 1);
#if X86_PG_PROF
        x86_pgd_w++;
#endif
        if (!cpu_state_ptr->nor_ptr)
            x86_nor_unmapped++;
        return;
    }

    uint32_t off = nor_offset(bad);

    if (off >= nor_len) {
        x86_nor_unmapped++;
        cpu_state_ptr->nor_ptr = 0;
        return;
    }
    x86_nor_writes++;
    cpu_state_ptr->nor_ptr = nor_cow_locked(off);
    x86_nor_slow_cycles += DWT_CYCCNT - t0;
}
