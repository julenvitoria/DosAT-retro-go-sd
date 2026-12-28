/*
 * THE SOUND BLASTER'S SAMPLES, A RUN AT A TIME AGAINST ONE BY ONE (tests/test_audio.py).
 *
 * sb_make_run() in x86_io.c must give what sb_next_sample() + sb_between() give, bit
 * for bit, and leave the same state behind: block, DMA channel, interrupt, history.
 * The runner cuts that part of the REAL x86_io.c into sb_cut.h; here the same random
 * transfers go through it twice, with the runs and without them.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define X86_SB_HOST 1
#define X86_SB_TEXT(n)
static int32_t sb_host_smlad(uint32_t a, uint32_t b, int32_t v)
{
    return v + (int16_t)a * (int16_t)b + (int16_t)(a >> 16) * (int16_t)(b >> 16);
}
static int32_t sb_host_smladx(uint32_t a, uint32_t b, int32_t v)
{
    return v + (int16_t)a * (int16_t)(b >> 16) + (int16_t)(a >> 16) * (int16_t)b;
}
#define SB_DMA_END 0xFFFFFFFFu

static uint8_t mem[1u << 20];
static void *x86_guest_ptr(uint32_t lin, uint32_t run) { return lin + run <= sizeof mem ? mem + lin : NULL; }
static uint8_t sb_irq_line, pic_imr;
static uint32_t sb_irq_at, ticks, irqs;
static uint32_t x86_pit_ticks(void) { return ticks; }
static uint32_t sb_tick_n;
static uint32_t x86_pit0_divisor(void) { return 65536u; }
static int x86_pic_in_service(unsigned l) { (void)l; return 0; }
volatile uint32_t x86_tick_ctx_active;
static void sb_irq_assert(void) { sb_irq_line = 1; irqs++; sb_irq_at = ticks; }
volatile uint32_t x86_sb_dma_maps, x86_sb_dma_bytes, x86_sb_blocks, x86_sb_underruns, x86_sb_samples;
static int host_norun;

#include "sb_cut.h"

static int16_t ring_mem[SB_RING];
typedef struct {
    int16_t ring[SB_RING], hist[8], last;
    uint32_t w, frac, blk_left, irqs, bytes, blocks, under;
    uint16_t addr, count;
    uint8_t active, tc, masked;
} state_t;

static uint32_t seed;
static uint32_t rnd(uint32_t n) { seed = seed * 1103515245u + 12345u; return (seed >> 8) % n; }

/* One transfer of `case_`, served in uneven refills, some of them answered late. */
static unsigned play(uint32_t case_, int norun, state_t *out, unsigned max)
{
    static const uint32_t rates[] = { 4000, 8000, 11025, 11111, 16000, 22050, 22222, 44100, 48000, 90000 };
    seed = case_ * 7919u + 1u;
    host_norun = norun;
    memset(&sbp, 0, sizeof sbp); memset(dma_ch, 0, sizeof dma_ch); memset(ring_mem, 0, sizeof ring_mem);
    memset(sb_hist, 0, sizeof sb_hist);
    sb_ring = ring_mem; sb_ring_w = sb_ring_r = 0;
    sb_irq_line = 0; sb_irq_at = ticks = irqs = 0; pic_imr = (uint8_t)(rnd(4) ? 0 : 0x20);
    x86_sb_dma_bytes = x86_sb_blocks = x86_sb_underruns = 0; sb_win_end = 0; sb_is_dry = 0;
    sb_acked = (uint8_t)rnd(2); sb_held = 0;
    sbp.dma8 = 1; sbp.dma16 = 5; sbp.active = 1;
    sbp.autoinit = (uint8_t)rnd(2); sbp.stereo = (uint8_t)(rnd(3) == 0); sbp.sign = (uint8_t)rnd(2);
    sbp.silent = (uint8_t)(rnd(12) == 0); sbp.bits16 = (uint8_t)(rnd(8) == 0);
    if (rnd(8) == 0) { sbp.adpcm_fmt = (uint8_t)(2 + rnd(3)); sbp.adpcm_ref_pending = 1; sbp.stereo = sbp.bits16 = 0; }
    sbp.rate = rates[rnd(10)];
    sbp.blk = sbp.blk_left = 1 + rnd(rnd(3) ? 1500 : 5);
    sbp.frac = 0x10000u; sb_prime = 1; sb_first = sbp.autoinit;
    dma_chan_t *c = &dma_ch[sbp.bits16 ? 5 : 1];
    c->page = (uint8_t)rnd(14); c->mode = (uint8_t)(rnd(4) ? 0x10 : 0);
    c->base_addr = c->cur_addr = (uint16_t)rnd(65536);
    c->base_count = c->cur_count = (uint16_t)(rnd(3) ? rnd(3000) : rnd(65536));
    unsigned n = 0;
    for (; n < max; n++) {
        ticks += rnd(20000);
        if (rnd(3)) { sb_irq_line = 0; sb_held = 0; } else if (sb_irq_line) sb_held++;
        if (rnd(40) == 0) c->masked ^= 1u;
        if (!sbp.active && rnd(2)) { sbp.active = 1; sbp.blk_left = sbp.blk; sb_prime = (uint8_t)rnd(2); }
        sb_make(200u + rnd(1600), 48000);
        const uint32_t used = rnd(sb_ring_w - sb_ring_r + 1u);
        sb_ring_r += used;
        state_t *s = &out[n];
        memcpy(s->ring, ring_mem, sizeof s->ring); memcpy(s->hist, sb_hist, sizeof s->hist);
        s->last = sbp.last; s->w = sb_ring_w; s->frac = sbp.frac; s->blk_left = sbp.blk_left; s->irqs = irqs;
        s->bytes = x86_sb_dma_bytes; s->blocks = x86_sb_blocks; s->under = x86_sb_underruns;
        s->addr = c->cur_addr; s->count = c->cur_count; s->active = sbp.active; s->tc = c->tc; s->masked = c->masked;
    }
    return n;
}

int main(void)
{
    enum { N = 60 };
    static state_t a[N], b[N];
    unsigned long samples = 0;
    unsigned bad = 0;
    seed = 5;
    for (uint32_t i = 0; i < sizeof mem; i++) mem[i] = (uint8_t)rnd(256);
    for (uint32_t k = 0; k < 3000 && bad < 5; k++) {
        memset(a, 0, sizeof a); memset(b, 0, sizeof b);
        play(k, 1, a, N); play(k, 0, b, N);
        for (unsigned i = 0; i < N; i++)
            if (memcmp(&a[i], &b[i], sizeof a[i])) {
                printf("  FAIL transfer %u, refill %u: samples %u/%u left %u/%u last %d/%d\n", k, i,
                       a[i].w, b[i].w, a[i].blk_left, b[i].blk_left, a[i].last, b[i].last);
                bad++;
                break;
            }
        samples += b[N - 1].w;
    }
    printf("sound blaster runs: 3000 transfers, %lu samples, %s\n", samples, bad ? "DIFFERENT" : "bit for bit");
    return bad != 0 || samples < 1000000ul;
}
