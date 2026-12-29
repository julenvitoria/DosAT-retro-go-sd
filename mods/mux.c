/*
 * MODULE MUX: INT 2Fh (multiplex) calls that need an answer other than
 * "registers untouched" (which already reads as "not installed"):
 *   AX=1680h  release time slice: AL=00h, done.
 *   AX=1A00h  ANSI.SYS: AL=FFh, there (module ANSI).
 *   AX=4A01h  free HMA space, AX=4A02h allocate HMA: DOS here keeps nothing
 *             in the HMA (XMS hands it out whole), so as DOSBox-X answers
 *             with no DOS HMA: BX=0, ES:DI=FFFF:FFFF. Untouched, BX came back
 *             as whatever the caller had put there -- a size it would trust.
 * On the card as /cores/dosat/MUX.BIN (x86_mod.h).
 */
#include <stdint.h>
#include <string.h>

#include "cutils.h"
#include "x86_cpu.h"
#include "x86_mod.h"

X86_MOD_KEY(0x2F, 0x16, 0x80)
X86_MOD_KEY(0x2F, 0x1A, 0x00)
X86_MOD_KEY(0x2F, 0x4A, 0x01)
X86_MOD_KEY(0x2F, 0x4A, 0x02)

X86_MOD_ENTRY int mux_entry(unsigned vec, unsigned ah, unsigned al)
{
    (void)vec;
    if (ah == 0x16 && al == 0x80) {
        x86_set_al(0);
        return 1;
    }
    if (ah == 0x1A && al == 0) {
        x86_set_al(0xFF);
        return 1;
    }
    if (ah == 0x4A && (al == 0x01 || al == 0x02)) {
        x86_set_bx(0);
        cpu_state_ptr->regs[7] = (cpu_state_ptr->regs[7] & 0xFFFF0000u) | 0xFFFFu;
        cpu_state_ptr->segs[0].sel = 0xFFFF;
        cpu_state_ptr->segs[0].base = 0xFFFF0u;
        return 1;
    }
    return -1;
}
