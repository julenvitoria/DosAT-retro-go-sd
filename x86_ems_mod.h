/*
 * The part of x86_ems.c the EMS40 module uses (mods/ems40.c, x86_mod.h):
 * the handle table and window state, and the helpers, exported from
 * x86_ems.c under x86_ems_ names by alias.
 */
#ifndef X86_EMS_MOD_H
#define X86_EMS_MOD_H
#include <stdint.h>
#include "x86_ems.h"

#define EMS_NO_PAGE  0xFFFFu

typedef struct {
    uint8_t  used;
    uint8_t  saved;                 /* AH=47h has stored a map for it       */
    uint16_t first;                 /* first GLOBAL logical page it owns    */
    uint16_t count;
    uint16_t save_h[X86_EMS_WINDOWS];
    uint16_t save_l[X86_EMS_WINDOWS];
    char     name[8];               /* AH=53h; all zero = no name           */
} ems_handle_t;

#define EMS_MAP_BYTES  (4u * X86_EMS_WINDOWS)  /* AH=4Eh's map, one entry a window */

ems_handle_t *x86_ems_get(uint16_t handle);/* NULL unless allocated        */
void x86_ems_account(void);                /* refresh the probe counters   */
uint32_t x86_ems_free_pages(void);
void x86_ems_unmap_window(uint32_t w);
int x86_ems_make_room(ems_handle_t *h, uint32_t want);  /* free pages right after h; 0 = done */
extern ems_handle_t x86_ems_h[X86_EMS_HANDLES];
extern uint16_t x86_ems_win_handle[X86_EMS_WINDOWS];
extern uint16_t x86_ems_win_lpage[X86_EMS_WINDOWS];
extern uint32_t x86_ems_pages;             /* logical pages advertised     */

#endif
