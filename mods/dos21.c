/*
 * MODULE DOS21: the INT 21h calls brought in from the DOSBox-X coverage audit
 * (docs/auditoria-dosbox.md, priority 1) -- directories, create-new and temp
 * files, extended open, file dates, commit, buffered input, extended error,
 * drive parameter blocks, country and code-page tables, canonical names, and
 * the IOCTL drive queries. Rare in games, so they live on the card as
 * /cores/dosat/DOS21.BIN and load the first time a guest makes one of these
 * calls (x86_mod.h). The tier-1 harness links this file in statically.
 *
 * Translated from DOSBox-X's answers to this core's FatFs; GPL v2 like the
 * rest of the core.
 */
#include <stdint.h>
#include <string.h>

#include "cutils.h"
#include "x86_cpu.h"
#include "x86_xms.h"
#include "x86_mod.h"
#include "x86_dos_mod.h"
#include "lib/FatFs/ff.h"
#include "lib/FatFs/diskio.h"

/* The calls this module answers, as runs of AH (one 4-byte key a run);
   scripts/mod_pack.py builds the core's table from these lines. A run names
   only what is here: a wider one would load the module for nothing. */
X86_MOD_KEY_RANGE(0x21, 0x03, 0x05)
X86_MOD_KEY(0x21, 0x0A, ANY)
X86_MOD_KEY(0x21, 0x18, ANY)
X86_MOD_KEY_RANGE(0x21, 0x1B, 0x20)
X86_MOD_KEY(0x21, 0x26, ANY)
X86_MOD_KEY(0x21, 0x2B, ANY)
X86_MOD_KEY_RANGE(0x21, 0x2D, 0x2E)
X86_MOD_KEY(0x21, 0x32, ANY)
X86_MOD_KEY(0x21, 0x37, ANY)
X86_MOD_KEY_RANGE(0x21, 0x39, 0x3A)
X86_MOD_KEY(0x21, 0x44, ANY)
X86_MOD_KEY(0x21, 0x54, ANY)
X86_MOD_KEY(0x21, 0x57, ANY)
X86_MOD_KEY_RANGE(0x21, 0x59, 0x5C)
X86_MOD_KEY_RANGE(0x21, 0x60, 0x61)
X86_MOD_KEY_RANGE(0x21, 0x65, 0x6C)

static char dos_up(char c) { return (c >= 'a' && c <= 'z') ? (char)(c - 32) : c; }

static uint8_t dos_line[128];               /* AH=0Ah, the line being typed */

/* The drive parameter block AH=1Fh/32h return and whose media byte AH=1Bh/1Ch
   point at, in the 48 bytes between the shell PSP and the HLE stubs. One
   block answers for every letter, as the rest of this DOS does. */

/* Build the DPB (DOS 4+ layout) from the mounted volume; 0 if unmounted. The
   16-bit cluster counts are scaled as AH=36h scales them, so the bytes stay
   right. Also returns sectors per cluster and the cluster count for 1Bh. */
static int dos_dpb_build(uint32_t *spc_out, uint32_t *total_out)
{
    FATFS *fs;
    DWORD nfree = 0;
    uint8_t *p = x86_guest_ptr((uint32_t)DOS_DPB_SEG << 4, DOS_DPB_BYTES);
    if (!p || f_getfree("", &nfree, &fs) != FR_OK)
        return 0;
    uint32_t spc = fs->csize, total = fs->n_fatent - 2u, freec = nfree;
    while ((total > 0xFFFEu || freec > 0xFFFFu) && spc < 0x80u) {
        spc <<= 1; total >>= 1; freec >>= 1;
    }
    if (total > 0xFFFEu) total = 0xFFFEu;
    unsigned shift = 0;
    while ((1u << shift) < spc) shift++;
    memset(p, 0, DOS_DPB_BYTES);
    p[0x00] = x86_dos_cur_drive;
    p[0x02] = 0x00; p[0x03] = 0x02;             /* 512 bytes a sector */
    p[0x04] = (uint8_t)(spc - 1u);
    p[0x05] = (uint8_t)shift;
    p[0x06] = (uint8_t)fs->fsize; p[0x07] = 0;  /* not exact; nothing reads it */
    p[0x08] = fs->n_fats;
    p[0x09] = (uint8_t)fs->n_rootdir; p[0x0A] = (uint8_t)(fs->n_rootdir >> 8);
    p[0x0D] = (uint8_t)(total + 1u); p[0x0E] = (uint8_t)((total + 1u) >> 8);
    p[0x0F] = (uint8_t)fs->fsize; p[0x10] = (uint8_t)(fs->fsize >> 8);
    p[0x17] = x86_dos_cur_drive < 2u ? 0xF0 : 0xF8;   /* media: floppy / fixed */
    p[0x18] = 0xFF;                             /* not accessed yet */
    p[0x19] = p[0x1A] = p[0x1B] = p[0x1C] = 0xFF;      /* no next DPB */
    p[0x1F] = (uint8_t)freec; p[0x20] = (uint8_t)(freec >> 8);
    *spc_out = spc;
    *total_out = total;
    return 1;
}

/* The drive an IOCTL 440Dh / AH=69h call names in BL (0 = default), checked
   as DOSBox-X checks it: there are no floppies (05h, access denied) and C: is
   the only block drive; anything else is an invalid drive (0Fh). */
static int dos_blk_drive(void)
{
    unsigned bl = cpu_state_ptr->regs[3] & 0xFFu;
    unsigned d = bl ? bl - 1u : x86_dos_cur_drive;
    if (d < 2u) { x86_dos_fail(0x05); return -1; }
    if (d != 2u) { x86_dos_fail(0x0F); return -1; }
    return (int)d;
}

/* IOCTL 440Dh CH=08h CL=60h (get device parameters) and 66h (get media ID)
   into DS:DX, from the mounted volume, in DOSBox-X's layout. 0 if unmounted. */
static int dos_blk_fill(unsigned cl)
{
    FATFS *fs;
    DWORD nfree;
    uint32_t lin = cpu_state_ptr->segs[3].base + (cpu_state_ptr->regs[2] & 0xFFFFu);
    uint8_t b[0x22];
    if (f_getfree("", &nfree, &fs) != FR_OK)
        return 0;
    if (cl == 0x66) {                           /* media ID: level, serial, label, type */
        memset(b, 0, 0x19);
        b[2] = 0x34; b[3] = 0x12;               /* DOSBox-X's serial for a drive without one */
        memcpy(b + 6, "NO NAME    ", 11);
        memcpy(b + 0x11, fs->fs_type == FS_FAT12 ? "FAT12   "
                        : fs->fs_type == FS_FAT32 ? "FAT32   " : "FAT16   ", 8);
        return x86_guest_copy_in(lin + 2u, b + 2, 0x17) == 0x17;
    }
    uint32_t total = (uint32_t)(fs->database - fs->volbase)
                   + (fs->n_fatent - 2u) * fs->csize;
    uint32_t rsvd = (uint32_t)(fs->fatbase - fs->volbase), cyl = total / (63u * 16u);
    memset(b, 0, sizeof b);
    b[0x01] = 0x05;                             /* hard disk */
    b[0x02] = 0x01;                             /* not removable */
    b[0x04] = (uint8_t)cyl; b[0x05] = (uint8_t)(cyl >> 8);
    b[0x07] = 0x00; b[0x08] = 0x02;             /* 512 bytes a sector */
    b[0x09] = (uint8_t)fs->csize;
    b[0x0A] = (uint8_t)rsvd; b[0x0B] = (uint8_t)(rsvd >> 8);
    b[0x0C] = fs->n_fats;
    b[0x0D] = (uint8_t)fs->n_rootdir; b[0x0E] = (uint8_t)(fs->n_rootdir >> 8);
    if (total < 0x10000u) { b[0x0F] = (uint8_t)total; b[0x10] = (uint8_t)(total >> 8); }
    else memcpy(b + 0x1C, &total, 4);           /* little-endian, as the guest */
    b[0x11] = 0xF8;
    b[0x12] = (uint8_t)fs->fsize; b[0x13] = (uint8_t)(fs->fsize >> 8);
    b[0x14] = 63; b[0x16] = 16;                 /* sectors a track, heads */
    uint32_t hid = (uint32_t)fs->volbase;
    memcpy(b + 0x18, &hid, 4);
    return x86_guest_copy_in(lin + 1u, b + 1, 0x21) == 0x21;
}

static uint8_t dos_verify;                  /* AH=2Eh / 54h */

/* --------------------------------------------------------------------------
 * Functions brought in from the DOSBox-X coverage audit (docs/auditoria-dosbox.md,
 * priority 1). Each answers what DOSBox-X answers, translated to FatFs.
 */

/* A FatFs result as a DOS error code. */
static uint16_t dos_fr_err(FRESULT fr)
{
    switch (fr) {
    case FR_NO_FILE:  return 0x02;
    case FR_NO_PATH:
    case FR_INVALID_NAME: return 0x03;
    case FR_EXIST:    return 0x50;
    case FR_DENIED:
    case FR_WRITE_PROTECTED: return 0x05;
    default:          return 0x05;
    }
}

/* Open PATH into a fresh handle with MODE; on failure the DOS error is set
   (FR_EXIST becomes 50h only when EXIST_ERR says so) and -1 returned. */
static int dos_open_new(const char *path, BYTE mode, uint16_t exist_err)
{
    int slot = x86_dos_handle_alloc();
    if (slot < 0) { x86_dos_fail(0x04); return -1; }
    FRESULT fr = f_open(&dos_files[slot], path, mode);
    if (fr != FR_OK) {
        dos_file_used[slot] = 0;
        x86_dos_fail(fr == FR_EXIST ? exist_err : dos_fr_err(fr));
        return -1;
    }
    return slot + 5;
}

/* The date and time in an open file's directory entry. FatFs keeps where the
   entry is (dir_sect, and dir_ptr's offset in the window), not the entry: the
   window has moved on since the open, so the sector is read again unless it
   is still the one in the window. */
#if X86_FOLDER
/* The folder mount has no directory sectors: x86_hostfs.c finds the entry. */
int x86_hostfs_stamp(FIL *f, uint16_t *t, uint16_t *d);
static int dos_file_stamp(FIL *f, uint16_t *t, uint16_t *d)
{
    return x86_hostfs_stamp(f, t, d);
}
#else
static int dos_file_stamp(FIL *f, uint16_t *t, uint16_t *d)
{
    FATFS *fs = f->obj.fs;
    uint8_t sec[FF_MAX_SS];
    const uint8_t *e;
    if (!fs || !f->dir_ptr)
        return 0;
    uint32_t off = (uint32_t)(f->dir_ptr - fs->win);
    if (off > FF_MAX_SS - 32u)
        return 0;
    if (fs->winsect == f->dir_sect) {
        e = fs->win + off;
    } else {
        if (disk_read(fs->pdrv, sec, f->dir_sect, 1) != RES_OK)
            return 0;
        e = sec + off;
    }
    *t = (uint16_t)(e[22] | (e[23] << 8));
    *d = (uint16_t)(e[24] | (e[25] << 8));
    return 1;
}
#endif


static int dos21_ioctl(unsigned al)
{
    uint32_t *r = cpu_state_ptr->regs;
    uint16_t bx = (uint16_t)r[3];
    (void)bx;
    switch (al) {
        case 0x02:                              /* read device control channel */
        case 0x03: {                            /* write it */
            /* Only EMMXXXX0 has one: subfunction 00h with CX=6 answers the
               EMM's ID word 0023h and a null private entry point, as
               DOSBox-X's EMM does; a write is accepted. */
            uint32_t lin = cpu_state_ptr->segs[3].base + (r[2] & 0xFFFFu);
            uint8_t b[6] = { 0x23, 0x00, 0, 0, 0, 0 };
            if (x86_dos_handle_device(bx) != DOS_DEV_EMS) { x86_dos_fail(0x01); return 1; }
            if (al == 0x03) { x86_set_ax(0); x86_dos_ok(); return 1; }
            uint8_t *sub = x86_guest_ptr(lin, 1);
            if (!sub || *sub != 0 || (uint16_t)r[1] != 6u
                || x86_guest_copy_in(lin, b, 6) != 6) { x86_dos_fail(0x01); return 1; }
            x86_set_ax(6);
            x86_dos_ok();
            return 1;
        }
        case 0x0D:                              /* generic block device request */
        case 0x11: {                            /* is that request supported? */
            unsigned ch = (r[1] >> 8) & 0xFFu, cl = r[1] & 0xFFu;
            if (dos_blk_drive() < 0)
                return 1;
            if ((ch != 0x08 && ch != 0x48)
                || (cl != 0x40 && cl != 0x46 && cl != 0x60 && cl != 0x66)) {
                x86_dos_fail(0x01);
                return 1;
            }
            /* 40h/46h (set parameters / media ID) are accepted and change
               nothing, which is what a game installer needs of them. */
            if (al == 0x0D && (cl == 0x60 || cl == 0x66) && !dos_blk_fill(cl)) {
                x86_dos_fail(0x05);
                return 1;
            }
            x86_dos_ok();
            return 1;
        }
        case 0x08:                              /* block device removable? */
            /* AX=0 removable, 1 fixed: the floppy letters are removable. */
            x86_set_ax(((uint8_t)bx == 1 || (uint8_t)bx == 2
                        || ((uint8_t)bx == 0 && x86_dos_cur_drive < 2u)) ? 0 : 1);
            x86_dos_ok();
            return 1;
        case 0x09:                              /* block device remote? */
            x86_set_dx(0x0000);                 /* local */
            x86_dos_ok();
            return 1;
        case 0x0A:                              /* handle remote? */
            x86_set_dx(0x0000);
            x86_dos_ok();
            return 1;
        case 0x0B:                              /* sharing retry count */
            x86_dos_ok();
            return 1;
        case 0x0E:                              /* logical drive map */
            x86_set_al(0);                      /* one letter per drive */
            x86_dos_ok();
            return 1;
    default:
        return -1;
    }
}

/* AH=26h: a new PSP at DX, as DOSBox-X builds one (DOS_NewPSP): a fresh
   header sized like the caller's, the caller's 20 handles and command tail.
   The current PSP does not change. */
static void dos_new_psp(uint16_t seg)
{
    uint16_t cur = x86_dos_psp_seg;
    uint8_t q[256], p[256];
    uint8_t ivt[12];
    (void)x86_guest_copy_out(q, (uint32_t)cur << 4, 256);
    (void)x86_guest_copy_out(ivt, 0x22u * 4u, 12);  /* INT 22h, 23h, 24h */
    uint16_t top = (uint16_t)(seg + (uint16_t)((q[2] | (q[3] << 8)) - cur));
    memset(p, 0, sizeof p);
    p[0x00] = 0xCD; p[0x01] = 0x20;             /* INT 20h */
    p[0x02] = (uint8_t)top; p[0x03] = (uint8_t)(top >> 8);
    p[0x05] = 0x9A;                             /* CP/M far call */
    memcpy(p + 0x06, q + 0x06, 4);
    memcpy(p + 0x0A, ivt, 12);
    p[0x16] = (uint8_t)cur; p[0x17] = (uint8_t)(cur >> 8);
    memcpy(p + 0x18, q + 0x18, 20);             /* the caller's handles */
    p[0x32] = 20;
    p[0x34] = 0x18; p[0x36] = (uint8_t)seg; p[0x37] = (uint8_t)(seg >> 8);
    memset(p + 0x38, 0xFF, 4);                  /* no previous PSP */
    p[0x40] = 0x05;                             /* DOS 5.0 */
    p[0x50] = 0xCD; p[0x51] = 0x21; p[0x52] = 0xCB;
    memcpy(p + 0x80, q + 0x80, 128);            /* and its command tail */
    (void)x86_guest_copy_in((uint32_t)seg << 4, p, 256);
}

X86_MOD_ENTRY int dos21_entry(unsigned vec, unsigned func, unsigned al)
{
    uint32_t *r = cpu_state_ptr->regs;
    uint16_t dx = (uint16_t)r[2];
    uint16_t cx = (uint16_t)r[1];
    uint16_t bx = (uint16_t)r[3];
    (void)cx; (void)bx;

    if (vec != 0x21)
        return -1;
    switch (func) {
    case 0x44:
        return dos21_ioctl(al);
    /* ---- from the DOSBox-X audit: directories and files ---------------- */
    case 0x39:                                  /* make directory */
    case 0x3A: {                                /* remove directory */
        char path[64];
        x86_dos_path_from_guest(cpu_state_ptr->segs[3].base + dx, path, sizeof(path));
        x86_dos_log_path(path);
        FRESULT fr;
        if (func == 0x39) {
            fr = f_mkdir(path);
        } else {
            FILINFO fno;
            fr = f_stat(path, &fno);
            if (fr == FR_OK && !(fno.fattrib & AM_DIR)) { x86_dos_fail(0x03); return 1; }
            if (fr == FR_OK)
                fr = f_unlink(path);            /* refused unless empty */
        }
        if (fr != FR_OK) {
            x86_dos_fail(fr == FR_EXIST ? 0x05 : fr == FR_NO_FILE ? 0x03 : dos_fr_err(fr));
            return 1;
        }
        x86_dos_ok();
        return 1;
    }
    case 0x5B: {                                /* create NEW file */
        char path[64];
        x86_dos_path_from_guest(cpu_state_ptr->segs[3].base + dx, path, sizeof(path));
        x86_dos_log_path(path);
        int dev = x86_dos_name_is_device(path);
        int h = dev ? DOS_DEV_HANDLE(dev)
                    : dos_open_new(path, FA_CREATE_NEW | FA_READ | FA_WRITE, 0x50);
        if (h < 0) return 1;
        x86_set_ax((uint16_t)h);
        x86_dos_ok();
        return 1;
    }
    case 0x5A: {                                /* create temporary file */
        /* DS:DX is a directory path ending in '\' (or empty) with 13 bytes
           free after it; DOS appends a unique name and returns it opened. */
        uint32_t lin = cpu_state_ptr->segs[3].base + dx;
        char dir[64], name[9];
        x86_dos_guest_str(lin, dir, sizeof(dir) - 13);
        unsigned dl = (unsigned)strlen(dir);
        const uint8_t *t = (const uint8_t *)x86_guest_ptr(0x46C, 4);
        uint32_t seed = t ? (uint32_t)(t[0] | (t[1] << 8) | (t[2] << 16)) : 0;
        for (unsigned n = 0; n < 16u; n++) {
            uint32_t v = seed * 2654435761u + n * 40503u;
            for (unsigned i = 0; i < 8u; i++)
                name[i] = "0123456789ABCDEF"[(v >> (28 - 4 * i)) & 15u];
            name[8] = 0;
            char fat[64];
            x86_guest_copy_in(lin + dl, name, 9);  /* the name goes back to the caller too */
            x86_dos_path_from_guest(lin, fat, sizeof(fat));
            int slot = x86_dos_handle_alloc();
            if (slot < 0) { x86_dos_fail(0x04); return 1; }
            FRESULT fr = f_open(&dos_files[slot], fat, FA_CREATE_NEW | FA_READ | FA_WRITE);
            if (fr == FR_OK) {
                x86_set_ax((uint16_t)(slot + 5));
                x86_dos_ok();
                return 1;
            }
            dos_file_used[slot] = 0;
            if (fr != FR_EXIST) { x86_dos_fail(dos_fr_err(fr)); return 1; }
        }
        x86_dos_fail(0x05);
        return 1;
    }
    case 0x6C: {                                /* extended open / create */
        /* BL access (low 2 bits), DX action: low nibble if it EXISTS (0 fail,
           1 open, 2 replace), high nibble if it does NOT (0 fail, 1 create).
           CX comes back 1 opened, 2 created, 3 replaced. */
        char path[64];
        x86_dos_path_from_guest(cpu_state_ptr->segs[3].base +
                            (uint16_t)cpu_state_ptr->regs[6], path, sizeof(path));
        x86_dos_log_path(path);
        strncpy(x86_dos_last_path, path, sizeof(x86_dos_last_path) - 1);
        int dev = x86_dos_name_is_device(path);
        if (dev) {
            x86_set_ax(DOS_DEV_HANDLE(dev));
            x86_set_cx(1);
            x86_dos_ok();
            return 1;
        }
        FILINFO fno;
        int exists = f_stat(path, &fno) == FR_OK;
        unsigned act = exists ? (dx & 0x0Fu) : ((dx >> 4) & 0x0Fu);
        if (exists && (fno.fattrib & AM_DIR)) { x86_dos_fail(0x05); return 1; }
        if (act == 0 || act > (exists ? 2u : 1u)) {
            x86_dos_fail(exists ? 0x50 : 0x02);
            return 1;
        }
        BYTE mode = !exists ? (FA_CREATE_NEW | FA_READ | FA_WRITE)
                  : act == 2 ? (FA_CREATE_ALWAYS | FA_READ | FA_WRITE)
                  : ((bx & 3u) == 0 ? FA_READ : (FA_READ | FA_WRITE));
        int h = dos_open_new(path, mode, 0x50);
        if (h < 0) return 1;
        x86_set_ax((uint16_t)h);
        x86_set_cx(!exists ? 2 : act == 2 ? 3 : 1);
        x86_dos_ok();
        return 1;
    }
    case 0x57: {                                /* file date and time */
        uint8_t al = (uint8_t)r[0];
        if (al > 1) { x86_dos_fail(0x01); return 1; }
        if (x86_dos_handle_device(bx)) {
            if (!al) { x86_set_cx(0); x86_set_dx(0x21); }   /* 1-1-1980 */
            x86_dos_ok();
            return 1;
        }
        FIL *f = x86_dos_handle_get(bx);
        if (!f) { x86_dos_fail(0x06); return 1; }
        if (!al) {
            uint16_t t = 0, d = 0x21;
            (void)dos_file_stamp(f, &t, &d);
            x86_set_cx(t);
            x86_set_dx(d);
        }
        /* AL=1 (set): accepted. FatFs stamps the entry itself when the file
           is written, and nothing on this machine reads the date back. */
        x86_dos_ok();
        return 1;
    }
    case 0x68:                                  /* commit file */
    case 0x6A: {
        if (x86_dos_handle_device(bx)) { x86_dos_ok(); return 1; }
        FIL *f = x86_dos_handle_get(bx);
        if (!f) { x86_dos_fail(0x06); return 1; }
        (void)f_sync(f);
        x86_dos_ok();
        return 1;
    }

    /* ---- from the DOSBox-X audit: console, drive and system ----------- */
    case 0x0A: {                                /* buffered keyboard input */
        uint32_t lin = cpu_state_ptr->segs[3].base + dx;
        uint8_t *mx = x86_guest_ptr(lin, 1);
        if (!mx || !*mx) return 1;
        unsigned max = *mx > sizeof(dos_line) ? sizeof(dos_line) : *mx;
        if (!x86_dos_line_on) { x86_dos_line_on = 1; x86_dos_line_len = 0; }
        uint8_t ch;
        while (x86_dos_con_getc(&ch)) {
            if (ch == 0) { x86_dos_con_pending = 0; continue; }     /* extended key */
            if (ch == 0x0D) {
                dos_line[x86_dos_line_len] = 0x0D;
                x86_guest_copy_in(lin + 2, dos_line, x86_dos_line_len + 1u);
                uint8_t n = x86_dos_line_len;
                x86_guest_copy_in(lin + 1, &n, 1);
                x86_video_teletype(0x0D);
                x86_dos_line_on = 0;
                return 1;
            }
            if (ch == 0x08) {
                if (x86_dos_line_len) {
                    x86_dos_line_len--;
                    x86_video_teletype(8); x86_video_teletype(' ');
                    x86_video_teletype(8);
                }
                continue;
            }
            if (x86_dos_line_len + 1u < max) {      /* room is kept for the CR */
                dos_line[x86_dos_line_len++] = ch;
                x86_video_teletype(ch);
            }
        }
        return 2;                               /* no Enter yet: retry */
    }
    case 0x59:                                  /* extended error information */
        x86_set_ax(x86_dos_ext_err);
        x86_set_bx((x86_dos_ext_err == 0x02 || x86_dos_ext_err == 0x03) ? 0x0801 : 0x0001);
        cpu_state_ptr->regs[1] &= ~0xFF00u;     /* CH: locus unknown */
        x86_dos_ok();
        return 1;
    case 0x67:                                  /* set handle count */
        x86_dos_ok();                          /* the table is fixed; any count fits */
        return 1;
    case 0x5C:                                  /* lock / unlock a region */
        if (!x86_dos_handle_device(bx) && !x86_dos_handle_get(bx)) { x86_dos_fail(0x06); return 1; }
        x86_dos_ok();                          /* no other program to lock out */
        return 1;
    case 0x1B:                                  /* allocation info, default drive */
    case 0x1C: {                                /* allocation info, drive DL */
        uint32_t spc, total;
        if ((func == 0x1C && (dx & 0xFFu) > 26u) || !dos_dpb_build(&spc, &total)) {
            x86_set_al(0xFF);
            return 1;
        }
        x86_set_al((uint8_t)spc);
        x86_set_cx(512);
        x86_set_dx((uint16_t)total);
        cpu_state_ptr->segs[3].sel  = DOS_DPB_SEG;          /* DS:BX -> media byte */
        cpu_state_ptr->segs[3].base = (uint32_t)DOS_DPB_SEG << 4;
        x86_set_bx(0x17);
        return 1;
    }
    case 0x1F:                                  /* DPB, default drive */
    case 0x32: {                                /* DPB, drive DL */
        uint32_t spc, total;
        if ((func == 0x32 && (dx & 0xFFu) > 26u) || !dos_dpb_build(&spc, &total)) {
            x86_set_al(0xFF);
            return 1;
        }
        x86_set_al(0);
        cpu_state_ptr->segs[3].sel  = DOS_DPB_SEG;
        cpu_state_ptr->segs[3].base = (uint32_t)DOS_DPB_SEG << 4;
        x86_set_bx(0);
        return 1;
    }
    case 0x03:                                  /* AUX in, AUX out, printer out */
    case 0x04:
    case 0x05:
        return 1;                               /* no port: DOSBox-X does nothing */
    case 0x26:                                  /* create a new PSP at DX */
        dos_new_psp(dx);
        x86_set_al(0xF0);                       /* "AL destroyed" */
        return 1;
    case 0x18: case 0x1D: case 0x1E: case 0x20: /* CP/M null functions */
    case 0x61: case 0x6B:                       /* reserved / null */
        x86_set_al(0);                          /* DOSBox-X: AL=0, nothing else */
        return 1;
    case 0x69: {                                /* get / set disk serial number */
        /* DOSBox-X turns this into 440Dh CH=08h, CL=66h (get) or 46h (set). */
        if (al > 1u) { x86_dos_fail(0x01); return 1; }
        if (dos_blk_drive() < 0)
            return 1;
        if (al == 0 && !dos_blk_fill(0x66)) { x86_dos_fail(0x05); return 1; }
        x86_dos_ok();
        return 1;
    }
    case 0x2B:                                  /* set date */
    case 0x2D:                                  /* set time */
        x86_set_al(0);                          /* accepted; the clock is the game's */
        return 1;
    case 0x2E:                                  /* set verify flag */
        dos_verify = (uint8_t)(r[0] & 1u);
        return 1;
    case 0x54:                                  /* get verify flag */
        x86_set_al(dos_verify);
        return 1;
    case 0x37: {                                /* switch character */
        uint8_t al = (uint8_t)r[0];
        if (al == 0) { x86_set_dx((uint16_t)((dx & 0xFF00u) | '/')); x86_set_al(0); }
        else if (al == 1) x86_set_al(0);
        else x86_set_al(0xFF);
        return 1;
    }
    case 0x60: {                                /* canonicalize a path */
        /* DS:SI in, ES:DI out: "X:\DIR\FILE.EXT", upper case. */
        char path[64], out[67];
        x86_dos_path_from_guest(cpu_state_ptr->segs[3].base +
                            (uint16_t)cpu_state_ptr->regs[6], path, sizeof(path));
        out[0] = (char)('A' + x86_dos_cur_drive);
        out[1] = ':';
        out[2] = '\\';
        unsigned i = 0;
        for (; path[i] && i < sizeof(out) - 4u; i++)
            out[3 + i] = path[i] == '/' ? '\\' : dos_up(path[i]);
        out[3 + i] = 0;
        x86_guest_copy_in(cpu_state_ptr->segs[0].base +
                          (uint16_t)cpu_state_ptr->regs[7], out, 4u + i);
        x86_set_ax(0);
        x86_dos_ok();
        return 1;
    }
    case 0x65: {                                /* extended country information */
        uint8_t al = (uint8_t)r[0];
        if (al == 0x01) {                       /* ES:DI buffer of CX bytes */
            uint8_t b[41];
            b[0] = 1; b[1] = 38; b[2] = 0;      /* info id, size that follows */
            b[3] = 1; b[4] = 0;                 /* country 1 */
            b[5] = 0xB5; b[6] = 0x01;           /* code page 437 */
            memcpy(b + 7, x86_dos_country_us, sizeof(x86_dos_country_us));
            unsigned n = cx < sizeof(b) ? cx : (unsigned)sizeof(b);
            if (n < 5) { x86_dos_fail(0x01); return 1; }
            x86_guest_copy_in(cpu_state_ptr->segs[0].base +
                              (uint16_t)cpu_state_ptr->regs[7], b, n);
            x86_set_cx((uint16_t)n);
        } else if (al == 0x20) {                /* uppercase DL */
            x86_set_dx((uint16_t)((dx & 0xFF00u) | (uint8_t)dos_up((char)dx)));
        } else if (al == 0x21 || al == 0x22) {  /* uppercase DS:DX, CX bytes / ASCIIZ */
            uint32_t lin = cpu_state_ptr->segs[3].base + dx;
            for (unsigned i = 0; i < 0xFFFFu; i++) {
                if (al == 0x21 && i >= cx) break;
                uint8_t *c = x86_guest_ptr(lin + i, 1);
                if (!c || (al == 0x22 && !*c)) break;
                *c = (uint8_t)dos_up((char)*c);
            }
        } else if (al == 0x23) {                /* yes / no character in DL */
            char c = dos_up((char)dx);
            x86_set_ax(c == 'Y' ? 1 : c == 'N' ? 0 : 2);
        } else {
            x86_dos_fail(0x01);                         /* the table pointers: not modelled */
            return 1;
        }
        x86_dos_ok();
        return 1;
    }
    case 0x66:                                  /* global code page */
        if ((uint8_t)r[0] == 1) { x86_set_bx(437); x86_set_dx(437); }
        else if ((uint8_t)r[0] != 2) { x86_dos_fail(0x01); return 1; }
        x86_dos_ok();
        return 1;
    default:
        return -1;
    }
}
