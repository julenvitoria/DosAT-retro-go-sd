/* bench_play.h -- one long run of a real program (bench.py frame). Part of
 * bench_host.c, which includes it.
 *
 * The reference is the interpreter. At every opcode the console's dispatch
 * gives to x86_jit_wrap (short jumps, CALL, RET, JMP, LOOP) the ARM side gets
 * the same chance with the same registers; what it runs the reference runs
 * too, and at every exit the two are compared and the pristine image becomes
 * that moment. What the ARM side leaves is run by the reference alone and its
 * stores are carried across, through x86_jit_wrote() where a page is watched.
 *
 * FLAGS. The translator leaves the wrong value in a flag it knows to be dead.
 * One that differs at an exit is followed: the reference runs on for `look`
 * instructions with the right flags and with the ARM side's, and the path, the
 * stores and the registers must be the same.
 */

/* ---- counting the ARM side's work ------------------------------------------
 * By basic block, as Unicorn runs them (one that is left half way by a fault
 * counts whole; an instruction an IT skips counts). WHERE it is: in translated
 * code, in a thunk next to it (reached by a BL from a block), or in the
 * translator's glue and C, by the door it went through last. */
enum { W_BLOCK, W_THUNK, W_MEM, W_LINK, W_XLATE, W_PORT, W_FLAGS, W_DIV, W_INOUT, W_WROTE, W_N };
EXPORT uint64_t bh_where[W_N][3];               /* instructions of the translator's, of the mock core's; times entered */
EXPORT uint8_t  bh_door[AHIST_N];               /* by half-word of the bench ELF: 1 + W_* where a door is */
EXPORT uint8_t  bh_kind[AHIST_N];               /* 0 the translator's, 1 the mock core's, 2 the bench's own: not counted */
EXPORT uint64_t bh_ahist[AHIST_N][2];           /* the same, by the basic block's start: instructions, times */
EXPORT uint64_t bh_chist[AHIST_N][2];           /* by half-word of the code cache, since the last flush */
EXPORT uint32_t bh_slow[AHIST_N];               /* slow accesses by the site's half-word in the code cache, the same */
#define IC_SETS 256u                            /* 16 KB, 2 ways, 32-byte lines, LRU */
typedef struct { uint32_t tag[IC_SETS][2]; uint64_t miss, lines; } icache_t;
EXPORT icache_t bh_ic[2];                       /* 0 fed with translated code only, 1 with everything */
static uint64_t line_seen[64];                  /* of the code cache, this window */
static uint32_t w_prev_end, w_prev_in, w_thunk, w_ctx = W_INOUT, w_gen;

static inline void ic_touch(icache_t *c, uint32_t line)
{
    uint32_t *t = c->tag[line & (IC_SETS - 1u)]; c->lines++;
    if (t[0] == line) return;
    if (t[1] != line) c->miss++;
    t[1] = t[0]; t[0] = line;
}
static void ic_drop(uint32_t line)              /* 0: everything */
{
    for (int i = 0; i < 2; i++)
        if (!line) memset(bh_ic[i].tag, 0, sizeof bh_ic[i].tag);
        else for (int w = 0; w < 2; w++) if (bh_ic[i].tag[line & (IC_SETS - 1u)][w] == line) bh_ic[i].tag[line & (IC_SETS - 1u)][w] = 0;
}
static void arm_count(uc_engine *uc, uint32_t pc, uint32_t size)
{
    if (pc < AXI_BASE || pc - AXI_BASE >= bh.axi_bytes || size > 4096u) return;
    const uint16_t *h = (const uint16_t *)(axi + (pc - AXI_BASE)), *e = h + size / 2u; uint32_t k = 0;
    const int in = pc >= bh.cache_lo && pc < bh.cache_hi;
    for (; h < e; k++) h += (*h & 0xE000u) == 0xE000u && (*h & 0x1800u) ? 2 : 1;
    if (in) {
        const uint32_t i = (pc - bh.cache_lo) >> 1, gen = *(uint32_t *)(axi + (bh.a_flushes - AXI_BASE));
        if (gen != w_gen) { w_gen = gen; memset(bh_chist, 0, sizeof bh_chist); memset(bh_slow, 0, sizeof bh_slow); }
        if (!w_prev_in) w_thunk = 0;
        else {
            const uint16_t *q = (const uint16_t *)(axi + (w_prev_end - AXI_BASE)) - 2;
            if (pc != w_prev_end && (q[0] & 0xF800u) == 0xF000u && (q[1] & 0xD000u) == 0xD000u) { w_thunk = 1; bh_where[W_THUNK][2]++; }
            else if (w_thunk && q[1] == 0x4770u) w_thunk = 0;
        }
        bh_where[w_thunk ? W_THUNK : W_BLOCK][0] += k; bh_chist[i][0] += k; bh_chist[i][1]++;
        for (uint32_t l = pc >> 5; l <= (pc + size - 1u) >> 5; l++) {
            const uint32_t n = l - (bh.cache_lo >> 5);
            line_seen[(n >> 6) & 63u] |= 1ull << (n & 63u); ic_touch(&bh_ic[0], l); ic_touch(&bh_ic[1], l);
        }
    } else {
        const uint32_t i = (pc - AXI_BASE) >> 1, d = i < AHIST_N ? bh_door[i] : 0u, kind = i < AHIST_N ? bh_kind[i] : 2u;
        if (d && !(d == 1u + W_FLAGS && !w_prev_in)) {
            w_ctx = d - 1u; bh_where[w_ctx][2]++;
            if (w_ctx == W_MEM && w_prev_in) {
                uint32_t lr; uc_reg_read(uc, UC_ARM_REG_LR, &lr); lr -= 5u + bh.cache_lo;
                if (lr < 2u * AHIST_N) bh_slow[lr >> 1]++;
            }
        }
        if (kind < 2u) {
            bh_where[w_ctx][kind] += k; bh_ahist[i][0] += k; bh_ahist[i][1]++;
            for (uint32_t l = pc >> 5; l <= (pc + size - 1u) >> 5; l++) ic_touch(&bh_ic[1], l);
        }
    }
    w_prev_in = (uint32_t)in; w_prev_end = pc + size;
}
EXPORT void bh_count_reset(void)
{
    memset(bh_where, 0, sizeof bh_where); memset(bh_ahist, 0, sizeof bh_ahist); memset(bh_chist, 0, sizeof bh_chist); memset(bh_slow, 0, sizeof bh_slow);
    memset(line_seen, 0, sizeof line_seen); bh_ic[0].miss = bh_ic[1].miss = bh_ic[0].lines = bh_ic[1].lines = 0;
}

/* ---- playing ---------------------------------------------------------------- */
enum { PLAY_DONE = 0, PLAY_DIFF, PLAY_FLAGS, PLAY_ARM, PLAY_REF, PLAY_INT, PLAY_WRAP };
enum { D_EIP = 1, D_REGS = 2, D_FLAGS = 4, D_MEM = 8, D_CARD = 16, D_PORTS = 32, D_SLACK = 64, D_STRICT = 128, D_LATCH = 256 };
enum { K_WRAP = 0, K_EXIT = 1, K_BUDGET = 2 };  /* why the interpreter is at work */
typedef struct {
    uint32_t a_wrap, a_call, a_stop, f_wrote, wpage, ctl, ports, end, dtcm_end;     /* ARM addresses */
    uint32_t cpu, o_regs, o_eip, o_eflags, o_pf, o_pit, o_code_k, o_vfast, o_latch, o_spwrap, o_base[4]; /* ES CS SS DS */
    uint32_t gdt, slice, look, rec2;                            /* rec2: R2 at the wrap */
    uint32_t off;                                               /* 1: the reference alone */
    uint32_t pit;                                               /* what is left of the slice */
    run_t    at, want, got; uint32_t n, diff, why;              /* `at`: before the run that failed */
    uint32_t key, kind;                                         /* the interpreter's present stretch: where, why */
    uint32_t zero;                                              /* runs in a row that did nothing */
    uint32_t window;                                            /* guest instructions per entry of bh_lines[] */
    uint64_t win, jit, interp, runs, refused, looks, undecided, changed, wrote;
} play_t;
typedef struct { uint32_t eip, kind; uint64_t n, insns; } stopat_t;
#define STOPS_N 32768u
EXPORT stopat_t bh_stops[STOPS_N];
EXPORT uint32_t bh_lines[4096], bh_lines_n;     /* lines of the code cache touched in each window */
static uint8_t look_n[65536];
static struct { uint8_t *elf, *cache, *dtcm; struct bench_vga v; uint32_t vfast[5], latch, seq; } sv;

static stopat_t *stop_slot(uint32_t eip, uint32_t kind)
{
    uint32_t h = (eip * 0x9E3779B1u ^ kind * 0x85EBCA6Bu) >> 17;
    for (uint32_t i = 0; i < STOPS_N; i++, h = (h + 1) & (STOPS_N - 1))
        if (!bh_stops[h].n || (bh_stops[h].eip == eip && bh_stops[h].kind == kind)) { bh_stops[h].eip = eip; bh_stops[h].kind = kind; return &bh_stops[h]; }
    return &bh_stops[0];
}
#define DT32(a) (*(uint32_t *)(dtcm + ((a) - DTCM_BASE)))
static struct bench_ctl *play_ctl(play_t *p) { return (struct bench_ctl *)(axi + (p->ctl - AXI_BASE)); }

/* The ARM side's own memory (its variables, the code cache, DTCM) and the
   devices before a run, so that a run that fails can be done again. */
static void play_save(play_t *p)
{
    memcpy(sv.elf, axi, p->end - AXI_BASE); memcpy(sv.dtcm, dtcm, p->dtcm_end - DTCM_BASE);
    memcpy(sv.cache, axi + (bh.cache_lo - AXI_BASE), bh.cache_hi - bh.cache_lo);
    sv.v = bh.v; memcpy(sv.vfast, bh.vfast, sizeof sv.vfast); sv.latch = bh.latch; sv.seq = in_seq;
}
static void play_back(play_t *p)
{
    memcpy(axi, sv.elf, p->end - AXI_BASE); memcpy(dtcm, sv.dtcm, p->dtcm_end - DTCM_BASE);
    memcpy(axi + (bh.cache_lo - AXI_BASE), sv.cache, bh.cache_hi - bh.cache_lo);
    uc_ctl_remove_cache(A, (uint64_t)bh.cache_lo, (uint64_t)bh.cache_hi);
    bh.v = sv.v; memcpy(bh.vfast, sv.vfast, sizeof sv.vfast); bh.latch = sv.latch; in_seq = sv.seq;
    bh_restore(3);
}

/* From p->at as the dispatch finds it, with `pit` instructions to go: how it
   left (bench_ctl.kind), or -1. *n = guest instructions run. */
static int play_arm(play_t *p, uint32_t pit, uint32_t *n)
{
    struct bench_ctl *c = play_ctl(p); uint8_t *s = dtcm + (p->cpu - DTCM_BASE);
    const run_t *r = &p->at; const uint32_t e = r->eip, k = (uint32_t)(FRAME(e >> 12) - axi) + AXI_BASE - (e & ~4095u);
    memcpy(s + p->o_regs, r->regs, 32);
    DT32(p->cpu + p->o_eflags) = (r->eflags & ~4u) | (r->regs[0] & 1u ? 0u : 4u) | 2u;  /* the PF of the word is stale on purpose */
    s[p->o_pf] = r->eflags & 4u ? 3 : 7;
    memcpy(s + p->o_vfast, bh.vfast, sizeof bh.vfast); DT32(p->cpu + p->o_latch) = APERTURE + bh.latch;
    DT32(p->cpu + p->o_code_k) = k; DT32(p->cpu + p->o_pit) = pit - 1u;                 /* the dispatch has paid for it */
    DT32(p->cpu + p->o_eip) = 0xEEEEEEEEu;
    c->kind = 0xFFFFFFFFu; c->arg[0] = gmem[e]; c->arg[1] = k + e + 1u; c->arg[2] = p->rec2;
    c->in_seq = in_seq; c->in_seed = in_seed; c->port_n = 0; c->v = bh.v;
    if (bh_arm_run(p->a_wrap, p->a_stop, 0)) return -1;
    *n = pit - DT32(p->cpu + p->o_pit);
    memcpy(p->got.regs, s + p->o_regs, 32); p->got.eip = DT32(p->cpu + p->o_eip);
    p->got.eflags = (DT32(p->cpu + p->o_eflags) & ~4u) | (__builtin_parity(s[p->o_pf]) ? 0u : 4u);
    return (int)c->kind;
}
static int play_call(play_t *p, uint32_t fn, uint32_t a, uint32_t b)
{
    struct bench_ctl *c = play_ctl(p);
    c->fn = fn | 1u; c->arg[0] = a; c->arg[1] = b; c->kind = 0xFFFFFFFFu;
    return bh_arm_run(p->a_call, p->a_stop, 0) || c->kind != 0;
}

/* Do the flags of `d` matter from here on? 0 no, 1 yes, 2 not known after
   p->look instructions. Both sides' memories are equal now: the ARM side's is
   what the reference's goes back to. */
static int play_look(play_t *p, uint32_t d)
{
    const uint32_t seq = in_seq, tr = bh.trace_i, sw = x_segw, np = bh.port_n[0], latch = bh.latch, un = x_until; const int seg = x_noseg;
    const struct bench_vga v = bh.v; uint32_t vf[5], sig[2]; run_t r[2] = { p->want, p->want };
    memcpy(vf, bh.vfast, sizeof vf);
    r[1].eflags = (r[1].eflags & ~d) | (p->got.eflags & d); p->looks++;
    x_noseg = 1; x_sign = 1; x_until = 0;
    for (int i = 0; i < 2; i++) {
        x_sig = 0; bh_x86_run(&r[i], p->look); sig[i] = x_sig;
        for (uint32_t k = 0; k < bh.dirty_n[0]; k++) {
            const uint32_t q = bh_dirty_list[0][k];
            if (q >= bh.npages || !memcmp(gmem + q * 4096u, FRAME(q), 4096)) continue;
            if (x_ran[q]) uc_ctl_remove_cache(X, (uint64_t)q * 4096u, (uint64_t)(q + 1) * 4096u);
            memcpy(gmem + q * 4096u, FRAME(q), 4096);
        }
        for (uint32_t q = 0; q < CARD_BYTES >> 12; q++) if (card_pg[0][q]) memcpy(cardx + q * 4096u, axi + (CARD - AXI_BASE) + q * 4096u, 4096);
        in_seq = seq; bh.v = v; memcpy(bh.vfast, vf, sizeof vf); bh.latch = latch; bh.port_n[0] = np;
    }
    x_sign = 0; x_noseg = seg; x_until = un; x_segw = sw; bh.trace_i = tr;
    if (sig[0] != sig[1] || r[0].count != r[1].count || r[0].eip != r[1].eip || memcmp(r[0].regs, r[1].regs, 32)) return 1;
    return (r[0].eflags ^ r[1].eflags) & d ? 2 : 0;
}

#define FL_ARITH 0x8C5u
#define FL_KEPT  (FL_ARITH | 0x7600u)
/* The ARM side has run m instructions from p->at and left by k: the reference
   does the same and they are compared. 0, or why not. */
static int play_judge(play_t *p, int k, uint32_t m, uint32_t pit, int look)
{
    const struct bench_ctl *c = play_ctl(p); uint32_t d = 0;
    p->n = m; p->diff = 0;
    if (k != 1 || m > pit) return p->why = k < 0 ? PLAY_ARM : PLAY_WRAP;
    p->want = p->at; bh_x86_run(&p->want, m);
    if (p->want.status || p->want.count != m) return p->why = PLAY_REF;
    if (p->want.eip != p->got.eip) d |= D_EIP;
    if (memcmp(p->want.regs, p->got.regs, 32)) d |= D_REGS;
    if ((p->want.eflags ^ p->got.eflags) & (FL_KEPT & ~FL_ARITH)) d |= D_FLAGS;
    if (bh_diff_dirty() != NONE) d |= D_MEM;
    if (bh_card_diff() != NONE) d |= D_CARD;
    if (c->port_n != bh.port_n[0] || memcmp(bh_ports, axi + (p->ports - AXI_BASE), (c->port_n < PORTLOG_N ? c->port_n : PORTLOG_N) * 16u)) d |= D_PORTS;
    if (DT32(p->cpu + p->o_latch) != APERTURE + bh.latch) d |= D_LATCH;
    if (bh.slack_addr) d |= D_SLACK;
    if (bh.strict_n) d |= D_STRICT;
    if (d) { p->diff = d; return p->why = PLAY_DIFF; }
    d = (p->want.eflags ^ p->got.eflags) & FL_ARITH;
    if (d) {
        uint8_t *t = &look_n[(p->want.eip * 0x9E3779B1u ^ d * 0x01000193u) >> 16];
        if (look || *t < 16u || !(p->runs & 63u)) {
            const int y = play_look(p, d); *t += *t < 16u;
            if (y == 1) { p->diff = d; return p->why = PLAY_FLAGS; }
            p->undecided += y == 2;
        }
    }
    return 0;
}

static int watched(play_t *p, uint32_t lin, uint32_t n)
{
    const uint32_t t = *(uint32_t *)(axi + (p->wpage - AXI_BASE));
    if (t < AXI_BASE || t - AXI_BASE >= bh.axi_bytes) return 0;
    const uint16_t *w = (const uint16_t *)(axi + (t - AXI_BASE));
    for (uint32_t q = lin >> 12; q <= (lin + n - 1u) >> 12; q++) if (w[q & 127u] == q) return 1;
    return 0;
}
/* Somebody but translated code is about to write [lin, lin+n). */
static int play_wrote(play_t *p, uint32_t lin, uint32_t n)
{
    if (!n || p->off || !watched(p, lin, n)) return 0;
    p->wrote++; return play_call(p, p->f_wrote, lin, n);
}
/* The stores of the last run of the reference, carried across. */
static int play_across(play_t *p)
{
    int e = 0; const uint32_t m = bh_wlog_n < WLOG_N ? bh_wlog_n : WLOG_N;
    if (bh_wlog_n > WLOG_N) e = play_wrote(p, 0, bh.npages * 4096u);
    for (uint32_t i = 0; i < m && !e && !p->off; i++) {
        uint32_t a = bh_wlog[i][0], n = bh_wlog[i][1];
        while (i + 1 < m && bh_wlog[i + 1][0] == a + n) n += bh_wlog[++i][1];           /* a REP is one write */
        e = play_wrote(p, a, n > 16u ? n : 16u);                                        /* as the pager does for one store */
    }
    bh_copy_dirty_across();
    for (uint32_t q = 0; card_dirty[0] && q < CARD_BYTES >> 12; q++) if (card_pg[0][q]) memcpy(axi + (CARD - AXI_BASE) + q * 4096u, cardx + q * 4096u, 4096);
    return e;
}
static void play_advance(play_t *p)                             /* both sides are equal: this is the new pristine image */
{
    bh_checkpoint(); p->changed += bh_changed;
    for (uint32_t q = 0; (card_dirty[0] | card_dirty[1]) && q < CARD_BYTES >> 12; q++)
        if (card_pg[0][q] | card_pg[1][q]) { memcpy(cardp + q * 4096u, cardx + q * 4096u, 4096); card_pg[0][q] = card_pg[1][q] = 0; }
    card_dirty[0] = card_dirty[1] = 0;
    if (p->jit + p->interp >= p->win && p->window) {
        uint32_t n = 0; for (uint32_t i = 0; i < 64u; i++) { n += (uint32_t)__builtin_popcountll(line_seen[i]); line_seen[i] = 0; }
        if (p->win && bh_lines_n < 4096u) bh_lines[bh_lines_n++] = n;
        p->win = p->jit + p->interp + p->window;
    }
}
/* After a segment load: the bases the way in looks at. */
static void play_segs(play_t *p)
{
    static const int id[4] = { UC_X86_REG_ES, UC_X86_REG_CS, UC_X86_REG_SS, UC_X86_REG_DS };
    for (int i = 0; i < 4; i++) {
        uint16_t s = 0; uc_reg_read(X, id[i], &s);
        const uint8_t *d = gmem + ((p->gdt + (s & ~7u)) & (GMEM_BYTES - 1));
        const uint32_t base = s & 4u ? 0xFFFFFFF0u : (uint32_t)d[2] | (uint32_t)d[3] << 8 | (uint32_t)d[4] << 16 | (uint32_t)d[7] << 24;
        DT32(p->cpu + p->o_base[i]) = base;
        if (i == 2) DT32(p->cpu + p->o_spwrap) = d[6] & 0x40u ? 0u : 0xFFFF0000u;
    }
    x_segw = 0;
}

/* n bytes from the PC (a file read, the clock's tick) into the guest's memory. */
EXPORT int bh_play_poke(play_t *p, uint32_t lin, const uint8_t *d, uint32_t n)
{
    if (!n) return 0;
    if (lin >= bh.npages * 4096u || n > bh.npages * 4096u - lin) return -1;
    const int e = play_wrote(p, lin, n);
    for (uint32_t q = lin >> 12; q <= (lin + n - 1u) >> 12; q++) if (x_ran[q]) uc_ctl_remove_cache(X, (uint64_t)q * 4096u, (uint64_t)(q + 1) * 4096u);
    memcpy(gmem + lin, d, n); memcpy(prist + lin, d, n);
    bh_copy_across(lin, n);
    return e;
}
/* n guest instructions more. PLAY_DONE, or why it stopped: PLAY_INT in front of
   an interrupt or a far transfer (p->at), else p->at .. p->n and p->want/got. */
EXPORT int bh_play(play_t *p, uint64_t n)
{
    const uint64_t end = p->jit + p->interp + n; uint32_t skip = 0;
    if (!sv.elf) { sv.elf = big(1u << 20); sv.cache = big(1u << 20); sv.dtcm = big(DTCM_BYTES); if (!sv.elf || !sv.cache || !sv.dtcm) return -1; }
    x_noseg = 2;
    while (p->jit + p->interp < end) {
        run_t *r = &p->at;
        if (!p->pit) p->pit = p->slice;
        if (!skip && !p->off && r->eip < bh.npages * 4096u && bh_wrapped[gmem[r->eip]]) {
            uint32_t m = 0; play_save(p);
            const int k = play_arm(p, p->pit, &m);
            if (k == 3) {
                skip = 1; p->refused++;
                if (p->kind != K_EXIT || p->key != r->eip) { p->key = r->eip; p->kind = K_WRAP; stop_slot(p->key, K_WRAP)->n++; }
                continue;
            }
            p->runs++;
            if (play_judge(p, k, m, p->pit, 0)) return p->why;
            p->jit += m; p->pit -= m; *r = p->want;
            play_advance(p);
            p->key = r->eip; p->kind = p->pit < 40u ? K_BUDGET : K_EXIT; stop_slot(p->key, p->kind)->n++;
            p->zero = m ? 0 : p->zero + 1; skip = p->zero > 2;  /* it would hand the same jump back for ever */
            continue;
        }
        uint32_t lim = p->pit; if (lim > end - p->jit - p->interp) lim = (uint32_t)(end - p->jit - p->interp);
        p->want = *r; x_until = !p->off; x_until_min = skip; bh_x86_run(&p->want, lim); x_until = 0; skip = 0;
        p->interp += p->want.count; p->pit -= p->want.count; stop_slot(p->key, p->kind)->insns += p->want.count;
        if (p->want.status != RUN_OK && p->want.status != RUN_SEG) { p->n = p->want.count; return p->why = PLAY_REF; }
        if (play_across(p)) return p->why = PLAY_ARM;
        if (x_segw) play_segs(p);
        *r = p->want; play_advance(p);
        if (r->status == RUN_SEG) return p->why = PLAY_INT;
    }
    return p->why = PLAY_DONE;
}

/* The run that failed again, from the same state, with at most `budget`
   instructions: 0 = equal this time. */
EXPORT int bh_play_again(play_t *p, uint32_t budget)
{
    uint32_t m = 0; play_back(p);
    const int k = play_arm(p, budget, &m);
    if (k == 3) { p->n = 0; p->want = p->got = p->at; return p->why = 0; }
    p->why = 0; return play_judge(p, k, m, budget, 1);
}
/* After a run that was equal: go on from there. */
EXPORT void bh_play_accept(play_t *p) { p->jit += p->n; p->pit -= p->n; p->at = p->want; play_advance(p); }
/* After a failure that has been reported: the reference does those n
   instructions alone and its memory is taken. The translator must be flushed. */
EXPORT int bh_play_over(play_t *p, uint32_t n)
{
    play_back(p); p->want = p->at; bh_x86_run(&p->want, n);
    const int e = play_across(p);
    p->interp += p->want.count; p->pit = 0; p->at = p->want; play_advance(p); return e;
}
