/*
 * THE CD-ROM DRIVE: an ISO 9660 image served as drive D:, with MSCDEX's
 * INT 2Fh AX=15xx interface in front of it.
 *
 * What a CD title needs from a PC, in the order it asks:
 *   1. INT 2Fh AX=1500h -- "is MSCDEX there, and which letter is the CD?";
 *   2. INT 21h on that letter -- open / read / seek / find / chdir, exactly as
 *      on a hard disk, except that nothing can be written;
 *   3. sometimes INT 2Fh AX=1510h device requests: the volume size, "has the
 *      disc changed", the audio track table, raw sector reads.
 * All three are answered here. CD AUDIO is not played: a play request
 * succeeds and stays silent.
 *
 * The image is read through ONE callback (x86_cd_mount's `rd`), a byte range
 * of the image FILE. The core's is the firmware's stdio (src/main.c); the
 * tier-1 harness hands it a memory copy. Sector layout is the module's
 * business: a .iso is 2,048-byte sectors, a .bin is 2,352-byte raw ones with
 * the user data 16 (MODE1) or 24 (MODE2/XA) bytes in; x86_cd_mount() finds
 * the volume descriptor in each layout and keeps the one that answers.
 *
 * OPTIONAL MODULE (x86_modules.h): the code and its 2 KB sector buffer sit
 * last in the image, and a title whose .cfg names no image gives them to the
 * guest. So every entry point below is reached only behind x86_cd_letter,
 * which only x86_cd_mount() sets, which main.c calls only with x86_mod_cd.
 */
#ifndef X86_CD_H
#define X86_CD_H
#include <stdint.h>

/* A byte range of the image file; 0 on success. */
typedef int (*x86_cd_read_fn)(uint32_t off, void *dst, uint32_t n);

/* 0 = no CD; otherwise the drive NUMBER (3 = D:). */
extern uint8_t x86_cd_letter;

/* Mount an image read through `rd` as drive `drive` (3 = D:). 0 on success,
   negative when no ISO 9660 volume descriptor was found in any layout. */
int x86_cd_mount(x86_cd_read_fn rd, uint8_t drive);
void x86_cd_unmount(void);
/* After a savestate load: the sector buffer holds THIS session's bytes, the
   restored .bss says which sector they were in another session. */
void x86_cd_ss_loaded(void);

/* INT 21h, before the hard-disk path: 1 = answered, 0 = not a CD request. */
int x86_cd_int21(uint8_t func);
/* INT 2Fh AH=15h (MSCDEX). */
int x86_cd_int2f(void);

#if X86_FOLDER
/* Programs off the CD (folder core, x86_hostfs.c): the CD's own path of a
   guest path (1 on the CD, 0 not, -1 climbs out), a lookup (0 none, 1 file,
   2 directory), bytes of an extent into host memory, and the launch's
   starting drive and directory. */
int x86_cd_path_str(const char *raw, char *out, unsigned max);
int x86_cd_stat(const char *p, uint32_t *lba, uint32_t *size);
uint32_t x86_cd_pread(uint32_t lba, uint32_t off, void *dst, uint32_t n);
void x86_cd_chdir(const char *p);
#endif

/* Witnesses for probe.py. */
extern volatile uint32_t x86_cd_reads;      /* sectors fetched from the image */
extern volatile uint32_t x86_cd_calls;      /* INT 21h/2Fh requests answered  */
extern volatile uint32_t x86_cd_last_func;  /* (vector << 8) | function       */

/* The DOS side the CD shares with the hard disk (x86_dos.c). */
void dos_83_field(const char *s, char out[11]);
void dos_83_pattern(const char *s, char out[11]);
int  dos_83_match(const char pat[11], const char name[11]);

#endif
