/*
 * A loadable module (x86_mod.h): code, constants and initialised data as one
 * image, then zeroed data, all inside the core's module slot. The address is
 * the core's __MOD_SLOT_START__, passed by Makefile.core as --section-start;
 * core symbols come from its ELF (--just-symbols). scripts/mod_pack.py checks
 * that .bss follows .text directly and that the two fit the slot.
 */
SECTIONS
{
  .text : {
    *(.text.*_entry)
    *(.text .text.*)
    *(.rodata .rodata.*)
    *(.data .data.*)
    . = ALIGN(8);
  }
  .bss (NOLOAD) : {
    *(.bss .bss.*)
    *(COMMON)
    . = ALIGN(4);
  }
  /DISCARD/ : {
    *(.ARM.exidx*) *(.ARM.extab*) *(.comment) *(.ARM.attributes)
  }
}
