/*
 * bench_main.c -- the core as the translator sees it, for the PC bench: the
 * CPU state, the fold table, a pager, the trap helpers and the ports. bench.py
 * links it with the real x86_jit.c and x86_jit_glue.S and runs it under Unicorn
 * (Cortex-M7).
 *
 * A guest page's frame is at frames + page * stride (bench.py's choice, 4,104
 * or 8,192): its 8 bytes of slack hold garbage and never the neighbour's
 * bytes, so an access that runs off the top of a frame cannot go unnoticed.
 * A page that is taken out changes to a second frame and garbage stays in the
 * first, so a pointer that somebody kept cannot either.
 */
#include <stdint.h>
#include <string.h>
#include "cutils.h"
#include "x86_cpu.h"
#include "x86_jit.h"
#include "bench_ctl.h"

#define DTCM      __attribute__((section(".dtcm")))
#define PORTLOG_N 4096u

struct bench_ctl bench_ctl = { .kind = 0xFFFFFFFFu };
uint32_t bench_ports[PORTLOG_N][4];
uint8_t  bench_resident[FOLD_ENTRIES];
volatile uint8_t bench_moved[FOLD_ENTRIES];     /* 1 = in its other frame; bench_host.c writes it (ctl.move) */

uint8_t     bench_mode_records[X86_MODE_RECORDS_BYTES] __attribute__((section(".dtcm_records"), aligned(8192)));
DTCM X86CPUState bench_cpu __attribute__((aligned(8)));
DTCM uint32_t    bench_fold[FOLD_ENTRIES];

X86CPUState *cpu_state_ptr = &bench_cpu;
uint32_t    *guest_page_table_ptr = bench_fold;
uint8_t     *mode_records_ptr = bench_mode_records;
uint8_t     *x86_vga_planar_aperture;

/* A0000-AFFFF is one block of 64 KB behind the frames: the aperture of a planar
   mode is addressed by its offset from cpu->vga_base. */
static uint32_t frame_of(uint32_t page)
{
    if (page - 0xA0u < 16u) return bench_ctl.frames + 2u * BENCH_OTHER * bench_ctl.stride + (page - 0xA0u) * 4096u;
    return bench_ctl.frames + (page + (bench_moved[page] ? BENCH_OTHER : 0u)) * bench_ctl.stride;
}

/* All pages resident (1) or none (0). */
uint32_t bench_reset(uint32_t resident)
{
    struct bench_ctl *b = &bench_ctl;
    for (uint32_t p = 0; p < FOLD_ENTRIES; p++) {
        int in = resident && p < b->npages;
        bench_resident[p] = (uint8_t)in;
        bench_fold[p] = in && !x86_jit_watched(p) ? FOLD_K(frame_of(p), p) : FOLD_INVALID;
    }
    bench_cpu.vga_base = 0;
    x86_vga_planar_aperture = (uint8_t *)(uintptr_t)frame_of(0xA0);
    if (b->vga) {
        for (uint32_t p = 0xA0; p < 0xB0; p++) bench_fold[p] = X86_FOLD_VGA_K(frame_of(p), p);
        bench_cpu.vga_base = frame_of(0xA0);
    }
    return 0;
}
/* Pages the pager takes out: evict_frame() of x86_pager.c, as far as it can be
   seen from outside. The frame is somebody else's from now on (garbage), the page
   comes back in another one, and the translator hears of it what fold_clear() says. */
uint32_t bench_evict(uint32_t first, uint32_t n)
{
    for (uint32_t p = first; p < first + n && p < FOLD_ENTRIES; p++) {
        if (bench_ctl.vga && p >= 0xA0 && p < 0xB0) continue;
        if (bench_resident[p] && p - 0xA0u >= 16u) { bench_ctl.move = p; bench_ctl.evictions++; }
        bench_resident[p] = 0; bench_fold[p] = FOLD_INVALID;
        if (x86_jit_watched(p)) x86_jit_gone(p);
    }
    return 0;
}
/* ctl.pool pages at most: the first in is the first out, so never one of the last few. */
static uint16_t ring[1024];                     /* page + 1 */
static uint32_t ring_at;
static void make_room(uint32_t page)
{
    uint16_t *r = &ring[ring_at++ % (bench_ctl.pool < 1024u ? bench_ctl.pool : 1024u)];
    if (*r && *r - 1u != page) bench_evict(*r - 1u, 1);
    *r = (uint16_t)(page + 1u);
}

uint32_t x86_pager_fault(uint32_t lin, int write)
{
    uint32_t p = lin >> FOLD_SHIFT;
    bench_ctl.faults++;
    if (p >= bench_ctl.npages) { bench_ctl.bad_lin = lin; return 0; }
    if (!bench_resident[p] && bench_ctl.pool && p - 0xA0u >= 16u) make_room(p);
    bench_resident[p] = 1;
    if (write && x86_jit_watched(p)) x86_jit_wrote(lin, 16);        /* as pager_fault_inner() does */
    if (!(bench_ctl.vga && p >= 0xA0 && p < 0xB0))
        bench_fold[p] = x86_jit_watched(p) ? FOLD_INVALID : FOLD_K(frame_of(p), p);
    if (bench_ctl.cut && bench_ctl.faults % bench_ctl.cut == 0 && cpu_state_ptr->pit_counter >= 2u) {
        bench_ctl.cut_left += cpu_state_ptr->pit_counter - 1u;
        cpu_state_ptr->pit_counter = 1;
    }
    return frame_of(p) + (lin & 0xFFFu);
}
uint8_t *x86_pager_frame(uint32_t page)
{
    return page < bench_ctl.npages && bench_resident[page] ? (uint8_t *)(uintptr_t)frame_of(page) : 0;
}

void x86_pager_direct_drop(uint32_t page) { (void)page; }
void x86_pager_refold(uint32_t page)
{
    if (page >= FOLD_ENTRIES || (bench_ctl.vga && page >= 0xA0 && page < 0xB0)) return;
    bench_fold[page] = bench_resident[page] && !x86_jit_watched(page) ? FOLD_K(frame_of(page), page) : FOLD_INVALID;
}
/* As in x86_cpu.c; x86_div64() itself is taken from there by bench.py. */
uint32_t x86_mode_table(int op32, int addr32)
{
    return (uint32_t)(uintptr_t)(mode_records_ptr + (op32 + 2 * addr32) * X86_MODE_REC_STRIDE + X86_MODE_REC_TABLE_OFF);
}
/* The interpreter's handlers: on the bench every one of them is "left to the
   interpreter" (bench_glue.S), which bench.py plays with the reference. */
extern void bench_interp(void);
#define I1  bench_interp
#define I8  I1, I1, I1, I1, I1, I1, I1, I1
#define I64 I8, I8, I8, I8, I8, I8, I8, I8
void (*const opcode_table_32[256])(void) = { I64, I64, I64, I64 };

static void slow(uint32_t bad, int write, int latch)
{
    if (write) bench_ctl.slow_w++; else bench_ctl.slow_r++;
    if (X86_FOLD_IS_VGA(bad)) {
        cpu_state_ptr->nor_ptr = X86_FOLD_VGA_HOST(bad);
        if (latch) cpu_state_ptr->vga_latch = cpu_state_ptr->nor_ptr;
    } else if ((bad & 0xFF000000u) == FOLD_INVALID) {
        cpu_state_ptr->nor_ptr = x86_pager_fault(bad - FOLD_INVALID, write);
    } else {
        bench_ctl.slow_bad++; cpu_state_ptr->nor_ptr = 0;
    }
}
void x86_nor_slow_r(uint32_t bad)    { slow(bad, 0, 1); }
void x86_nor_slow_rb(uint32_t bad)   { slow(bad, 0, 1); }
void x86_nor_slow_x(uint32_t bad)    { slow(bad, 0, 0); }
void x86_nor_slow_w(uint32_t bad)    { slow(bad, 1, 0); }
void x86_nor_slow_rmw(uint32_t bad)  { slow(bad, 1, 1); }
void x86_nor_slow_rmwb(uint32_t bad) { slow(bad, 1, 1); }

/* The hook of a planar mode. Where cpu->vga_fast[] has an entry it does what
   the real one does when there is one (x86_video_planar.c, modey_fast_update):
   the byte on one or two planes of the flat card. Elsewhere the bench's card is
   linear memory. Both can be compared with the reference (bench_host.c). With
   ctl.v.on it is a real Mode Y: the ports pick the planes and the write mode. */
void x86_vga_planar_store(uint32_t off, uint32_t val, uint32_t size)
{
    uint8_t *lin = (uint8_t *)(uintptr_t)frame_of(0xA0u);
    const uint32_t *f = cpu_state_ptr->vga_fast;
    bench_ctl.vga_stores++;
    for (; size && off < 0x10000u; size--, val >>= 8, off++)
        if (bench_ctl.v.on) {
            bench_vga_store(&bench_ctl.v, lin + 0x10000u, off, val, cpu_state_ptr->vga_latch - frame_of(0xA0u));
        } else if (f[off >> 14]) {
            uint8_t *p = (uint8_t *)(uintptr_t)(f[off >> 14] + 4u * off);
            p[0] = (uint8_t)val;
            p[f[4]] = (uint8_t)val;
        } else {
            lin[off] = (uint8_t)val;
        }
}

/* ---- ports: the same function as bench_host.c's port_value() ------------- */
static void port_log(uint32_t dir, uint32_t port, uint32_t size, uint32_t v)
{
    uint32_t *l = bench_ports[bench_ctl.port_n++ & (PORTLOG_N - 1u)];
    l[0] = dir; l[1] = port; l[2] = size; l[3] = v;
}
uint32_t x86_port_read(uint32_t port, uint32_t size)
{
    uint32_t h = (port * 0x9E3779B1u) ^ (bench_ctl.in_seq++ * 0x85EBCA6Bu) ^ bench_ctl.in_seed;
    h ^= h >> 15; h *= 0xC2B2AE35u; h ^= h >> 13;
    if (size < 4) h &= (1u << (size * 8)) - 1u;
    if (bench_ctl.v.on) h = bench_vga_in(&bench_ctl.v, port, h);
    port_log(0, port, size, h);
    return h;
}
void x86_port_write(uint32_t port, uint32_t v, uint32_t size)
{
    if (size < 4) v &= (1u << (size * 8)) - 1u;
    port_log(1, port, size, v);
    if (bench_ctl.v.on) bench_vga_out(&bench_ctl.v, port, v, size, frame_of(0xA0u) + 0x10000u, cpu_state_ptr->vga_fast);
}
void x86_seam_flush(void) {}
