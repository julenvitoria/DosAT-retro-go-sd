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

void *hostio_open(const char *path, const char *mode)
{
    return abi()->fopen(path, mode);
}
int hostio_close(void *f) { return abi()->fclose((FILE *)f); }
uint32_t hostio_read(void *f, void *dst, uint32_t n)
{
    return (uint32_t)abi()->fread(dst, 1, n, (FILE *)f);
}
uint32_t hostio_write(void *f, const void *src, uint32_t n)
{
    return (uint32_t)abi()->fwrite(src, 1, n, (FILE *)f);
}
int hostio_seek(void *f, uint32_t pos)
{
    return abi()->fseek((FILE *)f, (long)pos, SEEK_SET);
}
int hostio_flush(void *f) { return abi()->fflush((FILE *)f); }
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
    if (dir_slot(s))
        abi()->f_closedir(&dirs[s]);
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
