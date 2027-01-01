/*
 * The folder mount's two halves meet here: x86_hostio.c sees
 * the firmware's ff.h, x86_hostfs.c the core's, so nothing in this header
 * names a FatFs type.
 */
#ifndef X86_HOSTIO_H
#define X86_HOSTIO_H

#include <stdint.h>

#define HOSTIO_DIRS 3           /* 0 FindFirst, 1 f_stat, 2 a module's scan */

typedef struct {
    uint32_t size;
    uint16_t date, time;
    uint8_t  attr;
    char     name[13];          /* the DOS 8.3 name, upper case */
} hostio_ent_t;

void    *hostio_open(const char *path, const char *mode);
int      hostio_close(void *f);
uint32_t hostio_read(void *f, void *dst, uint32_t n);
uint32_t hostio_write(void *f, const void *src, uint32_t n);
int      hostio_seek(void *f, uint32_t pos, int rd);   /* rd: next op reads */
int      hostio_flush(void *f);
int      hostio_remove(const char *path);
int      hostio_rename(const char *from, const char *to);
int      hostio_stat(const char *path, uint32_t *size);    /* 0 none, 1 file, 2 dir */
int      hostio_mkdir(const char *path);
int      hostio_free(const char *path, uint64_t *free_b, uint64_t *total_b);
int      hostio_opendir(unsigned slot, const char *path);
int      hostio_readdir(unsigned slot, hostio_ent_t *e);  /* 1, 0 end, -1 */
void     hostio_closedir(unsigned slot);

/* x86_hostfs.c: the folder the guest's C: is, e.g. "/dos/DOOM". */
void     x86_hostfs_set_root(const char *root);
/* A: as a folder inside C: ("" = no A:), set from the .cfg's `mount a` and
   moved by the OSK's disk key. */
void        x86_hostfs_set_a(const char *dir);
const char *x86_hostfs_a(void);
extern volatile uint32_t x86_hostfs_reopens;    /* a handle evicted, reopened */
extern volatile uint32_t x86_hostfs_opens;
extern volatile uint32_t x86_hostfs_ghosts;     /* ...found its FILE still open */
/* The console's POWER sleep closes every firmware file: flush before it,
   let the dead handles go after it (x86_hostfs.c). */
void x86_hostfs_sleep_flush(void);
void x86_hostfs_wake(void);
/* Savestates: hf[] is saved with the machine, the pool and the heap
   pointers stay this session's (x86_hostfs.c). */
void  x86_hostfs_ss_keep(void);
void *x86_hostfs_ss_block(uint32_t *bytes, int alloc);
void  x86_hostfs_ss_loaded(void);
void  hostio_ss_keep(void);

#endif
