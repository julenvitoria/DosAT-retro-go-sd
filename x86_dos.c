/*
 * DOS layer: memory arena, PSP, MZ loader and INT 21h.
 *
 * There is no DOS kernel in the guest. These services ARE DOS, so the things a
 * program can inspect have to be real rather than implied: the memory control
 * block chain is a genuine chain in guest memory, because programs walk it,
 * and the PSP is a real PSP because programs read their command tail and their
 * environment segment straight out of it.
 *
 * Anything not implemented records its function number and fails. A DOS call
 * that quietly returns success is indistinguishable from one that works until
 * the program acts on the result, and then the failure surfaces somewhere
 * unrelated -- the most expensive shape of bug this project has hit, three
 * times now.
 */
#include <stdint.h>
#include <string.h>

#include "cutils.h"
#include "x86_cpu.h"
#include "x86_pager.h"       /* X86_PG_SIZE -- the granule XMS moves split on */
#include "x86_modules.h"
#include "x86_ems.h"          /* x86_ems_present() -- gates the EMMXXXX0 open */
#include "x86_cd.h"           /* drive D: when a title has a CD image */
#include "x86_xms.h"          /* X86_XMS_ENTRY_OFF -- its RETF is the case map */
#include "lib/FatFs/ff.h"
#include "lib/FatFs/diskio.h"  /* 57h reads a directory entry's date */

/*
 * Perform INT 21h AH=4Bh, or refuse it as an unimplemented function.
 *
 * DEFAULT 1 here and 0 in Makefile.core: the mechanism is built and tested at
 * tier 1 on every run, and the SHIPPING core keeps the behaviour it had until
 * the memory cost of a mid-run program load is solved. dos_exec_child() below
 * carries the measurement that decided it.
 */
#ifndef X86_DOS_EXEC
#define X86_DOS_EXEC 1
#endif

#define SEG(x)          ((uint32_t)(x) << 4)
#define PARA(bytes)     (((bytes) + 15u) >> 4)

/* Guest low memory:
 *   0000  interrupt vector table
 *   0400  BIOS data area
 *   0500  DOS scratch
 *   0600  our 0F 0B stubs (x86_hle.c)
 *   0700  first memory control block -- the arena starts here
 *   9FFF  end of conventional memory
 */
#define ARENA_FIRST_MCB X86_DOS_ARENA_SEG
#define ARENA_END_SEG   0x9FFFu

#define MCB_MEMBER      0x4Du       /* 'M': another block follows */
#define MCB_LAST        0x5Au       /* 'Z': end of the chain      */

/*
 * owner == 0 is FREE, and that is not ambiguous -- it is provably unusable as
 * a real owner. An owner field holds a PSP SEGMENT, and a PSP is the first
 * paragraph of the DATA area of an allocated block, so it is always
 * `mcb_seg + 1` for some block in the chain. The chain starts at
 * ARENA_FIRST_MCB (0x0070) and every block sits at or above it, so the
 * smallest owner value any block can ever carry is 0x0071. Segment 0 is the
 * interrupt vector table; nothing is ever allocated there, and DOS itself uses
 * the same encoding for the same reason.
 *
 * What IS a real hazard is a CALLER passing 0 as the owner and meaning "I will
 * fill this in later" -- the program loader did exactly that, and the block
 * holding the running program stayed on the free list until the next AH=48h
 * handed it back out. mcb_alloc() now refuses to record 0: an allocation is by
 * definition not free, so owner 0 is normalised to MCB_OWNER_DOS at the single
 * point where it would otherwise enter the chain.
 */
#define MCB_FREE        0x0000u     /* owner value meaning "on the free list" */
#define MCB_OWNER_DOS   0x0008u     /* blocks DOS itself owns (env, loader)   */

uint32_t x86_dos_last_error;        /* host-visible: last failing function */

/* --------------------------------------------------------------------------
 * Memory control blocks.
 *
 * Each block is a 16-byte header in guest memory followed by the memory it
 * describes; the data starts one paragraph after the header. Walking is
 * therefore: next = this + 1 + size.
 */
typedef struct {
    uint8_t  type;
    uint16_t owner;
    uint16_t size;                  /* paragraphs, excluding the header */
} mcb_t;

/* Chain-walk cost, in header reads. Every one of these is an x86_guest_ptr()
   call, and this counter is the whole reason the arena's cost is a number
   rather than an opinion: the recon pass found the host PC sitting in
   mcb_read/x86_guest_ptr and the guest down to ~40 KIPS, and "it feels faster"
   is not a measurement. Host-visible; four bytes. */
uint32_t x86_mcb_reads;

static int mcb_read(uint16_t seg, mcb_t *m)
{
    x86_mcb_reads++;
    uint8_t *p = x86_guest_ptr(SEG(seg), 16);
    if (!p)
        return 0;
    m->type = p[0];
    m->owner = (uint16_t)(p[1] | (p[2] << 8));
    m->size = (uint16_t)(p[3] | (p[4] << 8));
    return m->type == MCB_MEMBER || m->type == MCB_LAST;
}

static void mcb_write(uint16_t seg, const mcb_t *m)
{
    uint8_t *p = x86_guest_ptr(SEG(seg), 16);
    if (!p)
        return;
    p[0] = m->type;
    p[1] = (uint8_t)m->owner;
    p[2] = (uint8_t)(m->owner >> 8);
    p[3] = (uint8_t)m->size;
    p[4] = (uint8_t)(m->size >> 8);
    /* Bytes 5-15 are left as they are, as DOS leaves them. A split puts the
       new header wherever the shrunk block now ends, and that can be on top of
       live data: Infogrames' sound driver (Alone in the Dark) shrinks its own
       block to ZERO paragraphs before going resident, so the header lands on
       its PSP -- and clearing these bytes wiped PSP:000Ah, the address its
       AH=31h returns through, and it returned to 0000:0000. */
}

void x86_dos_arena_init(void)
{
    mcb_t m;
    m.type = MCB_LAST;
    m.owner = MCB_FREE;
    m.size = (uint16_t)(ARENA_END_SEG - ARENA_FIRST_MCB - 1u);
    mcb_write(ARENA_FIRST_MCB, &m);
}

/* Cut the arena at `kb` KB: the free block ends there and a block DOS owns
   covers the rest, as a resident driver at the top of memory would. Called
   right after x86_dos_arena_init(), before anything is allocated. */
void x86_dos_arena_limit(unsigned kb)
{
    unsigned top = kb * 64u;                    /* the cut, as a segment */
    if (top >= ARENA_END_SEG || top <= ARENA_FIRST_MCB + 0x100u)
        return;
    mcb_t m;
    m.type = MCB_MEMBER;
    m.owner = MCB_FREE;
    m.size = (uint16_t)(top - ARENA_FIRST_MCB - 1u);
    mcb_write(ARENA_FIRST_MCB, &m);
    m.type = MCB_LAST;
    m.owner = MCB_OWNER_DOS;
    m.size = (uint16_t)(ARENA_END_SEG - top - 1u);
    mcb_write((uint16_t)top, &m);
}

/* Merge each run of adjacent free blocks into one. Done before every
   allocation so a program that frees in pieces can still allocate the whole
   again -- without it the arena fragments permanently. */
static void mcb_coalesce(void)
{
    uint16_t seg = ARENA_FIRST_MCB;
    mcb_t m, n;
    while (mcb_read(seg, &m)) {
        if (m.type == MCB_LAST)
            break;
        uint16_t next = (uint16_t)(seg + m.size + 1u);
        if (m.owner == MCB_FREE && mcb_read(next, &n) && n.owner == MCB_FREE) {
            m.size = (uint16_t)(m.size + n.size + 1u);
            m.type = n.type;
            mcb_write(seg, &m);
            continue;               /* try to absorb the one after that too */
        }
        seg = next;
    }
}

/* Split `m` (already read, sitting at `seg`) down to `paras` paragraphs,
   handing the remainder back as a free block. Writes `m`. The tail absorbs the
   block after it if that one is free too, so a shrink never leaves two
   adjacent free blocks behind -- which is what made a later grow fail for no
   reason. Local, so it costs two reads instead of a whole-chain coalesce. */
static void mcb_shrink_to(uint16_t seg, mcb_t *m, uint16_t paras)
{
    if (m->size <= paras + 1u)
        return;                     /* not worth a header; keep the slack */

    uint16_t tail = (uint16_t)(seg + paras + 1u);
    mcb_t t;
    t.type = m->type;
    t.owner = MCB_FREE;
    t.size = (uint16_t)(m->size - paras - 1u);

    if (t.type != MCB_LAST) {
        mcb_t n;
        uint16_t after = (uint16_t)(tail + t.size + 1u);
        if (mcb_read(after, &n) && n.owner == MCB_FREE) {
            t.size = (uint16_t)(t.size + n.size + 1u);
            t.type = n.type;
        }
    }
    mcb_write(tail, &t);

    m->type = MCB_MEMBER;
    m->size = paras;
    mcb_write(seg, m);
}

/* Allocate `paras` paragraphs. Returns the DATA segment, or 0 with *largest
   set to the biggest block available -- which is what INT 21h 48h must report
   so a program can retry with a size that fits.
 *
 * One pass. It used to be three -- mcb_coalesce(), then the fitting walk, then
 * mcb_largest_free() -- each an O(n) chain walk through x86_guest_ptr() per
 * node. With a fragmented arena that is where the emulator was spending
 * essentially all of its time (measured: host PC in mcb_alloc/mcb_read/
 * x86_guest_ptr, guest down to ~40 KIPS). Merging free neighbours as the walk
 * passes them, and tracking the largest while it goes, gets the same answers
 * for a third of the reads and no extra state.
 */
/* INT 21h AH=58h's allocation strategy, low two bits: 0 first fit, 1 best
   fit, 2 LAST fit. Only AH=48h honours it -- DOS's own allocations (EXEC, the
   environment) are first fit whatever a program set, and so are ours.
 *
 * Last fit is not cosmetic. Borland's RTM (Jazz Jackrabbit's DOS extender)
 * shrinks its block to the end of its resident part, sets strategy 2 and asks
 * for the DPMI host's private data -- expecting it from the TOP of memory,
 * because the paragraphs it just gave up still hold the module headers
 * (KERNEL, USER) it copies to extended memory moments later. First fit put
 * DPMI16BI's data right on top of them; the copy came out zeros, RTM patched
 * none of its far-function prologues, and the first one faulted on a
 * real-mode paragraph in DS (#GP 135Ch, "Unhandled exception"). */
static uint16_t dos_strategy;

static uint16_t mcb_alloc_fit(uint16_t paras, uint16_t owner, uint16_t *largest,
                              unsigned fit)
{
    uint16_t seg = ARENA_FIRST_MCB, best = 0, pick = 0, pick_size = 0;
    mcb_t m, n;
    while (mcb_read(seg, &m)) {
        while (m.owner == MCB_FREE && m.type != MCB_LAST &&
               mcb_read((uint16_t)(seg + m.size + 1u), &n) &&
               n.owner == MCB_FREE) {
            m.size = (uint16_t)(m.size + n.size + 1u);
            m.type = n.type;
            mcb_write(seg, &m);
        }
        if (m.owner == MCB_FREE) {
            if (m.size > best)
                best = m.size;
            if (m.size >= paras && (fit == 2u || !pick || m.size < pick_size)) {
                pick = seg;
                pick_size = m.size;
            }
        }
        if (m.type == MCB_LAST)
            break;
        seg = (uint16_t)(seg + m.size + 1u);
    }
    if (!pick || !mcb_read(pick, &m)) {
        if (largest)
            *largest = best;
        return 0;
    }
    if (fit == 2u && m.size > paras + 1u) {
        /* From the top: the free block keeps the bottom, a new header goes
           just under the allocated paragraphs and inherits the chain type. */
        uint16_t top = (uint16_t)(pick + m.size - paras);
        mcb_t t;
        t.type = m.type;
        t.owner = owner;
        t.size = paras;
        mcb_write(top, &t);
        m.type = MCB_MEMBER;
        m.size = (uint16_t)(m.size - paras - 1u);
        mcb_write(pick, &m);
        return (uint16_t)(top + 1u);
    }
    mcb_shrink_to(pick, &m, paras);
    m.owner = owner;
    mcb_write(pick, &m);
    return (uint16_t)(pick + 1u);
}

static uint16_t mcb_alloc(uint16_t paras, uint16_t owner, uint16_t *largest)
{
    if (owner == MCB_FREE)
        owner = MCB_OWNER_DOS;      /* an allocation is never free; see above */

    uint16_t seg = ARENA_FIRST_MCB, best = 0;
    mcb_t m, n;
    while (mcb_read(seg, &m)) {
        /* Absorb the whole run of free blocks that follows this free one. */
        while (m.owner == MCB_FREE && m.type != MCB_LAST &&
               mcb_read((uint16_t)(seg + m.size + 1u), &n) &&
               n.owner == MCB_FREE) {
            m.size = (uint16_t)(m.size + n.size + 1u);
            m.type = n.type;
            mcb_write(seg, &m);
        }
        if (m.owner == MCB_FREE) {
            if (m.size > best)
                best = m.size;
            if (m.size >= paras) {
                mcb_shrink_to(seg, &m, paras);
                m.owner = owner;
                mcb_write(seg, &m);
                return (uint16_t)(seg + 1u);
            }
        }
        if (m.type == MCB_LAST)
            break;
        seg = (uint16_t)(seg + m.size + 1u);
    }
    if (largest)
        *largest = best;
    return 0;
}

static int mcb_free(uint16_t data_seg)
{
    uint16_t seg = (uint16_t)(data_seg - 1u);
    mcb_t m;
    if (!mcb_read(seg, &m))
        return 0;
    m.owner = MCB_FREE;
    mcb_write(seg, &m);
    mcb_coalesce();
    return 1;
}

/* Grow or shrink in place. Growing only succeeds if the next block is free and
   big enough -- DOS does not move memory, and a program that assumed it did
   would already be broken on real hardware. */
static int mcb_resize(uint16_t data_seg, uint16_t paras, uint16_t *largest)
{
    uint16_t seg = (uint16_t)(data_seg - 1u);
    mcb_t m;
    if (!mcb_read(seg, &m))
        return 0;

    if (paras <= m.size) {
        mcb_shrink_to(seg, &m, paras);
        return 1;
    }

    /*
     * Grow. PROBE FIRST, COMMIT ONLY ON SUCCESS.
     *
     * This used to merge the next free block in and then recurse, and if the
     * result was still too small it returned 0 with the merge already written.
     * A failed AH=4Ah therefore ATE the free block it had just been told was
     * not enough -- while reporting failure. DOS/4GW probes for the largest
     * available block with BX=0xFFFF, gets "no", and asks again; each "no"
     * consumed more of the arena, so the loop never converged (measured on
     * STAR_WARS_DARKFORCES: 34,234 resizes, zero frees, arena marched to
     * segment 0x896A and the chain walk swamped the emulator).
     *
     * The walk below only READS. It also spans the entire run of adjacent free
     * blocks rather than just the first one, so a grow no longer fails merely
     * because the free space either side of a boundary had not been coalesced.
     */
    uint32_t avail = m.size;
    uint16_t last_type = m.type, next = (uint16_t)(seg + m.size + 1u);
    mcb_t n;
    while (last_type != MCB_LAST && mcb_read(next, &n) && n.owner == MCB_FREE) {
        avail += 1u + n.size;
        last_type = n.type;
        next = (uint16_t)(next + n.size + 1u);
    }

    if (avail < paras) {
        /* DOS reports the largest size this block CAN grow to. Nothing has
           been written: the chain is byte-identical to what we found. */
        if (largest)
            *largest = (uint16_t)(avail > 0xFFFFu ? 0xFFFFu : avail);
        return 0;
    }

    m.size = (uint16_t)avail;
    m.type = last_type;
    mcb_shrink_to(seg, &m, paras);
    mcb_write(seg, &m);
    return 1;
}

/* Test shims. The arena functions are static on purpose -- nothing outside
   INT 21h should allocate -- but the tier-1 harness has to drive them. */
uint16_t dos_test_alloc(uint16_t paras, uint16_t *largest)
{ return mcb_alloc(paras, 0x1234, largest); }
/* Deliberately reachable with owner 0: the point is to prove that a caller who
   asks for a block "to fill the owner in later" cannot leave it on the free
   list. Nothing but the test uses this. */
uint16_t dos_test_alloc_owner(uint16_t paras, uint16_t owner, uint16_t *largest)
{ return mcb_alloc(paras, owner, largest); }
uint16_t dos_test_owner_of(uint16_t data_seg)
{
    mcb_t m;
    if (!mcb_read((uint16_t)(data_seg - 1u), &m))
        return 0xFFFFu;
    return m.owner;
}
uint16_t dos_test_free(uint16_t seg)   { return (uint16_t)mcb_free(seg); }
uint16_t dos_test_resize(uint16_t seg, uint16_t paras, uint16_t *largest)
{ return (uint16_t)mcb_resize(seg, paras, largest); }

/* Walk the whole chain and report how many blocks it has, or 0 if it is
   malformed -- a chain that does not terminate is the failure mode that
   silently eats memory. */
uint16_t dos_test_walk(void)
{
    uint16_t seg = ARENA_FIRST_MCB, n = 0;
    mcb_t m;
    while (mcb_read(seg, &m)) {
        if (++n > 64)
            return 0;
        if (m.type == MCB_LAST)
            return n;
        seg = (uint16_t)(seg + m.size + 1u);
    }
    return 0;
}

/* --------------------------------------------------------------------------
 * Program Segment Prefix.
 */
uint8_t x86_dos_cur_drive;     /* INT 21h AH=19h: 0 = A:, 2 = C: */
static uint16_t psp_seg;
uint32_t dta_lin;                   /* disk transfer area, default PSP:0080 (x86_cd.c reads it) */

/*
 * Build a PSP.
 *
 * `parent` is the PSP segment of the program that started this one, and it is
 * not decoration: AH=4Ch finds the process to resume through PSP:0016, so a
 * child whose link is wrong resumes the wrong program and one with a zero link
 * resumes segment 0 -- the interrupt vector table. That is the exact shape of
 * the derail Dark Forces produced when its EXEC went unanswered. The root
 * program's parent is a stand-in shell PSP (dos_root_parent): under real DOS
 * only COMMAND.COM is its own parent.
 * (MS-DOS 2.11 PSP layout; references/dosbox-x src/dos/dos_execute.cpp,
 * DOS_Execute() -> DOS_PSP::SetParent, and src/dos/dos_programs.cpp.)
 *
 * `tail` is passed with an explicit LENGTH rather than as a C string: the tail
 * an EXEC caller supplies comes out of guest memory verbatim and DOS copies
 * the byte count it was given, not up to the first NUL.
 */
static void psp_build(uint16_t seg, uint16_t mem_top,
                      const char *tail, unsigned tail_len,
                      uint16_t parent, uint16_t env_seg,
                      const uint8_t *fcbs)
{
    /* Built in a local and copied granule-aware: a PSP is placed at an
       arbitrary PARAGRAPH, so 256 bytes from it straddles a 4 KB granule
       whenever the segment lands in the last 240 bytes of a page --
       x86_guest_ptr() refuses that span and the PSP was then never written at
       all, in silence. Same defect class as the DTA. */
    uint8_t p[256];
    memset(p, 0, 256);

    p[0] = 0xCD; p[1] = 0x20;                   /* INT 20h */
    p[2] = (uint8_t)mem_top;                    /* first segment past us */
    p[3] = (uint8_t)(mem_top >> 8);
    p[5] = 0x9A;                                /* far call to the dispatcher */
    p[0x0A] = 0x00; p[0x0B] = 0x00;             /* INT 22h terminate vector */
    p[0x16] = (uint8_t)parent;                  /* parent PSP -- see above */
    p[0x17] = (uint8_t)(parent >> 8);
    p[0x2C] = (uint8_t)env_seg;                 /* environment block */
    p[0x2D] = (uint8_t)(env_seg >> 8);
    p[0x50] = 0xCD; p[0x51] = 0x21; p[0x52] = 0xCB;  /* INT 21h / RETF */

    /* Job file table. Twenty entries, 0xFF = closed, with the five standard
       devices already open, plus the far pointer at 0x34 that a runtime reads
       to find it. Ours is not a real SFT index table -- handles are resolved by
       handle_get() -- but a program that inspects the table to count its free
       handles must not read 256 open files. */
    memset(p + 0x18, 0xFF, 20);
    p[0x18] = 0x01; p[0x19] = 0x01; p[0x1A] = 0x01;  /* stdin/out/err */
    p[0x1B] = 0x00; p[0x1C] = 0x00;                  /* AUX, PRN */
    p[0x32] = 20;   p[0x33] = 0;
    p[0x34] = 0x18; p[0x35] = 0x00;
    p[0x36] = (uint8_t)seg; p[0x37] = (uint8_t)(seg >> 8);

    /* The two parsed FCBs an EXEC caller hands us. Nothing here parses a
       command tail into an FCB, so with no caller-supplied pair they stay
       zeroed rather than being invented. */
    if (fcbs) {
        memcpy(p + 0x5C, fcbs, 16);
        memcpy(p + 0x6C, fcbs + 16, 16);
    }

    unsigned n = tail_len;
    if (n > 126) n = 126;
    p[0x80] = (uint8_t)n;
    if (n) memcpy(p + 0x81, tail, n);
    p[0x81 + n] = 0x0D;

    x86_guest_copy_in(SEG(seg), p, 256);

    psp_seg = seg;
    dta_lin = SEG(seg) + 0x80u;
}

uint16_t x86_dos_psp(void) { return psp_seg; }

/* --------------------------------------------------------------------------
 * File handles. DOS handles 0-4 are the standard devices; real files start at
 * 5 and index the table below.
 */
#define DOS_MAX_FILES 16
/* Not static: the CD drive's handles live in these slots too, and its glue
   (x86_cd.c) is module code that only a title with a disc pays for. */
FIL dos_files[DOS_MAX_FILES];
uint8_t dos_file_used[DOS_MAX_FILES];
static uint16_t dos_fcb_slots;          /* bit i: slot i was opened by an FCB call */
/* A slot is 1 for a FatFs file on the hard disk, 2 for a file on the CD
   (x86_cd.c), whose state then lives in the FIL's storage. */
#define DOS_SLOT_FAT 1u
#define DOS_SLOT_CD  2u


static int handle_alloc(void)
{
    for (int i = 0; i < DOS_MAX_FILES; i++)
        if (!dos_file_used[i]) {
            dos_file_used[i] = 1;
            dos_fcb_slots &= (uint16_t)~(1u << i);  /* a stale FCB stamp must not reach it */
            return i;
        }
    return -1;
}

/* SAVESTATES: every open guest file onto the card before the image is taken,
   so the .dsk on the SD and the FatFs state in the image agree. */
X86_UC_TEXT(x86_dos_ss_sync) void x86_dos_ss_sync(void)
{
    for (unsigned i = 0; i < DOS_MAX_FILES; i++)
        if (dos_file_used[i] == DOS_SLOT_FAT)
            (void)f_sync(&dos_files[i]);
    x86_vga_ega_ss_save();          /* the virtual card's table rides in the image */
}

static FIL *handle_get(uint16_t h)
{
    if (h < 5 || h - 5 >= DOS_MAX_FILES)
        return NULL;
    return dos_file_used[h - 5] == DOS_SLOT_FAT ? &dos_files[h - 5] : NULL;
}



/*
 * Character devices.
 *
 * DOS programs open devices by name -- a full-screen UI typically does
 * Rewrite() on 'CON' and then writes through AH=40h rather than AH=02h, and a
 * report writer opens 'PRN' or 'NUL' the same way. There is no directory entry
 * to find, so these can never come from FatFs; they get handles out of a
 * reserved range instead, which cannot collide with the FatFs slots at 5..20.
 *
 * The standard handles are the same devices under their inherited numbers:
 * 0/1/2 are CON, 3 (AUX) and 4 (PRN) are sinks. Reads and writes on handle 1
 * previously fell into handle_get(), which rejects anything below 5, so a
 * program printing through the handle API got an "invalid handle" error for
 * every line it wrote.
 */
enum { DOS_DEV_NONE = 0, DOS_DEV_CON, DOS_DEV_NUL, DOS_DEV_EMS };
#define DOS_DEV_HANDLE(d)  ((uint16_t)(0x00F0 + (d)))

/* The name of the last file the guest asked us to create or open, for
   diagnosis: an unhandled request is far easier to place with the path in
   hand than with the function number alone. */
char x86_dos_last_path[32];

static int dos_name_is_device(const char *p)
{
    /* Compare the stem only: "CON", "CON:", "A:\CON" are all the device. */
    const char *s = p;
    for (const char *q = p; *q; q++)
        if (*q == '\\' || *q == '/' || *q == ':')
            s = q + 1;

    char n[5];
    unsigned i = 0;
    while (i < 4 && s[i] && s[i] != ':' && s[i] != '.') {
        char c = s[i];
        n[i] = (c >= 'a' && c <= 'z') ? (char)(c - 32) : c;
        i++;
    }
    n[i] = 0;

    /* EMMXXXX0 -- the expanded-memory manager, and the ONE device name here
       that is eight characters rather than four, so it is compared against the
       whole stem before the truncated form below.

       It is a device only while EMS actually has backing. Answering the open
       with no expanded memory behind it is the exact failure x86_ems.h refuses:
       a title that gets a handle stops looking for another manager and then
       dies at its first INT 67h. With no backing the name falls through to
       FatFs, which cannot find it, and the guest gets CF=1/AX=2 -- "no such
       file", which is what "no driver" has always looked like here. */
    {
        char full[9];
        unsigned k = 0;
        while (k < 8 && s[k] && s[k] != ':' && s[k] != '.') {
            char c = s[k];
            full[k] = (c >= 'a' && c <= 'z') ? (char)(c - 32) : c;
            k++;
        }
        full[k] = 0;
        if (k == 8 && !strcmp(full, "EMMXXXX0"))
            return x86_mod_ems && x86_ems_present() ? DOS_DEV_EMS : DOS_DEV_NONE;
    }

    /* The WHOLE stem must be the device name. n holds at most four
       characters, so without this "COMSPR.DAX" read as COMS and matched
       COMx below: Pool of Radiance opened its sprite file as the NUL device,
       read 0 bytes forever and sat on "LOADING... PLEASE WAIT". COMMAND.COM
       and LPTEST.* were the same trap. And COMx/LPTx take a digit only. */
    if (s[i] && s[i] != ':' && s[i] != '.')
        return DOS_DEV_NONE;
    if (!strcmp(n, "CON"))
        return DOS_DEV_CON;
    if (!strcmp(n, "NUL") || !strcmp(n, "PRN") || !strcmp(n, "AUX") ||
        (i == 4 && n[3] >= '1' && n[3] <= '9' &&
         (!strncmp(n, "LPT", 3) || !strncmp(n, "COM", 3))))
        return DOS_DEV_NUL;
    return DOS_DEV_NONE;
}

static int dos_handle_device(uint16_t h)
{
    if (h <= 2)
        return DOS_DEV_CON;                     /* stdin/stdout/stderr */
    if (h == 3 || h == 4)
        return DOS_DEV_NUL;                     /* AUX, PRN */
    if (h == DOS_DEV_HANDLE(DOS_DEV_CON))
        return DOS_DEV_CON;
    if (h == DOS_DEV_HANDLE(DOS_DEV_NUL))
        return DOS_DEV_NUL;
    if (h == DOS_DEV_HANDLE(DOS_DEV_EMS))
        return DOS_DEV_EMS;        /* opened only to be closed; see above */
    return DOS_DEV_NONE;
}

/* Pull a NUL-terminated guest string out, one page at a time. */
static void guest_str(uint32_t lin, char *out, unsigned max)
{
    unsigned i = 0;
    while (i < max - 1) {
        uint8_t *p = x86_guest_ptr(lin + i, 1);
        if (!p || *p == 0)
            break;
        out[i++] = (char)*p;
    }
    out[i] = 0;
}

/*
 * A DOS path is not a FatFs path.
 *
 * FatFs is built FF_STR_VOLUME_ID=0, so the only drive prefix it understands is
 * a DIGIT ("0:"). A guest naming its own file the way DOS programs habitually
 * do -- "A:DATABASE.INI", "C:\TB\DATABASE.INI" -- hands it a LETTER, which
 * f_open rejects outright with FR_INVALID_DRIVE. We have exactly one volume
 * (the mounted .dsk), so every drive letter means the same disk: strip it.
 *
 * FF_FS_RPATH is 0 too, so FatFs has no current directory of its own. That is
 * fine for a single-floppy title whose files all sit in the root, and WRONG for
 * a title AUTOEXEC.BAT reaches with `CD \DF`: every relative name it then opens
 * ("DARK.GOB") has to resolve against that directory, and with no CWD anywhere
 * in the stack it resolved against the root and missed. So the current
 * directory is kept HERE, as a plain prefix string, and applied to exactly the
 * paths DOS applies it to -- the relative ones. "\DF\TEXT.MSG" and "C:\FOO"
 * still mean the root, as they do under DOS.
 *
 * "C:FOO" is DRIVE-RELATIVE, not absolute: DOS resolves it against that
 * drive's current directory. We have one volume and one CWD, so it gets the
 * prefix too. (The reverted version of this change read "C:FOO" as rooted;
 * that is the wrong reading and it is the one a title in a subdirectory would
 * trip over.)
 */
static char dos_cwd[48];                        /* "" = root; no trailing '/' */

void x86_dos_set_cwd(const char *dir)
{
    unsigned i = 0;
    if (dir) {
        while (*dir == '\\' || *dir == '/')
            dir++;
        while (dir[i] && i < sizeof(dos_cwd) - 1) {
            dos_cwd[i] = (dir[i] == '\\') ? '/' : dir[i];
            i++;
        }
        while (i && dos_cwd[i - 1] == '/')
            i--;
    }
    dos_cwd[i] = 0;
}

const char *x86_dos_get_cwd(void) { return dos_cwd; }

/* Fold "." and ".." components of a '/'-separated path in place. FatFs is
   built without relative-path support, so it sees "./X" as a file named "."
   and fails: Jazz Jackrabbit opens ".\SOUNDCRD.INF" and ".\MDRV000D.MUS",
   found neither, and asked for SETUP on every start. ".." above the root
   stays at the root, as DOS does. */
static void dos_path_fold(char *p)
{
    unsigned n = 0;
    for (const char *q = p; *q; ) {
        const char *e = q;
        while (*e && *e != '/')
            e++;
        unsigned len = (unsigned)(e - q);
        if (len == 2 && q[0] == '.' && q[1] == '.') {
            while (n && p[n - 1] != '/')
                n--;
            if (n)
                n--;                            /* the separator before it */
        } else if (len && !(len == 1 && q[0] == '.')) {
            if (n)
                p[n++] = '/';
            memmove(p + n, q, len);             /* n <= q - p: never ahead */
            n += len;
        }
        q = *e ? e + 1 : e;
    }
    p[n] = 0;
}

static void dos_path_from_guest(uint32_t lin, char *out, unsigned max)
{
    char raw[64];
    guest_str(lin, raw, sizeof(raw));

    const char *s = raw;
    if (s[0] && s[1] == ':')                    /* drop any "X:" */
        s += 2;
    int absolute = (*s == '\\' || *s == '/');
    while (*s == '\\' || *s == '/')             /* and any leading separator */
        s++;

    unsigned i = 0;
    if (!absolute && dos_cwd[0]) {
        while (dos_cwd[i] && i < max - 2) {
            out[i] = dos_cwd[i];
            i++;
        }
        if (i < max - 1)
            out[i++] = '/';
    }
    unsigned j = 0, nlen = 0, elen = 0, in_ext = 0;
    while (s[j] && i < max - 1) {
        char c = (s[j] == '\\') ? '/' : s[j];
        j++;
        /* "C:\DARK\\LFD": DOS treats a run of separators as one, FatFs
           does not and fails the lookup (Dark Forces builds its LFD path by
           appending "\LFD" to a directory that already ends in '\'). */
        if (c == '/') {
            if (i && out[i - 1] == '/')
                continue;
            nlen = elen = in_ext = 0;
        } else if (c == '.') {
            if (nlen && !in_ext) {              /* "." and ".." pass whole */
                in_ext = 1;
                elen = 0;
            }
        } else if (in_ext ? elen++ >= 3u : nlen++ >= 8u) {
            /* DOS keeps 8+3 and drops the rest of each field: Grand Prix
               Circuit opens "Brazilian.PES" and its file is BRAZILIA.PES. */
            continue;
        }
        out[i++] = c;
    }
    out[i] = 0;
    dos_path_fold(out);
}

/* --------------------------------------------------------------------------
 * Directory search (AH=4Eh / 4Fh).
 *
 * FatFs is built FF_USE_FIND=0, so the pattern matching is ours. That is not a
 * loss: DOS wildcard rules are not FatFs's. A DOS name is a fixed 8+3 field,
 * '?' matches one padding-included position and '*' fills the REST OF THAT
 * FIELD -- so "*.INI" matches "DATABASE.INI" and "*" alone matches everything,
 * which is what a program enumerating a floppy actually sends.
 */
static char dos_up(char c) { return (c >= 'a' && c <= 'z') ? (char)(c - 32) : c; }

/* Expand "NAME.EXT" into the 11-character padded field DOS compares in. */
void dos_83_field(const char *s, char out[11])
{
    unsigned i = 0;
    memset(out, ' ', 11);
    for (; *s && *s != '.' && i < 8; s++, i++)
        out[i] = dos_up(*s);
    while (*s && *s != '.')
        s++;
    if (*s == '.') {
        s++;
        for (i = 0; *s && i < 3; s++, i++)
            out[8 + i] = dos_up(*s);
    }
}

/* Same, but '*' fills the remainder of its own field with '?'. */
void dos_83_pattern(const char *s, char out[11])
{
    unsigned i = 0;
    memset(out, ' ', 11);
    for (; *s && *s != '.' && i < 8; s++) {
        if (*s == '*') { while (i < 8) out[i++] = '?'; break; }
        out[i++] = dos_up(*s);
    }
    while (*s && *s != '.')
        s++;
    if (*s == '.') {
        s++;
        for (i = 0; *s && i < 3; s++) {
            if (*s == '*') { while (i < 3) out[8 + i++] = '?'; break; }
            out[8 + i++] = dos_up(*s);
        }
    }
}

int dos_83_match(const char pat[11], const char name[11])
{
    for (unsigned i = 0; i < 11; i++)
        if (pat[i] != '?' && pat[i] != name[i])
            return 0;
    return 1;
}

/* One live search. DOS keeps its state in the first 21 bytes of the DTA; we
   keep ours here and stamp a serial into the DTA so a FindNext against a stale
   or foreign DTA fails cleanly instead of walking someone else's directory. */
static DIR dos_find_dir;
static char dos_find_pat[11];
static uint8_t dos_find_attr;
static uint8_t dos_find_open;
static uint8_t dos_find_serial;
/* 0: a 4Eh/4Fh search. Otherwise an FCB one (AH=11h/12h), and how its DTA
   record starts: 1 for a normal FCB (drive byte), 8 for an extended one (the
   7-byte FF header, then the drive byte). */
static uint8_t dos_find_fcb;
#define DOS_FIND_MAGIC 0xF1

/* Fill the DTA's result half from a directory entry, and return 1. */
/*
 * The 8.3 name of a directory entry.
 *
 * With LFN enabled FatFs puts the short name in `altname` and leaves it EMPTY
 * when the long and short names are the same, so the fallback to `fname` is
 * required either way. With LFN disabled (which is how this FatFs is built --
 * it mounts FAT12 floppies, see lib/FatFs/ffconf.h) there is no `altname`
 * member at all and `fname` IS the 8.3 name. DOS only ever sees 8.3, so both
 * builds must land on the same string.
 */
#if FF_USE_LFN
#define DOS_SHORT_NAME(f)  ((f)->altname[0] ? (f)->altname : (f)->fname)
#else
#define DOS_SHORT_NAME(f)  ((f)->fname)
#endif

/*
 * The DTA is guest memory at an address the GUEST chose, so it can sit
 * anywhere -- including within 43 bytes of the end of a 4 KB granule.
 * `x86_guest_ptr()` refuses a span that crosses one and returns NULL, and
 * this function used to ask it for all 43 bytes at once and treat the refusal
 * as "no match". The caller cannot tell that from "the directory ended", so
 * the guest was told the disk was EMPTY. WOLF3D sets its DTA to DS:0xFFBA and
 * its findfirst("*.WL1") returned AX=0x12 with all eight data files present.
 *
 * `x86_guest_copy_in()` walks granules, so it is the only correct way to put a
 * multi-byte record into guest memory at an address we did not pick.
 *
 * The two writes are separate because bytes 2..0x14 are DOS's own search
 * state, which the caller may not clobber; only our magic/serial at 0..1 and
 * the result record at 0x15..0x2A belong to us.
 */
static int dos_find_report(const FILINFO *fno)
{
    if (dos_find_fcb) {
        /* FCB search: the DTA gets an unopened FCB for the match -- the
           drive byte and then the 32-byte directory entry as it sits on
           disk, behind the extended header if the caller used one. */
        uint8_t out[8 + 32];
        unsigned o = 0;
        if (dos_find_fcb == 8) {
            out[0] = 0xFF;
            memset(out + 1, 0, 5);
            out[6] = fno->fattrib;
            o = 7;
        }
        out[o++] = (uint8_t)(x86_dos_cur_drive + 1u);
        dos_83_field(DOS_SHORT_NAME(fno), (char *)out + o);
        out[o + 11] = fno->fattrib;
        memset(out + o + 12, 0, 10);
        out[o + 22] = (uint8_t)fno->ftime; out[o + 23] = (uint8_t)(fno->ftime >> 8);
        out[o + 24] = (uint8_t)fno->fdate; out[o + 25] = (uint8_t)(fno->fdate >> 8);
        out[o + 26] = out[o + 27] = 0;          /* first cluster: not ours */
        out[o + 28] = (uint8_t)fno->fsize;       out[o + 29] = (uint8_t)(fno->fsize >> 8);
        out[o + 30] = (uint8_t)(fno->fsize >> 16); out[o + 31] = (uint8_t)(fno->fsize >> 24);
        return x86_guest_copy_in(dta_lin, out, o + 32) == o + 32;
    }
    uint8_t hdr[2] = { DOS_FIND_MAGIC, dos_find_serial };
    uint8_t rec[22];

    rec[0x00] = fno->fattrib;
    rec[0x01] = (uint8_t)fno->ftime;       rec[0x02] = (uint8_t)(fno->ftime >> 8);
    rec[0x03] = (uint8_t)fno->fdate;       rec[0x04] = (uint8_t)(fno->fdate >> 8);
    rec[0x05] = (uint8_t)fno->fsize;       rec[0x06] = (uint8_t)(fno->fsize >> 8);
    rec[0x07] = (uint8_t)(fno->fsize >> 16);
    rec[0x08] = (uint8_t)(fno->fsize >> 24);

    memset(rec + 0x09, 0, 13);
    const char *n = DOS_SHORT_NAME(fno);
    for (unsigned i = 0; n[i] && i < 12; i++)
        rec[0x09 + i] = (uint8_t)dos_up(n[i]);

    if (x86_guest_copy_in(dta_lin, hdr, sizeof(hdr)) != sizeof(hdr))
        return 0;
    if (x86_guest_copy_in(dta_lin + 0x15, rec, sizeof(rec)) != sizeof(rec))
        return 0;
    return 1;
}

/* Walk until an entry matches, or the directory ends. */
static int dos_find_step(void)
{
    FILINFO fno;
    for (;;) {
        if (f_readdir(&dos_find_dir, &fno) != FR_OK || fno.fname[0] == 0)
            return 0;
        /* A DOS search returns normal files always, and hidden/system/dir
           entries only if the caller asked for them in CX. */
        uint8_t extra = (uint8_t)(fno.fattrib & (AM_HID | AM_SYS | AM_DIR));
        if (extra & ~dos_find_attr)
            continue;
        char field[11];
        const char *n = DOS_SHORT_NAME(&fno);
        dos_83_field(n, field);
        if (dos_83_match(dos_find_pat, field))
            return dos_find_report(&fno);
    }
}

/* --------------------------------------------------------------------------
 * MZ loader.
 */
typedef struct {
    uint16_t sig, last_page, pages, relocs, hdr_paras, minalloc, maxalloc;
    uint16_t ss, sp, checksum, ip, cs, reloc_off, overlay;
} mz_header_t;

/* What a load produced: where the program went and how it must be entered.
   The loader does NOT touch the CPU -- the first program and an EXEC'd child
   need the same bytes in memory and completely different transfers into them,
   and a loader that also drove the CPU is what would have had to be written
   twice. */
typedef struct {
    uint16_t psp, load_seg, mem_top;
    uint16_t cs, ip, ss, sp;
} dos_prog_t;

/*
 * An MZ file opened and MEASURED, but not yet placed.
 *
 * THE SPLIT EXISTS BECAUSE THERE MUST BE ONLY ONE LOADER. AH=4Bh AL=00h and
 * AL=03h need the identical header parse and the identical image copy, and
 * differ entirely in the step BETWEEN them: AL=00h must allocate a block
 * before it can know where the image goes, while AL=03h (overlay) is TOLD
 * where by its caller and allocates nothing whatsoever. Cutting the loader at
 * exactly that seam lets both share the parts that are the same instead of
 * growing a second copy that drifts.
 */
typedef struct {
    FIL      f;
    mz_header_t h;
    uint32_t hdr_bytes;
    uint32_t image;             /* bytes of image AFTER the header */
} mz_open_t;

/*
 * Open an MZ .EXE and compute its header and image sizes. The file is left
 * OPEN on success -- mz_place() closes it, and every failure path here closes
 * it before returning.
 *
 * A file without the MZ signature is refused here with error 0x0B, and
 * dos_load_mz() then hands it to dos_load_com(): that is how real DOS tells
 * the two apart -- by the signature, never by the extension.
 */
static int mz_open(const char *path, mz_open_t *m)
{
    if (f_open(&m->f, path, FA_READ) != FR_OK) {
        x86_dos_last_error = 0x02;          /* file not found */
        return -1;
    }

    UINT got = 0;
    if (f_read(&m->f, &m->h, sizeof(m->h), &got) != FR_OK
        || got != sizeof(m->h)) {
        f_close(&m->f);
        x86_dos_last_error = 0x1E;
        return -1;
    }
    if (m->h.sig != 0x5A4D && m->h.sig != 0x4D5A) {
        f_close(&m->f);
        x86_dos_last_error = 0x0B;          /* invalid format */
        return -1;
    }

    m->hdr_bytes = (uint32_t)m->h.hdr_paras * 16u;
    m->image = (uint32_t)m->h.pages * 512u;
    if (m->h.last_page)
        m->image = m->image - 512u + m->h.last_page;
    if (m->image < m->hdr_bytes) {
        f_close(&m->f);
        x86_dos_last_error = 0x0B;
        return -1;
    }
    m->image -= m->hdr_bytes;
    return 0;
}

/*
 * Copy the image to load_seg:0000 and apply relocations, then close the file.
 *
 * THE TWO SEGMENTS ARE NOT THE SAME THING, and that is the whole content of
 * AL=03h. `load_seg` says where the bytes go. `reloc_factor` is the value
 * ADDED to every word the relocation table names. For a normal load they are
 * equal and the distinction is invisible; for an overlay the caller supplies
 * each independently, which is why the parameter block has two words.
 *
 * WHICH SEGMENT BIASES THE ADDRESS OF A RELOCATION ITEM -- the references
 * DISAGREE, and this follows real MS-DOS:
 *
 *   references/MS-DOS/v4.0/src/DOS/EXEC.ASM:515-527 loads SI = exec_rel_fac and
 *   uses it BOTH to reach the item (`MOV AX,DS / ADD AX,SI / MOV DS,AX`) and as
 *   the addend (`ADD [BX],SI`). v2.0/source/EXEC.ASM:632-641 is the same code.
 *   references/dosbox-x/src/dos/dos_execute.cpp:509-517 instead reaches the
 *   item through `RealSeg(relocpt)+loadseg` while adding `relocate`.
 *
 * Real MS-DOS is the authority on what a DOS program was linked against, so
 * the factor biases both. The two only differ when a caller passes a load
 * segment and a relocation factor that are not equal -- and a caller that does
 * that is asking for the image to be fixed up as though it lived at the
 * factor, which is precisely MS-DOS's reading.
 */
/* Relocations that straddle a granule, applied through the copy helpers. */
X86_UC_BSS(reloc_straddles) volatile uint32_t x86_dos_reloc_straddles;

/* A fixup word that STRADDLES a 4 KB granule (offset 0xFFF): its two bytes
   live in two unrelated frames, and x86_guest_ptr() refuses a spanning
   request -- which used to skip the fixup SILENTLY, so one relocation in 4,096
   was never applied. Dune II's SETUP has its `CALL FAR` to the sscanf code
   with the segment word at linear 0x9FFF: it called the UNRELOCATED segment
   and ran its data as code (exit 0F 3C). Byte by byte through the copy
   helpers, which split at the seam. Out of line: one fixup in 4,096. */
static __attribute__((noinline)) void mz_reloc_straddle(uint32_t lin, uint16_t reloc_factor)
{
    uint8_t b[2];
    if (x86_guest_copy_out(b, lin, 2) != 2)
        return;
    uint16_t v = (uint16_t)((b[0] | (b[1] << 8)) + reloc_factor);
    b[0] = (uint8_t)v;
    b[1] = (uint8_t)(v >> 8);
    x86_guest_copy_in(lin, b, 2);
    x86_dos_reloc_straddles++;
}

static int mz_place(mz_open_t *m, uint16_t load_seg, uint16_t reloc_factor)
{
    /* Copy the image in, a page at a time so it can cross granules.
     *
     * A SHORT COPY IS RECORDED, NOT SWALLOWED. x86_guest_copy_in() stops at
     * the first page the pager cannot resolve and returns how far it got, so
     * an image bigger than the memory available lands PARTIALLY and this loop
     * used to just stop -- leaving the tail of the program as whatever those
     * pages already held, with a success returned to the caller. The guest
     * then dies much later and somewhere else, executing 0xFF. That is the
     * single hardest failure in this file to diagnose from the outside, and
     * x86_dos_load_short is the number that names it. */
    f_lseek(&m->f, m->hdr_bytes);
    uint32_t done = 0;
    while (done < m->image) {
        uint8_t buf[512];
        UINT n = 0;
        UINT want = (m->image - done > sizeof(buf)) ? sizeof(buf)
                                                    : (UINT)(m->image - done);
        if (f_read(&m->f, buf, want, &n) != FR_OK || n == 0)
            break;
        if (x86_guest_copy_in(SEG(load_seg) + done, buf, n) != n)
            break;
        done += n;
    }
    /* Both describe the LAST load and are therefore assigned unconditionally:
       leaving _short at its previous value on a successful load would report a
       stale shortfall against an image that is completely resident, which is
       worse than not counting at all. _shorts is the cumulative one. */
    x86_dos_load_bytes = done;
    x86_dos_load_short = m->image - done;
    if (done < m->image)
        x86_dos_load_shorts++;

    /* Relocations: each entry names a word holding a segment, which has to be
       biased by the relocation factor. */
    if (m->h.relocs) {
        f_lseek(&m->f, m->h.reloc_off);
        for (unsigned i = 0; i < m->h.relocs; i++) {
            uint16_t ro[2];
            UINT n = 0;
            if (f_read(&m->f, ro, 4, &n) != FR_OK || n != 4)
                break;
            uint32_t lin = SEG((uint16_t)(reloc_factor + ro[1])) + ro[0];
            if ((lin & (X86_PG_SIZE - 1u)) != X86_PG_SIZE - 1u) {
                uint16_t *w = (uint16_t *)x86_guest_ptr(lin, 2);
                if (w)
                    *w = (uint16_t)(*w + reloc_factor);
                continue;
            }
            mz_reloc_straddle(lin, reloc_factor);
        }
    }
    f_close(&m->f);
    return 0;
}

/*
 * Load a .COM image and build its PSP -- the other half of what EXEC loads.
 *
 * A .COM is a raw memory image with no header: DOS gives it ONE block (the
 * largest free one, as for an MZ asking maxalloc 0xFFFF), copies the file to
 * PSP:0100, points CS, DS, ES and SS all at the PSP, sets IP to 0100 and SP to
 * the top of the segment (or of the block, when the block is smaller than
 * 64 KB), and pushes a zero word so that a final RET lands on PSP:0000, the
 * INT 20h every PSP starts with. The file may be at most 0xFF00 bytes.
 *
 * Reached from dos_load_mz() when the file has no MZ signature, so the root
 * launch and AH=4Bh share it. Rick Dangerous (RICK.COM) is a title that needs
 * it; before this, every .COM failed with 0x0B and the root fell back to the
 * demo.
 */
static int dos_load_com(const char *path, const char *tail, unsigned tail_len,
                        uint16_t parent, uint16_t env_seg, const uint8_t *fcbs,
                        dos_prog_t *out)
{
    FIL f;
    if (f_open(&f, path, FA_READ) != FR_OK) {
        x86_dos_last_error = 0x02;          /* file not found */
        return -1;
    }
    {
        /* mz_open() also answers 0x0B for an MZ whose header does not add up;
           that is a broken .EXE, not a .COM, and must stay refused. */
        uint8_t sig[2] = {0, 0};
        UINT got = 0;
        f_read(&f, sig, 2, &got);
        if (got == 2 && ((sig[0] == 'M' && sig[1] == 'Z') || (sig[0] == 'Z' && sig[1] == 'M'))) {
            f_close(&f);
            x86_dos_last_error = 0x0B;
            return -1;
        }
        f_lseek(&f, 0);
    }
    uint32_t size = (uint32_t)f_size(&f);
    if (size > 0xFF00u) {
        f_close(&f);
        x86_dos_last_error = 0x0B;          /* too big for one segment */
        return -1;
    }

    /* PSP + image + a minimal stack. Everything there is, if it can be had. */
    uint16_t need = (uint16_t)(PARA(256) + PARA(size) + PARA(256));
    uint16_t largest = 0, granted = 0xFFFF;
    uint16_t block = mcb_alloc(0xFFFF, MCB_OWNER_DOS, &largest);
    if (!block && largest >= need) {
        block = mcb_alloc(largest, MCB_OWNER_DOS, &largest);
        granted = largest;
    }
    if (!block) {
        f_close(&f);
        x86_dos_last_error = 0x08;          /* insufficient memory */
        return -1;
    }
    {
        mcb_t hm;                           /* the block belongs to the process */
        uint16_t hseg = (uint16_t)(block - 1u);
        if (mcb_read(hseg, &hm)) {
            hm.owner = block;
            mcb_write(hseg, &hm);
            granted = hm.size;
        }
    }
    uint16_t psp = block;

    /* The image, a page at a time, recorded like mz_place()'s copy. */
    uint32_t done = 0;
    while (done < size) {
        uint8_t buf[512];
        UINT n = 0;
        UINT want = (size - done > sizeof(buf)) ? sizeof(buf) : (UINT)(size - done);
        if (f_read(&f, buf, want, &n) != FR_OK || n == 0)
            break;
        if (x86_guest_copy_in(SEG(psp) + 0x100u + done, buf, n) != n)
            break;
        done += n;
    }
    f_close(&f);
    x86_dos_load_bytes = done;
    x86_dos_load_short = size - done;
    if (done < size)
        x86_dos_load_shorts++;

    out->mem_top = (uint16_t)(psp + granted);
    psp_build(psp, out->mem_top, tail, tail_len, parent, env_seg, fcbs);

    uint32_t top = (uint32_t)granted * 16u;
    uint16_t sp = (top >= 0x10000u) ? 0xFFFEu : (uint16_t)(top - 2u);
    {
        uint16_t *w = (uint16_t *)x86_guest_ptr(SEG(psp) + sp, 2);
        if (w)
            *w = 0;                         /* RET -> PSP:0000 (INT 20h) */
    }
    out->psp = psp;
    out->load_seg = psp;
    out->cs = psp;
    out->ip = 0x100;
    out->ss = psp;
    out->sp = sp;
    return 0;
}

/*
 * Load an MZ .EXE and build its PSP. Nothing else: no CPU state, no arena
 * bookkeeping beyond the block itself. A file without the MZ signature is a
 * .COM image and goes to dos_load_com().
 */
static int dos_load_mz(const char *path, const char *tail, unsigned tail_len,
                       uint16_t parent, uint16_t env_seg, const uint8_t *fcbs,
                       dos_prog_t *out)
{
    mz_open_t m;
    if (mz_open(path, &m) != 0) {
        if (x86_dos_last_error == 0x0B)     /* no MZ signature: a .COM image */
            return dos_load_com(path, tail, tail_len, parent, env_seg, fcbs, out);
        return -1;
    }
    mz_header_t h = m.h;
    uint32_t image = m.image;

    /*
     * One block for the PSP, the image and the memory the header asks for.
     *
     * BOTH bounds matter. minalloc is a minimum, not a suggestion: a program
     * that gets less overwrites whatever follows it. maxalloc is what the
     * program actually WANTS, and honouring only the minimum is not a
     * conservative choice -- it is a wrong one. A Borland runtime sizes its
     * heap from the block DOS hands it, and TOPBENCH ships maxalloc=0xFFFF,
     * i.e. "give me everything". Allocated at minalloc it started, found ~100 KB
     * where it expected ~600 KB, and died with `Runtime error 203` (heap
     * overflow) before printing a single result.
     *
     * Real DOS tries max first and falls back to the largest free block, which
     * is why 0xFFFF is the idiom for "all of it" rather than a request that
     * fails.
     */
    uint16_t need = (uint16_t)(PARA(256) + PARA(image) + h.minalloc);
    uint32_t want32 = (uint32_t)PARA(256) + PARA(image) + h.maxalloc;
    uint16_t want = (want32 > 0xFFFFu) ? 0xFFFFu : (uint16_t)want32;
    if (want < need)
        want = need;

    /*
     * THE ACCEPTANCE TEST FOR THE GRANULE SEAM, and nothing else.
     *
     * A program's load address may only move by whole 4 KB granules while the
     * seam is broken: shift it by a granule and every structure keeps its
     * offset within its page, so the same accesses straddle and the same luck
     * holds; shift it by 256 bytes and a DIFFERENT set of accesses lands on a
     * boundary and the guest is silently corrupted. That is exactly how this
     * bug was found -- WOLF3D rendered at PSP 0x710 and at 0x1710, and broke at
     * 0x810 -- so a fix that cannot survive a non-granule-aligned PSP has not
     * been demonstrated.
     *
     * X86_DOS_PSP_SHIFT is paragraphs of dead block allocated ahead of the
     * program, plus the one paragraph of MCB header: 15 gives exactly 256
     * bytes. Default 0, so the shipping path is byte for byte what it was.
     * See tests/test_seam.py and the seam block in x86_seam.c.
     */
#if X86_DOS_PSP_SHIFT
    {
        uint16_t pad_largest = 0;
        (void)mcb_alloc(X86_DOS_PSP_SHIFT, MCB_OWNER_DOS, &pad_largest);
    }
#endif

    uint16_t largest = 0;
    uint16_t block = mcb_alloc(want, MCB_OWNER_DOS, &largest);
    uint16_t granted = want;
    if (!block) {
        uint16_t avail = largest;
        if (avail >= need) {
            block = mcb_alloc(avail, MCB_OWNER_DOS, &largest);
            granted = avail;
        }
    }
    if (!block) {
        f_close(&m.f);
        x86_dos_last_error = 0x08;          /* insufficient memory */
        return -1;
    }

    uint16_t psp = block;
    uint16_t load_seg = (uint16_t)(psp + PARA(256));

    /* The block belongs to the PROCESS, which is only known now -- mcb_alloc()
       above could not name a PSP that did not exist yet. This is what real DOS
       records, it is what AH=48h already records for a program's own
       allocations, and it is what lets a terminating child give its memory
       back by owner. Left as MCB_OWNER_DOS, an EXEC'd child would leak its
       entire block on exit and the second EXEC would find no memory. */
    {
        mcb_t hm;
        uint16_t hseg = (uint16_t)(block - 1u);
        if (mcb_read(hseg, &hm)) {
            hm.owner = psp;
            mcb_write(hseg, &hm);
        }
    }

    /* A normal load fixes the image up as though it lived where it was put --
       load segment and relocation factor are the same value. Only AL=03h ever
       separates them. */
    mz_place(&m, load_seg, load_seg);

    /* Top of memory as the program sees it: the end of what it was GRANTED,
       not of what it minimally needed. A Borland startup compares its own top
       against this field and refuses to run if it does not fit. */
    out->mem_top = (uint16_t)(psp + granted);
    psp_build(psp, out->mem_top, tail, tail_len, parent, env_seg, fcbs);

    /* Entry state, exactly as the header specifies. Segment arithmetic wraps
       at 16 bits; a base must be built from the wrapped value or it can land
       above 1 MB. */
    out->psp = psp;
    out->load_seg = load_seg;
    out->cs = (uint16_t)(load_seg + h.cs);
    out->ip = h.ip;
    out->ss = (uint16_t)(load_seg + h.ss);
    out->sp = h.sp;
    return 0;
}

/* The half of "enter a program" that is the same either way: its stack, and
   DS/ES on the PSP, which is where a program looks for its command tail. */
static void dos_prog_enter_data(const dos_prog_t *p)
{
    cpu_state_ptr->segs[2].sel  = p->ss;
    cpu_state_ptr->segs[2].base = SEG(p->ss);
    cpu_state_ptr->segs[2].limit = 0xFFFF;
    cpu_state_ptr->regs[4] = p->sp;

    for (int i = 0; i < 6; i += 3) {            /* ES (0) and DS (3) */
        cpu_state_ptr->segs[i].sel  = p->psp;
        cpu_state_ptr->segs[i].base = SEG(p->psp);
        cpu_state_ptr->segs[i].limit = 0xFFFF;
    }
    cpu_state_ptr->regs[0] = 0;
}

/*
 * The FIRST program is entered by setting CS:EIP outright -- there is no
 * interrupt in flight to return from, so nothing else could do it.
 *
 * An EXEC'd child must NOT be entered this way. It is reached from inside an
 * INT 21h, whose stub has not IRETed yet; overwriting CS there discards the
 * stub and the return path with it. dos_exec_child() leaves CS:EIP alone and
 * lets the IRET do the transfer. See the block comment above DOS_EXEC_DEPTH.
 */
static void dos_prog_enter(const dos_prog_t *p)
{
    dos_prog_enter_data(p);
    cpu_state_ptr->segs[1].sel  = p->cs;
    cpu_state_ptr->segs[1].base = SEG(p->cs);
    cpu_state_ptr->segs[1].limit = 0xFFFF;
    cpu_state_ptr->eip = p->ip;
}

static uint16_t dos_env_build(const char *path, uint16_t owner);

/* The root program's environment segment, 0 if none could be allocated. Read it
   to answer "does this guest have BLASTER" without guessing:
     python3 scripts/probe.py --watch x86_dos_env_seg */
volatile uint32_t x86_dos_env_seg = 0;

/*
 * The ROOT program's parent: a COMMAND.COM that is not there.
 *
 * Under real DOS only the shell is its own parent; a program typed at the
 * prompt has PSP:0016 = COMMAND.COM's PSP, whose own PSP:0016 points back at
 * itself. The root program here used to be its own parent, and that is
 * observable: Borland's RTM (Jazz Jackrabbit's RTM.000, every BP7/BC 3.1
 * 16-bit DPMI title) is EXEC'd by the program's stub, reads its parent's parent
 * and, finding parent == parent's parent, concludes it was typed at the prompt
 * -- prints "This loader is invoked and required by Borland tools" and exits 0
 * instead of going resident, so the stub reports "Loader error (0000)".
 *
 * So the root program gets a parent: a PSP header at segment 0x0057 (linear
 * 0x570), in the free bytes between the AH=52h SysVars block (0x500..0x56F)
 * and the HLE stubs (0x600). Only the header is real -- INT 20h at +0, the
 * memory top, the self-pointing parent link and the master environment -- and
 * it ends below the stubs; nobody reads a shell's command tail. Placing it in
 * the DOS area rather than the arena leaves every program's load address where
 * it was. Termination does not look at this link: the depth counter decides
 * whether AH=4Ch resumes a parent or stops the machine (dos_terminate).
 */
#define SHELL_PSP_SEG   0x0057u
#define SHELL_PSP_BYTES 0x0060u      /* the header through the FCB area */

static void psp_w16(uint8_t *p, unsigned off, uint16_t v)
{
    p[off] = (uint8_t)v;
    p[off + 1] = (uint8_t)(v >> 8);
}

static void dos_root_parent(uint16_t psp)
{
    uint8_t *sh = x86_guest_ptr(SEG(SHELL_PSP_SEG), SHELL_PSP_BYTES);
    if (sh) {
        memset(sh, 0, SHELL_PSP_BYTES);
        sh[0x00] = 0xCD; sh[0x01] = 0x20;            /* INT 20h */
        psp_w16(sh, 0x02, 0xA000u);                  /* memory top */
        psp_w16(sh, 0x16, SHELL_PSP_SEG);            /* its own parent */
        psp_w16(sh, 0x2C, (uint16_t)x86_dos_env_seg);/* master environment */
        memset(sh + 0x18, 0xFF, 20);                 /* no open handles */
        psp_w16(sh, 0x32, 20);                       /* JFT size ... */
        psp_w16(sh, 0x34, 0x18);                     /* ... and where it is */
        psp_w16(sh, 0x36, SHELL_PSP_SEG);
    }
    uint8_t *q = x86_guest_ptr(SEG(psp) + 0x16u, 2);
    if (q) {
        q[0] = (uint8_t)SHELL_PSP_SEG;
        q[1] = (uint8_t)(SHELL_PSP_SEG >> 8);
    }
}

/* A ROOT program's tail, as COMMAND.COM would have built it. The arguments
   arrive here bare ("test.scr xintro.bin 0+"), but on DOS the tail at PSP:81h
   is everything after the program name INCLUDING the separator, so it starts
   with a space. Programs that skip that byte unread exist: F1 Grand Prix's
   PLAYSCR.EXE copies its first argument from PSP:82h, so with no leading space
   it opened "est.scr", failed, and took an error path that returns through
   0000:0000. An EXEC'd child is not touched -- its caller built its own tail. */
static unsigned root_tail(char *buf, unsigned max, const char *cmdline)
{
    unsigned n = cmdline ? (unsigned)strlen(cmdline) : 0;
    if (!n) {
        buf[0] = 0;
        return 0;
    }
    if (n > max - 2u)
        n = max - 2u;
    buf[0] = ' ';
    memcpy(buf + 1, cmdline, n);
    buf[n + 1] = 0;
    return n + 1u;
}

/* The FIRST program. Its parent is the shell above, and AH=4Ch at depth zero
   really does stop the machine. */
int x86_dos_exec(const char *path, const char *cmdline)
{
    dos_prog_t p;
    char tail[128];
    unsigned n = root_tail(tail, sizeof(tail), cmdline);
    uint16_t psp_guess = 0;

    /* The parent link has to name the block the loader is about to hand out,
       and only the loader knows which one that is. It fills PSP:0016 with the
       value passed here, so the root case is patched afterwards rather than
       predicted. */
    /*
     * THE ROOT PROGRAM HAD NO ENVIRONMENT AT ALL -- PSP:002C was zero and had
     * always been zero, because dos_env_build() was reached only from EXEC and
     * every title we ship is launched as the ROOT. So "BLASTER is not in the
     * environment" was true twice over, and writing the string without this
     * would have changed nothing observable for any title in the library.
     *
     * IT MUST BE ALLOCATED BEFORE THE PROGRAM, and that is not a preference.
     * dos_load_mz() hands an MZ with the usual 0xFFFF maxalloc EVERY FREE
     * PARAGRAPH there is, so an environment allocated afterwards finds nothing
     * and comes back 0 -- which is exactly what it did, measured at tier 2
     * (x86_dos_env_seg=0, WOLF3D still touching no 0x22x port at all). Real
     * DOS builds the environment first for the same reason.
     *
     * Owned by MCB_OWNER_DOS rather than by the PSP, because the PSP does not
     * exist yet. The root process never terminates into a parent that would
     * reclaim it, so nothing leaks that anything could notice; an EXEC'd child
     * still gets the PSP-owned block dos_exec_child() builds.
     *
     * A failure is not fatal: an environment is optional under DOS and a
     * program with none behaves exactly as it did before this.
     */
    dos_strategy = 0;               /* a new machine starts at first fit */
    x86_dos_env_seg = dos_env_build(path, MCB_OWNER_DOS);

    if (dos_load_mz(path, tail, n, psp_guess, (uint16_t)x86_dos_env_seg,
                    NULL, &p) != 0)
        return -1;
    dos_root_parent(p.psp);
    dos_prog_enter(&p);
    return 0;
}

/* ==========================================================================
 * EXEC -- INT 21h AH=4Bh, and the AH=4Ch that comes back out of it.
 *
 * The load is dos_load_mz() above, unchanged and shared with the first
 * program. What is new here is only the RE-ENTRANCY: a second program running
 * inside the first one's machine, and a way back.
 *
 * THE WAY BACK IS THE PARENT'S OWN STACK. The INT 21h that reached us was
 * taken through the stub at 0060:xxxx (x86_hle.c), so the parent's SS:SP
 * already holds IP, CS, FLAGS and the stub ends in an IRET. Save SS:SP with
 * the rest of the parent's registers, hand the CPU to the child, and when the
 * child's AH=4Ch arrives put SS:SP back: the very same IRET then pops the
 * PARENT's frame and the parent resumes after its own INT 21h. Nothing has to
 * synthesise a return address, and no second control-transfer mechanism
 * exists to drift out of step with the first.
 *
 * The child is entered the same way, through that IRET, by building a frame on
 * ITS stack -- six bytes below the SS:SP its header asked for, which is its
 * own stack space and nobody else's.
 *
 * References: MS-DOS 2.11 (EXEC in MSDOS.ASM), and references/dosbox-x
 * src/dos/dos_execute.cpp DOS_Execute() / DOS_Terminate().
 */
#define DOS_EXEC_DEPTH 4

static void fail(uint16_t code);
static void ok_clear_cf(void);
static void dos_log_path(const char *p);

typedef struct {
    uint32_t regs[8];
    uint16_t sel[6];
    uint16_t psp;               /* the parent's PSP, and our psp_seg  */
    uint32_t dta;               /* the parent's DTA                   */
    uint16_t child_psp;
    uint16_t child_env;         /* the env block WE allocated, or 0   */
    uint16_t files;             /* handle slots the parent held       */
} dos_exec_frame_t;

static dos_exec_frame_t dos_exec_stack[DOS_EXEC_DEPTH];
static unsigned dos_exec_depth;
static uint16_t dos_ret_code;   /* what AH=4Dh reports, once          */

/* Host-visible, because "did the EXEC happen" is the first question asked of
   any run that reaches this code. */
volatile uint32_t x86_dos_execs;
volatile uint32_t x86_dos_exec_fails;
volatile uint32_t x86_dos_exec_depth_max;
volatile uint32_t x86_dos_exec_last_err;

/* AL=03h overlay loads. Separate from x86_dos_execs because an overlay is not
   a process: nothing was allocated, nothing will terminate, and "did the
   overlay land, and where" is the only question worth asking of it. */
/* The MZ loader's own honesty. x86_dos_load_bytes is how much of the last
   image actually reached guest memory; x86_dos_load_short is how much of it
   did NOT, and x86_dos_load_shorts counts the loads that came up short.
   Non-zero means a program is resident only in part -- which the guest
   discovers much later, in an unrelated place, usually by executing 0xFF. */
volatile uint32_t x86_dos_load_bytes;
volatile uint32_t x86_dos_load_short;
volatile uint32_t x86_dos_load_shorts;

volatile uint32_t x86_dos_overlays;
volatile uint32_t x86_dos_overlay_seg;
volatile uint32_t x86_dos_overlay_reloc;

/* Free every block the terminating process owns. DOS does this on exit and it
   is not optional here: the child's block is the largest thing in the arena
   and a parent that EXECs in a loop would otherwise run out on the second
   pass. */
static void mcb_free_owner(uint16_t owner)
{
    uint16_t seg = ARENA_FIRST_MCB;
    mcb_t m;
    while (mcb_read(seg, &m)) {
        if (m.owner == owner) {
            m.owner = MCB_FREE;
            mcb_write(seg, &m);
        }
        if (m.type == MCB_LAST)
            break;
        seg = (uint16_t)(seg + m.size + 1u);
    }
    mcb_coalesce();
}

#if X86_DOS_EXEC
static uint16_t dos_file_mask(void)
{
    uint16_t m = 0;
    for (int i = 0; i < DOS_MAX_FILES; i++)
        if (dos_file_used[i])
            m |= (uint16_t)(1u << i);
    return m;
}
#endif

static void alias_reset(void);
/* AH=0Ah buffered input. The call blocks until Enter, which here means it is
   retried (return 2) slice after slice; the line typed so far lives between
   the retries, and a program that ends mid-line takes it with it. */
static uint8_t dos_line[128];
static uint8_t dos_line_len, dos_line_on;

static void dos_close_all(void)
{
    alias_reset();
    dos_line_on = 0;
    for (int i = 0; i < DOS_MAX_FILES; i++)
        if (dos_file_used[i]) {
            if (dos_file_used[i] == DOS_SLOT_FAT)
                f_close(&dos_files[i]);
            dos_file_used[i] = 0;
        }
}

/*
 * THE [autoexec] CHAIN. A title whose sound needs a driver resident first --
 * Rick Dangerous II's AdLib is SOUND.COM, a TSR -- has a launch of two
 * programs, and this DOS starts one. src/main.c owns the list (it resolves
 * paths against the CWD and COMMAND.COM's extension order); when the ROOT
 * program ends, by AH=4Ch or by staying resident with AH=31h, this asks it for
 * the next one instead of stopping the machine. NULL = no chain.
 */
static int (*dos_chain_next)(void);
void x86_dos_set_chain(int (*fn)(void)) { dos_chain_next = fn; }

static void (*dos_exec_hook)(const char *path, unsigned depth);
void x86_dos_set_exec_hook(void (*fn)(const char *path, unsigned depth))
{
    dos_exec_hook = fn;
}
volatile uint32_t x86_dos_tsrs;          /* AH=31h calls honoured */

static int dos_terminate(uint16_t code, int keep);
int x86_dos_terminate_code(uint16_t code) { return dos_terminate(code, 0); }

static int dos_terminate(uint16_t code, int keep)
{
    if (dos_exec_depth) {
        /* A CHILD is exiting. Give the parent its machine back. */
        dos_exec_frame_t *fr = &dos_exec_stack[--dos_exec_depth];
        if (dos_exec_hook)
            dos_exec_hook(NULL, dos_exec_depth);

        /* Close what the CHILD opened and nothing else. The parent's handles
           are still its own, and closing them here is the failure that would
           surface as the parent's next read returning "invalid handle" long
           after the EXEC. */
        for (int i = 0; i < DOS_MAX_FILES; i++)
            if (dos_file_used[i] && !(fr->files & (1u << i))) {
                if (dos_file_used[i] == DOS_SLOT_FAT)
                    f_close(&dos_files[i]);
                dos_file_used[i] = 0;
            }

        /* ONE call frees both: the child's program block and the environment
           block are both OWNED by the child's PSP, which is the only reason
           freeing by owner works at all. */
        if (!keep)                      /* a TSR keeps its blocks */
            mcb_free_owner(fr->child_psp);

        for (int i = 0; i < 8; i++)
            cpu_state_ptr->regs[i] = fr->regs[i];
        /* EVERY segment except CS. We are inside the child's INT 21h stub and
           its IRET has not run yet; that IRET is the transfer back, and it
           pops the parent's CS:IP off the stack we are restoring below. Write
           CS here and the next instruction is fetched from the parent's code
           segment at the STUB's offset -- which is how this first shipped, and
           it derails exactly the way an unanswered EXEC does. */
        for (int i = 0; i < 6; i++) {
            if (i == 1)
                continue;
            cpu_state_ptr->segs[i].sel  = fr->sel[i];
            cpu_state_ptr->segs[i].base = SEG(fr->sel[i]);
            cpu_state_ptr->segs[i].limit = 0xFFFF;
        }
        psp_seg = fr->psp;
        dta_lin = fr->dta;
        dos_ret_code = code;

        /* SS:SP is the parent's again, so THIS is now the parent's stacked
           FLAGS -- the frame its own INT 21h pushed. A successful EXEC returns
           with CF clear. */
        x86_set_ax(0);
        x86_hle_set_cf(0);
        return 1;                       /* keep running: as the parent */
    }

    /* A process whose PSP was made by AH=55h and switched to with AH=50h --
       a loader's own child, not one of our EXECs. DOS ends it the way it ends
       any process: INT 22h/23h/24h come back from its PSP, the parent becomes
       current, its blocks are freed, and control goes to the terminate
       address at PSP:000Ah. Infogrames' TATOU.COM (Alone in the Dark) runs
       its menu and the game this way and gets back at CS:08DB; without this
       the menu's AH=4Ch fell through into its C runtime's next bytes and
       printed "Divide error" forever. The root program (parent = the shell)
       still ends the session below. */
    {
        uint8_t p[0x18];
        if (x86_guest_copy_out(p, SEG(psp_seg), sizeof(p)) == sizeof(p)) {
            uint16_t parent = (uint16_t)(p[0x16] | (p[0x17] << 8));
            uint16_t t_ip = (uint16_t)(p[0x0A] | (p[0x0B] << 8));
            uint16_t t_cs = (uint16_t)(p[0x0C] | (p[0x0D] << 8));
            if (parent != SHELL_PSP_SEG && parent != psp_seg && parent &&
                (t_ip || t_cs)) {
                (void)x86_guest_copy_in(0x88u, p + 0x0A, 12);  /* INT 22h-24h */
                if (!keep)
                    mcb_free_owner(psp_seg);
                psp_seg = parent;
                dos_ret_code = code;
                uint8_t fr[4] = { (uint8_t)t_ip, (uint8_t)(t_ip >> 8),
                                  (uint8_t)t_cs, (uint8_t)(t_cs >> 8) };
                (void)x86_guest_copy_in(cpu_state_ptr->segs[2].base +
                                        (cpu_state_ptr->regs[4] & 0xFFFFu),
                                        fr, 4);   /* the stub's IRET goes there */
                return 1;
            }
        }
    }

    /* Real DOS closes the process's handles on exit, and it matters here:
       FatFs is built FF_FS_TINY, so the last sector of a file the guest wrote
       is still sitting in the filesystem window until something flushes it. */
    dos_close_all();
    dos_ret_code = code;
    if (dos_chain_next) {
        /* The next [autoexec] program runs in this one's place. A plain exit
           gives its memory back first; a TSR keeps what AH=31h left it. */
        if (!keep)
            mcb_free_owner(psp_seg);
        if (dos_chain_next())
            return 1;
    }
    cpu_state_ptr->exit_reason = X86_EXIT_TERMINATE;
    return 1;
}

/* The next ROOT program of an [autoexec] chain, started from inside the
   previous one's terminating INT 21h. Entered exactly as an EXEC'd child is --
   through the stub's IRET, off a frame on its own stack -- because there is an
   interrupt in flight; but with no parent to return to, like x86_dos_exec(). */
int x86_dos_exec_next(const char *path, const char *cmdline)
{
    dos_prog_t p;
    char tail[128];
    unsigned n = root_tail(tail, sizeof(tail), cmdline);
    dos_strategy = 0;
    x86_dos_env_seg = dos_env_build(path, MCB_OWNER_DOS);
    if (dos_load_mz(path, tail, n, 0,
                    (uint16_t)x86_dos_env_seg, NULL, &p) != 0)
        return -1;
    dos_root_parent(p.psp);
    uint16_t sp = (uint16_t)(p.sp - 6u);
    uint8_t frame[6] = {
        (uint8_t)p.ip, (uint8_t)(p.ip >> 8),
        (uint8_t)p.cs, (uint8_t)(p.cs >> 8),
        0x00, 0x02,
    };
    if (x86_guest_copy_in(SEG(p.ss) + sp, frame, 6) != 6)
        return -1;
    dos_prog_enter_data(&p);
    cpu_state_ptr->regs[4] = sp;
    return 0;
}

int x86_dos_terminate(void) { return x86_dos_terminate_code(0); }

/*
 * The OSK's disk menu swapped the mounted .dsk (src/main.c). Everything this
 * file holds that points INTO the old volume goes: open handles are closed
 * while the old image is still the one behind the reader -- f_close is what
 * writes a written file's last sector back, FF_FS_TINY -- a FindFirst
 * enumeration is dropped and the CWD returns to the root, which is where a
 * disk change leaves real DOS too. A guest still holding one of those handles
 * gets "invalid handle" on its next use, not the other disk's bytes.
 */
void x86_dos_disk_changed(void)
{
    dos_close_all();
    if (dos_find_open) { f_closedir(&dos_find_dir); dos_find_open = 0; }
    dos_cwd[0] = 0;
}

/*
 * Build the child's environment block when the caller did not supply one.
 *
 * The layout is not ours to choose: strings, an extra NUL, a word of 1, then
 * the program's own full path. A protected-mode extender reads that path to
 * re-open the file it was loaded from, so an environment without it is worse
 * than none at all. Owned by the CHILD's PSP so it is freed with the child.
 *
 * BLASTER IS THE THIRD STRING AND IT IS NOT DECORATION. It is how a DOS title
 * finds the card: base, IRQ, 8-bit DMA channel, 16-bit DMA channel, type.
 * Wolfenstein 3D does not touch 0x22x at all without it (measured -- docs/03
 * 4a), so this variable is the switch that turns the whole Sound Blaster path
 * on for the library. It was deliberately withheld while a transfer could be
 * started and never finished; it is set now because it can finish.
 *
 * EVERY FIELD HERE IS A PROMISE x86_io.c HAS TO KEEP, and each one is checkable
 * against that file rather than copied off a forum post:
 *   A220  SB_BASE, the only base that answers
 *   I5    IRQ 5, the only line x86_sb_raise_irq() drives
 *   D1    8-bit DMA channel 1   -- sbp.dma8 default, and the mixer's 0x81 bit 1
 *   H5    16-bit DMA channel 5  -- sbp.dma16 default, and 0x81 bit 5
 *   T6    an SB16, which is what E1h answers with 4.05
 * Advertising anything we do not implement -- a T4 with no 16-bit channel, an
 * I7 nothing raises -- is worse than advertising nothing, because the driver
 * believes it and waits.
 */
#define DOS_ENV_BLASTER "BLASTER=A220 I5 D1 H5 T6"

static uint16_t dos_env_build(const char *path, uint16_t owner)
{
    uint8_t env[128];
    unsigned n = 0;
    static const char base[] =
        "PATH=\0COMSPEC=C:\\COMMAND.COM\0" DOS_ENV_BLASTER "\0";
    /* No BLASTER when the .cfg said `sbtype = none`: the string ends the
       table, so leaving it off is a shorter copy. A driver that reads BLASTER
       believes it, and advertising a card that is not there is the one thing
       that is worse than advertising nothing (see DOS_ENV_BLASTER). */
    n = x86_sb_enabled ? sizeof(base) - 1
                       : sizeof(base) - 1 - (sizeof(DOS_ENV_BLASTER) - 1) - 1;
    memcpy(env, base, n);
    env[n++] = 0;                       /* end of the strings */
    env[n++] = 1; env[n++] = 0;         /* one trailing item follows */
    env[n++] = 'C'; env[n++] = ':'; env[n++] = '\\';
    /* `path` is a FatFs path, with '/' separators. The program's own path is
       DOS's and must say '\': a title that finds its home directory by
       cutting argv[0] at the last backslash got "C:\" out of "C:\DARK/DARK.EXE"
       and looked for LOCAL.MSG in the root (Dark Forces: "Unable to load
       LOCAL.MSG", 2026-11-06). */
    for (unsigned i = 0; path[i] && n < sizeof(env) - 1; i++)
        env[n++] = (uint8_t)(path[i] == '/' ? '\\' : dos_up(path[i]));
    env[n++] = 0;

    uint16_t largest = 0;
    uint16_t seg = mcb_alloc(PARA(n), owner, &largest);
    if (!seg)
        return 0;
    x86_guest_copy_in(SEG(seg), env, n);
    return seg;
}

/*
 * EXEC's child environment: a COPY of SRC's strings (the block the caller
 * passed, or the parent's) with the CHILD's own path after them -- what DOS
 * does on every EXEC. Handing the child the parent's block as it stood was
 * wrong in one field that matters: the trailing program path still named the
 * PARENT. DOS/4GW finds its own image through that path, so started from
 * RALLY.EXE's stub it re-opened RALLY.EXE as its kernel and printed
 * "DOS/16M error [23] not a DOS/16M executable" forever (DOS Rally, 2026-12-10).
 */
static uint16_t dos_env_copy(uint16_t src, const char *path, uint16_t owner)
{
    uint32_t lin = SEG(src);
    unsigned len = 0;                           /* strings + the final NUL */
    for (;;) {
        uint8_t *b = x86_guest_ptr(lin + len, 2);
        if (!b || len >= 0x7FF0u)
            return dos_env_build(path, owner);
        if (b[0] == 0 && (len == 0 || b[1] == 0)) {
            len += (len == 0) ? 1u : 2u;
            break;
        }
        len++;
    }
    uint8_t tail[3 + 80];
    unsigned t = 0;
    tail[t++] = 1; tail[t++] = 0;
    tail[t++] = 'C'; tail[t++] = ':'; tail[t++] = '\\';
    for (unsigned i = 0; path[i] && t < sizeof(tail) - 1; i++)
        tail[t++] = (uint8_t)(path[i] == '/' ? '\\' : dos_up(path[i]));
    tail[t++] = 0;

    uint16_t largest = 0;
    uint16_t seg = mcb_alloc(PARA(len + t), owner, &largest);
    if (!seg)
        return 0;
    uint8_t chunk[64];
    for (unsigned o = 0; o < len; o += sizeof(chunk)) {
        unsigned c = len - o < sizeof(chunk) ? len - o : sizeof(chunk);
        (void)x86_guest_copy_out(chunk, lin + o, c);
        x86_guest_copy_in(SEG(seg) + o, chunk, c);
    }
    x86_guest_copy_in(SEG(seg) + len, tail, t);
    return seg;
}

/*
 * AH=4Bh. ES:BX is the parameter block:
 *
 *   +0  dw  environment segment, 0 = inherit the parent's
 *   +2  dd  far pointer to the command tail (a length byte, then the bytes)
 *   +6  dd  far pointer to the first  FCB
 *   +10 dd  far pointer to the second FCB
 *
 * ...but ONLY for AL=00h and AL=01h. AL=03h has a COMPLETELY DIFFERENT and
 * much shorter parameter block -- see dos_exec_overlay() below.
 *
 * AL=00 (load and execute) and AL=03 (load overlay) are implemented. AL=01
 * (load, do not execute) is NOT -- it is refused loudly through the same
 * unhandled-function path as any other missing service, because a program
 * whose overlay was silently not loaded fails somewhere unrelated.
 */

#if X86_DOS_EXEC
/*
 * AH=4Bh AL=03h -- LOAD OVERLAY.
 *
 * The easy sibling of AL=00h, and deliberately so: there is no child PSP, no
 * MCB allocation, no environment block, no parent link, no transfer of
 * control and no AH=4Ch return path. The caller has already decided where the
 * image goes and will CALL into it itself; all DOS does is put the bytes there
 * and fix them up.
 *
 * ES:BX is a TWO-WORD parameter block, not the fourteen-byte one AL=00h uses:
 *
 *   +0  dw  segment address where the file will be loaded
 *   +2  dw  relocation factor to be applied to the image
 *
 * references/MS-DOS/v2.0/source/EXEC.ASM:56-63 is the comment block that
 * documents exactly those two words; v4.0/src/DOS/EXEC.ASM:326-333 is the code
 * that reads them (`exec3_load_addr` -> exec_dma, `exec3_reloc_fac` ->
 * exec_rel_fac). references/dosbox-x/include/dos_inc.h:570-573 carries the
 * same pair as `struct sOverlay { uint16_t loadseg; uint16_t relocation; }`.
 *
 * NO MEMORY IS ALLOCATED AND NO BOUNDS ARE CHECKED. That is not an omission:
 * references/dosbox-x/src/dos/dos_execute.cpp:313-319 records that MS-DOS 4.0
 * "will blindly load the EXE image to whatever segment is given even if it
 * overruns one MCB into another", which is why titles rely on overlay loads
 * landing in a buffer they allocated themselves. We do the same and let the
 * caller own the memory.
 *
 * On success MS-DOS returns CF=0 with AX and DX BOTH ZERO
 * (dos_execute.cpp:823-826, confirmed there against MS-DOS 6.22), and
 * v4.0/src/DOS/EXEC.ASM:588-590 returns SYS_RET_OK the moment the overlay is
 * placed -- no PSP is built and no entry state is computed.
 */
static int dos_exec_overlay(const char *path)
{
    uint32_t *r = cpu_state_ptr->regs;

    /* Read granule-aware: ES:BX is an address the GUEST chose and even four
       bytes from it can straddle a 4 KB boundary, which x86_guest_ptr()
       refuses outright. */
    uint8_t pb[4];
    uint32_t pb_lin = cpu_state_ptr->segs[0].base + (uint16_t)r[3];
    if (x86_guest_copy_out(pb, pb_lin, sizeof(pb)) != sizeof(pb)) {
        x86_dos_exec_fails++;
        x86_dos_exec_last_err = 0x0B;
        fail(0x0B);
        return 1;
    }
    uint16_t load_seg     = (uint16_t)(pb[0] | (pb[1] << 8));
    uint16_t reloc_factor = (uint16_t)(pb[2] | (pb[3] << 8));

    mz_open_t m;
    if (mz_open(path, &m) != 0) {
        x86_dos_exec_fails++;
        x86_dos_exec_last_err = x86_dos_last_error;
        fail((uint16_t)x86_dos_last_error);
        return 1;
    }
    mz_place(&m, load_seg, reloc_factor);

    x86_dos_overlays++;
    x86_dos_overlay_seg = load_seg;
    x86_dos_overlay_reloc = reloc_factor;

    /* AX and DX are both zero on a successful overlay load, and CF is clear. */
    x86_set_ax(0);
    x86_set_dx(0);
    ok_clear_cf();
    return 1;
}
#endif /* X86_DOS_EXEC */

static int dos_exec_child(void)
{
    uint32_t *r = cpu_state_ptr->regs;
    uint8_t al = (uint8_t)r[0];

#if !X86_DOS_EXEC
    /*
     * THE REFUSAL ARM. X86_DOS_EXEC now defaults to 1 (Makefile.core), so this
     * is reached only by a build that deliberately compiles EXEC out -- which
     * is what tests/test_dos.py's negative controls do.
     *
     * IT WAS THE DEFAULT for several passes, on a measurement that DID NOT
     * SURVIVE RE-TESTING. The record said WOLFENSTEIN 3-D calls AH=4Bh AL=00h
     * with a loadable image and that honouring it killed the title
     * (guest_insns_total 0, guest_exit_reason 5 MEM_FAULT, no picture), the
     * mechanism being a child image copied into ~30 untouched guest pages with
     * the pager's pool already full. Re-measured at tier 2 on this tree:
     *
     *   WOLF3D DOES NOT CALL AH=4Bh AT ALL in the graded window.
     *   x86_dos_execs=0 and x86_dos_overlays=0 over 340 M instructions;
     *   x86_dos_load_bytes=109,927 is WOLF3D.EXE itself, loaded by the LAUNCH
     *   path (dos_load_mz() at the x86_dos_start() call site), which is not
     *   this switch. x86_pg_exhausted=0, evictions=0, load_shorts=0,
     *   x86_pg_frames_total=159 -- the same 159 the flag-off build gets, so
     *   the flag costs no frames either.
     *
     * The reported signature -- zero instructions with every other counter
     * healthy -- is the RAM_EMU starvation trap documented in STATUS.md's
     * Budgets row, which took out three instrumented builds in one session.
     * Attributing it to the loader cost this flag several passes; the number
     * that would have caught it is x86_dos_execs, which nobody read.
     *
     * Everything above this point is real and tested (tests/test_dos.py, its
     * negative controls); only the SWITCH is gated, and gated off it returns
     * CF=1, AX=0001 exactly as the default arm did before any of this work.
     */
    x86_hle_unhandled_vector = 0x21;
    x86_hle_unhandled_func = 0x4B;
    x86_dos_exec_last_err = 0x200u | al;
    x86_dos_exec_fails++;
    fail(0x01);
    return 0;
#else
    if (al != 0x00 && al != 0x03) {
        x86_hle_unhandled_vector = 0x21;
        x86_hle_unhandled_func = 0x4B;
        x86_dos_exec_last_err = 0x100u | al;    /* the SUBfunction, not 4B */
        fail(0x01);
        return 0;
    }

    /* DS:DX names the file for every subfunction, so it is parsed before the
       split. Everything AFTER the split is process machinery an overlay has
       no use for. */
    char path[64];
    dos_path_from_guest(cpu_state_ptr->segs[3].base + (uint16_t)r[2],
                        path, sizeof(path));
    strncpy(x86_dos_last_path, path, sizeof(x86_dos_last_path) - 1);
    dos_log_path(path);

    /* AL=03h leaves here. No depth check (an overlay does not nest -- it never
       takes the CPU), no parameter block beyond two words, no PSP, no frame. */
    if (al == 0x03)
        return dos_exec_overlay(path);

    if (dos_exec_depth >= DOS_EXEC_DEPTH) {
        x86_dos_exec_fails++;
        x86_dos_exec_last_err = 0x08;
        fail(0x08);
        return 1;
    }

    /* The parameter block. Read granule-aware: ES:BX is an address the GUEST
       chose and 14 bytes from it can straddle a 4 KB boundary, which
       x86_guest_ptr() refuses outright. */
    uint8_t pb[14];
    uint32_t pb_lin = cpu_state_ptr->segs[0].base + (uint16_t)r[3];
    if (x86_guest_copy_out(pb, pb_lin, sizeof(pb)) != sizeof(pb)) {
        x86_dos_exec_fails++;
        x86_dos_exec_last_err = 0x0B;
        fail(0x0B);
        return 1;
    }
    uint16_t env_seg = (uint16_t)(pb[0] | (pb[1] << 8));
    uint32_t tail_lin = ((uint32_t)(pb[4] | (pb[5] << 8)) << 4)
                      + (uint16_t)(pb[2] | (pb[3] << 8));
    uint32_t fcb1_lin = ((uint32_t)(pb[8] | (pb[9] << 8)) << 4)
                      + (uint16_t)(pb[6] | (pb[7] << 8));
    uint32_t fcb2_lin = ((uint32_t)(pb[12] | (pb[13] << 8)) << 4)
                      + (uint16_t)(pb[10] | (pb[11] << 8));

    uint8_t tail[128];
    unsigned tail_len = 0;
    if (x86_guest_copy_out(tail, tail_lin, 1) == 1) {
        tail_len = tail[0];
        if (tail_len > 126)
            tail_len = 126;
        if (tail_len &&
            x86_guest_copy_out(tail, tail_lin + 1, tail_len) != tail_len)
            tail_len = 0;
    }

    uint8_t fcbs[32];
    memset(fcbs, 0, sizeof(fcbs));
    (void)x86_guest_copy_out(fcbs, fcb1_lin, 16);
    (void)x86_guest_copy_out(fcbs + 16, fcb2_lin, 16);

    /* Inherit the parent's environment when the caller passed 0, which is what
       the field means. Only build one if there is nothing to inherit. */
    uint16_t built_env = 0;
    if (!env_seg) {
        uint8_t *pe = x86_guest_ptr(SEG(psp_seg) + 0x2Cu, 2);
        if (pe)
            env_seg = (uint16_t)(pe[0] | (pe[1] << 8));
    }

    /*
     * ORDER MATTERS: save the parent BEFORE the load. dos_load_mz() builds the
     * child's PSP, and psp_build() moves psp_seg and dta_lin to it -- so by the
     * time the load returns, the parent's own values are already gone.
     */
    dos_exec_frame_t *fr = &dos_exec_stack[dos_exec_depth];
    for (int i = 0; i < 8; i++)
        fr->regs[i] = cpu_state_ptr->regs[i];
    for (int i = 0; i < 6; i++)
        fr->sel[i] = cpu_state_ptr->segs[i].sel;
    fr->psp = psp_seg;
    fr->dta = dta_lin;
    fr->files = dos_file_mask();

    /* The child's copy of the environment is made BEFORE the load: the
       loader hands the child every free paragraph, so allocating it after
       found no room and the child silently kept the parent's block -- whose
       program path names the PARENT (see dos_env_copy). It is owned by the
       child once the child has a PSP. */
    uint16_t pre_env = env_seg ? dos_env_copy(env_seg, path, psp_seg) : 0;

    dos_prog_t p;
    if (dos_load_mz(path, (const char *)tail, tail_len, fr->psp,
                    pre_env ? pre_env : env_seg, fcbs, &p) != 0) {
        if (pre_env)
            (void)mcb_free(pre_env);
        /* Nothing was saved that needs undoing -- the frame is not committed
           until dos_exec_depth moves, and a failed load never reached
           psp_build(). x86_dos_last_error carries the DOS code the loader
           chose (2 = not found, 8 = no memory, 0x0B = bad format). */
        x86_dos_exec_fails++;
        x86_dos_exec_last_err = x86_dos_last_error;
        fail((uint16_t)x86_dos_last_error);
        return 1;
    }
    if (pre_env) {
        mcb_t m;
        if (mcb_read((uint16_t)(pre_env - 1u), &m)) {
            m.owner = p.psp;
            mcb_write((uint16_t)(pre_env - 1u), &m);
        }
        built_env = pre_env;
    } else if (!env_seg) {
        built_env = dos_env_build(path, p.psp);
        uint8_t *q = x86_guest_ptr(SEG(p.psp) + 0x2Cu, 2);
        if (q && built_env) {   /* no room: the child keeps the passed block */
            q[0] = (uint8_t)built_env; q[1] = (uint8_t)(built_env >> 8);
        }
    }
    fr->child_psp = p.psp;
    fr->child_env = built_env;

    /*
     * The child's entry frame, six bytes below the stack its header asked for.
     * Granule-aware for the same reason as everything else that writes an
     * address the guest picked. FLAGS = 0x0200 (IF set, CF clear), which is
     * what a program entered from DOS finds.
     */
    uint16_t sp = (uint16_t)(p.sp - 6u);
    uint8_t frame[6] = {
        (uint8_t)p.ip, (uint8_t)(p.ip >> 8),
        (uint8_t)p.cs, (uint8_t)(p.cs >> 8),
        0x00, 0x02,
    };
    if (x86_guest_copy_in(SEG(p.ss) + sp, frame, 6) != 6) {
        /* The child's own stack is unreachable, so there is no way to enter
           it. Undo the allocation rather than leave a block owned by a process
           that will never run. */
        mcb_free_owner(p.psp);      /* the env block is owned by it too */
        psp_seg = fr->psp;
        dta_lin = fr->dta;
        x86_dos_exec_fails++;
        x86_dos_exec_last_err = 0x0B;
        fail(0x0B);
        return 1;
    }

    /* Stack, DS and ES only. CS:EIP still address the INT 21h stub, whose
       IRET is one instruction away and is what actually enters the child --
       off the frame written just above. */
    dos_prog_enter_data(&p);
    cpu_state_ptr->regs[4] = sp;        /* below the frame we just pushed */

    dos_exec_depth++;
    if (dos_exec_depth > x86_dos_exec_depth_max)
        x86_dos_exec_depth_max = dos_exec_depth;
    if (dos_exec_hook)
        dos_exec_hook(path, dos_exec_depth);
    x86_dos_execs++;
    /* No CF to clear: the stacked FLAGS now belong to the CHILD's frame, and
       it was pushed with CF already clear. The parent's frame is untouched on
       its own stack, waiting for the AH=4Ch that will pop it. */
    return 1;
#endif /* X86_DOS_EXEC */
}

/* --------------------------------------------------------------------------
 * AH=52h -- the LIST OF LISTS (SysVars).
 *
 * WHY. A DOS extender does not ask what version we are and believe it; it asks
 * for the kernel's own variables and computes from them. DOS/4GW's stub issues
 * exactly one AH=52h before the far jump that took Dark Forces into unwritten
 * memory at linear 0x3E0C3 -- refused, CF set, and then an address derived from
 * whatever ES:BX happened to hold. A refusal here is not a no-op, it is a
 * pointer the guest uses anyway.
 *
 * LAYOUT. MS-DOS 4.0 is the source of record: SYSINITVAR is declared at
 * references/MS-DOS/v4.0/src/DOS/MSCONST.ASM:66-105 with the symbolic mirror at
 * references/MS-DOS/v4.0/src/INC/SYSVAR.INC:4-29, and function 52h itself is
 * references/MS-DOS/v4.0/src/DOS/MISC.ASM:145-155, which returns ES = the DOS
 * data segment and BX = OFFSET SYSINITVAR. `arena_head`, the WORD at -2, is
 * MSCONST.ASM:63. DOSBox-X agrees field for field from +0x00 to +0x45
 * (references/dosbox-x/include/dos_inc.h:616-668, filled in
 * src/dos/dos_classes.cpp:72-170, served at src/dos/dos.cpp:2433-2441), so the
 * two references do NOT disagree in the range anything here populates. Where
 * they do differ is +0x37/+0x3B -- MS-DOS 4.0 has the IFS chain, DOSBox-X the
 * DOS 5 SETVER pointer -- and we report DOS 5 (AH=30h above), so those follow
 * DOSBox-X and are zero either way. MS-DOS 2.0 (MSDATA.ASM:83-111) is a
 * genuinely different and incompatible layout and is NOT what we build.
 *
 * WHAT IS REAL AND WHAT IS REFUSED. The rule for this block is that a field is
 * either a value we can derive from something we actually have, or it is the
 * documented END-OF-CHAIN / absent marker. Nothing here is plausible filler:
 * the entire failure being fixed is a guest computing an address from a number
 * that looked reasonable and was not.
 *
 *   REAL   -2   first MCB     ARENA_FIRST_MCB -- the chain mcb_write() built
 *          0x10 max sector    512, the sector size x86_disk.c actually serves
 *          0x20 block devices 1  -- matches AH=0Eh/AH=19h, which know of one
 *          0x21 LASTDRIVE     1  -- likewise; A: is the only drive there is
 *          0x43 boot drive    1 = A:
 *          0x44 dword move    1  -- this is a 386 core
 *          0x45 extended KB   x86_xms_total_kb, the number XMS really reports
 *
 *   ABSENT 0x00 DPB chain     ) We model no drive parameter blocks, no system
 *          0x04 SFT chain     ) file tables, no disk buffers and no current
 *          0x08 CLOCK$ hdr    ) directory structures. Handles live in a host
 *          0x0C CON hdr       ) array and paths are resolved by FatFs, so there
 *          0x12 buffer head   ) is no guest-visible structure to point at. Each
 *          0x16 CDS array     ) is 0xFFFF:0xFFFF -- offset 0xFFFF is DOS's own
 *          0x1A FCB table     ) end-of-chain marker, so a guest that WALKS one
 *                               stops at once instead of dereferencing filler.
 *                               A guest that INDEXES one (a CDS lookup) gets an
 *                               unmapped segment and a clean fault, which is
 *                               the visible failure we want, not a silent one.
 *
 * The NUL device header at +0x22 is real as a header and honest as a chain: the
 * name, attribute word (DEVTYP OR ISNULL = 0x8004, MSCONST.ASM:81) and the
 * 0xFFFFFFFF next-link are what MS-DOS plants, and 0xFFFFFFFF means the chain
 * ends here -- which is true, because we have no loaded device drivers.
 * KNOWN GAP: the EMS driver header x86_ems.c plants at INT 67h's segment is NOT
 * linked in, so a guest that hunts EMMXXXX0 by walking this chain rather than
 * by the INT 67h vector will not find it. No title has done that yet; linking
 * it is a change to x86_ems.c, not here. Strategy and interrupt entries are 0,
 * as DOSBox-X leaves them (dos_classes.cpp), because there is no driver to
 * call: a guest that FARs to one gets a fault rather than a wrong answer.
 *
 * WHICH OFFSETS DOES THE GUEST ACTUALLY READ? Worth more than implementing all
 * of them, and NOT cheap: the block is ordinary guest memory reached through
 * the fold table, so seeing a read means trapping the granule, and the pager
 * has no read-only state to express that with -- the seam machinery is a
 * write-side and code-side mechanism. What IS cheap is the call count, so that
 * is what x86_dos_sysvars_calls is; if a title needs the per-offset answer the
 * way to get it is to place the block on its own granule and fault it, which is
 * a pager change and a separate piece of work.
 */
#define SYSVARS_SEG   0x0050u   /* linear 0x500: DOS's own scratch area, above
                                   the BIOS data area and below the HLE stubs */
#define SYSVARS_OFF   0x0022u   /* ES:BX points HERE; -0x22 is the block start,
                                   the same shape DOSBox-X uses so that the
                                   negative offsets have somewhere to live */
#define SYSVARS_BYTES 0x0070u   /* 0x500..0x56F; the DOS 5 block ends at +0x47 */

/* Both ends are compile-time constants, so this is a compile-time check rather
   than something a guest discovers. X86_DOS_STUB_SEG is where x86_hle.c puts
   the vector stubs; running into them would make an interrupt execute SysVars. */
_Static_assert((SYSVARS_SEG << 4) + SYSVARS_BYTES <= (X86_DOS_STUB_SEG << 4),
               "the SysVars block must sit below the HLE stub block");
/* The root program's shell PSP (dos_root_parent) lives between the two. */
_Static_assert((SHELL_PSP_SEG << 4) >= (SYSVARS_SEG << 4) + SYSVARS_BYTES,
               "the shell PSP must sit above the SysVars block");
_Static_assert((SHELL_PSP_SEG << 4) + SHELL_PSP_BYTES <= (X86_DOS_STUB_SEG << 4),
               "the shell PSP must sit below the HLE stub block");

volatile uint32_t x86_dos_sysvars_calls;
volatile uint32_t x86_dos_parse_calls;

/* Defined with the rest of the INT 21h layer below; used here because this
   block reads as one piece next to the reference it is built from. */
static void ok_clear_cf(void);
static void fail(uint16_t code);
/* The XMS pool's size, defined in the XMS section at the bottom of this file.
   It is the honest answer for "extended memory, KB" and the only one we have. */
extern volatile uint32_t x86_xms_total_kb;

static void sv_w8(uint8_t *p, unsigned off, uint8_t v) { p[off] = v; }

static void sv_w16(uint8_t *p, unsigned off, uint16_t v)
{
    p[off] = (uint8_t)v;
    p[off + 1] = (uint8_t)(v >> 8);
}

static void sv_wfar(uint8_t *p, unsigned off, uint16_t seg, uint16_t o)
{
    sv_w16(p, off, o);
    sv_w16(p, off + 2, seg);
}

/*
 * Build the block and return ES:BX in the guest. Built on every call rather
 * than once at init: firstMCB and the extended-memory size are live values, and
 * a block stamped at boot would describe an arena that has since moved. DOSBox-X
 * refreshes its block-device count the same way (src/dos/dos.cpp:2433-2436).
 */
static int dos_sysvars(void)
{
    uint8_t *p = x86_guest_ptr(SEG(SYSVARS_SEG), SYSVARS_BYTES);
    if (!p) {
        /* Low memory unbacked. Refusing is right: an ES:BX we did not write is
           the exact failure this function exists to remove. */
        fail(0x01);
        return 0;
    }
    x86_dos_sysvars_calls++;

    memset(p, 0, SYSVARS_BYTES);
    unsigned b = SYSVARS_OFF;                   /* the returned BX, as an index */

    /* -2: the first MCB. The one field every extender reads, and the one we can
       answer without inventing anything -- x86_dos_arena_init() wrote a real
       'Z' header at exactly this segment. */
    sv_w16(p, b - 2, ARENA_FIRST_MCB);

    /* The chains we do not model. 0xFFFF is DOS's end-of-chain offset. */
    sv_wfar(p, b + 0x00, 0xFFFF, 0xFFFF);       /* DPB chain    */
    sv_wfar(p, b + 0x04, 0xFFFF, 0xFFFF);       /* SFT chain    */
    sv_wfar(p, b + 0x08, 0xFFFF, 0xFFFF);       /* CLOCK$       */
    sv_wfar(p, b + 0x0C, 0xFFFF, 0xFFFF);       /* CON          */
    sv_w16 (p, b + 0x10, 512);                  /* max sector size -- REAL */
    sv_wfar(p, b + 0x12, 0xFFFF, 0xFFFF);       /* disk buffers */
    sv_wfar(p, b + 0x16, 0xFFFF, 0xFFFF);       /* CDS array    */
    sv_wfar(p, b + 0x1A, 0xFFFF, 0xFFFF);       /* FCB table    */
    sv_w16 (p, b + 0x1E, 0);                    /* protected FCBs */
    sv_w8  (p, b + 0x20, 1);                    /* block devices  -- REAL */
    sv_w8  (p, b + 0x21, x86_cd_letter ? x86_cd_letter + 1u : 1u); /* LASTDRIVE */

    /* The NUL device header. A real header, and a chain that really does end. */
    sv_wfar(p, b + 0x22, 0xFFFF, 0xFFFF);       /* next driver: none */
    sv_w16 (p, b + 0x26, 0x8004);               /* DEVTYP OR ISNULL  */
    sv_w16 (p, b + 0x28, 0);                    /* strategy: no driver */
    sv_w16 (p, b + 0x2A, 0);                    /* interrupt: no driver */
    memcpy(p + b + 0x2C, "NUL     ", 8);

    sv_w8  (p, b + 0x34, 0);                    /* no JOINed drives */
    sv_w16 (p, b + 0x35, 0);                    /* no special-entry segment */
    sv_wfar(p, b + 0x37, 0, 0);                 /* no SETVER list */
    sv_w16 (p, b + 0x3B, 0);                    /* no A20 fix routine */
    sv_w16 (p, b + 0x3D, 0);                    /* nothing in the HMA */
    sv_w16 (p, b + 0x3F, 0);                    /* BUFFERS: we have none, and */
    sv_w16 (p, b + 0x41, 0);                    /*   saying 50 would be filler */
    sv_w8  (p, b + 0x43, 1);                    /* boot drive A:  -- REAL */
    sv_w8  (p, b + 0x44, 1);                    /* 386 DWORD move -- REAL */
    sv_w16 (p, b + 0x45, (uint16_t)x86_xms_total_kb);  /* extended KB -- REAL */

    cpu_state_ptr->segs[0].sel  = SYSVARS_SEG;  /* ES */
    cpu_state_ptr->segs[0].base = SEG(SYSVARS_SEG);
    x86_set_bx(SYSVARS_OFF);
    ok_clear_cf();
    return 1;
}

/* --------------------------------------------------------------------------
 * AH=29h -- PARSE FILENAME INTO FCB.
 *
 * DS:SI is a command line, ES:DI an FCB, AL four parse-control bits. On return
 * AL is 0 (no wildcards), 1 (a `*` or `?` reached a field) or 0xFF (bad drive),
 * and SI has advanced. Dark Forces' extender issues two of these before the far
 * jump that lands in unwritten memory, and a refusal leaves SI where it was --
 * so a caller that parses argument after argument off one line never moves.
 *
 * SOURCE OF RECORD. references/MS-DOS/v4.0/src/DOS/PARSE.ASM:53-61 is the whole
 * of function 29h: it calls MakeFcb and writes the returned SI back into the
 * caller's frame. The algorithm is MakeFcb,
 * references/MS-DOS/v4.0/src/DOS/FCB.ASM:53-230 (v2.0's copy,
 * references/MS-DOS/v2.0/source/FCB.ASM:30-165, is the same code). The
 * character classes are the CharType table at v4.0 FCB.ASM:283-333, whose flags
 * are declared in references/MS-DOS/v4.0/src/INC/DOSSYM.INC:145-148; v2.0's
 * compare chain at FCB.ASM:422-476 agrees set for set. DOSBox-X's
 * FCB_Parsename (references/dosbox-x/src/dos/dos_files.cpp:1641-1785, served at
 * src/dos/dos.cpp:1510-1518) is the cross-check.
 *
 * WHERE THE TWO REFERENCES DISAGREE, AND WHICH ONE THIS FOLLOWS -- MS-DOS,
 * except where our own file layer has already decided otherwise:
 *
 *  - SEPARATOR SET (bit 0). MS-DOS's DELIM is `: < | > + = ; ,` plus tab and
 *    space (FCB.ASM:290-297,307,331); DOSBox-X's FCB_SEP is only `: ; , = +`
 *    (dos_files.cpp:1623) and will not skip a leading `<`, `>` or `|`.
 *    FOLLOWED: MS-DOS.
 *  - WILDCARD FLAG PAST THE FIELD. MS-DOS's `OR DL,1` runs for a `?` at ANY
 *    position, including one consumed and discarded past the 8th character
 *    (FCB.ASM:168-178); DOSBox-X gates it on index < 8 (dos_files.cpp:1733), so
 *    "ABCDEFGHI?.TXT" is AL=1 on MS-DOS and AL=0 on DOSBox-X. FOLLOWED: MS-DOS.
 *  - CONSUMPTION AFTER A BAD DRIVE CHARACTER. DOSBox-X consumes two characters
 *    and abandons the parse (dos_files.cpp:1691, carrying its own `//TODO check`);
 *    MS-DOS never reaches the colon test and consumes NOTHING (FCB.ASM:94-95).
 *    FOLLOWED: MS-DOS.
 *  - WHICH DRIVE LETTERS ARE VALID. MS-DOS range-checks against NUMIO
 *    (v2.0 FCB.ASM:75-80), which for this machine is 1 -- so "C:FOO" would come
 *    back AL=0xFF. FOLLOWED: NEITHER, DELIBERATELY. This port's path layer
 *    already strips ANY drive letter and resolves every one of them to the one
 *    mounted volume (see dos_path_from_guest() above), so failing a letter here
 *    that AH=3Dh will happily open is an inconsistency inside our own DOS, and
 *    the more expensive of the two. Any alphabetic letter parses; 0xFF is
 *    reserved for a non-alphabetic one, which is what `SUB AL,'@'` rejects.
 *    NUMIO in the SysVars block above stays 1, because one block device is the
 *    truth; the letter tolerance is a path-layer accommodation, not a claim
 *    about the hardware.
 *
 * THE OVER-LONG-NAME BEHAVIOUR IS DELIBERATE AND BOTH REFERENCES HAVE IT.
 * `JCXZ MUSTGETWORD` (FCB.ASM:168) keeps consuming characters after the field
 * is full instead of stopping, so "AVERYLONGNAME.TXT" leaves SI past the name
 * and still parses ".TXT". MS-DOS's own comment (FCB.ASM:151-154) calls it a
 * horrible bug. Programs depend on it; it is reproduced, not fixed.
 */

/* The three character classes, spelled out rather than derived, because the
   sets ARE the interface and a clever predicate hides which one it is. */
static int pf_is_space(uint8_t c)   { return c == ' ' || c == '\t'; }

/* DELIM: what one leading separator may be, with bit 0 set. FCB.ASM:290-297. */
static int pf_is_delim(uint8_t c)
{
    return pf_is_space(c) || c == ':' || c == '<' || c == '|' || c == '>' ||
           c == '+' || c == '=' || c == ';' || c == ',';
}

/* What ENDS a name or extension field: every DELIM, plus the path and quoting
   characters, plus every control character. FCB.ASM:284-332. */
static int pf_is_term(uint8_t c)
{
    return c < 0x20u || pf_is_delim(c) || c == '.' || c == '"' || c == '/' ||
           c == '\\' || c == '[' || c == ']';
}

static uint8_t pf_upcase(uint8_t c)
{
    return (c >= 'a' && c <= 'z') ? (uint8_t)(c - 'a' + 'A') : c;
}

/* One byte of the command line, or a terminator if the guest page is not there.
   Reporting an unbacked byte as end-of-input is right: it stops the parse where
   the readable text stops instead of walking into whatever follows. */
static uint8_t pf_peek(uint32_t base, uint16_t si)
{
    uint8_t *p = x86_guest_ptr(base + si, 1);
    return p ? *p : 0;
}

/*
 * MUSTGETWORD (FCB.ASM:155-211): fill one field, then pad it with blanks.
 * `si` is advanced in place; `flag` accumulates the wildcard bit.
 */
static void pf_getword(uint32_t base, uint16_t *si, uint8_t *dst, unsigned n,
                       uint8_t *flag)
{
    unsigned i = 0;
    for (;;) {
        uint8_t c = pf_upcase(pf_peek(base, *si));
        if (pf_is_term(c))
            break;
        (*si)++;
        if (c == '*') {
            /* REP STOSB over the whole remainder, and keep consuming: the star
               eats the rest of the field and everything after it. */
            while (i < n)
                dst[i++] = '?';
            *flag |= 1u;
            continue;
        }
        if (c == '?')
            *flag |= 1u;                /* set even past the field -- see above */
        if (i < n)
            dst[i++] = c;
    }
    while (i < n)                       /* FILLNAM */
        dst[i++] = ' ';
}

static int dos_parse_filename(void)
{
    uint32_t *r = cpu_state_ptr->regs;
    uint8_t al = (uint8_t)r[0];
    uint32_t src_base = cpu_state_ptr->segs[3].base;     /* DS */
    uint32_t fcb_lin = cpu_state_ptr->segs[0].base + (uint16_t)r[7];  /* ES:DI */
    uint16_t si = (uint16_t)r[6];
    uint8_t fcb[16];

    /* The FCB is 16 bytes and DI is wherever the caller put it, so it can
       straddle a granule -- x86_guest_ptr() would refuse the span. Read, edit,
       write back; the copy helpers walk granules. A short read is a genuinely
       unbacked FCB and there is nothing honest to write into it. */
    if (x86_guest_copy_out(fcb, fcb_lin, sizeof(fcb)) != sizeof(fcb)) {
        fail(0x01);
        return 0;
    }

    /* Field defaults. Bits 1/2/3 mean "leave what is already there". */
    if (!(al & 0x02u))
        fcb[0] = 0;                     /* default drive */
    if (!(al & 0x04u))
        memset(fcb + 1, ' ', 8);
    if (!(al & 0x08u))
        memset(fcb + 9, ' ', 3);
    /* The undocumented pair MakeFcb always zeroes (FCB.ASM:81-84): cur_block
       and rec_size. DOSBox-X does the same in ClearBlockRecsize()
       (references/dosbox-x/src/dos/dos_classes.cpp:639-642) and labels it
       "Undocumented bonus work" -- so both references agree it is not optional. */
    memset(fcb + 12, 0, 4);

    /* Bit 0: strip blanks, then AT MOST ONE separator (FCB.ASM:85-90). */
    if (al & 0x01u) {
        while (pf_is_space(pf_peek(src_base, si)))
            si++;
        if (pf_is_delim(pf_peek(src_base, si)))
            si++;
    }
    /* SKPSPC: blanks are stripped again either way (FCB.ASM:91-92). */
    while (pf_is_space(pf_peek(src_base, si)))
        si++;

    uint8_t flag = 0;

    /* Drive. Only a non-terminator followed by ':' is one, and only then is
       anything consumed -- FCB.ASM:94-117 and the NODRV path at :118-120. */
    uint8_t c0 = pf_upcase(pf_peek(src_base, si));
    if (!pf_is_term(c0) && pf_peek(src_base, (uint16_t)(si + 1u)) == ':') {
        uint8_t d = (uint8_t)(c0 - '@');            /* 'A' -> 1 */
        if (d < 1u || d > 26u)
            flag = 0xFFu;                           /* BADDRV */
        fcb[0] = d;                 /* stored either way, as MakeFcb does */
        si = (uint16_t)(si + 2u);
    }

    /* GETWORD (FCB.ASM:147-150): a field that starts on a terminator is left
       exactly as the defaults above left it, and nothing is consumed. */
    if (!pf_is_term(pf_upcase(pf_peek(src_base, si))))
        pf_getword(src_base, &si, fcb + 1, 8, &flag);

    /* The extension is taken only after a literal '.' (FCB.ASM:126-137), and
       MUSTGETWORD rather than GETWORD: "FOO." blanks the extension. */
    if (pf_peek(src_base, si) == '.') {
        si++;
        pf_getword(src_base, &si, fcb + 9, 3, &flag);
    }

    if (x86_guest_copy_in(fcb_lin, fcb, sizeof(fcb)) != sizeof(fcb)) {
        fail(0x01);
        return 0;
    }

    x86_dos_parse_calls++;
    r[6] = (r[6] & 0xFFFF0000u) | si;               /* SI, as PARSE.ASM:57-59 */
    x86_set_al(flag);
    /* DOS does not document CF here and MakeFcb does not touch it; clearing it
       is what a successful call through our HLE must do, since the stub frame
       arrives with whatever the caller pushed. */
    ok_clear_cf();
    return 1;
}

/* --------------------------------------------------------------------------
 * INT 21h
 */

static void ok_clear_cf(void)   { x86_hle_set_cf(0); }
/* The last error code, for AH=59h (extended error information). DOS keeps it
   until the next failure; so does this. */
static uint16_t dos_ext_err;
static void fail(uint16_t code) { dos_ext_err = code; x86_set_ax(code); x86_hle_set_cf(1); }

/*
 * The file-call trace.
 *
 * It used to be a 32-slot WRAPPING ring of two words. That is the wrong shape
 * for the question it gets asked: a guest stuck in a loop overwrites the whole
 * ring with the loop body in milliseconds, and the call that ISSUED the handle
 * the loop is failing on -- the only interesting entry -- is always gone.
 * WOLF3D's 32 identical AH=42h slots said nothing about where its handle came
 * from, which is the entire question.
 *
 * So it SATURATES at DOS_FILE_LOG_SLOTS instead of wrapping, keeping the
 * PROLOGUE of the run, and `x86_dos_file_calls` counts every call whether it
 * was recorded or not. Writing 0 to `x86_dos_file_log_idx` from the host
 * re-arms it, so a later phase can be captured without a rebuild.
 *
 * Four words per slot, not two: a func/AX pair cannot answer "which handle",
 * and BX plus CX:DX is the difference between "the seek is broken" and "the
 * handle was never issued".
 *
 * 48 slots, not 96 (2026-10-17): the extra 768 B of .bss were RAM_EMU, which is
 * guest pager frames, and the full-size EGA card for Keen 4 needed them more.
 * The saturating prologue is what gets read (Monkey Island's whole startup
 * conversation fitted in its first nine entries); re-arm for a later phase.
 * 16, not 48 (2026-10-24): the [autoexec] program chain (`x86_dos_exec_next`,
 * AH=31h, INT 27h) and the PIT period restart cost pager frames; 512 B of debug log
 * buys them back.
 */
/* 7, not 16 (2026-12-02): the other 144 B of RAM_UC run the mouse driver's
   protected-mode handler call (x86_hle.c). Re-arm the log to see further. */
#define DOS_FILE_LOG_SLOTS 7
X86_UC_BSS(x86_dos_file_log) uint32_t x86_dos_file_log[DOS_FILE_LOG_SLOTS * 4];
uint32_t x86_dos_file_log_idx;
uint32_t x86_dos_file_calls;
char x86_dos_path_log[1][20];   /* 16 -> 8 (2026-10-17), -> 4 (2026-10-24), 32 -> 20 chars (2026-10-30), -> 2 (2026-11-04), -> 1 (2026-11-05): RAM_EMU */
static uint32_t dos_path_log_idx;

/* The MEMORY calls are traced too, but they are not FILE calls: they get a
   slot in the log and are NOT counted in x86_dos_file_calls, whose meaning
   other reports depend on. For these, slot+3 carries (ES << 16) | DX rather
   than CX:DX -- ES is the block for 49h/4Ah and DX is meaningless there, and
   "which block" is the whole question a failing resize loop asks. */
static int dos_func_is_mem(uint8_t f)
{
    return f == 0x48 || f == 0x49 || f == 0x4A;
}

static int dos_func_is_file(uint8_t f)
{
    switch (f) {
    case 0x0F: case 0x10: case 0x11: case 0x12: case 0x13: case 0x14:
    case 0x15: case 0x16: case 0x17: case 0x1A: case 0x21: case 0x22:
    case 0x23: case 0x27: case 0x28: case 0x29: case 0x2F:
    case 0x39: case 0x3A: case 0x3B: case 0x3C: case 0x3D: case 0x3E:
    case 0x3F: case 0x40: case 0x41: case 0x42: case 0x43: case 0x45:
    case 0x4B:                  /* EXEC opens a file, and the path log is the
                                   first thing asked for when one fails */
    case 0x46: case 0x47: case 0x4E: case 0x4F: case 0x56: case 0x57:
    case 0x5A: case 0x5B: case 0x68: case 0x6C:
        return 1;
    default:
        return 0;
    }
}

static void dos_log_path(const char *p)
{
    unsigned slot = 0;
    strncpy(x86_dos_path_log[slot], p, sizeof(x86_dos_path_log[0]) - 1);
    x86_dos_path_log[slot][sizeof(x86_dos_path_log[0]) - 1] = 0;
    dos_path_log_idx++;
}

static int dos_int21_dispatch(uint8_t func);

/*
 * THE DOS CONSOLE HANDS AN EXTENDED KEY OVER IN TWO READS. AH=01/06/07/08
 * return one byte; for a key with no ASCII (F1-F12, arrows, Home/End...) real
 * DOS returns 0 and keeps the scan code for the NEXT call. These returned only
 * the low byte, so the scan code was dropped and the program saw a bare 0 --
 * Monkey Island (EGA) reads its keys with AH=08, so F5 (save/load) did nothing.
 */
static uint8_t con_pending;

static int con_getc(uint8_t *ch)
{
    uint16_t key;
    if (con_pending) {
        *ch = con_pending;
        con_pending = 0;
        return 1;
    }
    if (!x86_kb_get(&key))
        return 0;
    *ch = (uint8_t)key;
    if (*ch == 0 || *ch == 0xE0) {              /* extended: scan code next */
        *ch = 0;
        con_pending = (uint8_t)(key >> 8);
    }
    return 1;
}

int x86_dos_int21(uint8_t func)
{
    int is_mem = dos_func_is_mem(func);
    if (!is_mem && !dos_func_is_file(func))
        return dos_int21_dispatch(func);

    if (!is_mem)
        x86_dos_file_calls++;
    if (x86_dos_file_log_idx >= DOS_FILE_LOG_SLOTS)
        return dos_int21_dispatch(func);

    unsigned slot = x86_dos_file_log_idx * 4;
    x86_dos_file_log[slot] =
        ((uint32_t)func << 8) | (uint8_t)(cpu_state_ptr->regs[0] & 0xFF);
    x86_dos_file_log[slot + 2] = (uint16_t)(cpu_state_ptr->regs[3] & 0xFFFF);
    x86_dos_file_log[slot + 3] = is_mem ?
        (((uint32_t)cpu_state_ptr->segs[0].sel << 16) |
         (uint16_t)(cpu_state_ptr->regs[2] & 0xFFFFu)) :
        (((uint32_t)(cpu_state_ptr->regs[1] & 0xFFFFu) << 16) |
         (uint16_t)(cpu_state_ptr->regs[2] & 0xFFFFu));
    int rc = dos_int21_dispatch(func);
    uint16_t *fl = x86_hle_flags_on_stack();
    x86_dos_file_log[slot + 1] =
        (uint32_t)((fl && (*fl & 1u)) ? 0x10000u : 0u) |
        (uint16_t)(cpu_state_ptr->regs[0] & 0xFFFF);
    x86_dos_file_log_idx++;
    return rc;
}

/* Terminate and stay resident: PARAS paragraphs of the program's block stay
   allocated (DOS clamps it to at least the 6 of the PSP); everything else ends
   as AH=4Ch, and the [autoexec] chain moves on to its next program. */
static int dos_tsr(uint16_t paras, uint8_t code)
{
    uint16_t largest = 0;
    (void)mcb_resize(psp_seg, paras < 6u ? 6u : paras, &largest);
    x86_dos_tsrs++;
    return dos_terminate((uint16_t)(0x0300u | code), 1);
}

/* INT 27h, the .COM form: DX is a BYTE count from the PSP (CS of a .COM). */
int x86_dos_int27(void)
{
    uint32_t bytes = (cpu_state_ptr->regs[2] & 0xFFFFu) + 15u;
    return dos_tsr((uint16_t)(bytes >> 4), 0);
}

/*
 * AH=3Bh, change directory. Was not handled at all: every chdir came back
 * "invalid function". Pinball Fantasies Deluxe's launchers CD into
 * \21STCENT\PFD (and the CD's \PFD\FANTASY) before running a table, and went
 * nowhere. "." and ".." are folded by dos_path_from_guest() (dos_path_fold). NOT in RAM_UC: that segment ends 2 KB short of a page, and these
 * 200 B pushed it over and cost the bonus pool a 4 KB page.
 */
static void dos_chdir(uint32_t lin)
{
    char path[64];
    dos_path_from_guest(lin, path, sizeof(path));    /* folds . and .. */
    dos_log_path(path);
    unsigned n = (unsigned)strlen(path);
    if (n >= sizeof(dos_cwd)) { fail(0x03); return; }
    const char *norm = path;
    FILINFO fno;
    if (n && (f_stat(norm, &fno) != FR_OK || !(fno.fattrib & AM_DIR))) {
        fail(0x03);                             /* path not found */
        return;
    }
    x86_dos_set_cwd(norm);
    ok_clear_cf();
}

/* --------------------------------------------------------------------------
 * FCB FILE I/O (AH=0Fh-16h, 21h-24h, 27h-28h).
 *
 * The DOS 1 interface: the caller names a file in a 37-byte File Control Block
 * at DS:DX and moves RECORDS through the DTA. Stunt Driver (1990) opens its
 * course files this way and, with every call answered "invalid function",
 * sat on its QUIZ COURSE screen. Layout and return codes follow
 * references/MS-DOS/v2.0/source/FCB.ASM and DOSBox-X's dos_files.cpp
 * (DOS_FCBOpen/Read/RandomRead...):
 *
 *   +00 drive (0 = default, 1 = A:)   +01 name[8]   +09 ext[3]
 *   +0C current block   +0E record size   +10 file size   +14 date  +16 time
 *   +18 8 reserved bytes -- DOS keeps its SFT index there, and so do we
 *   +20 current record (0-127 in the block)   +21 random record (3 or 4 B)
 *
 * An EXTENDED FCB is the same thing behind a 7-byte header that starts 0xFF.
 *
 * The handle lives in the reserved bytes as "FC", slot. A program may copy an
 * FCB or reuse one without closing it, so a stamp is only trusted if its slot
 * is still one an FCB opened; otherwise the file is reopened by NAME, which is
 * what the record calls need anyway.
 */

static uint32_t fcb_base(uint32_t lin)
{
    uint8_t b0 = 0;
    (void)x86_guest_copy_out(&b0, lin, 1);
    return b0 == 0xFF ? lin + 7u : lin;
}

static void fcb_set_al(uint8_t al)
{
    x86_set_ax((uint16_t)((cpu_state_ptr->regs[0] & 0xFF00u) | al));
}

/* "NAME.EXT" from the fixed fields, relative to the current directory. */
static void fcb_path(const uint8_t *fcb, char *out, unsigned max)
{
    unsigned i = 0;
    if (dos_cwd[0]) {
        for (unsigned j = 0; dos_cwd[j] && i < max - 2; j++)
            out[i++] = dos_cwd[j];
        out[i++] = '/';
    }
    for (unsigned j = 1; j <= 8 && fcb[j] != ' ' && i < max - 1; j++)
        out[i++] = (char)fcb[j];
    if (fcb[9] != ' ' && i < max - 1) {
        out[i++] = '.';
        for (unsigned j = 9; j <= 11 && fcb[j] != ' ' && i < max - 1; j++)
            out[i++] = (char)fcb[j];
    }
    out[i] = 0;
}

static unsigned fcb_recsize(const uint8_t *fcb)
{
    unsigned rs = fcb[0x0E] | (fcb[0x0F] << 8);
    return rs ? rs : 128u;
}

static uint32_t fcb_random(const uint8_t *fcb)
{
    uint32_t r = fcb[0x21] | (fcb[0x22] << 8) | ((uint32_t)fcb[0x23] << 16);
    if (fcb_recsize(fcb) < 64u)
        r |= (uint32_t)fcb[0x24] << 24;
    return r;
}

static void fcb_set_random(uint8_t *fcb, uint32_t r)
{
    fcb[0x21] = (uint8_t)r;
    fcb[0x22] = (uint8_t)(r >> 8);
    fcb[0x23] = (uint8_t)(r >> 16);
    if (fcb_recsize(fcb) < 64u)
        fcb[0x24] = (uint8_t)(r >> 24);
}

static uint32_t fcb_current(const uint8_t *fcb)
{
    return (uint32_t)(fcb[0x0C] | (fcb[0x0D] << 8)) * 128u + fcb[0x20];
}

static void fcb_set_current(uint8_t *fcb, uint32_t rec)
{
    fcb[0x0C] = (uint8_t)(rec >> 7);
    fcb[0x0D] = (uint8_t)(rec >> 15);
    fcb[0x20] = (uint8_t)(rec & 127u);
}

static void fcb_set_size(uint8_t *fcb, FSIZE_t sz)
{
    fcb[0x10] = (uint8_t)sz;         fcb[0x11] = (uint8_t)(sz >> 8);
    fcb[0x12] = (uint8_t)(sz >> 16); fcb[0x13] = (uint8_t)(sz >> 24);
}

/* The FIL behind an FCB: its stamped slot if that is still ours, else the
   file reopened by name into a fresh slot (and the FCB restamped). */
static FIL *fcb_file(uint8_t *fcb, int create)
{
    if (!create && fcb[0x18] == 'F' && fcb[0x19] == 'C' &&
        fcb[0x1A] < DOS_MAX_FILES &&
        dos_file_used[fcb[0x1A]] == DOS_SLOT_FAT &&
        (dos_fcb_slots & (1u << fcb[0x1A])))
        return &dos_files[fcb[0x1A]];
    char path[64];
    fcb_path(fcb, path, sizeof(path));
    dos_log_path(path);
    strncpy(x86_dos_last_path, path, sizeof(x86_dos_last_path) - 1);
    int slot = handle_alloc();
    if (slot < 0)
        return NULL;
    BYTE mode = create ? (FA_CREATE_ALWAYS | FA_READ | FA_WRITE)
                       : (FA_OPEN_EXISTING | FA_READ | FA_WRITE);
    FRESULT fr = f_open(&dos_files[slot], path, mode);
    if (fr != FR_OK && !create)
        fr = f_open(&dos_files[slot], path, FA_READ);   /* read-only medium */
    if (fr != FR_OK) {
        dos_file_used[slot] = 0;
        return NULL;
    }
    dos_fcb_slots |= (uint16_t)(1u << slot);
    fcb[0x18] = 'F'; fcb[0x19] = 'C'; fcb[0x1A] = (uint8_t)slot;
    return &dos_files[slot];
}

/* Move `count` records at record `rec` between the file and the DTA.
   Returns the DOS code -- 0 all moved, 1 nothing (EOF) or disk full, 3 a
   partial last record, read and zero-padded -- and the records moved. */
static uint8_t fcb_xfer(FIL *f, uint8_t *fcb, uint32_t rec, uint32_t count,
                        int write, uint32_t *moved)
{
    unsigned rs = fcb_recsize(fcb);
    uint32_t want = count * rs, done = 0;
    uint8_t buf[512];
    *moved = 0;
    if (f_lseek(f, (FSIZE_t)rec * rs) != FR_OK)
        return 1;
    while (done < want) {
        UINT chunk = (want - done > sizeof(buf)) ? sizeof(buf)
                                                 : (UINT)(want - done);
        UINT n = 0;
        if (write) {
            if (x86_guest_copy_out(buf, dta_lin + done, chunk) != chunk ||
                f_write(f, buf, chunk, &n) != FR_OK)
                n = 0;
        } else {
            if (f_read(f, buf, chunk, &n) != FR_OK)
                n = 0;
            if (n)
                (void)x86_guest_copy_in(dta_lin + done, buf, n);
        }
        done += n;
        if (n < chunk)
            break;
    }
    fcb_set_size(fcb, f_size(f));
    if (write) {
        *moved = done / rs;
        return done == want ? 0 : 1;
    }
    *moved = (done + rs - 1) / rs;
    if (done == want)
        return 0;
    if (done % rs == 0)
        return 1;
    /* The partial record is padded to its full length with zeros. */
    memset(buf, 0, sizeof(buf));
    for (uint32_t pad = rs - done % rs; pad; ) {
        uint32_t k = pad > sizeof(buf) ? sizeof(buf) : pad;
        (void)x86_guest_copy_in(dta_lin + done, buf, k);
        done += k;
        pad -= k;
    }
    return 3;
}

/*
 * FCB FindFirst / FindNext (AH=11h/12h). AL=00 and an unopened FCB for the
 * match in the DTA, or AL=FFh. Unanswered, AX came back as the "invalid
 * function" error, AL=01, which is neither: MicroProse's loader (Civilization,
 * Railroad Tycoon) checks its driver files this way, so Civilization took
 * "found" and ran into garbage, and Railroad Tycoon asked for Disk B.
 * The pattern is the FCB's own 11-byte field (AH=29h already turned '*' into
 * '?'), searched in the current directory, as DOS does.
 */
static int dos_fcb_find(uint8_t func)
{
    uint32_t raw = cpu_state_ptr->segs[3].base + (uint16_t)cpu_state_ptr->regs[2];
    uint8_t hdr[7] = { 0 };
    (void)x86_guest_copy_out(hdr, raw, 7);
    uint8_t ext = hdr[0] == 0xFF;

    if (func == 0x11) {
        uint8_t fcb[12];
        if (x86_guest_copy_out(fcb, ext ? raw + 7u : raw, 12) != 12) {
            fcb_set_al(0xFF);
            return 1;
        }
        if (dos_find_open) { f_closedir(&dos_find_dir); dos_find_open = 0; }
        if (f_opendir(&dos_find_dir, dos_cwd) != FR_OK) {
            fcb_set_al(0xFF);
            return 1;
        }
        dos_find_open = 1;
        dos_find_serial++;
        dos_find_fcb = ext ? 8 : 1;
        dos_find_attr = ext ? (uint8_t)(hdr[6] & (AM_HID | AM_SYS | AM_DIR)) : 0;
        for (unsigned i = 0; i < 11; i++)
            dos_find_pat[i] = (char)dos_up((char)fcb[1 + i]);
        {
            char path[64];
            fcb_path(fcb, path, sizeof(path));
            dos_log_path(path);
        }
    } else if (!dos_find_open || !dos_find_fcb) {
        fcb_set_al(0xFF);
        return 1;
    }
    if (!dos_find_step()) {
        f_closedir(&dos_find_dir);
        dos_find_open = 0;
        fcb_set_al(0xFF);
        return 1;
    }
    fcb_set_al(0x00);
    return 1;
}

/* The INT 21h side: one place that loads the FCB at DS:DX, runs the call and
   stores the FCB back. Returns 0 for a function this does not handle. */
static int dos_fcb_call(uint8_t func)
{
    uint32_t lin = fcb_base(cpu_state_ptr->segs[3].base +
                            (uint16_t)cpu_state_ptr->regs[2]);
    uint8_t fcb[37];
    if (x86_guest_copy_out(fcb, lin, sizeof(fcb)) != sizeof(fcb)) {
        fcb_set_al(0xFF);
        return 1;
    }
    uint8_t al = 0;
    uint32_t moved = 0;
    FIL *f;
    switch (func) {
    case 0x0F:                                  /* open */
    case 0x16:                                  /* create / truncate */
        f = fcb_file(fcb, func == 0x16);
        if (!f) { al = 0xFF; break; }
        if (fcb[0] == 0)
            fcb[0] = (uint8_t)(x86_dos_cur_drive + 1u);
        fcb[0x0C] = fcb[0x0D] = 0;              /* current block */
        fcb[0x0E] = 128; fcb[0x0F] = 0;         /* record size   */
        fcb_set_size(fcb, f_size(f));
        {
            char path[64];
            FILINFO fno;
            fcb_path(fcb, path, sizeof(path));
            if (f_stat(path, &fno) == FR_OK) {
                fcb[0x14] = (uint8_t)fno.fdate; fcb[0x15] = (uint8_t)(fno.fdate >> 8);
                fcb[0x16] = (uint8_t)fno.ftime; fcb[0x17] = (uint8_t)(fno.ftime >> 8);
            }
        }
        break;
    case 0x10:                                  /* close */
        if (fcb[0x18] == 'F' && fcb[0x19] == 'C' && fcb[0x1A] < DOS_MAX_FILES &&
            (dos_fcb_slots & (1u << fcb[0x1A])) &&
            dos_file_used[fcb[0x1A]] == DOS_SLOT_FAT) {
            f_close(&dos_files[fcb[0x1A]]);
            dos_file_used[fcb[0x1A]] = 0;
            dos_fcb_slots &= (uint16_t)~(1u << fcb[0x1A]);
        }
        fcb[0x18] = fcb[0x19] = 0;
        break;
    case 0x13: {                                /* delete */
        char path[64];
        fcb_path(fcb, path, sizeof(path));
        dos_log_path(path);
        al = f_unlink(path) == FR_OK ? 0 : 0xFF;
        break;
    }
    case 0x14:                                  /* sequential read  */
    case 0x15: {                                /* sequential write */
        f = fcb_file(fcb, 0);
        if (!f) { al = 1; break; }
        uint32_t rec = fcb_current(fcb);
        al = fcb_xfer(f, fcb, rec, 1, func == 0x15, &moved);
        fcb_set_current(fcb, rec + moved);
        break;
    }
    case 0x21:                                  /* random read  */
    case 0x22: {                                /* random write */
        f = fcb_file(fcb, 0);
        if (!f) { al = 1; break; }
        uint32_t rec = fcb_random(fcb);
        fcb_set_current(fcb, rec);
        al = fcb_xfer(f, fcb, rec, 1, func == 0x22, &moved);
        break;
    }
    case 0x23: {                                /* file size in records */
        char path[64];
        FILINFO fno;
        fcb_path(fcb, path, sizeof(path));
        dos_log_path(path);
        if (f_stat(path, &fno) != FR_OK) { al = 0xFF; break; }
        unsigned rs = fcb_recsize(fcb);
        fcb_set_random(fcb, (uint32_t)((fno.fsize + rs - 1) / rs));
        break;
    }
    case 0x24:                                  /* set random record */
        fcb_set_random(fcb, fcb_current(fcb));
        break;
    case 0x27:                                  /* random block read  */
    case 0x28: {                                /* random block write */
        uint16_t cx = (uint16_t)cpu_state_ptr->regs[1];
        f = fcb_file(fcb, 0);
        if (!f) { al = 1; x86_set_cx(0); break; }
        uint32_t rec = fcb_random(fcb);
        if (func == 0x28 && cx == 0) {          /* set the file's length */
            if (f_lseek(f, (FSIZE_t)rec * fcb_recsize(fcb)) != FR_OK ||
                f_truncate(f) != FR_OK)
                al = 1;
            fcb_set_size(fcb, f_size(f));
            break;
        }
        al = fcb_xfer(f, fcb, rec, cx, func == 0x28, &moved);
        x86_set_cx((uint16_t)moved);
        fcb_set_random(fcb, rec + moved);
        fcb_set_current(fcb, rec + moved);
        break;
    }
    default:
        return 0;
    }
    (void)x86_guest_copy_in(lin, fcb, sizeof(fcb));
    fcb_set_al(al);
    return 1;
}

/*
 * DUPLICATE HANDLES (AH=45h, AH=46h). A duplicate is another number for the
 * SAME open file -- one file pointer, as DOS shares one SFT entry -- so it is
 * an alias, resolved before the call reaches the handle code: `dos_alias[n]`
 * holds the handle it stands for, plus one. The file is closed for real only
 * when the last number for it goes: a close of the original while duplicates
 * live just retires that number (`dos_slot_dups` counts them, `dos_slot_gone`
 * remembers the original was closed). New numbers come from 21 up, past the
 * real slots (5..20) and below the device handles (0xF0+). Master of Orion
 * duplicates the handles it reads its LBX archives through; without these its
 * reads failed as invalid handles and it reported VORTEX.LBX corrupted.
 */
#define DOS_ALIAS_FIRST 21u
#define DOS_ALIAS_N     64u
static uint8_t dos_alias[DOS_ALIAS_N];
static uint8_t dos_slot_dups[DOS_MAX_FILES], dos_slot_gone[DOS_MAX_FILES];

static int dos_int21_raw(uint8_t func);

static void alias_reset(void)
{
    memset(dos_alias, 0, sizeof dos_alias);
    memset(dos_slot_dups, 0, sizeof dos_slot_dups);
    memset(dos_slot_gone, 0, sizeof dos_slot_gone);
}

static int handle_is_slot(uint16_t h)
{
    return h >= 5u && h - 5u < DOS_MAX_FILES && dos_file_used[h - 5u];
}

static int handle_valid(uint16_t h)
{
    return dos_handle_device(h) != DOS_DEV_NONE || handle_is_slot(h);
}

/* The real close of `t`, with BX pointing at it for the duration. */
static void close_real(uint16_t t)
{
    uint32_t save = cpu_state_ptr->regs[3], ax = cpu_state_ptr->regs[0];
    cpu_state_ptr->regs[3] = (save & ~0xFFFFu) | t;
    cpu_state_ptr->regs[0] = (ax & ~0xFF00u) | 0x3E00u;
    (void)dos_int21_raw(0x3E);
    cpu_state_ptr->regs[3] = save;
    cpu_state_ptr->regs[0] = ax;
}

/* Retire handle number `h`: an alias, or an original that still has some. */
static int alias_close(uint16_t h)
{
    if (h < DOS_ALIAS_N && dos_alias[h]) {
        uint16_t t = (uint16_t)(dos_alias[h] - 1u);
        dos_alias[h] = 0;
        if (handle_is_slot(t) && dos_slot_dups[t - 5u] && !--dos_slot_dups[t - 5u]
            && dos_slot_gone[t - 5u]) {
            dos_slot_gone[t - 5u] = 0;
            close_real(t);
        }
        return 1;
    }
    if (handle_is_slot(h) && dos_slot_dups[h - 5u]) {
        dos_slot_gone[h - 5u] = 1;      /* the duplicates keep it open */
        return 1;
    }
    return 0;
}

static int alias_add(uint16_t n, uint16_t t)
{
    if (n >= DOS_ALIAS_N)
        return 0;
    dos_alias[n] = (uint8_t)(t + 1u);
    if (handle_is_slot(t))
        dos_slot_dups[t - 5u]++;
    return 1;
}

static int dos_func_takes_handle(uint8_t f)
{
    return f == 0x3E || f == 0x3F || f == 0x40 || f == 0x42 || f == 0x44
        || f == 0x45 || f == 0x46 || f == 0x57 || f == 0x5C || f == 0x68;
}

static int dos_int21_dispatch(uint8_t func)
{
    uint32_t *r = cpu_state_ptr->regs;
    if (!dos_func_takes_handle(func))
        return dos_int21_raw(func);
    if (func == 0x44 && ((uint8_t)r[0] > 0x07u || (uint8_t)r[0] == 0x04u
                         || (uint8_t)r[0] == 0x05u))
        return dos_int21_raw(func);     /* the drive-number IOCTLs */

    const uint16_t h = (uint16_t)r[3];
    uint16_t t = (h < DOS_ALIAS_N && dos_alias[h]) ? (uint16_t)(dos_alias[h] - 1u) : h;
    /* A duplicate of 0-4 is a duplicate of the DEVICE, not of the number: a
       program saves stderr with 45h, points 2 at a log file with 46h and puts
       the saved one back with 46h -- which must reach the console, not
       whatever 2 has become meanwhile. */
    if (t < 5u)
        t = DOS_DEV_HANDLE(dos_handle_device(t));

    if (func == 0x3E) {
        if (alias_close(h)) { ok_clear_cf(); return 1; }
        return dos_int21_raw(func);
    }
    if (func == 0x45 || func == 0x46) {
        if (!handle_valid(t) || (h == t && handle_is_slot(h) && dos_slot_gone[h - 5u])) {
            fail(0x06);
            return 1;
        }
        uint16_t n = (uint16_t)r[1];
        if (func == 0x45) {
            for (n = DOS_ALIAS_FIRST; n < DOS_ALIAS_N && dos_alias[n]; n++)
                ;
            if (n >= DOS_ALIAS_N) { fail(0x04); return 1; }   /* too many open */
        } else {
            if (n == t || n == h) { ok_clear_cf(); return 1; }
            if (n >= DOS_ALIAS_N) { fail(0x06); return 1; }
            if (!alias_close(n) && handle_is_slot(n))
                close_real(n);          /* CX was open: DOS closes it first */
        }
        alias_add(n, t);
        if (func == 0x45)
            x86_set_ax(n);
        ok_clear_cf();
        return 1;
    }
    if (!(h < DOS_ALIAS_N && dos_alias[h]))
        return dos_int21_raw(func);     /* not a duplicate: untouched */
    r[3] = (r[3] & ~0xFFFFu) | t;
    int rc = dos_int21_raw(func);
    r[3] = (r[3] & ~0xFFFFu) | h;
    return rc;
}

/* The United States, DOS 3+ country-information layout: AH=38h returns it
   and AH=65h AL=01h returns it after a 7-byte header. The case-map routine
   (uppercase for characters >= 80h) is the bare RETF at the end of the XMS
   entry stub: it leaves AL as it is. */
static const uint8_t dos_country_us[34] = {
    0, 0,  '$', 0, 0, 0, 0,  ',', 0,  '.', 0,  '-', 0,  ':', 0,
    0, 2, 0,
    X86_XMS_ENTRY_OFF + 3u, 0, (uint8_t)X86_DOS_STUB_SEG, 0,
    ',', 0,
};

/* The drive parameter block AH=1Fh/32h return and whose media byte AH=1Bh/1Ch
   point at, in the 48 bytes between the shell PSP and the HLE stubs. One
   block answers for every letter, as the rest of this DOS does. */
#define DOS_DPB_SEG   0x005Du
#define DOS_DPB_BYTES 0x21u
_Static_assert((SHELL_PSP_SEG << 4) + SHELL_PSP_BYTES <= (DOS_DPB_SEG << 4),
               "the DPB must sit above the shell PSP");
_Static_assert((DOS_DPB_SEG << 4) + DOS_DPB_BYTES <= (X86_DOS_STUB_SEG << 4),
               "the DPB must sit below the HLE stub block");

/* Build the DPB (DOS 4+ layout) from the mounted volume; 0 if unmounted. The
   16-bit cluster counts are scaled as AH=36h scales them, so the bytes stay
   right. Also returns sectors per cluster and the cluster count for 1Bh. */
static int dos_dpb_build(uint32_t *spc_out, uint32_t *total_out)
{
    FATFS *fs;
    DWORD nfree = 0;
    uint8_t *p = x86_guest_ptr((uint32_t)DOS_DPB_SEG << 4, DOS_DPB_BYTES);
    if (!p || f_getfree("", &nfree, &fs) != FR_OK)
        return 0;
    uint32_t spc = fs->csize, total = fs->n_fatent - 2u, freec = nfree;
    while ((total > 0xFFFEu || freec > 0xFFFFu) && spc < 0x80u) {
        spc <<= 1; total >>= 1; freec >>= 1;
    }
    if (total > 0xFFFEu) total = 0xFFFEu;
    unsigned shift = 0;
    while ((1u << shift) < spc) shift++;
    memset(p, 0, DOS_DPB_BYTES);
    p[0x00] = x86_dos_cur_drive;
    p[0x02] = 0x00; p[0x03] = 0x02;             /* 512 bytes a sector */
    p[0x04] = (uint8_t)(spc - 1u);
    p[0x05] = (uint8_t)shift;
    p[0x06] = (uint8_t)fs->fsize; p[0x07] = 0;  /* not exact; nothing reads it */
    p[0x08] = fs->n_fats;
    p[0x09] = (uint8_t)fs->n_rootdir; p[0x0A] = (uint8_t)(fs->n_rootdir >> 8);
    p[0x0D] = (uint8_t)(total + 1u); p[0x0E] = (uint8_t)((total + 1u) >> 8);
    p[0x0F] = (uint8_t)fs->fsize; p[0x10] = (uint8_t)(fs->fsize >> 8);
    p[0x17] = x86_dos_cur_drive < 2u ? 0xF0 : 0xF8;   /* media: floppy / fixed */
    p[0x18] = 0xFF;                             /* not accessed yet */
    p[0x19] = p[0x1A] = p[0x1B] = p[0x1C] = 0xFF;      /* no next DPB */
    p[0x1F] = (uint8_t)freec; p[0x20] = (uint8_t)(freec >> 8);
    *spc_out = spc;
    *total_out = total;
    return 1;
}

static uint8_t dos_verify;                  /* AH=2Eh / 54h */

/* --------------------------------------------------------------------------
 * Functions brought in from the DOSBox-X coverage audit (docs/auditoria-dosbox.md,
 * priority 1). Each answers what DOSBox-X answers, translated to FatFs.
 */

/* A FatFs result as a DOS error code. */
static uint16_t dos_fr_err(FRESULT fr)
{
    switch (fr) {
    case FR_NO_FILE:  return 0x02;
    case FR_NO_PATH:
    case FR_INVALID_NAME: return 0x03;
    case FR_EXIST:    return 0x50;
    case FR_DENIED:
    case FR_WRITE_PROTECTED: return 0x05;
    default:          return 0x05;
    }
}

/* Open PATH into a fresh handle with MODE; on failure the DOS error is set
   (FR_EXIST becomes 50h only when EXIST_ERR says so) and -1 returned. */
static int dos_open_new(const char *path, BYTE mode, uint16_t exist_err)
{
    int slot = handle_alloc();
    if (slot < 0) { fail(0x04); return -1; }
    FRESULT fr = f_open(&dos_files[slot], path, mode);
    if (fr != FR_OK) {
        dos_file_used[slot] = 0;
        fail(fr == FR_EXIST ? exist_err : dos_fr_err(fr));
        return -1;
    }
    return slot + 5;
}

/* The date and time in an open file's directory entry. FatFs keeps where the
   entry is (dir_sect, and dir_ptr's offset in the window), not the entry: the
   window has moved on since the open, so the sector is read again unless it
   is still the one in the window. */
static int dos_file_stamp(FIL *f, uint16_t *t, uint16_t *d)
{
    FATFS *fs = f->obj.fs;
    uint8_t sec[FF_MAX_SS];
    const uint8_t *e;
    if (!fs || !f->dir_ptr)
        return 0;
    uint32_t off = (uint32_t)(f->dir_ptr - fs->win);
    if (off > FF_MAX_SS - 32u)
        return 0;
    if (fs->winsect == f->dir_sect) {
        e = fs->win + off;
    } else {
        if (disk_read(fs->pdrv, sec, f->dir_sect, 1) != RES_OK)
            return 0;
        e = sec + off;
    }
    *t = (uint16_t)(e[22] | (e[23] << 8));
    *d = (uint16_t)(e[24] | (e[25] << 8));
    return 1;
}

static int dos_int21_raw(uint8_t func)
{
    uint32_t *r = cpu_state_ptr->regs;
    uint16_t dx = (uint16_t)r[2];
    uint16_t cx = (uint16_t)r[1];
    uint16_t bx = (uint16_t)r[3];

    /* Drive D: when the title has a CD image (x86_cd.c): its paths, its
       handles and its drive number are answered there, everything else here. */
    if (x86_cd_letter && x86_cd_int21(func))
        return 1;

    switch (func) {
    case 0x0F: case 0x10: case 0x13: case 0x14: case 0x15: case 0x16:
    case 0x21: case 0x22: case 0x23: case 0x24: case 0x27: case 0x28:
        return dos_fcb_call(func);
    case 0x11: case 0x12:
        return dos_fcb_find(func);
    case 0x00:
        return x86_dos_terminate_code(0);
    case 0x4C:
        /* AL is the return code, and it is the whole point of AH=4Dh below:
           a parent that EXECs a child reads it to find out whether the child
           worked. Discarding it here made 4Dh unimplementable. */
        return x86_dos_terminate_code((uint16_t)(r[0] & 0xFFu));

    case 0x4B:                                  /* EXEC */
        return dos_exec_child();

    case 0x31:                                  /* terminate and stay resident */
        return dos_tsr(dx, (uint8_t)r[0]);

#if X86_DOS_EXEC
    case 0x4D:                                  /* get child return code */
        /* AH is the exit TYPE (0 = a normal AH=4Ch), AL the code. DOS returns
           it ONCE and then forgets it, so a second AH=4Dh reports 0 -- a
           parent that polls must not see the same child exit twice. */
        x86_set_ax(dos_ret_code);
        dos_ret_code = 0;
        ok_clear_cf();
        return 1;
#endif

    case 0x02:                                  /* character output */
        x86_video_teletype((uint8_t)dx);
        return 1;

    /*
     * The console family. AH=06h in particular: a program that wants to write
     * without DOS interpreting control characters uses it instead of AH=02h or
     * AH=09h, and TOPBENCH prints its entire report through it. Unanswered, it
     * printed nothing at all and the screen stayed at 80x25 of spaces.
     *
     * DL=0xFF makes AH=06h an INPUT call, and it must NOT block: ZF reports
     * whether a character was there. The genuinely blocking forms return 2,
     * which rewinds the INT so it re-executes on the next slice -- blocking
     * inside the service would stop the frame loop and with it the input that
     * would satisfy it.
     */
    case 0x06: {                                /* direct console I/O */
        uint8_t ch;
        if ((dx & 0xFFu) != 0xFFu) {
            x86_video_teletype((uint8_t)dx);
            return 1;
        }
        if (con_getc(&ch)) {
            x86_set_al(ch);
            x86_hle_set_zf(0);
        } else {
            x86_set_al(0);
            x86_hle_set_zf(1);
        }
        return 1;
    }
    case 0x01:                                  /* input, echoed */
    case 0x07:                                  /* direct input, no echo */
    case 0x08: {                                /* input, no echo */
        uint8_t ch;
        if (!con_getc(&ch))
            return 2;                           /* nothing yet: retry */
        x86_set_al(ch);
        if (func == 0x01 && ch)
            x86_video_teletype(ch);
        return 1;
    }
    case 0x0B: {                                /* input status */
        uint16_t key;
        x86_set_al((con_pending || x86_kb_peek(&key)) ? 0xFF : 0x00);
        return 1;
    }
    case 0x0C:                                  /* flush, then input */
        con_pending = 0;
        return 1;

    case 0x09: {                                /* $-terminated string */
        uint32_t lin = cpu_state_ptr->segs[3].base + dx;
        for (unsigned i = 0; i < 4096; i++) {
            uint8_t *p = x86_guest_ptr(lin + i, 1);
            if (!p || *p == '$')
                break;
            x86_video_teletype(*p);
        }
        return 1;
    }

    case 0x1A:                                  /* set DTA */
        dta_lin = cpu_state_ptr->segs[3].base + dx;
        return 1;
    case 0x2F:                                  /* get DTA */
        /* ES:BX, not BX alone. The old form returned the bottom NIBBLE of the
           linear address and nothing else, so a program that saved the DTA and
           restored it later pointed at ES:000x -- the interrupt vector table
           of whatever segment ES held. */
        x86_set_bx((uint16_t)(dta_lin & 0x0F));
        uint16_t dseg = (uint16_t)((dta_lin >> 4) & 0xFFFFu);
        cpu_state_ptr->segs[0].sel = dseg;      /* ES */
        cpu_state_ptr->segs[0].base = SEG(dseg);
        return 1;

    case 0x25: {                                /* set interrupt vector */
        uint8_t *ivt = x86_guest_ptr((uint32_t)(uint8_t)r[0] * 4u, 4);
        if (ivt) {
            ivt[0] = (uint8_t)dx;
            ivt[1] = (uint8_t)(dx >> 8);
            ivt[2] = (uint8_t)cpu_state_ptr->segs[3].sel;
            ivt[3] = (uint8_t)(cpu_state_ptr->segs[3].sel >> 8);
        }
        return 1;
    }
    case 0x35: {                                /* get interrupt vector */
        uint8_t *ivt = x86_guest_ptr((uint32_t)(uint8_t)r[0] * 4u, 4);
        if (ivt) {
            x86_set_bx((uint16_t)(ivt[0] | (ivt[1] << 8)));
            uint16_t seg = (uint16_t)(ivt[2] | (ivt[3] << 8));
            cpu_state_ptr->segs[0].sel = seg;           /* ES */
            cpu_state_ptr->segs[0].base = SEG(seg);
        }
        return 1;
    }

    case 0x52:                                  /* get list of lists */
        return dos_sysvars();
    case 0x34: {                                /* InDOS flag address */
        /* ES:BX -> InDOS, the critical-error flag the byte before it (DOS
           3.1+): the last two bytes of the SysVars block, past anything
           AH=52h fills, and always 0 -- a program asking is never inside
           us. Simon the Sorcerer 2 asks once its timer is running. */
        uint8_t *f = x86_guest_ptr(SEG(SYSVARS_SEG) + 0x6Eu, 2);
        if (f) { f[0] = 0; f[1] = 0; }
        cpu_state_ptr->segs[0].sel  = SYSVARS_SEG;  /* ES */
        cpu_state_ptr->segs[0].base = SEG(SYSVARS_SEG);
        x86_set_bx(0x6Fu);
        return 1;
    }
    case 0x29:                                  /* parse filename into FCB */
        return dos_parse_filename();

    case 0x50:                                  /* set PSP */
        /* A loader that builds its own process (AH=55h, then this) makes the
           child current so that the child's AH=4Ch ends the CHILD. */
        psp_seg = bx;
        return 1;

    case 0x55: {                                /* create child PSP at DX */
        /* A copy of the current PSP, made the child of it: parent link,
           INT 22h-24h as they are now, SI as the memory top, its own JFT
           pointer -- and current, as DOS 3+ leaves it. */
        uint8_t p[256];
        if (x86_guest_copy_out(p, SEG(psp_seg), 256) != 256)
            return 1;
        (void)x86_guest_copy_out(p + 0x0A, 0x88u, 12);
        p[0x02] = (uint8_t)r[6];         p[0x03] = (uint8_t)(r[6] >> 8);
        p[0x16] = (uint8_t)psp_seg;      p[0x17] = (uint8_t)(psp_seg >> 8);
        p[0x34] = 0x18;                  p[0x35] = 0;
        p[0x36] = (uint8_t)dx;           p[0x37] = (uint8_t)(dx >> 8);
        (void)x86_guest_copy_in(SEG(dx), p, 256);
        psp_seg = dx;
        return 1;
    }

    case 0x51:                                  /* get PSP (undocumented) */
    case 0x62:                                  /* get PSP */
        /* The running program's PSP segment in BX. Unanswered, this was the
           invalid-function path: Risky Woods asks it right after "comenzar a
           Jugar", got AX=1 back as a PSP and went straight to its exit text. */
        x86_set_bx(psp_seg);
        return 1;

    case 0x33: {                                /* Ctrl-Break flag, boot drive, true version */
        /* DOS/4GW (Dark Forces) asks this while it starts; unanswered it got
           CF=1 AX=1 back. AL=00 get / 01 set / 02 exchange the break flag (we
           keep none: always "off"), 05 the boot drive (C: = 3), 06 the true
           version: 5.00, revision 0, DOS not in the HMA. */
        uint8_t al = (uint8_t)cpu_state_ptr->regs[0];
        uint32_t *rd = &cpu_state_ptr->regs[2];          /* EDX */
        if (al <= 2u)
            *rd &= ~0xFFu;                               /* DL = 0 */
        else if (al == 5u)
            *rd = (*rd & ~0xFFu) | 3u;                   /* DL = C: */
        else if (al == 6u) {
            x86_set_bx(0x0005);
            *rd &= ~0xFFFFu;
        } else {
            x86_set_ax(0x33FFu);                          /* AL=FF: bad subfunction */
        }
        return 1;
    }

    case 0x30:                                  /* DOS version 5.00 */
        x86_set_ax(0x0005);
        x86_set_bx(0);
        x86_set_cx(0);
        return 1;

    case 0x2C: {                                /* get time */
        /* From the BIOS tick count, which the frame loop advances in guest
           time, plus noon so a game sees a plausible clock. It used to be a
           constant 12:00:00.00, so a program that waits for the seconds or
           hundredths to change -- a common DOS delay and benchmark idiom --
           would wait for ever. 1099/200 = 5.495 cs a tick. */
        const uint8_t *t = (const uint8_t *)x86_guest_ptr(0x46C, 4);
        uint32_t cs = t ? (uint32_t)(t[0] | (t[1] << 8) | (t[2] << 16)) * 1099u / 200u : 0;
        cs += 12u * 360000u;
        x86_set_cx((uint16_t)((((cs / 360000u) % 24u) << 8) | ((cs / 6000u) % 60u)));
        x86_set_dx((uint16_t)((((cs / 100u) % 60u) << 8) | (cs % 100u)));
        return 1;
    }
    case 0x2A:                                  /* get date */
        x86_set_cx(1990);
        x86_set_dx(0x0101);
        return 1;

    /* ---- memory ---------------------------------------------------- */
    case 0x48: {                                /* allocate */
        uint16_t largest = 0;
        uint16_t seg = (dos_strategy & 3u)
            ? mcb_alloc_fit(bx, psp_seg ? psp_seg : MCB_OWNER_DOS, &largest,
                            (dos_strategy & 3u) == 1u ? 1u : 2u)
            : mcb_alloc(bx, psp_seg, &largest);
        if (seg) {
            x86_set_ax(seg);
            ok_clear_cf();
        } else {
            x86_set_bx(largest);
            fail(0x08);
        }
        return 1;
    }
    case 0x49:                                  /* free */
        if (mcb_free(cpu_state_ptr->segs[0].sel))
            ok_clear_cf();
        else
            fail(0x09);
        return 1;
    case 0x4A: {                                /* resize */
        uint16_t largest = 0;
        if (mcb_resize(cpu_state_ptr->segs[0].sel, bx, &largest)) {
            ok_clear_cf();
        } else {
            x86_set_bx(largest);
            fail(0x08);
        }
        return 1;
    }
    case 0x58: {                                /* allocation strategy / UMB link */
        /* Frankie Jones 3D (DJGPP + CWSDPMI) asks this as it starts; the
           invalid-function answer made it quit after 45,000 instructions.
           There are no upper memory blocks here; the strategy is honoured
           by 48h (see dos_strategy) and the UMB link reads back "not linked"
           -- exactly a DOS 5 without DOS=UMB.
           AL=00 get strategy, 01 set (BX), 02 get UMB link, 03 set (BX). */
        uint8_t al = (uint8_t)cpu_state_ptr->regs[0];
        if (al == 0u) {
            x86_set_ax(dos_strategy);
        } else if (al == 1u) {
            dos_strategy = bx;
        } else if (al == 2u) {
            x86_set_ax(0);                      /* AL = 0: UMBs not linked */
        } else if (al == 3u) {
            if (bx) { fail(0x01); return 1; }   /* linking needs UMBs: none */
        } else {
            fail(0x01);
            return 1;
        }
        ok_clear_cf();
        return 1;
    }

    /* ---- files ------------------------------------------------------ */
    /*
     * AH=3Ch, create/truncate. TOPBENCH's full-screen UI opens a stream and
     * dies without one: unanswered, the default arm below reported "invalid
     * function", which Borland's runtime prints as `Runtime error 001` -- and
     * the half-drawn screen behind that message is what looked like a broken
     * renderer.
     *
     * CX carries the file attributes; nothing here has an attribute to store,
     * so it is ignored deliberately rather than by omission.
     */
    case 0x3C: {                                /* create / truncate */
        char path[64];
        dos_path_from_guest(cpu_state_ptr->segs[3].base + dx, path,
                            sizeof(path));
        strncpy(x86_dos_last_path, path, sizeof(x86_dos_last_path) - 1);
        dos_log_path(path);
        int dev = dos_name_is_device(path);
        if (dev) {
            x86_set_ax(DOS_DEV_HANDLE(dev));
            ok_clear_cf();
            return 1;
        }
        int slot = handle_alloc();
        if (slot < 0) { fail(0x04); return 1; }
        if (f_open(&dos_files[slot], path,
                   FA_CREATE_ALWAYS | FA_READ | FA_WRITE) != FR_OK) {
            dos_file_used[slot] = 0;
            fail(0x05);                         /* access denied */
            return 1;
        }
        x86_set_ax((uint16_t)(slot + 5));
        ok_clear_cf();
        return 1;
    }
    case 0x3D: {                                /* open */
        char path[64];
        dos_path_from_guest(cpu_state_ptr->segs[3].base + dx, path,
                            sizeof(path));
        strncpy(x86_dos_last_path, path, sizeof(x86_dos_last_path) - 1);
        dos_log_path(path);
        int dev = dos_name_is_device(path);
        if (dev) {
            x86_set_ax(DOS_DEV_HANDLE(dev));
            ok_clear_cf();
            return 1;
        }
        int slot = handle_alloc();
        if (slot < 0) { fail(0x04); return 1; }
        BYTE mode = ((uint8_t)r[0] & 3) == 0 ? FA_READ : FA_READ | FA_WRITE;
        if (f_open(&dos_files[slot], path, mode) != FR_OK) {
            dos_file_used[slot] = 0;
            fail(0x02);
            return 1;
        }
        x86_set_ax((uint16_t)(slot + 5));
        ok_clear_cf();
        return 1;
    }
    case 0x44:                                  /* IOCTL */
        /* AL=00 get device information. A program asks this about its own
           stdout to find out whether it is talking to the console or to a
           redirected file, and TOPBENCH asks it before deciding how to report.
           Unanswered, it read whatever DX happened to hold and went off into
           memory it does not own.
           Handles 0-2 are the console: 0x80D3 is what a real DOS returns for
           CON (character device, is-stdin, is-stdout, special). Anything else
           is one of our FatFs handles, i.e. a file on drive A. */
        switch ((uint8_t)(r[0] & 0xFF)) {
        case 0x00:
            /* EMMXXXX0 is a character device but it is NOT the console: it is
               neither stdin nor stdout, and a program that believed it was
               would write its output into the memory manager. 0x80C0 is a
               plain character device with the EOF and "not a disk file" bits,
               which is what a real EMM's header attribute translates to. */
            if (dos_handle_device(bx) == DOS_DEV_EMS)
                x86_set_dx(0x80C0);
            else if (dos_handle_device(bx))
                x86_set_dx(0x80D3);
            else if (handle_get(bx))
                x86_set_dx(0x0000);             /* file, drive A, not a device */
            else { fail(0x06); return 1; }
            x86_set_ax((uint16_t)(cpu_state_ptr->regs[2] & 0xFFFF));
            ok_clear_cf();
            return 1;
        case 0x01:                              /* set device information */
            ok_clear_cf();
            return 1;
        case 0x06:                              /* input status */
        case 0x07: {                            /* output status */
            /* AL=FFh ready, 00h not. A device is always ready here (the
               console's input queue is not consulted: a program polls
               AH=0Bh for that); a file is ready for input until its end.
               Master of Orion's EMS probe opens EMMXXXX0 and requires 4407h
               to answer FFh -- refused, it decided there was no EMS. */
            uint8_t st = 0xFF;
            if (!dos_handle_device(bx)) {
                FIL *f = handle_get(bx);
                if (!f) { fail(0x06); return 1; }
                if ((r[0] & 0xFF) == 0x06 && f_eof(f))
                    st = 0x00;
            }
            x86_set_al(st);
            ok_clear_cf();
            return 1;
        }
        case 0x08:                              /* block device removable? */
            /* AX=0 removable, 1 fixed: the floppy letters are removable. */
            x86_set_ax(((uint8_t)bx == 1 || (uint8_t)bx == 2
                        || ((uint8_t)bx == 0 && x86_dos_cur_drive < 2u)) ? 0 : 1);
            ok_clear_cf();
            return 1;
        case 0x09:                              /* block device remote? */
            x86_set_dx(0x0000);                 /* local */
            ok_clear_cf();
            return 1;
        case 0x0A:                              /* handle remote? */
            x86_set_dx(0x0000);
            ok_clear_cf();
            return 1;
        case 0x0B:                              /* sharing retry count */
            ok_clear_cf();
            return 1;
        case 0x0E:                              /* logical drive map */
            x86_set_al(0);                      /* one letter per drive */
            ok_clear_cf();
            return 1;
        default:
            fail(0x01);                         /* invalid function */
            return 1;
        }
    case 0x3E: {                                /* close */
        if (dos_handle_device(bx)) { ok_clear_cf(); return 1; }
        FIL *f = handle_get(bx);
        if (!f) { fail(0x06); return 1; }
        f_close(f);
        dos_file_used[bx - 5] = 0;
        ok_clear_cf();
        return 1;
    }
    case 0x3F: {                                /* read */
        int dev = dos_handle_device(bx);
        if (dev == DOS_DEV_NUL) {               /* always at end of file */
            x86_set_ax(0);
            ok_clear_cf();
            return 1;
        }
        if (dev == DOS_DEV_CON) {
            /* The console, one line at a time. Blocking here would stop the
               frame loop and with it the keyboard that would satisfy the
               read, so an empty queue rewinds the INT instead (return 2). */
            uint32_t lin = cpu_state_ptr->segs[3].base + dx;
            uint16_t key;
            uint32_t n = 0;
            while (n < cx) {
                if (!x86_kb_peek(&key))
                    break;
                x86_kb_get(&key);
                uint8_t c = (uint8_t)key;
                if (c == 0x0D) c = 0x0A;
                x86_video_teletype(c);          /* DOS echoes a console read */
                if (x86_guest_copy_in(lin + n, &c, 1) != 1)
                    break;
                n++;
                if (c == 0x0A)
                    break;
            }
            if (n == 0 && cx)
                return 2;
            x86_set_ax((uint16_t)n);
            ok_clear_cf();
            return 1;
        }
        FIL *f = handle_get(bx);
        if (!f) { fail(0x06); return 1; }
        uint32_t lin = cpu_state_ptr->segs[3].base + dx;
        uint32_t total = 0;
        while (total < cx) {
            uint8_t buf[512];
            UINT want = (cx - total > sizeof(buf)) ? sizeof(buf)
                                                   : (UINT)(cx - total);
            UINT n = 0;
            if (f_read(f, buf, want, &n) != FR_OK || n == 0)
                break;
            if (x86_guest_copy_in(lin + total, buf, n) != n)
                break;
            total += n;
        }
        x86_set_ax((uint16_t)total);
        ok_clear_cf();
        return 1;
    }
    case 0x40: {                                /* write */
        int dev = dos_handle_device(bx);
        if (dev) {
            uint32_t lin = cpu_state_ptr->segs[3].base + dx;
            if (dev == DOS_DEV_CON) {
                for (uint32_t i = 0; i < cx; i++) {
                    uint8_t *p = x86_guest_ptr(lin + i, 1);
                    if (!p)
                        break;
                    x86_video_teletype(*p);
                }
            }
            x86_set_ax(cx);                     /* a sink accepts everything */
            ok_clear_cf();
            return 1;
        }
        FIL *f = handle_get(bx);
        if (!f) { fail(0x06); return 1; }
        uint32_t lin = cpu_state_ptr->segs[3].base + dx;
        uint32_t total = 0;
        while (total < cx) {
            uint8_t buf[512];
            uint32_t want = (cx - total > sizeof(buf)) ? sizeof(buf)
                                                       : (cx - total);
            uint32_t got = x86_guest_copy_out(buf, lin + total, want);
            if (!got) break;
            UINT n = 0;
            if (f_write(f, buf, got, &n) != FR_OK || n == 0)
                break;
            total += n;
        }
        x86_set_ax((uint16_t)total);
        ok_clear_cf();
        return 1;
    }
    /*
     * AH=43h, get/set file attributes -- MEASURED as what stopped TOPBENCH.
     * Its file log read 3Ch/40h/3Eh (create, write, close its own log) and then
     * 43h AL=00 on DATABASE.INI, which the default arm answered with CF set and
     * AX=1 "invalid function". A program cannot tell that from "no such file",
     * so it reported its data file as unreadable and never issued the 3Dh that
     * would have opened it. The open path was never reached, let alone broken.
     *
     * FatFs is FF_USE_CHMOD=0, so SET is accepted for a file that exists and
     * changes nothing: refusing it would break a program that merely clears the
     * archive bit, and the attribute has no meaning on a read-back of the .dsk.
     */
    case 0x43: {                                /* get / set file attributes */
        char path[64];
        dos_path_from_guest(cpu_state_ptr->segs[3].base + dx, path,
                            sizeof(path));
        dos_log_path(path);
        strncpy(x86_dos_last_path, path, sizeof(x86_dos_last_path) - 1);
        if (dos_name_is_device(path)) {         /* devices have no directory */
            x86_set_cx(0x0040);                 /* AM_ARC-ish: "just a file" */
            ok_clear_cf();
            return 1;
        }
        FILINFO fno;
        if (f_stat(path, &fno) != FR_OK) { fail(0x02); return 1; }
        if (((uint8_t)r[0] & 0xFF) == 0x00)
            x86_set_cx(fno.fattrib);
        ok_clear_cf();
        return 1;
    }

    case 0x3B:                                  /* change directory */
        dos_chdir(cpu_state_ptr->segs[3].base + dx);
        return 1;

    case 0x41: {                                /* delete file */
        char path[64];
        dos_path_from_guest(cpu_state_ptr->segs[3].base + dx, path,
                            sizeof(path));
        dos_log_path(path);
        if (f_unlink(path) != FR_OK) { fail(0x02); return 1; }
        ok_clear_cf();
        return 1;
    }
    case 0x56: {                                /* rename */
        char from[64], to[64];
        dos_path_from_guest(cpu_state_ptr->segs[3].base + dx, from,
                            sizeof(from));
        dos_path_from_guest(cpu_state_ptr->segs[0].base +
                            (uint16_t)cpu_state_ptr->regs[7], to, sizeof(to));
        if (f_rename(from, to) != FR_OK) { fail(0x02); return 1; }
        ok_clear_cf();
        return 1;
    }

    /*
     * FindFirst / FindNext. Old tools reach their data files through these as
     * often as through 3Dh -- a wildcard is how a program discovers what is on
     * the disk at all -- and unanswered they look exactly like an empty floppy.
     */
    case 0x4E: {                                /* find first */
        char path[64];
        dos_path_from_guest(cpu_state_ptr->segs[3].base + dx, path,
                            sizeof(path));
        dos_log_path(path);
        strncpy(x86_dos_last_path, path, sizeof(x86_dos_last_path) - 1);

        /* Split the directory off the pattern and search THAT directory. It
           used to be the root whatever the path said, so "C:\\DARK\\*.*"
           listed the root and "C:\\DARK\\LFD" was never found -- Dark Forces
           looks its LFD directory up that way (2026-11-06). */
        char *stem = path;
        for (char *q = path; *q; q++)
            if (*q == '\\' || *q == '/')
                stem = q + 1;
        char dir[64];
        unsigned dl = (unsigned)(stem - path);
        if (dl) dl--;                           /* drop the separator */
        memcpy(dir, path, dl);
        dir[dl] = 0;

        if (dos_find_open) { f_closedir(&dos_find_dir); dos_find_open = 0; }
        if (f_opendir(&dos_find_dir, dir) != FR_OK) { fail(0x03); return 1; }
        dos_find_open = 1;
        dos_find_serial++;
        dos_find_fcb = 0;
        dos_find_attr = (uint8_t)(cx & (AM_HID | AM_SYS | AM_DIR));
        dos_83_pattern(stem, dos_find_pat);
        if (!dos_find_step()) {
            f_closedir(&dos_find_dir);
            dos_find_open = 0;
            fail(0x12);                         /* no more files */
            return 1;
        }
        x86_set_ax(0);
        ok_clear_cf();
        return 1;
    }
    case 0x4F: {                                /* find next */
        uint8_t d[2];
        if (!dos_find_open ||
            x86_guest_copy_out(d, dta_lin, 2) != 2 ||
            d[0] != DOS_FIND_MAGIC || d[1] != dos_find_serial) {
            fail(0x12);
            return 1;
        }
        if (!dos_find_step()) {
            f_closedir(&dos_find_dir);
            dos_find_open = 0;
            fail(0x12);
            return 1;
        }
        x86_set_ax(0);
        ok_clear_cf();
        return 1;
    }

    case 0x36: {                                /* get free disk space */
        /* Unanswered, this left AX as the caller had it -- not 0FFFFh, so
           "valid drive" -- and the free space whatever BX*AX*CX came to.
           Dark Forces asks right after INICIAR MISION is clicked and the
           guest died there (console, 2026-12-02). The one mounted disk
           answers for every letter, as everywhere else here. DOS's counts are
           16-bit: a volume past 65,535 clusters reports bigger clusters
           (AX doubled, BX and DX halved), which keeps the BYTES right. */
        FATFS *fs;
        DWORD nfree = 0;
        if (f_getfree("", &nfree, &fs) != FR_OK) {
            x86_set_ax(0xFFFF);
            return 1;
        }
        uint32_t spc = fs->csize, total = fs->n_fatent - 2u, freec = nfree;
        while ((total > 0xFFFFu || freec > 0xFFFFu) && spc < 0x8000u) {
            spc <<= 1; total >>= 1; freec >>= 1;
        }
        x86_set_ax((uint16_t)spc);
        x86_set_bx((uint16_t)(freec > 0xFFFFu ? 0xFFFFu : freec));
        x86_set_cx(512);
        x86_set_dx((uint16_t)(total > 0xFFFFu ? 0xFFFFu : total));
        return 1;
    }

    case 0x19:                                  /* current drive */
        /* A: for a floppy image, C: for a hard-disk one (main.c sets it from
           the mount). Every letter still means the one mounted disk -- paths
           strip it -- but a program that asks is told the truth about what
           KIND of drive it runs from: Risky Woods disables "comenzar a Jugar"
           when the current drive is A: or B: (it will not run from floppy). */
        x86_set_al(x86_dos_cur_drive);
        return 1;
    case 0x38: {                                /* country information */
        /* The United States (code 1), DOS 3+ layout, for "get" and for "set"
           alike -- there is one country here. DOS/4GW reads it as it starts,
           and with CF=1 it went on with a case map it had never been given.
           The case-map routine (uppercase for characters >= 80h) is the bare
           RETF at the end of the XMS entry stub: it leaves AL as it is. */
        if (dx != 0xFFFFu)
            x86_guest_copy_in(cpu_state_ptr->segs[3].base + dx, dos_country_us,
                              sizeof(dos_country_us));
        x86_set_bx(1);
        x86_set_ax(1);
        ok_clear_cf();
        return 1;
    }
    case 0x0D:                                  /* disk reset: flush buffers */
        /* Nothing is buffered on our side of the call, so there is nothing to
           flush -- but it must not FAIL. DOS/4GW's loader (DOS Rally, 2026)
           calls it after every header read and took our "unhandled" CF=1 for
           a read error: three retries, then "DOS/16M error [23] not a DOS/16M
           executable". Real DOS returns nothing and leaves the flags. */
        return 1;
    case 0x0E:                                  /* select drive */
        x86_set_al((uint8_t)(x86_dos_cur_drive + 1u));  /* LASTDRIVE */
        return 1;
    case 0x47: {                                /* get current directory */
        /*
         * The CWD, in DOS notation and WITHOUT a leading backslash -- which is
         * what the DOS API specifies and what a caller re-joins with one.
         *
         * "Root, always" was not a free answer. DOS/4GW's stub asks here and
         * then opens `<cwd>\DOS4GW.EXE` as an ABSOLUTE path; told the root it
         * opened `\DOS4GW.EXE`, got file-not-found for a file that is in \DF,
         * printed three lines and exited with errorlevel 1.
         */
        uint32_t lin = cpu_state_ptr->segs[3].base + (uint16_t)r[6];
        const char *c = x86_dos_get_cwd();
        char buf[64];
        unsigned i = 0;
        while (c[i] && i < sizeof(buf) - 1) {
            buf[i] = (c[i] == '/') ? '\\' : c[i];
            i++;
        }
        buf[i] = 0;
        x86_guest_copy_in(lin, buf, i + 1);
        x86_set_ax(0x0100);
        ok_clear_cf();
        return 1;
    }

    case 0x42: {                                /* seek */
        /* A character device has no file pointer, and DOS says so by
           SUCCEEDING with DX:AX = 0 rather than by failing. 3Eh/3Fh/40h/44h
           all consult dos_handle_device(); 42h was the one that did not, so a
           seek on handle 0/1/2 came back "invalid handle" -- and a program
           that treats that as retryable sits in the retry forever. WOLF3D
           issued 81 of them in a row before walking off into 0xFF filler. */
        if (dos_handle_device(bx)) {
            x86_set_ax(0);
            x86_set_dx(0);
            ok_clear_cf();
            return 1;
        }
        FIL *f = handle_get(bx);
        if (!f) { fail(0x06); return 1; }
        uint32_t off = ((uint32_t)cx << 16) | dx;
        uint8_t whence = (uint8_t)r[0];
        FSIZE_t base = (whence == 1) ? f_tell(f)
                     : (whence == 2) ? f_size(f) : 0;
        FSIZE_t pos = base + (FSIZE_t)off;
        if (f_lseek(f, pos) != FR_OK) { fail(0x19); return 1; }
        x86_set_ax((uint16_t)pos);
        x86_set_dx((uint16_t)(pos >> 16));
        ok_clear_cf();
        return 1;
    }

    /* ---- from the DOSBox-X audit: directories and files ---------------- */
    case 0x39:                                  /* make directory */
    case 0x3A: {                                /* remove directory */
        char path[64];
        dos_path_from_guest(cpu_state_ptr->segs[3].base + dx, path, sizeof(path));
        dos_log_path(path);
        FRESULT fr;
        if (func == 0x39) {
            fr = f_mkdir(path);
        } else {
            FILINFO fno;
            fr = f_stat(path, &fno);
            if (fr == FR_OK && !(fno.fattrib & AM_DIR)) { fail(0x03); return 1; }
            if (fr == FR_OK)
                fr = f_unlink(path);            /* refused unless empty */
        }
        if (fr != FR_OK) {
            fail(fr == FR_EXIST ? 0x05 : fr == FR_NO_FILE ? 0x03 : dos_fr_err(fr));
            return 1;
        }
        ok_clear_cf();
        return 1;
    }
    case 0x5B: {                                /* create NEW file */
        char path[64];
        dos_path_from_guest(cpu_state_ptr->segs[3].base + dx, path, sizeof(path));
        dos_log_path(path);
        int dev = dos_name_is_device(path);
        int h = dev ? DOS_DEV_HANDLE(dev)
                    : dos_open_new(path, FA_CREATE_NEW | FA_READ | FA_WRITE, 0x50);
        if (h < 0) return 1;
        x86_set_ax((uint16_t)h);
        ok_clear_cf();
        return 1;
    }
    case 0x5A: {                                /* create temporary file */
        /* DS:DX is a directory path ending in '\' (or empty) with 13 bytes
           free after it; DOS appends a unique name and returns it opened. */
        uint32_t lin = cpu_state_ptr->segs[3].base + dx;
        char dir[64], name[9];
        guest_str(lin, dir, sizeof(dir) - 13);
        unsigned dl = (unsigned)strlen(dir);
        const uint8_t *t = (const uint8_t *)x86_guest_ptr(0x46C, 4);
        uint32_t seed = t ? (uint32_t)(t[0] | (t[1] << 8) | (t[2] << 16)) : 0;
        for (unsigned n = 0; n < 16u; n++) {
            uint32_t v = seed * 2654435761u + n * 40503u;
            for (unsigned i = 0; i < 8u; i++)
                name[i] = "0123456789ABCDEF"[(v >> (28 - 4 * i)) & 15u];
            name[8] = 0;
            char fat[64];
            x86_guest_copy_in(lin + dl, name, 9);  /* the name goes back to the caller too */
            dos_path_from_guest(lin, fat, sizeof(fat));
            int slot = handle_alloc();
            if (slot < 0) { fail(0x04); return 1; }
            FRESULT fr = f_open(&dos_files[slot], fat, FA_CREATE_NEW | FA_READ | FA_WRITE);
            if (fr == FR_OK) {
                x86_set_ax((uint16_t)(slot + 5));
                ok_clear_cf();
                return 1;
            }
            dos_file_used[slot] = 0;
            if (fr != FR_EXIST) { fail(dos_fr_err(fr)); return 1; }
        }
        fail(0x05);
        return 1;
    }
    case 0x6C: {                                /* extended open / create */
        /* BL access (low 2 bits), DX action: low nibble if it EXISTS (0 fail,
           1 open, 2 replace), high nibble if it does NOT (0 fail, 1 create).
           CX comes back 1 opened, 2 created, 3 replaced. */
        char path[64];
        dos_path_from_guest(cpu_state_ptr->segs[3].base +
                            (uint16_t)cpu_state_ptr->regs[6], path, sizeof(path));
        dos_log_path(path);
        strncpy(x86_dos_last_path, path, sizeof(x86_dos_last_path) - 1);
        int dev = dos_name_is_device(path);
        if (dev) {
            x86_set_ax(DOS_DEV_HANDLE(dev));
            x86_set_cx(1);
            ok_clear_cf();
            return 1;
        }
        FILINFO fno;
        int exists = f_stat(path, &fno) == FR_OK;
        unsigned act = exists ? (dx & 0x0Fu) : ((dx >> 4) & 0x0Fu);
        if (exists && (fno.fattrib & AM_DIR)) { fail(0x05); return 1; }
        if (act == 0 || act > (exists ? 2u : 1u)) {
            fail(exists ? 0x50 : 0x02);
            return 1;
        }
        BYTE mode = !exists ? (FA_CREATE_NEW | FA_READ | FA_WRITE)
                  : act == 2 ? (FA_CREATE_ALWAYS | FA_READ | FA_WRITE)
                  : ((bx & 3u) == 0 ? FA_READ : (FA_READ | FA_WRITE));
        int h = dos_open_new(path, mode, 0x50);
        if (h < 0) return 1;
        x86_set_ax((uint16_t)h);
        x86_set_cx(!exists ? 2 : act == 2 ? 3 : 1);
        ok_clear_cf();
        return 1;
    }
    case 0x57: {                                /* file date and time */
        uint8_t al = (uint8_t)r[0];
        if (al > 1) { fail(0x01); return 1; }
        if (dos_handle_device(bx)) {
            if (!al) { x86_set_cx(0); x86_set_dx(0x21); }   /* 1-1-1980 */
            ok_clear_cf();
            return 1;
        }
        FIL *f = handle_get(bx);
        if (!f) { fail(0x06); return 1; }
        if (!al) {
            uint16_t t = 0, d = 0x21;
            (void)dos_file_stamp(f, &t, &d);
            x86_set_cx(t);
            x86_set_dx(d);
        }
        /* AL=1 (set): accepted. FatFs stamps the entry itself when the file
           is written, and nothing on this machine reads the date back. */
        ok_clear_cf();
        return 1;
    }
    case 0x68:                                  /* commit file */
    case 0x6A: {
        if (dos_handle_device(bx)) { ok_clear_cf(); return 1; }
        FIL *f = handle_get(bx);
        if (!f) { fail(0x06); return 1; }
        (void)f_sync(f);
        ok_clear_cf();
        return 1;
    }

    /* ---- from the DOSBox-X audit: console, drive and system ----------- */
    case 0x0A: {                                /* buffered keyboard input */
        uint32_t lin = cpu_state_ptr->segs[3].base + dx;
        uint8_t *mx = x86_guest_ptr(lin, 1);
        if (!mx || !*mx) return 1;
        unsigned max = *mx > sizeof(dos_line) ? sizeof(dos_line) : *mx;
        if (!dos_line_on) { dos_line_on = 1; dos_line_len = 0; }
        uint8_t ch;
        while (con_getc(&ch)) {
            if (ch == 0) { con_pending = 0; continue; }     /* extended key */
            if (ch == 0x0D) {
                dos_line[dos_line_len] = 0x0D;
                x86_guest_copy_in(lin + 2, dos_line, dos_line_len + 1u);
                uint8_t n = dos_line_len;
                x86_guest_copy_in(lin + 1, &n, 1);
                x86_video_teletype(0x0D);
                dos_line_on = 0;
                return 1;
            }
            if (ch == 0x08) {
                if (dos_line_len) {
                    dos_line_len--;
                    x86_video_teletype(8); x86_video_teletype(' ');
                    x86_video_teletype(8);
                }
                continue;
            }
            if (dos_line_len + 1u < max) {      /* room is kept for the CR */
                dos_line[dos_line_len++] = ch;
                x86_video_teletype(ch);
            }
        }
        return 2;                               /* no Enter yet: retry */
    }
    case 0x59:                                  /* extended error information */
        x86_set_ax(dos_ext_err);
        x86_set_bx((dos_ext_err == 0x02 || dos_ext_err == 0x03) ? 0x0801 : 0x0001);
        cpu_state_ptr->regs[1] &= ~0xFF00u;     /* CH: locus unknown */
        ok_clear_cf();
        return 1;
    case 0x67:                                  /* set handle count */
        ok_clear_cf();                          /* the table is fixed; any count fits */
        return 1;
    case 0x5C:                                  /* lock / unlock a region */
        if (!dos_handle_device(bx) && !handle_get(bx)) { fail(0x06); return 1; }
        ok_clear_cf();                          /* no other program to lock out */
        return 1;
    case 0x1B:                                  /* allocation info, default drive */
    case 0x1C: {                                /* allocation info, drive DL */
        uint32_t spc, total;
        if ((func == 0x1C && (dx & 0xFFu) > 26u) || !dos_dpb_build(&spc, &total)) {
            x86_set_al(0xFF);
            return 1;
        }
        x86_set_al((uint8_t)spc);
        x86_set_cx(512);
        x86_set_dx((uint16_t)total);
        cpu_state_ptr->segs[3].sel  = DOS_DPB_SEG;          /* DS:BX -> media byte */
        cpu_state_ptr->segs[3].base = (uint32_t)DOS_DPB_SEG << 4;
        x86_set_bx(0x17);
        return 1;
    }
    case 0x1F:                                  /* DPB, default drive */
    case 0x32: {                                /* DPB, drive DL */
        uint32_t spc, total;
        if ((func == 0x32 && (dx & 0xFFu) > 26u) || !dos_dpb_build(&spc, &total)) {
            x86_set_al(0xFF);
            return 1;
        }
        x86_set_al(0);
        cpu_state_ptr->segs[3].sel  = DOS_DPB_SEG;
        cpu_state_ptr->segs[3].base = (uint32_t)DOS_DPB_SEG << 4;
        x86_set_bx(0);
        return 1;
    }
    case 0x2B:                                  /* set date */
    case 0x2D:                                  /* set time */
        x86_set_al(0);                          /* accepted; the clock is the game's */
        return 1;
    case 0x2E:                                  /* set verify flag */
        dos_verify = (uint8_t)(r[0] & 1u);
        return 1;
    case 0x54:                                  /* get verify flag */
        x86_set_al(dos_verify);
        return 1;
    case 0x37: {                                /* switch character */
        uint8_t al = (uint8_t)r[0];
        if (al == 0) { x86_set_dx((uint16_t)((dx & 0xFF00u) | '/')); x86_set_al(0); }
        else if (al == 1) x86_set_al(0);
        else x86_set_al(0xFF);
        return 1;
    }
    case 0x60: {                                /* canonicalize a path */
        /* DS:SI in, ES:DI out: "X:\DIR\FILE.EXT", upper case. */
        char path[64], out[67];
        dos_path_from_guest(cpu_state_ptr->segs[3].base +
                            (uint16_t)cpu_state_ptr->regs[6], path, sizeof(path));
        out[0] = (char)('A' + x86_dos_cur_drive);
        out[1] = ':';
        out[2] = '\\';
        unsigned i = 0;
        for (; path[i] && i < sizeof(out) - 4u; i++)
            out[3 + i] = path[i] == '/' ? '\\' : dos_up(path[i]);
        out[3 + i] = 0;
        x86_guest_copy_in(cpu_state_ptr->segs[0].base +
                          (uint16_t)cpu_state_ptr->regs[7], out, 4u + i);
        x86_set_ax(0);
        ok_clear_cf();
        return 1;
    }
    case 0x65: {                                /* extended country information */
        uint8_t al = (uint8_t)r[0];
        if (al == 0x01) {                       /* ES:DI buffer of CX bytes */
            uint8_t b[41];
            b[0] = 1; b[1] = 38; b[2] = 0;      /* info id, size that follows */
            b[3] = 1; b[4] = 0;                 /* country 1 */
            b[5] = 0xB5; b[6] = 0x01;           /* code page 437 */
            memcpy(b + 7, dos_country_us, sizeof(dos_country_us));
            unsigned n = cx < sizeof(b) ? cx : (unsigned)sizeof(b);
            if (n < 5) { fail(0x01); return 1; }
            x86_guest_copy_in(cpu_state_ptr->segs[0].base +
                              (uint16_t)cpu_state_ptr->regs[7], b, n);
            x86_set_cx((uint16_t)n);
        } else if (al == 0x20) {                /* uppercase DL */
            x86_set_dx((uint16_t)((dx & 0xFF00u) | (uint8_t)dos_up((char)dx)));
        } else if (al == 0x21 || al == 0x22) {  /* uppercase DS:DX, CX bytes / ASCIIZ */
            uint32_t lin = cpu_state_ptr->segs[3].base + dx;
            for (unsigned i = 0; i < 0xFFFFu; i++) {
                if (al == 0x21 && i >= cx) break;
                uint8_t *c = x86_guest_ptr(lin + i, 1);
                if (!c || (al == 0x22 && !*c)) break;
                *c = (uint8_t)dos_up((char)*c);
            }
        } else if (al == 0x23) {                /* yes / no character in DL */
            char c = dos_up((char)dx);
            x86_set_ax(c == 'Y' ? 1 : c == 'N' ? 0 : 2);
        } else {
            fail(0x01);                         /* the table pointers: not modelled */
            return 1;
        }
        ok_clear_cf();
        return 1;
    }
    case 0x66:                                  /* global code page */
        if ((uint8_t)r[0] == 1) { x86_set_bx(437); x86_set_dx(437); }
        else if ((uint8_t)r[0] != 2) { fail(0x01); return 1; }
        ok_clear_cf();
        return 1;

    default:
        x86_hle_unhandled_vector = 0x21;
        x86_hle_unhandled_func = func;
        x86_dos_last_error = func;
        fail(0x01);                             /* invalid function */
        return 0;
    }
}
