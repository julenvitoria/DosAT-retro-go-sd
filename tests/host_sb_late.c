/*
 * A GUEST THAT IS NOT RUN WHILE THE PICTURE IS PAINTED (tests/test_audio.py).
 *
 * The REAL queue of x86_io.c (sb_cut.h), served as audio_pump() serves it: at every
 * half, and every 3.5 ms in between. The guest plays an auto-init transfer of two
 * blocks and refills the one that ended, in its handler or `after` ms later; for
 * `hole` ms of every `round` it does not run. Counted: output samples with nothing
 * to play, and blocks played before their refill.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define X86_SB_HOST 1
#define X86_SB_TEXT(n)
static int32_t sb_host_smlad(uint32_t a, uint32_t b, int32_t v)
{ return v + (int16_t)a * (int16_t)b + (int16_t)(a >> 16) * (int16_t)(b >> 16); }
static int32_t sb_host_smladx(uint32_t a, uint32_t b, int32_t v)
{ return v + (int16_t)a * (int16_t)(b >> 16) + (int16_t)(a >> 16) * (int16_t)b; }
#define SB_DMA_END 0xFFFFFFFFu
static uint8_t mem[1u << 17];
static void *x86_guest_ptr(uint32_t lin, uint32_t run) { return lin + run <= sizeof mem ? mem + lin : NULL; }
static uint8_t sb_irq_line, pic_imr, sb_polled;
static uint32_t sb_irq_at, guest_ticks, stale, played, blk, nring;
static uint8_t filled[64];
static uint32_t x86_pit_ticks(void) { return guest_ticks; }
static void sb_irq_assert(void)
{
    stale += !filled[played % nring];
    filled[played % nring] = 0;
    played++;
    if (!sb_irq_line) sb_irq_at = guest_ticks;
    sb_irq_line = 1;
}
static void sb_dac_render(int16_t *d, unsigned n, int16_t a) { (void)d; (void)n; (void)a; }
volatile uint32_t x86_sb_dma_maps, x86_sb_dma_bytes, x86_sb_blocks, x86_sb_underruns, x86_sb_samples;
#define host_norun 0
#include "sb_cut.h"

/* `ring` blocks in the ring. DMX: the handler only answers and leaves word; a 140 Hz task fills the
   block after the one the 8237 is in, once, however many interrupts came since the last time. */
static void run(uint32_t b, uint32_t ring, uint32_t rate, double round, double hole, uint32_t slack)
{
    static int16_t ring_mem[SB_RING], out[800];
    memset(&sbp, 0, sizeof sbp); memset(dma_ch, 0, sizeof dma_ch); memset(sb_hist, 0, sizeof sb_hist);
    sb_ring = ring_mem; sb_ring_w = sb_ring_r = 0; sb_irq_line = 0; sb_irq_at = guest_ticks = 0; pic_imr = 0;
    sb_win_end = 0; sb_is_dry = 0; sb_acked = 1; sb_held = 0; sb_paced = 0;
    stale = played = 0; blk = b; nring = ring; x86_sb_dry = x86_sb_waits = 0; x86_sb_slack = slack;
    sbp.dma8 = 1; sbp.active = sbp.autoinit = 1; sbp.rate = rate; sbp.blk = sbp.blk_left = b;
    sbp.frac = 0x10000u; sb_prime = 1; sb_first = 1;
    dma_ch[1].mode = 0x10; dma_ch[1].base_count = dma_ch[1].cur_count = (uint16_t)(ring * b - 1u);
    memset(filled, 1, sizeof filled);
    double half = 0, pump = 0, gt = 0, task = 0;
    int word = 0;
    for (double t = 0; t < 20000; t += .1) {
        const double at = t - round * (double)(uint32_t)(t / round);
        if (at >= hole) {
            gt += 119.3182 * round / (round - hole);        /* the clock keeps the hour, in what is left */
            guest_ticks = (uint32_t)gt;
            if (sb_irq_line) { sb_irq_line = 0; word = 1; }
            if (gt >= task) {
                task += 1193182. / 140.;
                if (word) filled[(dma_ch[1].cur_addr / b + 1u) % ring] = 1;
                word = 0;
            }
        }
        if (t < pump) continue;
        pump = t + 3.5;
        if (t >= half) {
            x86_sb_render_mix(out, 800, 48000, 32767);
            half += 16.6667;
        }
        else x86_sb_tick((uint32_t)((t - (half - 16.6667)) * 48.), 800, 48000);
    }
    printf("%u x %4u at %5u Hz, %2.0f of every %3.0f ms not run, slack %4u: %5.2f%% silent, %u of %u blocks stale\n",
           ring, b, rate, hole, round, slack, x86_sb_dry / 9600., stale, played);
}

int main(int argc, char **argv)
{
    (void)argv;
    static const double c[][2] = { {16.7, 2}, {16.7, 4}, {16.7, 6}, {20, 8}, {25, 9}, {33, 10}, {40, 12}, {50, 14}, {60, 18}, {90, 18} };
    unsigned bad = 0;
    for (uint32_t b = 128; b <= 512; b *= 2)
        for (unsigned i = 0; i < sizeof c / sizeof *c; i++) {
            if (argc > 1) run(b, 16, 11025, c[i][0], c[i][1], 0);
            run(b, 16, 11025, c[i][0], c[i][1], 1000);
            bad += stale || x86_sb_dry > 960u;
        }
    return bad != 0;
}
