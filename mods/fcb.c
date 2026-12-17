/*
 * MODULE FCB: the CP/M-style file calls (INT 21h 0Fh/10h, 13h-17h, 21h-24h,
 * 27h/28h). Only titles from the early 1980s and some loaders use them, so they
 * live on the card as /cores/dosat/FCB.BIN and load on the first such call
 * (x86_mod.h). FindFirst/FindNext by FCB (11h/12h) stay in the core: they
 * share the handle FindFirst's state, and MicroProse's loaders call them on
 * every start. The FCB layout and the handle stamp are described in x86_dos.c,
 * above fcb_set_al.
 */
#include <stdint.h>
#include <string.h>

#include "cutils.h"
#include "x86_cpu.h"
#include "x86_mod.h"
#include "x86_dos_mod.h"
#include "lib/FatFs/ff.h"

X86_MOD_KEY_RANGE(0x21, 0x0F, 0x10)
X86_MOD_KEY_RANGE(0x21, 0x13, 0x17)
X86_MOD_KEY_RANGE(0x21, 0x21, 0x24)
X86_MOD_KEY_RANGE(0x21, 0x27, 0x28)

extern uint32_t dta_lin;

static void fcb_set_al(uint8_t al)
{
    x86_set_ax((uint16_t)((cpu_state_ptr->regs[0] & 0xFF00u) | al));
}

static uint32_t fcb_base(uint32_t lin)
{
    uint8_t b0 = 0;
    (void)x86_guest_copy_out(&b0, lin, 1);
    return b0 == 0xFF ? lin + 7u : lin;
}

static unsigned fcb_recsize(const uint8_t *fcb)
{
    unsigned rs = fcb[0x0E] | (fcb[0x0F] << 8);
    return rs ? rs : 128u;
}

static uint32_t fcb_random(const uint8_t *fcb)
{
    uint32_t r = fcb[0x21] | (fcb[0x22] << 8) | ((uint32_t)fcb[0x23] << 16);
    if (fcb_recsize(fcb) < 64u)
        r |= (uint32_t)fcb[0x24] << 24;
    return r;
}

static void fcb_set_random(uint8_t *fcb, uint32_t r)
{
    fcb[0x21] = (uint8_t)r;
    fcb[0x22] = (uint8_t)(r >> 8);
    fcb[0x23] = (uint8_t)(r >> 16);
    if (fcb_recsize(fcb) < 64u)
        fcb[0x24] = (uint8_t)(r >> 24);
}

static uint32_t fcb_current(const uint8_t *fcb)
{
    return (uint32_t)(fcb[0x0C] | (fcb[0x0D] << 8)) * 128u + fcb[0x20];
}

static void fcb_set_current(uint8_t *fcb, uint32_t rec)
{
    fcb[0x0C] = (uint8_t)(rec >> 7);
    fcb[0x0D] = (uint8_t)(rec >> 15);
    fcb[0x20] = (uint8_t)(rec & 127u);
}

static void fcb_set_size(uint8_t *fcb, FSIZE_t sz)
{
    fcb[0x10] = (uint8_t)sz;         fcb[0x11] = (uint8_t)(sz >> 8);
    fcb[0x12] = (uint8_t)(sz >> 16); fcb[0x13] = (uint8_t)(sz >> 24);
}

/* The FIL behind an FCB: its stamped slot if that is still ours, else the
   file reopened by name into a fresh slot (and the FCB restamped). */
static FIL *fcb_file(uint8_t *fcb, int create)
{
    if (!create && fcb[0x18] == 'F' && fcb[0x19] == 'C' &&
        fcb[0x1A] < DOS_MAX_FILES &&
        dos_file_used[fcb[0x1A]] == DOS_SLOT_FAT &&
        (x86_dos_fcb_slots & (1u << fcb[0x1A])))
        return &dos_files[fcb[0x1A]];
    char path[64];
    x86_dos_fcb_path(fcb, path, sizeof(path));
    x86_dos_log_path(path);
    strncpy(x86_dos_last_path, path, sizeof(x86_dos_last_path) - 1);
    int slot = x86_dos_handle_alloc();
    if (slot < 0)
        return NULL;
    BYTE mode = create ? (FA_CREATE_ALWAYS | FA_READ | FA_WRITE)
                       : (FA_OPEN_EXISTING | FA_READ | FA_WRITE);
    FRESULT fr = f_open(&dos_files[slot], path, mode);
    if (fr != FR_OK && !create)
        fr = f_open(&dos_files[slot], path, FA_READ);   /* read-only medium */
    if (fr != FR_OK) {
        dos_file_used[slot] = 0;
        return NULL;
    }
    x86_dos_fcb_slots |= (uint16_t)(1u << slot);
    fcb[0x18] = 'F'; fcb[0x19] = 'C'; fcb[0x1A] = (uint8_t)slot;
    return &dos_files[slot];
}

/* Move `count` records at record `rec` between the file and the DTA.
   Returns the DOS code -- 0 all moved, 1 nothing (EOF) or disk full, 3 a
   partial last record, read and zero-padded -- and the records moved. */
static uint8_t fcb_xfer(FIL *f, uint8_t *fcb, uint32_t rec, uint32_t count,
                        int write, uint32_t *moved)
{
    unsigned rs = fcb_recsize(fcb);
    uint32_t want = count * rs, done = 0;
    uint8_t buf[512];
    *moved = 0;
    if (f_lseek(f, (FSIZE_t)rec * rs) != FR_OK)
        return 1;
    while (done < want) {
        UINT chunk = (want - done > sizeof(buf)) ? sizeof(buf)
                                                 : (UINT)(want - done);
        UINT n = 0;
        if (write) {
            if (x86_guest_copy_out(buf, dta_lin + done, chunk) != chunk ||
                f_write(f, buf, chunk, &n) != FR_OK)
                n = 0;
        } else {
            if (f_read(f, buf, chunk, &n) != FR_OK)
                n = 0;
            if (n)
                (void)x86_guest_copy_in(dta_lin + done, buf, n);
        }
        done += n;
        if (n < chunk)
            break;
    }
    fcb_set_size(fcb, f_size(f));
    if (write) {
        *moved = done / rs;
        return done == want ? 0 : 1;
    }
    *moved = (done + rs - 1) / rs;
    if (done == want)
        return 0;
    if (done % rs == 0)
        return 1;
    /* The partial record is padded to its full length with zeros. */
    memset(buf, 0, sizeof(buf));
    for (uint32_t pad = rs - done % rs; pad; ) {
        uint32_t k = pad > sizeof(buf) ? sizeof(buf) : pad;
        (void)x86_guest_copy_in(dta_lin + done, buf, k);
        done += k;
        pad -= k;
    }
    return 3;
}

/* The INT 21h side: one place that loads the FCB at DS:DX, runs the call and
   stores the FCB back. Returns -1 for a function this does not handle. */
/* "NAME.EXT" (FatFs, no LFN: already the 8.3 name) -> the 11-byte FCB field. */
static void fcb_name11(const char *fn, uint8_t *out)
{
    unsigned i = 0;
    memset(out, ' ', 11);
    while (*fn && *fn != '.' && i < 8) out[i++] = (uint8_t)*fn++;
    while (*fn && *fn != '.') fn++;
    if (*fn == '.') fn++;
    for (i = 8; *fn && i < 11; i++) out[i] = (uint8_t)*fn++;
}

/* One FCB name field against a pattern: '?' any one byte, '*' the rest of the
   field (name or extension), as DOSBox-X expands them. With `fill`, the
   pattern is a TARGET: write into `pat` what each wildcard stands for. */
static int fcb_wild(uint8_t *pat, const uint8_t *name, int fill)
{
    for (unsigned i = 0; i < 11; i++) {
        uint8_t c = pat[i];
        if (c >= 'a' && c <= 'z') c -= 32;
        if (c == '*') {
            unsigned end = i < 8 ? 8 : 11;
            for (; i < end; i++)
                if (fill) pat[i] = name[i];
            i--;
            continue;
        }
        if (c == '?') { if (fill) pat[i] = name[i]; continue; }
        if (fill) pat[i] = c;
        else if (c != name[i]) return 0;
    }
    return 1;
}

X86_MOD_ENTRY int fcb_entry(unsigned vec, unsigned ah, unsigned al_in)
{
    const uint8_t func = (uint8_t)ah;
    (void)vec; (void)al_in;
    uint32_t lin = fcb_base(cpu_state_ptr->segs[3].base +
                            (uint16_t)cpu_state_ptr->regs[2]);
    uint8_t fcb[37];
    if (x86_guest_copy_out(fcb, lin, sizeof(fcb)) != sizeof(fcb)) {
        fcb_set_al(0xFF);
        return 1;
    }
    uint8_t al = 0;
    uint32_t moved = 0;
    FIL *f;
    switch (func) {
    case 0x0F:                                  /* open */
    case 0x16:                                  /* create / truncate */
        f = fcb_file(fcb, func == 0x16);
        if (!f) { al = 0xFF; break; }
        if (fcb[0] == 0)
            fcb[0] = (uint8_t)(x86_dos_cur_drive + 1u);
        fcb[0x0C] = fcb[0x0D] = 0;              /* current block */
        fcb[0x0E] = 128; fcb[0x0F] = 0;         /* record size   */
        fcb_set_size(fcb, f_size(f));
        {
            char path[64];
            FILINFO fno;
            x86_dos_fcb_path(fcb, path, sizeof(path));
            if (f_stat(path, &fno) == FR_OK) {
                fcb[0x14] = (uint8_t)fno.fdate; fcb[0x15] = (uint8_t)(fno.fdate >> 8);
                fcb[0x16] = (uint8_t)fno.ftime; fcb[0x17] = (uint8_t)(fno.ftime >> 8);
            }
        }
        break;
    case 0x10:                                  /* close */
        if (fcb[0x18] == 'F' && fcb[0x19] == 'C' && fcb[0x1A] < DOS_MAX_FILES &&
            (x86_dos_fcb_slots & (1u << fcb[0x1A])) &&
            dos_file_used[fcb[0x1A]] == DOS_SLOT_FAT) {
            f_close(&dos_files[fcb[0x1A]]);
            dos_file_used[fcb[0x1A]] = 0;
            x86_dos_fcb_slots &= (uint16_t)~(1u << fcb[0x1A]);
        }
        fcb[0x18] = fcb[0x19] = 0;
        break;
    case 0x13: {                                /* delete */
        char path[64];
        x86_dos_fcb_path(fcb, path, sizeof(path));
        x86_dos_log_path(path);
        al = f_unlink(path) == FR_OK ? 0 : 0xFF;
        break;
    }
    case 0x14:                                  /* sequential read  */
    case 0x15: {                                /* sequential write */
        f = fcb_file(fcb, 0);
        if (!f) { al = 1; break; }
        uint32_t rec = fcb_current(fcb);
        al = fcb_xfer(f, fcb, rec, 1, func == 0x15, &moved);
        fcb_set_current(fcb, rec + moved);
        break;
    }
    case 0x17: {                                /* rename: old at 01h, new at 11h */
        /* Every file in the directory the old name (wildcards and all)
           matches, renamed to the new one with its wildcards filled from the
           match -- DOSBox-X's DOS_FCBRenameFile. AL=FFh if none or a rename
           fails. Capped, since a new name can match the pattern again. */
        DIR d;
        FILINFO fno;
        uint8_t tmp[37], m[11];
        char from[64], to[64];
        unsigned done = 0;
        al = 0xFF;
        if (f_opendir(&d, x86_dos_cwd) != FR_OK)
            break;
        memcpy(tmp, fcb, sizeof tmp);
        while (done < 64u && f_readdir(&d, &fno) == FR_OK && fno.fname[0]) {
            if (fno.fattrib & AM_DIR)
                continue;
            fcb_name11(fno.fname, m);
            if (!fcb_wild(fcb + 1, m, 0))
                continue;
            memcpy(tmp + 1, m, 11);
            x86_dos_fcb_path(tmp, from, sizeof from);
            memcpy(tmp + 1, fcb + 0x11, 11);
            fcb_wild(tmp + 1, m, 1);
            x86_dos_fcb_path(tmp, to, sizeof to);
            x86_dos_log_path(from);
            if (f_rename(from, to) != FR_OK) { al = 0xFF; break; }
            al = 0;
            done++;
        }
        f_closedir(&d);
        break;
    }
    case 0x21:                                  /* random read  */
    case 0x22: {                                /* random write */
        f = fcb_file(fcb, 0);
        if (!f) { al = 1; break; }
        uint32_t rec = fcb_random(fcb);
        fcb_set_current(fcb, rec);
        al = fcb_xfer(f, fcb, rec, 1, func == 0x22, &moved);
        break;
    }
    case 0x23: {                                /* file size in records */
        char path[64];
        FILINFO fno;
        x86_dos_fcb_path(fcb, path, sizeof(path));
        x86_dos_log_path(path);
        if (f_stat(path, &fno) != FR_OK) { al = 0xFF; break; }
        unsigned rs = fcb_recsize(fcb);
        fcb_set_random(fcb, (uint32_t)((fno.fsize + rs - 1) / rs));
        break;
    }
    case 0x24:                                  /* set random record */
        fcb_set_random(fcb, fcb_current(fcb));
        break;
    case 0x27:                                  /* random block read  */
    case 0x28: {                                /* random block write */
        uint16_t cx = (uint16_t)cpu_state_ptr->regs[1];
        f = fcb_file(fcb, 0);
        if (!f) { al = 1; x86_set_cx(0); break; }
        uint32_t rec = fcb_random(fcb);
        if (func == 0x28 && cx == 0) {          /* set the file's length */
            if (f_lseek(f, (FSIZE_t)rec * fcb_recsize(fcb)) != FR_OK ||
                f_truncate(f) != FR_OK)
                al = 1;
            fcb_set_size(fcb, f_size(f));
            break;
        }
        al = fcb_xfer(f, fcb, rec, cx, func == 0x28, &moved);
        x86_set_cx((uint16_t)moved);
        fcb_set_random(fcb, rec + moved);
        fcb_set_current(fcb, rec + moved);
        break;
    }
    default:
        return -1;
    }
    (void)x86_guest_copy_in(lin, fcb, sizeof(fcb));
    fcb_set_al(al);
    return 1;
}
