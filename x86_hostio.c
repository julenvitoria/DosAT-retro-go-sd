/*
 * THE FIRMWARE SIDE OF THE FOLDER MOUNT (X86_FOLDER=1, see x86_hostfs.c).
 *
 * Everything here talks to the firmware's own FatFs and stdio through the
 * ABI, and sees the FIRMWARE's ff.h (the SDK include path comes first), so
 * DIR and FILINFO are its LFN layout. x86_hostfs.c sees the core's ff.h; the
 * two meet only through the neutral types in x86_hostio.h, which is why this
 * is a file of its own.
 */
#include <stdint.h>
#include <string.h>
#include <stdio.h>

#include "ff.h"                 /* the FIRMWARE's: SDK include path first */
#include "gw_core_bridge.h"
#include "rg_storage.h"
#include "x86_hostio.h"

extern void *(*x86_io_alloc)(uint32_t bytes);

static const gw_firmware_abi_t *abi(void) { return gw_firmware_abi(); }

/* Every card round trip is timed and charged to io_block_us (main.c). */
#define CYC (*(volatile uint32_t *)0xE0001004u)   /* DWT_CYCCNT */
extern void x86_hostio_charge(uint32_t cycles);
#define CHARGED(T, expr) do { uint32_t t0_ = CYC; T = (expr); \
                              x86_hostio_charge(CYC - t0_); } while (0)

void *hostio_open(const char *path, const char *mode)
{
    void *f;
    CHARGED(f, abi()->fopen(path, mode));
    return f;
}
int hostio_close(void *f)
{
    int r;
    CHARGED(r, abi()->fclose((FILE *)f));
    return r;
}
/*
 * READS STAY 1 KB-ALIGNED ON THE CARD (2026-12-13).
 *
 * The firmware builds FatFs with FF_FS_TINY 1: ONE sector window shared by
 * every open file. A read that starts or ends inside a sector goes through
 * it, and if the XMS store or the pagefile left a half-written sector there,
 * that sector is written back first. A .dsk never paid it -- the core's own
 * FatFs asks the image for whole sectors -- but a game file is read at
 * whatever offset the game likes: Kyrandia's loader paid 6.5 s for its file
 * reads from the folder against ~1.4-2 s from the .dsk (console).
 *
 * So a read stream is only ever positioned on a 1 KB boundary (hostio_seek
 * with rd: seek down, refill the stdio buffer there, step forward inside
 * it), its refills are then whole 1 KB, and a large read takes the
 * buffered bytes, the whole kilobytes straight to dst (x86_sd_fread: one
 * card command), and only the remainder through the buffer. Uses newlib's
 * FILE layout (_p, _r), as x86_sd_fread already does.
 */
extern size_t x86_sd_fread(void *buf, size_t n, void *f);   /* main.c */
static uint32_t aligned_read(FILE *fp, uint8_t *d, uint32_t n)
{
    uint32_t done = (uint32_t)fp->_r < n ? (uint32_t)fp->_r : n;
    if (done) {
        memcpy(d, fp->_p, done);
        fp->_p += done;
        fp->_r -= (int)done;
    }
    uint32_t bulk = (n - done) & ~1023u;
    if (bulk && fp->_r == 0) {
        uint32_t got = (uint32_t)x86_sd_fread(d + done, bulk, fp);
        done += got;
        if (got < bulk)
            return done;
    }
    if (done < n)
        done += (uint32_t)abi()->fread(d + done, 1, n - done, fp);
    return done;
}
uint32_t hostio_read(void *f, void *dst, uint32_t n)
{
    uint32_t r;
    CHARGED(r, aligned_read((FILE *)f, (uint8_t *)dst, n));
    return r;
}
uint32_t hostio_write(void *f, const void *src, uint32_t n)
{
    uint32_t r;
    CHARGED(r, (uint32_t)abi()->fwrite(src, 1, n, (FILE *)f));
    return r;
}
static int aligned_seek(FILE *fp, uint32_t pos)
{
    uint32_t a = pos & ~1023u;
    uint8_t c;
    if (abi()->fseek(fp, (long)a, SEEK_SET) != 0)
        return -1;
    if (pos == a)
        return 0;
    /* One byte through the buffer refills it with the whole aligned 1 KB;
       the rest of the way to pos is a step inside that buffer. */
    if (abi()->fread(&c, 1, 1, fp) == 1 && (uint32_t)fp->_r >= pos - a - 1u) {
        fp->_p += pos - a - 1u;
        fp->_r -= (int)(pos - a - 1u);
        return 0;
    }
    return abi()->fseek(fp, (long)pos, SEEK_SET);   /* past EOF: plain */
}
int hostio_seek(void *f, uint32_t pos, int rd)
{
    int r;
    if (rd)
        CHARGED(r, aligned_seek((FILE *)f, pos));
    else
        CHARGED(r, abi()->fseek((FILE *)f, (long)pos, SEEK_SET));
    return r;
}
int hostio_flush(void *f)
{
    int r;
    CHARGED(r, abi()->fflush((FILE *)f));
    return r;
}
int hostio_remove(const char *path) { return abi()->remove(path); }
int hostio_rename(const char *from, const char *to)
{
    return rg_storage_rename(from, to) ? 0 : -1;
}
int hostio_stat(const char *path, uint32_t *size)
{
    rg_stat_t st = rg_storage_stat(path);
    if (!st.exists)
        return 0;
    if (size)
        *size = (uint32_t)st.size;
    return st.is_dir ? 2 : 1;
}
int hostio_mkdir(const char *path) { return rg_storage_mkdir(path) ? 0 : -1; }
int hostio_free(const char *path, uint64_t *free_b, uint64_t *total_b)
{
    return rg_storage_free_space(path, free_b, total_b) ? 0 : -1;
}

/* ---- directories ---------------------------------------------------------
   A few firmware DIR objects, from the AHB heap on first use (NOT .bss: that
   is the guest's page pool). Slot 0 is FindFirst/FindNext's, the others are
   for short scans (f_stat, a module's rename). */
static DIR *dirs;

static int dir_slot(unsigned s)
{
    if (s >= HOSTIO_DIRS)
        return 0;
    if (!dirs) {
        dirs = (DIR *)x86_io_alloc(HOSTIO_DIRS * sizeof(DIR));
        if (!dirs)
            return 0;
        memset(dirs, 0, HOSTIO_DIRS * sizeof(DIR));
    }
    return 1;
}

int hostio_opendir(unsigned s, const char *path)
{
    if (!dir_slot(s))
        return -1;
    return abi()->f_opendir(&dirs[s], path) == FR_OK ? 0 : -1;
}

void hostio_closedir(unsigned s)
{
    if (s < HOSTIO_DIRS && dirs)        /* never allocates: nothing to close */
        abi()->f_closedir(&dirs[s]);
}

/* The DIRs are this session's heap: the pointer survives a savestate load. */
void x86_ss_keep(void *p, uint32_t bytes);
__attribute__((section(".text.__uc.hostio_ss_keep"), noinline))
void hostio_ss_keep(void)
{
    x86_ss_keep(&dirs, sizeof dirs);
}

/* The DOS name of a directory entry: its 8.3 alias when it has a long name,
   else the name itself, upper-cased. 0 when it has none a DOS program could
   use (an exFAT long name, which has no alias): the entry is skipped. */
static int dos_name(const FILINFO *fi, char *out)
{
    const char *n = fi->altname[0] && fi->altname[0] != '?' ? fi->altname
                                                             : fi->fname;
    unsigned len = strlen(n), dot = 0;
    if (len == 0 || len > 12)
        return 0;
    for (unsigned i = 0; i < len; i++) {
        char c = n[i];
        if (c == '.') {
            if (dot++ || i == 0 || i > 8 || len - i - 1 > 3)
                return 0;
        } else if (!dot && i >= 8) {
            return 0;
        } else if (c == ' ' || c == '?' || (unsigned char)c >= 0x80) {
            return 0;
        }
        out[i] = (c >= 'a' && c <= 'z') ? (char)(c - 32) : c;
    }
    out[len] = 0;
    return 1;
}

int hostio_readdir(unsigned s, hostio_ent_t *e)
{
    FILINFO fi;
    if (!dir_slot(s))
        return -1;
    for (;;) {
        if (abi()->f_readdir(&dirs[s], &fi) != FR_OK)
            return -1;
        if (!fi.fname[0])
            return 0;
        if (!dos_name(&fi, e->name))
            continue;
        e->size = (uint32_t)fi.fsize;
        e->date = fi.fdate;
        e->time = fi.ftime;
        e->attr = fi.fattrib;
        return 1;
    }
}
