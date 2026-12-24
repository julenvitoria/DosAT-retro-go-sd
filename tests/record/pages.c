/* QEMU TCG plugin: which 4 KB pages a DOS title touches, minutes of it, for ../pager/replay.py.
 *   -plugin pages.so,ctl=FILE,out=PREFIX         FILE as in blocks.c
 * PREFIX.pag: three u32 per event: page 0..11 | 1 = store, 2 = code, 0 = read 12..13 | instructions since the
 * event before 14..31; accesses to the page since its own last event; a hash of what is in the page (a title
 * often stores what is already there). A page is said again GAP instructions later. */
#include "qplug.h"
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#define EXPORT __attribute__((visibility("default")))
EXPORT int qemu_plugin_version = 4;
#define GAP 2000u
static volatile uint32_t *ctl; static FILE *out; static uint64_t now, last_ev; static uint64_t last[3][4096]; static uint32_t acc[4096], nev, sum[4096], shadow[1u << 22];
static inline uint32_t mix(uint32_t w, uint32_t v) { v = (v ^ w * 0x9E3779B1u) * 0x85EBCA6Bu; v ^= v >> 15; return v * 0xC2B2AE35u; }
static void put(uint32_t a, uint64_t v, uint32_t n)
{
    while (n) {
        uint32_t w = a >> 2, o = a & 3u, k = 4u - o < n ? 4u - o : n, m = (k == 4u ? ~0u : (1u << 8 * k) - 1u) << 8 * o;
        if (w >= 1u << 22) return;
        uint32_t old = shadow[w], new = (old & ~m) | ((uint32_t)v << 8 * o & m);
        if (new != old) { shadow[w] = new; sum[w >> 10] += mix(w, new) - mix(w, old); }
        a += k; n -= k; v = k == 8u ? 0 : v >> 8 * k;
    }
}
static inline void ev(uint32_t p, uint32_t kind)
{
    acc[p]++;
    if (now - last[kind][p] < GAP) return;
    last[kind][p] = now; if (kind) last[0][p] = now;
    while (now - last_ev > 0x3FFFFu) { uint32_t e[3] = { 3u << 12 | 0x3FFFFu << 14, 0, 0 }; fwrite(e, 4, 3, out); last_ev += 0x3FFFFu; }
    uint32_t e[3] = { p | kind << 12 | (uint32_t)(now - last_ev) << 14, acc[p], sum[p] }; fwrite(e, 4, 3, out); last_ev = now; acc[p] = 0; if (!(++nev & 1023)) ctl[4] = nev / 1000;
}
typedef struct { uint32_t p, q, n; } bb;
static void ex(unsigned c, void *u) { bb *b = u; (void)c; now += b->n; *(volatile uint64_t *)ctl = now; if (!ctl[2]) { last_ev = now; return; } if (b->p < 4096) ev(b->p, 2); if (b->q != b->p && b->q < 4096) ev(b->q, 2); }
static void mem(unsigned c, qemu_plugin_meminfo_t i, uint64_t va, void *u)
{
    (void)c; (void)u; const int st = qemu_plugin_mem_is_store(i);
    if (va >= 1u << 24) return;
    if (st) {                                                   /* since the start: what is in memory has to be known */
        qemu_plugin_mem_value v = qemu_plugin_mem_get_value(i);
        put((uint32_t)va, v.type == 0 ? v.data.u8 : v.type == 1 ? v.data.u16 : v.type == 2 ? v.data.u32 : v.data.u64, v.type > 3 ? 8 : 1u << v.type);
    }
    if (ctl[2]) ev((uint32_t)va >> 12, st);
}
static void tr(qemu_plugin_id_t id, struct qemu_plugin_tb *tb)
{
    (void)id; size_t n = qemu_plugin_tb_n_insns(tb), nb = 0; uint8_t t[16];
    for (size_t i = 0; i < n; i++) { struct qemu_plugin_insn *in = qemu_plugin_tb_get_insn(tb, i); nb += qemu_plugin_insn_data(in, t, 16); qemu_plugin_register_vcpu_mem_cb(in, mem, QEMU_PLUGIN_CB_NO_REGS, QEMU_PLUGIN_MEM_RW, 0); }
    bb *b = malloc(sizeof *b); uint32_t va = (uint32_t)qemu_plugin_tb_vaddr(tb); b->p = va >> 12; b->q = (va + (nb ? nb - 1 : 0)) >> 12; b->n = n;
    qemu_plugin_register_vcpu_tb_exec_cb(tb, ex, QEMU_PLUGIN_CB_NO_REGS, b);
}
static void fin(qemu_plugin_id_t id, void *u) { (void)id; (void)u; fclose(out); fprintf(stderr, "pages: %u events, %llu insns\n", nev, (unsigned long long)now); }
EXPORT int qemu_plugin_install(qemu_plugin_id_t id, const qemu_info_t *inf, int argc, char **argv)
{
    (void)inf; const char *c = 0, *o = 0;
    for (int i = 0; i < argc; i++) { if (!strncmp(argv[i], "ctl=", 4)) c = argv[i] + 4; if (!strncmp(argv[i], "out=", 4)) o = argv[i] + 4; }
    int fd = c ? open(c, O_RDWR) : -1; if (fd < 0 || !o) return -1;
    ctl = mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0); close(fd);
    char p[600]; snprintf(p, sizeof p, "%s.pag", o); out = fopen(p, "wb"); now = 1u << 20;
    qemu_plugin_register_vcpu_tb_trans_cb(id, tr); qemu_plugin_register_atexit_cb(id, fin, 0); return 0;
}
