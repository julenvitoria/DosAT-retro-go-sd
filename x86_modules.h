/*
 * OPTIONAL MODULES: code at the tail of the core's RAM_EMU image that a title's
 * .cfg can do without. The linker puts them last, after .bss, in the order
 * below (dos_core.ld, .mods); the guest's frame pool starts where the last
 * NEEDED one ends, so a module nobody asked for becomes guest memory.
 *
 * The order is XMS, x87, Sound Blaster, EMS, CD, translator: the translator is
 * code only a title that asks for it (`[cpu] jit = on`) runs, so it goes first
 * -- and such a title keeps all the others; the CD drive is code only a title
 * with a disc image (`[cd] image`) runs, so it goes next; EMS is the one most titles do
 * without (`ems = false`), then the SB (`sbtype = none`), then the x87 (`fpu =
 * false`); XMS, which every DOS/4GW title needs, goes last.
 *
 * Rules for one:
 *  - its objects' code and constants only. Its variables stay in the core's
 *    .bss: they are read when the code is gone (and by a savestate);
 *  - every call into it is behind its x86_mod_* flag, and the flag is decided
 *    once, before the pool is claimed (mods_claim, src/main.c);
 *  - a module is dropped only when everything AFTER it is dropped too, so the
 *    one titles need most comes first.
 */
#ifndef X86_MODULES_H
#define X86_MODULES_H
#include <stdint.h>
/* Start-up code that runs once before the pool is claimed and is never called
   again: last in the image and always given to the guest. */
#define X86_ONCE_TEXT __attribute__((section(".mods_once"), noinline))
#define X86_ONCE_DATA __attribute__((section(".mods_once_ro")))   /* its tables */
extern uint8_t x86_mod_xms, x86_mod_fpu, x86_mod_sb, x86_mod_ems, x86_mod_cd, x86_mod_jit; /* 1 = its code is there */
/* Code of the CD module outside x86_cd.o (src/main.c's image reader). */
#define X86_CD_TEXT(name) __attribute__((section(".mods_cd." #name), noinline))
#endif
