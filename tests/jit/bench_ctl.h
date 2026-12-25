/* bench_ctl.h -- what the PC and the ARM side of the bench share: the mailbox
   (bench_main.c, bench_glue.S, bench_host.c; class Ctl in benchlib.py) and the
   little VGA of bench.py frame. */
#ifndef BENCH_CTL_H
#define BENCH_CTL_H
#include <stdint.h>

/* Mode Y as far as a game in play touches it: the map mask, write modes 0 and
   1, the page on the screen. The card is 64 K cells of 4 planes. */
struct bench_vga { uint32_t on, seq_i, mask, gc_i, wmode, crtc_i, start, flips; };
static inline void bench_vga_reg(struct bench_vga *v, uint32_t port, uint32_t d)
{
    switch (port) {
    case 0x3C4: v->seq_i = d; break;
    case 0x3C5: if (v->seq_i == 2u) v->mask = d & 15u; break;
    case 0x3CE: v->gc_i = d; break;
    case 0x3CF: if (v->gc_i == 5u) v->wmode = d & 3u; break;
    case 0x3D4: v->crtc_i = d; break;
    case 0x3D5:
        if (v->crtc_i == 12u) { v->start = (v->start & 0xFFu) | d << 8; v->flips++; }
        if (v->crtc_i == 13u) v->start = (v->start & 0xFF00u) | d;
    }
}
/* cpu->vga_fast[] for it, as modey_fast_update() does (x86_video_planar.c). */
static inline void bench_vga_fast(const struct bench_vga *v, uint32_t card, uint32_t *f)
{
    const uint32_t mm = v->wmode ? 0u : v->mask, hi = mm & (mm - 1u), few = mm && !(hi & (hi - 1u));
    const uint32_t p1 = few ? (uint32_t)__builtin_ctz(mm) : 0u, p2 = few && hi ? (uint32_t)__builtin_ctz(hi) : p1;
    f[0] = f[1] = f[2] = f[3] = few ? card + p1 : 0u;
    f[4] = p2 - p1;
}
static inline void bench_vga_out(struct bench_vga *v, uint32_t port, uint32_t val, uint32_t size, uint32_t card, uint32_t *f)
{
    bench_vga_reg(v, port, val & 0xFFu);
    if (size > 1u) bench_vga_reg(v, port + 1u, val >> 8 & 0xFFu);
    bench_vga_fast(v, card, f);
}
/* The registers a game reads back to change one bit (Doom: the write mode); else v. */
static inline uint32_t bench_vga_in(const struct bench_vga *g, uint32_t port, uint32_t v)
{
    switch (port) {
    case 0x3C4: return g->seq_i;
    case 0x3C5: return g->seq_i == 2u ? g->mask : v;
    case 0x3CE: return g->gc_i;
    case 0x3CF: return g->gc_i == 5u ? 0x40u | g->wmode : v;
    case 0x3D4: return g->crtc_i;
    case 0x3D5: return g->crtc_i == 12u ? g->start >> 8 : g->crtc_i == 13u ? g->start & 0xFFu : v;
    }
    return v;
}
/* One byte at window offset off; latch = the offset last read. */
static inline void bench_vga_store(const struct bench_vga *v, uint8_t *card, uint32_t off, uint32_t val, uint32_t latch)
{
    for (uint32_t pl = 0; pl < 4u; pl++)
        if (v->mask >> pl & 1u) card[4u * off + pl] = v->wmode == 1u ? card[4u * (latch & 0xFFFFu) + pl] : (uint8_t)val;
}

/* A page has two frames, `page` and `page + BENCH_OTHER`: when the pager takes it
   out it changes to the other one, and garbage stays in the one it had. */
#define BENCH_OTHER 4096u

struct bench_ctl {
    uint32_t kind;                  /* 0 call done, 1 new_eip, 2 mem_fault, 3 the interpreter's own handler */
    uint32_t sp, r8, r9;            /* as the run left them */
    uint32_t fn, arg[4], ret;       /* up to here by offset in bench_glue.S */
    uint32_t frames, stride, npages;
    uint32_t vga;                   /* 1 = A0000-AFFFF armed as a planar aperture */
    uint32_t port_n, in_seq, in_seed;
    uint32_t faults, slow_r, slow_w, slow_bad, vga_stores;
    uint32_t bad_lin;               /* the last address with no memory behind it */
    uint32_t pool, evictions;       /* pages resident at most, 0 = all of them; pages the pager has taken out */
    uint32_t cut, cut_left;         /* every so many page faults the sound is due: x86_run_cut(); what that took off the budget */
    volatile uint32_t move;         /* a page's number written here: bench_host.c puts it in its other frame */
    struct bench_vga v;             /* v.on: the ports pick the planes (bench.py frame) */
};
#endif
