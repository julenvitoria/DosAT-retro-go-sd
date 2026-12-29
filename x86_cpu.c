/*
 * x86 CPU emulator stub
 * 
 * Copyright (c) 2011-2017 Fabrice Bellard
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL
 * THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
 * THE SOFTWARE.
 */
#include <stdlib.h>
#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include <inttypes.h>
#include <assert.h>

#include "cutils.h"
#include "x86_cpu.h"
#include "x86_modules.h"

// Allocate the CPU state in 0-wait-state DTCM for maximum performance.
//
// Only the bare-metal harness can place this statically. As a retro-go core,
// DTCM is a firmware bump pool (mem_ctl(GW_MEM_DTC, ...)), not a load target,
// so the core allocates at runtime and repoints cpu_state_ptr. The assembly
// reaches both through the pointer, never the symbol.
//
// So the CORE has no static instance at all: the initializer below used to
// keep a 2,316-byte copy alive in RAM_EMU (guest frames) that nothing ever
// touched once dtcm_state_init() repointed cpu_state_ptr.
#if X86_CORE_BUILD
X86CPUState *cpu_state_ptr;
#else
X86CPUState cpu_state_dtcm __attribute__((section(".dtcm_bss.cpu_state_dtcm")));

// What the interpreter actually dereferences. Kept in normal .bss so it is
// writable in every build.
X86CPUState *cpu_state_ptr = &cpu_state_dtcm;
#endif
uint32_t *guest_page_table_ptr;

// The assembly now gets its offsets from generated x86_offsets.inc, so it cannot
// drift. These asserts guard the remaining hand-written copies: the absolute
// offsets that tests/test_opcodes.py, test_game.py and test_benchmark.py poke
// over the debug backend. Change a field before one of these and the Python
// harness reads the wrong word silently -- so fail the build here instead.
_Static_assert(offsetof(X86CPUState, eflags) == 36, "EFLAGS_OFFSET");
_Static_assert(offsetof(X86CPUState, regs) == 0, "REGS_OFFSET");
_Static_assert(offsetof(X86CPUState, regs[4]) == 16, "REG_ESP_OFFSET");
_Static_assert(offsetof(X86CPUState, segs) == 48, "CS seg base");
_Static_assert(offsetof(X86CPUState, cr0) == 120, "CR0 offset");
_Static_assert(offsetof(X86CPUState, pit_counter) == 2184, "pit_counter offset");
_Static_assert(offsetof(X86CPUState, exit_reason) == 2196, "exit_reason offset");
_Static_assert(offsetof(X86CPUState, opcode_table_base) == 2204, "TABLE_BASE_OFFSET");

#if !X86_CORE_BUILD
X86CPUState *x86_cpu_init(PhysMemoryMap *mem_map)
{
    // Return the statically allocated DTCM instance instead of dynamic allocation or KVM
    memset(&cpu_state_dtcm, 0, sizeof(X86CPUState));
    cpu_state_dtcm.sp_wrap = X86_SP_WRAP_16;
    return &cpu_state_dtcm;
}
#endif

void x86_cpu_end(X86CPUState *s)
{
}

extern void x86_cpu_interp_asm(void);

/* Run the guest until the core exits, then leave s->exit_reason for the caller.
 *
 * There is deliberately no INT 21h handler here. The old int21_hle.c was a
 * skeleton (one working case, zero FatFs calls, a guest-memory accessor that
 * returned NULL) compiled by no Makefile target, and its premise -- serve INT
 * 21h on the host -- is superseded: the DOS model runs a real FreeDOS kernel in
 * the guest and high-level-emulates the drivers *below* it, observing INT 21h
 * rather than serving it. See PLAN.md.
 *
 * X86_EXIT_HLE_INT is not yet produced by the core either; the hypercall
 * mechanism (0F 0B imm8) does not exist yet. Callers should expect
 * X86_EXIT_TIMER and X86_EXIT_UNIMPLEMENTED today.
 */
/*
 * SINGLE STEP. What was left of the run when a step began, 0 = none under way.
 * Copy protections (Rob Northen's) decrypt their next instruction in INT 1.
 * Called from cpu_exec.S: `due` 0 after a POPF or IRET with TF in the old or
 * the new flags, 1 when the count of a step ran out. Returns 1 to raise INT 1.
 * The interrupt's entry clears TF, so an INT n that is itself stepped ends the
 * step without a trap, as on the real one. Protected mode never steps.
 */
uint32_t x86_tf_left;

__attribute__((cold, optimize("Os"))) uint32_t x86_tf_step(uint32_t due, uint32_t flags)
{
    uint32_t left = x86_tf_left;

    if (!left) {
        if (!(flags & 0x100u) || ((cpu_state_ptr->cr0 | cpu_state_ptr->v86) & 1u))
            return 0;
        left = cpu_state_ptr->pit_counter;
        x86_tf_left = left < 3u ? 3u : left;
        x86_pit_counter_forced(2);
        return 0;
    }
    if (!due && (flags & 0x100u))
        return 0;                       /* its count runs out next */
    x86_tf_left = 0;
    x86_pit_counter_forced(left - 1u);
    /* A POPF that takes TF away is still stepped itself. */
    return !due || (flags & 0x100u);
}

/*
 * AN OPCODE WE DO NOT HAVE IS #UD, and a program that hooked INT 6 to find out
 * what machine this is gets it, with the IP of that instruction in the frame.
 * Only when it hooked it: otherwise the guest stops and says which opcode.
 * In protected mode the IDT says who takes it. Returns 1 when it was delivered.
 */
__attribute__((cold, optimize("Os"))) int x86_invalid_opcode(X86CPUState *s)
{
    uint8_t b[8], v[4];
    uint32_t op = s->exit_info, n = op > 0xFFu ? 2u : 1u, at = 0;
    uint32_t cs = s->segs[X86_CPU_SEG_CS].base, sp;

    const uint32_t pm = s->cr0 & 1u;
    const uint32_t mask = pm && (s->segs[X86_CPU_SEG_CS].flags & X86_DESC_D_FLAG) ? 0xFFFFFFFFu : 0xFFFFu;

    if (s->v86 & 1u)
        return 0;
    if (!pm) {
        if (x86_guest_copy_out(v, 6u * 4u, 4) != 4)
            return 0;
        if ((v[2] | v[3] << 8) == 0x60 || (v[2] | v[3] << 8) == 0xF000 || !(v[2] | v[3]))
            return 0;                   /* the default (x86_hle.c) */
    }
    if (x86_guest_copy_out(b, cs + ((s->eip - 8u) & mask), 8) != 8)
        return 0;
    if ((op == 0xFEu || op == 0xFFu) && b[6] == op)
        at = 2;                         /* their ModRM may read as one too */
    /* The handler stops right after the opcode or after its ModRM. */
    for (uint32_t past = 0; past < 2u && !at; past++) {
        uint32_t i = 8u - past - n;
        if (b[i + n - 1u] == (uint8_t)op && (n == 1u || b[i] == 0x0Fu))
            at = 8u - i;
    }
    /* LES, LDS, LSS, LFS and LGS of a register have lost theirs on the way out. */
    if (!at && b[7] >= 0xC0u) {
        if (b[6] == 0xC4u || b[6] == 0xC5u)
            at = 2;
        else if (b[5] == 0x0Fu && (b[6] == 0xB2u || b[6] == 0xB4u || b[6] == 0xB5u))
            at = 3;
    }
    if (!at)
        return 0;
    while (at < 8u && (b[8u - at - 1u] == 0x66u || b[8u - at - 1u] == 0x67u ||
                       b[8u - at - 1u] == 0xF0u))
        at++;
    if (pm) {                           /* through the IDT, or nobody takes it */
        const uint32_t was = s->eip;
        s->eip = (was - at) & mask;
        if (!x86_pmode_int_gate(s, 6, 0, 0))
            return 1;
        s->eip = was;
        return 0;
    }
    sp = s->regs[4];
    uint16_t fr[3] = { (uint16_t)(s->eip - at), (uint16_t)s->segs[X86_CPU_SEG_CS].sel,
                       (uint16_t)s->eflags };
    sp = (sp & 0xFFFF0000u) | ((sp - 6u) & 0xFFFFu);
    if (x86_guest_copy_in(s->segs[X86_CPU_SEG_SS].base + (sp & 0xFFFFu), fr, 6) != 6)
        return 0;
    s->regs[4] = sp;
    s->eflags &= ~0x300u;
    s->eip = v[0] | (uint32_t)v[1] << 8;
    s->segs[X86_CPU_SEG_CS].sel = (uint16_t)(v[2] | v[3] << 8);
    s->segs[X86_CPU_SEG_CS].base = (uint32_t)(v[2] | v[3] << 8) << 4;
    return 1;
}

/* ENTER with a nesting level (Pascal's and Modula's nested procedures): EBP is already
   pushed. Copies the level - 1 outer frame pointers, pushes this frame's own, and leaves
   the room for the locals. From cpu_exec_handlers.S; `w` is the operand size in bytes. */
__attribute__((cold, optimize("Os"))) void x86_enter_nested(uint32_t level, uint32_t w, uint32_t room)
{
    X86CPUState *s = cpu_state_ptr;
    const uint32_t ss = s->segs[X86_CPU_SEG_SS].base;
    const uint32_t mask = s->segs[X86_CPU_SEG_SS].flags & X86_DESC_D_FLAG ? 0xFFFFFFFFu : 0xFFFFu;
    const uint32_t frame = s->regs[4];
    uint32_t bp = s->regs[5], sp = frame, v = 0;

    while (--level) {
        bp -= w;
        sp -= w;
        x86_guest_copy_out(&v, ss + (bp & mask), w);
        x86_guest_copy_in(ss + (sp & mask), &v, w);
    }
    sp -= w;
    x86_guest_copy_in(ss + (sp & mask), &frame, w);
    s->regs[4] = (frame & ~mask) | ((sp - room) & mask);
    s->regs[5] = w == 2u ? (s->regs[5] & 0xFFFF0000u) | (frame & 0xFFFFu) : frame;
}

void x86_cpu_interp(X86CPUState *s, int max_cycles1)
{
    s->exit_reason = X86_EXIT_NONE;
    /* max_cycles1 is the caller's execution budget; the core spends it via the
       PIT counter, which is the only exit budget the assembly has. */
    if (max_cycles1 > 0) {
        s->pit_counter = (uint32_t)max_cycles1;
    }
    x86_cpu_interp_asm();
}

void x86_cpu_set_irq(X86CPUState *s, BOOL set)
{
}

void x86_cpu_set_reg(X86CPUState *s, int reg, uint32_t val)
{
    if (reg >= 0 && reg < 8) {
        s->regs[reg] = val;
    } else if (reg == X86_CPU_REG_EIP) {
        s->eip = val;
    } else if (reg == X86_CPU_REG_CR0) {
        s->cr0 = val;
    } else if (reg == X86_CPU_REG_CR2) {
        s->cr2 = val;
    }
}

uint32_t x86_cpu_get_reg(X86CPUState *s, int reg)
{
    if (reg >= 0 && reg < 8) {
        return s->regs[reg];
    } else if (reg == X86_CPU_REG_EIP) {
        return s->eip;
    } else if (reg == X86_CPU_REG_CR0) {
        return s->cr0;
    } else if (reg == X86_CPU_REG_CR2) {
        return s->cr2;
    }
    return 0;
}

void x86_cpu_set_seg(X86CPUState *s, int seg, const X86CPUSeg *sd)
{
    if (seg >= 0 && seg < 6) {
        s->segs[seg] = *sd;
    } else if (seg == X86_CPU_SEG_GDT) {
        // Not yet implemented for GDT in C state properly if it expects different struct
        // Actually we don't have GDT descriptor in X86CPUState, just limit/base usually
    } else if (seg == X86_CPU_SEG_IDT) {
        s->idtr_base = sd->base;
        s->idtr_limit = sd->limit;
    }
}

void x86_cpu_set_get_hard_intno(X86CPUState *s,
                                int (*get_hard_intno)(void *opaque),
                                void *opaque)
{
}

void x86_cpu_set_get_tsc(X86CPUState *s,
                         uint64_t (*get_tsc)(void *opaque),
                         void *opaque)
{
}

typedef uint32_t DeviceReadFunc(void *opaque, uint32_t offset, int size_log2);
typedef void DeviceWriteFunc(void *opaque, uint32_t offset, uint32_t val, int size_log2);

DeviceReadFunc *io_port_read_table[1024] __attribute__((section(".dtcm_bss.io_port_read_table")));
DeviceWriteFunc *io_port_write_table[1024] __attribute__((section(".dtcm_bss.io_port_write_table")));
void *io_port_opaque_table[1024] __attribute__((section(".dtcm_bss.io_port_opaque_table")));

void x86_cpu_sync_port_map(X86CPUState *s, PhysMemoryMap *port_map)
{
    int i;
    for(i = 0; i < 1024; i++) {
        io_port_read_table[i] = NULL;
        io_port_write_table[i] = NULL;
        io_port_opaque_table[i] = NULL;
    }
    for(i = 0; i < port_map->n_phys_mem_range; i++) {
        PhysMemoryRange *pr = &port_map->phys_mem_range[i];
        if (pr->size > 0 && pr->addr < 1024) {
            uint32_t addr = pr->addr;
            uint32_t size = pr->size;
            if (addr + size > 1024) size = 1024 - addr;
            for(uint32_t j = 0; j < size; j++) {
                io_port_read_table[addr + j] = pr->read_func;
                io_port_write_table[addr + j] = pr->write_func;
                io_port_opaque_table[addr + j] = pr->opaque;
            }
        }
    }
}

void x86_cpu_set_port_io(X86CPUState *s, 
                         DeviceReadFunc *port_read, DeviceWriteFunc *port_write,
                         void *opaque)
{
    // The emulator currently uses the dtcm lookup table directly.
    // This function is retained for API compatibility or fallback.
}

int64_t x86_cpu_get_cycles(X86CPUState *s)
{
    return 0;
}

BOOL x86_cpu_get_power_down(X86CPUState *s)
{
    return FALSE;
}

void x86_cpu_flush_tlb_write_range_ram(X86CPUState *s,
                                       uint8_t *ram_ptr, size_t ram_size)
{
}

/* ---------------------------------------------------------------------------
 * Mode records.
 *
 * x86 carries operand size and address size as two INDEPENDENT axes: CS.D sets
 * the defaults and the 66/67 prefixes toggle them per instruction, in either
 * default mode. The interpreter models that with four records, each holding a
 * dispatch table plus the two pointers a handler needs, laid out so that a
 * single EOR on the live table pointer moves between them:
 *
 *   record i  =  base + i*2048,  i = opsize_is_32 + 2*addrsize_is_32
 *   EOR 2048 -> flip operand size      (prefix 66)
 *   EOR 4096 -> flip address size      (prefix 67)
 *
 * The base must be 8 KB aligned or those EORs would carry between records.
 *
 * Tables live here in DTCM rather than in ITCM with the code: they are data,
 * they are read once per instruction on the hottest path, and DTCM has a
 * second port so that read can pair with the page-table walk.
 */
uint8_t *mode_records_ptr;

extern const uint32_t opcode_table_16[256], opcode_table_32[256];
extern const uint32_t opcode_table_0f_16[256], opcode_table_0f_32[256];
extern void decode_modrm_addr16(void), decode_modrm_addr32(void);

void x86_build_mode_records(void *dtcm_block)
{
    uint8_t *base = (uint8_t *)(((uintptr_t)dtcm_block + 8191u) & ~8191u);
    mode_records_ptr = base;

    for (int i = 0; i < 4; i++) {
        int op32   = i & 1;
        int addr32 = (i >> 1) & 1;
        uint32_t *table = (uint32_t *)(base + i * X86_MODE_REC_STRIDE +
                                       X86_MODE_REC_TABLE_OFF);

        const uint32_t *src    = op32 ? opcode_table_32    : opcode_table_16;
        const uint32_t *src_0f = op32 ? opcode_table_0f_32 : opcode_table_0f_16;
        for (int e = 0; e < 256; e++)
            table[e] = src[e];

        /* Header, immediately below the table so handlers reach it with the
           small negative offsets LDR.W allows. */
        table[-1] = (uint32_t)(addr32 ? decode_modrm_addr32
                                      : decode_modrm_addr16) | 1u;
        table[-2] = (uint32_t)src_0f;
    }
}

uint32_t x86_mode_table(int op32, int addr32)
{
    return (uint32_t)(mode_records_ptr
                      + (op32 + 2 * addr32) * X86_MODE_REC_STRIDE
                      + X86_MODE_REC_TABLE_OFF);
}

/* Diagnostic: the last 16 CS loads, oldest-first modulo 16.
 * Each entry is (linear EIP at the moment of the load, new CS selector), which
 * names whatever transferred control -- far jump, far call, RETF or interrupt,
 * since all of them install CS through the same path. */
uint32_t x86_cs_log[64];   /* 16 entries of 4 words */
uint32_t x86_cs_log_idx;
#if X86_CS_LOG
/* [0] linear EIP of the last divide error, [1] how many. */
uint32_t x86_div_error_eip[2];
#endif

/* Diagnostic: the last 16 interrupt VECTORS dispatched through the real-mode
 * IVT, paired one-for-one with the CS loads x86_cs_log records for them.
 * x86_cs_log names an interrupt only as "LR was HANDLE_INTERRUPT_16" -- it
 * cannot say WHICH one, and a guest that derails after installing a handler is
 * exactly the case where that is the whole question. Each entry is
 * (vector << 16) | new CS selector, so a vector whose IVT slot has been
 * clobbered reads as its own diagnosis. */
uint32_t x86_int_vec_log[16];
uint32_t x86_int_vec_log_idx;

/* Diagnostic: what the last IRET popped, and the SP it popped from.
 * [0]=IP [1]=CS [2]=FLAGS [3]=SP before the pops. */
uint32_t x86_iret_log[4];

/* Diagnostic sampler backing store; written only when the interpreter is built
   with X86_TRACE_EIP (see x86_trace.inc). 256 bytes, always present so the
   symbol exists for probe.py whether or not the sampler is compiled in. */
uint32_t x86_eip_log[64];
uint32_t x86_eip_log_idx;

/* First-odd-SP trap (X86_TRACE_ODDSP). A 16-bit DOS guest's SP is even for its
   whole life -- every PUSH/POP/CALL/RET/INT moves it by two -- so SP going ODD
   is a handler bug caught at the instant it happens, and catching an EVENT is
   the only way to name it: sampling cannot, because the run is not
   bit-reproducible and the culprit is one instruction in millions.
   X86_TRACE_ODDREG picks which register is watched (REG_ESP by default; point
   it at REG_EBP and the same trap names whatever made BP odd, which is the next
   question every time the answer is a `MOV SP,BP` epilogue).
   The EIP ring FREEZES on the catch rather than snapshotting into a second
   buffer: the sixteen instructions that led up to the event are the whole
   answer, and a ring that keeps running past the event overwrites them with
   whatever the guest did while dying.
     [0] caught flag  [1] instruction count at the catch  [2] EIP now
     [3] watched reg  [4] SS base  [5] ESP  [6] EBP
     [7] ring write index at the catch    [72] instruction count now
     [8..71] the frozen ring, oldest at (idx & 63)
     [73] CS base   [74..81] eight guest stack words from SS:(SP-8)
   The stack words are captured AT THE CATCH and not read afterwards on purpose:
   between a wild transfer and the halt the guest runs a few hundred thousand
   more instructions and writes straight over the frame that explains it.  */
/* x87 ESCAPE opcodes (D8-DF) ignored, because no coprocessor is fitted. See
   .op_esc_x87 in cpu_exec_handlers.S: a handful means a C runtime's detection
   ran; millions means a title is computing in floating point and getting
   nothing, which no picture would tell you. */
volatile uint32_t x86_x87_escapes = 0;
volatile uint32_t x86_need;             /* X86_NEED_*, x86_cpu.h */

/* The interpreter's one way into the x87 (.op_esc_x87). When `[cpu] fpu =
   false` has handed x86_x87.o's code to the guest (x86_modules.h), the escape
   steps over, exactly as before the x87 was built: a 386 with no 387, which is
   what the BIOS equipment word reports. Counted like any escape not executed. */
__attribute__((section(".itcram_hot.x87_gate")))
int x86_x87_gate(X86CPUState *cpu, uint32_t op, uint32_t modrm, void *mem)
{
    if (!x86_mod_fpu) {
        x86_x87_escapes++;
        return 0;
    }
    return x86_x87_exec(cpu, op, modrm, mem);
}

uint32_t x86_oddsp_log[82];
#ifdef X86_DIAG_EVR
uint32_t x86_evr[128]; uint32_t x86_evr_idx, x86_evr_frozen;
#endif
#ifdef X86_DIAG_WILD
uint32_t x86_diag_wild[3];   /* first linear >= 16 MB from a ModRM, its EIP, count */
#endif

/*
 * DIV/IDIV r/m32 with a dividend that does not fit in 32 bits (EDX:EAX).
 * Called from cpu_exec_handlers.S only when EDX is not the zero/sign
 * extension of EAX; the common case stays a single UDIV/SDIV. Returns 1 for
 * #DE: a zero divisor is caught before the call, so that means a quotient
 * outside 32 bits (unsigned) or outside int32 (signed), as on the 386.
 */
int x86_div64(uint32_t lo, uint32_t hi, uint32_t d, uint32_t sgn)
{
    if (!sgn) {
        uint64_t n = ((uint64_t)hi << 32) | lo;
        uint64_t q = n / d;
        if (q > 0xFFFFFFFFull)
            return 1;
        cpu_state_ptr->regs[0] = (uint32_t)q;
        cpu_state_ptr->regs[2] = (uint32_t)(n - q * d);
        return 0;
    }
    int64_t n = (int64_t)(((uint64_t)hi << 32) | lo);
    int64_t dv = (int32_t)d;
    if (n == INT64_MIN && dv == -1)
        return 1;
    int64_t q = n / dv;
    if (q > INT32_MAX || q < INT32_MIN)
        return 1;
    cpu_state_ptr->regs[0] = (uint32_t)(int32_t)q;
    cpu_state_ptr->regs[2] = (uint32_t)(int32_t)(n - q * dv);
    return 0;
}

/*
 * #DE IS A FAULT: the frame carries the EIP of the DIV/IDIV itself, not of the
 * instruction after it. (The 8086 pushed the next one; every CPU since the 286
 * pushes the faulting one, and DOSBox does the same.)
 *
 * Nothing records where an instruction started -- that would be a store per
 * instruction -- so on this COLD path the start is recovered by decoding
 * forward from each candidate start and keeping the one that is an F6/F7 /6
 * or /7 ending exactly at `r10` (the linear EIP past ModRM and displacement).
 * Bytes before the opcode that merely LOOK like prefixes are told apart by two
 * facts the handler knows for certain: its operand-size pass (so whether a 66
 * is there) and whether a segment override is live.
 *
 * Measured, owner's console 2026-12-05: Dark Forces' renderer divides by a
 * zero wall length now and then (`idiv ecx` at code+0x4594D) and its own
 * divide handler steps over the instruction it is handed. Handed the NEXT one
 * (`mov ecx,[esp+0xc4]`) it stepped into the middle of it, executed
 * `add [eax],al` with EAX = B75C0000 and the guest died of MEM_FAULT -- the
 * "Dark Forces freezes now and then" that had no explanation.
 *
 * Returns r10 unchanged when no candidate decodes (the old behaviour).
 */
uint32_t x86_div_fault_eip(uint32_t r10, uint32_t op16, uint32_t seg_ovr)
{
    uint8_t b[16];
    const uint32_t bound = op16 & 2u;   /* 62 /r, which faults the same way */
    op16 &= 1u;
    uint32_t cs16 = !(cpu_state_ptr->segs[X86_CPU_SEG_CS].flags & X86_DESC_D_FLAG);
    uint32_t has66 = (op16 != 0) != cs16;

    uint32_t have = r10 < 16u ? r10 : 16u;

    if (x86_guest_copy_out(b + 16u - have, r10 - have, have) != have)
        return r10;
    for (uint32_t strict = 2; strict-- > 0; ) {
        uint32_t best = 0;
        for (uint32_t len = 2; len <= 12 && len <= have; len++) {
            if (best && len > best + 1u)
                break;
            uint32_t i = 16u - len, n66 = 0, n67 = 0, nseg = 0;
            for (; i < 14u; i++) {
                uint8_t c = b[i];
                if (c == 0x66) n66++;
                else if (c == 0x67) n67++;
                else if (c == 0x26 || c == 0x2E || c == 0x36 || c == 0x3E ||
                         c == 0x64 || c == 0x65) nseg++;
                else if (c != 0xF0 && c != 0xF2 && c != 0xF3) break;
            }
            if (i > 14u || (bound ? b[i] != 0x62 : b[i] != 0xF6 && b[i] != 0xF7))
                continue;
            uint32_t bytes = b[i] == 0xF6;       /* no operand size to agree on */
            uint32_t m = b[i + 1], mod = m >> 6, rm = m & 7u;
            if (!bound && ((m >> 3) & 7u) < 6u)
                continue;
            i += 2;
            if (mod != 3u) {
                if (cs16 != (n67 & 1u)) {              /* 16-bit addressing */
                    i += (mod == 1u) ? 1u : (mod == 2u || rm == 6u) ? 2u : 0u;
                } else {
                    uint32_t base = rm;
                    if (rm == 4u) {
                        if (i >= 16u) continue;
                        base = b[i++] & 7u;
                    }
                    i += (mod == 1u) ? 1u : (mod == 2u || base == 5u) ? 4u : 0u;
                }
            }
            if (i != 16u || (!bytes && (n66 != 0) != has66))
                continue;
            if (strict && (nseg != 0) != (seg_ovr != 0))
                continue;
            /* A 67h just before this one is its own when it reads as well with it:
               [EBX] and [BP+DI] are the same byte. */
            best = len;
            if (n67 || len >= have || b[15u - len] != 0x67)
                break;
        }
        if (best)
            return r10 - best;
    }
    return r10;
}
