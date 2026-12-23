/*
 * bench_glue.S -- the way in and out of the translator on the bench. bench.py
 * talks to the ARM side through bench_ctl only (bench_main.c), so a run costs
 * no register access from Python: it starts Unicorn at bench_call or
 * bench_enter and stops it at bench_stop.
 */
#include "x86_offsets.inc"
    .syntax unified
    .cpu cortex-m7
    .thumb

    .equ CTL_KIND, 0            @ see struct bench_ctl
    .equ CTL_SP,   4
    .equ CTL_R8,   8
    .equ CTL_R9,   12
    .equ CTL_FN,   16
    .equ CTL_ARG,  20
    .equ CTL_RET,  36

    .section .text.bench_glue, "ax", %progbits
    .global bench_call
    .thumb_func
bench_call:                     @ ctl.ret = ctl.fn(ctl.arg[0..3])
    ldr  sp, =bench_stack_top
    ldr  r4, =bench_ctl
    ldr  r5, [r4, #CTL_FN]
    ldrd r0, r1, [r4, #CTL_ARG]
    ldrd r2, r3, [r4, #CTL_ARG + 8]
    blx  r5
    str  r0, [r4, #CTL_RET]
    movs r0, #0
    b    bench_out

    .global bench_enter
    .thumb_func
bench_enter:                    @ into translated code at host address ctl.fn
    ldr  sp, =bench_stack_top
    ldr  r4, =bench_ctl
    ldr  r1, [r4, #CTL_FN]
    ldr  r8, =bench_cpu
    ldr  r9, =bench_fold
    ldr  r11, [r8, #CPU_EFLAGS]
    ldr  r0, =0xDEAD0000        @ nothing else is promised to it
    add  r2, r0, #2
    add  r3, r0, #3
    add  r5, r0, #5
    add  r6, r0, #6
    add  r7, r0, #7
    add  r10, r0, #10
    add  r12, r0, #12
    mov  lr, r0
    mov  r4, r0
    b    x86_jit_enter

    .global bench_wrap
    .thumb_func
bench_wrap:                     @ as the interpreter's dispatch reaches x86_jit_wrap: ctl.arg = opcode, R10, R2
    ldr  sp, =bench_stack_top
    ldr  r4, =bench_ctl
    ldr  r8, =bench_cpu
    ldr  r9, =bench_fold
    ldr  r11, [r8, #CPU_EFLAGS]
    ldrd r0, r10, [r4, #CTL_ARG]
    ldr  r2, [r4, #CTL_ARG + 8]
    mov  r6, r8                 @ no segment override
    ldr  r5, =0xDEAD0000        @ nothing else is promised to it
    add  r1, r5, #1
    add  r3, r5, #3
    add  r7, r5, #7
    add  r12, r5, #12
    mov  lr, r5
    mov  r4, r5
    b    x86_jit_wrap
    .weak x86_jit_wrap          @ the toy translator has none

    .global x86_interp_new_eip
    .thumb_func
x86_interp_new_eip:             @ R10 = linear EIP, R11 = EFLAGS less PF
    movs r0, #1
    b    1f
    .global bench_interp
    .thumb_func
bench_interp:                   @ the interpreter's own handler: R10 is a host pointer here
    movs r0, #3
    b    1f
    .global x86_interp_mem_fault
    .thumb_func
x86_interp_mem_fault:
    movs r0, #2
1:  ldr  r4, =bench_cpu         @ not through R8: R8 is one of the things checked
    str  r10, [r4, #CPU_EIP]
    str  r11, [r4, #CPU_EFLAGS]
bench_out:
    ldr  r4, =bench_ctl
    str  r0, [r4, #CTL_KIND]
    mov  r1, sp
    str  r1, [r4, #CTL_SP]
    str  r8, [r4, #CTL_R8]
    str  r9, [r4, #CTL_R9]
    .global bench_stop
    .thumb_func
bench_stop:
    b    bench_stop
    .ltorg
