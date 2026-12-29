/*
 * Loadable modules -- see x86_mod.h for the design.
 *
 * All of this is cold (it runs once per module per guest reset, plus a table
 * walk per call no core handler answers), so it lives in RAM_UC with the
 * other cold code and costs the guest no frame.
 */
#include <stdint.h>
#include <string.h>

#include "cutils.h"
#include "x86_cpu.h"
#include "x86_pager.h"
#include "x86_mod.h"

volatile uint32_t x86_mod_loads, x86_mod_calls, x86_mod_refused;
volatile uint32_t x86_mod_resident;

static x86_mod_read_fn mod_read;
static uint8_t  *slot_base;
static uint32_t  slot_bytes;
static uint8_t   slot_lent;
static uint32_t  mod_bad;               /* bit i: module i was refused   */
static x86_mod_entry_fn mod_entry[32];  /* valid where x86_mod_resident  */

void x86_mod_set_reader(x86_mod_read_fn rd) { mod_read = rd; }

__attribute__((weak)) x86_mod_entry_fn x86_mod_static_entry(unsigned mod)
{
    (void)mod;
    return 0;
}

void x86_mod_set_slot(void *base, uint32_t bytes, int lent)
{
    slot_base = (uint8_t *)base;
    slot_bytes = bytes;
    slot_lent = (uint8_t)(lent != 0);
    x86_mod_resident = 0;
}

void x86_mod_reset(void)
{
    x86_mod_resident = 0;
    mod_bad = 0;
    x86_mod_refused = X86_MOD_ERR_NONE;
}

/* Code was just written through the D-cache: push it to memory, then make
   the I-side forget anything it fetched from these addresses before. */
X86_UC_TEXT(x86_mod_sync_caches) void x86_mod_sync_caches(uint8_t *p, uint32_t n)
{
    volatile uint32_t *const dccmvac = (volatile uint32_t *)0xE000EF68u;
    volatile uint32_t *const iciallu = (volatile uint32_t *)0xE000EF50u;
    uint32_t a = (uint32_t)(uintptr_t)p & ~31u;
    const uint32_t end = (uint32_t)(uintptr_t)p + n;
    __asm volatile ("dsb" ::: "memory");
    for (; a < end; a += 32u)
        *dccmvac = a;
    __asm volatile ("dsb" ::: "memory");
    *iciallu = 0;
    __asm volatile ("dsb\n\tisb" ::: "memory");
}

X86_UC_TEXT(mod_refuse) static int mod_refuse(unsigned m, uint32_t why)
{
    mod_bad |= 1u << m;
    x86_mod_refused = why;
    return -1;
}

X86_UC_TEXT(mod_load) static int mod_load(unsigned m)
{
    x86_mod_header_t h;

    if (!slot_base || !mod_read)
        return mod_refuse(m, X86_MOD_ERR_NOSLOT);
    /* The header first, into the stack: nothing is evicted for a file that
       turns out to be from another build. */
    if (mod_read(x86_mod_names[m], &h, 0, sizeof(h)) != 0)
        return mod_refuse(m, X86_MOD_ERR_READ);
    if (h.magic != X86_MOD_MAGIC || h.abi != X86_MOD_ABI)
        return mod_refuse(m, X86_MOD_ERR_MAGIC);
    if (h.build_id != x86_mod_build_id)
        return mod_refuse(m, X86_MOD_ERR_BUILD);
    /* Each module was linked at its own place in the slot (mod_pack.py lays
       them end to end), so any set of them can be resident at once. */
    const uint32_t base = (uint32_t)(uintptr_t)slot_base;
    if (h.load_addr < base || h.load_addr >= base + slot_bytes
        || h.entry < h.load_addr || h.entry >= h.load_addr + h.image_bytes)
        return mod_refuse(m, X86_MOD_ERR_ADDR);
    const uint32_t room = base + slot_bytes - h.load_addr;
    if (h.image_bytes > room || h.bss_bytes > room - h.image_bytes)
        return mod_refuse(m, X86_MOD_ERR_SIZE);
    uint8_t *const at = (uint8_t *)(uintptr_t)h.load_addr;

    /* Take the slot back from the guest: whatever pages it held are written
       out like any other eviction, and come back on their next touch. */
    if (slot_lent) {
        x86_pager_unlend_slot(2);
        slot_lent = 0;
    }
    if (mod_read(x86_mod_names[m], at, sizeof(h), h.image_bytes) != 0)
        return mod_refuse(m, X86_MOD_ERR_READ);
    memset(at + h.image_bytes, 0, h.bss_bytes);
    x86_mod_sync_caches(at, h.image_bytes + h.bss_bytes);
    mod_entry[m] = (x86_mod_entry_fn)(uintptr_t)h.entry;
    x86_mod_resident = (x86_mod_resident & ~h.over) | 1u << m;
    x86_mod_loads++;
    return 0;
}

X86_UC_TEXT(x86_mod_call) int x86_mod_call(unsigned vec, unsigned ah, unsigned al)
{
    int m = -1;

    /* An exact AL beats a range, wherever it sits in the table. */
    for (unsigned i = 0; i < x86_mod_key_count; i++) {
        const x86_mod_key_t *k = &x86_mod_keys[i];
        if (k->vec != vec)
            continue;
        if (k->mod & X86_MOD_KEY_ANY) {
            if (m < 0 && ah >= k->ah && ah <= k->al)
                m = k->mod & X86_MOD_KEY_IDX;
        } else if (k->ah == ah && k->al == al) {
            m = k->mod;
            break;
        }
    }
    if (m < 0 || (unsigned)m >= x86_mod_count || m >= 32 || (mod_bad & (1u << m)))
        return -1;
    x86_mod_entry_fn st = x86_mod_static_entry((unsigned)m);
    if (st) {
        int r = st(vec, ah, al);
        if (r >= 0)
            x86_mod_calls++;
        return r;
    }
    if (!(x86_mod_resident & (1u << m)) && mod_load((unsigned)m) != 0)
        return -1;
    int r = mod_entry[m](vec, ah, al);
    if (r >= 0)
        x86_mod_calls++;
    return r;
}
