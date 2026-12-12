/*
 * MODULE VBIOS: video BIOS calls few titles make -- read a graphics pixel
 * (INT 10h AH=0Dh) and grey-scale summing of the DAC (AX=101Bh). They live on
 * the card as /cores/dosat/VBIOS.BIN and load on the first such call
 * (x86_mod.h); x86_bios_video() hands them over from its default and from
 * its AH=10h arm.
 */
#include <stdint.h>
#include <string.h>

#include "cutils.h"
#include "x86_cpu.h"
#include "x86_mod.h"

X86_MOD_KEY(0x10, 0x0D, ANY)
X86_MOD_KEY(0x10, 0x10, 0x1B)

static uint8_t rd8(uint32_t lin)
{
    uint8_t *p = x86_guest_ptr(lin, 1);
    return p ? *p : 0;
}

X86_MOD_ENTRY int vbios_entry(unsigned vec, unsigned ah, unsigned al)
{
    (void)vec;
    if (ah == 0x0D) {                   /* read graphics pixel: CX, DX -> AL */
        uint16_t x = (uint16_t)cpu_state_ptr->regs[1];
        uint16_t y = (uint16_t)cpu_state_ptr->regs[2];
        unsigned mode = rd8(0x449u) & 0x7Fu;            /* BDA video mode */
        uint8_t v = 0;
        if (mode == 0x13 && x < 320u && y < 200u)
            v = rd8(0xA0000u + y * 320u + x);
        else if (mode == 0x04 || mode == 0x05)
            v = x86_video_getpixel(x, y);
        x86_set_al(v);
        return 1;
    }
    if (ah == 0x10 && al == 0x1B) {     /* grey-scale sum BX..BX+CX-1 */
        unsigned first = cpu_state_ptr->regs[3] & 0xFFFF;
        unsigned count = cpu_state_ptr->regs[1] & 0xFFFF;
        for (unsigned i = first; i < first + count && i < 256u; i++) {
            uint8_t c[3];
            x86_vga_dac_set_read_index((uint8_t)i);
            c[0] = x86_vga_dac_read(); c[1] = x86_vga_dac_read(); c[2] = x86_vga_dac_read();
            unsigned g = (30u * c[0] + 59u * c[1] + 11u * c[2] + 50u) / 100u;
            c[0] = c[1] = c[2] = (uint8_t)(g > 63u ? 63u : g);
            x86_vga_dac_set_block(i, 1, c);
        }
        return 1;
    }
    return -1;
}
