/* Host bit-exactness and speed check for the FM render (lib/emu8950).
 *
 *   python3 tests/test_opl_host.py            (builds this and runs it)
 *   python3 tests/test_opl_host.py --negative (must fail)
 *
 * Drives emu8950 with the core's exact -D configuration (Makefile.core
 * EMU8950_DEFS) through deterministic pseudo-random register traffic -- patches
 * on all nine melodic channels, key on/off, retunes, feedback, AM/PM depth,
 * all four waveforms -- and renders it through OPL_calc_buffer_linear() in
 * chunks of varying length at BOTH render rates (emu8950_decim_shift 0 and 1).
 * It prints one FNV-1a hash of every output sample per rate, and the host time
 * per chip sample.
 *
 * The hash is the point: a change to the render that is meant to be a pure
 * speed-up must leave it unchanged. tests/test_opl_host.py holds the expected
 * values, taken from the render as vendored. The timing is a HOST number and
 * only says which way a change went; the console decides how much.
 */
#include "emu8950.h"
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

extern uint8_t emu8950_decim_shift;
void OPL_calc_buffer_linear(OPL *opl, int32_t *buffer, uint32_t nsamples);

static uint32_t rng = 0x12345678u;
static uint32_t rnd(void)
{
    rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5;
    return rng;
}

static const uint8_t op_off[9][2] = {
    {0x00, 0x03}, {0x01, 0x04}, {0x02, 0x05}, {0x08, 0x0B}, {0x09, 0x0C},
    {0x0A, 0x0D}, {0x10, 0x13}, {0x11, 0x14}, {0x12, 0x15},
};

static void patch(OPL *opl, unsigned ch)
{
    for (unsigned o = 0; o < 2; o++) {
        unsigned off = op_off[ch][o];
        OPL_writeReg(opl, 0x20 + off, (uint8_t)rnd());           /* AM VIB EG KSR MULT */
        /* modulators often quiet, carriers audible: like real patches */
        OPL_writeReg(opl, 0x40 + off, (uint8_t)(o ? (rnd() & 0xC0) | (rnd() % 24)
                                                  : rnd()));
        OPL_writeReg(opl, 0x60 + off, (uint8_t)rnd());           /* AR DR */
        OPL_writeReg(opl, 0x80 + off, (uint8_t)rnd());           /* SL RR */
        OPL_writeReg(opl, 0xE0 + off, (uint8_t)(rnd() & 3));     /* waveform */
    }
    OPL_writeReg(opl, 0xC0 + ch, (uint8_t)(rnd() & 0x0F));       /* FB CNT */
}

static void key(OPL *opl, unsigned ch, int on)
{
    unsigned fnum = 0x100 + (rnd() & 0x2FF), blk = 2 + rnd() % 5;
    OPL_writeReg(opl, 0xA0 + ch, (uint8_t)fnum);
    OPL_writeReg(opl, 0xB0 + ch, (uint8_t)((on ? 0x20 : 0) | (blk << 2) | (fnum >> 8)));
}

static uint32_t run(unsigned dsh, unsigned chunks, double *ns_per)
{
    static uint8_t mem[EMU8950_EXT_MEM_BYTES] __attribute__((aligned(8)));
    static int32_t buf[EMU8950_SAMPLE_BUF];
    memset(mem, 0, sizeof mem);
    emu8950_ext_mem = mem;
    OPL *opl = OPL_new(49716u * 72u, 49716u);
    OPL_reset(opl);
    emu8950_decim_shift = (uint8_t)dsh;
    rng = 0x12345678u;
    OPL_writeReg(opl, 0x01, 0x20);                               /* waveforms on */
    for (unsigned ch = 0; ch < 9; ch++) { patch(opl, ch); key(opl, ch, 1); }
#if HOST_OPL_NEGATIVE
    OPL_writeReg(opl, 0x43, 0x3F);      /* one extra write: the hash must move */
#endif

    uint32_t h = 2166136261u;
    uint64_t chip = 0;
    clock_t spent = 0;
    uint64_t nonzero = 0;
    for (unsigned c = 0; c < chunks; c++) {
        unsigned r = rnd() % 16;
        unsigned ch = rnd() % 9;
        if (r < 3) key(opl, ch, 1);
        else if (r < 6) key(opl, ch, 0);
        else if (r == 6) patch(opl, ch);
        else if (r == 7) OPL_writeReg(opl, 0xBD, (uint8_t)(rnd() & 0xC0));  /* AM/PM depth */
        else if (r == 8) OPL_writeReg(opl, 0x08, (uint8_t)(rnd() & 0x40));  /* NOTE-SEL */
        unsigned n = 1 + rnd() % EMU8950_SAMPLE_BUF;
        clock_t t0 = clock();
        OPL_calc_buffer_linear(opl, buf, n);
        spent += clock() - t0;
        chip += n;
        for (unsigned i = 0; i < n; i++) {
            uint32_t v = (uint32_t)buf[i];
            nonzero += v != 0;
            for (int b = 0; b < 4; b++) { h ^= (v >> (8 * b)) & 0xFF; h *= 16777619u; }
        }
    }
    *ns_per = 1e9 * (double)spent / CLOCKS_PER_SEC / (double)chip;
    if (nonzero < chip / 2)
        printf("WARNING: only %llu of %llu samples are non-zero\n",
               (unsigned long long)nonzero, (unsigned long long)chip);
    return h;
}

int main(int argc, char **argv)
{
    unsigned chunks = argc > 1 ? (unsigned)atoi(argv[1]) : 20000u;
    for (unsigned dsh = 0; dsh < 2; dsh++) {
        double ns;
        uint32_t h = run(dsh, chunks, &ns);
        printf("decim_shift=%u hash=%08x ns_per_sample=%.1f\n", dsh, h, ns);
    }
    return 0;
}
