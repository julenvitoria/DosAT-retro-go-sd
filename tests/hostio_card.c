/*
 * THE TIER-1 HARNESS'S CARD (tests/main.c, test_core.elf).
 *
 * The core's C: is a folder on the SD card (x86_hostfs.c), reached through
 * x86_hostio.h; on the console x86_hostio.c answers that from the firmware's
 * FatFs and stdio. The harness has no firmware and no card, so this file
 * answers it from lib/FatFs mounted on dosfile_img, the FAT image a test
 * writes into RAM: the image IS the card, and its root is the title's folder
 * (x86_hostfs_set_root("")). Everything above x86_hostio.h -- x86_hostfs.c,
 * x86_dos.c, the modules -- is the code the console runs.
 *
 * lib/FatFs is compiled here WITHOUT the core's -Df_*=dsk_f_* renames
 * (Makefile), exactly as the firmware's FatFs sits beside the core's
 * x86_hostfs.c, so f_* below is the card and dsk_f_* is the guest's DOS.
 */
#include <stdint.h>
#include <string.h>

#include "ff.h"                 /* lib/FatFs: -Ilib/FatFs */
#include "../x86_hostio.h"

#define CARD_FILES 8            /* x86_hostfs.c holds at most HOSTFS_POOL (3) */

static FIL     card_fil[CARD_FILES];
static uint8_t card_used[CARD_FILES];
static DIR     card_dir[HOSTIO_DIRS];
volatile uint32_t hostio_card_walks;    /* folders read for a name (tests/test_lookups.py) */

/* "/FOO" and "FOO" are the same file on a one-volume FatFs without RPATH;
   the root itself is "". */
static const char *card_path(const char *p)
{
    while (*p == '/')
        p++;
    return p;
}

void *hostio_open(const char *path, const char *mode)
{
    BYTE m;
    int plus = strchr(mode, '+') != NULL;
    switch (mode[0]) {
    case 'r': m = FA_READ | (plus ? FA_WRITE : 0); break;
    case 'w': m = FA_WRITE | FA_CREATE_ALWAYS | (plus ? FA_READ : 0); break;
    case 'a': m = FA_WRITE | FA_OPEN_APPEND | (plus ? FA_READ : 0); break;
    default:  return NULL;
    }
    for (unsigned i = 0; i < CARD_FILES; i++)
        if (!card_used[i]) {
            hostio_card_walks++;
            if (f_open(&card_fil[i], card_path(path), m) != FR_OK)
                return NULL;
            card_used[i] = 1;
            return &card_fil[i];
        }
    return NULL;
}

static int card_slot(void *f)
{
    for (unsigned i = 0; i < CARD_FILES; i++)
        if (f == &card_fil[i] && card_used[i])
            return (int)i;
    return -1;
}

int hostio_close(void *f)
{
    int i = card_slot(f);
    if (i < 0)
        return -1;
    card_used[i] = 0;
    return f_close((FIL *)f) == FR_OK ? 0 : -1;
}

uint32_t hostio_read(void *f, void *dst, uint32_t n)
{
    UINT got = 0;
    if (card_slot(f) < 0 || f_read((FIL *)f, dst, n, &got) != FR_OK)
        return 0;
    return got;
}

uint32_t hostio_write(void *f, const void *src, uint32_t n)
{
    UINT put = 0;
    if (card_slot(f) < 0 || f_write((FIL *)f, src, n, &put) != FR_OK)
        return 0;
    return put;
}

/* stdio's fseek past the end does not grow a file until something is
   written there; FatFs's f_lseek on a writable file does. Only a read
   positions past the end in practice, and a read there gets nothing either
   way, so the position is clamped for reads. */
int hostio_seek(void *f, uint32_t pos, int rd)
{
    FIL *fp = (FIL *)f;
    if (card_slot(f) < 0)
        return -1;
    if (rd && pos > f_size(fp))
        pos = (uint32_t)f_size(fp);
    return f_lseek(fp, pos) == FR_OK ? 0 : -1;
}

int hostio_flush(void *f)
{
    return card_slot(f) >= 0 && f_sync((FIL *)f) == FR_OK ? 0 : -1;
}

int hostio_remove(const char *path)
{
    return f_unlink(card_path(path)) == FR_OK ? 0 : -1;
}

int hostio_rename(const char *from, const char *to)
{
    return f_rename(card_path(from), card_path(to)) == FR_OK ? 0 : -1;
}

int hostio_stat(const char *path, uint32_t *size)
{
    FILINFO fi;
    const char *p = card_path(path);
    if (!p[0])
        return 2;                       /* the root: f_stat refuses it */
    hostio_card_walks++;
    if (f_stat(p, &fi) != FR_OK)
        return 0;
    if (size)
        *size = (uint32_t)fi.fsize;
    return (fi.fattrib & AM_DIR) ? 2 : 1;
}

int hostio_mkdir(const char *path)
{
    FRESULT r = f_mkdir(card_path(path));
    return (r == FR_OK || r == FR_EXIST) ? 0 : -1;
}

int hostio_free(const char *path, uint64_t *free_b, uint64_t *total_b)
{
    DWORD n;
    FATFS *fs;
    (void)path;
    if (f_getfree("", &n, &fs) != FR_OK)
        return -1;
    *free_b = (uint64_t)n * fs->csize * FF_MAX_SS;
    *total_b = (uint64_t)(fs->n_fatent - 2) * fs->csize * FF_MAX_SS;
    return 0;
}

int hostio_opendir(unsigned s, const char *path)
{
    if (s >= HOSTIO_DIRS)
        return -1;
    hostio_card_walks++;
    return f_opendir(&card_dir[s], card_path(path)) == FR_OK ? 0 : -1;
}

void hostio_closedir(unsigned s)
{
    if (s < HOSTIO_DIRS)
        f_closedir(&card_dir[s]);
}

/* FF_USE_LFN 0: every name on the image is already its 8.3 form. */
int hostio_readdir(unsigned s, hostio_ent_t *e)
{
    FILINFO fi;
    if (s >= HOSTIO_DIRS)
        return -1;
    if (f_readdir(&card_dir[s], &fi) != FR_OK)
        return -1;
    if (!fi.fname[0])
        return 0;
    strncpy(e->name, fi.fname, sizeof(e->name) - 1);
    e->name[sizeof(e->name) - 1] = 0;
    e->size = (uint32_t)fi.fsize;
    e->date = fi.fdate;
    e->time = fi.ftime;
    e->attr = fi.fattrib;
    return 1;
}

void hostio_ss_keep(void) { }           /* no savestates in the harness */

/* x86_hostfs.c takes its handle table (HOSTFS_FILES paths and the rest, ~4 KB) from the
   host's allocator once, the AHB heap on the console; here, a static block. */
void *hostio_card_alloc(uint32_t bytes)
{
    static uint64_t heap[540];
    static int taken;
    if (taken || bytes > sizeof heap)
        return NULL;
    taken = 1;
    return heap;
}
