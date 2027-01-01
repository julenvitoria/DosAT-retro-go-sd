/*
 * The part of x86_dos.c a module may use (x86_mod.h, the module sources).
 *
 * These are x86_dos.c's own static helpers and state, exported under x86_dos_
 * names by alias so the core's code keeps calling them as before. A module
 * links against the core's ELF, so anything it names here must be kept by the
 * core's own link: a helper only a module calls is dropped by --gc-sections
 * and the module link fails on it, which is the point -- such code belongs in
 * the module.
 */
#ifndef X86_DOS_MOD_H
#define X86_DOS_MOD_H
#include <stdint.h>
#include "lib/FatFs/ff.h"

#define DOS_MAX_FILES 16
#define DOS_SLOT_FAT  1u
enum { DOS_DEV_NONE = 0, DOS_DEV_CON, DOS_DEV_NUL, DOS_DEV_EMS };
#define DOS_DEV_HANDLE(d)  ((uint16_t)(0x00F0 + (d)))   /* a device's own number */
extern FIL    *dos_files;                               /* DOS_MAX_FILES, x86_hostfs.c */
extern uint8_t dos_file_used[DOS_MAX_FILES];

/* The drive parameter block (mods/dos21.c AH=1Fh/32h), in the 48 bytes between
   the shell PSP and the HLE stubs; x86_dos.c asserts it fits there. */
#define DOS_DPB_SEG   0x005Du
#define DOS_DPB_BYTES 0x21u

void     x86_dos_fail(uint16_t code);          /* CF=1, AX=code, kept for 59h */
void     x86_dos_ok(void);                     /* CF=0                        */
int      x86_dos_handle_alloc(void);           /* slot or -1                  */
FIL     *x86_dos_handle_get(uint16_t h);       /* FatFs file or NULL          */
int      x86_dos_handle_device(uint16_t h);    /* device id or 0              */
int      x86_dos_dev_open(int dev);             /* AX = a handle on it, or CF=1 */
int      x86_dos_name_is_device(const char *p);
void     x86_dos_path_from_guest(uint32_t lin, char *out, unsigned max);
void     x86_dos_guest_str(uint32_t lin, char *out, unsigned max);
void     x86_dos_log_path(const char *p);
void     x86_dos_fcb_path(const uint8_t *fcb, char *out, unsigned max);  /* NAME.EXT in the cwd */
extern char     x86_dos_cwd[48];               /* "" = root, no trailing '/'  */
extern uint16_t x86_dos_fcb_slots;             /* bit i: slot i opened by FCB */
extern uint16_t x86_dos_psp_seg;               /* the current PSP (AH=26h copies it) */
extern uint16_t x86_dos_umb_head;              /* upper memory's first MCB, 0 = none yet */
extern uint8_t  x86_dos_umb_linked;            /* AX=5802h                    */
int      x86_dos_con_getc(uint8_t *ch);        /* 1 = a byte, 0 = none yet    */
extern uint8_t  x86_dos_con_pending;           /* second byte of an extended key */
extern uint16_t x86_dos_ext_err;               /* last error code (AH=59h)    */
extern uint8_t  x86_dos_line_len, x86_dos_line_on;   /* AH=0Ah between retries */
extern const uint8_t x86_dos_country_us[34];   /* AH=38h / 65h                */

#endif
