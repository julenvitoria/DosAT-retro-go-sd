/*
 * MODULE UMB: INT 21h AX=5803h, linking the upper memory blocks into DOS's
 * chain and out of it again, as DOSBox-X does (src/dos/dos_memory.cpp,
 * DOS_LinkUMBsToMemChain). Nobody has upper memory until they ask: the 64 KB
 * at D000h become guest pages on the first link, the same pages, and the same
 * way, as the first XMS AH=10h (x86_xms.c). What XMS has handed out is not
 * linked, and once linked XMS has none left, as under DOS=UMB.
 *
 * The chain then runs on from conventional memory over the video memory and
 * the ROMs, which are one block DOS owns, into the upper blocks; the core's
 * own walk (x86_dos.c) needs nothing else.
 */
#include <stdint.h>
#include <string.h>

#include "cutils.h"
#include "x86_cpu.h"
#include "x86_pager.h"
#include "x86_xms.h"
#include "x86_mod.h"
#include "x86_dos_mod.h"

X86_MOD_KEY(0x21, 0x58, 0x03)

#define FIRST_MCB  X86_DOS_ARENA_SEG
#define LOW_END    0x9FFFu              /* the paragraph after the low arena */

static uint8_t *mcb(uint16_t seg)
{
    return x86_guest_ptr((uint32_t)seg << 4, 16);
}

static void put(uint16_t seg, uint8_t type, uint16_t owner, uint16_t size)
{
    uint8_t *p = mcb(seg);
    if (!p)
        return;
    p[0] = type;
    p[1] = (uint8_t)owner; p[2] = (uint8_t)(owner >> 8);
    p[3] = (uint8_t)size;  p[4] = (uint8_t)(size >> 8);
}

/* The header of the last block below LOW_END, or 0 if the chain is broken. */
static uint16_t last_low(void)
{
    uint32_t seg = FIRST_MCB;
    for (;;) {
        const uint8_t *p = mcb((uint16_t)seg);
        if (!p || (p[0] != 'M' && p[0] != 'Z'))
            return 0;
        uint32_t next = seg + 1u + p[3] + ((uint32_t)p[4] << 8);
        if (next == LOW_END)
            return (uint16_t)seg;
        if (next > LOW_END || p[0] == 'Z')
            return 0;
        seg = next;
    }
}

X86_MOD_ENTRY int umb_entry(unsigned vec, unsigned ah, unsigned al)
{
    const uint16_t bx = (uint16_t)cpu_state_ptr->regs[3];
    (void)vec; (void)ah; (void)al;

    const uint16_t last = bx <= 1u ? last_low() : 0;
    if (bx && !x86_dos_umb_head) {
        /* The first link: all that XMS has not handed out. */
        const uint16_t used = x86_xms_umb_used;
        if (!last || used >= X86_UMB_PARAS - 16u) {
            x86_dos_fail(0x01);
            return 1;
        }
        x86_xms_umb_map();
        x86_xms_umb_used = X86_UMB_PARAS;
        x86_dos_umb_head = (uint16_t)(X86_UMB_SEG + used);
        put(x86_dos_umb_head, 'Z', 0, (uint16_t)(X86_UMB_PARAS - used - 1u));
        put(LOW_END, 'M', 0x0008u, (uint16_t)(x86_dos_umb_head - LOW_END - 1u));
    }
    if (!last) {
        x86_dos_fail(bx <= 1u ? 0x07 : 0x01);   /* 7: the chain is destroyed */
        return 1;
    }
    mcb(last)[0] = bx ? 'M' : 'Z';
    x86_dos_umb_linked = (uint8_t)bx;
    x86_dos_ok();
    return 1;
}
