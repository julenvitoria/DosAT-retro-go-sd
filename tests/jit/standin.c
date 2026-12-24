/*
 * standin.c -- a toy translator with the interface of x86_jit.c, to prove the
 * bench itself (bench.py --standin): MOV r32,r32, MOV r32,imm32, ADD r32,r32
 * and JMP rel8, one block per call. X86_STANDIN_BUG=1 makes ADD wrong (SUB
 * flags, off by one), 2 leaves the instruction cache as it was, so that the
 * bench can be seen to catch it. Never part of a core.
 */
#include <stdint.h>
#include <string.h>
#include "cutils.h"
#include "x86_cpu.h"
#include "x86_pager.h"
#include "x86_jit.h"

volatile uint32_t x86_jit_hold, x86_jit_allflags;
volatile uint32_t x86_jit_bytes;
static uint16_t wpage[X86_JIT_WPAGES];
uint16_t *x86_jit_wpage = wpage;
static uint16_t *base, *lim, *out;
static const uint8_t HR[8] = { 3, 4, 5, 6, 7, 10, 11, 12 };

int x86_jit_init(void *mem, uint32_t bytes) { base = out = mem; lim = base + bytes / 2; memset(wpage, 0xFF, sizeof wpage); return 0; }
void x86_jit_flush(void) { out = base; x86_jit_bytes = 0; memset(wpage, 0xFF, sizeof wpage); }
void x86_jit_wrote(uint32_t lin, uint32_t n) { (void)lin; (void)n; }
void x86_jit_gone(uint32_t page) { (void)page; }

static void e16(uint32_t v) { *out++ = (uint16_t)v; }
static void e32(uint32_t v) { e16(v >> 16); e16(v); }
static void movi(int rd, uint32_t v)
{
    for (int t = 0; t < 2; t++, v >>= 16)
        e32((t ? 0xF2C00000u : 0xF2400000u) | ((v >> 12) & 15) << 16 | ((v >> 11) & 1) << 26 | ((v >> 8) & 7) << 12 | rd << 8 | (v & 255));
}
static void sync_code(uint32_t from, uint32_t to)
{
    for (uint32_t x = from & ~31u; x < to; x += 32u) *(volatile uint32_t *)0xE000EF64u = x;            /* DCCMVAU */
#if X86_STANDIN_BUG != 2
    for (uint32_t x = from & ~31u; x < to; x += 32u) *(volatile uint32_t *)0xE000EF58u = x;            /* ICIMVAU */
#endif
}
uint32_t x86_jit_translate(uint32_t eip)
{
    uint8_t c[16]; uint16_t *start = out; uint32_t n = 0; const uint32_t pc = eip;
    if (lim - out < 512) return 0;
    for (; n < 32; n++) {
        const uint8_t *f = (const uint8_t *)(uintptr_t)x86_pager_fault(eip, 0);
        if (!f || (eip & 0xFFF) > 0xFF0) break;
        memcpy(c, f, sizeof c);
        if (c[0] == 0x89 && c[1] >= 0xC0) { e16(0x4600 | (HR[c[1] & 7] & 8) << 4 | HR[(c[1] >> 3) & 7] << 3 | (HR[c[1] & 7] & 7)); eip += 2; }
        else if ((c[0] & 0xF8) == 0xB8) { uint32_t v; memcpy(&v, c + 1, 4); movi(HR[c[0] & 7], v); eip += 5; }
        else if (c[0] == 0x01 && c[1] >= 0xC0) {
            int d = HR[c[1] & 7], s = HR[(c[1] >> 3) & 7];
#if X86_STANDIN_BUG == 1
            e32(0xF1000001u | s << 16 | s << 8);                                /* add s,s,#1 */
#endif
            e32(0xEB100000u | d << 16 | d << 8 | s);                            /* adds.w d,d,s */
            e32(0xF3EF8000u);                                                   /* mrs r0,apsr */
            e32(0xF8D80000u | 1 << 12 | __builtin_offsetof(X86CPUState, eflags));      /* ldr r1,[r8,#eflags] */
            e32(0xEA4F7290u);                                                   /* lsr r2,r0,#30 */
            e32(0xF3621187u);                                                   /* bfi r1,r2,#6,#2 */
            e32(0xF3C07240u); e32(0xF3620100u);                                 /* CF: ubfx r2,r0,#29,#1; bfi r1,r2,#0,#1 */
            e32(0xF3C07200u); e32(0xF36221CBu);                                 /* OF: ubfx r2,r0,#28,#1; bfi r1,r2,#11,#1 */
            e32(0xF8C80000u | 1 << 12 | __builtin_offsetof(X86CPUState, eflags));
            e32(0xF8880000u | d << 12 | __builtin_offsetof(X86CPUState, pf_src));      /* strb d,[r8,#pf_src] */
            eip += 2;
        } else if (c[0] == 0xEB) { eip += 2 + (int8_t)c[1]; n++; break; }
        else break;
    }
    if (!n) return 0;
    e32(0xE8881CF8u);                                                           /* stmia r8,{r3-r7,r10-r12} */
    movi(0, n); movi(10, eip);
    extern void standin_out(void); movi(1, (uint32_t)(uintptr_t)standin_out); e16(0x4708);
    while ((uintptr_t)out & 3) e16(0xBF00);
    x86_jit_bytes = (uint32_t)((uint8_t *)out - (uint8_t *)base); sync_code((uint32_t)(uintptr_t)start, (uint32_t)(uintptr_t)out);
    wpage[(pc >> 12) & (X86_JIT_WPAGES - 1u)] = (uint16_t)(pc >> 12);
    guest_page_table_ptr[(pc >> 12) & 0xFFF] = FOLD_INVALID;
    return (uint32_t)(uintptr_t)start | 1u;
}
__attribute__((naked)) void x86_jit_enter(void)
{
    __asm__ volatile("str.w r11,[r8,%0]\n ldmia.w r8,{r3-r7,r10-r12}\n bx r1" :: "i"(__builtin_offsetof(X86CPUState, eflags)));
}
__attribute__((naked)) void standin_out(void)
{
    __asm__ volatile("ldr.w r1,[r8,%1]\n subs r1,r1,r0\n str.w r1,[r8,%1]\n ldr.w r11,[r8,%0]\n ldr pc,=x86_interp_new_eip\n .ltorg"
                     :: "i"(__builtin_offsetof(X86CPUState, eflags)), "i"(__builtin_offsetof(X86CPUState, pit_counter)));
}
