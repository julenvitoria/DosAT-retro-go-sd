/*
 * MODULE ANSI: what a program writes to the console after ESC [ -- colours,
 * the cursor, clearing -- as ANSI.SYS does it and as DOSBox-X's CON device
 * always does (dos/dev_con.h, The DOSBox Team, GPL v2 or later; the meanings
 * are its, the code is not). x86_con_put() (x86_dos.c) gathers a sequence into
 * x86_con and calls here with its last character. Not done: reassigned keys
 * (p), inserted and deleted lines (L, M), screen modes (h, l).
 * On the card as /cores/dosat/ANSI.BIN (x86_mod.h), in the same place of the
 * slot as VBIOS: one goes when the other comes (scripts/mod_pack.py, OVER).
 */
#include <stdint.h>
#include <string.h>

#include "cutils.h"
#include "x86_cpu.h"
#include "x86_mod.h"

X86_MOD_KEY(0x29, 0x1B, 0x00)

static void type(unsigned v)
{
    if (v >= 10u)
        x86_kb_push(2, (uint8_t)('0' + v / 10u));
    x86_kb_push(2, (uint8_t)('0' + v % 10u));
}

X86_MOD_ENTRY int ansi_entry(unsigned vec, unsigned ah, unsigned al)
{
    static const uint8_t irgb[8] = { 0, 4, 2, 6, 1, 5, 3, 7 };
    unsigned a[8] = { 0 }, n = 0, i;
    const uint8_t *bda = x86_guest_ptr(0x44Au, 1);
    const unsigned cols = bda && *bda ? *bda : 80u;
    const unsigned at = x86_video_get_cursor();
    unsigned col = at & 0xFFu, row = at >> 8, attr = x86_con.attr, by;

    (void)vec; (void)ah; (void)al;
    for (i = 2; i < x86_con.n - 1u; i++) {
        const unsigned c = x86_con.s[i];
        if (c - '0' < 10u)
            a[n] = (a[n] * 10u + (c - '0')) & 0xFFu;
        else if (c == ';' && n < 7u)
            n++;
    }
    by = a[0] ? a[0] : 1u;
    switch (x86_con.s[i]) {
    case 'm':
        for (i = 0; i <= n; i++) {
            const unsigned v = a[i];
            if (v == 0)            attr = 0x07;
            else if (v == 1)       attr |= 0x08;
            else if (v == 5)       attr |= 0x80;
            else if (v == 7)       attr = 0x70;
            else if (v - 30u < 8u) attr = (attr & 0xF8u) | irgb[v - 30u];
            else if (v - 40u < 8u) attr = (attr & 0x8Fu) | (unsigned)irgb[v - 40u] << 4;
        }
        x86_con.attr = (uint8_t)attr;
        return 1;
    case 'H': case 'f':
        row = by - 1u;
        col = a[1] ? a[1] - 1u : 0;
        break;
    case 'A': row = by > row ? 0 : row - by; break;
    case 'B': row += by; break;
    case 'C': col += by; break;
    case 'D': col = by > col ? 0 : col - by; break;
    case 'n':                       /* where is the cursor: ESC [ row ; col R, typed */
        if (a[0] == 6u) {
            x86_kb_push(1, 0x1B);
            x86_kb_push(0x1A, '[');
            type(row + 1u);
            x86_kb_push(0x27, ';');
            type(col + 1u);
            x86_kb_push(0x13, 'R');
        }
        return 1;
    case 's': x86_con.saved = (uint16_t)at; return 1;
    case 'u': col = x86_con.saved & 0xFFu; row = x86_con.saved >> 8; break;
    case 'J':
        for (row = 0; row < 25u; row++) {
            x86_video_set_cursor(0, (uint8_t)row);
            x86_video_putc_attr(' ', attr, (uint16_t)cols);
        }
        col = row = 0;
        break;
    case 'K':
        x86_video_putc_attr(' ', attr, (uint16_t)(cols - col));
        return 1;
    default:
        return 1;
    }
    if (row > 24u) row = 24u;
    if (col >= cols) col = cols - 1u;
    x86_video_set_cursor((uint8_t)col, (uint8_t)row);
    return 1;
}
