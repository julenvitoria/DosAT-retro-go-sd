/*
 * MODULE VBIOS: video BIOS calls few titles make -- read a graphics pixel
 * (INT 10h AH=0Dh), grey-scale summing of the DAC (AX=101Bh) and saving /
 * restoring the video state (AH=1Ch). They live on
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
X86_MOD_KEY(0x10, 0x1C, ANY)

static uint8_t rd8(uint32_t lin)
{
    uint8_t *p = x86_guest_ptr(lin, 1);
    return p ? *p : 0;
}

/* ---- AH=1Ch: save / restore video state (DOSBox-X int10_video_state.cpp) --
   CX bit 0 the VGA registers, bit 1 the BIOS data area video fields and
   vectors, bit 2 the DAC. ES:BX gets a 20h-byte header (the offset of each
   part, as words) and the parts after it, in DOSBox-X's layout. Each part is
   built in a local and copied in one go. The four plane latches are NOT
   saved (this core keeps a pointer, not latch bytes): their bytes stay zero
   and a restore leaves the latches as they are; nor is the DAC's read/write
   mode, which a restore leaves in write mode at the saved index. */
static uint8_t in8(unsigned p) { return (uint8_t)x86_port_read(p, 1); }
static void out8(unsigned p, unsigned v) { x86_port_write(p, v & 0xFFu, 1); }
static void outw(unsigned p, unsigned v) { x86_port_write(p, v & 0xFFFFu, 2); }
static uint8_t idx_rd(unsigned p, unsigned i) { out8(p, i); return in8(p + 1u); }
static unsigned vs_crt(void)
{
    unsigned c = rd8(0x463u) | (rd8(0x464u) << 8);
    return c ? c : 0x3D4u;                      /* BDA not set up yet */
}
static uint8_t attr_rd(unsigned crt, unsigned i)
{
    in8(crt + 6u); out8(0x3C0, i); return in8(0x3C1);
}
static void attr_wr(unsigned crt, unsigned i, unsigned v)
{
    in8(crt + 6u); out8(0x3C0, i); out8(0x3C0, v);
}
static void attr_on(unsigned crt) { in8(crt + 6u); out8(0x3C0, 0x20); in8(crt + 6u); }

/* The BIOS-data part: {offset in the part, linear source, length}. */
static const uint16_t vs_bda[7][3] = {
    { 0x01, 0x449, 0x1E }, { 0x1F, 0x484, 7 }, { 0x26, 0x48A, 4 },
    { 0x2A, 0x014, 4 },  /* INT 5   */  { 0x2E, 0x074, 4 },  /* INT 1Dh */
    { 0x32, 0x07C, 4 },  /* INT 1Fh */  { 0x36, 0x10C, 4 },  /* INT 43h */
};

static void vs_xfer(int save, unsigned st, uint32_t es, unsigned buf)
{
    uint8_t h[0x46];
    unsigned crt = vs_crt(), i;
    unsigned d = buf + 0x20u;
    uint8_t w[2];
    for (unsigned part = 0; part < 3; part++) {
        if (!(st & (1u << part)))
            continue;
        uint32_t lin = es + (buf + part * 2u) ;
        if (save) {
            w[0] = (uint8_t)d; w[1] = (uint8_t)(d >> 8);
            (void)x86_guest_copy_in(lin, w, 2);
        } else {
            (void)x86_guest_copy_out(w, lin, 2);
            d = w[0] | (w[1] << 8);
        }
        lin = es + d;
        if (part == 0) {                        /* VGA registers */
            if (save) {
                memset(h, 0, sizeof h);
                h[0] = in8(0x3C4); h[1] = in8(0x3D4); h[2] = in8(0x3CE);
                in8(crt + 6u);
                h[3] = in8(0x3C0); h[4] = in8(0x3CA);
                for (i = 1; i < 5; i++) h[4 + i] = idx_rd(0x3C4, i);
                h[9] = in8(0x3CC);
                for (i = 0; i < 0x19; i++) h[0x0A + i] = idx_rd(crt, i);
                for (i = 0; i < 0x14; i++) h[0x23 + i] = attr_rd(crt, i);
                for (i = 0; i < 9; i++) h[0x37 + i] = idx_rd(0x3CE, i);
                h[0x40] = (uint8_t)crt; h[0x41] = (uint8_t)(crt >> 8);
                attr_on(crt);
                (void)x86_guest_copy_in(lin, h, 0x46);
            } else {
                (void)x86_guest_copy_out(h, lin, 0x46);
                crt = h[0x40] | (h[0x41] << 8);
                outw(0x3C4, 0x0100);
                for (i = 1; i < 5; i++) outw(0x3C4, i | (h[4 + i] << 8));
                out8(0x3C2, h[9]);
                outw(0x3C4, 0x0300);
                outw(crt, 0x0011);
                for (i = 0; i < 0x19; i++) outw(crt, i | (h[0x0A + i] << 8));
                for (i = 0; i < 0x14; i++) attr_wr(crt, i, h[0x23 + i]);
                for (i = 0; i < 9; i++) outw(0x3CE, i | (h[0x37 + i] << 8));
                out8(crt + 6u, h[4]);
                out8(0x3C4, h[0]); out8(0x3D4, h[1]); out8(0x3CE, h[2]);
                in8(crt + 6u);
                out8(0x3C0, h[3]);
            }
            d += 0x46u;
        } else if (part == 1) {                 /* BIOS data and vectors */
            if (save) {
                h[0] = rd8(0x410u) & 0x30u;
                for (i = 0; i < 7; i++)
                    (void)x86_guest_copy_out(h + vs_bda[i][0], vs_bda[i][1], vs_bda[i][2]);
                (void)x86_guest_copy_in(lin, h, 0x3A);
            } else {
                (void)x86_guest_copy_out(h, lin, 0x3A);
                h[0] |= rd8(0x410u) & 0xCFu;
                (void)x86_guest_copy_in(0x410u, h, 1);
                for (i = 0; i < 7; i++)
                    (void)x86_guest_copy_in(vs_bda[i][1], h + vs_bda[i][0], vs_bda[i][2]);
            }
            d += 0x3Au;
        } else {                                /* the DAC, 48 entries at a time */
            if (save) {
                h[0] = 0; h[1] = 0; h[2] = x86_vga_dac_get_mask();
                (void)x86_guest_copy_in(lin, h, 3);
                x86_vga_dac_set_read_index(0);
                for (i = 0; i < 0x300u; i += 0x30u) {
                    for (unsigned j = 0; j < 0x30u; j++) h[j] = x86_vga_dac_read();
                    (void)x86_guest_copy_in(lin + 3u + i, h, 0x30);
                }
                h[0] = attr_rd(crt, 0x14);
                (void)x86_guest_copy_in(lin + 0x303u, h, 1);
                attr_on(crt);
            } else {
                (void)x86_guest_copy_out(h, lin, 3);
                x86_vga_dac_set_mask(h[2]);
                unsigned wi = h[1];
                for (i = 0; i < 0x300u; i += 0x30u) {
                    (void)x86_guest_copy_out(h, lin + 3u + i, 0x30);
                    x86_vga_dac_set_block(i / 3u, 16, h);
                }
                (void)x86_guest_copy_out(h, lin + 0x303u, 1);
                attr_wr(crt, 0x14, h[0]);
                attr_on(crt);
                x86_vga_dac_set_write_index((uint8_t)wi);
            }
        }
    }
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
    if (ah == 0x1C) {                   /* video state: size / save / restore */
        unsigned st = cpu_state_ptr->regs[1] & 7u;
        unsigned bx = cpu_state_ptr->regs[3] & 0xFFFFu;
        if (!st || al > 2u) { x86_set_al(0); return 1; }
        if (al == 0) {
            unsigned sz = 0x20u + (st & 1u ? 0x46u : 0) + (st & 2u ? 0x3Au : 0)
                        + (st & 4u ? 0x303u : 0);
            x86_set_bx((uint16_t)((sz - 1u) / 64u + 1u));
        } else {
            vs_xfer(al == 1, st, cpu_state_ptr->segs[0].base, bx);
        }
        x86_set_al(0x1C);
        return 1;
    }
    return -1;
}
