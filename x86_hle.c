/*
 * HLE service dispatch.
 *
 * A guest reaches us by executing 0F 0B nn. The loader plants a three-byte
 * stub -- 0F 0B nn followed by IRET -- for each serviced vector and points the
 * IVT at it, so a program that hooks INT 21h and chains to the previous vector
 * still ends up here, and one that replaces it takes over cleanly. Nothing in
 * the guest has to cooperate.
 *
 * The split matters for protected mode later. The hypercall itself is
 * mode-independent: 0F 0B is #UD on every x86 since the 286, in both modes,
 * and it is not a vector, so no mode switch can alias it. Only the PLANTING is
 * real-mode -- protected mode would install the same stubs through the IDT --
 * so the services below never need to change.
 */
#include <stdint.h>
#include <string.h>

#include "cutils.h"
#include "x86_cpu.h"
#include "x86_mod.h"
#include "x86_probe.h"
#include "x86_xms.h"
#include "x86_modules.h"

uint8_t x86_mod_xms = 1, x86_mod_fpu = 1, x86_mod_sb = 1, x86_mod_ems = 1, x86_mod_cd = 1;
uint8_t x86_mod_jit;            /* 0 until a title asks for it (mods_claim) */
#include "x86_cd.h"
#include "x86_ems.h"
#include "x86_mouse.h"
#include "font8x8.h"

/* Guest register accessors. The 8086 register file is 16-bit halves of the
   32-bit slots; naming them keeps the service code readable. */
#define GR(n)     (cpu_state_ptr->regs[n])
#define AX        ((uint16_t)GR(0))
#define BX        ((uint16_t)GR(3))
#define CX        ((uint16_t)GR(1))
#define DX        ((uint16_t)GR(2))
#define AH        ((uint8_t)(GR(0) >> 8))
#define AL        ((uint8_t)GR(0))

void x86_set_ax(uint16_t v) { GR(0) = (GR(0) & 0xFFFF0000u) | v; }
void x86_set_bx(uint16_t v) { GR(3) = (GR(3) & 0xFFFF0000u) | v; }
void x86_set_cx(uint16_t v) { GR(1) = (GR(1) & 0xFFFF0000u) | v; }

/*
 * `[dos] mscdex = true` (X86_SET_MSCDEX): MSCDEX is "there", with one drive,
 * D:, and no disc behind it -- the CD module (x86_cd.c) is not loaded, so it
 * costs the title none of its memory. Pinball Mania asks AX=1500h and nothing
 * else; the Pinball Fantasies Deluxe menu around it also sends device
 * requests (AX=1510h) and REPEATS one that comes back with the error bit, so
 * every request is "done", with nothing filled in, except a READ, which is
 * "drive not ready". Cold: in RAM_UC.
 */
#define MSCDEX_STUB_LETTER 3u                       /* D: */
X86_UC_BSS(x86_mscdex_stub_on) uint8_t x86_mscdex_stub_on;   /* set from the .cfg (src/main.c) */
X86_UC_TEXT(mscdex_stub) static int mscdex_stub(void)
{
    const uint8_t al = (uint8_t)GR(0);
    const uint16_t cx = (uint16_t)GR(1);
    const uint32_t es_bx = cpu_state_ptr->segs[0].base + (uint16_t)GR(3);

    switch (al) {
    case 0x00:                                      /* installed: one drive, D: */
        x86_set_bx(1);
        x86_set_cx(MSCDEX_STUB_LETTER);
        break;
    case 0x0B:                                      /* is CX a CD drive? */
        x86_set_ax(cx == MSCDEX_STUB_LETTER ? 0x5AD8u : 0u);
        x86_set_bx(0xADADu);
        break;
    case 0x0C:                                      /* version 2.21 */
        x86_set_bx(0x0215u);
        break;
    case 0x0D: {                                    /* drive letters */
        const uint8_t d = MSCDEX_STUB_LETTER;
        x86_guest_copy_in(es_bx, &d, 1);
        break;
    }
    case 0x10: {                                    /* device request */
        uint8_t h[0x14];
        memset(h, 0, sizeof(h));
        x86_guest_copy_out(h, es_bx, sizeof(h));
        const uint8_t cmd = h[2];
        const uint16_t st = cx != MSCDEX_STUB_LETTER ? 0x810Fu        /* invalid drive */
                          : (cmd == 128u || cmd == 130u) ? 0x8102u   /* READ: not ready */
                          : 0x0100u;                                 /* done */
        /* IOCTL input: the disc has ONE track. "Tracks 0 to 0" is not an
           empty disc to the Deluxe menu: it counts the table down from 0, and
           255 eight-byte entries went over its own data, its stack and the
           next MCB -- every later EXEC and AH=48h then failed with error 8
           (console, 2026-12-08). Track 1 at 00:02:00, data; lead-out at 04:00:00. */
        if (st == 0x0100u && cmd == 3u) {
            const uint32_t xfer = ((uint32_t)(h[0x10] | (h[0x11] << 8)) << 4)
                                + (uint16_t)(h[0x0E] | (h[0x0F] << 8));
            uint8_t cb[8];
            memset(cb, 0, sizeof(cb));
            x86_guest_copy_out(cb, xfer, 1);
            if (cb[0] == 10u) {                     /* audio disk info */
                cb[1] = 1; cb[2] = 1;
                cb[5] = 4;                          /* lead-out: frame cb[3], s cb[4], min cb[5] */
                x86_guest_copy_in(xfer, cb, 7);
            } else if (cb[0] == 11u) {              /* audio track info */
                cb[3] = 2;                          /* 00:02:00: frame cb[2], s cb[3], min cb[4] */
                cb[6] = 0x40;                       /* data track */
                x86_guest_copy_in(xfer + 2u, cb + 2, 5);
            }
        }
        const uint8_t s2[2] = { (uint8_t)st, (uint8_t)(st >> 8) };
        x86_guest_copy_in(es_bx + 3u, s2, 2);
        break;
    }
    default:                                        /* everything else: no such drive */
        x86_set_ax(0x000Fu);
        x86_hle_set_cf(1);
        break;
    }
    return 1;
}
void x86_set_dx(uint16_t v) { GR(2) = (GR(2) & 0xFFFF0000u) | v; }
void x86_set_al(uint8_t v)  { GR(0) = (GR(0) & 0xFFFFFF00u) | v; }
void x86_set_ah(uint8_t v)  { GR(0) = (GR(0) & 0xFFFF00FFu) | ((uint32_t)v << 8); }

/*
 * The guest's FLAGS image sits on its stack, pushed by the INT that reached
 * the stub: SS:SP holds IP, CS, FLAGS. A service that reports success or
 * failure in CF has to edit THAT copy, not the live register -- the stub's
 * IRET is about to overwrite the live one with it.
 */
static uint16_t *guest_flags_on_stack(void)
{
    uint32_t sp = cpu_state_ptr->regs[4] & 0xFFFFu;
    uint32_t lin = cpu_state_ptr->segs[2].base + ((sp + 4u) & 0xFFFFu);
    return (uint16_t *)x86_guest_ptr(lin, 2);
}

/* ZF lives in the same stacked FLAGS word, for the same reason. */
void x86_hle_set_zf(int set)
{
    uint16_t *f = guest_flags_on_stack();
    if (!f)
        return;
    if (set)
        *f |= (1u << 6);
    else
        *f &= (uint16_t)~(1u << 6);
}

uint16_t *x86_hle_flags_on_stack(void) { return guest_flags_on_stack(); }

void x86_hle_set_cf(int set)
{
    uint16_t *f = guest_flags_on_stack();
    if (!f)
        return;
    if (set)
        *f |= 1u;
    else
        *f &= (uint16_t)~1u;
}

/* --------------------------------------------------------------------------
 * Vector stubs.
 *
 * Planted in a scratch page the guest is told about only through the IVT.
 * Three bytes of code per vector plus the IRET; laid out contiguously so one
 * page covers every service we take over.
 */
/* linear 0x600: above the IVT, the BIOS data area and the AH=52h SysVars block,
   below the DOS arena. Shared through x86_cpu.h because x86_dos.c asserts the
   SysVars block ends before it -- one definition, or the two drift apart. */
#define STUB_SEG      X86_DOS_STUB_SEG
#define STUB_BYTES    4u
/* The stub block must fit between STUB_SEG and the first MCB of the DOS arena
   at segment 0x0070 -- 0x600..0x6FF, 256 bytes. It used to be sized to the
   4 KB page instead, which put the bare IRET at linear 0x900: inside the arena,
   so the first program loaded overwrote it, and the next interrupt to an
   unserved vector executed the program's data as code. */
#define STUB_LIMIT    0x0100u        /* 0x600..0x6FF; 0x700 is the arena */
#define IRET_OFF      0x00FCu        /* a bare IRET, last dword of the block */

/* A compile-time check because both sides are compile-time constants: a test
   can only catch this after someone has already shipped it. */
_Static_assert((STUB_SEG << 4) + IRET_OFF < (X86_DOS_ARENA_SEG << 4),
               "HLE stubs must sit below the DOS arena");

/*
 * The XMS control entry lives in the same block, and it is the one stub that is
 * NOT reached by an interrupt: a guest gets its address from INT 2Fh AX=4310h
 * and CALL FARs it, so it must end 0xCB (RETF) and not 0xCF (IRET). Returning
 * with IRET there would pop the caller's own stack as a FLAGS word and leave
 * SP two bytes light -- a corruption that surfaces nowhere near XMS.
 *
 * Both ends are compile-time constants, so both are asserted here rather than
 * discovered by a guest: it must sit above every vector stub and below the bare
 * IRET at IRET_OFF.
 */
_Static_assert(X86_XMS_ENTRY_SEG == STUB_SEG,
               "the XMS entry point must be in the HLE stub block");
_Static_assert(X86_XMS_ENTRY_OFF + 4u <= IRET_OFF,
               "the XMS entry stub must sit below the bare IRET");

/*
 * EMS shares the same block, and it needs TWO things in it rather than one: a
 * DOS device header whose name field a title reads at offset 0x0A of the INT
 * 67h vector's SEGMENT, and the stub the vector points at. x86_ems.h lays the
 * whole block out; what is asserted here is that neither runs into the vector
 * stubs below it or the XMS entry above it, because both ends are compile-time
 * constants and a test could only catch this after it shipped.
 *
 * x86_ems.c plants them, not x86_hle_install(), and only when EMS is real --
 * the header IS the detection, so planting it unconditionally would advertise
 * an expanded-memory manager with nothing behind it.
 */
_Static_assert(X86_EMS_HDR_LIN >= (STUB_SEG << 4) + 64u,
               "the EMS device header must sit above the vector stubs");
_Static_assert(X86_EMS_ENTRY_LIN + 4u <= (STUB_SEG << 4) + X86_XMS_ENTRY_OFF,
               "the EMS entry stub must sit below the XMS control entry");
_Static_assert(X86_EMS_HDR_LIN + 0x12u <= X86_EMS_ENTRY_LIN,
               "the EMS device header must not overlap its own stub");

/* Where a PC keeps its ROM identification. A system tool reads these directly
   rather than asking, so they have to exist as memory. */
#define BIOS_ROM_LIN  0xFF000u
#define BIOS_FONT_LIN 0xFF000u   /* F000:F000 -- the 8x8 glyphs live here */
#define BIOS_CGA_FONT_OFF 0xA6Eu     /* F000:FA6E, the CGA 8x8 font (lower 128) */
#define BIOS_DATE_OFF 0xFF5u         /* F000:FFF5, "MM/DD/YY" */
#define BIOS_MODEL_OFF 0xFFEu        /* F000:FFFE, model byte */

/* --------------------------------------------------------------------------
 * INT 33h EVENT HANDLERS (AX=000Ch): the driver calls the program.
 *
 * Dune II never polls: it installs a handler with AX=000Ch and waits for the
 * driver to call it on every move and click. Accepting the call and never
 * calling back (what x86_mouse.c did) left its menu dead to every button.
 *
 * A real driver calls the handler from its IRQ 12 service routine, so this
 * does exactly that: on an event the frame loop raises INT 74h (IRQ 12's
 * vector), whose IVT entry points at a stub in the HLE block:
 *
 *   0x670  dd   the handler, ES:DX from AX=000Ch
 *   0x674  pusha / push ds / push es
 *          0F 0B FA     MOUSE_SEL_EV: AX = event bits, BX/CX/DX = AX=0003h
 *          call far [cs:0070h]
 *          0F 0B F9     MOUSE_SEL_DONE: the next event may be raised
 *          pop es / pop ds / popa / iret
 *
 * One event at a time (ms_busy), raised only when the interrupt slot is free;
 * an event that cannot go out this frame goes out the next. Delivery needs IF
 * set, like any interrupt. No PIC involvement: nothing to EOI.
 */
#define MOUSE_SEL_EV    0xFAu
#define MOUSE_SEL_DONE  0xF9u
#define MOUSE_SEL_PMEV  0xF8u
#define MOUSE_SEL_PMDONE 0xF7u
#define MOUSE_VEC       0x74u
#define MOUSE_PTR_OFF   0x0070u
#define MOUSE_STUB_OFF  0x0074u
/* INT 08h's end of interrupt, AFTER the user tick: 0F 0B F6 / IRET at
   0060:00E0. See hle_user_tick(). */
#define TICK_EOI_SEL    0xF6u
#define TICK_EOI_OFF    0x00E0u
/* INT 21h console input through a hooked INT 16h: x86_hle_con_int16(). */
#define CON16_GETC_SEL  0xF5u
#define CON16_STAT_SEL  0xF4u
#define CON16_GETC_OFF  0x0090u
#define CON16_STAT_OFF  0x0094u
/* IRQ 5 with nobody on its vector: masked and ENDED, as a BIOS does (DOSBox's default
   handler too). Supaplex's driver takes its vector back after every effect; an
   interrupt handed over just then ran our bare IRET and stayed in service for good:
   no other for the rest of the game (console, 2026-12-31). */
#define SB_IRQ_OFF      0x00A0u
/* INT 09h asks INT 15h AH=4Fh first: x86_hle_kb15(). */
#define KB15_SEL        0xF3u
#define KB15_OFF        0x00E4u
static uint16_t ms_mask, ms_pend;

/*
 * A HANDLER IN PROTECTED MODE (Dark Forces).
 *
 * A DOS/4GW program calls INT 33h AX=000Ch from protected mode and DOS/4GW
 * reflects it to us UNTRANSLATED: ES is the program's code SELECTOR (0150h)
 * and EDX a 32-bit offset (0089C6B8h) -- measured on the console. Called as a
 * real-mode far pointer that ran 14 KB of DOS/4GW data and died: every click.
 * A driver that lives with an extender calls such a handler in protected
 * mode, and so do we, through a stub in the BIOS page entered as if by an
 * interrupt (EFLAGS, CS, EIP pushed; IF cleared), in the handler's own 32-bit
 * code segment:
 *
 *   F000:F820  pushad / push ds / push es
 *              0F 0B F8   MOUSE_SEL_PMEV: AX..DI = the event, DS = ES = SS
 *              call far cs:[abs32 -> F840]  the handler, sel:off32 at +20h
 *              pop es / pop ds / popad
 *              0F 0B F7   MOUSE_SEL_PMDONE: the next event may go
 *              iretd
 *
 * "From protected mode" is EDX above 0FFFFh once the guest has taken a
 * protected-mode interrupt: a real-mode offset is 16-bit, and the second test
 * keeps a 16-bit program with junk in EDX's top half on the old path.
 *
 * The CS override is not decoration. DS is SS by then, and SS has a base when
 * the event finds the program inside a DOS/4GW interrupt: read through DS the
 * pointer was junk, #GP(0), and Gabriel Knight stopped, one start in five
 * (2026-12-24; Dark Forces is flat all the way and never showed it).
 */
#define PMS_LIN 0xFF820u
static uint8_t  ms_pm;
static uint16_t ms_pm_sel;
X86_UC_BSS(ms_raised) volatile uint32_t x86_mouse_ev_raised;   /* INT 74h raised */
X86_UC_BSS(ms_done) volatile uint32_t x86_mouse_ev_done;       /* handler returned */
static uint8_t  ms_busy, ms_last_b;
static uint16_t ms_last_x, ms_last_y;
_Static_assert(MOUSE_STUB_OFF + 18u <= X86_XMS_ENTRY_OFF,
               "the mouse event stub must end before the XMS entry");

X86_UC_TEXT(mouse_handler_call) static void mouse_handler_call(uint16_t ax)
{
    if (ax == 0x0014u && !(cpu_state_ptr->regs[2] > 0xFFFFu && x86_pmode_gates)) {
        /* EXCHANGE handlers (real mode): install CX, ES:DX as AX=000Ch does,
           and hand back the old ones in the same registers -- a program
           restores them on exit, so a garbage answer would install garbage. */
        uint8_t *op = (uint8_t *)x86_guest_ptr(((uint32_t)STUB_SEG << 4) + MOUSE_PTR_OFF, 4);
        uint16_t o_mask = ms_pm ? 0u : ms_mask, o_off = 0, o_seg = 0;
        if (o_mask && op) {
            o_off = (uint16_t)(op[0] | (op[1] << 8));
            o_seg = (uint16_t)(op[2] | (op[3] << 8));
        }
        mouse_handler_call(0x000Cu);
        x86_set_cx(o_mask);
        x86_set_dx(o_off);
        cpu_state_ptr->segs[0].sel  = o_seg;
        cpu_state_ptr->segs[0].base = (uint32_t)o_seg << 4;
        return;
    }
    if (ax == 0x0000u || ax == 0x0021u) {       /* a reset drops the handler */
        ms_mask = 0;
        ms_busy = 0;
        return;
    }
    if (ax != 0x000Cu)
        return;
    uint8_t *p = (uint8_t *)x86_guest_ptr(((uint32_t)STUB_SEG << 4) + MOUSE_PTR_OFF, 4);
    uint8_t *ivt = (uint8_t *)x86_guest_ptr(MOUSE_VEC * 4u, 4);
    uint16_t off = (uint16_t)cpu_state_ptr->regs[2], seg = cpu_state_ptr->segs[0].sel;
    ms_mask = (off | seg) ? (uint16_t)cpu_state_ptr->regs[1] : 0u;
    ms_busy = 0;
    ms_pm = (cpu_state_ptr->regs[2] > 0xFFFFu) && x86_pmode_gates != 0;
    if (ms_pm) {
        uint8_t ptr[6] = { (uint8_t)cpu_state_ptr->regs[2], (uint8_t)(cpu_state_ptr->regs[2] >> 8),
                           (uint8_t)(cpu_state_ptr->regs[2] >> 16), (uint8_t)(cpu_state_ptr->regs[2] >> 24),
                           (uint8_t)seg, (uint8_t)(seg >> 8) };
        x86_guest_copy_in(PMS_LIN + 0x20u, ptr, sizeof(ptr));
        ms_pm_sel = seg;
        return;
    }
    if (!p || !ivt)
        return;
    p[0] = (uint8_t)off; p[1] = (uint8_t)(off >> 8);
    p[2] = (uint8_t)seg; p[3] = (uint8_t)(seg >> 8);
    ivt[0] = (uint8_t)MOUSE_STUB_OFF; ivt[1] = 0;
    ivt[2] = (uint8_t)STUB_SEG; ivt[3] = (uint8_t)(STUB_SEG >> 8);
}

/* Enter the stub as an interrupt would: only in protected mode, IF set, a
   32-bit stack and code segment, and not inside a REP batch. 1 if entered. */
X86_UC_TEXT(mouse_pm_enter) static int mouse_pm_enter(void)
{
    static const uint8_t stub[0x20] = {
        0x60, 0x1E, 0x06, 0x0F, 0x0B, MOUSE_SEL_PMEV,
        0x2E, 0xFF, 0x1D, 0, 0, 0, 0,           /* call far cs:[abs32], filled in */
        0x07, 0x1F, 0x61, 0x0F, 0x0B, MOUSE_SEL_PMDONE, 0xCF,
    };
    X86CPUState *c = cpu_state_ptr;
    uint8_t fr[12], st[0x20];
    uint16_t sel = ms_pm_sel;
    X86CPUSeg cs = c->segs[X86_CPU_SEG_CS];
    uint32_t cpl = c->cpl, eip = c->eip, esp = c->regs[4];
    if (!(c->cr0 & 1u) || !(c->eflags & (1u << 9)) || c->rep_active
        || !(c->segs[X86_CPU_SEG_SS].flags & X86_DESC_D_FLAG))
        return 0;
    if (x86_pmode_load_seg(c, X86_CPU_SEG_CS, sel) != 0
        || !(c->segs[X86_CPU_SEG_CS].flags & X86_DESC_D_FLAG))
        goto undo;
    uint32_t base = c->segs[X86_CPU_SEG_CS].base, ptr = PMS_LIN + 0x20u - base;
    memcpy(st, stub, sizeof(st));
    memcpy(st + 9, &ptr, 4);
    memcpy(fr, &eip, 4);
    uint32_t v = cs.sel & 0xFFFFu; memcpy(fr + 4, &v, 4);
    memcpy(fr + 8, &c->eflags, 4);
    if (x86_guest_copy_in(PMS_LIN, st, sizeof(st)) != sizeof(st)
        || x86_guest_copy_in(c->segs[X86_CPU_SEG_SS].base + esp - 12u, fr, 12) != 12)
        goto undo;
    c->regs[4] = esp - 12u;
    c->eip = PMS_LIN - base;
    c->eflags &= ~((1u << 9) | (1u << 8));         /* IF, TF: as at IRQ 12 */
    x86_pmode_sync_mode(c);
    return 1;
undo:
    c->segs[X86_CPU_SEG_CS] = cs;
    c->cpl = cpl;
    x86_pmode_sync_mode(c);
    ms_pm = 0;                         /* the handler cannot be reached */
    return 0;
}

/* Inside the stub: the driver's registers, as AX=0003h would give them. */
static void mouse_pm_regs(void)
{
    X86CPUState *c = cpu_state_ptr;
    uint32_t ds = c->segs[X86_CPU_SEG_SS].sel & 0xFFFFu;
    c->regs[0] = ms_pend;
    c->regs[3] = ms_last_b;
    c->regs[1] = ms_last_x;
    c->regs[2] = ms_last_y;
    c->regs[6] = c->regs[7] = 0;
    x86_pmode_load_seg(c, X86_CPU_SEG_DS, ds);
    x86_pmode_load_seg(c, X86_CPU_SEG_ES, ds);
}

/* Once per frame, after input: raise INT 74h if the pointer moved or a button
   changed and the program's mask wants it. The state is read through the
   driver's own AX=0003h, with the guest's registers put back. */
void x86_mouse_events(void)
{
    if (!ms_mask || ms_busy || !x86_mouse_enabled)
        return;
    uint32_t save[4];
    for (int i = 0; i < 4; i++) save[i] = cpu_state_ptr->regs[i];
    cpu_state_ptr->regs[0] = 3u;
    x86_mouse_int33();
    x86_mouse_calls--;                       /* ours, not the guest's */
    uint16_t b = (uint16_t)cpu_state_ptr->regs[3], x = (uint16_t)cpu_state_ptr->regs[1],
             y = (uint16_t)cpu_state_ptr->regs[2];
    for (int i = 0; i < 4; i++) cpu_state_ptr->regs[i] = save[i];
    uint16_t ev = (x != ms_last_x || y != ms_last_y) ? 1u : 0u;
    uint8_t ch = (uint8_t)(b ^ ms_last_b);
    if (ch & 1u) ev |= (b & 1u) ? 0x02u : 0x04u;
    if (ch & 2u) ev |= (b & 2u) ? 0x08u : 0x10u;
    ev &= ms_mask;
    if (!ev || cpu_state_ptr->hard_int_pending)
        return;              /* nothing wanted yet, or the slot is taken */
    if (ms_pm) {
        if (!mouse_pm_enter())
            return;          /* not now: the event is re-read next frame */
    }
    ms_last_x = x; ms_last_y = y; ms_last_b = (uint8_t)b;
    ms_pend = ev;
    ms_busy = 1;
    x86_mouse_ev_raised++;
    if (!ms_pm)
        cpu_state_ptr->hard_int_pending = MOUSE_VEC;
    x86_pit_counter_forced(1);
}

X86_UC_TEXT(x86_hle_install) int x86_hle_install(const uint8_t *vectors, unsigned count)
{
    uint32_t base = (uint32_t)STUB_SEG << 4;
    uint8_t *stubs;
    if (count * STUB_BYTES > X86_XMS_ENTRY_OFF)
        return -1;                   /* would run into the XMS entry stub */
    stubs = (uint8_t *)x86_guest_ptr(base, STUB_LIMIT);
    uint8_t *ivt = (uint8_t *)x86_guest_ptr(0, 1024);
    if (!stubs || !ivt)
        return -1;

    /* Every vector gets a bare IRET first. An unserved interrupt otherwise
       lands on whatever the IVT happens to hold -- zero, i.e. 0000:0000, where
       the guest executes its own zeroed memory. A stray INT should be a no-op,
       not a wander. */
    stubs[IRET_OFF] = 0xCF;
    stubs[TICK_EOI_OFF + 0] = 0x0F;
    stubs[TICK_EOI_OFF + 1] = 0x0B;
    stubs[TICK_EOI_OFF + 2] = TICK_EOI_SEL;
    stubs[TICK_EOI_OFF + 3] = 0xCF;
    for (unsigned v = 0; v < 256; v++) {
        ivt[v * 4 + 0] = (uint8_t)IRET_OFF;
        ivt[v * 4 + 1] = (uint8_t)(IRET_OFF >> 8);
        ivt[v * 4 + 2] = (uint8_t)STUB_SEG;
        ivt[v * 4 + 3] = (uint8_t)(STUB_SEG >> 8);
    }

    for (unsigned i = 0; i < count; i++) {
        uint8_t v = vectors[i];
        uint8_t *s = stubs + i * STUB_BYTES;
        s[0] = 0x0F;                 /* UD2 ... */
        s[1] = 0x0B;                 /* ... the hypercall */
        s[2] = v;                    /* service selector = the vector number */
        s[3] = 0xCF;                 /* IRET */

        uint16_t off = (uint16_t)(i * STUB_BYTES);
        ivt[v * 4 + 0] = (uint8_t)off;
        ivt[v * 4 + 1] = (uint8_t)(off >> 8);
        ivt[v * 4 + 2] = (uint8_t)STUB_SEG;
        ivt[v * 4 + 3] = (uint8_t)(STUB_SEG >> 8);
    }

    /* INT 1Fh and INT 43h are not handlers but POINTERS TO FONTS: the upper
       128 glyphs of the 8x8 graphics font, and the whole graphics font. A
       program that draws text itself reads its glyphs through them, so the
       default IRET stub above handed it 0060:00FC -- the stub's CF and the
       zeros after it -- and every letter came out blank. Both point into the
       BIOS page (x86_bios_rom_install): 43h at the CGA font's fixed F000:FA6E,
       1Fh at the second half of the F000:F000 copy. */
    ivt[0x1F * 4 + 0] = 0x00; ivt[0x1F * 4 + 1] = 0xF4;     /* F000:F400 */
    ivt[0x1F * 4 + 2] = 0x00; ivt[0x1F * 4 + 3] = 0xF0;
    ivt[0x43 * 4 + 0] = 0x6E; ivt[0x43 * 4 + 1] = 0xFA;     /* F000:FA6E */
    ivt[0x43 * 4 + 2] = 0x00; ivt[0x43 * 4 + 3] = 0xF0;

    /* NO MOUSE MEANS NO DRIVER IN THE VECTOR. With `mouse` off the INT 33h
       stub returned with the registers untouched, but the vector still
       pointed at our 0F 0B stub -- and Wolfenstein 3D, like much id-era
       code, decides a driver is present when the INT 33h vector is non-null
       and its first byte is not IRET (0xCF). It then polled AX=0003h, got
       its own stale CX/DX back as a position, and the menu cursor wandered
       on its own (owner, 2026-11-07). Point the vector at the bare IRET,
       which is what a machine without a mouse driver looks like.
       settings_load() has set x86_mouse_enabled by now (main.c). */
    if (!x86_mouse_enabled) {
        ivt[0x33 * 4 + 0] = (uint8_t)IRET_OFF;
        ivt[0x33 * 4 + 1] = (uint8_t)(IRET_OFF >> 8);
    }

    /* The XMS control entry. Planted unconditionally: INT 2Fh AX=4310h hands
       out this address only when a backing store exists, but the four bytes
       cost nothing and a guest that cached the address across a reset then
       lands on a stub rather than on whatever is at 0060:00C0. */
    {
        uint8_t *x = stubs + X86_XMS_ENTRY_OFF;
        x[0] = 0x0F;
        x[1] = 0x0B;
        x[2] = X86_HLE_SEL_XMS;
        x[3] = 0xCB;                 /* RETF -- entered by CALL FAR */
    }
    {
        static const uint8_t ms[18] = {
            0x60, 0x1E, 0x06,                       /* pusha, push ds, es */
            0x0F, 0x0B, MOUSE_SEL_EV,
            0x2E, 0xFF, 0x1E, (uint8_t)MOUSE_PTR_OFF, 0x00, /* call far [cs:70] */
            0x0F, 0x0B, MOUSE_SEL_DONE,
            0x07, 0x1F, 0x61, 0xCF                  /* pop es, ds, popa, iret */
        };
        memcpy(stubs + MOUSE_STUB_OFF, ms, sizeof(ms));
    }
    {
        static const uint8_t con[29] = {
            0x0F, 0x0B, CON16_GETC_SEL, 0xCF,       /* 0090: key -> AL, IRET */
            0xB0, 0xFF, 0x75, 0x02, 0xB0, 0x00,     /* 0094: AL = ZF ? 0 : FFh */
            0x0F, 0x0B, CON16_STAT_SEL, 0xCF, 0, 0,
            /* 00A0 (SB_IRQ_OFF): push ax / in al,21h / or al,20h / out 21h,al /
               mov al,20h / out 20h,al / pop ax / iret */
            0x50, 0xE4, 0x21, 0x0C, 0x20, 0xE6, 0x21, 0xB0, 0x20, 0xE6, 0x20, 0x58, 0xCF
        };
        static const uint8_t kb15[10] = {
            0xF9, 0xCD, 0x15, 0x73, 0x03, 0x0F, 0x0B, KB15_SEL, 0x58, 0xCF
        };
        memcpy(stubs + CON16_GETC_OFF, con, sizeof(con));
        ivt[0x0D * 4] = (uint8_t)SB_IRQ_OFF;
        memcpy(stubs + KB15_OFF, kb15, sizeof(kb15));
        ms_mask = 0;
        ms_busy = 0;
    }
    cpu_state_ptr->hle_enabled = 1;
    return 0;
}

/*
 * A minimal BIOS ROM image. One page is enough: the fields a program actually
 * reads all sit in the last 16 bytes of the segment, and mapping the whole
 * 64 KB would cost pool pages for memory that is never touched.
 */
int x86_bios_rom_install(void)
{
    uint8_t *rom = (uint8_t *)x86_guest_ptr(BIOS_ROM_LIN, 4096);
    if (!rom)
        return -1;
    memset(rom, 0xFF, 4096);

    /* F000:FFF0 is the power-on entry: far jump to the same place, so a guest
       that reaches it stops there instead of running off into 0xFF filler. */
    rom[0xFF0] = 0xEA;
    rom[0xFF1] = 0xF0; rom[0xFF2] = 0xFF;
    rom[0xFF3] = 0x00; rom[0xFF4] = 0xF0;

    /* The 8x8 character generator. This page is F000:F000, so that is where
       the glyphs are. INT 10h AH=11h AL=30h hands
       a program a pointer to it, and a program that asks then READS through
       that pointer -- so it has to be real memory with the real glyphs, not a
       plausible-looking address. 2 KB of the page we already map.
       And the first 128 again at F000:FA6E, the CGA font's FIXED address in
       every PC BIOS: Pinball Fantasies reads its menu text from there with no
       call at all ("F1 - PARTYLAND", the hi-score lists), and the 0xFF filler
       drew every letter as a solid block -- the empty black bars.
       A BIOS font has the leftmost pixel in bit 7; font8x8.h has it in bit 0
       (the OSK's order), so each row is bit-reversed on the way in. */
    for (unsigned i = 0; i < 256u * 8u; i++) {
        const uint8_t b = (uint8_t)(__builtin_arm_rbit(font8x8_basic[i >> 3][i & 7u]) >> 24);
        rom[i] = b;
        if (i < 128u * 8u)
            rom[BIOS_CGA_FONT_OFF + i] = b;
    }

    /* INT 10h AH=1Bh's static functionality table, at F000:FF00 (free: the
       fonts end at FE6E, the PM mouse stub is F820). Modes 00-07, 0D-0F,
       10-13; 200/350/400 lines; 8 char blocks, 2 active. */
    static const uint8_t vga_static[16] = {
        0xFF, 0xE0, 0x0F, 0, 0, 0, 0, 0x07, 0x08, 0x02, 0xFF, 0x0E, 0, 0, 0, 0
    };
    memcpy(rom + 0xF00, vga_static, sizeof(vga_static));
    /* INT 15h AH=C0h's table at F000:FF10: an AT -- two interrupt controllers, a
       clock, and INT 15h AH=4Fh called for each key. */
    static const uint8_t sys_conf[10] = { 0x08, 0x00, 0xFC, 0x00, 0x01, 0x70, 0, 0, 0, 0 };
    memcpy(rom + 0xF10, sys_conf, sizeof(sys_conf));
    {   /* tests/guest/bios_pixel.asm: a point in the planar modes and 13h */
        static const uint8_t rom_pixel[] = {
            0x1E, 0x06, 0x60, 0x89, 0xE5, 0x89, 0xC6, 0x31, 0xC0, 0x8E, 0xD8, 0xB8, 0x00, 0xA0,
            0x8E, 0xC0, 0x80, 0x3E, 0x49, 0x04, 0x13, 0x74, 0x79, 0x88, 0xF8, 0xF6, 0x26, 0x4D,
            0x04, 0x88, 0xC7, 0xB3, 0x00, 0x89, 0xD0, 0xF7, 0x26, 0x4A, 0x04, 0x01, 0xC3, 0x89,
            0xC8, 0xC1, 0xE8, 0x03, 0x01, 0xC3, 0x80, 0xE1, 0x07, 0xB5, 0x80, 0xD2, 0xED, 0xBA,
            0xCE, 0x03, 0xF7, 0xC6, 0x00, 0x01, 0x75, 0x32, 0xB8, 0x05, 0x02, 0xEF, 0xB0, 0x08,
            0x88, 0xEC, 0xEF, 0xB8, 0x03, 0x00, 0xF7, 0xC6, 0x80, 0x00, 0x74, 0x02, 0xB4, 0x18,
            0xEF, 0xB2, 0xC4, 0xB8, 0x02, 0x0F, 0xEF, 0x26, 0x8A, 0x07, 0x89, 0xF0, 0x26, 0x88,
            0x07, 0xB2, 0xCE, 0xB8, 0x08, 0xFF, 0xEF, 0xB8, 0x03, 0x00, 0xEF, 0xB0, 0x05, 0xEF,
            0xEB, 0x36, 0xB8, 0x05, 0x00, 0xEF, 0xB1, 0x00, 0xB8, 0x04, 0x03, 0xEF, 0x26, 0x84,
            0x2F, 0xF9, 0x75, 0x01, 0xF8, 0xD0, 0xD1, 0xFE, 0xCC, 0x79, 0xF2, 0xFE, 0xC4, 0xEF,
            0x88, 0xC8, 0xEB, 0x15, 0x69, 0xDA, 0x40, 0x01, 0x01, 0xCB, 0x89, 0xF0, 0xF6, 0xC4,
            0x01, 0x75, 0x05, 0x26, 0x88, 0x07, 0xEB, 0x06, 0x26, 0x8A, 0x07, 0x88, 0x46, 0x0E,
            0x61, 0x07, 0x1F, 0xCF,
        };
        _Static_assert(0x880u + sizeof(rom_pixel) <= BIOS_CGA_FONT_OFF, "under the font");
        memcpy(rom + 0x880u, rom_pixel, sizeof(rom_pixel));
    }

    memcpy(rom + BIOS_DATE_OFF, "01/01/90", 8);
    rom[BIOS_MODEL_OFF] = 0xFC;      /* AT-class machine */
    rom[0xFFF] = 0x00;
    return 0;
}

/* --------------------------------------------------------------------------
 * Dispatch. Called by the frame loop when the interpreter exits with
 * X86_EXIT_HLE_INT; exit_info carries the vector number.
 */
uint32_t x86_hle_unhandled_vector;
X86_UC_BSS(x86_hle_log) uint32_t x86_hle_log[16];
uint32_t x86_hle_log_idx;
uint32_t x86_hle_unhandled_func;

/*
 * Make a blocking service with nothing to return yet -- INT 16h AH=00 with an
 * empty buffer -- run again on the next re-entry. Spinning inside the service
 * instead would stop the frame loop, and with it the input that would have
 * satisfied the call.
 *
 * NOT BY REWINDING THE CALLER. This used to subtract 2 from the stacked return
 * IP, which is right only when the stub was reached by a two-byte `INT nn`. A
 * guest that hooks INT 16h and chains to us with `pushf; call far [old]` --
 * Prince of Persia's INT 16h hook does exactly that -- has a FOUR-byte call in
 * front of that IP, so the rewind landed in the middle of it and the
 * guest executed the far pointer as code.
 *
 * Instead the guest stays IN THE STUB: EIP goes back over the 0F 0B nn it just
 * executed, so the same hypercall runs again on re-entry whatever frame
 * brought it here, and IF is set the way the real BIOS's wait loop sets it
 * (it STIs and spins) -- without that the keyboard IRQ that would fill the
 * buffer could never be taken inside the stub, since the INT that entered it
 * cleared IF.
 */
int x86_hle_rom_jump(uint32_t off)
{
    /* The rest of the call is x86 code of our ROM, IRET included. Not from
       protected mode, where F000 is no segment. */
    X86CPUState *c = cpu_state_ptr;
    const uint8_t *rom = (const uint8_t *)x86_guest_ptr(0xF0000u + off, 1);
    if (((c->cr0 & 1u) && !(c->eflags & 0x20000u)) || !rom || *rom != 0x1Eu)
        return 0;                       /* (it begins with PUSH DS) */
    c->segs[X86_CPU_SEG_CS].sel = 0xF000;
    c->segs[X86_CPU_SEG_CS].base = 0xF0000u;
    c->segs[X86_CPU_SEG_CS].limit = 0xFFFF;
    c->eip = off;
    return 1;
}

static void hle_retry(void)
{
    cpu_state_ptr->eip = (cpu_state_ptr->eip - 3u) & 0xFFFFu;
    cpu_state_ptr->eflags |= 0x200u;
}

/*
 * INT 1Ch, THE USER TIMER TICK. The BIOS INT 08h handler ends with `INT 1Ch`,
 * and that vector exists for one purpose: a program hooks it to be called
 * 18.2 times a second without taking IRQ 0 over. Livingstone Supongo (Opera
 * Soft, 1987) counts its frames there -- `cmp byte [7FB2],3 / jb $-5` with the
 * hook doing the INC -- and sat on its first screen for good, because this stub
 * returned without making the call (console, 2026-12-04).
 *
 * Made the way the BIOS makes it: FLAGS, CS, IP pushed and control passed to
 * the vector, the return address being the TICK_EOI_OFF stub, which sends the
 * BIOS's end of interrupt and IRETs -- the AT BIOS's order, so the user tick
 * runs with IRQ 0 in service. Returns 1 when the call was made. Nothing is done
 * while the vector is still ours -- the bare IRET -- or in protected mode,
 * where the IVT is not what an interrupt goes through.
 */
static int hle_user_tick(void)
{
    X86CPUState *c = cpu_state_ptr;
    const uint8_t *iv = (const uint8_t *)x86_guest_ptr(0x1Cu * 4u, 4);
    uint32_t off, seg, sp, i;
    uint16_t w[3], *fl;

    if (!iv || (c->cr0 & 1u))
        return 0;
    off = (uint32_t)iv[0] | ((uint32_t)iv[1] << 8);
    seg = (uint32_t)iv[2] | ((uint32_t)iv[3] << 8);
    if (seg == STUB_SEG && off == IRET_OFF)
        return 0;
    fl = guest_flags_on_stack();
    w[0] = (uint16_t)TICK_EOI_OFF;                        /* EOI, then IRET */
    w[1] = (uint16_t)c->segs[X86_CPU_SEG_CS].sel;
    w[2] = (uint16_t)((fl ? *fl : 0x0002u) & ~0x0300u);   /* IF, TF off: as inside INT 08h */
    sp = c->regs[4] & 0xFFFFu;
    for (i = 3; i-- > 0u; ) {
        uint8_t *p;
        sp = (sp - 2u) & 0xFFFFu;
        p = (uint8_t *)x86_guest_ptr(c->segs[2].base + sp, 2);
        if (!p)
            return 0;                   /* no stack to call on: SP is not moved */
        p[0] = (uint8_t)w[i]; p[1] = (uint8_t)(w[i] >> 8);
    }
    c->regs[4] = (c->regs[4] & 0xFFFF0000u) | sp;
    c->segs[X86_CPU_SEG_CS].sel = (uint16_t)seg;
    c->segs[X86_CPU_SEG_CS].base = seg << 4;
    c->segs[X86_CPU_SEG_CS].limit = 0xFFFF;
    c->eip = off;
    return 1;
}

/*
 * DOS CONSOLE INPUT THROUGH A HOOKED INT 16h.
 *
 * A real DOS reads the keyboard for INT 21h AH=01/07/08/0Bh through the CON
 * driver, and CON asks INT 16h -- whatever INT 16h is at the time. We answered
 * from the BIOS ring directly, which is the same thing only while INT 16h is
 * ours. California Games (Epyx, 1988) takes INT 09h over, buffers keys in its
 * own ring, hooks INT 16h to serve that ring, and reads the player's name with
 * the C runtime's getch() -- AH=08h. The BIOS ring never filled, and ENTER NAME
 * swallowed every key (console, 2026-12-14).
 *
 * So when the vector is not ours, the service CALLS it, the way hle_user_tick()
 * calls INT 1Ch: FLAGS, CS, IP pushed, AH = 00h (read) or 01h (status), and a
 * return into one of two stubs here that turn the INT 16h answer into the DOS
 * one before the stub's IRET pops the caller's own frame:
 *
 *   0060:0090  0F 0B F5 / IRET                    a key in AX -> AL (+ pending scan)
 *   0060:0094  B0 FF / 75 02 / B0 00 / 0F 0B F4 / IRET   ZF -> AL = 00h / FFh
 *
 * Real mode only; in protected mode the IVT is not what an INT goes through.
 */
_Static_assert(MOUSE_STUB_OFF + 18u <= CON16_GETC_OFF,
               "the console stubs must sit above the mouse event stub");
_Static_assert(CON16_STAT_OFF + 10u <= X86_XMS_ENTRY_OFF,
               "the console stubs must end before the XMS entry");
static uint8_t con16_func;

int x86_hle_con_int16(uint8_t func)
{
    X86CPUState *c = cpu_state_ptr;
    const uint8_t *iv = (const uint8_t *)x86_guest_ptr(0x16u * 4u, 4);
    uint32_t off, seg, sp, i;
    uint16_t w[3], *fl;

    if (!iv || (c->cr0 & 1u))
        return 0;
    off = (uint32_t)iv[0] | ((uint32_t)iv[1] << 8);
    seg = (uint32_t)iv[2] | ((uint32_t)iv[3] << 8);
    if (seg == STUB_SEG)
        return 0;                       /* still ours: the BIOS ring is the answer */
    fl = guest_flags_on_stack();
    w[0] = (uint16_t)(func == 0x0Bu ? CON16_STAT_OFF : CON16_GETC_OFF);
    w[1] = (uint16_t)STUB_SEG;
    w[2] = (uint16_t)((fl ? *fl : 0x0002u) & ~0x0300u);  /* as an INT leaves them */
    sp = c->regs[4] & 0xFFFFu;
    for (i = 3; i-- > 0u; ) {
        uint8_t *p;
        sp = (sp - 2u) & 0xFFFFu;
        p = (uint8_t *)x86_guest_ptr(c->segs[2].base + sp, 2);
        if (!p)
            return 0;                   /* no stack to call on: SP is not moved */
        p[0] = (uint8_t)w[i]; p[1] = (uint8_t)(w[i] >> 8);
    }
    c->regs[4] = (c->regs[4] & 0xFFFF0000u) | sp;
    con16_func = func;
    x86_set_ah(func == 0x0Bu ? 0x01u : 0x00u);
    c->segs[X86_CPU_SEG_CS].sel = (uint16_t)seg;
    c->segs[X86_CPU_SEG_CS].base = seg << 4;
    c->segs[X86_CPU_SEG_CS].limit = 0xFFFF;
    c->eip = off;
    return 1;
}

/*
 * THE KEYBOARD INTERCEPT. A BIOS of 1986 or later asks INT 15h AH=4Fh about
 * every byte the keyboard sends, AL = the byte, CF set, before it does anything
 * with it: a program on that vector sees the keys go down and up without taking
 * INT 09h over. It may change AL, or answer CF clear to keep the key for itself.
 * Grand Prix (MicroProse, 1992) drives by it: its menus read INT 16h and work,
 * and in the race the car answered no key (2026-12-26).
 *
 * Only when the vector is not ours. INT 09h goes on in guest code, so the INT is
 * a real one, with the interrupted AX on the stack underneath:
 *
 *   0060:00E4  F9 / CD 15 / 73 03 / 0F 0B F3 / 58 / CF
 *              stc, int 15h, jnc +3, the key as usual, pop ax, iret
 *
 * Real mode only, as above, and only out of our own INT 09h stub.
 */
_Static_assert(TICK_EOI_OFF + 4u <= KB15_OFF && KB15_OFF + 10u <= IRET_OFF,
               "the keyboard intercept must fit between the tick's EOI and the bare IRET");
int x86_hle_kb15(uint8_t sc)
{
    X86CPUState *c = cpu_state_ptr;
    const uint8_t *iv = (const uint8_t *)x86_guest_ptr(0x15u * 4u, 4);
    uint32_t seg, sp;
    uint8_t *p;

    if (!iv || (c->cr0 & 1u) || c->segs[X86_CPU_SEG_CS].sel != STUB_SEG)
        return 0;
    seg = (uint32_t)iv[2] | ((uint32_t)iv[3] << 8);
    if (seg == STUB_SEG || !(seg | iv[0] | iv[1]))
        return 0;                       /* ours, or nobody's */
    sp = (c->regs[4] - 2u) & 0xFFFFu;
    p = (uint8_t *)x86_guest_ptr(c->segs[2].base + sp, 2);
    if (!p)
        return 0;
    p[0] = (uint8_t)c->regs[0]; p[1] = (uint8_t)(c->regs[0] >> 8);
    c->regs[4] = (c->regs[4] & 0xFFFF0000u) | sp;
    x86_set_ax((uint16_t)(0x4F00u | sc));
    c->eip = KB15_OFF;
    return 1;
}

int x86_hle_dispatch(uint8_t vector)
{
    /* Diagnostic: the last 32 services requested, as (vector << 8) | AH, with
       bit 16 set once the handler reports it did not know the function. One
       counter per vector was not enough -- what a program does when a probe
       goes unanswered only makes sense against the whole conversation. */
    x86_hle_log[x86_hle_log_idx & 15] = ((uint32_t)vector << 8) | AH;
    x86_hle_log_idx++;

    switch (vector) {
    case 0x10:
        return x86_bios_video(AH);
    case 0x11:
        return x86_bios_equipment();
    case 0x12:
        return x86_bios_memsize();
    case 0x15:
        return x86_bios_system(AH);
    case 0x16:
        return x86_bios_keyboard(AH);
    case 0x70:
        x86_rtc_status(0x0C);
        x86_pic_eoi_level(2);
        return 1;
    case 0x1A:
        return x86_bios_time(AH);
    case 0x08:
        EVR('H', cpu_state_ptr->hard_int_pending, 0);
        /* The BDA tick count is advanced by the frame loop, not here: a guest
           that hooks INT 08h never reaches this stub, and the count has to
           keep moving anyway.
         *
         * The EOI comes AFTER INT 1Ch, as in the PC/AT BIOS: a user tick runs
         * with IRQ 0 still in service, so no tick can land inside it. Sent
         * first, Simon the Sorcerer 2's long 1Ch hook (reflected to protected
         * mode by its extender) let the next tick in right after it returned,
         * its calibration loop never saw the counter value it waits for, and
         * the game sat on a black screen. */
        if (!hle_user_tick())
            x86_pic_eoi_nonspecific();   /* the BIOS handler's OUT 20h,20h */
        return 1;
    case CON16_GETC_SEL:                 /* a hooked INT 16h answered AH=00h */
        x86_dos_con_key((uint16_t)cpu_state_ptr->regs[0], con16_func);
        return 1;
    case CON16_STAT_SEL:                 /* ... or AH=01h: AL is already set */
        x86_set_ah(0x0Bu);
        return 1;
    case TICK_EOI_SEL:                   /* INT 1Ch returned: now the EOI */
        x86_pic_eoi_nonspecific();
        return 1;
    case 0x09:
        return x86_bios_kbd_irq();
    case KB15_SEL:                       /* INT 15h AH=4Fh let the key through */
        return x86_bios_kbd_key((uint8_t)cpu_state_ptr->regs[0]);
    case 0x21:
        return x86_dos_int21(AH);
    case 0x2F:
        /* The multiplex interrupt. AX=43xx is XMS; the few others that need
           an answer are the MUX module; every other
           subfunction comes back with the guest's registers untouched, which is
           exactly what the bare IRET this replaces did. Do not widen this arm
           without deciding what "absent" means for the subfunction you add.
           AH=15h is MSCDEX, there only while a CD image is mounted: absent, the
           registers come back untouched -- BX=0 after AX=1500h, "no CD". */
        if ((uint8_t)(cpu_state_ptr->regs[0] >> 8) == 0x15u)
            return x86_cd_letter ? x86_cd_int2f()
                 : x86_mscdex_stub_on ? mscdex_stub() : 1;
        if ((uint8_t)(cpu_state_ptr->regs[0] >> 8) == 0x43u)
            return x86_mod_xms ? x86_xms_int2f() : 1;
        /* A few others need an answer: the MUX module (mods/mux.c). */
        (void)x86_mod_call(0x2F, (uint8_t)(cpu_state_ptr->regs[0] >> 8),
                           (uint8_t)cpu_state_ptr->regs[0]);
        return 1;
    case 0x33:
        /* The mouse driver (x86_mouse.h). Opt-in per title: with the .cfg not
           asking, it returns without touching a register -- the bare IRET this
           stub replaced, so "no driver" reads exactly as it always did. */
        if (x86_mouse_enabled)
            mouse_handler_call((uint16_t)cpu_state_ptr->regs[0]);
        return x86_mouse_int33();
    case MOUSE_SEL_EV:
        /* Inside the event stub: the handler's registers. AX=0003h through
           the driver itself fills BX buttons, CX x, DX y. */
        cpu_state_ptr->regs[0] = (cpu_state_ptr->regs[0] & 0xFFFF0000u) | 3u;
        x86_mouse_int33();
        x86_set_ax(ms_pend);
        cpu_state_ptr->regs[6] &= 0xFFFF0000u;          /* SI, DI: mickeys */
        cpu_state_ptr->regs[7] &= 0xFFFF0000u;
        return 1;
    case MOUSE_SEL_PMEV:
        mouse_pm_regs();
        return 1;
    case MOUSE_SEL_PMDONE:
    case MOUSE_SEL_DONE:
        ms_busy = 0;
        x86_mouse_ev_done++;
        return 1;
    case 0x67:
        /* Expanded memory. Reached through the stub at 0064:0020, which the
           IVT points at only while EMS has backing -- so this arm is not
           reachable at all on a machine with no pagefile. */
        return x86_mod_ems ? x86_ems_int67() : 1;   /* module gone: a stale
                                                       vector does nothing */
    case X86_HLE_SEL_XMS:
        /* Not a vector: the XMS control function, entered by CALL FAR through
           the stub at 0060:00C0. Its stub ends RETF, so nothing here may touch
           the stacked FLAGS -- there is none. */
        return x86_mod_xms ? x86_xms_control() : 1;
    case 0x20:
        return x86_dos_terminate();
    case 0x27:
        return x86_dos_int27();
    case 0x29:                      /* fast console output: AL, like AH=02h */
        x86_con_put(AL);
        return 1;
    default:
        /* Loud, not silent. A service we never implemented that returns as
           though it worked is indistinguishable from one that does, and the
           guest fails much later somewhere unrelated. */
        x86_hle_unhandled_vector = vector;
        x86_hle_unhandled_func = AH;
        /* Or the guest's own UD2, with whatever came after it for a number. */
        cpu_state_ptr->eip--;
        cpu_state_ptr->exit_info = 0x0F0Bu;
        if (!x86_invalid_opcode(cpu_state_ptr))
            cpu_state_ptr->eip++;
        return 0;
    }
}

uint32_t x86_hle_calls;

/* What the frame loop calls. Returns non-zero if the guest should keep
   running. */
int x86_hle_service(void)
{
    uint8_t vector = (uint8_t)cpu_state_ptr->exit_info;
    unsigned slot = x86_hle_log_idx & 15;
#if X86_PROBE
    /* Captured BEFORE dispatch: a handler is free to overwrite AX, and AH is
       the key. The unhandled-marker snapshot is what lets the probe report
       distinguish "a subfunction fell through" from "the whole service is
       missing" without an annotation macro in x86_bios.c / x86_dos.c -- those
       six default arms already set these two words, and comparing them across
       the call is free. */
    uint8_t p_ah = AH;
    uint8_t p_sub = x86_probe_sub(vector, AH, AL,
                                  (uint8_t)(GR(3) & 0xFFu));
    uint32_t p_mark_v = x86_hle_unhandled_vector;
    uint32_t p_mark_f = x86_hle_unhandled_func;
#endif
    int r = x86_hle_dispatch(vector);
    if (r == 0)
        x86_hle_log[slot] |= 0x10000u;    /* nobody answered this one */
#if X86_PROBE
    {
        uint16_t *fl = x86_hle_flags_on_stack();
        X86_PROBE_INT(vector, p_ah, p_sub, r,
                      (x86_hle_unhandled_vector != p_mark_v
                       || x86_hle_unhandled_func != p_mark_f),
                      AX, BX, ((uint32_t)CX << 16) | DX,
                      fl ? (*fl & 1u) : 0);
    }
#endif
    x86_hle_calls++;
    if (r == 2)
        hle_retry();
    return 1;
}

/*
 * The 8x8 CP437 font, borrowed rather than duplicated.
 *
 * The on-screen keyboard draws with the same glyphs the guest is handed at
 * F000:F000 (x86_bios_rom_install, above). It lives in another translation
 * unit, and #including font8x8.h there would link a SECOND 2 KB copy -- against
 * the ~4 KB of RAM_EMU headroom the whole core has left (TOOLING.md). One
 * accessor costs nothing and cannot drift from what the guest sees.
 */
const unsigned char (*x86_font8x8(void))[8]
{
    return font8x8_basic;
}
