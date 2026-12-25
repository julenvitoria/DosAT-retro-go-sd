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
 * translator's glue and C, by the door it went through last. The jumps to the
 * glue at the start of the cache count as ways in and out, the copy of
 * x86_jit_ret there as link / ret. */
enum { W_BLOCK, W_THUNK, W_MEM, W_LINK, W_XLATE, W_PORT, W_FLAGS, W_DIV, W_INOUT, W_WROTE, W_N };
EXPORT uint64_t bh_where[W_N][3];               /* instructions of the translator's, of the mock core's; times entered */
EXPORT uint8_t  bh_door[AHIST_N];               /* by half-word of the bench ELF: 1 + W_* where a door is */
EXPORT uint8_t  bh_kind[AHIST_N];               /* 0 the translator's, 1 the mock core's, 2 the bench's own: not counted */
EXPORT uint64_t bh_ahist[AHIST_N][2];           /* the same, by the basic block's start: instructions, times */
EXPORT uint64_t bh_xhist[AHIST_N][2];           /* ... of the work behind x86_jit_translate's door only */
EXPORT uint64_t bh_chist[AHIST_N][2];           /* by half-word of the code cache, since the last flush */
/* The accesses served in C, by block and place in it: the guest's registers and
   the address of the last one are enough to tell which instruction it is. */
typedef struct { uint32_t eip_len, off, kind, lo, hi, lin, regs[8]; uint64_t n; } slow_t;
#define SLOW_N 4096u
EXPORT slow_t bh_slows[SLOW_N];
EXPORT uint32_t bh_most_blocks;                 /* in the table at a time */
static struct { uint32_t on, eip_len, off, regs[8], k[8]; } s_now;
#define IC_SETS 256u                            /* 16 KB, 2 ways, 32-byte lines, LRU */
typedef struct { uint32_t tag[IC_SETS][2]; uint64_t miss, lines; } icache_t;
EXPORT icache_t bh_ic[2];                       /* 0 fed with translated code only, 1 with everything */
static uint64_t line_seen[64];                  /* of the code cache, this window */
static uint32_t w_prev_end, w_prev_in, w_thunk, w_ctx = W_INOUT, w_gen, w_door;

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
#define AX32(a) (*(uint32_t *)(axi + ((a) - AXI_BASE)))
static uint32_t block_of(uint32_t at, uint32_t *code)           /* which block has this half-word of the cache */
{
    const uint32_t n = AX32(bh.a_nblk); uint32_t best = NONE; *code = 0;
    for (uint32_t i = 0; i < n; i++) {                          /* {eip | len << 24, u16 code, u16 next, sum} */
        const uint32_t c = AX32(bh.a_blk + 12u * i + 4u) & 0xFFFFu;
        if (c <= at && (best == NONE || c > *code)) { best = i; *code = c; }
    }
    return best;
}
/* Who asks for flags to be made, by block and place in it. */
typedef struct { uint32_t eip_len, off; uint64_t n; } matat_t;
EXPORT matat_t bh_mats[SLOW_N];
static void mat_from(uint32_t site)
{
    if (!bh.a_code || !bh.a_blk) return;
    uint32_t code, at = site - ((AX32(bh.a_code) - bh.cache_lo) >> 1), i = block_of(at, &code); if (i == NONE) return;
    const uint32_t e = AX32(bh.a_blk + 12u * i); at -= code;
    for (uint32_t k = 0, h = (e * 0x9E3779B1u ^ at * 0x85EBCA6Bu) >> 20; k < SLOW_N; k++, h = (h + 1u) & (SLOW_N - 1u)) {
        matat_t *m = &bh_mats[h];
        if (!m->n) { m->eip_len = e; m->off = at; }
        if (m->eip_len == e && m->off == at) { m->n++; return; }
    }
}
static void slow_begins(uc_engine *uc, uint32_t site)           /* site: half-words from cache_lo */
{
    static int id[] = { UC_ARM_REG_R3, UC_ARM_REG_R4, UC_ARM_REG_R5, UC_ARM_REG_R6, UC_ARM_REG_R7, UC_ARM_REG_R10, UC_ARM_REG_R11, UC_ARM_REG_R12 };
    if (!bh.a_slow_k || !bh.a_blk) return;
    uint32_t code; const uint32_t at = site - ((AX32(bh.a_code) - bh.cache_lo) >> 1), best = block_of(at, &code);
    if (best == NONE) return;
    s_now.on = 1; s_now.eip_len = AX32(bh.a_blk + 12u * best); s_now.off = at - code;
    for (int i = 0; i < 8; i++) uc_reg_read(uc, id[i], &s_now.regs[i]);
    memcpy(s_now.k, axi + (bh.a_slow_k - AXI_BASE), 32);
}
static void slow_ends(void)
{
    const uint32_t lin = AX32(bh.a_slow_lin); uint32_t kind = 8, h = (s_now.eip_len * 0x9E3779B1u ^ s_now.off * 0x85EBCA6Bu) >> 20;
    for (uint32_t i = 0; i < 8u; i++) if (AX32(bh.a_slow_k + 4u * i) != s_now.k[i]) kind = i;
    s_now.on = 0;
    for (uint32_t i = 0; i < SLOW_N; i++, h = (h + 1u) & (SLOW_N - 1u)) {
        slow_t *s = &bh_slows[h];
        if (s->n && (s->eip_len != s_now.eip_len || s->off != s_now.off || s->kind != kind)) continue;
        if (!s->n) { s->eip_len = s_now.eip_len; s->off = s_now.off; s->kind = kind; s->lo = s->hi = lin; }
        s->n++; s->lin = lin; if (lin < s->lo) s->lo = lin; if (lin > s->hi) s->hi = lin;
        memcpy(s->regs, s_now.regs, 32); return;
    }
}
/* What each block and each thunk has cost, whatever was flushed meanwhile: the
   histogram of the cache is added up by its tables in front of a flush. */
typedef struct { uint32_t thunk, id, len, bytes; uint64_t insns, times; } cost_t;       /* id: guest address, or size | rt << 8 | rm << 16 */
#define COST_N 8192u
EXPORT cost_t bh_costs[COST_N];
/* What the ARM instructions of the blocks are for, by their encodings as
   x86_jit.c makes them. */
enum { M_WORK, M_BUDGET, M_INDEX, M_TABLE, M_TEST, M_FLAGS, M_CONST, M_PART, M_EA, M_JUMP, M_CPU, M_N };
EXPORT uint64_t bh_mix[M_N];
static void mix(const uint16_t *h, uint32_t k, uint64_t times)
{
    uint32_t was = M_WORK, it = NONE;                            /* the class of the last one; the condition of an IT before this one */
    for (; k--; ) {
        const uint32_t a = h[0], w = (a & 0xE000u) == 0xE000u && (a & 0x1800u), b = w ? h[1] : 0u, cond = it; uint32_t c = M_WORK;
        it = NONE;
        if (w && (a & 0xFFEFu) == 0xF8C8u) c = (b & 0xFFFu) == bh.o_pit ? M_BUDGET : (b & 0xFFFu) == bh.o_fs || (b & 0xFFFu) == bh.o_eflags ? M_FLAGS : M_CPU;
        else if ((a & 0xFF00u) == 0x3800u && was == M_BUDGET) c = M_BUDGET;                       /* SUBS r0, #n */
        else if ((a & 0xFF0Fu) == 0xBF08u) { it = a >> 4 & 15u; c = it == 9u ? M_BUDGET : it == 4u ? M_TEST : M_JUMP; }
        else if (w && (a & 0xF800u) == 0xF000u && (b & 0xD000u) == 0xD000u) c = cond == 9u ? M_BUDGET : cond == 4u ? M_TEST : was == M_FLAGS ? M_FLAGS : M_JUMP;
        else if (w && (a & 0xFFF0u) == 0xF3A0u && (b & 0x0F00u) == 0x0100u) c = M_INDEX;          /* USAT r1, #12, rm, ASR #12 */
        else if (w && a == 0xF859u && (b & 0xF000u) == 0x1000u) c = M_TABLE;
        else if (w && a == 0xF8D9u && (b & 0xF000u) == 0x1000u) c = M_TABLE;
        else if (a == 0x2900u && was == M_TABLE) c = M_TEST;
        else if (w && (a & 0xFFF0u) == 0xEA50u && (b & 0x0F00u) == 0x0E00u) c = M_TEST;           /* ORRS lr, r1, rm, LSL #.. */
        else if (w && (a & 0xFBC0u) == 0xF100u && (b & 0xD000u) == 0x8000u && was == M_TEST) c = M_TEST;       /* BMI.W */
        else if (w && (a == 0xF3EFu || (a & 0xFFF0u) == 0xF380u)) c = M_FLAGS;                    /* MRS, MSR */
        else if (was == M_FLAGS && w && ((a & 0xFBFFu) == 0xF040u || (a & 0xFBFFu) == 0xF010u)) c = M_FLAGS;  /* ORR r0, r0, #kind; TST r0, #flag */
        else if (was == M_FLAGS && (a & 0xF500u) == 0xB100u) c = M_FLAGS;                         /* CBZ r0 */
        else if (w && ((a & 0xFBF0u) == 0xF240u || (a & 0xFBF0u) == 0xF2C0u || a == 0xF8DFu)) c = M_CONST;     /* MOVW, MOVT, LDR literal */
        else if (w && ((a & 0xFFF0u) == 0xF360u || (a & 0xFFF0u) == 0xF3C0u)) c = M_PART;         /* BFI, UBFX */
        else if (w && ((a & 0xFFE0u) == 0xEB00u || (a & 0xFBE0u) == 0xF100u || (a & 0xFBF0u) == 0xF200u || (a & 0xFBF0u) == 0xF2A0u) && (b & 0x0F00u) == 0u) c = M_EA;     /* ADD, ADDW, SUBW to r0 */
        else if ((a & 0xF000u) == 0xD000u || (a & 0xF800u) == 0xE000u || (a & 0xFF00u) == 0x4700u || (a & 0xF500u) == 0xB100u || (w && (a & 0xF800u) == 0xF000u && (b & 0x8000u))) c = M_JUMP;
        bh_mix[c] += times; was = c; h += w ? 2 : 1;
    }
}
typedef struct { uint32_t at, thunk, id, len; } item_t;
static int item_cmp(const void *a, const void *b) { const uint32_t x = ((const item_t *)a)->at, y = ((const item_t *)b)->at; return x < y ? -1 : x > y; }
EXPORT void bh_cost_fold(void)
{
    static item_t it[4096]; uint32_t n = 0;
    if (!bh.a_code || !bh.a_blk) return;
    const uint32_t base = (AX32(bh.a_code) - bh.cache_lo) >> 1, nb = AX32(bh.a_nblk), nt = bh.a_nthunk ? AX32(bh.a_nthunk) : 0u;
    for (uint32_t i = 0; i < nb && n < 4000u; i++) {
        const uint32_t e = AX32(bh.a_blk + 12u * i);
        it[n++] = (item_t){ base + (AX32(bh.a_blk + 12u * i + 4u) & 0xFFFFu), 0, e & 0xFFFFFFu, e >> 24 };
    }
    for (uint32_t i = 0; i < nt && n < 4095u; i++) {             /* {u8 size, rt, rm; u16 at} */
        const uint8_t *t = axi + (bh.a_thunk + 6u * i - AXI_BASE);
        it[n++] = (item_t){ base + (t[4] | (uint32_t)t[5] << 8), 1, t[0] | (uint32_t)t[1] << 8 | (uint32_t)t[2] << 16, 0 };
    }
    qsort(it, n, sizeof it[0], item_cmp); it[n].at = AHIST_N;
    for (uint32_t i = 0; i < n; i++) {
        uint64_t k = 0; uint32_t last = it[i].at;
        for (uint32_t h = it[i].at; h < it[i + 1].at; h++) if (bh_chist[h][1]) {
            k += bh_chist[h][0]; last = h;
            if (!it[i].thunk) mix((const uint16_t *)(axi + (bh.cache_lo - AXI_BASE)) + h, (uint32_t)(bh_chist[h][0] / bh_chist[h][1]), bh_chist[h][1]);
        }
        if (!k) continue;
        for (uint32_t q = 0, h = (it[i].id * 0x9E3779B1u ^ it[i].thunk) >> 19; q < COST_N; q++, h = (h + 1u) & (COST_N - 1u)) {
            cost_t *c = &bh_costs[h];
            if (c->insns && (c->thunk != it[i].thunk || c->id != it[i].id)) continue;
            c->thunk = it[i].thunk; c->id = it[i].id; if (it[i].len > c->len) c->len = it[i].len;
            c->bytes = 2u * ((i + 1u < n ? it[i + 1].at : last) - it[i].at); c->insns += k; c->times += bh_chist[it[i].at][1]; break;
        }
    }
    memset(bh_chist, 0, sizeof bh_chist);
}
static void arm_count(uc_engine *uc, uint32_t pc, uint32_t size)
{
    if (pc < AXI_BASE || pc - AXI_BASE >= bh.axi_bytes || size > 4096u) return;
    const uint16_t *h = (const uint16_t *)(axi + (pc - AXI_BASE)), *e = h + size / 2u; uint32_t k = 0;
    const int in = pc >= bh.cache_lo && pc < bh.cache_hi;
    for (; h < e; k++) h += (*h & 0xE000u) == 0xE000u && (*h & 0x1800u) ? 2 : 1;
    if (in) {
        if (s_now.on) slow_ends();
        const uint32_t i = (pc - bh.cache_lo) >> 1, gen = *(uint32_t *)(axi + (bh.a_flushes - AXI_BASE));
        if (gen != w_gen) { w_gen = gen; memset(bh_chist, 0, sizeof bh_chist); }
        const int far = pc < bh.far_end;
        if (!w_prev_in || far) w_thunk = 0;
        else {
            const uint16_t *q = (const uint16_t *)(axi + (w_prev_end - AXI_BASE)) - 2;
            if (w_prev_end >= bh.far_end && pc != w_prev_end && (q[0] & 0xF800u) == 0xF000u && (q[1] & 0xD000u) == 0xD000u) { w_thunk = 1; bh_where[W_THUNK][2]++; }
            else if (w_thunk && q[1] == 0x4770u) w_thunk = 0;
        }
        bh_where[far ? pc < bh.far_ret ? W_INOUT : W_LINK : w_thunk ? W_THUNK : W_BLOCK][0] += k; bh_chist[i][0] += k; bh_chist[i][1]++;
        for (uint32_t l = pc >> 5; l <= (pc + size - 1u) >> 5; l++) {
            const uint32_t n = l - (bh.cache_lo >> 5);
            line_seen[(n >> 6) & 63u] |= 1ull << (n & 63u); ic_touch(&bh_ic[0], l); ic_touch(&bh_ic[1], l);
        }
    } else {
        if (pc == bh.a_flush) bh_cost_fold();
        const uint32_t i = (pc - AXI_BASE) >> 1, d = i < AHIST_N ? bh_door[i] : 0u, kind = i < AHIST_N ? bh_kind[i] : 2u;
        if (d && !(d == 1u + W_FLAGS && !w_prev_in)) {
            w_ctx = d - 1u; bh_where[w_ctx][2]++;
            if (w_ctx != W_FLAGS && w_ctx != W_WROTE) w_door = pc;      /* on the way out the flags are made last */
            if (w_ctx == W_XLATE && bh.a_nblk && AX32(bh.a_nblk) > bh_most_blocks) bh_most_blocks = AX32(bh.a_nblk);
            if ((w_ctx == W_MEM || w_ctx == W_FLAGS) && w_prev_in) {
                uint32_t lr; uc_reg_read(uc, UC_ARM_REG_LR, &lr); lr -= 5u + bh.cache_lo;
                if (lr < 2u * AHIST_N && w_ctx == W_FLAGS) mat_from(lr >> 1);
                else if (lr < 2u * AHIST_N) slow_begins(uc, lr >> 1);
            }
        }
        if (kind < 2u) {
            bh_where[w_ctx][kind] += k; bh_ahist[i][0] += k; bh_ahist[i][1]++;
            if (w_ctx == W_XLATE) { bh_xhist[i][0] += k; bh_xhist[i][1]++; }
            for (uint32_t l = pc >> 5; l <= (pc + size - 1u) >> 5; l++) ic_touch(&bh_ic[1], l);
        }
    }
    w_prev_in = (uint32_t)in; w_prev_end = pc + size;
}
EXPORT uint64_t bh_edge;                        /* of what the interpreter ran: staged at a page's end */
EXPORT void bh_count_reset(void)
{
    bh_edge = 0;
    memset(bh_where, 0, sizeof bh_where); memset(bh_xhist, 0, sizeof bh_xhist); memset(bh_ahist, 0, sizeof bh_ahist); memset(bh_chist, 0, sizeof bh_chist);
    bh_most_blocks = 0; memset(bh_mix, 0, sizeof bh_mix); memset(bh_costs, 0, sizeof bh_costs); memset(bh_mats, 0, sizeof bh_mats); memset(bh_slows, 0, sizeof bh_slows); memset(line_seen, 0, sizeof line_seen); bh_ic[0].miss = bh_ic[1].miss = bh_ic[0].lines = bh_ic[1].lines = 0;
}

/* ---- playing ---------------------------------------------------------------- */
enum { PLAY_DONE = 0, PLAY_DIFF, PLAY_FLAGS, PLAY_ARM, PLAY_REF, PLAY_INT, PLAY_WRAP };
enum { D_EIP = 1, D_REGS = 2, D_FLAGS = 4, D_MEM = 8, D_CARD = 16, D_PORTS = 32, D_SLACK = 64, D_STRICT = 128, D_LATCH = 256 };
enum { K_WRAP = 0, K_EXIT = 1, K_BUDGET = 2, K_STOP = 3, K_STATE = 4, K_PAGE = 5 };  /* why the interpreter is at work */
typedef struct {
    uint32_t a_wrap, a_call, a_stop, f_wrote, wpage, ctl, ports, end, dtcm_end;     /* ARM addresses */
    uint32_t cpu, o_regs, o_eip, o_eflags, o_pf, o_pit, o_code_k, o_vfast, o_latch, o_spwrap, o_base[4]; /* ES CS SS DS */
    uint32_t gdt, slice, look, rec2;                            /* rec2: R2 at the wrap */
    uint32_t off;                                               /* 1: the reference alone */
    uint32_t f_tick;                                            /* x86_jit_tick(), once a slice; 0 = there is none */
    uint32_t wpages, a_stopped, a_xlate;                                /* x86_jit_stop: the way out in front of an instruction not taken;
                                                                   x86_jit_translate: nothing came of it, that is the first one */
    uint32_t pit;                                               /* what is left of the slice */
    run_t    at, want, got; uint32_t n, diff, why;              /* `at`: before the run that failed */
    uint32_t key, kind;                                         /* the interpreter's present stretch: where, why */
    uint32_t zero;                                              /* runs in a row that did nothing */
    uint32_t window;                                            /* guest instructions per entry of bh_lines[] */
    uint64_t win, jit, interp, runs, refused, looks, undecided, changed, wrote;
} play_t;
typedef struct { uint32_t eip, kind; uint64_t n, insns; } stopat_t;
EXPORT const uint32_t bh_play_sizes[7] = { sizeof(ctl_t), sizeof(play_t), sizeof(slow_t), sizeof(stopat_t), sizeof(matat_t), sizeof(cost_t), sizeof(struct bench_ctl) };   /* as frame.py has them? */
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
    uint8_t now[GPAGES]; memcpy(now, moved, sizeof now);
    memcpy(axi, sv.elf, p->end - AXI_BASE); memcpy(dtcm, sv.dtcm, p->dtcm_end - DTCM_BASE);
    memcpy(axi + (bh.cache_lo - AXI_BASE), sv.cache, bh.cache_hi - bh.cache_lo);
    uc_ctl_remove_cache(A, (uint64_t)bh.cache_lo, (uint64_t)bh.cache_hi);
    bh.v = sv.v; memcpy(bh.vfast, sv.vfast, sizeof sv.vfast); bh.latch = sv.latch; in_seq = sv.seq;
    for (uint32_t q = 0; q < bh.npages; q++) if (now[q] != moved[q]) memcpy(FRAME(q), prist + q * 4096u, 4096);  /* it moved meanwhile */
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
    c->in_seq = in_seq; c->in_seed = in_seed; c->port_n = 0; c->v = bh.v; c->cut_left = 0;
    if (bh_arm_run(p->a_wrap, p->a_stop, 0)) return -1;
    *n = DT32(p->cpu + p->o_pit) > (c->cut_left ? 64u : pit) ? ~0u : pit - DT32(p->cpu + p->o_pit) - c->cut_left;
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
    if (t < AXI_BASE || t - AXI_BASE >= bh.axi_bytes || !p->wpages) return 0;
    const uint16_t *w = (const uint16_t *)(axi + (t - AXI_BASE));
    for (uint32_t q = lin >> 12; q <= (lin + n - 1u) >> 12; q++) if (w[q & (p->wpages - 1u)] == q) return 1;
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
/* Is it that the translator cannot take what is at eip? It said so now, or (seen:
   a counter at 255 and code never asked again are not told apart) before. */
static int play_untaken(const play_t *p, uint32_t eip, int seen)
{
    if (!bh.arm_count) return 0;
    if (w_door == p->a_stopped || w_door == p->a_xlate) return 1;
    for (uint32_t k = K_STOP; seen && k <= K_PAGE; k += K_PAGE - K_STOP)
        for (uint32_t i = 0, h = (eip * 0x9E3779B1u ^ k * 0x85EBCA6Bu) >> 17; i < STOPS_N && bh_stops[h].n; i++, h = (h + 1) & (STOPS_N - 1))
            if (bh_stops[h].eip == eip && bh_stops[h].kind == k) return 1;
    return 0;
}
/* ... because another page of code has the place of its page among the watched? */
static int play_page_taken(const play_t *p, uint32_t eip)
{
    const uint32_t t = *(uint32_t *)(axi + (p->wpage - AXI_BASE)), g = eip >> 12;
    if (!t || !p->wpages) return 0;
    const uint32_t w = *(uint16_t *)(axi + (t + 2u * (g & (p->wpages - 1u)) - AXI_BASE));
    return w != 0xFFFFu && w != g;
}
/* n guest instructions more. PLAY_DONE, or why it stopped: PLAY_INT in front of
   an interrupt or a far transfer (p->at), else p->at .. p->n and p->want/got. */
EXPORT int bh_play(play_t *p, uint64_t n)
{
#define CAUSE(eip, seen, other) (play_untaken(p, eip, seen) ? play_page_taken(p, eip) ? K_PAGE : K_STOP : (other))
    const uint64_t end = p->jit + p->interp + n; uint32_t skip = 0;
    if (!sv.elf) { sv.elf = big(1u << 20); sv.cache = big(1u << 20); sv.dtcm = big(DTCM_BYTES); if (!sv.elf || !sv.cache || !sv.dtcm) return -1; }
    x_noseg = 2;
    while (p->jit + p->interp < end) {
        run_t *r = &p->at;
        if (!p->pit) {                                          /* a frame of src/main.c: one slice, then the tick */
            p->pit = p->slice;
            if (p->f_tick && !p->off && play_call(p, p->f_tick, (uint32_t)(p->jit + p->interp), 0)) return p->why = PLAY_ARM;
        }
        if (!skip && !p->off && r->eip < bh.npages * 4096u && bh_wrapped[gmem[r->eip]]) {
            uint32_t m = 0; play_save(p);
            const int k = play_arm(p, p->pit, &m);
            if (k == 3) {
                skip = 1; p->refused++;
                const uint32_t kind = p->pit < 40u ? K_BUDGET : r->regs[4] & 3u || DT32(p->cpu + p->o_base[0]) || DT32(p->cpu + p->o_base[1]) || DT32(p->cpu + p->o_base[2])
                                    || DT32(p->cpu + p->o_base[3]) || DT32(p->cpu + p->o_spwrap) ? K_STATE : CAUSE(r->eip, 1, K_WRAP);
                if ((p->kind != K_EXIT && p->kind != K_STOP) || p->key != r->eip) { p->key = r->eip; p->kind = kind; stop_slot(p->key, kind)->n++; }
                continue;
            }
            p->runs++;
            if (play_judge(p, k, m, p->pit, 0)) return p->why;
            p->jit += m; p->pit -= m; *r = p->want;
            play_advance(p);
            p->key = r->eip; p->kind = CAUSE(r->eip, 0, p->pit < 40u ? K_BUDGET : CAUSE(r->eip, 1, K_EXIT)); stop_slot(p->key, p->kind)->n++;
            p->zero = m ? 0 : p->zero + 1; skip = p->zero > 2;  /* it would hand the same jump back for ever */
            continue;
        }
        uint32_t lim = p->pit; if (lim > end - p->jit - p->interp) lim = (uint32_t)(end - p->jit - p->interp);
        const uint32_t edge = x_edge;
        p->want = *r; x_until = !p->off; x_until_min = skip; bh_x86_run(&p->want, lim); x_until = 0; skip = 0; bh_edge += x_edge - edge;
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
