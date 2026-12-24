/*
 * x86_jit_glue.S -- the ways in and out of translated code (x86_jit.h).
 *
 * In RAM_EMU next to the code cache, so that a block reaches every one of these
 * with a BL. Inside a block: r3-r7, r10-r12 are the guest's registers, r8 the
 * CPU state, r9 the fold table, r0-r2 and lr scratch.
 */
    .syntax unified
    .cpu cortex-m7
    .thumb
#include "x86_offsets.inc"
#include "x86_jit.h"

#if X86_JIT

    .macro GSAVE
    STMIA.W R8, {R3-R7, R10-R12}
    .endm
    .macro GLOAD
    LDMIA.W R8, {R3-R7, R10-R12}
    .endm
    .macro FN name
    .global \name
    .type \name, %function
    .thumb_func
\name:
    .endm

    .section .text.x86_jit_glue, "ax", %progbits
    .align 2

/* ---------------------------------------------------------------- *
 * IN. R1 = host entry; R8, R9 and R11 as in the interpreter.
 * ---------------------------------------------------------------- */
FN x86_jit_enter
    STR.W R11, [R8, #CPU_EFLAGS]
    MOVS  R0, #0
    STR.W R0, [R8, #CPU_JIT_FS]
    GLOAD
    BX    R1

/* The dispatch table's entry for a short jump, CALL, RET or JMP while the
   translator is on. R0 = opcode, R10 = host pointer past it, R2 = the mode
   record, R6 = R8 when no segment override came first. */
FN x86_jit_wrap
    LDR.W R3, [R8, #CPU_CODE_K]
    SUB.W R3, R10, R3
    SUBS  R3, R3, #1                @ the linear address of this instruction
    EOR.W R4, R3, R3, LSR #7
    UBFX  R4, R4, #0, #7
    ADD.W R4, R8, R4, LSL #3
    LDR.W R5, [R4, #CPU_JIT_TAB]
    CMP   R5, R3
    BNE.N 2f
    LDR.W R1, [R4, #(CPU_JIT_TAB + 4)]
1:  /* A translation. It assumes the flat model: every base zero, big stack. */
    LDR.W R4, [R8, #SEG_CS_BASE]
    LDR.W R5, [R8, #SEG_DS_BASE]
    ORRS  R4, R5
    LDR.W R5, [R8, #SEG_ES_BASE]
    ORRS  R4, R5
    LDR.W R5, [R8, #SEG_SS_BASE]
    ORRS  R4, R5
    LDR.W R5, [R8, #CPU_SP_WRAP]
    ORRS  R4, R5
    LDR.W R5, [R8, #REG_ESP]        @ and ESP a multiple of 4 (x86_jit.c, THE
    LSLS  R5, R5, #30               @ STACK)
    ORRS  R4, R5
    EOR.W R5, R6, R8                @ a prefix came first: not our start
    ORRS  R4, R5
    BNE.N 3f
    LDR.W R4, [R8, #CPU_JIT_DIRTY]
    CBNZ  R4, 4f
    LDR.W R4, [R8, #CPU_PIT_COUNTER] @ the dispatch has paid for this one and
    ADDS  R4, R4, #1                 @ the block is about to pay again; near
    CMP   R4, #32                    @ the end of the slice it could not, and
    BLO.N 3f                         @ would hand the same jump back for ever
    STR.W R4, [R8, #CPU_PIT_COUNTER]
    B.N   x86_jit_enter

2:  /* Not in the table. Translated all the same (128 entries hold ~600 blocks)?
       find() of x86_jit.c; R12 = where the table wants it. */
    MOV   R12, R4
    LDR   R5, =jit_find
    EOR.W R1, R3, R3, LSR #10
    UBFX  R1, R1, #0, #10
    LDRH.W R1, [R5, R1, LSL #1]     @ head[]: a block's number
    ADD.W R5, R5, #(2 * X86_JIT_NHEAD)
6:  MOVW  R4, #0xFFFF
    CMP   R1, R4
    BEQ.N 7f
    ADD.W R1, R1, R1, LSL #1
    ADD.W R1, R5, R1, LSL #2        @ blk[]: {eip | len << 24, code, next, sum}
    LDR.W R4, [R1]
    BIC.W R4, R4, #0xFF000000
    CMP   R4, R3
    ITT   NE
    LDRHNE R1, [R1, #6]
    BNE.N 6b
    LDRH  R4, [R1, #4]
    LDR   R5, =jit_code
    LDR   R5, [R5]
    ADD.W R1, R5, R4, LSL #1
    ADDS  R1, R1, #1                @ Thumb
    STRD  R3, R1, [R12, #CPU_JIT_TAB]
    B.N   1b
7:  /* No: count it, and ask C once it is hot. */
    LDR   R5, =x86_jit_hot
    LDR   R5, [R5]
    EOR.W R1, R3, R3, LSR #10
    UBFX  R1, R1, #0, #X86_JIT_HOT_BITS
    LDRB  R4, [R5, R1]
    CMP   R4, #(X86_JIT_HOT_WRAP - 1)
    BHS.N 5f
    ADDS  R4, R4, #1
    STRB  R4, [R5, R1]
3:  LDR   R5, =opcode_table_32      @ the interpreter's own handler
    LDR.W PC, [R5, R0, LSL #2]

4:  /* Somebody wrote next to translated code: settle that first. */
    PUSH  {R0, R2}
    BL    x86_jit_settle
    POP   {R0, R2}
    B.N   x86_jit_wrap              @ from the start: R3-R5 and R12 are gone
5:  CMP   R4, #255                  @ C has tried and could not
    BEQ.N 3b
    PUSH  {R0, R2, R3, R4}
    MOV   R0, R3
    BL    x86_jit_wanted            @ host entry or 0
    MOV   R1, R0
    POP   {R0, R2, R3, R4}
    CMP   R1, #0
    BEQ.N 3b
    B.N   1b

/* ---------------------------------------------------------------- *
 * OUT. Each is reached by a BL; what follows it says where to.
 * ---------------------------------------------------------------- */
/* A block's prologue, BLLS: the budget does not cover the block. The word
   below the entry is the block's guest address; LR = entry + 12. */
FN x86_jit_budget
    GSAVE
    LDR.W R10, [LR, #-17]
    B.N   jit_leave

/* `.word eip`: the interpreter goes on at eip (an instruction the translator
   does not take). */
FN x86_jit_stop
    GSAVE
    LDR.W R10, [LR, #-1]
jit_leave:                          @ R10 = linear EIP, registers stored
    LDR.W R0, [R8, #CPU_JIT_FS]
    CBZ   R0, 1f
    BL    x86_jit_mat
1:  LDR.W R11, [R8, #CPU_EFLAGS]
    LDR   PC, =x86_interp_new_eip

/* `.word eip`: on to the translation of eip. C patches the BL into a jump to
   it when there is one. */
FN x86_jit_link
    GSAVE
    SUB.W R0, LR, #5                @ the stub itself
    LDR.W R4, [LR, #-1]             @ now: C may empty the cache, make a loop where the
    BL    x86_jit_link_c            @ stub was, and have no room for it in this slice
    CBZ   R0, 1f
    MOV   R1, R0
    GLOAD
    BX    R1
1:  MOV   R10, R4
    B.N   jit_leave

/* An indirect jump (RET, JMP/CALL r/m): the target is in R2. */
FN x86_jit_ret
    EOR.W R0, R2, R2, LSR #7
    UBFX  R0, R0, #0, #7
    ADD.W R0, R8, R0, LSL #3
    LDRD  R1, R0, [R0, #CPU_JIT_TAB]
    CMP   R1, R2
    IT    EQ
    BXEQ  R0
FN x86_jit_ret_miss                 @ (what is above is copied: ways_out(), 24 B)
    GSAVE
    MOV   R4, R2
    MOV   R0, R2
    BL    x86_jit_indirect_c
    CBZ   R0, 1f
    MOV   R1, R0
    GLOAD
    BX    R1
1:  MOV   R10, R4
    B.N   jit_leave

/* ---------------------------------------------------------------- *
 * THE SLOW ACCESS. LR points at the load or store that must not run: C decodes
 * it, does it, and the block goes on behind it. Every register and NZCV come
 * back as they were, but for the load's own destination.
 * ---------------------------------------------------------------- */
FN x86_jit_mem
    MOV.W R1, #1                    @ C may patch the site's BL
    B.N   1f
FN x86_jit_memf
    MOV.W R1, #0
1:  STR.W R0, [R8, #CPU_JIT_T0]
    STR.W R2, [R8, #(CPU_JIT_T0 + 4)]
    MRS   R2, APSR
    GSAVE
    MOV   R4, R2
    MOV   R5, LR
    SUBS  R0, R5, #1
    BL    x86_jit_mem_c             @ bytes to step over, 0 = no such memory
    CBZ   R0, 3f
    ADD.W LR, R5, R0
    MSR   APSR_nzcvq, R4
    LDR.W R0, [R8, #CPU_JIT_T0]
    LDR.W R2, [R8, #(CPU_JIT_T0 + 4)]
    GLOAD
    BX    LR
3:  LDR.W R11, [R8, #CPU_EFLAGS]
    MOVS  R0, #0
    STR.W R0, [R8, #CPU_CODE_K]
    LDR.W R10, [R8, #CPU_JIT_TGT]   @ the block it happened in, for the report
    LDR   PC, =x86_interp_mem_fault

/* ---------------------------------------------------------------- *
 * Pending flags -> cpu->eflags. R0 = cpu->jit_fs: NZCV as the host left it,
 * and what kind of instruction left it in the low three bits (JF_* below and
 * in x86_jit.c). Uses R0-R2 only.
 * ---------------------------------------------------------------- */
FN x86_jit_mat
    LDR.W R1, [R8, #CPU_EFLAGS]
    CMP.W R0, #0
    BEQ.N 9f
    AND.W R2, R0, #7
    CMP   R2, #6
    BEQ.N 6f
    LSR.W R2, R0, #30               @ N:Z -> SF:ZF, every kind but MUL
    BFI   R1, R2, #6, #2
    AND.W R2, R0, #7
    CMP   R2, #3
    BEQ.N 3f
    BHI.N 4f
    CMP   R2, #1                    @ 1 SUB: C is "no borrow"
    IT    EQ
    EOREQ R0, R0, #0x20000000
    UBFX  R2, R0, #29, #1           @ 1 SUB, 2 ADD: CF and OF
    BFI   R1, R2, #0, #1
2:  UBFX  R2, R0, #28, #1
    BFI   R1, R2, #11, #1
    B.N   8f
3:  BFC   R1, #0, #1                @ 3 LOGIC: both clear
    BFC   R1, #11, #1
    B.N   8f
4:  CMP   R2, #4                    @ 4 INC/DEC: OF only
    BEQ.N 2b
    UBFX  R2, R0, #29, #1           @ 5 SHIFT: CF only
    BFI   R1, R2, #0, #1
    B.N   8f
6:  MVN.W R2, R0                    @ 6 MUL: CF = OF = "did not fit" = NE
    UBFX  R2, R2, #30, #1
    BFI   R1, R2, #0, #1
    BFI   R1, R2, #11, #1
8:  STR.W R1, [R8, #CPU_EFLAGS]
    MOVS  R0, #0
    STR.W R0, [R8, #CPU_JIT_FS]
9:  BX    LR

/* ---------------------------------------------------------------- *
 * DIV/IDIV r/m32 with a dividend that needs its high half. R2 = divisor,
 * R1 = 1 for IDIV. NE on return: a divide error, the interpreter's business.
 * ---------------------------------------------------------------- */
FN x86_jit_div
    GSAVE
    MOV   R4, LR
    MOV   R0, R2
    BL    x86_jit_div_c
    MOV   LR, R4
    GLOAD
    CMP   R0, #0
    BX    LR

/* ---------------------------------------------------------------- *
 * IN/OUT, always the last instruction of its block: pit_counter is then exact,
 * which the timer accounting of the ports needs. Behind the BL: `.word eip`
 * and `.word what` (x86_jit.c, J_IN/J_OUT). R0 = 0 from C: it wants the
 * interpreter (a privilege fault).
 * ---------------------------------------------------------------- */
FN x86_jit_port
    GSAVE
    MOV   R4, LR
    SUBS  R0, R4, #1
    BL    x86_jit_port_c
    CBZ   R0, 1f
    ADD.W R1, R4, #8
    GLOAD
    BX    R1
1:  LDR.W R10, [R4, #-1]
    LDR.W R0, [R8, #CPU_PIT_COUNTER]
    ADDS  R0, R0, #1
    STR.W R0, [R8, #CPU_PIT_COUNTER]
    B.N   jit_leave

/* ---------------------------------------------------------------- *
 * REP MOVS/STOS: `.word eip`, `.word what`. C runs as many elements as the
 * budget has instructions for. R0 = 0: not finished (or not for C): the
 * interpreter goes on with it at eip, exactly as after an interrupt.
 * ---------------------------------------------------------------- */
FN x86_jit_rep
    GSAVE
    MOV   R4, LR
    SUBS  R0, R4, #1
    BL    x86_jit_rep_c
    CBZ   R0, 1f
    ADD.W R1, R4, #8
    GLOAD
    BX    R1
1:  LDR.W R10, [R4, #-1]
    B.N   jit_leave

    .ltorg
    .align 2
#endif
