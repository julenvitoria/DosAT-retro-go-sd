/*
 * MODULE SYS15: the INT 15h system calls the core does not answer itself,
 * as DOSBox-X answers them (src/ints/bios.cpp) -- the BIOS joystick (84h), a
 * wait of 4 ms or more (86h) and the extended memory size in 32 bits (8Ah).
 * Rare in games, so they live on the card as /cores/dosat/SYS15.BIN and load
 * on the first such call (x86_mod.h); anything else still gets the core's
 * "unsupported" (CF=1, AH=86h).
 */
#include <stdint.h>
#include <string.h>

#include "cutils.h"
#include "x86_cpu.h"
#include "x86_mod.h"
#include "x86_pad.h"

/* Only these: a key on the whole vector would load the module (and take the
   slot's two frames from the guest) for every unknown INT 15h probe. */
X86_MOD_KEY(0x15, 0x84, ANY)
X86_MOD_KEY(0x15, 0x86, ANY)
X86_MOD_KEY(0x15, 0x8A, ANY)

static __attribute__((noinline)) uint16_t joy_pos(unsigned j, unsigned d)
{
    static const uint8_t at[4] = { 128, 1, 255, 128 };
    return j ? at[d & 3u] : 0u;
}

X86_MOD_ENTRY int sys15_entry(unsigned vec, unsigned ah, unsigned al)
{
    uint32_t *r = cpu_state_ptr->regs;
    (void)vec; (void)al;

    switch (ah) {
    case 0x84: {                /* BIOS joystick (port 201h), as DOSBox-X */
        const unsigned j = x86_joy;             /* 0: there is none */
        const unsigned what = (uint16_t)r[2];
        if (what > 1u)
            return -1;
        if (!what) {                            /* DX=0: buttons, AL bits 4-7, up = 1 */
            x86_set_ax((uint16_t)(0xF0u ^ (j & 0x30u)));
            x86_set_dx(0x0201);
        } else {                                /* DX=1: positions, 1, 128 or 255 */
            x86_set_ax(joy_pos(j, j >> 2));
            x86_set_bx(joy_pos(j, j));
            x86_set_cx(0); x86_set_dx(0);
        }
        x86_hle_set_cf(!j);
        return 1;
    }
    case 0x86: {                /* wait CX:DX microseconds */
        /* The INT runs again until the real-time clock says so, and the timer, the
           music and the picture go on. Answered at once, a program that paces itself
           with it ran as fast as it could (dosbox_compare.py, `times`). */
        uint32_t *const until = (uint32_t *)x86_guest_ptr(0x49Cu, 4);     /* the BIOS's own count of a wait */
        const uint32_t us = (r[1] & 0xFFFFu) << 16 | (r[2] & 0xFFFFu), now = x86_pit_advance_us(0);
        if (!until)
            return -1;
        if (!*until)
            *until = (now + us + us / 5u - us / 147u) | 1u;      /* x 1.19320 */
        if ((int32_t)(*until - now) > 0)
            return 2;
        *until = 0;
        x86_hle_set_cf(0);
        return 1;
    }
    case 0x8A: {                /* extended memory size, DX:AX in KB */
        /* The same figure as AH=88h and E801h: the HMA, the rest being XMS. */
        const uint32_t kb = X86_HMA_PAGES * 4u;
        x86_set_ax((uint16_t)kb);
        x86_set_dx((uint16_t)(kb >> 16));
        x86_hle_set_cf(0);
        return 1;
    }
    }
    return -1;
}
