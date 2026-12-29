/*
 * Retro-Go SD core linker script for the TinyEMU x86 DOS core.
 *
 * Forked from sdk/ld/core_ram_emu.ld per its own "Extending (multi-segment
 * cores)" instructions, to add a GNW_CORE_REGION_ITCM segment. Read that file
 * first -- it is the authoritative reference for the layout, the symbols and
 * the pitfalls; only the deltas are commented here.
 *
 * Reference implementation: cores/pce/pce_core.ld in the firmware tree.
 *
 * Two segments:
 *   0  RAM_EMU  entry trampoline + C code + data + bss   (mandatory, offset 0)
 *   1  ITCM     the hand-written Thumb-2 interpreter hot loop
 *
 * The interpreter's assembly emits into .itcram_hot, which the bare-metal test
 * harness (TEST.ld) maps to ITCMRAM directly. Gathering that same input section
 * into .core_itcm here means ONE assembly source serves both builds -- no
 * per-target section renaming.
 *
 * NOTE: DTCM is deliberately absent. It is not a core load target; it is a
 * firmware bump pool reached via mem_ctl(GW_MEM_DTC, ...) at runtime
 * ("AHB/DTCM are firmware dynamic pools (malloc / dtc_*), not load targets"
 * -- gnw_core_meta.h). The CPU state and guest page table are allocated there
 * at startup and reached through cpu_state_ptr / guest_page_table_ptr.
 *
 * NOTE: taking ITCM as a load segment consumes the same 64K that the firmware
 * otherwise offers as the GW_MEM_ITC bump pool. That is intentional here -- the
 * hot loop is the whole performance thesis -- but it means this core must not
 * also ask for ITC allocations.
 */

INCLUDE gnw_ram_emu.ld
INCLUDE gnw_itcm_core.ld
INCLUDE gnw_ram_uc_core.ld

MEMORY
{
  RAM_EMU (xrw) : ORIGIN = __RAM_EMU_START__,  LENGTH = __RAM_EMU_LENGTH__
  ITCM    (xrw) : ORIGIN = __ITCM_CORE_START__, LENGTH = __ITCM_CORE_LENGTH__
  RAM_UC  (xrw) : ORIGIN = __RAM_UC_CORE_START__, LENGTH = __RAM_UC_CORE_LENGTH__
}

PHDRS
{
  text PT_LOAD FLAGS(5); /* PF_R | PF_X */
  data PT_LOAD FLAGS(6); /* PF_R | PF_W */
  itcm PT_LOAD FLAGS(5); /* PF_R | PF_X */
  ramuc PT_LOAD FLAGS(5); /* PF_R | PF_X */
  ramucbss PT_LOAD FLAGS(6); /* PF_R | PF_W */
}

SECTIONS
{
  .core_entry __RAM_EMU_START__ :
  {
    KEEP(*(.core_entry))
    KEEP(*(.gw_core_bridge_probe))
    /* Host-read constants nothing in the core references (x86_io_log_slots):
       --gc-sections would drop them and the tools would have to guess. */
    KEEP(*(.keep.*))

    . = ALIGN(4);
    /* `.text.__uc.*` (X86_UC_TEXT, x86_cpu.h) is NOT matched here: cold code
       that goes to the RAM_UC segment below, as .bss.__uc.* does. */
    *(EXCLUDE_FILE(*emu8950.o *x86_opl.o *x86_mouse.o *x86_nor.o *x86_pgfile.o *x86_cfg.o *x86_ems.o *x86_xms.o *x86_x87.o *x86_cd.o *x86_jit.o *x86_jit_glue.o *x86_settings.o) .text)
    *(EXCLUDE_FILE(*emu8950.o *x86_opl.o *x86_mouse.o *x86_nor.o *x86_pgfile.o *x86_cfg.o *x86_ems.o *x86_xms.o *x86_x87.o *x86_cd.o *x86_jit.o *x86_jit_glue.o *x86_settings.o) .text.[!_]*)
    *(EXCLUDE_FILE(*emu8950.o *x86_opl.o *x86_mouse.o *x86_nor.o *x86_pgfile.o *x86_cfg.o *x86_ems.o *x86_xms.o *x86_x87.o *x86_cd.o *x86_jit.o *x86_jit_glue.o *x86_settings.o) .text._[!_]*)
    *(EXCLUDE_FILE(*emu8950.o *x86_opl.o *x86_mouse.o *x86_nor.o *x86_pgfile.o *x86_cfg.o *x86_ems.o *x86_xms.o *x86_x87.o *x86_cd.o *x86_jit.o *x86_jit_glue.o *x86_settings.o) .text.__[!u]*)
    *(EXCLUDE_FILE(*emu8950.o *x86_opl.o *x86_mouse.o *x86_nor.o *x86_pgfile.o *x86_cfg.o *x86_ems.o *x86_xms.o *x86_x87.o *x86_cd.o *x86_jit.o *x86_jit_glue.o *x86_settings.o) .text.__u[!c]*)
    *(EXCLUDE_FILE(*emu8950.o *x86_opl.o *x86_mouse.o *x86_nor.o *x86_pgfile.o *x86_cfg.o *x86_ems.o *x86_xms.o *x86_x87.o *x86_cd.o *x86_jit.o *x86_jit_glue.o) .rodata*)
    /* What modules use and the core alone would drop (x86_dos_mod.h). */
    KEEP(*(.mod_keep))
    /* emu8950's DECIMATED renderers (oplrate, emu8950.c _d1): only a title
       that asks for half-rate FM runs them, and RAM_UC has no room for them
       without costing the video arena a 4 KB step. */
    *emu8950.o(.ramemu_text*)
    /* Hot pieces of files that otherwise go to RAM_UC, which has no cache:
       the FM mix and the memory traps (x86_nor.c, NOR_HOT). */
    *x86_opl.o(.ramemu_text*)
    *x86_nor.o(.text.nor_trap)
    *(.glue_7)
    *(.glue_7t)

    . = ALIGN(4);
    __CORE_INIT_ARRAY_START__ = .;
    KEEP(*(SORT(.init_array.*)))
    KEEP(*(.init_array*))
    __CORE_INIT_ARRAY_END__ = .;
  } >RAM_EMU :text

  /* No ALIGN before this -- .data may be empty, and an ADVANCE without
     CONTENTS desynchronises __CORE_CODE_END__ from the flat binary. */
  .data :
  {
    __CORE_DATA_START__ = .;   /* savestates: the first byte of core state */
    *(.data*)

    /* .bss IS LOADED TOO, as zeros (8 KB of file), in this same section: the
       modules come after it, the flat payload has no gap to give, and the SDK's
       Makefile extracts .core_entry and .data only. */
    . = ALIGN(8);
    /* `.bss.__uc.*` (X86_UC_BSS, x86_cpu.h) is NOT matched here: those cold
       debug logs go to the RAM_UC segment below. `[!_]` keeps the pattern
       from claiming them while still taking every ordinary `.bss.<name>`. */
    /* EXCLUDE_FILE binds to the ONE pattern after it, hence one line each. */
    *(EXCLUDE_FILE(*emu8950.o *x86_opl.o *x86_mouse.o *x86_nor.o *x86_pgfile.o *x86_jit.o) .bss)
    *(EXCLUDE_FILE(*emu8950.o *x86_opl.o *x86_mouse.o *x86_nor.o *x86_pgfile.o *x86_jit.o) .bss.[!_]*)
    *(EXCLUDE_FILE(*emu8950.o *x86_opl.o *x86_mouse.o *x86_nor.o *x86_pgfile.o *x86_jit.o) .bss._[!_]*)
    *(EXCLUDE_FILE(*emu8950.o *x86_opl.o *x86_mouse.o *x86_nor.o *x86_pgfile.o *x86_jit.o) .bss.__[!u]*)
    *(EXCLUDE_FILE(*emu8950.o *x86_opl.o *x86_mouse.o *x86_nor.o *x86_pgfile.o *x86_jit.o) .bss.__u[!c]*)
    *(EXCLUDE_FILE(*emu8950.o *x86_opl.o *x86_mouse.o *x86_nor.o *x86_pgfile.o) COMMON)
    *x86_jit.o(.bss.x86_jit_*)
    /* The FM chip's state, read and written all through a render: RAM_UC has no
       cache, and these 3.7 KB are the page the video arena was short of
       (__CORE_RAM_UC_BSS_END__ below). */
    *x86_opl.o(.bss.opl_static_mem)
    . = ALIGN(8);

    /* `.dtcm_bss` is a TEST.ld section name: in the bare-metal harness it
       lands in real DTCM. THE SHIPPING CORE HAS NO DTCM LOAD SEGMENT (see the
       note at the top of this file), so anything still carrying that attribute
       is ordinary core RAM here -- and it MUST be named, because an ORPHAN
       `.dtcm_bss` is emitted by GCC as PROGBITS and the linker placed it
       between .data and .bss as a LOADED section. That cost 15,616 bytes of
       dos.bin payload to ship a block of zeros, and it is why the section is
       gathered here, inside NOLOAD, rather than left to orphan placement.

       Gathering the wildcard does NOT defeat --gc-sections: collection is per
       INPUT section, so each variable must also carry its own
       `.dtcm_bss.<name>` suffix or one live variable pins every dead one.
       That is exactly what happened -- `cga_expand` held the three
       1,024-entry `io_port_*_table`s (12,288 B, dead in this build because
       their only writer, x86_machine.c's port-map sync, is not compiled into
       the core) resident in RAM_EMU, at four guest page frames. */
    *(.dtcm_bss)
    *(.dtcm_bss.*)
    . = ALIGN(8);

    /* The optional modules (x86_modules.h), most needed first. */
    . = ALIGN(8);
    __MOD_XMS_START__ = .;
    *x86_xms.o(.text .text.* .rodata*)
    . = ALIGN(8);
    __MOD_FPU_START__ = .;
    /* Its rare half: the instructions themselves run from ITCM (.core_itcm). */
    *x86_x87.o(.text.x86_x87_init .text.x86_x87_peek_* .text.x87_env .text.x87_escape* .text.x87_load80)
    *x86_x87.o(.text.x87_store80 .text.x87_fprem .text.x87_sincos .text.x87_log2_1p .rodata*)
    . = ALIGN(8);
    __MOD_SB_START__ = .;
    *(.mods_sb.*)
    . = ALIGN(8);
    __MOD_EMS_START__ = .;
    *x86_ems.o(.text .text.[!_]* .rodata*)
    . = ALIGN(8);
    __MOD_CD_START__ = .;
    *x86_cd.o(.text .text.* .rodata*)
    *(.mods_cd.*)
    . = ALIGN(8);
    __MOD_JIT_START__ = .;
    *x86_jit.o(.text .text.* .rodata* .bss .bss.*)
    *x86_jit_glue.o(.text .text.* .rodata*)
    . = ALIGN(8);
    /* Start-up code, done with by the time the pool is claimed: always given
       to the guest (X86_ONCE_TEXT). */
    __MOD_ONCE_START__ = .;
    *(.mods_once*)
    /* The .cfg parser: read once, before the pool (cfg_read_once, src/main.c). */
    *x86_cfg.o(.text* .rodata*)
    . = ALIGN(8);
  } >RAM_EMU :data

  __CORE_CODE_END__ = .;
  __CORE_BSS_END__ = .;

  ASSERT(__CORE_BSS_END__ <= __RAM_EMU_END__,
         "Error: core code+data+bss overflows RAM_EMU")

  /* The module slot (x86_mod.h): the last two pager frames of RAM_EMU, lent to
     the guest until a module is loaded. Modules are linked at this address. */
  __MOD_SLOT_START__ = __RAM_EMU_END__ - 8208;
  ASSERT(__CORE_BSS_END__ <= __MOD_SLOT_START__,
         "Error: core overlaps the module slot")

  /* ------------------------------------------------------------------ */
  /* Segment 1: the interpreter hot loop, executing from 0-wait ITCM.    */
  /* VMA in ITCM, LMA in RAM_EMU so the payload carries the bytes;       */
  /* pack_core.py auto-detects the __CORE_ITCM_* symbol triple.          */
  /* ------------------------------------------------------------------ */
  .core_itcm __ITCM_CORE_START__ : AT(__CORE_CODE_END__)
  {
    __CORE_ITCM_CODE_START__ = .;
    *(.itcram_hot)
    *(.itcram_hot*)
    /* The x87, in what the second copy of the size-agnostic handlers used to fill
       (OP_AGNOSTIC, cpu_exec.S): a guest frame for every title, and no cache misses for
       the few that compute in floating point. */
    *x86_x87.o(.text .text.*)
    . = ALIGN(4);
    __CORE_ITCM_CODE_END__ = .;
  } >ITCM :itcm

  /* ------------------------------------------------------------------ */
  /* Segment 2: the AdLib synthesiser, in the LCD's LUT8 bonus area.     */
  /* RAM_EMU is guest frames; the bonus area is the video arena, which   */
  /* only EGA/Mode Y titles fill. emu8950's code, tables and state and   */
  /* x86_opl.c go here (~23 KB), so every title gets those frames back.  */
  /* The firmware switches to LUT8 before loading a RAM_UC segment and   */
  /* lcd_get_bonus_pool() returns what is left after it; bonus_layout()  */
  /* in src/main.c is computed from that at runtime.                     */
  /* ------------------------------------------------------------------ */
  .core_ram_uc __RAM_UC_CORE_START__ : AT(__CORE_CODE_END__ + SIZEOF(.core_itcm))
  {
    __CORE_RAM_UC_CODE_START__ = .;
    *emu8950.o(.text*)
    *emu8950.o(.rodata*)
    *x86_opl.o(.text*)
    *x86_opl.o(.rodata*)
    *x86_mouse.o(.text*)
    *x86_mouse.o(.rodata*)
    *x86_nor.o(.text*)
    *x86_nor.o(.rodata*)
    /* The pagefile layer (2026-10-26): cold -- an SD write-back path -- and
       1.5 KB that fits in the page-alignment gap this segment ends with
       anyway, so moving it here costs the arena nothing and paid for the
       [sblaster] .cfg keys in RAM_EMU. */
    *x86_pgfile.o(.text*)
    *x86_pgfile.o(.rodata*)
    /* The .dosset settings (2026-12-14): read at launch, written from the
       menu, never per frame. Code only -- its tables and state would not fit
       the page-alignment gap. Moved when the mode 0 one-shot floor took
       RAM_EMU 24 B over a frame boundary. */
    *x86_settings.o(.text*)
    /* The .cfg parser (2026-11-07): run once per launch, before the guest
       starts. Moved here when `[video] vga_hz` would otherwise have pushed
       RAM_EMU over a frame boundary. */
    /* Cold functions marked X86_UC_TEXT: rare BIOS/DOS paths. */
    *(.text.__uc.*)
    . = ALIGN(4);
    __CORE_RAM_UC_CODE_END__ = .;
  } >RAM_UC :ramuc

  .core_ram_uc_bss (NOLOAD) :
  {
    *(.ram_uc_bss*)
    *(.bss.__uc.*)
    *emu8950.o(.bss* COMMON)
    *x86_opl.o(.bss* COMMON)
    *x86_mouse.o(.bss* COMMON)
    *x86_nor.o(.bss* COMMON)
    *x86_pgfile.o(.bss* COMMON)
    /* End the segment 2 KB short of a page boundary. The bonus pool starts
       here, bonus_layout() puts the 2 KB palette first and the arena on the
       next page, so this makes that page the very next byte: the gap is
       spent HERE (the mouse driver and the NOR snapshot code fill most of it) instead of being lost to the
       arena's round-up. */
    . += (ALIGN(ABSOLUTE(.) + 2048, 4096) - 2048) - ABSOLUTE(.);
    __CORE_RAM_UC_BSS_END__ = .;
  } >RAM_UC :ramucbss

  /* ELEVEN PAGES, NOT TWELVE. The arena's own extent is what is left: 24 pages, the
     13h aperture's 16 and the 8 that 0Dh asks for before it is adopted. With 23,
     Pinball Illusions was refused 0Dh and drew its credits into mode 13h. */
  ASSERT(__CORE_RAM_UC_BSS_END__ <= __RAM_UC_CORE_START__ + 0xB000,
         "Error: RAM_UC takes a page from the video arena: 0Dh would not fit")

  ASSERT(__CORE_RAM_UC_BSS_END__ <= __RAM_UC_CORE_END__,
         "Error: the RAM_UC segment overflows the LUT8 bonus area")

  /* Code-only segment: the interpreter's state lives in DTCM (runtime) and
     RAM_EMU (.bss), never in ITCM. */
  __CORE_ITCM_BSS_END__ = __CORE_ITCM_CODE_END__;

  ASSERT(__CORE_ITCM_CODE_END__ <= __ITCM_CORE_START__ + __ITCM_CORE_LENGTH__,
         "Error: interpreter hot loop overflows the 64K ITCM segment")

  __exidx_start = .;
  __exidx_end = .;

  /DISCARD/ :
  {
    *(.fini_array*)
    *(.preinit_array*)
    *(.ARM.exidx*)
    *(.ARM.extab*)
    *(.comment)
    *(.ARM.attributes)
  }
}
