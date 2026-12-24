/* QEMU TCG plugin: records which guest basic blocks run, in order, and every
 * guest memory access. Used to size a translation cache for DosAT on the PC.
 *
 *   -plugin blocks.so,ctl=FILE,out=PREFIX        (record.py builds it and passes this)
 *
 * FILE is a 4 KB shared page: [0] u64 guest instructions so far (we write),
 * [2] u32 mode (the driver writes: 0 count only, 1 record), [3] u32 records
 * allowed (millions), [4] u32 records written (thousands).
 * PREFIX.trz: u32 stream. bit31=1: block id in bits 0..23. bit31=0: a memory
 * access, bits 0..24 linear address, 25..26 size shift, 27 store.
 * PREFIX.bbs: the block table, see fin(). */
#include "qplug.h"
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#define EXPORT __attribute__((visibility("default")))
EXPORT int qemu_plugin_version = 4;

typedef struct bb { struct bb *next; uint32_t id, va, hash; uint16_t ni, nb;
    uint32_t ntrans; uint64_t nexec, nexec_w; uint8_t *lens, *code; } bb_t;
static bb_t *tab[1 << 18];
static bb_t **all; static uint32_t nall, capall;
static volatile uint32_t *ctl; static char prefix[512];
static FILE *trz; static uint32_t *buf; static uint32_t nbuf; static uint64_t nrec;
#define NB (1u << 20)

static void put(uint32_t v)
{
    if (nrec >= (uint64_t)ctl[3] * 1000000u) { ctl[2] = 0; return; }
    buf[nbuf++] = v; nrec++;
    if (nbuf == NB) { fwrite(buf, 4, NB, trz); nbuf = 0; ctl[4] = (uint32_t)(nrec / 1000); }
}
static void ex(unsigned c, void *u)
{
    bb_t *b = u; (void)c;
    *(volatile uint64_t *)ctl += b->ni; b->nexec++;
    if (ctl[2]) { b->nexec_w++; put(0x80000000u | b->id); }
}
static void mem(unsigned c, qemu_plugin_meminfo_t i, uint64_t va, void *u)
{
    (void)c; (void)u;
    if (ctl[2])
        put(((uint32_t)va & 0x1FFFFFFu) | ((qemu_plugin_mem_size_shift(i) & 3u) << 25) |
            (qemu_plugin_mem_is_store(i) ? 1u << 27 : 0));
}
static void tr(qemu_plugin_id_t id, struct qemu_plugin_tb *tb)
{
    (void)id;
    size_t n = qemu_plugin_tb_n_insns(tb); uint8_t code[8192], lens[600]; size_t nb = 0;
    for (size_t i = 0; i < n && i < 600 && nb < 8000; i++) {
        struct qemu_plugin_insn *in = qemu_plugin_tb_get_insn(tb, i);
        size_t l = qemu_plugin_insn_data(in, code + nb, 16); lens[i] = (uint8_t)l; nb += l;
        qemu_plugin_register_vcpu_mem_cb(in, mem, QEMU_PLUGIN_CB_NO_REGS, QEMU_PLUGIN_MEM_RW, 0);
    }
    uint32_t va = (uint32_t)qemu_plugin_tb_vaddr(tb), h = 2166136261u ^ va;
    for (size_t i = 0; i < nb; i++) h = (h ^ code[i]) * 16777619u;
    h ^= (uint32_t)n * 0x9E3779B1u;
    bb_t *b = tab[h >> 14];
    for (; b; b = b->next)
        if (b->hash == h && b->va == va && b->ni == n && b->nb == nb && !memcmp(b->code, code, nb)) break;
    if (!b) {
        b = calloc(1, sizeof *b); b->id = nall; b->va = va; b->hash = h; b->ni = (uint16_t)n; b->nb = (uint16_t)nb;
        b->code = malloc(nb); memcpy(b->code, code, nb); b->lens = malloc(n); memcpy(b->lens, lens, n);
        b->next = tab[h >> 14]; tab[h >> 14] = b;
        if (nall == capall) { capall = capall ? capall * 2 : 65536; all = realloc(all, capall * sizeof *all); }
        all[nall++] = b;
    }
    b->ntrans++;
    qemu_plugin_register_vcpu_tb_exec_cb(tb, ex, QEMU_PLUGIN_CB_NO_REGS, b);
}
static void fin(qemu_plugin_id_t id, void *u)
{
    (void)id; (void)u;
    fwrite(buf, 4, nbuf, trz); fclose(trz);
    char p[600]; snprintf(p, sizeof p, "%s.bbs", prefix); FILE *f = fopen(p, "wb");
    fwrite(&nall, 4, 1, f);
    for (uint32_t i = 0; i < nall; i++) {
        bb_t *b = all[i]; uint32_t h[4] = { b->va, b->ni | ((uint32_t)b->nb << 16), b->ntrans, 0 };
        fwrite(h, 4, 4, f); fwrite(&b->nexec, 8, 1, f); fwrite(&b->nexec_w, 8, 1, f);
        fwrite(b->lens, 1, b->ni, f); fwrite(b->code, 1, b->nb, f);
    }
    fclose(f);
    fprintf(stderr, "blocks: %u blocks, %llu records, %llu insns\n", nall, (unsigned long long)nrec,
            (unsigned long long)*(volatile uint64_t *)ctl);
}
EXPORT int qemu_plugin_install(qemu_plugin_id_t id, const qemu_info_t *inf, int argc, char **argv)
{
    (void)inf; const char *c = 0;
    for (int i = 0; i < argc; i++) {
        if (!strncmp(argv[i], "ctl=", 4)) c = argv[i] + 4;
        if (!strncmp(argv[i], "out=", 4)) snprintf(prefix, sizeof prefix, "%s", argv[i] + 4);
    }
    if (!c || !prefix[0]) { fprintf(stderr, "blocks: ctl= and out= are required\n"); return -1; }
    int fd = open(c, O_RDWR); if (fd < 0) { perror(c); return -1; }
    ctl = mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0); close(fd);
    char p[600]; snprintf(p, sizeof p, "%s.trz", prefix); trz = fopen(p, "wb"); buf = malloc(NB * 4);
    qemu_plugin_register_vcpu_tb_trans_cb(id, tr); qemu_plugin_register_atexit_cb(id, fin, 0); return 0;
}
