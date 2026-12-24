/* The translator bench: code, data and the code cache in "AXI", the CPU state,
   the fold table and the stack in "DTCM", as on the console. bench.py maps the
   guest's frames after BENCH_FRAMES. Nothing at address 0: a NULL faults. */
MEMORY
{
    DTCM (rwx) : ORIGIN = 0x20000000, LENGTH = 128K
    AXI  (rwx) : ORIGIN = 0x24000000, LENGTH = 1M
}
ENTRY(bench_enter)
SECTIONS
{
    .text : { *(.text .text.* .itcram_hot .itcram_hot.*) *(.rodata .rodata.*) *(.glue_7 .glue_7t .ARM.exidx* .ARM.extab*) . = ALIGN(8); bench_text_end = .; } > AXI
    .data : { *(.data .data.*) . = ALIGN(8); } > AXI
    .bss (NOLOAD) : { *(.bss .bss.* COMMON) . = ALIGN(8); end = .; } > AXI
    .dtcm (NOLOAD) : { *(.dtcm_records) *(.dtcm .dtcm.*) *(.dtcram_bss .dtcram_bss.*) . = ALIGN(8); bench_dtcm_end = .; } > DTCM
    bench_stack_top = ORIGIN(DTCM) + LENGTH(DTCM);
    /DISCARD/ : { *(.comment .note* .debug* .ARM.attributes) }
}
