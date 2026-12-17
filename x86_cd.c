/*
 * The CD-ROM drive: ISO 9660 image as drive D:, plus MSCDEX. See x86_cd.h.
 *
 * Every function here is module code (dos_core.ld puts all of x86_cd.o in the
 * CD block, last in the image); the variables are core .bss, as the module
 * rules want. The one exception is the sector buffer, which is module memory
 * on purpose: 2 KB that only a CD title pays for.
 *
 * READ-ONLY, deliberately and completely: create, write, delete, rename and
 * set-attributes on the CD answer "access denied" (5), which is what a real
 * MSCDEX drive answers and what an installer probing for a writable drive
 * expects to see.
 */
#include <stdint.h>
#include <string.h>

#include "cutils.h"
#include "x86_cpu.h"
#include "x86_modules.h"
#include "x86_cd.h"
#include "lib/FatFs/ff.h"

#define CD_SEC 2048u

uint8_t x86_cd_letter;
volatile uint32_t x86_cd_reads, x86_cd_calls, x86_cd_last_func;

static x86_cd_read_fn cd_rd;
static uint16_t cd_stride, cd_skip;          /* image bytes per sector, data offset */
static uint32_t cd_root_lba, cd_root_len, cd_vol_secs;
static uint8_t  cd_cur;                      /* the CURRENT drive is the CD */
static char     cd_cwd[48];                  /* "" = root; '/' separated, upper case */

/* One live FindFirst on the CD. The hard disk's search state is separate, and
   the DTA's first byte says which one a FindNext belongs to. */
#define CD_FIND_MAGIC 0xCDu
static uint32_t cf_lba, cf_len, cf_off;
static char     cf_pat[11];
static uint8_t  cf_attr, cf_open, cf_serial;

/* The hard disk's handle slots, which CD files share: kind 2 in
   dos_file_used, the file's extent in the slot's FIL storage (x86_dos.c). */
#define DOS_MAX_FILES 16
#define DOS_SLOT_CD   2u
extern uint8_t dos_file_used[DOS_MAX_FILES];
extern FIL dos_files[DOS_MAX_FILES];
extern uint32_t dta_lin;

static int x86_dos_slot_alloc_cd(void)
{
    for (int i = 0; i < DOS_MAX_FILES; i++)
        if (!dos_file_used[i]) { dos_file_used[i] = DOS_SLOT_CD; return i; }
    return -1;
}

static void x86_dos_slot_free(int slot)
{
    if (slot >= 0 && slot < DOS_MAX_FILES)
        dos_file_used[slot] = 0;
}

static void *x86_dos_slot_cd(uint16_t h)
{
    if (h < 5 || h - 5 >= DOS_MAX_FILES || dos_file_used[h - 5] != DOS_SLOT_CD)
        return 0;
    return &dos_files[h - 5];
}

static uint32_t x86_dos_dta(void) { return dta_lin; }

/* The sector cache: module memory (see the top of the file). */
static uint8_t  cd_buf[CD_SEC] __attribute__((section(".mods_cd.buf"), aligned(4)));
static uint32_t cd_buf_lba = 0xFFFFFFFFu;

/* A file open on the CD lives in the hard disk's handle slot, in the storage
   that slot's FatFs FIL would have used: no handle table of its own. */
typedef struct {
    uint32_t lba, size, pos;
    uint16_t time, date;
} cd_file_t;

_Static_assert(sizeof(cd_file_t) <= sizeof(FIL), "a CD file lives in a FIL slot");

/* The record a directory walk hands back. */
typedef struct {
    uint32_t lba, size;
    uint16_t time, date;
    uint8_t  attr;                           /* DOS attributes */
    char     name[13];                       /* 8.3, upper case, no ";1" */
} cd_ent_t;

/* ------------------------------------------------------------------------ */

static const uint8_t *cd_sector(uint32_t lba)
{
    if (lba == cd_buf_lba)
        return cd_buf;
    if (lba >= cd_vol_secs && cd_vol_secs)
        return NULL;
    if (cd_rd(lba * cd_stride + cd_skip, cd_buf, CD_SEC) != 0) {
        cd_buf_lba = 0xFFFFFFFFu;
        return NULL;
    }
    x86_cd_reads++;
    cd_buf_lba = lba;
    return cd_buf;
}

static uint32_t le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

int x86_cd_mount(x86_cd_read_fn rd, uint8_t drive)
{
    /* .iso, then raw MODE1 (.bin), then raw MODE2/XA: whichever has the
       Primary Volume Descriptor -- type 1, "CD001" -- at sector 16. */
    static const uint16_t lay[3][2] = { { 2048, 0 }, { 2352, 16 }, { 2352, 24 } };
    x86_cd_letter = 0;
    cd_rd = rd;
    cd_vol_secs = 0;
    for (unsigned i = 0; i < 3; i++) {
        cd_stride = lay[i][0];
        cd_skip = lay[i][1];
        cd_buf_lba = 0xFFFFFFFFu;
        const uint8_t *p = cd_sector(16);
        if (p && p[0] == 1 && memcmp(p + 1, "CD001", 5) == 0) {
            cd_vol_secs = le32(p + 80);
            cd_root_lba = le32(p + 156 + 2);
            cd_root_len = le32(p + 156 + 10);
            cd_cwd[0] = 0;
            cd_cur = 0;
            cf_open = 0;
            x86_cd_letter = drive;
            return 0;
        }
    }
    cd_buf_lba = 0xFFFFFFFFu;
    return -1;
}

void x86_cd_ss_loaded(void)
{
    cd_buf_lba = 0xFFFFFFFFu;
}

void x86_cd_unmount(void)
{
    x86_cd_letter = 0;
    cd_buf_lba = 0xFFFFFFFFu;
}

/* Bytes of a logical extent, starting `off` bytes in, into GUEST memory. */
static uint32_t cd_read_guest(uint32_t lba, uint32_t off, uint32_t lin, uint32_t n)
{
    uint32_t done = 0;
    while (done < n) {
        uint32_t at = off + done;
        const uint8_t *s = cd_sector(lba + at / CD_SEC);
        if (!s)
            break;
        uint32_t in = at % CD_SEC, k = CD_SEC - in;
        if (k > n - done)
            k = n - done;
        if (x86_guest_copy_in(lin + done, s + in, k) != k)
            break;
        done += k;
    }
    return done;
}

/* ---- directories -------------------------------------------------------- */

static char cd_up(char c) { return (c >= 'a' && c <= 'z') ? (char)(c - 32) : c; }

/* The next record of a directory extent at *off. 0 at the end. "." and ".."
   come back as such, the way DOS lists them in a subdirectory. */
static int cd_dir_next(uint32_t lba, uint32_t len, uint32_t *off, cd_ent_t *e)
{
    while (*off < len) {
        const uint8_t *s = cd_sector(lba + *off / CD_SEC);
        if (!s)
            return 0;
        uint32_t in = *off % CD_SEC;
        uint8_t rl = s[in];
        if (rl == 0 || in + rl > CD_SEC) {          /* rest of this sector is padding */
            *off = (*off / CD_SEC + 1u) * CD_SEC;
            continue;
        }
        const uint8_t *r = s + in;
        *off += rl;
        if (rl < 34)
            continue;
        e->lba = le32(r + 2);
        e->size = le32(r + 10);
        e->attr = (r[25] & 2) ? 0x10 : 0x01;        /* directory, or read-only file */
        if (r[25] & 1)
            e->attr |= 0x02;                        /* "existence" bit = hidden */
        unsigned y = r[18] >= 80 ? r[18] - 80u : 0u;
        e->date = (uint16_t)((y << 9) | ((r[19] & 15u) << 5) | (r[20] & 31u));
        e->time = (uint16_t)((r[21] << 11) | (r[22] << 5) | (r[23] >> 1));
        unsigned nl = r[32], j = 0;
        const uint8_t *nm = r + 33;
        if (nl == 1 && nm[0] <= 1) {
            e->name[0] = '.';
            e->name[1] = nm[0] ? '.' : 0;
            e->name[2] = 0;
            return 1;
        }
        for (unsigned i = 0; i < nl && j < 12; i++) {
            char c = (char)nm[i];
            if (c == ';')
                break;
            e->name[j++] = cd_up(c);
        }
        if (j && e->name[j - 1] == '.')             /* "README." = no extension */
            j--;
        e->name[j] = 0;
        return 1;
    }
    return 0;
}

/* Walk `path` ('/' separated, upper case, relative to the root). "" is the
   root itself. 1 and the entry when found. */
static int cd_lookup(const char *path, cd_ent_t *out)
{
    uint32_t lba = cd_root_lba, len = cd_root_len;
    out->lba = lba; out->size = len; out->attr = 0x10;
    out->time = 0; out->date = 0; out->name[0] = 0;
    while (*path) {
        const char *e = path;
        while (*e && *e != '/')
            e++;
        unsigned n = (unsigned)(e - path);
        if (!(out->attr & 0x10))
            return 0;                               /* a file is not a directory */
        uint32_t off = 0;
        cd_ent_t d;
        int found = 0;
        while (cd_dir_next(lba, len, &off, &d)) {
            if (strlen(d.name) == n && memcmp(d.name, path, n) == 0) {
                found = 1;
                break;
            }
        }
        if (!found)
            return 0;
        *out = d;
        lba = d.lba;
        len = d.size;
        path = *e ? e + 1 : e;
    }
    return 1;
}

/* ---- paths ------------------------------------------------------------- */

/* Does this drive number (0 = default, 1 = A:) mean the CD? */
static int cd_drive_is(uint8_t dl)
{
    return dl ? dl == (uint8_t)(x86_cd_letter + 1u) : cd_cur;
}

/* A guest path that names the CD, folded against its CWD into `out`:
   '/' separated, upper case, no leading separator, "." and ".." resolved.
   0 when the path is not on the CD (another letter, or none while the current
   drive is the hard disk); -1 when it is on the CD but climbs out of it. */
#if X86_FOLDER
#define CD_PATH_INLINE
#else
#define CD_PATH_INLINE __attribute__((always_inline)) inline
#endif
static CD_PATH_INLINE int cd_path_str(const char *raw, char *out, unsigned max);
static int cd_path(uint32_t lin, char *out, unsigned max)
{
    char raw[80];
    unsigned i = 0;
    while (i < sizeof(raw) - 1) {
        uint8_t c;
        if (x86_guest_copy_out(&c, lin + i, 1) != 1 || !c)
            break;
        raw[i++] = (char)c;
    }
    raw[i] = 0;
    return cd_path_str(raw, out, max);
}

static CD_PATH_INLINE int cd_path_str(const char *raw, char *out, unsigned max)
{
    const char *s = raw;
    if (s[0] && s[1] == ':') {
        if ((uint8_t)(cd_up(s[0]) - 'A') != x86_cd_letter)
            return 0;
        s += 2;
    } else if (!cd_cur) {
        return 0;
    }
    unsigned n = 0;
    if (*s != '\\' && *s != '/') {                  /* relative: from the CWD */
        while (cd_cwd[n] && n < max - 1) {
            out[n] = cd_cwd[n];
            n++;
        }
    }
    while (*s) {
        while (*s == '\\' || *s == '/')
            s++;
        const char *e = s;
        while (*e && *e != '\\' && *e != '/')
            e++;
        unsigned len = (unsigned)(e - s);
        if (len == 2 && s[0] == '.' && s[1] == '.') {
            if (!n)
                return -1;
            while (n && out[n - 1] != '/')
                n--;
            if (n)
                n--;
        } else if (len && !(len == 1 && s[0] == '.')) {
            if (n + 1u + len >= max)
                return -1;
            if (n)
                out[n++] = '/';
            for (unsigned k = 0; k < len; k++)
                out[n++] = cd_up(s[k]);
        }
        s = e;
    }
    out[n] = 0;
    return 1;
}

#if X86_FOLDER
/*
 * RUNNING A PROGRAM OFF THE CD (folder core). INT 21h's own file calls on D:
 * are answered below, but the program loader and EXEC read through FatFs --
 * the folder core's x86_hostfs.c -- so it is handed the CD as "D:/PATH" and
 * comes here for the lookup and the bytes. An installer on a game's CD
 * (D:\INSTALL.EXE) and a game that runs from its disc need exactly this.
 */
int x86_cd_path_str(const char *raw, char *out, unsigned max)
{
    return cd_path_str(raw, out, max);
}

/* 0 = not there, 1 = a file, 2 = a directory; `p` as cd_path_str() makes it. */
int x86_cd_stat(const char *p, uint32_t *lba, uint32_t *size)
{
    cd_ent_t e;
    while (*p == '/')
        p++;
    if (!cd_lookup(p, &e))
        return 0;
    *lba = e.lba;
    *size = e.size;
    return (e.attr & 0x10) ? 2 : 1;
}

/* `n` bytes of the extent at `lba`, from `off`, into HOST memory. */
uint32_t x86_cd_pread(uint32_t lba, uint32_t off, void *dst, uint32_t n)
{
    uint32_t done = 0;
    while (done < n) {
        uint32_t at = off + done;
        const uint8_t *src = cd_sector(lba + at / CD_SEC);
        if (!src)
            break;
        uint32_t in = at % CD_SEC, k = CD_SEC - in;
        if (k > n - done)
            k = n - done;
        memcpy((uint8_t *)dst + done, src + in, k);
        done += k;
    }
    return done;
}

/* The launch starts on the CD: it becomes the current drive, `p` its CWD. */
void x86_cd_chdir(const char *p)
{
    char tmp[sizeof(cd_cwd) + 2];
    tmp[0] = '\\';
    strncpy(tmp + 1, p, sizeof(tmp) - 2);
    tmp[sizeof(tmp) - 1] = 0;
    cd_cur = 1;
    if (cd_path_str(tmp, cd_cwd, sizeof(cd_cwd)) != 1)
        cd_cwd[0] = 0;
}
#endif

/* ---- INT 21h ----------------------------------------------------------- */

static void cd_ok(void)            { x86_hle_set_cf(0); }
static void cd_fail(uint16_t code) { x86_set_ax(code); x86_hle_set_cf(1); }

static int cd_find_report(const cd_ent_t *e)
{
    uint8_t hdr[2] = { CD_FIND_MAGIC, cf_serial };
    uint8_t rec[22];
    rec[0] = e->attr;
    rec[1] = (uint8_t)e->time; rec[2] = (uint8_t)(e->time >> 8);
    rec[3] = (uint8_t)e->date; rec[4] = (uint8_t)(e->date >> 8);
    rec[5] = (uint8_t)e->size; rec[6] = (uint8_t)(e->size >> 8);
    rec[7] = (uint8_t)(e->size >> 16); rec[8] = (uint8_t)(e->size >> 24);
    memset(rec + 9, 0, 13);
    memcpy(rec + 9, e->name, strlen(e->name));
    uint32_t dta = x86_dos_dta();
    return x86_guest_copy_in(dta, hdr, 2) == 2 && x86_guest_copy_in(dta + 0x15, rec, 22) == 22;
}

static int cd_find_step(void)
{
    cd_ent_t e;
    while (cd_dir_next(cf_lba, cf_len, &cf_off, &e)) {
        /* The root has no "." / ".." on DOS. */
        if (e.name[0] == '.' && cf_lba == cd_root_lba)
            continue;
        if ((e.attr & (0x02 | 0x10)) & ~cf_attr)
            continue;
        char field[11];
        if (e.name[0] == '.') {
            memset(field, ' ', 11);
            field[0] = '.';
            if (e.name[1]) field[1] = '.';
        } else {
            dos_83_field(e.name, field);
        }
        if (dos_83_match(cf_pat, field))
            return cd_find_report(&e);
    }
    return 0;
}

static uint32_t ds_dx(void)
{
    return cpu_state_ptr->segs[3].base + (uint16_t)cpu_state_ptr->regs[2];
}

int x86_cd_int21(uint8_t func)
{
    uint32_t *r = cpu_state_ptr->regs;
    uint16_t bx = (uint16_t)r[3], cx = (uint16_t)r[1];
    uint8_t al = (uint8_t)r[0], dl = (uint8_t)r[2];
    char path[64];
    cd_ent_t e;
    int on;

    switch (func) {
    case 0x0E:                                      /* select drive */
        cd_cur = (dl == x86_cd_letter);
#if X86_FOLDER
        return 0;                   /* x86_dos.c tracks A: and C: and answers */
#else
        x86_set_al((uint8_t)(x86_cd_letter >= 4u ? x86_cd_letter + 1u : 5u));
        break;
#endif
    case 0x19:                                      /* current drive */
        if (!cd_cur)
            return 0;
        x86_set_al(x86_cd_letter);
        break;
    case 0x47: {                                    /* get current directory */
        if (!cd_drive_is(dl))
            return 0;
        char buf[sizeof(cd_cwd)];
        unsigned i = 0;
        for (; cd_cwd[i]; i++)
            buf[i] = cd_cwd[i] == '/' ? '\\' : cd_cwd[i];
        buf[i] = 0;
        x86_guest_copy_in(cpu_state_ptr->segs[3].base + (uint16_t)r[6], buf, i + 1);
        x86_set_ax(0x0100);
        cd_ok();
        break;
    }
    case 0x36:                                      /* free space: none, it is a CD */
        if (!cd_drive_is(dl))
            return 0;
        {
            uint32_t total = cd_vol_secs, spc = 1;
            while (total > 0xFFFFu && spc < 0x40u) { spc <<= 1; total >>= 1; }
            x86_set_ax((uint16_t)spc);
            x86_set_bx(0);
            x86_set_cx(CD_SEC);
            x86_set_dx((uint16_t)(total > 0xFFFFu ? 0xFFFFu : total));
        }
        break;
    case 0x3B:                                      /* change directory */
        on = cd_path(ds_dx(), path, sizeof(cd_cwd));
        if (!on)
            return 0;
        if (on < 0 || !cd_lookup(path, &e) || !(e.attr & 0x10)) {
            cd_fail(0x03);
            break;
        }
        strcpy(cd_cwd, path);
        cd_ok();
        break;
    case 0x3C: case 0x41: case 0x5A: case 0x5B: case 0x39: case 0x3A:
        on = cd_path(ds_dx(), path, sizeof(path));  /* write: never on a CD */
        if (!on)
            return 0;
        cd_fail(0x05);
        break;
    case 0x56:                                      /* rename: from DS:DX */
        if (!cd_path(ds_dx(), path, sizeof(path)))
            return 0;
        cd_fail(0x05);
        break;
    case 0x43:                                      /* attributes */
        on = cd_path(ds_dx(), path, sizeof(path));
        if (!on)
            return 0;
        if (on < 0 || !path[0] || !cd_lookup(path, &e)) { cd_fail(0x02); break; }
        if (al != 0) { cd_fail(0x05); break; }
        x86_set_cx(e.attr);
        cd_ok();
        break;
    case 0x3D: {                                    /* open */
        on = cd_path(ds_dx(), path, sizeof(path));
        if (!on)
            return 0;
        if ((al & 3u) != 0) { cd_fail(0x05); break; }
        if (on < 0 || !path[0] || !cd_lookup(path, &e)) { cd_fail(0x02); break; }
        if (e.attr & 0x10) { cd_fail(0x05); break; }
        int slot = x86_dos_slot_alloc_cd();
        if (slot < 0) { cd_fail(0x04); break; }
        cd_file_t *f = (cd_file_t *)x86_dos_slot_cd((uint16_t)(slot + 5));
        f->lba = e.lba; f->size = e.size; f->pos = 0;
        f->time = e.time; f->date = e.date;
        x86_set_ax((uint16_t)(slot + 5));
        cd_ok();
        break;
    }
    case 0x3E: case 0x3F: case 0x40: case 0x42: case 0x57: {
        cd_file_t *f = (cd_file_t *)x86_dos_slot_cd(bx);
        if (!f)
            return 0;
        if (func == 0x3E) {
            x86_dos_slot_free(bx - 5);
            cd_ok();
        } else if (func == 0x3F) {
            uint32_t n = cx, left = f->pos < f->size ? f->size - f->pos : 0;
            if (n > left)
                n = left;
            n = cd_read_guest(f->lba, f->pos, ds_dx(), n);
            f->pos += n;
            x86_set_ax((uint16_t)n);
            cd_ok();
        } else if (func == 0x40) {
            cd_fail(0x05);
        } else if (func == 0x42) {
            uint32_t off = ((uint32_t)cx << 16) | (uint16_t)r[2];
            uint32_t base = al == 1 ? f->pos : al == 2 ? f->size : 0;
            if (al > 2) { cd_fail(0x01); break; }
            f->pos = base + off;
            x86_set_ax((uint16_t)f->pos);
            x86_set_dx((uint16_t)(f->pos >> 16));
            cd_ok();
        } else {                                    /* 57h: date and time */
            if (al != 0) { cd_fail(0x05); break; }
            x86_set_cx(f->time);
            x86_set_dx(f->date);
            cd_ok();
        }
        break;
    }
    case 0x44:                                      /* IOCTL */
        if (al == 0x00) {
            if (!x86_dos_slot_cd(bx))
                return 0;
            x86_set_dx(x86_cd_letter);              /* a file, on drive D: */
            x86_set_ax(x86_cd_letter);
            cd_ok();
        } else if (al == 0x09 || al == 0x08) {
            if (!cd_drive_is((uint8_t)bx))
                return 0;
            if (al == 0x09)
                x86_set_dx(0x1000);                 /* remote: MSCDEX drives are */
            else
                x86_set_ax(0);                      /* removable */
            cd_ok();
        } else {
            return 0;
        }
        break;
    case 0x4E: {                                    /* find first */
        on = cd_path(ds_dx(), path, sizeof(path));
        if (!on)
            return 0;
        if (on < 0) { cd_fail(0x03); break; }
        char *stem = path;
        for (char *q = path; *q; q++)
            if (*q == '/')
                stem = q + 1;
        char pat[13];
        strncpy(pat, stem, sizeof(pat) - 1);
        pat[sizeof(pat) - 1] = 0;
        if (stem != path)
            stem[-1] = 0;
        else
            path[0] = 0;
        if (!cd_lookup(path, &e) || !(e.attr & 0x10)) { cd_fail(0x03); break; }
        cf_lba = e.lba; cf_len = e.size; cf_off = 0;
        cf_attr = (uint8_t)(cx & 0x16);
        cf_serial++;
        cf_open = 1;
        dos_83_pattern(pat, cf_pat);
        if (!cd_find_step()) { cf_open = 0; cd_fail(0x12); break; }
        x86_set_ax(0);
        cd_ok();
        break;
    }
    case 0x4F: {                                    /* find next */
        uint8_t d[2];
        if (x86_guest_copy_out(d, x86_dos_dta(), 2) != 2 || d[0] != CD_FIND_MAGIC)
            return 0;
        if (!cf_open || d[1] != cf_serial || !cd_find_step()) {
            cf_open = 0;
            cd_fail(0x12);
            break;
        }
        x86_set_ax(0);
        cd_ok();
        break;
    }
    default:
        return 0;
    }
    x86_cd_calls++;
    x86_cd_last_func = 0x2100u | func;
    return 1;
}

/* ---- INT 2Fh AH=15h: MSCDEX -------------------------------------------- */

/* The device header MSCDEX hands out (AX=1501h, IOCTL 0): a character device
   named MSCD001 in the BIOS page's free stretch, with strategy and interrupt
   entries that are a bare RETF -- a program that calls the driver directly
   gets no work done, but does not crash. */
#define CD_HDR_SEG 0xF000u
#define CD_HDR_OFF 0xF800u

static void cd_plant_header(void)
{
    uint8_t h[0x18];
    memset(h, 0, sizeof(h));
    h[0] = h[1] = h[2] = h[3] = 0xFF;               /* next driver: none */
    h[4] = 0x00; h[5] = 0xC8;                       /* char device, IOCTL, open/close */
    h[6] = h[8] = (uint8_t)(CD_HDR_OFF + 0x16);     /* strategy = interrupt = RETF */
    h[7] = h[9] = (uint8_t)((CD_HDR_OFF + 0x16) >> 8);
    memcpy(h + 0x0A, "MSCD001 ", 8);
    h[0x14] = 0;                                    /* drive letter: set by MSCDEX */
    h[0x15] = 1;                                    /* one unit */
    h[0x16] = 0xCB;                                 /* RETF */
    x86_guest_copy_in((CD_HDR_SEG << 4) + CD_HDR_OFF, h, sizeof(h));
}

static void put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}

/* Red Book minute:second:frame, as MSCDEX packs it (frame in the low byte). */
static uint32_t cd_msf(uint32_t lba)
{
    lba += 150u;
    return ((lba / 4500u) << 16) | (((lba / 75u) % 60u) << 8) | (lba % 75u);
}

static uint32_t cd_from_msf(uint32_t v)
{
    uint32_t l = ((v >> 16) & 0xFFu) * 4500u + ((v >> 8) & 0xFFu) * 75u + (v & 0xFFu);
    return l >= 150u ? l - 150u : 0u;
}

/* A device request (AX=1510h). Returns the status word. */
static uint16_t cd_request(uint32_t rq)
{
    uint8_t h[0x1A];
    if (x86_guest_copy_out(h, rq, sizeof(h)) != sizeof(h))
        return 0x8102;                              /* "not ready" */
    uint8_t cmd = h[2];
    uint32_t xfer = ((uint32_t)(h[0x10] | (h[0x11] << 8)) << 4) + (uint16_t)(h[0x0E] | (h[0x0F] << 8));

    if (cmd == 3 || cmd == 12) {                    /* IOCTL input / output */
        uint8_t cb[12];
        uint16_t len = (uint16_t)(h[0x12] | (h[0x13] << 8));
        if (len > sizeof(cb))
            len = sizeof(cb);
        memset(cb, 0, sizeof(cb));
        if (x86_guest_copy_out(cb, xfer, 1) != 1)
            return 0x8102;
        if (cmd == 12)
            return 0x0100;                          /* eject / lock / reset: done */
        switch (cb[0]) {
        case 0:  put32(cb + 1, (CD_HDR_SEG << 16) | CD_HDR_OFF); break;
        case 1:  put32(cb + 2, 0); break;           /* head at sector 0 */
        case 4:  cb[1] = 0; cb[2] = 0xFF; cb[3] = 1; cb[4] = 0xFF;
                 cb[5] = 2; cb[6] = 0xFF; cb[7] = 3; cb[8] = 0xFF; break;
        case 6:  put32(cb + 1, 0x00000202u); break; /* door unlocked, HSG + Red Book */
        case 7:  cb[2] = (uint8_t)CD_SEC; cb[3] = (uint8_t)(CD_SEC >> 8); break;
        case 8:  put32(cb + 1, cd_vol_secs); break;
        case 9:  cb[1] = 1; break;                  /* media NOT changed */
        case 10: cb[1] = 1; cb[2] = 1; put32(cb + 3, cd_msf(cd_vol_secs)); break;
        case 11: put32(cb + 2, cd_msf(0)); cb[6] = 0x40; break;  /* track 1: data */
        case 12: case 13: case 15: break;           /* Q channel, sub-channel, audio: idle */
        default: return 0x8103;                     /* unknown command */
        }
        x86_guest_copy_in(xfer, cb, len ? len : 1);
        return 0x0100;
    }
    if (cmd == 128 || cmd == 130) {                 /* READ LONG (and prefetch) */
        uint32_t n = (uint32_t)(h[0x12] | (h[0x13] << 8));
        uint32_t start = le32(h + 0x14);
        if (h[0x0D] == 1)
            start = cd_from_msf(start);
        if (cmd == 130)
            return 0x0100;
        if (cd_read_guest(start, 0, xfer, n * CD_SEC) != n * CD_SEC)
            return 0x8108;                          /* sector not found */
        return 0x0100;
    }
    if (cmd == 13 || cmd == 14 || cmd == 131 || cmd == 132 || cmd == 133 || cmd == 136)
        return 0x0100;                              /* open/close, seek, audio: done, silent */
    return 0x8103;
}

int x86_cd_int2f(void)
{
    uint32_t *r = cpu_state_ptr->regs;
    uint8_t al = (uint8_t)r[0];
    uint16_t cx = (uint16_t)r[1];
    uint32_t es_bx = cpu_state_ptr->segs[0].base + (uint16_t)r[3];

    x86_cd_calls++;
    x86_cd_last_func = 0x2F00u | al;
    switch (al) {
    case 0x00:                                      /* installed? */
        x86_set_bx(1);
        x86_set_cx(x86_cd_letter);
        cd_plant_header();
        break;
    case 0x01: {                                    /* drive device list */
        uint8_t d[5] = { 0, (uint8_t)CD_HDR_OFF, (uint8_t)(CD_HDR_OFF >> 8),
                         (uint8_t)CD_HDR_SEG, (uint8_t)(CD_HDR_SEG >> 8) };
        cd_plant_header();
        x86_guest_copy_in(es_bx, d, 5);
        break;
    }
    case 0x02: case 0x03: case 0x04: {              /* copyright / abstract / biblio name */
        if (cx != x86_cd_letter) { x86_set_ax(0x0F); x86_hle_set_cf(1); break; }
        const uint8_t *p = cd_sector(16);
        uint8_t n[38];
        memset(n, 0, sizeof(n));
        if (p) {
            memcpy(n, p + 702 + (al - 2u) * 37u, 37);
            for (int i = 36; i >= 0 && (n[i] == ' ' || !n[i]); i--)
                n[i] = 0;
        }
        x86_guest_copy_in(es_bx, n, sizeof(n));
        x86_hle_set_cf(0);
        break;
    }
    case 0x05: {                                    /* read volume descriptor DX */
        if (cx != x86_cd_letter) { x86_set_ax(0x0F); x86_hle_set_cf(1); break; }
        uint32_t lba = 16u + (uint16_t)r[2];
        const uint8_t *p = cd_sector(lba);
        if (!p) { x86_set_ax(0x15); x86_hle_set_cf(1); break; }
        x86_guest_copy_in(es_bx, p, CD_SEC);
        x86_set_ax(p[0] == 0xFF ? 0xFF : p[0]);
        x86_hle_set_cf(0);
        break;
    }
    case 0x08: {                                    /* absolute read */
        if (cx != x86_cd_letter) { x86_set_ax(0x0F); x86_hle_set_cf(1); break; }
        uint32_t lba = ((uint32_t)(uint16_t)r[6] << 16) | (uint16_t)r[7];
        uint32_t n = (uint16_t)r[2];
        if (cd_read_guest(lba, 0, es_bx, n * CD_SEC) != n * CD_SEC) {
            x86_set_ax(0x15); x86_hle_set_cf(1); break;
        }
        x86_hle_set_cf(0);
        break;
    }
    case 0x09:                                      /* absolute write */
        x86_set_ax(0x0F); x86_hle_set_cf(1);
        break;
    case 0x0B:                                      /* is CX a CD drive? */
        x86_set_ax(cx == x86_cd_letter ? 0x5AD8 : 0);
        x86_set_bx(0xADAD);
        break;
    case 0x0C:                                      /* MSCDEX version 2.21 */
        x86_set_bx(0x0215);
        break;
    case 0x0D: {                                    /* drive letters */
        uint8_t d = x86_cd_letter;
        x86_guest_copy_in(es_bx, &d, 1);
        break;
    }
    case 0x10: {                                    /* device request */
        uint16_t st = cx == x86_cd_letter ? cd_request(es_bx) : 0x810F;
        uint8_t s2[2] = { (uint8_t)st, (uint8_t)(st >> 8) };
        x86_guest_copy_in(es_bx + 3, s2, 2);
        break;
    }
    default:
        x86_set_ax(0x01);
        x86_hle_set_cf(1);
        break;
    }
    return 1;
}
