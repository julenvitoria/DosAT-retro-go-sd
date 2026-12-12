/*
 * MODULE EMS40: the EMS 4.0 calls few titles make -- reallocate (51h),
 * handle attribute (52h), handle names (53h) and directory (54h), the
 * mappable-address list (58h) and hardware information (59h). They live on
 * the card as /cores/dosat/EMS40.BIN and load on the first such call
 * (x86_mod.h). The 4.0 calls titles lean on every frame -- 4Eh/4Fh/50h maps,
 * 57h moves -- stay in x86_ems.c.
 */
#include <stdint.h>
#include <string.h>

#include "cutils.h"
#include "x86_cpu.h"
#include "x86_mod.h"
#include "x86_ems_mod.h"

X86_MOD_KEY(0x67, 0x51, ANY)
X86_MOD_KEY(0x67, 0x52, ANY)
X86_MOD_KEY(0x67, 0x53, ANY)
X86_MOD_KEY(0x67, 0x54, ANY)
X86_MOD_KEY(0x67, 0x58, ANY)
X86_MOD_KEY(0x67, 0x59, ANY)

/* x86_ems.c's own two are inlined into every caller there: these are copies,
   cheaper than keeping an out-of-line pair in the core for the module. */
static int x86_ems_ok(void) { x86_set_ah(X86_EMM_OK); return 1; }
static int x86_ems_err(uint8_t code)
{
    x86_set_ah(code);
    x86_ems_last_err = code;
    return 1;
}

X86_MOD_ENTRY int ems40_entry(unsigned vec, unsigned func, unsigned al_in)
{
    const uint8_t al = (uint8_t)al_in;
    const uint16_t bx = (uint16_t)cpu_state_ptr->regs[3];
    const uint16_t dx = (uint16_t)cpu_state_ptr->regs[2];
    (void)vec;

    switch (func) {
    case 0x51: {                                /* reallocate pages: BX = new count */
        ems_handle_t *h = x86_ems_get(dx);
        if (!h)
            return x86_ems_err(X86_EMM_BAD_HANDLE);
        if (bx > x86_ems_pages)
            return x86_ems_err(X86_EMM_TOO_MANY);
        if (bx > h->count) {
            /* Grow IN PLACE only: the pages after the block must be free.
               Moving a block would copy its pages through the pagefile. */
            uint32_t s0 = h->first, e0 = (uint32_t)h->first + bx;
            if (e0 > x86_ems_pages)
                return x86_ems_err(X86_EMM_NO_PAGES);
            for (unsigned i = 0; i < X86_EMS_HANDLES; i++) {
                if (!x86_ems_h[i].used || &x86_ems_h[i] == h)
                    continue;
                uint32_t s = x86_ems_h[i].first, e = s + x86_ems_h[i].count;
                if (s < e0 && s0 < e && e > s)
                    return x86_ems_err(X86_EMM_NO_PAGES);
            }
        } else {
            /* A window showing a page that no longer exists lets go of it. */
            for (uint32_t w = 0; w < X86_EMS_WINDOWS; w++)
                if (x86_ems_win_lpage[w] != EMS_NO_PAGE && x86_ems_win_handle[w] == dx
                    && x86_ems_win_lpage[w] >= bx)
                    x86_ems_unmap_window(w);
        }
        h->count = bx;
        x86_ems_account();
        x86_set_bx(bx);
        return x86_ems_ok();
    }
    case 0x52:                                  /* handle attribute */
        if (al == 0 || al == 2) {               /* get: volatile / capability: none */
            x86_set_al(0);
            return x86_ems_ok();
        }
        if (al == 1)                            /* set: only "volatile" exists */
            return (bx & 0xFFu) ? x86_ems_err(0x91u) : x86_ems_ok();
        return x86_ems_err(X86_EMM_BAD_SUBFUNC);
    case 0x54:                                  /* handle directory */
        if (al == 0) {                          /* ES:DI <- {handle, name[8]} each */
            uint32_t lin = cpu_state_ptr->segs[0].base + (uint16_t)cpu_state_ptr->regs[7];
            uint8_t n = 0;
            for (unsigned i = 0; i < X86_EMS_HANDLES; i++) {
                if (!x86_ems_h[i].used)
                    continue;
                uint8_t e[10];
                e[0] = (uint8_t)(i + 1); e[1] = 0;
                memcpy(e + 2, x86_ems_h[i].name, 8);
                x86_guest_copy_in(lin + 10u * n++, e, sizeof e);
            }
            x86_set_al(n);
            return x86_ems_ok();
        }
        if (al == 1) {                          /* find the handle named DS:SI */
            uint8_t want[8];
            if (x86_guest_copy_out(want, cpu_state_ptr->segs[3].base +
                                   (uint16_t)cpu_state_ptr->regs[6], 8) != 8)
                return x86_ems_err(X86_EMM_SOFT_ERR);
            for (unsigned i = 0; i < X86_EMS_HANDLES; i++)
                if (x86_ems_h[i].used && !memcmp(x86_ems_h[i].name, want, 8)) {
                    x86_set_dx((uint16_t)(i + 1));
                    return x86_ems_ok();
                }
            return x86_ems_err(0xA0u);              /* not found */
        }
        if (al == 2) {                          /* total handles */
            x86_set_bx(X86_EMS_HANDLES);
            return x86_ems_ok();
        }
        return x86_ems_err(X86_EMM_BAD_SUBFUNC);
    case 0x58:                                  /* mappable physical address array */
        if (al > 1)
            return x86_ems_err(X86_EMM_BAD_SUBFUNC);
        if (al == 0) {                          /* ES:DI <- {segment, page} each */
            uint32_t lin = cpu_state_ptr->segs[0].base + (uint16_t)cpu_state_ptr->regs[7];
            for (unsigned w = 0; w < X86_EMS_WINDOWS; w++) {
                uint16_t seg = (uint16_t)(X86_EMS_FRAME_SEG + w * (X86_EMS_PAGE_SIZE >> 4));
                uint8_t e[4] = { (uint8_t)seg, (uint8_t)(seg >> 8), (uint8_t)w, 0 };
                x86_guest_copy_in(lin + 4u * w, e, sizeof e);
            }
        }
        x86_set_cx(X86_EMS_WINDOWS);
        return x86_ems_ok();
    case 0x59:                                  /* hardware information */
        if (al == 0) {                          /* ES:DI <- five words */
            uint8_t e[10] = { 0x00, 0x04,       /* raw page: 400h paragraphs */
                              0, 0,             /* alternate register sets */
                              EMS_MAP_BYTES, 0, /* context save area */
                              0, 0, 0, 0 };     /* DMA sets, DMA mode */
            x86_guest_copy_in(cpu_state_ptr->segs[0].base +
                              (uint16_t)cpu_state_ptr->regs[7], e, sizeof e);
            return x86_ems_ok();
        }
        if (al == 1) {                          /* raw pages: free / total */
            x86_set_bx((uint16_t)x86_ems_free_pages());
            x86_set_dx((uint16_t)x86_ems_pages);
            return x86_ems_ok();
        }
        return x86_ems_err(X86_EMM_BAD_SUBFUNC);

    case 0x53: {                                /* get / set handle name */
        /* EMS 4.0. Master of Orion names every handle it allocates
           (AX=5301h straight after AH=43h) and reads the names back. Eight
           bytes, not a string: zero padding is part of the name. */
        ems_handle_t *h = x86_ems_get(dx);
        if (!h)
            return x86_ems_err(X86_EMM_BAD_HANDLE);
        if (al == 0) {
            uint32_t dst = cpu_state_ptr->segs[0].base
                           + (cpu_state_ptr->regs[7] & 0xFFFFu);
            if (x86_guest_copy_in(dst, h->name, 8) != 8)
                return x86_ems_err(X86_EMM_SOFT_ERR);
            return x86_ems_ok();
        }
        if (al == 1) {
            uint32_t src = cpu_state_ptr->segs[3].base
                           + (cpu_state_ptr->regs[6] & 0xFFFFu);
            char nm[8];
            if (x86_guest_copy_out(nm, src, 8) != 8)
                return x86_ems_err(X86_EMM_SOFT_ERR);
            for (unsigned i = 0; i < X86_EMS_HANDLES; i++) {
                const char z[8] = {0};
                if (x86_ems_h[i].used && &x86_ems_h[i] != h && memcmp(nm, z, 8)
                    && !memcmp(x86_ems_h[i].name, nm, 8))
                    return x86_ems_err(0xA1u);      /* name already in use */
            }
            memcpy(h->name, nm, 8);
            return x86_ems_ok();
        }
        return x86_ems_err(X86_EMM_BAD_SUBFUNC);
    }
    default:
        return -1;
    }
}
