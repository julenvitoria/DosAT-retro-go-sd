/* x86_pager.c ITSELF, built for the PC and fed with a recording of the 4 KB pages
 * a title touches (tests/record/pages.c). What the console charges for each thing
 * is in PRICES below; everything else is the pager's own code. replay.py builds it.
 *
 *   replay RECORDING.pag FRAMES RULE SHARE CYCLES FLASH [WINDOW [RUN...]]
 *
 * FRAMES: guest page frames. RULE: x86_pg_rule. SHARE: of the code that runs
 * translated and is not fetched from its page (0: the interpreter). CYCLES: an
 * instruction costs with nothing to page. The first 40 M instructions are warm-up
 * (a level being loaded). FLASH 1: every XMS page the title does not change after
 * them has its copy in the flash tier; 0: none has yet. WINDOW: also a line for
 * every so many million. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <math.h>
#include <sys/mman.h>
#include "cutils.h"
#include "x86_pager.h"
#include "x86_arena.h"
#include "x86_cpu.h"

/* PRICES, in cycles of 280 MHz (console, 2026-12-17..22) */
#ifndef P_CARD
#define P_FLASH  45e3           /* a page copied from the flash tier to a frame */
#define P_CARD  450e3           /* a page read from the card */
#define P_WRITE 980e3           /* a page written to it */
#endif
#define P_FAULT  1200           /* an entry put back: the page was there */
#define P_DIRECT  200           /* an access to a page read in place, in the flash */
#define HZ      280e6
#define WARM_UP  40e6           /* instructions */
#ifndef AGE_LOOPS
#define AGE_LOOPS 30u           /* X86_PG_AGE_FRAMES */
#endif

/* The rest of the core, as far as the pager looks at it. */
X86CPUState cpu0, *cpu_state_ptr = &cpu0;
uint32_t *guest_page_table_ptr;
X86IOState x86_io;
volatile uint32_t x86_disk_cycles_per_us = 280;
int x86_mod_ems;
static uint8_t rom[8192];
uint8_t *x86_rom_page[2] = { rom, rom + 4096 };
int x86_arena_add_region(void *b, uint32_t n) { return -1; }
int x86_arena_drop_last_region(void *b) { return -1; }
uint32_t x86_ems_frame_back(uint32_t p) { return 0; }
void x86_ems_remap(void) {}
int x86_livemap_holds(uint32_t p) { return 0; }
int x86_page_is_pinned(uint32_t p) { return 0; }
void x86_run_cut(void) {}

#define NP 4096u                                /* 16 MB */
#define FLASH 0x90000000u                       /* the file IS the flash here */
/* Below 1 MB: the card, and conventional memory, LEFT OUT. The recorded machine has
   touched 72 pages there by the time Doom plays and uses 20; ours keeps 12. The old
   rule never lets go of a changed page, so those 50 dead ones were frames it did
   not have, and it came out several times worse than it is. */
#define LOW(p) ((p) < 0x100u)
static uint8_t *file, changed[NP], in_flash[NP], seen[NP];
static uint32_t holds[NP], last[NP];            /* the recording's hash of what is in the page */
static double T;
static int loading, warm;
static struct { double flash, card, wrote, back, direct; } n;

static int rd(uint32_t p, void *d)
{
    memcpy(d, file + p * 4096ul, 4096);
    if (loading) return 0;
    if (in_flash[p]) { T += P_FLASH; n.flash += warm; } else { T += P_CARD; n.card += warm; }
    return 0;
}
static int wr(uint32_t p, const void *s)
{
    memcpy(file + p * 4096ul, s, 4096);
    if (!loading) { T += P_WRITE; n.wrote += warm; }
    return 0;
}
static const uint8_t *direct(uint32_t p)
{
    return p < NP && in_flash[p] && !loading ? (uint8_t *)(uintptr_t)(FLASH + p * 4096u) : NULL;
}
static int direct_now(uint32_t p)
{
    const uint32_t k = guest_page_table_ptr[p];
    return k != FOLD_INVALID && (k + (p << 12)) >> 28 == 9u;
}
static void touch(uint32_t p, int store, int code, uint32_t hash)
{
    const uint32_t lin = p << 12, k = guest_page_table_ptr[p];
    uint32_t q = k + lin;

    if (q >> 31) {
        const uint32_t fills = x86_pg_fill_file + x86_pg_fill_zero;
        if (k == FOLD_INVALID) {
            q = x86_pager_fault(lin, store);
            if (x86_pg_fill_file + x86_pg_fill_zero == fills) { T += P_FAULT; n.back += warm; }
        }
        if (q >> 28 == 9u) { q = x86_pager_direct_hit(q, store || code); T += P_DIRECT; n.direct += warm; }
        if (!q) { fprintf(stderr, "page %x refused\n", p); exit(1); }
    }
    if (code) cpu0.code_k = q - lin;
    if (q >> 28 != 9u) *(uint32_t *)(uintptr_t)q = hash;
}
static void *low(size_t bytes)                  /* the pager keeps its pointers in 32 bits */
{
    void *p = mmap(0, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_32BIT, -1, 0);
    if (p == MAP_FAILED) { perror("mmap"); exit(1); }
    return p;
}
static void *at(uint32_t a, size_t bytes)
{
    void *p = mmap((void *)(uintptr_t)a, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    if (p == MAP_FAILED) { perror("mmap"); exit(1); }
    return p;
}

/* THE SOUND: src/main.c refills the half of the DMA buffer just played between
   two runs of the guest (AUDIO_CHUNK_DIV); a run's page faults are inside it.
   For each RUN (thousand instructions), the halves played twice. A negative RUN
   also ends at the page fault that finds a half free (x86_run_cut()). */
#define RUNS 8
static double run_len[RUNS], run_end[RUNS], twice[RUNS];
static uint32_t half_seen[RUNS], runs, cuts[RUNS];
static uint8_t cut[RUNS];
static void turns(double t, int fault)
{
    const uint32_t h = (uint32_t)(T / (HZ / 60));

    for (uint32_t j = 0; j < runs; j++)
        if (fault ? cut[j] && h != half_seen[j] : t >= run_end[j]) {
            const uint32_t d = h - half_seen[j];
            if (warm && d > 1) twice[j] += d - 1;
            cuts[j] += fault && warm;
            half_seen[j] = h;
            run_end[j] = t + run_len[j];
        }
}

int main(int c, char **a)
{
    if (c < 7) { fprintf(stderr, "replay RECORDING.pag FRAMES RULE SHARE CYCLES FLASH [WINDOW [RUN...]]\n"); return 2; }
    for (int i = 8; i < c && runs < RUNS; i++, runs++) {
        run_len[runs] = fabs(atof(a[i])) * 1000;
        cut[runs] = a[i][0] == '-';
    }
    const double share = atof(a[4]), cyc = atof(a[5]), win = c > 7 ? atof(a[7]) * 1e6 : 0;
    FILE *f = fopen(a[1], "rb");
    if (!f) { perror(a[1]); return 1; }
    fseek(f, 0, SEEK_END);
    size_t nv = ftell(f) / 12;
    rewind(f);
    uint32_t (*v)[3] = malloc(nv * 12);
    nv = fread(v, 12, nv, f);
    fclose(f);
    double t = 0;
    for (size_t i = 0; i < nv; i++) {
        const uint32_t p = v[i][0] & 0xFFFu;
        t += v[i][0] >> 14;
        if ((v[i][0] >> 12 & 3u) == 3u) continue;
        if (!seen[p]) { seen[p] = 1; holds[p] = v[i][2]; }
        if (last[p] != v[i][2] && t > WARM_UP) changed[p] = 1;
        last[p] = v[i][2];
    }

    at(0xE0001000u, 4096);                      /* DWT_CYCCNT */
    file = at(FLASH, NP * 4096ul);
    guest_page_table_ptr = malloc((FOLD_ENTRIES + 64) * 4);
    for (int i = 0; i < FOLD_ENTRIES + 64; i++) guest_page_table_ptr[i] = FOLD_INVALID;
    x86_io.a20_open = 1;
    const uint32_t frames = atoi(a[2]);
    if (x86_pager_set_tables(low(65536), X86_PG_TABLE_BYTES)) return 1;
    x86_pager_reset();
    x86_pager_own_aux(0x100, NP - 0x100);
    x86_pager_set_backing(rd, wr);
    x86_pager_set_direct(direct);
    x86_pager_set_clean_first(0x100);
    x86_pager_add_frames(low(X86_PG_POOL_BYTES(frames)), X86_PG_POOL_BYTES(frames));
    x86_pg_rule = atoi(a[3]);

    /* The title is loaded: every page it will touch has been written once. */
    loading = 1;
    for (uint32_t p = 0; p < NP; p++) {
        in_flash[p] = p >= 0x100u && !changed[p] && atoi(a[6]);
        if (!seen[p] || LOW(p)) continue;
        uint32_t h = x86_pager_fault(p << 12, 1);
        if (!h) { fprintf(stderr, "page %x refused\n", p); return 1; }
        ((uint32_t *)(uintptr_t)h)[0] = holds[p];
        for (uint32_t i = 1; i < 1024; i++) ((uint32_t *)(uintptr_t)h)[i] = p * 1024 + i + 1;
    }
    loading = 0;

    double t0 = 0, T0 = 0, tw = 0, Tw = 0, frame = 0, w[3] = {0}, len[2] = {0}, sweeps = 0;
    t = 0;
    uint32_t loops = 0, code = 0, looks = 0;
    for (size_t i = 0; i < nv; i++) {
        const uint32_t x = v[i][0], p = x & 0xFFFu, k = x >> 12 & 3u, dt = x >> 14;
        t += dt;
        T += dt * cyc;
        turns(t, 0);
        if (!warm && t > WARM_UP) { warm = 1; t0 = tw = t; T0 = Tw = T; looks = x86_pg_looks; }
        if (win && warm && t - tw > win) {
            const double q = 1000 / (t - tw);
            printf("  %4.0f M:                | %8.1f         | %6.3f %6.3f %10.4f\n", t / 1e6, (T - Tw) / (t - tw),
                   (n.flash - w[0]) * q, (n.card - w[1]) * q, (n.wrote - w[2]) * q);
            tw = t; Tw = T; w[0] = n.flash; w[1] = n.card; w[2] = n.wrote;
        }
        if (T >= frame) {                       /* src/main.c, once a frame of the loop */
            len[0] += x86_pg_sweep_len[0], len[1] += x86_pg_sweep_len[1], sweeps += x86_pg_sweep_n;
            x86_pg_sweep_len[0] = x86_pg_sweep_len[1] = x86_pg_sweep_n = 0;
            frame = T + HZ / 60;
            if (++loops % AGE_LOOPS == 0) x86_pager_age(); else x86_pager_look((uint32_t)(T / (HZ / 1000)));
        }
        if (k == 3u || LOW(p)) continue;
        if (k == 2u && share > 0 && (code += (uint32_t)(1000 * (1 - share))) < 1000u) continue;
        if (k == 2u) code %= 1000u;
        touch(p, k == 1u, k == 2u, v[i][2]);
        for (uint32_t m = v[i][1]; k == 0 && m > 1 && direct_now(p); m--) touch(p, 0, 0, v[i][2]);
        turns(t, 1);
    }
    for (uint32_t j = 0; j < runs; j++)
        printf("  runs of %5.1f k%s: %6.2f halves of sound a second played twice%s", run_len[j] / 1000,
               cut[j] ? ", cut" : "     ", twice[j] / ((T - T0) / HZ), cut[j] ? "" : "\n"),
        cut[j] && printf(", %.0f cuts a second\n", cuts[j] / ((T - T0) / HZ));
    const double q = 1000 / (t - t0), all = (T - T0) / (t - t0);
    printf("%.1f %.1f %.3f %.3f %.4f %.1f %.2f %u %u %.0f %.0f %.1f\n", all, all - cyc, n.flash * q, n.card * q, n.wrote * q, n.direct * q,
           n.back * q, x86_pg_looks - looks, x86_pg_io_errors + x86_pg_exhausted,
           sweeps ? len[0] / sweeps : 0, sweeps ? len[1] / sweeps : 0, sweeps ? 1000. * x86_pg_sweep_bad / sweeps : 0);
    return 0;
}
