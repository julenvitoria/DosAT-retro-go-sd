/*
 * PROTECTED MODE: the descriptor walk.
 *
 * ===========================================================================
 * WHAT THIS COSTS REAL MODE: NOTHING. Read this before changing anything.
 * ===========================================================================
 *
 * 29.4% of wall is ordinary opcodes at ~57 cyc/insn (STATUS.md). Segment loads
 * and memory accesses live in that path, so the one thing this file must not
 * do is put a protected-mode test anywhere a real-mode guest will execute it.
 *
 * It does not, and the reason is structural rather than careful:
 *
 *   - Every segment register load in the interpreter -- MOV Sreg,Ev; POP Sreg;
 *     LES/LDS; far JMP/CALL/RETF/IRET; interrupt dispatch -- funnels through
 *     ONE routine, L(SET_SREG) in cpu_exec_handlers.S. It already opened with
 *     `LDR CR0 / TST #1 / BNE` in order to trap out of protected mode loudly.
 *     This work redirects that branch. The real-mode instruction sequence is
 *     BYTE FOR BYTE what it was.
 *
 *   - Nothing here is reached from a memory ACCESS. The descriptor is decoded
 *     once, on load, into the segs[] cache the interpreter already reads for
 *     its base. That is tiny386's shape too (references/tiny386/i386.c:1076,
 *     `set_seg`), and it is what makes protected mode nearly free: R6 carries
 *     a POINTER to the active descriptor, so base, limit and rights are one
 *     load away from any site that ever wants them.
 *
 * THE PART THAT IS DELIBERATELY NOT HERE, and how it stays free when it comes:
 * per-access SEGMENT LIMIT enforcement. A limit test on the access path would
 * be exactly the tax this design exists to avoid. The route is the MODE RECORD
 * (x86_cpu.c, x86_build_mode_records): the record already selects the ModRM
 * decoder by address size, at zero cost, through one EOR on R2. Protected mode
 * is another bit on the same selector -- a fifth and sixth record whose
 * REC_MODRM_FN points at a limit-checking decoder, with real mode dispatching
 * to the decoders it uses today and never executing the check. That doubles
 * the record block and needs a second DECODE_MODRM in ITCM (14 KB free), so it
 * is its own step. x86_pmode_limit_ok() below is that check written out, so
 * the semantics are settled and tested before the plumbing lands.
 *
 * ===========================================================================
 * WHERE THE SEMANTICS COME FROM
 * ===========================================================================
 *
 * TWO references, for two different things, and they do not agree.
 *
 * `references/tiny386/i386.c` is the SHAPE: set_seg() at :1076 is 55 lines
 * with a real-mode fast path on `cr0 & 1`, the granularity shift at :1115, the
 * D/B bit driving code16 and sp_mask at :1122 and :1125, and CPL taken from
 * the CS selector's RPL at :1121. All of that is right and all of it is copied.
 *
 * It is NOT the rules. Its own comment at :1097 reads
 *
 *     // TODO: various permission checks
 *
 * and the single type check it does have, at :1103, is annotated
 * "to avoid win95 BSOD..." -- a workaround, not semantics. There is no
 * DPL/RPL/CPL validation on a data segment load anywhere in that function.
 * Lifting its structure without noticing that yields checks that can never
 * fire, which is worse than no checks: a test suite goes green over them.
 *
 * `references/dosbox-x` is the RULES -- CPU_SetSegGeneral() at
 * src/cpu/cpu.cpp:2976-3076 and the descriptor classes at include/cpu.h:284
 * (S_Descriptor), :389 (Descriptor), :470 (DescriptorTable). It has been
 * beaten against thousands of real DOS programs -- several of its checks carry
 * the name of the title that forced them ("Earth Siege 1" at cpu.cpp:3014,
 * "extreme pinball" at :3053, "gabriel knight" at :3060), which is a better
 * provenance than any of these rules could have from memory. Where the two
 * disagree, DOSBox-X wins and the comment says so. Individual rules are cited
 * at their check below.
 *
 * NOTHING HERE IS SIZED AGAINST A PARTICULAR TITLE. No guest in this tree
 * executes a protected-mode instruction today; this is the foundation every
 * protected-mode path needs (DPMI first among them), and it is deliberately
 * narrow -- the walk and the loads, with every check tested. Far transfers,
 * call gates, IRET across privilege and paging are NOT here and each needs its
 * own step and its own proof. (2026-12-11: interrupt entry into an inner
 * ring and IRET to an outer one ARE now here -- Borland's DPMI16BI runs its
 * client at ring 3. Call gates and RETF across rings are still not.)
 *
 * THREE PLACES WE ARE DELIBERATELY STRICTER THAN DOSBox-X, each because
 * DOSBox-X is loose there rather than because it disagrees:
 *   - the descriptor-table bound (see read_desc)
 *   - a null selector's effect on the cached limit (see the null block)
 *   - expand-down (see x86_pmode_limit_ok)
 *
 * The bit LAYOUT is ours and matches neither: see the X86_DESC_* block in
 * x86_cpu.h for why the shift is forced by a flag that already shipped.
 */
#include <stdint.h>
#include <string.h>
#include "cutils.h"
#include "x86_cpu.h"

volatile uint32_t x86_pmode_loads;
volatile uint32_t x86_pmode_faults;

/* ---- NEGATIVE CONTROLS ---------------------------------------------------
 *
 * A check that still passes its test with the check removed is not a check,
 * and this file is nothing but checks. X86_PMODE_NEGCTL=n compiles check n
 * OUT, so tests/test_pmode.py can be shown FAILING on each one in turn --
 * scripts/run_pmode_controls.py drives that, the way
 * scripts/run_planar_controls.py already does for the planar write classes.
 *
 * 0 (the default and the only shipping value) disables nothing.
 *
 *   1  the descriptor-table bound in read_desc
 *   2  null selector into SS
 *   3  S=0 (system descriptor) into a segment register
 *   4  the SS privilege rule (RPL == DPL == CPL)
 *   5  the SS writable-data type rule
 *   6  the DS/ES/FS/GS DPL >= max(CPL,RPL) rule
 *   7  the present bit
 *   8  the limit granularity (G) shift
 *   9  CS must be a code segment
 *  10  LLDT's descriptor type check
 *
 * The protected-mode INTERRUPT path adds five more. They are numbered on from
 * the walk's rather than renumbered into it, so an arm's number keeps meaning
 * the same check across commits and a failure quoted in a log stays readable.
 *
 *  11  the IDT table bound in read_gate
 *  12  the gate TYPE rule (S=0, and one of the four int/trap gates)
 *  13  the gate's present bit
 *  14  a software interrupt may not reach a gate with DPL < CPL
 *  15  the frame WIDTH comes from the gate's type, not the operand size
 *  16  IRET's CS DPL/RPL rule (== for non-conforming, <= for conforming)
 *
 * The DESCRIPTOR-INSPECTION instructions (LAR, LSL, VERR, VERW, LTR) add six
 * more, on the same numbering discipline.
 *
 *  17  LTR's type rule: an AVAILABLE TSS only, never a busy one or anything
 *      else
 *  18  LAR/LSL/VERR/VERW's privilege rule (DPL >= max(CPL,RPL))
 *  19  LAR's excluded types -- an interrupt or trap gate is NOT accessible
 *  20  LSL's excluded types -- a CALL GATE is accessible to LAR and not to LSL
 *  21  VERR's readability rule
 *  22  VERW's writability rule
 */
#ifndef X86_PMODE_NEGCTL
#define X86_PMODE_NEGCTL 0
#endif
#define NEGCTL(n) (X86_PMODE_NEGCTL == (n))

/* Vectors. X86_EXIT_GPF already names 13; the other two have no exit code
   because they are not exits -- they are recorded in cpu->pmode_excp. */
#define EX_NP 11
#define EX_SS 12
#define EX_GP 13

/* What runs once in a while: out of RAM_EMU, and as small as it goes. */
#define PM_COLD(name) X86_UC_TEXT(name) __attribute__((cold, optimize("Os")))

/* The error code for a SELECTOR fault is the selector with RPL cleared --
 * index and TI preserved. Uniform across both references: tiny386 uses
 * `sel & ~0x3` at i386.c:1065, :1105, :1109 and everywhere else, and DOSBox-X
 * forms the same value. The EXT bit is not set: neither reference sets it for
 * a fault outside interrupt delivery, and we have no delivery path yet.
 */
#define SEL_ERR(sel) ((sel) & 0xFFFCu)

/* A selector is NULL when index and TI are both zero -- i.e. RPL is masked out
 * first, so 0x0003 is null. tiny386 tests exactly this (`sel & ~0x3`,
 * i386.c:1100) and so does DOSBox-X. */
#define SEL_IS_NULL(sel) (((sel) & 0xFFFCu) == 0)

/* ------------------------------------------------------------------------ */

volatile uint32_t x86_pmode_faults_delivered;     /* the guest had a gate for them */

static int fault(X86CPUState *cpu, uint32_t vec, uint32_t err)
{
    cpu->pmode_excp = vec;
    cpu->pmode_err = err;
    x86_pmode_faults++;
#ifdef X86_TRACE_ODDSP
    {
        /* DIAG (Doom #GP(0x204)): freeze the per-instruction EIP ring at the
           first #GP on a chosen selector, BEFORE the guest's own fault handler
           overwrites it. */
        extern uint32_t x86_oddsp_log[82];
        if ((vec == 13u || vec == 11u || vec == 12u) && !x86_oddsp_log[0]) {
            x86_oddsp_log[0] = 2u;
            x86_oddsp_log[1] = cpu->eip;
            x86_oddsp_log[2] = cpu->regs[1];             /* ECX */
            x86_oddsp_log[3] = cpu->regs[6];             /* ESI */
            x86_oddsp_log[4] = cpu->segs[2].base;        /* SS base */
            x86_oddsp_log[5] = cpu->regs[4];             /* ESP */
            x86_oddsp_log[6] = cpu->regs[7];             /* EDI */
            x86_oddsp_log[73] = cpu->segs[1].base;
            x86_oddsp_log[74] = err;
            x86_oddsp_log[75] = vec | ((uint32_t)cpu->segs[1].sel << 16);
            uint32_t a = cpu->segs[2].base + cpu->regs[4] - 8u;
            for (unsigned i = 0; i < 6; i++) {
                const uint8_t *p = (const uint8_t *)x86_guest_ptr(a + 4u * i, 4);
                x86_oddsp_log[76 + i] = p ? (uint32_t)(p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24) : 0xDEADu;
            }
        }
    }
#endif
    return (int)vec;
}

/*
 * Fetch the 8 descriptor bytes selector `sel` names.
 *
 * Follows tiny386's read_desc (i386.c:1048-1074) exactly on the two points
 * that matter:
 *   - the TI bit selects the CACHED LDT base/limit, not a re-walk of the GDT
 *     (i386.c:1055-1061). An LDT whose own descriptor was never loaded has
 *     limit 0, so every selector through it fails the bound below, which is
 *     the correct behaviour and needs no separate "no LDT" case.
 *   - the bound is `off + 7 > limit` with off = index*8 (i386.c:1063), so a
 *     descriptor STRADDLING the end of the table is refused. A limit of 0
 *     admits nothing; a limit of 7 admits exactly entry 0.
 *
 * TINY386 IS FOLLOWED HERE AND DOSBOX-X IS NOT, which is the one place that
 * happens. DOSBox-X tests `address >= limit` (include/cpu.h:481 and :500,
 * `selector &= ~7` first), so it ACCEPTS a descriptor whose last four bytes
 * lie past the table limit. Intel requires the whole 8 bytes to be within the
 * limit, tiny386 implements that, and the looser test is not a semantic
 * disagreement to defer to -- it is a bound check that admits a descriptor
 * half-read from whatever follows the table.
 *
 * Returns 0 and fills w1/w2, or the vector. #GP(sel & ~3) on a bound failure.
 */
static int read_desc_raw(X86CPUState *cpu, uint32_t sel,
                         uint32_t *w1, uint32_t *w2)
{
    uint32_t off = sel & 0xFFF8u;
    uint32_t base, limit;

    if (sel & 4u) {
        base = cpu->ldt_base;
        limit = cpu->ldt_limit;
    } else {
        base = cpu->gdt_base;
        limit = cpu->gdt_limit;
    }
    if (!NEGCTL(1) && off + 7u > limit)
        return -1;

    /* STRAIGHT THROUGH THE FOLD when the page is there, in RAM or read in place
       from the flash, as any load of the guest's is. A 16-bit protected-mode
       program loads a segment for each far pointer it follows, and the general
       path below (watched pages, live pointers, a call to memcpy) was ~8% of
       Jazz Jackrabbit's wall (console, 2026-12-27). */
    const uint32_t lin = base + off;
    const uint32_t hp = lin + guest_page_table_ptr[(lin >> 12) & 0xFFFu];
    if ((lin >> 24) == 0u && (lin & 0xFFFu) <= 0xFF8u
            && (hp < 0x80000000u || (hp >= 0x90000000u && hp < 0xA0000000u))) {
        typedef struct { uint32_t w[2]; } __attribute__((packed)) raw_desc_t;
        const raw_desc_t *p = (const raw_desc_t *)(uintptr_t)hp;
        *w1 = p->w[0];
        *w2 = p->w[1];
        return 0;
    }

    /* The table lives in guest memory, so the read goes through the pager the
       same way any host-side guest access does. A descriptor may not straddle
       a granule from the caller's point of view -- x86_guest_copy_out splits
       it -- and a table in unmapped memory yields a short copy, which is a
       #GP rather than a silent zero descriptor. */
    uint8_t raw[8];
    if (x86_guest_copy_out(raw, base + off, 8) != 8)
        return -1;

    *w1 = (uint32_t)raw[0] | ((uint32_t)raw[1] << 8) |
          ((uint32_t)raw[2] << 16) | ((uint32_t)raw[3] << 24);
    *w2 = (uint32_t)raw[4] | ((uint32_t)raw[5] << 8) |
          ((uint32_t)raw[6] << 16) | ((uint32_t)raw[7] << 24);
    return 0;
}

/* The faulting wrapper, which is what every LOADING path wants. LAR, LSL,
 * VERR and VERW want the RAW form instead: an inaccessible selector clears ZF
 * for them and raises NOTHING, so routing them through this would record a
 * phantom fault in cpu->pmode_excp and move x86_pmode_faults -- which is the
 * counter the walk arms are graded on. DOSBox-X gets the same split from
 * GetDescriptor() returning a bool that CPU_LAR turns into ZF and
 * CPU_SetSegGeneral turns into an exception (src/cpu/cpu.cpp:2809 vs :2976).
 */
static int read_desc(X86CPUState *cpu, uint32_t sel, uint32_t *w1, uint32_t *w2)
{
    if (read_desc_raw(cpu, sel, w1, w2))
        return fault(cpu, EX_GP, SEL_ERR(sel));
    return 0;
}

/* The flags packing. See the X86_DESC_* block in x86_cpu.h: the D bit's
   position is fixed by an already-shipped instruction, which leaves the access
   byte the high half and the granularity byte the low half. */
static uint32_t desc_flags(uint32_t w2)
{
    return ((w2 >> 16) & 0x00FFu) | (w2 & 0xFF00u);
}

/* Decode w1/w2 into the cache. The granularity shift is tiny386's
 * (i386.c:1114-1116): the limit is stored ALREADY EXPANDED, so nothing
 * downstream re-applies G and a limit comparison is a bare unsigned compare.
 * G multiplies by 4096 and fills the low 12 bits with ones, so a G=1 limit
 * field of 0 means 4095 bytes, not 0. */
static void decode_desc(X86CPUSeg *s, uint32_t sel, uint32_t w1, uint32_t w2)
{
    uint32_t limit = (w1 & 0xFFFFu) | (w2 & 0x000F0000u);
    if (!NEGCTL(8) && (w2 & 0x00800000u))       /* G */
        limit = (limit << 12) | 0xFFFu;
    s->sel = (uint16_t)sel;
    s->base = ((w1 >> 16) & 0xFFFFu) | ((w2 & 0xFFu) << 16) | (w2 & 0xFF000000u);
    s->limit = limit;
    s->flags = (uint16_t)desc_flags(w2);        /* see x86_cpu.h */
}

/*
 * Re-derive the active dispatch table from CS.D.
 *
 * The interpreter picks its mode record ONCE, at entry, from CS.D
 * (cpu_exec.S, `.equ TABLE_BASE_OFFSET`). That was sound while the only way
 * into a 32-bit code segment was to set CS up before the call. It is not
 * sound the moment a far jump can install a code segment with a different D
 * bit mid-run, which is precisely what the PE-entry sequence does.
 *
 * Done HERE and not in the assembly on purpose: this runs only on a
 * protected-mode CS load. Real mode never reaches it, so the far-jump path
 * keeps the instruction count it has today.
 */
void x86_pmode_sync_mode(X86CPUState *cpu)
{
    int d = (cpu->segs[X86_CPU_SEG_CS].flags & X86_DESC_D_FLAG) != 0;
    cpu->opcode_table_base = x86_mode_table(d, d);
    /* Back in real mode the stack is 16-bit whatever SS's cache still says. */
    if (!(cpu->cr0 & 1u))
        cpu->sp_wrap = X86_SP_WRAP_16;
}

/*
 * The segment limit test, for one access of `bytes` at segment offset `off`.
 *
 * NOT CALLED FROM THE ACCESS PATH -- see the header comment. It is here, and
 * tested, so that the semantics are settled before the mode-record axis that
 * will inline it.
 *
 * Expand-down is the case that is easy to get backwards, and BOTH references
 * are unsatisfactory on it:
 *
 *   - tiny386 has it as dead code (i386.c:645-648, inside `#if 0`), so it has
 *     never run against anything.
 *   - DOSBox-X's is live but gated behind a global that is OFF BY DEFAULT
 *     (`bool do_seg_limits = false`, src/cpu/cpu.cpp:78), and its expand-down
 *     arm (src/cpu/core_normal/table_ea.h:204-211) tests only the START
 *     address, `eaa <= limit`, ignoring the access SIZE and never consulting
 *     the B bit for the upper bound.
 *
 * The rule is: for an expand-down data segment the limit is the LOWER bound
 * and the valid range is (limit, ceiling], with the ceiling 0xFFFF or
 * 0xFFFFFFFF according to B. So the test is inverted, not offset. Checking the
 * last byte as well as the first is ours, and it is the difference between
 * catching an access that starts inside the segment and runs off the top and
 * not catching it.
 *
 * Returns 1 if the access is within the segment.
 */
int x86_pmode_limit_ok(const X86CPUSeg *s, uint32_t off, uint32_t bytes)
{
    uint32_t f = s->flags;
    uint32_t type = X86_DESC_TYPE(f);
    uint32_t last;

    if (bytes == 0)
        return 1;
    /* A wrap in the offset arithmetic is itself a violation, and computing
       `off + bytes - 1` without checking it is how a limit test passes an
       access that ran off the top of the address space. */
    last = off + bytes - 1u;
    if (last < off)
        return 0;

    if ((f & X86_DESC_S_FLAG) && !(type & X86_TYPE_CODE) &&
        (type & X86_TYPE_DATA_ED)) {
        /* Expand-down: valid is limit+1 .. ceiling, ceiling from B. */
        uint32_t ceiling = (f & X86_DESC_D_FLAG) ? 0xFFFFFFFFu : 0xFFFFu;
        return off > s->limit && last <= ceiling;
    }
    return last <= s->limit;
}

/*
 * THE WALK. Called from L(SET_SREG) with CR0.PE already known to be set.
 *
 * Order of checks below is DOSBox-X's CPU_SetSegGeneral, not tiny386's, for
 * the reason in the header comment. Each check names what it enforces.
 */
int x86_pmode_load_seg(X86CPUState *cpu, uint32_t seg, uint32_t sel)
{
    X86CPUSeg *s;
    uint32_t w1, w2, flags, type, dpl, rpl, cpl;
    int rc;

    sel &= 0xFFFFu;
    if (seg >= 6)
        return fault(cpu, EX_GP, SEL_ERR(sel));
    s = &cpu->segs[seg];
    x86_pmode_loads++;

    rpl = sel & 3u;
    cpl = cpu->cpl & 3u;

    /* ---- null selectors -------------------------------------------------
     *
     * The three cases are genuinely different and collapsing them is a real
     * bug. DOSBox-X splits them and so does the manual:
     *
     *   DS/ES/FS/GS  legal (dosbox-x src/cpu/cpu.cpp:3037-3041). The register
     *                is marked unusable and the fault is deferred to the first
     *                USE. NEITHER reference records the unusability cleanly:
     *                tiny386 infers it later from "index 0 and cached limit 0"
     *                (i386.c:639), which cannot tell a null selector from a
     *                legitimately loaded zero-limit segment, and DOSBox-X
     *                stores the selector and a zero base but LEAVES THE OLD
     *                LIMIT in Segs.limit[]. We clear P, so X86_SEG_USABLE() is
     *                exact and needs no extra field.
     *   SS           #GP(0) -- error code literally zero, not the selector
     *                (dosbox-x src/cpu/cpu.cpp:2993-2998). A stack segment has
     *                no deferred-use case; the very next push would have
     *                nowhere to go.
     *   CS           #GP(0). Not reachable through a plain load in a correct
     *                guest, but a far jump to a null selector must not fall
     *                through into read_desc and index the GDT at zero.
     */
    if (SEL_IS_NULL(sel)) {
        if (!NEGCTL(2) && (seg == X86_CPU_SEG_SS || seg == X86_CPU_SEG_CS))
            return fault(cpu, EX_GP, 0);
        s->sel = (uint16_t)sel;
        s->base = 0;
        s->limit = 0;
        s->flags = 0;                  /* P clear: X86_SEG_USABLE() is false */
        return 0;
    }

    rc = read_desc(cpu, sel, &w1, &w2);
    if (rc)
        return rc;

    flags = desc_flags(w2);
    type = X86_DESC_TYPE(flags);
    dpl = X86_DESC_DPL(flags);

    /* ---- it must be a code/data descriptor ------------------------------
     * S=0 is a system descriptor -- an LDT, a TSS, a gate. None of those may
     * be loaded into a segment register by MOV/POP/LxS. A CS load through a
     * CALL GATE is the one legitimate S=0 case and it is NOT this path: gates
     * come with the far-transfer work, which is deliberately a later step. */
    if (!NEGCTL(3) && !(flags & X86_DESC_S_FLAG))
        return fault(cpu, EX_GP, SEL_ERR(sel));

    if (seg == X86_CPU_SEG_SS) {
        /* ---- SS: the strictest rules on the chip ------------------------
         * RPL, DPL and CPL must ALL be equal, and it must be a WRITABLE DATA
         * segment. tiny386 checks none of this -- its `// TODO: various
         * permission checks` (i386.c:1097) covers exactly this gap. DOSBox-X
         * checks all of it at src/cpu/cpu.cpp:3004-3016, and the type switch
         * there admits only the four writable data types
         * (DESC_DATA_{EU,ED}_RW_{NA,A}) -- no code type and no read-only type.
         * That is what catches a guest putting a code or read-only selector in
         * SS, which otherwise fails much later and much more confusingly.
         *
         * Order follows DOSBox-X: privilege first (:3004), then type (:3009).
         * Both raise #GP with the same error code, so the order is not
         * observable -- it is matched so a future divergence is visible. */
        if (!NEGCTL(4) && (rpl != cpl || dpl != cpl))
            return fault(cpu, EX_GP, SEL_ERR(sel));
        if (!NEGCTL(5) && ((type & X86_TYPE_CODE) || !(type & X86_TYPE_WRITABLE)))
            return fault(cpu, EX_GP, SEL_ERR(sel));
        /* Present is checked LAST and raises #SS rather than #NP for this
           register only (dosbox-x src/cpu/cpu.cpp:3018-3020). tiny386 gets
           the vector split right even though it skips everything above
           (i386.c:1109). */
        if (!NEGCTL(7) && !(flags & X86_DESC_P_FLAG))
            return fault(cpu, EX_SS, SEL_ERR(sel));
    } else if (seg == X86_CPU_SEG_CS) {
        /* ---- CS: must be a code segment ---------------------------------
         * The full privilege rules for a far transfer -- conforming vs not,
         * RPL forced to CPL, gates, stack switches -- belong to the transfer
         * path (tiny386 puts them in pmcall, i386.c:4295, NOT in set_seg) and
         * are a later step. What must be here is the check that stops a DATA
         * selector becoming CS, because that one silently executes whatever
         * the data segment happens to contain. */
        if (!NEGCTL(9) && !(type & X86_TYPE_CODE))
            return fault(cpu, EX_GP, SEL_ERR(sel));
        if (!NEGCTL(7) && !(flags & X86_DESC_P_FLAG))
            return fault(cpu, EX_NP, SEL_ERR(sel));
    } else {
        /* ---- DS/ES/FS/GS ------------------------------------------------
         * Must be READABLE: any data segment is, but a code segment is only
         * readable when its type carries the readable bit. An execute-only
         * code selector in DS is a #GP.
         *
         * DOSBox-X's allowed type list is src/cpu/cpu.cpp:3046-3063: the eight
         * data types, plus readable code (DESC_CODE_R_*). Execute-only code
         * falls to the `default:` at :3059 and is #GP.
         *
         * THE PRIVILEGE RULE, and it is the one tiny386 does not have at all:
         * for a data segment or a NON-CONFORMING code segment, DPL must be
         * numerically >= max(CPL, RPL). DOSBox-X writes it as two comparisons,
         * `((value & 3) > desc.DPL()) || (cpu.cpl > desc.DPL())`
         * (src/cpu/cpu.cpp:3052), which is the same predicate.
         *
         * A readable CONFORMING code segment is exempt and DOSBox-X gives it
         * its own case that breaks without testing anything (:3057-3058).
         * The exemption is what conforming means; omitting it would reject
         * legitimate guests rather than merely admit bad ones. */
        if ((type & X86_TYPE_CODE) && !(type & X86_TYPE_READABLE))
            return fault(cpu, EX_GP, SEL_ERR(sel));
        if (!((type & X86_TYPE_CODE) && (type & X86_TYPE_CODE_CONF))) {
            uint32_t need = rpl > cpl ? rpl : cpl;
            if (!NEGCTL(6) && dpl < need)
                return fault(cpu, EX_GP, SEL_ERR(sel));
        }
        if (!NEGCTL(7) && !(flags & X86_DESC_P_FLAG))
            return fault(cpu, EX_NP, SEL_ERR(sel));
    }

    decode_desc(s, sel, w1, w2);

    /* The stack ADDRESS size is SS's B bit, for 16-bit code as much as for
       32-bit code. See SP_WRAP in cpu_exec.S. */
    if (seg == X86_CPU_SEG_SS)
        cpu->sp_wrap = (s->flags & X86_DESC_D_FLAG) ? 0u : X86_SP_WRAP_16;

    if (seg == X86_CPU_SEG_CS) {
        /* CPL IS CS.RPL. Not the descriptor's DPL -- tiny386 has this right
           (i386.c:1121) and it matters: the DPL/RPL rules above are all
           relative to it, so getting it from the wrong field makes every one
           of them wrong in the same direction. */
        cpu->cpl = rpl;
        /* And the D bit changes the DEFAULT operand and address size, which is
           the mode record. See x86_pmode_sync_mode. */
        x86_pmode_sync_mode(cpu);
    }
    return 0;
}

/*
 * LLDT. tiny386 routes this through set_seg into a seventh segs[] slot
 * (i386.c:3258) and consequently applies no type check at all. We keep the LDT
 * out of segs[] (see x86_cpu.h) and check the type here, because an LDT
 * selector naming a code segment would otherwise install a descriptor table
 * pointing at executable memory.
 *
 * The checks are DOSBox-X's GDTDescriptorTable::LLDT (include/cpu.h:528-543):
 * null clears the LDT (:529-532), a non-DESC_LDT type is #GP (:535), and
 * non-present is #NP (:536). Its error code there is the RAW selector, not
 * `sel & ~3` -- inconsistent with its own CPU_SetSegGeneral, which masks. We
 * mask, matching that function and tiny386's uniform `sel & ~0x3`.
 *
 * Both references also require CPL 0 for LLDT itself; that check belongs at
 * the instruction, not here, and lives in cpu_exec_handlers_0f.S with the
 * other privileged-instruction gates.
 *
 * A null LDT selector is legal and means "no LDT": limit 0, so every
 * subsequent LDT-relative selector fails read_desc's bound. That is the
 * architectural behaviour and it falls out rather than needing a case.
 */
PM_COLD(x86_pmode_lldt) int x86_pmode_lldt(X86CPUState *cpu, uint32_t sel)
{
    uint32_t w1, w2, flags;
    int rc;

    sel &= 0xFFFFu;
    if (SEL_IS_NULL(sel)) {
        cpu->ldt_sel = sel;
        cpu->ldt_base = 0;
        cpu->ldt_limit = 0;
        return 0;
    }
    /* An LDT descriptor always lives in the GDT; TI=1 here is a #GP. */
    if (sel & 4u)
        return fault(cpu, EX_GP, SEL_ERR(sel));

    rc = read_desc(cpu, sel, &w1, &w2);
    if (rc)
        return rc;
    flags = desc_flags(w2);
    /* System descriptor (S=0) of type 2 = LDT. */
    if (!NEGCTL(10) && ((flags & X86_DESC_S_FLAG) || X86_DESC_TYPE(flags) != 2u))
        return fault(cpu, EX_GP, SEL_ERR(sel));
    if (!(flags & X86_DESC_P_FLAG))
        return fault(cpu, EX_NP, SEL_ERR(sel));

    X86CPUSeg tmp;
    decode_desc(&tmp, sel, w1, w2);
    cpu->ldt_sel = sel;
    cpu->ldt_base = tmp.base;
    cpu->ldt_limit = tmp.limit;
    return 0;
}

/* ===========================================================================
 * PROTECTED-MODE INTERRUPT DELIVERY, SAME PRIVILEGE.
 * ===========================================================================
 *
 * WHY THIS EXISTS NOW AND NOT BEFORE. The descriptor walk above shipped with
 * nothing in the tree exercising it, and docs/14 said so. That changed: Dark
 * Forces AND Mortal Kombat both reach CR0.PE=1 through LMSW -- not MOV CR0,
 * because a DOS extender must also start on a 286 -- and both come out with
 * CS=0x0070 (a real GDT selector, base 0xA900) and SS=0x0020. Both then stop
 * on the SAME instruction: `INT imm8` with PE set, which L(HANDLE_INTERRUPT)
 * refused because there was no gate walk. That is the measured demand this
 * step answers, and it is the whole of it.
 *
 * WHAT IS DELIBERATELY NOT HERE. Call gates, privilege-change stack switches,
 * the TSS, task gates and paging. Not one of them is stubbed and not one is
 * half-built: an INT that would change ring returns a fault the caller exits
 * on, LOUDLY, exactly as an undeliverable segmentation fault already does.
 * DOS4GW was told NO by DPMI (INT 2Fh AX=1687h), by VCPI (INT 67h AH=DEh) and
 * by INT 15h, and went raw-mode protected on its own, so there is no DPMI
 * server here either. The next thing to build is decided by MEASURING what the
 * title does next, not by reading the manual's table of contents.
 *
 * WHY IT IS ALL IN C. Same argument as the walk: this runs once per delivered
 * interrupt in a protected-mode guest and NEVER in a real-mode one, so the
 * only thing that matters is that the real-mode arm of L(HANDLE_INTERRUPT) is
 * untouched -- and it is, byte for byte. The frame width is the GATE's, not
 * the current operand size, so the dual-emitted PUSH_V could not have built it
 * anyway: a 16-bit code segment may perfectly well have a 386 trap gate.
 *
 * THE AUTHORITY IS DOSBox-X, src/cpu/cpu.cpp:1200 CPU_Interrupt() for delivery
 * and :1509 CPU_IRET() for the return. tiny386 has its own pmintr/pmiret but
 * carries the same `// TODO: various permission checks` character as its
 * set_seg, so it is the shape and DOSBox-X is the rules -- and the rule at
 * each check below is cited to the line that STATES it, never to a bit
 * position (docs/14 Sec.4: our flags packing matches neither reference).
 */

volatile uint32_t x86_pmode_gates;      /* gates walked and delivered */
volatile uint32_t x86_pmode_irets;      /* protected-mode IRETs completed */

/* Gate TYPE values, from DOSBox-X's DESC_* enum (include/cpu.h). Bit 3 of the
   type selects the 386 (32-bit) forms, which is exactly the frame width; bit 0
   separates TRAP from INT, which is exactly whether IF survives. Both are used
   as bits below and both are cited here rather than at each use. */
#define GATE_286_INT    0x6u
#define GATE_286_TRAP   0x7u
#define GATE_386_INT    0xEu
#define GATE_386_TRAP   0xFu
#define GATE_IS_32(t)   ((t) & 0x8u)    /* cpu.cpp:1443 `gate.Type() & 0x8` */
#define GATE_IS_TRAP(t) ((t) & 0x1u)    /* cpu.cpp:1471 `!(gate.Type()&1)`  */

/* The EFLAGS bits IRET restores, and the ones it must not let a guest forge. */
#define FLAG_IF     (1u << 9)
#define FLAG_IOPL   (3u << 12)
#define FLAG_NT     (1u << 14)
#define FLAG_VM     (1u << 17)
#define FLAG_TF     (1u << 8)
/* Bit 1 reads 1 on every x86; a popped EFLAGS may not clear it. */
#define FLAGS_FIXED 0x00000002u

/* ---- the guest stack ------------------------------------------------------
 *
 * The stack WIDTH is SS's B bit -- not the operand size and not the gate's.
 * DOSBox-X carries it in cpu.stack.mask, set from the SS descriptor's Big()
 * (src/cpu/cpu.cpp:1401-1411). ESP is wrapped to that width BEFORE SS.base is
 * added, so a 16-bit stack cannot walk out of its segment; that is the same
 * rule PUSH_V already implements in the assembly.
 *
 * The access goes through x86_guest_copy_in/out and NOT through a hand-rolled
 * fold walk, because a push at the top of a granule straddles the seam and
 * those two are the only functions that split it (docs/10, and the note at
 * x86_dos.c:699). A short copy is a memory fault, not a silent partial push,
 * and nothing is committed to ESP until the write has landed.
 */
static uint32_t ss_mask(const X86CPUState *cpu)
{
    return (cpu->segs[X86_CPU_SEG_SS].flags & X86_DESC_D_FLAG) ? 0xFFFFFFFFu
                                                               : 0xFFFFu;
}

static int stack_push(X86CPUState *cpu, uint32_t val, uint32_t width)
{
    uint32_t mask = ss_mask(cpu);
    uint32_t esp = cpu->regs[4];
    uint32_t nsp = (esp & ~mask) | ((esp - width) & mask);
    uint32_t lin = cpu->segs[X86_CPU_SEG_SS].base + (nsp & mask);
    uint8_t b[4];

    b[0] = (uint8_t)val;
    b[1] = (uint8_t)(val >> 8);
    b[2] = (uint8_t)(val >> 16);
    b[3] = (uint8_t)(val >> 24);
    if (x86_guest_copy_in(lin, b, width) != width)
        return fault(cpu, EX_SS, 0);
    cpu->regs[4] = nsp;
    return 0;
}

static int stack_pop(X86CPUState *cpu, uint32_t *out, uint32_t width)
{
    uint32_t mask = ss_mask(cpu);
    uint32_t esp = cpu->regs[4];
    uint32_t lin = cpu->segs[X86_CPU_SEG_SS].base + (esp & mask);
    uint8_t b[4] = { 0, 0, 0, 0 };

    if (x86_guest_copy_out(b, lin, width) != width)
        return fault(cpu, EX_SS, 0);
    *out = (uint32_t)b[0] | ((uint32_t)b[1] << 8) |
           ((uint32_t)b[2] << 16) | ((uint32_t)b[3] << 24);
    if (width == 2)
        *out &= 0xFFFFu;
    cpu->regs[4] = (esp & ~mask) | ((esp + width) & mask);
    return 0;
}

/*
 * Fetch the 8 gate bytes for vector `vec`.
 *
 * The bound is the SAME rule read_desc uses and for the same reason: all eight
 * bytes must lie inside the limit. DOSBox-X's DescriptorTable::GetDescriptor
 * tests `address >= limit` (include/cpu.h:481), accepting a gate whose last
 * four bytes are past the end; we follow tiny386/Intel and require
 * `off + 7 <= limit` (docs/14 Sec.3, "three places we are stricter").
 *
 * THE ERROR CODE IS NOT THE SELECTOR HERE, and that is the easy thing to get
 * wrong. An IDT fault's error code is the VECTOR shifted into the index field
 * with the IDT bit set: DOSBox-X forms it as `num*8+2+EXT`
 * (src/cpu/cpu.cpp:1312), where the +2 IS the IDT bit and the +1 EXT
 * distinguishes an external interrupt from a software one. Reusing
 * `sel & 0xFFFC`, which is what the segment path does and what the eye
 * expects, yields a number that means a GDT selector and sends whoever reads
 * it to the wrong table.
 */
#define IDT_ERR(vec, soft) (((vec) * 8u) + 2u + ((soft) ? 0u : 1u))

static int read_gate(X86CPUState *cpu, uint32_t vec, uint32_t soft,
                     uint32_t *w1, uint32_t *w2)
{
    uint32_t off = vec * 8u;
    uint8_t raw[8];

    if (!NEGCTL(11) && off + 7u > (uint32_t)cpu->idtr_limit)
        return fault(cpu, EX_GP, IDT_ERR(vec, soft));
    if (x86_guest_copy_out(raw, cpu->idtr_base + off, 8) != 8)
        return fault(cpu, EX_GP, IDT_ERR(vec, soft));
    *w1 = (uint32_t)raw[0] | ((uint32_t)raw[1] << 8) |
          ((uint32_t)raw[2] << 16) | ((uint32_t)raw[3] << 24);
    *w2 = (uint32_t)raw[4] | ((uint32_t)raw[5] << 8) |
          ((uint32_t)raw[6] << 16) | ((uint32_t)raw[7] << 24);
    return 0;
}

#define EX_TS 10

/*
 * The inner ring's stack, from the TSS: SS0:SP0 for ring 0, SS1:SP1 for ring 1
 * and so on. A 286 TSS (type 1/3) holds 16-bit SP:SS pairs from offset 2, a
 * 386 TSS (type 9/B) 32-bit ESP and a 16-bit SS from offset 4. The TSS TYPE is
 * re-read from the GDT rather than cached at LTR: it is two cold reads on a
 * path that already walks the IDT, and a cache is one more thing to keep
 * honest. Any failure is #TS with the TSS selector -- the fault a real CPU
 * raises when the table it needs is not there.
 */
static int tss_stack(X86CPUState *cpu, uint32_t dpl, uint32_t *ss,
                     uint32_t *esp)
{
    uint32_t w1, w2, type;
    uint8_t b[6];

    if (SEL_IS_NULL(cpu->tr_sel) || read_desc_raw(cpu, cpu->tr_sel, &w1, &w2))
        return fault(cpu, EX_TS, SEL_ERR(cpu->tr_sel));
    type = X86_DESC_TYPE(desc_flags(w2));
    if (type & 0x8u) {                          /* 386 TSS */
        uint32_t off = 4u + 8u * dpl;
        if (off + 5u > cpu->tr_limit
            || x86_guest_copy_out(b, cpu->tr_base + off, 6) != 6)
            return fault(cpu, EX_TS, SEL_ERR(cpu->tr_sel));
        *esp = (uint32_t)b[0] | ((uint32_t)b[1] << 8) |
               ((uint32_t)b[2] << 16) | ((uint32_t)b[3] << 24);
        *ss = (uint32_t)b[4] | ((uint32_t)b[5] << 8);
    } else {                                    /* 286 TSS */
        uint32_t off = 2u + 4u * dpl;
        if (off + 3u > cpu->tr_limit
            || x86_guest_copy_out(b, cpu->tr_base + off, 4) != 4)
            return fault(cpu, EX_TS, SEL_ERR(cpu->tr_sel));
        *esp = (uint32_t)b[0] | ((uint32_t)b[1] << 8);
        *ss = (uint32_t)b[2] | ((uint32_t)b[3] << 8);
    }
    return 0;
}

/*
 * A stack selector good enough for ring `rpl`: RPL and DPL both equal to it, a
 * writable data segment, present. The rule MOV SS applies against CPL, checked
 * here against the ring being ENTERED -- before anything is committed, so a bad
 * one faults with the machine untouched. `vec` is the fault a bad selector
 * raises: #TS on the way in (a TSS field), #GP on the way out (a popped one).
 */
static int ss_ok_for(X86CPUState *cpu, uint32_t sel, uint32_t rpl, uint32_t vec)
{
    uint32_t w1, w2, f, t;

    if (SEL_IS_NULL(sel) || (sel & 3u) != rpl)
        return fault(cpu, vec, SEL_ERR(sel));
    if (read_desc_raw(cpu, sel, &w1, &w2))
        return fault(cpu, vec, SEL_ERR(sel));
    f = desc_flags(w2);
    t = X86_DESC_TYPE(f);
    if (!(f & X86_DESC_S_FLAG) || (t & X86_TYPE_CODE) || !(t & X86_TYPE_WRITABLE)
        || X86_DESC_DPL(f) != rpl)
        return fault(cpu, vec, SEL_ERR(sel));
    if (!(f & X86_DESC_P_FLAG))
        return fault(cpu, EX_SS, SEL_ERR(sel));
    return 0;
}

volatile uint32_t x86_pmode_ring_in;    /* interrupts that entered an inner ring */
volatile uint32_t x86_pmode_ring_out;   /* IRETs that returned to an outer ring */

/*
 * DELIVER an interrupt through the IDT, at the same privilege or into an
 * inner ring (the TSS stack switch, tss_stack).
 *
 * On entry cpu->eip is the EIP the frame must carry -- the assembly syncs it,
 * because R10 is LINEAR and the frame wants the segment offset -- and
 * cpu->eflags is live. On success cpu->eip, cpu->eflags, cpu->regs[4] and the
 * CS cache are updated and the assembly rebuilds R10/R11 from them.
 *
 * `flags` is DOSBox-X's `type` argument narrowed to the two bits that change
 * behaviour: X86_INT_SOFTWARE selects the gate-DPL check and clears the error
 * code's EXT bit, X86_INT_HAS_ERROR pushes an error code word after the frame.
 *
 * THE ORDER OF CHECKS IS CPU_Interrupt's, and unlike the segment walk the
 * order is OBSERVABLE: the gate's own faults carry an IDT error code and the
 * CS descriptor's carry a selector, so a wrong sequence produces a plausible
 * number pointing at the wrong table.
 *
 * cs_dpl < cpl is the inner-level gate: the TSS's SS:ESP for that ring, a
 * stack switch and two more words in the frame (src/cpu/cpu.cpp:1370-1428).
 * Built 2026-12-11 for Borland's DPMI16BI, which runs its clients at ring 3;
 * x86_pmode_ring_in counts the deliveries. A task gate is still refused.
 */
int x86_pmode_int_gate(X86CPUState *cpu, uint32_t vec, uint32_t flags,
                       uint32_t err)
{
    uint32_t soft = (flags & X86_INT_SOFTWARE) != 0;
    uint32_t g1, g2, gflags, gtype, gsel, goff;
    uint32_t w1, w2, cflags, ctype, cdpl, cpl, width;
    uint32_t new_eflags;
    int rc;

    vec &= 0xFFu;
    cpl = cpu->cpl & 3u;
    rc = read_gate(cpu, vec, soft, &g1, &g2);
    if (rc)
        return rc;

    gflags = desc_flags(g2);
    gtype = X86_DESC_TYPE(gflags);

    /* A SOFTWARE interrupt may not reach a gate more privileged than the
       caller -- that is what stops ring 3 issuing INT 0 and entering a ring-0
       fault handler by hand. An external interrupt or a processor exception is
       exempt, which is why the check tests the SOFTWARE bit:
       `(type&CPU_INT_SOFTWARE) && (gate.DPL()<cpu.cpl)`
       (src/cpu/cpu.cpp:1315), whose comment names the titles that forced it. */
    if (!NEGCTL(14) && soft && X86_DESC_DPL(gflags) < cpl)
        return fault(cpu, EX_GP, IDT_ERR(vec, 1));

    /* TYPE. S must be 0 -- a gate is a system descriptor -- and the type one
       of the four int/trap gates. A TASK GATE is architecturally legal and is
       NOT built: it needs a full task switch through the TSS, so it is refused
       here rather than approximated. DOSBox-X's default arm E_Exits on any
       other type (src/cpu/cpu.cpp:1487), which is the same statement. */
    if (!NEGCTL(12) && ((gflags & X86_DESC_S_FLAG) ||
                        (gtype != GATE_286_INT && gtype != GATE_286_TRAP &&
                         gtype != GATE_386_INT && gtype != GATE_386_TRAP)))
        return fault(cpu, EX_GP, IDT_ERR(vec, soft));

    /* Present. #NP with the IDT error code, not #GP (cpu.cpp:1328). */
    if (!NEGCTL(13) && !(gflags & X86_DESC_P_FLAG))
        return fault(cpu, EX_NP, IDT_ERR(vec, soft));

    /* The offset is split across the two halves of the descriptor and the
       selector sits between them. A 286 gate has only the low half and its
       high word is RESERVED -- masking it is what makes a 286 gate work when
       whoever built the table left that word non-zero. */
    gsel = (g1 >> 16) & 0xFFFFu;
    goff = (g1 & 0xFFFFu) | (g2 & 0xFFFF0000u);
    if (!GATE_IS_32(gtype))
        goff &= 0xFFFFu;

    /* A null CS selector in the gate is #GP(0) for a software interrupt
       (src/cpu/cpu.cpp:1338). */
    if (SEL_IS_NULL(gsel))
        return fault(cpu, EX_GP, soft ? 0u : 1u);

    rc = read_desc(cpu, gsel, &w1, &w2);
    if (rc) {
        /* read_desc has already recorded the SEGMENT form of the error code,
           which is the right form here: this fault is about the GDT/LDT entry
           and not about the IDT. Only the EXT bit differs, so it is ADDED
           rather than the whole code re-derived. */
        if (!soft)
            cpu->pmode_err |= 1u;
        return rc;
    }

    cflags = desc_flags(w2);
    ctype = X86_DESC_TYPE(cflags);
    cdpl = X86_DESC_DPL(cflags);

    /* It must be a code segment (cpu.cpp:1487's default arm) and it may not be
       LESS privileged than the caller (cpu.cpp:1345). */
    if (!(cflags & X86_DESC_S_FLAG) || !(ctype & X86_TYPE_CODE))
        return fault(cpu, EX_GP, SEL_ERR(gsel) + (soft ? 0u : 1u));
    if (cdpl > cpl)
        return fault(cpu, EX_GP, SEL_ERR(gsel) + (soft ? 0u : 1u));

    /* A NON-CONFORMING code segment at a lower DPL is the INNER-LEVEL gate:
       the handler runs on the inner ring's own stack, taken from the TSS, and
       the frame carries the interrupted SS:ESP above the usual three words. A
       CONFORMING segment never changes ring, so it is the same-privilege case
       whatever its DPL (src/cpu/cpu.cpp:1433-1441). Borland's 286 DPMI host
       (DPMI16BI, under RTM) runs its clients at ring 3, and every interrupt
       they take -- the timer, INT 31h, a fault -- comes through here. */
    uint32_t inner = cdpl < cpl && !(ctype & X86_TYPE_CODE_CONF);

    /* From V86 mode the handler MUST be ring 0 and non-conforming: anything
       else is #GP(selector) (Intel SDM vol. 2, INT n, "INTERRUPT-FROM-
       VIRTUAL-8086-MODE"). */
    if (cpu->v86 && (!inner || cdpl != 0))
        return fault(cpu, EX_GP, SEL_ERR(gsel) + (soft ? 0u : 1u));

    if (!(cflags & X86_DESC_P_FLAG))
        return fault(cpu, EX_NP, SEL_ERR(gsel) + (soft ? 0u : 1u));

    width = NEGCTL(15) ? 2u : (GATE_IS_32(gtype) ? 4u : 2u);

    if (inner) {
        uint32_t nss, nesp, o_ss = cpu->segs[X86_CPU_SEG_SS].sel;
        uint32_t o_esp = cpu->regs[4], o_cpl = cpu->cpl;
        X86CPUSeg o_ssc = cpu->segs[X86_CPU_SEG_SS];
        uint32_t o_wrap = cpu->sp_wrap;

        rc = tss_stack(cpu, cdpl, &nss, &nesp);
        if (rc)
            return rc;
        rc = ss_ok_for(cpu, nss, cdpl, EX_TS);
        if (rc)
            return rc;
        /* ---- COMMIT POINT (inner) -------------------------------------- */
        cpu->cpl = cdpl;                /* SS's rule is RPL == DPL == CPL */
        rc = x86_pmode_load_seg(cpu, X86_CPU_SEG_SS, nss);
        if (rc) {
            cpu->cpl = o_cpl;
            return rc;
        }
        cpu->regs[4] = (cpu->segs[X86_CPU_SEG_SS].flags & X86_DESC_D_FLAG)
                       ? nesp : ((o_esp & 0xFFFF0000u) | (nesp & 0xFFFFu));
        /* A V86 frame carries the four real-mode data selectors above the
           usual SS:ESP, GS first: the handler's IRET pops them back. */
        uint32_t vbad = 0;
        if (cpu->v86) {
            static const uint8_t vsegs[4] = { 5, 4, 3, 0 };  /* GS FS DS ES */
            for (unsigned i = 0; i < 4 && !vbad; i++)
                vbad = stack_push(cpu, cpu->segs[vsegs[i]].sel, width) != 0;
        }
        if (vbad || stack_push(cpu, o_ss, width) || stack_push(cpu, o_esp, width)) {
            cpu->cpl = o_cpl;
            cpu->segs[X86_CPU_SEG_SS] = o_ssc;
            cpu->sp_wrap = o_wrap;
            cpu->regs[4] = o_esp;
            return EX_SS;
        }
        cpl = cdpl;
        x86_pmode_ring_in++;
    }

    /* ---- COMMIT POINT ----------------------------------------------------
     * Everything above faults with nothing changed. From here the frame is
     * being built, and a failed push is #SS rather than a half-written stack.
     *
     * THE FRAME WIDTH IS THE GATE'S -- not the current operand size and not
     * CS.D: `if (gate.Type() & 0x8)` (src/cpu/cpu.cpp:1443). A 16-bit code
     * segment reached through a 386 trap gate gets a 32-bit frame, and its
     * IRET -- which reads the OPERAND size -- is then the guest's problem to
     * get right, exactly as it is on silicon. */
    rc = stack_push(cpu, (cpu->eflags & ~FLAG_VM) | (cpu->v86 ? FLAG_VM : 0u),
                    width);
    if (rc)
        return rc;
    rc = stack_push(cpu, cpu->segs[X86_CPU_SEG_CS].sel, width);
    if (rc)
        return rc;
    rc = stack_push(cpu, cpu->eip, width);
    if (rc)
        return rc;
    if (flags & X86_INT_HAS_ERROR) {
        rc = stack_push(cpu, err, width);
        if (rc)
            return rc;
    }

    /* CS.RPL is forced to CPL and is NOT taken from the gate: `Segs.val[cs] =
       (gate_sel & 0xfffc) | cpu.cpl` (src/cpu/cpu.cpp:1461). Installing it
       through x86_pmode_load_seg rather than writing the cache here is
       deliberate -- that is the one place that decodes a descriptor, applies
       G, sets cpu->cpl from the RPL and re-derives the dispatch table from D,
       and a second decoder is how those four drift apart. */
    rc = x86_pmode_load_seg(cpu, X86_CPU_SEG_CS, (gsel & 0xFFFCu) | cpl);
    if (rc)
        return rc;

    /* Leaving V86: the data registers hold real-mode paragraphs, which mean
       nothing as selectors, so all four are NULLED -- the frame has them. */
    if (cpu->v86) {
        static const uint8_t dsegs[4] = { 0, 3, 4, 5 };   /* ES DS FS GS */
        for (unsigned i = 0; i < 4; i++) {
            X86CPUSeg *d = &cpu->segs[dsegs[i]];
            d->sel = 0;
            d->base = 0;
            d->flags = 0;
        }
        cpu->v86 = 0;
    }

    cpu->eip = goff;

    /* An INTERRUPT gate clears IF; a TRAP gate leaves it alone. That one bit
       is the entire difference between the two types, and it is why a handler
       reached through a trap gate can be interrupted again
       (src/cpu/cpu.cpp:1470-1472). TF, NT and VM are cleared either way. */
    new_eflags = cpu->eflags;
    if (!GATE_IS_TRAP(gtype))
        new_eflags &= ~FLAG_IF;
    new_eflags &= ~(FLAG_TF | FLAG_NT | FLAG_VM);
    cpu->eflags = new_eflags;

    x86_pmode_gates++;
    EVR('G', vec, (gsel << 16) | (goff & 0xFFFFu));
    return 0;
}

/*
 * IRET in protected mode, to the same ring or an outer one.
 *
 * Task 1 is useless without this: an interrupt that is delivered and never
 * returned from has moved the hang, not fixed it. It is a SEPARATE COMMIT for
 * exactly that reason -- either half failing has to be attributable on its own.
 *
 * `op32` is the INSTRUCTION's operand size, and here it really is the operand
 * size and not the gate's: `CPU_IRET(bool use32, ...)` is called with the
 * decoder's width (src/cpu/cpu.cpp:1509). The frame width on the way IN is the
 * gate's and on the way OUT is the instruction's; a guest that mismatches them
 * is wrong on silicon too, and emulating that faithfully is the point.
 *
 * A return to an OUTER ring (n_cs_rpl > cpl) pops SS:ESP as well, loads them
 * for the new ring and nulls any data register that ring may not hold
 * (x86_pmode_ring_out). A return to V86 mode is NOT BUILT and is #GP.
 */

/* Deliver a restartable fault through the IDT, with EIP on the instruction at the linear
   `lin`. When the guest has no usable
   gate for it the delivery itself faults; the guest then ends, and it must be
   reported as the ORIGINAL fault -- vector and error code -- not as the IDT
   fault that delivering it raised (tests/test_pmode.py arms D-H). */
PM_COLD(fault_at)
static int fault_at(X86CPUState *cpu, uint32_t vec, uint32_t err, uint32_t lin)
{
    cpu->eip = lin - cpu->segs[X86_CPU_SEG_CS].base;
    if (!(cpu->segs[X86_CPU_SEG_CS].flags & X86_DESC_D_FLAG))
        cpu->eip &= 0xFFFFu;
    if (!x86_pmode_int_gate(cpu, vec, X86_INT_HAS_ERROR, err)) {
        x86_pmode_faults_delivered++;
        return 1;
    }
    cpu->pmode_excp = vec;
    cpu->pmode_err = err;
    return 2;
}

/* A protected-mode fault that left the interpreter (X86_EXIT_GPF): the program's own,
   when the instruction it came from can be told -- a system instruction, 0F 00-03 and
   20-26, or INT n through a gate that will not do -- whose end is where EIP was left.
   From the frame loop. Returns 1 when it was delivered. */
PM_COLD(x86_fault_exit)
int x86_fault_exit(X86CPUState *cpu)
{
    const uint32_t base = cpu->segs[X86_CPU_SEG_CS].base;
    const uint32_t d = (cpu->segs[X86_CPU_SEG_CS].flags & X86_DESC_D_FLAG) != 0;
    const uint32_t vec = cpu->pmode_excp, was = cpu->eip;
    uint32_t len = 0;
    uint8_t b[16];

    if (!(cpu->cr0 & 1u) || (cpu->v86 & 1u) || was < 16u ||
        (vec != EX_GP && vec != EX_NP && vec != EX_SS) ||
        x86_guest_copy_out(b, base + was - 16u, 16) != 16)
        return 0;
    for (uint32_t n = 3; n <= 8u && !len; n++) {
        const uint32_t i = 16u - n, m = b[i + 2u], mod = m >> 6, rm = m & 7u;
        uint32_t want = 3;
        if (b[i] != 0x0Fu || (b[i + 1u] > 3u && (b[i + 1u] & 0xF8u) != 0x20u))
            continue;
        if (mod != 3u && (b[i + 1u] & 0xF8u) != 0x20u) {
            if ((b[i - 1u] == 0x67u) == d) {
                want += mod == 1u ? 1u : (mod == 2u || rm == 6u) ? 2u : 0u;
            } else {
                uint32_t r = rm;
                if (rm == 4u && n > 3u) {
                    want++;
                    r = b[i + 3u] & 7u;
                }
                want += mod == 1u ? 1u : (mod == 2u || r == 5u) ? 4u : 0u;
            }
        }
        if (want == n)
            len = n;
    }
    if (!len && b[14] == 0xCDu)
        len = 2;
    if (!len)
        return 0;
    while (len < 12u && (b[15u - len] == 0x66u || b[15u - len] == 0x67u ||
                         b[15u - len] == 0x26u || b[15u - len] == 0x2Eu ||
                         b[15u - len] == 0x36u || b[15u - len] == 0x3Eu ||
                         (b[15u - len] & 0xFEu) == 0x64u))
        len++;
    if (fault_at(cpu, vec, cpu->pmode_err, base + was - len) == 1)
        return 1;
    cpu->eip = was;
    return 0;
}

/*
 * POP Sreg in protected mode, whole: the pop, the descriptor load, and -- on a
 * descriptor fault -- DELIVERY of that fault through the IDT instead of ending
 * the guest.
 *
 * DOS/16M (DOS/4GW) returns from every reflected interrupt with `pop ds / pop
 * es / pop fs / pop gs`, and its own #GP handler is what copes on silicon when
 * one of those selectors was freed while the interrupt ran. A fault restarts
 * the instruction, so nothing may have moved: the pop is undone and the frame
 * carries the POP's own EIP. `seg` 4/5 are the two-byte 0F A1 / 0F A9 forms;
 * a prefixed POP Sreg would restart one byte late, which no extender code we
 * have seen does. Cold, and out of ITCM and RAM_EMU both: it runs a few
 * hundred times a second under DOS/16M.
 * Returns 0 loaded, 1 fault delivered (resume at cpu->eip), 2 exit.
 */
X86_UC_TEXT(x86_pmode_pop_sreg)
int x86_pmode_pop_sreg(X86CPUState *cpu, uint32_t seg, uint32_t width,
                       uint32_t lin_after)
{
    uint32_t sel, vec, err;
    int rc = stack_pop(cpu, &sel, width);
    if (rc)
        return 2;
    if (!x86_pmode_load_seg(cpu, seg, sel & 0xFFFFu)) {
        /* The SS interrupt shadow, as L(SET_SREG_PMODE) does it. */
        if (seg == X86_CPU_SEG_SS && cpu->pit_counter == 1u)
            cpu->pit_counter = 2u;
        return 0;
    }
    vec = cpu->pmode_excp;
    err = cpu->pmode_err;
    {
        uint32_t mask = ss_mask(cpu), esp = cpu->regs[4];
        cpu->regs[4] = (esp & ~mask) | ((esp - width) & mask);
    }
    if (vec != EX_GP && vec != EX_NP && vec != EX_SS)
        return 2;
    return fault_at(cpu, vec, err, lin_after - (seg >= 4u ? 2u : 1u));
}

/*
 * MOV Sreg in protected mode, whole: the load, and on a descriptor fault the
 * DELIVERY of that fault through the IDT with EIP on the instruction -- what
 * x86_pmode_pop_sreg does for POP. Before this a MOV Sreg fault ended the
 * guest, which is wrong on silicon and fatal under Borland's RTM: its own code
 * runs in protected mode with REAL-MODE paragraphs still in its far-function
 * prologues (`mov ax,135Fh / ... / mov ds,ax`, the MZ relocation of 0DD7h),
 * and its #GP handler turns each into a selector on first use and restarts.
 * Also LES/LDS/LSS/LFS/LGS (L(LOAD_FAR_PTR)), which Borland's RTM faults on
 * by design: it hands out NOT-PRESENT selectors and loads each segment from
 * its #NP handler on first use. The restart point is the LINEAR address one
 * past the opcode the handler stored (linear, because a pager fault in the
 * operand fetch can move the code frame and re-point code_k), less the
 * opcode, less a segment override if one was in force (R6 != R8 at entry). LES and
 * kin record the operand size too, so that a 66h counts; a lone 67h does not, and a
 * MOV Sreg after a 66h restarts without it, which is the same instruction.
 * Returns 0 loaded, 1 fault delivered (resume at cpu->eip), 2 exit.
 */
PM_COLD(mov_sreg_fault)
static int mov_sreg_fault(X86CPUState *cpu)
{
    const uint32_t vec = cpu->pmode_excp, err = cpu->pmode_err;
    uint32_t start;

    if (vec != EX_GP && vec != EX_NP && vec != EX_SS)
        return 2;
    const uint32_t ovr = cpu->sreg_r6 != (uint32_t)(uintptr_t)cpu ? 1u : 0u;
    if (cpu->sreg_ip & 0x40000000u) {   /* LES and kin: bit 31 is a 16-bit operand */
        const uint32_t d = (cpu->segs[X86_CPU_SEG_CS].flags & X86_DESC_D_FLAG) != 0;
        uint32_t left = ovr + ((cpu->sreg_ip >> 31) == d);
        uint8_t b;
        start = cpu->sreg_ip & 0x3FFFFFFFu;
        for (uint32_t at = start; left && start - at < 4u; ) {
            if (x86_guest_copy_out(&b, --at, 1) != 1)
                break;
            if (b != 0x67u) {           /* one of those there must be; a 67h only between */
                left--;
                start = at;
            }
        }
    } else {
        start = cpu->sreg_ip - 1u - ovr;
    }
    return fault_at(cpu, vec, err, start);
}

X86_UC_TEXT(x86_pmode_mov_sreg)
int x86_pmode_mov_sreg(X86CPUState *cpu, uint32_t seg, uint32_t sel)
{
    if (x86_pmode_load_seg(cpu, seg, sel & 0xFFFFu))
        return mov_sreg_fault(cpu);
    /* The SS interrupt shadow, as L(SET_SREG_PMODE) does it. */
    if (seg == X86_CPU_SEG_SS && cpu->pit_counter == 1u)
        cpu->pit_counter = 2u;
    return 0;
}

/*
 * A far transfer's CS load faulted (L(SET_SREG_PMODE), CS): put ESP back to
 * what it was before the RETF popped or the CALL pushed, EIP on the opcode,
 * and deliver -- the CPU's own restartable fault. Borland's RTM marks the
 * application's code segments NOT PRESENT and loads each from its #NP handler
 * on the first far transfer into it; ending the guest there stopped Jazz
 * Jackrabbit on its own entry point. FF /3 and /5 record no restart point
 * (sreg_ip = 0) and still exit. Returns 1 delivered, 2 exit.
 */

/* CALL ptr16:v (9A) through a call gate, in the ring it is in: the return address is
   the one the handler had pushed, in its operand size, and goes back in the gate's.
   One into an inner ring (parameters, the TSS's stack) is not built: it faults. */
static int call_gate(X86CPUState *cpu, uint32_t sel, uint32_t ip)
{
    const uint32_t width = (cpu->sreg_esp - cpu->regs[4]) >> 1, esp = cpu->regs[4];
    uint32_t w1, w2, f, t, eip, cs;
    uint8_t op;

    if ((width != 2u && width != 4u) || x86_guest_copy_out(&op, ip, 1) != 1 || op != 0x9Au ||
        read_desc(cpu, sel, &w1, &w2))
        return 0;
    f = desc_flags(w2);
    t = X86_DESC_TYPE(f);
    if ((f & X86_DESC_S_FLAG) || (t != 4u && t != 12u) || !(f & X86_DESC_P_FLAG) ||
        X86_DESC_DPL(f) < (cpu->cpl & 3u))
        return 0;
    if (stack_pop(cpu, &eip, width) || stack_pop(cpu, &cs, width) ||
        stack_push(cpu, cs, t == 12u ? 4u : 2u) || stack_push(cpu, eip, t == 12u ? 4u : 2u) ||
        x86_pmode_load_seg(cpu, X86_CPU_SEG_CS, ((w1 >> 16) & 0xFFFCu) | (cpu->cpl & 3u))) {
        cpu->regs[4] = esp;
        return 0;
    }
    cpu->eip = (w1 & 0xFFFFu) | (t == 12u ? w2 & 0xFFFF0000u : 0u);
    return 1;
}

PM_COLD(x86_pmode_far_fault)
int x86_pmode_far_fault(X86CPUState *cpu)
{
    uint32_t vec = cpu->pmode_excp, err = cpu->pmode_err, ip = cpu->sreg_ip;

    if (!ip || (vec != EX_GP && vec != EX_NP && vec != EX_SS))
        return 2;
    cpu->sreg_ip = 0;
    if (vec == EX_GP && call_gate(cpu, err, ip))
        return 1;
    /* A 66h before it: by the selector of a JMP or CALL, or by what a RETF popped. */
    {
        const uint32_t w = (cpu->segs[X86_CPU_SEG_CS].flags & X86_DESC_D_FLAG) ? 2u : 4u;
        uint8_t b[8];
        if (x86_guest_copy_out(b, ip - 1u, 8) == 8 && b[0] == 0x66u &&
            (b[1] == 0x9Au || b[1] == 0xEAu
                 ? ((b[2u + w] | (uint32_t)b[3u + w] << 8) & 0xFFFCu) == err
                 : cpu->regs[4] - cpu->sreg_esp - (b[1] == 0xCAu ? b[2] | (uint32_t)b[3] << 8 : 0u)
                       == 2u * w))
            ip--;
    }
    cpu->regs[4] = cpu->sreg_esp;
    return fault_at(cpu, vec, err, ip);
}

/*
 * #GP(0) on a ONE-BYTE privileged instruction -- HLT, CLI, STI -- executed
 * above the ring that may: DELIVERED through the IDT with EIP on the
 * instruction, as the CPU does, instead of ending the guest.
 *
 * This is not an error path for a DPMI host, it is its calling convention:
 * Borland's DPMI16BI hands its ring-3 client entry points that are a bare HLT
 * followed by data words, and its #GP handler reads CS:EIP, finds the F4 and
 * dispatches on the words after it. Under DOS/4GW everything runs at ring 0,
 * so nothing reached this before.
 * `lin_after` is the linear EIP past the opcode (EIP_GET). A prefixed HLT
 * would restart one byte late; no code we have seen prefixes one.
 * Returns 1 delivered (resume at cpu->eip), 2 undeliverable.
 */
PM_COLD(x86_pmode_priv_fault)
int x86_pmode_priv_fault(X86CPUState *cpu, uint32_t lin_after)
{
    return fault_at(cpu, EX_GP, 0, lin_after - 1u);
}

volatile uint32_t x86_v86_entries;
volatile uint32_t x86_v86_ints;

static void seg_real(X86CPUSeg *s, uint32_t sel)
{
    s->sel = (uint16_t)sel;
    s->base = (sel & 0xFFFFu) << 4;
    s->limit = 0xFFFFu;
    s->flags = 0;                   /* the real-mode cache: no rights, D=0 */
}

static int iret_to_v86(X86CPUState *cpu, uint32_t n_eip, uint32_t n_cs,
                       uint32_t n_flags, uint32_t saved_esp)
{
    uint32_t v[6];                  /* ESP SS ES DS FS GS */
    static const uint8_t segs[5] = { X86_CPU_SEG_SS, X86_CPU_SEG_ES,
                                     X86_CPU_SEG_DS, X86_CPU_SEG_FS,
                                     X86_CPU_SEG_GS };
    for (unsigned i = 0; i < 6; i++) {
        int rc = stack_pop(cpu, &v[i], 4u);
        if (rc) {
            cpu->regs[4] = saved_esp;
            return rc;
        }
    }
    /* ---- COMMIT POINT --------------------------------------------------- */
    seg_real(&cpu->segs[X86_CPU_SEG_CS], n_cs);
    for (unsigned i = 0; i < 5; i++)
        seg_real(&cpu->segs[segs[i]], v[i + 1]);
    cpu->regs[4] = v[0];
    cpu->eip = n_eip & 0xFFFFu;
    cpu->eflags = (n_flags | FLAGS_FIXED) & ~FLAG_VM;
    cpu->cpl = 3;
    cpu->cr0 &= ~1u;                /* V86 runs as real mode; see v86 */
    cpu->v86 = 1;
    x86_pmode_sync_mode(cpu);
    x86_v86_entries++;
    return 0;
}

/*
 * An interrupt or exception in V86 mode goes back to protected mode through
 * the IDT, to a ring-0 handler, on the TSS's ring-0 stack, with the V86 frame
 * (x86_pmode_int_gate builds it while cpu->v86 is set).
 *
 * INT n, INT3 and INTO are IOPL-sensitive: below IOPL 3 they are #GP(0) with
 * EIP ON the instruction, which is how a V86 monitor finds out which INT the
 * guest wanted -- SETSOUND's reads the byte at CS:IP, reflects CD nn through
 * the real-mode IVT and treats CD FE / CD FF as "return to protected mode".
 * At IOPL 3 they go through the gate, whose DPL below 3 is the same #GP, with
 * the IDT error code.
 *
 * `op` is the opcode the interrupt came from (CD, CC, CE), 0x100 for a
 * hardware IRQ, anything else for an exception raised by the instruction.
 */
int x86_v86_int(X86CPUState *cpu, uint32_t vec, uint32_t op)
{
    uint32_t soft = op == 0xCDu || op == 0xCCu || op == 0xCEu;
    uint32_t start = cpu->eip - (op == 0xCDu ? 2u : 1u);
    uint32_t flags = 0, err = 0;
    int rc;

    x86_v86_ints++;
    cpu->cr0 |= 1u;
    cpu->cpl = 3;
    if (soft) {
        if (((cpu->eflags >> 12) & 3u) < 3u) {
            vec = EX_GP;
            flags = X86_INT_HAS_ERROR;
            cpu->eip = start & 0xFFFFu;
        } else {
            flags = X86_INT_SOFTWARE;
        }
    } else if (op != 0x100u) {
        if (vec == 8u || (vec >= 10u && vec <= 14u) || vec == 17u)
            flags = X86_INT_HAS_ERROR;
    }
    rc = x86_pmode_int_gate(cpu, vec, flags, err);
    if (rc && soft && (flags & X86_INT_SOFTWARE) && rc == EX_GP) {
        /* The gate refused the INT (DPL below 3): that #GP is delivered with
           EIP back on the instruction. */
        err = cpu->pmode_err;
        cpu->eip = start & 0xFFFFu;
        rc = x86_pmode_int_gate(cpu, EX_GP, X86_INT_HAS_ERROR, err);
    }
    if (rc) {
        cpu->cr0 &= ~1u;            /* still in V86: the guest stops here */
        return 1;
    }
    return 0;
}

/* L(INT_PMODE)'s one call: INT n / INT3 / INTO, an exception the assembly
   raised, or an IRQ -- through the gate as a software interrupt, which is what
   that path has always done in protected mode, or out of V86 mode. */
/*
 * ONE TIMER TICK AT A TIME. A protected-mode IRQ 0 handler is not interrupted
 * by the next IRQ 0 until it has returned to what it interrupted: the arm
 * (src/main.c) marks the tick, its delivery here records CS:EIP:ESP of the
 * interrupted code, and the IRET that restores exactly that frame clears it.
 * On a real machine the handler is a sliver of the period and this never
 * comes up; here an extender's reflection with INT 33h calls inside runs
 * thousands of instructions with IF set, and Simon the Sorcerer 2's
 * calibration loop -- which waits for the counter its hook advances to reach
 * one exact value -- saw two ticks land inside one handler and waited for
 * good. The arm side bounds the hold, so a handler that never comes back
 * that way cannot stop the clock.
 */
volatile uint32_t x86_tick_ctx_active;  /* a PM tick handler is still running */
volatile uint32_t x86_tick_arm_mark;    /* the next IRQ delivered is the tick */
static uint32_t tick_ctx_cs, tick_ctx_eip, tick_ctx_esp;

int x86_pmode_int_entry(X86CPUState *cpu, uint32_t vec, uint32_t op)
{
    if (op == 0x100u && x86_tick_arm_mark) {
        x86_tick_arm_mark = 0;
        if (!cpu->v86) {
            tick_ctx_cs = cpu->segs[X86_CPU_SEG_CS].sel;
            tick_ctx_eip = cpu->eip;
            tick_ctx_esp = cpu->regs[4];
            x86_tick_ctx_active = 1;
        }
    }
    if (cpu->v86)
        return x86_v86_int(cpu, vec, op);
    return x86_pmode_int_gate(cpu, vec, X86_INT_SOFTWARE, 0);
}

static int iret_go(X86CPUState *cpu, uint32_t op32)
{
    uint32_t width = op32 ? 4u : 2u;
    uint32_t n_eip, n_cs, n_flags, w1, w2, cflags, ctype, cdpl, rpl, cpl;
    uint32_t saved_esp = cpu->regs[4];
    uint32_t mask;
    int rc;

    cpl = cpu->cpl & 3u;

    rc = stack_pop(cpu, &n_eip, width);
    if (rc)
        return rc;
    rc = stack_pop(cpu, &n_cs, width);
    if (rc)
        return rc;
    rc = stack_pop(cpu, &n_flags, width);
    if (rc)
        return rc;
    n_cs &= 0xFFFFu;

    /* A 16-bit IRET restores only the LOW HALF of EFLAGS, and the high half is
       CARRIED OVER rather than zeroed: `n_flags |= (reg_flags & 0xffff0000)`
       (src/cpu/cpu.cpp:1683). The assembly's `POP_V R11` zeroed it, which is
       harmless in real mode -- nothing lives up there -- and is not once a
       guest is in protected mode, where VM and AC do. */
    if (!op32)
        n_flags = (n_flags & 0xFFFFu) | (cpu->eflags & 0xFFFF0000u);

    /* Everything from here can fault, and ESP must then read as it did before
       the instruction: the three pops above are SPECULATIVE until the CS is
       known good. DOSBox-X restores `orig_esp` on its fault path
       (src/cpu/cpu.cpp:1520) for the same reason. */
    /* A return to VIRTUAL-8086 mode: only a 32-bit IRET at CPL 0 can set VM
       (above CPL 0 the bit is simply not taken). The frame has ESP, SS, ES,
       DS, FS and GS above the usual three, and every one is a real-mode
       paragraph. FrontLine Design's SETSOUND.EXE (Pinball Fantasies Deluxe,
       F3) enters V86 this way to call DOS. */
    if ((n_flags & FLAG_VM) && cpl == 0 && op32)
        return iret_to_v86(cpu, n_eip, n_cs, n_flags, saved_esp);
    n_flags &= ~FLAG_VM;
    if (SEL_IS_NULL(n_cs)) {
        cpu->regs[4] = saved_esp;
        return fault(cpu, EX_GP, 0);        /* cpu.cpp:1697 */
    }

    rpl = n_cs & 3u;
    /* An IRET may return to the SAME or an OUTER ring, never an inner one:
       `n_cs_rpl < cpu.cpl` is #GP (src/cpu/cpu.cpp:1704). */
    if (rpl < cpl) {
        cpu->regs[4] = saved_esp;
        return fault(cpu, EX_GP, SEL_ERR(n_cs));
    }
    /* An OUTER-ring return pops SS:ESP as well: the frame an inner-level
       interrupt built (x86_pmode_int_gate), or the one a DPMI host builds by
       hand to start its ring-3 client. The SS is checked here, against the
       ring being RETURNED TO, before anything is committed. */
    uint32_t n_esp = 0, n_ss = 0;
    if (rpl > cpl) {
        rc = stack_pop(cpu, &n_esp, width);
        if (!rc)
            rc = stack_pop(cpu, &n_ss, width);
        if (rc) {
            cpu->regs[4] = saved_esp;
            return rc;
        }
        n_ss &= 0xFFFFu;
        rc = ss_ok_for(cpu, n_ss, rpl, EX_GP);
        if (rc) {
            cpu->regs[4] = saved_esp;
            return rc;
        }
    }

    rc = read_desc(cpu, n_cs, &w1, &w2);
    if (rc) {
        cpu->regs[4] = saved_esp;
        return rc;
    }
    cflags = desc_flags(w2);
    ctype = X86_DESC_TYPE(cflags);
    cdpl = X86_DESC_DPL(cflags);

    /* The type rules here are IRET's OWN and they are not the ones
       L(SET_SREG)'s CS arm applies -- that arm checks only "is it code" and
       "is it present", which is right for a far JMP and too loose for a
       return. A NON-CONFORMING target must have DPL == RPL; a CONFORMING one
       must have DPL <= RPL (src/cpu/cpu.cpp:1710-1721). */
    if (!(cflags & X86_DESC_S_FLAG) || !(ctype & X86_TYPE_CODE)) {
        cpu->regs[4] = saved_esp;
        return fault(cpu, EX_GP, SEL_ERR(n_cs));
    }
    if (!NEGCTL(16)) {
        if (ctype & X86_TYPE_CODE_CONF) {
            if (cdpl > rpl) {
                cpu->regs[4] = saved_esp;
                return fault(cpu, EX_GP, SEL_ERR(n_cs));
            }
        } else if (cdpl != rpl) {
            cpu->regs[4] = saved_esp;
            return fault(cpu, EX_GP, SEL_ERR(n_cs));
        }
    }
    if (!(cflags & X86_DESC_P_FLAG)) {
        cpu->regs[4] = saved_esp;
        return fault(cpu, EX_NP, SEL_ERR(n_cs));
    }

    /* ---- COMMIT POINT --------------------------------------------------- */
    rc = x86_pmode_load_seg(cpu, X86_CPU_SEG_CS, n_cs);
    if (rc) {
        cpu->regs[4] = saved_esp;
        return rc;
    }
    cpu->eip = op32 ? n_eip : (n_eip & 0xFFFFu);

    /* WHICH POPPED FLAG BITS ARE ALLOWED TO TAKE EFFECT. At CPL 0 all of them;
       above it IOPL is protected, and IF is protected once CPL exceeds IOPL.
       DOSBox-X expresses it as FMASK_ALL vs FMASK_NORMAL|FLAG_NT
       (src/cpu/cpu.cpp:1739). We are same-privilege, so CPL has not changed --
       the mask is DERIVED rather than assumed anyway, because "it is always 0
       here" is exactly the assumption that later hands a ring-3 IRET IOPL 3. */
    mask = 0xFFFFFFFFu;
    if (cpl != 0) {
        mask &= ~FLAG_IOPL;
        if (cpl > ((cpu->eflags >> 12) & 3u))
            mask &= ~FLAG_IF;
    }
    cpu->eflags = ((cpu->eflags & ~mask) | (n_flags & mask) | FLAGS_FIXED)
                  & ~FLAG_VM;

    if (rpl > cpl) {
        /* CPL is already the outer ring (the CS load set it), which is the
           ring SS was checked against above. */
        rc = x86_pmode_load_seg(cpu, X86_CPU_SEG_SS, n_ss);
        if (rc)
            return rc;
        if (cpu->segs[X86_CPU_SEG_SS].flags & X86_DESC_D_FLAG)
            cpu->regs[4] = n_esp;
        else
            cpu->regs[4] = (cpu->regs[4] & 0xFFFF0000u) | (n_esp & 0xFFFFu);
        /* A data register the outer ring may not use is NULLED, so ring 3
           cannot keep a ring-0 selector the handler left loaded: a data or
           non-conforming code segment with DPL below the new CPL. */
        static const uint8_t dsegs[4] = { 0, 3, 4, 5 };   /* ES DS FS GS */
        for (unsigned i = 0; i < 4; i++) {
            X86CPUSeg *d = &cpu->segs[dsegs[i]];
            uint32_t df = d->flags, dt = X86_DESC_TYPE(df);
            if (!(df & X86_DESC_P_FLAG))
                continue;
            if ((dt & X86_TYPE_CODE) && (dt & X86_TYPE_CODE_CONF))
                continue;
            if (X86_DESC_DPL(df) < rpl) {
                d->sel = 0;
                d->base = 0;
                d->limit = 0;
                d->flags = 0;
            }
        }
        x86_pmode_ring_out++;
    }

    x86_pmode_irets++;
    if (x86_tick_ctx_active && cpu->segs[X86_CPU_SEG_CS].sel == tick_ctx_cs
        && cpu->eip == tick_ctx_eip && cpu->regs[4] == tick_ctx_esp)
        x86_tick_ctx_active = 0;
    EVR('I', cpu->segs[X86_CPU_SEG_CS].sel, cpu->eip | (cpu->eflags & 0x200u ? 0x80000000u : 0));
    return 0;
}

/* IRET, whole: a frame that cannot be returned through is the guest's own fault,
   with ESP as it was and EIP on the instruction. `lin_after` is the linear EIP past
   the opcode; a 66h before it is known by the width not being the segment's.
   Returns 0 to go on at cpu->eip, or the vector when nobody takes it. */
PM_COLD(iret_fault)
static int iret_fault(X86CPUState *cpu, uint32_t op32, uint32_t lin_after, int rc,
                      uint32_t csf)
{
    const uint32_t d = (csf & X86_DESC_D_FLAG) != 0;

    if (rc != EX_GP && rc != EX_NP && rc != EX_SS)
        return rc;
    return fault_at(cpu, (uint32_t)rc, cpu->pmode_err,
                    lin_after - 1u - (d != (op32 != 0))) == 1 ? 0 : rc;
}

/* In RAM_EMU, cached: DOS/4GW comes through here on every interrupt. */
int x86_pmode_iret(X86CPUState *cpu, uint32_t op32, uint32_t lin_after)
{
    const uint32_t csf = cpu->segs[X86_CPU_SEG_CS].flags;   /* the IRET's own CS */
    const int rc = iret_go(cpu, op32);

    return rc ? iret_fault(cpu, op32, lin_after, rc, csf) : 0;
}

/* ===========================================================================
 * THE DESCRIPTOR-INSPECTION INSTRUCTIONS: LAR, LSL, VERR, VERW, STR, LTR.
 * ===========================================================================
 *
 * WHY THESE AND NOT THE REST OF PROTECTED MODE. A static scan of DOS4GW.EXE
 * (scripts/opcode_demand.py) counted what the extender actually contains:
 * 58 LAR sites, 28 LSL, 5 CLTS, 5 STR and 2 LTR -- every one of which reached
 * .exit_loop before this. The same scan settled the far larger question: the
 * extender's IDT template is 256 entries and EVERY ONE IS DPL 0, and no DPL 3
 * CODE descriptor is built anywhere in the image, so ring-3 code could not
 * issue INT 21h at all. DOS/4GW RUNS ENTIRELY AT CPL 0. Call gates, TSS stack
 * switches, task switches and IRET-across-privilege are therefore NOT BUILT
 * and are not stubbed -- about 1,225 lines that measurement deleted rather
 * than deferred.
 *
 * THE TSS IS THE PART THAT LOOKS LIKE EVIDENCE AND IS NOT. An `LTR` at
 * +0x476e is real, and a TSS at DPL 0 is needed for SS0:ESP0 and the I/O
 * permission bitmap whether or not a ring ever changes. So the task register
 * is LOADED AND STORED and its descriptor is VALIDATED AS A TSS -- and no task
 * switch is implemented, because nothing has asked for one.
 *
 * THE RULES ARE DOSBox-X's, cited per check: CPU_LAR (src/cpu/cpu.cpp:2809),
 * CPU_LSL (:2861), CPU_VERR (:2904), CPU_VERW (:2937), CPU_LTR (:2452),
 * CPU_STR (:2441). tiny386 is not the authority here for the reason it is not
 * anywhere else in this file, and the permitted-type lists below are the
 * concrete case: "any present descriptor" is the intuitive rule and it is
 * wrong in both directions -- an interrupt gate is present and is NOT
 * accessible to LAR, and a not-present descriptor IS accessible to it (LAR
 * reads the access-rights byte, whose whole point is to report P).
 */

/* DOSBox-X's Descriptor::Type() is FIVE bits with S in bit 4 (include/cpu.h:
 * DESC_LDT 0x02 is a system type, DESC_DATA_EU_RO_NA 0x10 the first non-system
 * one). Our flags packing keeps S as its own bit, so the two are reconciled
 * here, ONCE, rather than at every case below -- which is what lets the type
 * lists be quoted from cpu.cpp as literal numbers and checked by eye. */
static uint32_t desc_type5(uint32_t flags)
{
    return X86_DESC_TYPE(flags) | ((flags & X86_DESC_S_FLAG) ? 0x10u : 0u);
}

/* The SYSTEM types (5-bit type < 0x10) each instruction admits, as a bitmask
 * over the low type nibble. Read them against cpu.cpp's case lists:
 *
 *   LAR (:2820-2853)  LDT 2, task gate 5, TSS 1/3/9/B, call gates 4/C.
 *                     The four INT/TRAP gates 6/7/E/F fall to an explicit
 *                     `SETFLAGBIT(ZF,false)` arm of their own (:2824), and
 *                     0, 8 and D are invalid types.
 *   LSL (:2872-2896)  LDT 2 and the four TSS types only. Every GATE is out,
 *                     call gates included -- a gate has no limit to load, and
 *                     this is the ONE place LAR and LSL differ.
 */
#define LAR_SYS_TYPES  0x1A3Eu   /* 1,2,3,4,5,9,B,C */
#define LSL_SYS_TYPES  0x0A0Eu   /* 1,2,3,9,B       */

/*
 * The privilege test LAR, LSL, VERR and VERW all share:
 * `desc.DPL() < cpu.cpl || desc.DPL() < rpl` clears ZF (cpu.cpp:2846, :2889,
 * :2925, :2951). It is the same predicate as the data-segment load's
 * DPL >= max(CPL,RPL), which is why it is written the same way here.
 *
 * A CONFORMING CODE SEGMENT IS EXEMPT, and that exemption is not decoration:
 * conforming code is by definition reachable from any privilege level, so
 * DOSBox-X gives types 0x1C-0x1F a case that breaks without testing anything
 * (cpu.cpp:2821-2823). Omitting it would make LAR lie about the one kind of
 * descriptor a protected-mode loader is most likely to ask about.
 */
static int ar_priv_ok(const X86CPUState *cpu, uint32_t dpl, uint32_t rpl)
{
    uint32_t cpl = cpu->cpl & 3u;
    uint32_t need = rpl > cpl ? rpl : cpl;
    if (NEGCTL(18))
        return 1;
    return dpl >= need;
}

/* Shared front half of all four: fetch the descriptor WITHOUT faulting, and
 * apply the type list and the privilege test. Returns 0 (ZF clear) or 1 with
 * w1/w2 filled. `sys_types` is the system-type mask, `seg_ok` a predicate on
 * the 5-bit type for the S=1 half. */
static int ar_common(X86CPUState *cpu, uint32_t sel, uint32_t sys_types,
                     int (*seg_ok)(uint32_t t5), uint32_t *w1, uint32_t *w2)
{
    uint32_t flags, t5, dpl, rpl = sel & 3u;

    /* DOSBox-X tests `selector == 0` literally (cpu.cpp:2811) and lets 1..3
       fall through to GDT entry 0, whose all-zero type reaches the default arm
       and clears ZF anyway. SEL_IS_NULL reaches the same answer one step
       earlier and without a guest-memory read. */
    if (SEL_IS_NULL(sel))
        return 0;
    if (read_desc_raw(cpu, sel, w1, w2))
        return 0;

    flags = desc_flags(*w2);
    t5 = desc_type5(flags);
    dpl = X86_DESC_DPL(flags);

    if (t5 < 0x10u) {                       /* a SYSTEM descriptor */
        if (!((sys_types >> t5) & 1u))
            return 0;
    } else if (!seg_ok(t5)) {
        return 0;
    } else if ((t5 & 0x0Cu) == 0x0Cu) {
        /* Conforming code (0x1C-0x1F): exempt from the privilege test. */
        return 1;
    }
    return ar_priv_ok(cpu, dpl, rpl);
}

/* LAR and LSL admit every code and data type; only their SYSTEM lists differ,
   and the excluded ones are handled by the mask above. */
static int type_any_seg(uint32_t t5) { (void)t5; return 1; }

/* VERR: readable. Data is always readable; code only with its readable bit
   (cpu.cpp:2914-2921 -- DESC_CODE_R_* and the eight data types, everything
   else to the default arm). */
static int type_readable(uint32_t t5)
{
    if (NEGCTL(21))
        return 1;
    if (!(t5 & X86_TYPE_CODE))
        return 1;                            /* any data segment */
    return (t5 & X86_TYPE_READABLE) != 0;
}

/* VERW: WRITABLE DATA ONLY -- cpu.cpp:2947-2949 lists exactly the four
   writable data types and NO code type at all, conforming or not. Code is
   never writable on this architecture, which is the entire distinction
   between VERR and VERW. */
static int type_writable(uint32_t t5)
{
    if (NEGCTL(22))
        return type_readable(t5);
    if (t5 & X86_TYPE_CODE)
        return 0;
    return (t5 & X86_TYPE_WRITABLE) != 0;
}

volatile uint32_t x86_pmode_ars;        /* LAR/LSL/VERR/VERW executed */
volatile uint32_t x86_pmode_ltrs;       /* task registers loaded      */

/*
 * LAR. Returns 1 with *ar set (ZF=1), or 0 (ZF=0) leaving *ar alone --
 * architecturally the destination is UNMODIFIED when ZF comes back clear, and
 * DOSBox-X gets that by writing `ar` only on the success path (cpu.cpp:2856).
 *
 * THE VALUE. DOSBox-X returns `desc.saved.fill[1] & 0x00ffff00` -- the second
 * descriptor dword with its low byte masked off, so the ACCESS byte sits at
 * bits 8-15 and the granularity byte at 16-23. That is the architectural
 * result and it is NOT our flags packing, which puts the access byte at bits
 * 8-15 of a 16-bit word and the granularity byte at 0-7 (docs/14 Sec.4). The
 * two are related by moving one byte, and it is DERIVED from the packing here
 * rather than lifted from w2, so a future change to the packing cannot leave
 * this reading a stale layout: quoting a reference for a BIT INDEX is the
 * mistake docs/14 Sec.3 names, and this is exactly the site it names it for.
 */
PM_COLD(x86_pmode_lar) int x86_pmode_lar(X86CPUState *cpu, uint32_t sel, uint32_t *ar)
{
    uint32_t w1, w2, flags;

    x86_pmode_ars++;
    sel &= 0xFFFFu;
    if (!ar_common(cpu, sel, NEGCTL(19) ? 0xFFFEu : LAR_SYS_TYPES,
                   type_any_seg, &w1, &w2))
        return 0;
    flags = desc_flags(w2);
    *ar = ((flags & 0xFF00u)) | ((flags & 0x00FFu) << 16);
    return 1;
}

/*
 * LSL. The limit is the one the CACHE would hold -- G already applied
 * (cpu.cpp:2898 `desc.GetLimit()`, and GetLimit() is where DOSBox-X applies
 * granularity too). decode_desc is reused rather than the shift rewritten,
 * so negative control 8 grades this arm as well as the load arms.
 */
PM_COLD(x86_pmode_lsl) int x86_pmode_lsl(X86CPUState *cpu, uint32_t sel, uint32_t *limit)
{
    uint32_t w1, w2;
    X86CPUSeg tmp;

    x86_pmode_ars++;
    sel &= 0xFFFFu;
    if (!ar_common(cpu, sel, NEGCTL(20) ? LAR_SYS_TYPES : LSL_SYS_TYPES,
                   type_any_seg, &w1, &w2))
        return 0;
    decode_desc(&tmp, sel, w1, w2);
    *limit = tmp.limit;
    return 1;
}

/* VERR/VERW. `write` selects which. Both are pure predicates -- they touch
   only ZF and never fault (cpu.cpp:2904, :2937). */
PM_COLD(x86_pmode_verrw) int x86_pmode_verrw(X86CPUState *cpu, uint32_t sel, uint32_t write)
{
    uint32_t w1, w2;

    x86_pmode_ars++;
    sel &= 0xFFFFu;
    /* Neither admits ANY system type: both switch statements list only
       segment types and send everything else to their default arm. */
    return ar_common(cpu, sel, 0u,
                     write ? type_writable : type_readable, &w1, &w2);
}

/*
 * LTR. Loads the task register; DOES NOT SWITCH TASKS.
 *
 * The distinction is the whole point. A TSS is needed for SS0:ESP0 and for the
 * I/O permission bitmap, and a protected-mode extender installs one whether or
 * not it ever changes ring -- so an LTR is NOT evidence that a task switch or
 * a privilege change will follow, and DOS4GW's 256 DPL-0 IDT entries say it
 * will not. The register is loaded, the descriptor is validated, and nothing
 * else happens.
 *
 * The rules are CPU_LTR (src/cpu/cpu.cpp:2452-2477):
 *   - a null selector clears the register and is NOT an exception (:2453)
 *   - TI=1, or a descriptor that will not read, is #GP(sel) (:2457)
 *   - the type must be an AVAILABLE TSS, 286 (1) or 386 (9). A BUSY one
 *     (3 or 0xB) is #GP -- that is what stops a task being entered twice --
 *     and so is everything else (:2470-2474, the else arm)
 *   - not present is #NP(sel) (:2464)
 *   - and on success the descriptor is marked BUSY IN GUEST MEMORY
 *     (:2467-2468, SetBusy + SaveSelector)
 *
 * The busy write-back is a one-byte store into the descriptor's access byte.
 * It is done because it is architectural and because a loader that reads its
 * own GDT back -- which is exactly the kind of thing a protected-mode extender
 * does -- would otherwise see a TSS it believes it installed still marked
 * available. It cannot straddle a granule: it is one byte.
 */
PM_COLD(x86_pmode_ltr) int x86_pmode_ltr(X86CPUState *cpu, uint32_t sel)
{
    uint32_t w1, w2, flags, type;
    X86CPUSeg tmp;
    uint8_t busy;

    sel &= 0xFFFFu;
    if (SEL_IS_NULL(sel)) {
        cpu->tr_sel = sel;
        cpu->tr_base = 0;
        cpu->tr_limit = 0;
        return 0;
    }
    /* A TSS descriptor always lives in the GDT, exactly as an LDT one does. */
    if (sel & 4u)
        return fault(cpu, EX_GP, SEL_ERR(sel));

    if (read_desc(cpu, sel, &w1, &w2))
        return EX_GP;

    flags = desc_flags(w2);
    type = X86_DESC_TYPE(flags);
    if (!NEGCTL(17) && ((flags & X86_DESC_S_FLAG) ||
                        (type != 0x1u && type != 0x9u)))
        return fault(cpu, EX_GP, SEL_ERR(sel));
    if (!(flags & X86_DESC_P_FLAG))
        return fault(cpu, EX_NP, SEL_ERR(sel));

    decode_desc(&tmp, sel, w1, w2);
    cpu->tr_sel = sel;
    cpu->tr_base = tmp.base;
    cpu->tr_limit = tmp.limit;

    /* Mark it busy: access byte, bit 1 of the type nibble. The byte is taken
       from w2 rather than rebuilt out of `flags`, because a rebuild would be a
       second decoder of the packing and those are what drift. */
    busy = (uint8_t)(((w2 >> 8) & 0xFFu) | 0x2u);
    x86_guest_copy_in(cpu->gdt_base + (sel & 0xFFF8u) + 5u, &busy, 1);
    x86_pmode_ltrs++;
    return 0;
}

/* ARPL Ew,Gw: the destination's RPL is raised to the source's. `lin` is the operand's
   address when it is memory. Returns ZF, or 2 when there is no such memory. */
PM_COLD(x86_pmode_arpl)
uint32_t x86_pmode_arpl(X86CPUState *cpu, uint32_t modrm, uint32_t lin)
{
    const uint32_t src = cpu->regs[(modrm >> 3) & 7u] & 3u, reg = modrm >= 0xC0u;
    uint16_t v = (uint16_t)cpu->regs[modrm & 7u];

    if (!reg && x86_guest_copy_out(&v, lin, 2) != 2)
        return 2;
    if ((v & 3u) >= src)
        return 0;
    v = (uint16_t)((v & ~3u) | src);
    if (reg)
        memcpy(&cpu->regs[modrm & 7u], &v, 2);
    else if (x86_guest_copy_in(lin, &v, 2) != 2)
        return 2;
    return 1;
}
