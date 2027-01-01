/*
 * THE FOLDER MOUNT: the guest's C: is a folder on the SD card (/dos/<TITLE>/).
 *
 * The DOS layer (x86_dos.c, the modules) is written against the FatFs API,
 * renamed dsk_f_* (Makefile.core) so it cannot meet the firmware's own. This
 * file answers it: the dsk_f_* entry points and the FIL/DIR/FILINFO/FATFS
 * types of the core's ff.h, implemented on the FIRMWARE's files
 * (x86_hostio.c; in the tier-1 harness, tests/hostio_card.c).
 *
 * ---- HANDLES: THE FIRMWARE HAS SIX ------------------------------------------
 * The firmware's stdio holds MAX_OPEN_FILES (6) FILEs for the whole system,
 * and the core already keeps the pagefile's and the XMS file's open (and a
 * CD image's). A DOS program may hold 16. So a DOS file is a PATH and a
 * POSITION (hf[], AHB heap), and only HOSTFS_POOL of them hold a real FILE at
 * once, least recently used out: a handle that comes back after eviction is
 * reopened and sought (x86_hostfs_reopens counts that; it is THE number to
 * watch for a title that is slower from a folder than from a .dsk).
 *
 * ---- ONE LOOKUP IS A WALK OF THE CARD ----------------------------------------
 * Asking for a name reads the card's root, /dos with every title in it, and the
 * title's folder, sector by sector. Duke Nukem 2 loads a level as 430 pictures,
 * and for EACH asks for a loose file that is not there (AH=43h, 3Dh), then for
 * its pack (43h, 3Dh), reads 1 KB of it and closes it: eight walks a picture,
 * 22 s of "Get Ready" against DOSBox-X's 6 (2027-01-01). So:
 *   - the last SEEN answers are kept (seen[]), "no such file" among them, and
 *     forgotten by anything that changes the card: seen_forget();
 *   - the last file closed keeps its firmware FILE (GHOST), if the guest wrote
 *     nothing to it and it is the ONLY one, until another file is opened: no
 *     more firmware files are ever open than a moment before the close.
 *
 * ---- NAMES ------------------------------------------------------------------
 * The guest sees each entry's 8.3 alias (x86_hostio.c dos_name), and opens by
 * it: FatFs resolves an alias in a path as well as the long name. An exFAT
 * card has no aliases, so there a title's files must have 8.3 names (the
 * conversion script makes sure of it).
 *
 * The FATFS the DOS layer reads (AH=36h, 1Ch, IOCTL 440Dh) is invented: a
 * FAT32 volume of 32 KB clusters as big as the card, with its free space.
 */
#include <stdint.h>
#include <string.h>

#include "lib/FatFs/ff.h"
#include "x86_hostio.h"
#include "x86_cd.h"

extern void *(*x86_io_alloc)(uint32_t bytes);

#define HOSTFS_FILES 24         /* FIL objects alive at once (DOS 16 + FCB + loaders) */
#define HOSTFS_POOL  3          /* of them holding a real firmware FILE */
#define HOSTFS_PATH  128
#define DOS_MAX_FILES 16        /* x86_dos.c's */
#define HF_BYTES (HOSTFS_FILES * sizeof(hostfs_file_t) + DOS_MAX_FILES * sizeof(FIL))  /* a savestate's */
#define SEEN 8                  /* names whose answer is kept */
#define GHOST 0xFFu             /* pool owner: closed by the guest, still open */
#define HOSTFS_CLUS  32768u     /* the invented volume's cluster */

volatile uint32_t x86_hostfs_reopens;
volatile uint32_t x86_hostfs_opens;
volatile uint32_t x86_hostfs_ghosts;    /* an open that found its FILE still there */

typedef struct {
    char    path[HOSTFS_PATH];  /* "" = free */
    int8_t  slot;               /* pool slot holding its FILE, or -1 */
    uint8_t was_open;
} hostfs_file_t;

typedef struct {
    void    *fp;
    uint8_t  owner;             /* hf index + 1, 0 = free */
    uint8_t  wr;
    uint8_t  last;              /* 1 read, 2 write: stdio needs a seek between */
    uint8_t  dirty;             /* written to: its close is a real one */
    uint32_t pos;
    uint32_t lru;
} hostfs_real_t;

typedef struct {
    uint32_t     key;           /* path_key(), 0 = free */
    uint32_t     there;         /* 0: surely no such name */
    hostio_ent_t e;
} hostfs_seen_t;

static char root[48] = "/dos";
static hostfs_file_t *hf;       /* HOSTFS_FILES of them, then dos_files, then seen[SEEN] */
FIL *dos_files;                 /* INT 21h's (x86_dos.c): 640 bytes the guest's frames do without */
static uint32_t ghost_key;      /* the GHOST's path */
static hostfs_real_t pool[HOSTFS_POOL];
static uint32_t tick;
static FATFS *vol;
static DIR *dir_owner[HOSTIO_DIRS];

void x86_hostfs_set_root(const char *r)
{
    strncpy(root, r, sizeof(root) - 1);
    root[sizeof(root) - 1] = 0;
}

/*
 * THE OTHER LETTERS. x86_dos.c hands a path on A: as "A:/..." and one on the
 * CD as "D:/..." (any letter but A); a bare path is C:.
 *
 *   A: is a FOLDER INSIDE C: (`mount a DISCOS\DISCO1`): an installer that
 *      copies from A: to C: reads the floppies' files from there, and the
 *      OSK's disk key moves A: to a sibling folder ("insert disk 2").
 *   D: is the CD image (x86_cd.c): only reached here by what reads a file
 *      through FatFs rather than INT 21h -- the program loader, so a program
 *      ON the CD can run. Read-only.
 */
static char a_dir[40];

void x86_hostfs_set_a(const char *d)
{
    unsigned n = 0;
    if (d[0] && d[1] == ':')
        d += 2;
    while (*d == '/' || *d == '\\')
        d++;
    for (; *d && n < sizeof(a_dir) - 1; d++)
        a_dir[n++] = (char)(*d == '\\' ? '/' : *d);
    while (n && a_dir[n - 1] == '/')
        n--;
    a_dir[n] = 0;
    /* A: stays inside the title's folder, like everything else here: a
       `mount a ..\OTHER` gets no A: at all rather than another title's. */
    if (strstr(a_dir, ".."))
        a_dir[0] = 0;
}

const char *x86_hostfs_a(void) { return a_dir; }

static int is_cd(const TCHAR *p)
{
    return p[0] && p[1] == ':' && p[0] != 'A';
}

static int full_path(const TCHAR *p, char *out)
{
    unsigned n = strlen(root), a = 0;
    if (p[0] == 'A' && p[1] == ':') {
        p += 2;
        a = strlen(a_dir);
    }
    while (*p == '/' || *p == '\\')
        p++;
    unsigned len = strlen(p);
    if (n + a + 3 + len > HOSTFS_PATH)
        return -1;
    memcpy(out, root, n);
    if (a) {
        out[n++] = '/';
        memcpy(out + n, a_dir, a);
        n += a;
    }
    /* The guest's part goes UPPERCASE, as DOS stores every name: lookups are
       case-blind either way, but what a program CREATES kept its own case --
       Gunship 2000's installer made mps/, gs2000/ and Gs2000.com (console,
       2026-12-14). The title's own root and A:'s folder keep theirs. */
    if (len) {
        out[n++] = '/';
        for (unsigned i = 0; i < len; i++) {
            char c = p[i];
            out[n++] = (c >= 'a' && c <= 'z') ? (char)(c - 32) : c;
        }
    }
    out[n] = 0;
    return 0;
}

/* ---- what the card answered ------------------------------------------------ */

static int dir_take(DIR *dp);

static int hf_make(void)
{
    const uint32_t n = HF_BYTES + SEEN * sizeof(hostfs_seen_t);
    if (!hf && x86_io_alloc) {
        hf = (hostfs_file_t *)x86_io_alloc(n);
        if (hf)
            memset(hf, 0, n);
    }
    dos_files = (FIL *)(hf + HOSTFS_FILES);
    return hf != NULL;
}

/* FNV-1a. Every path here is upper case but the title's own root, a constant. */
static uint32_t path_key(const char *p)
{
    uint32_t h = 0x811C9DC5u;
    while (*p)
        h = (h ^ (uint8_t)*p++) * 0x01000193u;
    return h | 1u;
}

static hostfs_seen_t *seen_tab(void)
{
    return (hostfs_seen_t *)((char *)hf + HF_BYTES);
}

static void seen_forget(void)
{
    if (hf)
        memset(seen_tab(), 0, SEEN * sizeof(hostfs_seen_t));
}

/* A name that can only be the directory entry's own: no long name stands
   behind it under another alias, which the card finds and a scan does not. */
static int plain_83(const char *n)
{
    unsigned run = 0, max = 8;
    for (; *n; n++) {
        if (*n == '.' && max == 8u)
            run = 0, max = 3;
        else if (((uint8_t)(*n - 'A') > 25u && (uint8_t)(*n - '0') > 9u && *n != '_') || ++run > max)
            return 0;
    }
    return 1;
}

/* What `p` is: 1 there, and *e is its entry; 0 no such name; -1 the scan did
   not see it, or could not. By scanning the parent: the firmware's stat has
   no date and no attributes, and a DOS program reads both (AH=43h, 4Eh's first
   match, FCB open). Only what is certain is kept. `p` comes back as it was. */
static int look(char *p, hostio_ent_t *e)
{
    static uint8_t turn;
    hostfs_seen_t *t;
    uint32_t key = path_key(p);
    char *slash = strrchr(p, '/');
    int r = -1;
    if (!hf_make() || !slash || strlen(slash) > 13u)
        return -1;
    t = seen_tab();
    for (unsigned i = 0; i < SEEN; i++)
        if (t[i].key == key) {
            *e = t[i].e;
            return (int)t[i].there;
        }
    DIR scan;
    int s = dir_take(&scan);
    if (s < 0)
        return -1;
    *slash = 0;
    if (hostio_opendir((unsigned)s, p[0] ? p : "/") == 0) {
        while ((r = hostio_readdir((unsigned)s, e)) == 1 && strcasecmp(e->name, slash + 1))
            ;
        hostio_closedir((unsigned)s);
        if (r == 0 && !plain_83(slash + 1))
            r = -1;
    }
    *slash = '/';
    dir_owner[s] = 0;
    if (r >= 0) {
        t += turn++ % SEEN;
        t->key = key;
        t->there = (uint32_t)r;
        t->e = *e;
    }
    return r;
}

/* ---- the real-FILE pool --------------------------------------------------- */

static void pool_drop(unsigned s)
{
    if (!pool[s].owner)
        return;
    hostio_close(pool[s].fp);
    if (pool[s].owner != GHOST)
        hf[pool[s].owner - 1].slot = -1;
    if (pool[s].dirty)
        seen_forget();                  /* its entry changes as it closes */
    pool[s].owner = 0;
}

static void ghost_drop(void)
{
    for (unsigned s = 0; s < HOSTFS_POOL; s++)
        if (pool[s].owner == GHOST)
            pool_drop(s);
}

/* The card is about to change under a name. */
static void card_changes(void)
{
    ghost_drop();
    seen_forget();
}

/* The guest closed the handle in slot `s`. */
static void pool_close(unsigned s)
{
    unsigned live = 0;
    for (unsigned i = 0; i < HOSTFS_POOL; i++)
        live += pool[i].owner != 0;
    if (pool[s].dirty || live != 1) {
        pool_drop(s);
        return;
    }
    hostfs_file_t *h = &hf[pool[s].owner - 1];
    ghost_key = path_key(h->path);
    h->slot = -1;
    pool[s].owner = GHOST;
}

static unsigned pool_victim(void)
{
    unsigned v = 0;
    for (unsigned s = 0; s < HOSTFS_POOL; s++) {
        if (!pool[s].owner)
            return s;
        if (pool[s].lru < pool[v].lru)
            v = s;
    }
    return v;
}

/* SAVESTATES (src/main.c ss_save/ss_load). What the guest has open -- hf[],
   a path per handle -- is MACHINE state, but it lives in the AHB heap, which
   no state region covers: a state resumed in another session (the launcher's
   resume after POWER) found its handles in whatever that session's heap held,
   and Doom died "W_ReadLump: only read 0" (console, 2026-12-18). So ss_save
   appends hf[] (x86_hostfs_ss_block) and ss_load reads it back. The pool,
   `tick` and the pointer to hf[] are THIS session's and survive the load
   (x86_hostfs_ss_keep); after it, x86_hostfs_ss_loaded lets the pool's FILEs
   go -- no restored handle owns one -- and every handle reopens on use. */
void x86_ss_keep(void *p, uint32_t bytes);

__attribute__((section(".text.__uc.x86_hostfs_ss_keep"), noinline))
void x86_hostfs_ss_keep(void)
{
    x86_ss_keep(&hf, sizeof hf);
    x86_ss_keep(pool, sizeof pool);
    x86_ss_keep(&tick, sizeof tick);
    hostio_ss_keep();
}

/* hf[] and its size; `alloc` for the load, which may come before this
   session opened any file. NULL (0 bytes) when there is none. */
__attribute__((section(".text.__uc.x86_hostfs_ss_block"), noinline))
void *x86_hostfs_ss_block(uint32_t *bytes, int alloc)
{
    *bytes = 0;
    if (alloc)
        hf_make();
    if (hf)
        *bytes = HF_BYTES;
    return hf;
}

__attribute__((section(".text.__uc.x86_hostfs_ss_loaded"), noinline))
void x86_hostfs_ss_loaded(void)
{
    for (unsigned s = 0; s < HOSTFS_POOL; s++)
        if (pool[s].owner) {
            hostio_close(pool[s].fp);
            pool[s].owner = 0;
        }
    hf_make();                          /* dos_files is this session's again */
    seen_forget();
    if (hf)
        for (unsigned i = 0; i < HOSTFS_FILES; i++)
            hf[i].slot = -1;
    for (unsigned d = 0; d < HOSTIO_DIRS; d++)
        hostio_closedir(d);             /* a search of this session's */
}

/* THE CONSOLE SLEEPS (POWER in a game): the firmware closes every file it
   has before it powers the card down and reopens none on the way back
   (src/main.c, x86_sleep_flush/x86_sleep_wake). Before: what a handle still
   buffers goes to the card. After: every pool slot lets its dead FILE go, so
   the next access through real() reopens it and seeks, as after an eviction. */
void x86_hostfs_sleep_flush(void)
{
    for (unsigned s = 0; s < HOSTFS_POOL; s++)
        if (pool[s].owner && pool[s].wr)
            hostio_flush(pool[s].fp);
}

void x86_hostfs_wake(void)
{
    for (unsigned s = 0; s < HOSTFS_POOL; s++)
        pool_drop(s);
    seen_forget();                      /* the card may have been elsewhere */
}

/* The firmware FILE behind `fp`, positioned at fp->fptr for an `op` (1 read,
   2 write), or NULL. */
static void *real(FIL *fp, unsigned op)
{
    unsigned id = fp->obj.id - 1u;
    hostfs_file_t *h = &hf[id];
    int s = h->slot;
    if (s < 0) {
        unsigned wr = (fp->flag & FA_WRITE) != 0;
        void *f = NULL;
        for (unsigned g = 0; g < HOSTFS_POOL; g++)
            if (pool[g].owner == GHOST && pool[g].wr >= wr && ghost_key == path_key(h->path)) {
                s = (int)g;             /* the one just closed: as it was */
                f = pool[g].fp;
                x86_hostfs_ghosts++;
            }
        if (!f) {
            ghost_drop();
            for (unsigned tries = 0; tries <= HOSTFS_POOL && !f; tries++) {
                s = (int)pool_victim();
                pool_drop((unsigned)s);
                f = hostio_open(h->path, wr ? "r+b" : "rb");
                /* another stdio user may hold a firmware slot for a moment:
                   give back one more of ours and try again */
            }
            if (!f)
                return NULL;
            pool[s].fp = f;
            pool[s].wr = (uint8_t)wr;
            pool[s].pos = 0;
            pool[s].last = 1;
            pool[s].dirty = 0;
        }
        if (h->was_open)
            x86_hostfs_reopens++;
        h->was_open = 1;
        h->slot = (int8_t)s;
        pool[s].owner = (uint8_t)(id + 1u);
    }
    pool[s].lru = ++tick;
    if (op == 2) {
        pool[s].dirty = 1;
        seen_forget();
    }
    if (pool[s].pos != fp->fptr || pool[s].last != op) {
        if (hostio_seek(pool[s].fp, (uint32_t)fp->fptr, op == 1) != 0)
            return NULL;
        pool[s].pos = (uint32_t)fp->fptr;
    }
    pool[s].last = (uint8_t)op;
    return pool[s].fp;
}

/* ---- files ----------------------------------------------------------------- */

FRESULT f_open(FIL *fp, const TCHAR *path, BYTE mode)
{
    char p[HOSTFS_PATH];
    uint32_t size = 0;
    unsigned id;
    fp->obj.fs = 0;
    if (!hf_make())
        return FR_NOT_ENOUGH_CORE;
    for (id = 0; id < HOSTFS_FILES && hf[id].path[0]; id++)
        ;
    if (id == HOSTFS_FILES)
        return FR_TOO_MANY_OPEN_FILES;
    if (is_cd(path)) {                  /* the CD: read-only, read by x86_cd.c */
        uint32_t lba;
        if (mode & (FA_WRITE | FA_CREATE_NEW | FA_CREATE_ALWAYS | FA_OPEN_ALWAYS))
            return FR_DENIED;
        if (!x86_cd_letter || x86_cd_stat(path + 2, &lba, &size) != 1)
            return FR_NO_FILE;
        strncpy(hf[id].path, path, HOSTFS_PATH - 1);
        hf[id].slot = -1;
        memset(fp, 0, sizeof(*fp));
        fp->obj.fs = vol;
        fp->obj.id = (WORD)(id + 1u);
        fp->obj.objsize = size;
        fp->obj.sclust = lba;
        fp->flag = FA_READ;
        x86_hostfs_opens++;
        return FR_OK;
    }
    if (full_path(path, p))
        return FR_INVALID_NAME;

    hostio_ent_t e;
    int kind = look(p, &e);
    if (kind > 0) {
        size = e.size;
        kind += (e.attr & AM_DIR) != 0;
    } else if (kind < 0) {
        kind = hostio_stat(p, &size);
    }
    if (kind == 2)
        return FR_NO_FILE;
    if (kind && (mode & FA_CREATE_NEW))
        return FR_EXIST;
    if (!kind && !(mode & (FA_CREATE_NEW | FA_CREATE_ALWAYS | FA_OPEN_ALWAYS)))
        return FR_NO_FILE;
    if (!kind || (mode & FA_CREATE_ALWAYS)) {
        /* create / truncate: needs a firmware slot for a moment */
        card_changes();
        void *f = hostio_open(p, "wb");
        if (!f) {
            pool_drop(pool_victim());
            f = hostio_open(p, "wb");
        }
        if (!f)
            return FR_DENIED;
        hostio_close(f);
        size = 0;
    }
    strcpy(hf[id].path, p);
    hf[id].slot = -1;
    hf[id].was_open = 0;
    memset(fp, 0, sizeof(*fp));
    fp->obj.fs = vol;
    fp->obj.id = (WORD)(id + 1u);
    fp->obj.objsize = size;
    fp->flag = mode & (FA_READ | FA_WRITE);
    fp->fptr = (mode & FA_OPEN_APPEND) == FA_OPEN_APPEND ? size : 0;
    x86_hostfs_opens++;
    return FR_OK;
}

static int valid(FIL *fp)
{
    return fp && fp->obj.fs == vol && vol && fp->obj.id >= 1 &&
           fp->obj.id <= HOSTFS_FILES && hf[fp->obj.id - 1].path[0];
}

FRESULT f_close(FIL *fp)
{
    if (!valid(fp))
        return FR_INVALID_OBJECT;
    hostfs_file_t *h = &hf[fp->obj.id - 1];
    if (h->slot >= 0)
        pool_close((unsigned)h->slot);
    h->path[0] = 0;
    fp->obj.fs = 0;
    return FR_OK;
}

FRESULT f_read(FIL *fp, void *buff, UINT btr, UINT *br)
{
    *br = 0;
    if (!valid(fp))
        return FR_INVALID_OBJECT;
    if (!(fp->flag & FA_READ))
        return FR_DENIED;
    if (fp->fptr >= fp->obj.objsize)
        return FR_OK;
    if (btr > fp->obj.objsize - fp->fptr)
        btr = (UINT)(fp->obj.objsize - fp->fptr);
    if (is_cd(hf[fp->obj.id - 1].path)) {
        UINT got = (UINT)x86_cd_pread(fp->obj.sclust, (uint32_t)fp->fptr, buff, btr);
        fp->fptr += got;
        *br = got;
        return got == btr ? FR_OK : FR_DISK_ERR;
    }
#ifdef X86_GW_FILE
    /* TIER 2 ONLY (X86_GW_STORE, src/main.c): the title's big file, which the
       test tool (jitgw.py) has put into the flash image, so that gwemu's slow
       card is not what a run is spent on. */
    if (fp->obj.objsize == *(const uint32_t *)X86_GW_FILE) {
        memcpy(buff, (const uint8_t *)X86_GW_FILE + 4096u + fp->fptr, btr);
        fp->fptr += btr;
        *br = btr;
        return FR_OK;
    }
#endif
    void *f = real(fp, 1);
    if (!f)
        return FR_DISK_ERR;
    UINT got = hostio_read(f, buff, btr);
    pool[hf[fp->obj.id - 1].slot].pos += got;
    fp->fptr += got;
    *br = got;
    return got == btr ? FR_OK : FR_DISK_ERR;
}

FRESULT f_write(FIL *fp, const void *buff, UINT btw, UINT *bw)
{
    *bw = 0;
    if (!valid(fp))
        return FR_INVALID_OBJECT;
    if (!(fp->flag & FA_WRITE))
        return FR_DENIED;
    void *f = real(fp, 2);
    if (!f)
        return FR_DISK_ERR;
    UINT put = hostio_write(f, buff, btw);
    pool[hf[fp->obj.id - 1].slot].pos += put;
    fp->fptr += put;
    if (fp->fptr > fp->obj.objsize)
        fp->obj.objsize = fp->fptr;
    *bw = put;
    return put == btw ? FR_OK : FR_DISK_ERR;
}

FRESULT f_lseek(FIL *fp, FSIZE_t ofs)
{
    if (!valid(fp))
        return FR_INVALID_OBJECT;
    if (ofs > fp->obj.objsize && !(fp->flag & FA_WRITE))
        ofs = fp->obj.objsize;          /* as FatFs: read-only clips at EOF */
    fp->fptr = ofs;
    if (ofs > fp->obj.objsize) {        /* write mode: FatFs grows the file */
        if (!real(fp, 2))
            return FR_DISK_ERR;
        fp->obj.objsize = ofs;
    }
    return FR_OK;
}

FRESULT f_sync(FIL *fp)
{
    if (!valid(fp))
        return FR_INVALID_OBJECT;
    int s = hf[fp->obj.id - 1].slot;
    if (s >= 0)
        hostio_flush(pool[s].fp);
    if (fp->flag & FA_WRITE)
        seen_forget();
    return FR_OK;
}

/* Cut the file at fptr. The firmware has no truncate, so the kept part is
   copied to a new file that then replaces it. Rare (DOS write of 0 bytes,
   FCB 28h with CX=0), and slow in proportion to what is kept. */
FRESULT f_truncate(FIL *fp)
{
    if (!valid(fp))
        return FR_INVALID_OBJECT;
    if (!(fp->flag & FA_WRITE))
        return FR_DENIED;
    if (fp->fptr >= fp->obj.objsize)
        return FR_OK;
    hostfs_file_t *h = &hf[fp->obj.id - 1];
    char tmp[HOSTFS_PATH];
    uint8_t buf[512];
    for (unsigned s = 0; s < HOSTFS_POOL; s++)
        pool_drop(s);
    seen_forget();
    if (full_path("$TRUNC$.TMP", tmp))
        return FR_INVALID_NAME;
    void *src = hostio_open(h->path, "rb");
    void *dst = src ? hostio_open(tmp, "wb") : NULL;
    FRESULT r = FR_OK;
    if (!dst) {
        r = FR_DENIED;
    } else {
        uint32_t left = (uint32_t)fp->fptr;
        while (left) {
            uint32_t n = left < sizeof buf ? left : sizeof buf;
            if (hostio_read(src, buf, n) != n || hostio_write(dst, buf, n) != n) {
                r = FR_DISK_ERR;
                break;
            }
            left -= n;
        }
    }
    if (dst) hostio_close(dst);
    if (src) hostio_close(src);
    if (r == FR_OK && (hostio_remove(h->path) || hostio_rename(tmp, h->path)))
        r = FR_DISK_ERR;
    if (r == FR_OK)
        fp->obj.objsize = fp->fptr;
    else
        hostio_remove(tmp);
    return r;
}

/* ---- names ----------------------------------------------------------------- */

FRESULT f_unlink(const TCHAR *path)
{
    char p[HOSTFS_PATH];
    if (full_path(path, p) || !*path)
        return FR_INVALID_NAME;
    card_changes();
    if (!hostio_stat(p, NULL))
        return FR_NO_FILE;
    return hostio_remove(p) == 0 ? FR_OK : FR_DENIED;
}

FRESULT f_rename(const TCHAR *path_old, const TCHAR *path_new)
{
    char a[HOSTFS_PATH], b[HOSTFS_PATH];
    if (full_path(path_old, a) || full_path(path_new, b))
        return FR_INVALID_NAME;
    card_changes();
    if (!hostio_stat(a, NULL))
        return FR_NO_FILE;
    if (hostio_stat(b, NULL))           /* the firmware's rename replaces */
        return FR_EXIST;
    return hostio_rename(a, b) == 0 ? FR_OK : FR_DENIED;
}

FRESULT f_mkdir(const TCHAR *path)
{
    char p[HOSTFS_PATH];
    if (full_path(path, p) || !*path)
        return FR_INVALID_NAME;
    card_changes();
    if (hostio_stat(p, NULL))
        return FR_EXIST;
    return hostio_mkdir(p) == 0 ? FR_OK : FR_NO_PATH;
}

/* ---- directories ----------------------------------------------------------- */

static int dir_take(DIR *dp)
{
    for (unsigned s = 0; s < HOSTIO_DIRS; s++)
        if (dir_owner[s] == dp) {
            hostio_closedir(s);
            dir_owner[s] = 0;
        }
    for (unsigned s = 0; s < HOSTIO_DIRS; s++)
        if (!dir_owner[s]) {
            dir_owner[s] = dp;
            return (int)s;
        }
    return -1;
}

FRESULT f_opendir(DIR *dp, const TCHAR *path)
{
    char p[HOSTFS_PATH];
    if (full_path(path, p))
        return FR_INVALID_NAME;
    int s = dir_take(dp);
    if (s < 0)
        return FR_TOO_MANY_OPEN_FILES;
    if (hostio_opendir((unsigned)s, p)) {
        dir_owner[s] = 0;
        return FR_NO_PATH;
    }
    memset(dp, 0, sizeof(*dp));
    dp->obj.fs = vol;
    dp->obj.id = (WORD)(s + 1);
    return FR_OK;
}

FRESULT f_closedir(DIR *dp)
{
    unsigned s = dp->obj.id - 1u;
    if (!dp->obj.id || s >= HOSTIO_DIRS || dir_owner[s] != dp)
        return FR_INVALID_OBJECT;
    hostio_closedir(s);
    dir_owner[s] = 0;
    dp->obj.fs = 0;
    return FR_OK;
}

static void ent_to_fno(const hostio_ent_t *e, FILINFO *fno)
{
    fno->fsize = e->size;
    fno->fdate = e->date;
    fno->ftime = e->time;
    fno->fattrib = e->attr;
    memcpy(fno->fname, e->name, sizeof(fno->fname));
}

FRESULT f_readdir(DIR *dp, FILINFO *fno)
{
    hostio_ent_t e;
    unsigned s = dp->obj.id - 1u;
    if (!dp->obj.id || s >= HOSTIO_DIRS || dir_owner[s] != dp)
        return FR_INVALID_OBJECT;
    if (!fno)
        return FR_OK;
    int r = hostio_readdir(s, &e);
    if (r < 0)
        return FR_DISK_ERR;
    if (r == 0)
        fno->fname[0] = 0;
    else
        ent_to_fno(&e, fno);
    return FR_OK;
}

static FRESULT stat_full(char *p, FILINFO *fno)
{
    hostio_ent_t e;
    if (look(p, &e) <= 0)
        return FR_NO_FILE;
    if (fno)
        ent_to_fno(&e, fno);
    return FR_OK;
}

FRESULT f_stat(const TCHAR *path, FILINFO *fno)
{
    char p[HOSTFS_PATH];
    if (is_cd(path)) {
        uint32_t lba, size;
        int k = x86_cd_letter ? x86_cd_stat(path + 2, &lba, &size) : 0;
        if (!k)
            return FR_NO_FILE;
        if (fno) {
            memset(fno, 0, sizeof(*fno));
            fno->fsize = size;
            fno->fattrib = (BYTE)(k == 2 ? AM_DIR | AM_RDO : AM_RDO);
        }
        return FR_OK;
    }
    if (full_path(path, p) || !*path)
        return FR_INVALID_NAME;
    return stat_full(p, fno);
}

/* AH=57h on an open handle (mods/dos21.c): the stamp of its directory entry. */
int x86_hostfs_stamp(FIL *fp, uint16_t *t, uint16_t *d)
{
    char p[HOSTFS_PATH];
    FILINFO fno;
    if (!valid(fp))
        return 0;
    int s = hf[fp->obj.id - 1].slot;
    if (s >= 0)
        hostio_flush(pool[s].fp);       /* a write's new stamp, on the card */
    strcpy(p, hf[fp->obj.id - 1].path);
    if (stat_full(p, &fno) != FR_OK)
        return 0;
    *t = fno.ftime;
    *d = fno.fdate;
    return 1;
}

/* ---- the volume ------------------------------------------------------------ */

static void vol_fill(FATFS *fs)
{
    uint64_t free_b = 0, total_b = 0;
    if (hostio_free(root, &free_b, &total_b) || !total_b) {
        total_b = 2048ull << 20;        /* a 2 GB card, half free */
        free_b = total_b / 2;
    }
    DWORD clus = (DWORD)(total_b / HOSTFS_CLUS);
    if (clus > 0x0FFFFFF0u)
        clus = 0x0FFFFFF0u;
    fs->fs_type = FS_FAT32;
    fs->n_fats = 2;
    fs->csize = (WORD)(HOSTFS_CLUS / 512u);
    fs->n_rootdir = 0;
    fs->n_fatent = clus + 2u;
    fs->fsize = (fs->n_fatent * 4u + 511u) / 512u;
    fs->volbase = 2048;                 /* a partitioned image: drive C: */
    fs->fatbase = fs->volbase + 32u;
    fs->database = fs->fatbase + 2u * fs->fsize;
    fs->dirbase = 2;
    fs->free_clst = (DWORD)(free_b / HOSTFS_CLUS);
    fs->id = 1;
}

FRESULT f_mount(FATFS *fs, const TCHAR *path, BYTE opt)
{
    (void)path; (void)opt;
    for (unsigned s = 0; s < HOSTFS_POOL; s++)
        if (pool[s].owner)
            pool_drop(s);
    seen_forget();
    vol = fs;
    if (!fs)
        return FR_OK;
    if (!hf_make())
        return FR_NOT_ENOUGH_CORE;
    memset(fs, 0, offsetof(FATFS, win));    /* the caller may keep no more of it */
    vol_fill(fs);
    return hostio_stat(root, NULL) == 2 ? FR_OK : FR_NO_FILESYSTEM;
}

FRESULT f_getfree(const TCHAR *path, DWORD *nclst, FATFS **fatfs)
{
    (void)path;
    if (!vol)
        return FR_NOT_ENABLED;
    vol_fill(vol);
    *nclst = vol->free_clst;
    *fatfs = vol;
    return FR_OK;
}

/* Only a module calls it: keep it from --gc-sections, as x86_dos.c does. */
__attribute__((used, section(".mod_keep")))
static const void *const hostfs_mod_keep[] = { (const void *)x86_hostfs_stamp };
