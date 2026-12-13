/*
 * MODULE MOUSE2: the INT 33h calls only some programs make -- save and
 * restore the driver state (16h/17h), display page (1Dh/1Eh), disable and
 * enable the driver (1Fh/20h), general information (25h), coordinate limits
 * (26h/31h), screen masks and mickeys (27h), cursor hot spot (2Ah), the
 * CuteMouse wheel check (11h), sensitivity (1Ah/1Bh), language (22h/23h). Answered
 * as DOSBox-X does (src/ints/mouse.cpp); they live on the card as
 * /cores/dosat/MOUSE2.BIN and load on the first such call (x86_mod.h).
 * Unanswered they left the caller's registers in place, and a program that
 * reads a limit or a page from them gets garbage. Keys: (33h, AX) for
 * AX < 100h, the driver's own numbering, in runs.
 */
#include <stdint.h>
#include <string.h>

#include "cutils.h"
#include "x86_cpu.h"
#include "x86_mod.h"

X86_MOD_KEY(0x33, 0x11, ANY)
X86_MOD_KEY_RANGE(0x33, 0x16, 0x17)
X86_MOD_KEY_RANGE(0x33, 0x1A, 0x20)
X86_MOD_KEY_RANGE(0x33, 0x22, 0x23)
X86_MOD_KEY_RANGE(0x33, 0x25, 0x27)
X86_MOD_KEY(0x33, 0x2A, ANY)
X86_MOD_KEY(0x33, 0x31, ANY)

extern int16_t x86_mouse_mx, x86_mouse_my, x86_mouse_xmin, x86_mouse_xmax;
extern int16_t x86_mouse_ymin, x86_mouse_ymax, x86_mouse_shown;
extern int16_t x86_mouse_mick_x, x86_mouse_mick_y;
extern uint8_t x86_mouse_btns, x86_mouse_inuse;

static uint8_t page, disabled;
static uint16_t sens[3] = { 50, 50, 50 };       /* 1Ah/1Bh: x, y, double speed */
static uint16_t lang;                           /* 22h/23h: 0 = English */
static int16_t shown_before;

/* The 16 bytes AH=15h announces, in the order 17h reads them back. */
static int16_t *const state[] = {
    &x86_mouse_mx, &x86_mouse_my, &x86_mouse_xmin, &x86_mouse_xmax,
    &x86_mouse_ymin, &x86_mouse_ymax, &x86_mouse_shown,
};

X86_MOD_ENTRY int mouse2_entry(unsigned vec, unsigned func, unsigned al)
{
    const uint32_t esdx = cpu_state_ptr->segs[0].base
                        + (uint16_t)cpu_state_ptr->regs[2];
    uint16_t buf[8];
    (void)vec; (void)al;

    switch (func) {
    case 0x16:                                  /* save state to ES:DX */
        for (unsigned i = 0; i < 7; i++)
            buf[i] = (uint16_t)*state[i];
        buf[7] = (uint16_t)(x86_mouse_btns | (x86_mouse_inuse << 8));
        x86_guest_copy_in(esdx, buf, sizeof buf);
        return 1;
    case 0x17:                                  /* restore it */
        if (x86_guest_copy_out(buf, esdx, sizeof buf) != sizeof buf)
            return 1;
        for (unsigned i = 0; i < 7; i++)
            *state[i] = (int16_t)buf[i];
        x86_mouse_btns = (uint8_t)buf[7];
        x86_mouse_inuse = (uint8_t)(buf[7] >> 8);
        return 1;
    case 0x1D:                                  /* set display page */
        page = (uint8_t)cpu_state_ptr->regs[3];
        return 1;
    case 0x1E:                                  /* get it */
        x86_set_bx(page);
        return 1;
    case 0x1F:                                  /* disable: hide, ES:BX = 0 */
        if (!disabled)
            shown_before = x86_mouse_shown;
        disabled = 1;
        x86_mouse_shown = -1;
        x86_set_bx(0);
        cpu_state_ptr->segs[0].sel = 0;
        cpu_state_ptr->segs[0].base = 0;
        return 1;
    case 0x20:                                  /* enable */
        if (disabled)
            x86_mouse_shown = shown_before;
        disabled = 0;
        return 1;
    case 0x25:                                  /* general information */
        x86_set_ax(0x4101);                     /* integrated, 30 reports/s, 1 MDD */
        x86_set_bx(0); x86_set_cx(0); x86_set_dx(0);
        return 1;
    case 0x26:                                  /* maximum virtual coordinates */
        x86_set_bx(disabled ? 0xFFFF : 0);
        x86_set_cx((uint16_t)x86_mouse_xmax);
        x86_set_dx((uint16_t)x86_mouse_ymax);
        return 1;
    case 0x27:                                  /* text masks, mickeys */
        x86_set_ax(0x77FF);                     /* the default text cursor */
        x86_set_bx(0x7700);
        x86_set_cx((uint16_t)x86_mouse_mick_x);
        x86_set_dx((uint16_t)x86_mouse_mick_y);
        x86_mouse_mick_x = x86_mouse_mick_y = 0;
        return 1;
    case 0x2A:                                  /* hot spot; AL = hide count */
        x86_set_al((uint8_t)(-x86_mouse_shown));
        x86_set_bx(0); x86_set_cx(0);
        x86_set_dx(4);                          /* PS/2 */
        return 1;
    case 0x11:                                  /* CuteMouse: wheel API present */
        x86_set_ax(0x574D);                     /* "WM", as DOSBox-X answers */
        x86_set_bx(0); x86_set_cx(1);
        return 1;
    case 0x1A:                                  /* set sensitivity */
        sens[0] = (uint16_t)cpu_state_ptr->regs[3];
        sens[1] = (uint16_t)cpu_state_ptr->regs[1];
        sens[2] = (uint16_t)cpu_state_ptr->regs[2];
        return 1;
    case 0x1B:                                  /* and read it back */
        x86_set_bx(sens[0]); x86_set_cx(sens[1]); x86_set_dx(sens[2]);
        return 1;
    case 0x22:                                  /* message language */
        lang = (uint16_t)cpu_state_ptr->regs[3];
        return 1;
    case 0x23:
        x86_set_bx(lang);
        return 1;
    case 0x31:                                  /* current limits */
        x86_set_ax((uint16_t)x86_mouse_xmin);
        x86_set_bx((uint16_t)x86_mouse_ymin);
        x86_set_cx((uint16_t)x86_mouse_xmax);
        x86_set_dx((uint16_t)x86_mouse_ymax);
        return 1;
    }
    return -1;
}
