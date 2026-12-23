/* Forced into every file of the bench: what x86_jit.c imports, declared here
   as well so that the bench compiles before the core's headers have it. */
#ifndef BENCH_DECL_H
#define BENCH_DECL_H
#ifndef __ASSEMBLER__
#include <stdint.h>
uint8_t *x86_pager_frame(uint32_t page);
#endif
#endif
