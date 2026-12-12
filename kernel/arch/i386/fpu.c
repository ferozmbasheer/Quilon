/*
 * x87 FPU context handling.
 *
 * Eager switching: every context switch does fnsave (prev) + frstor (next).
 * That is ~100 bytes of state, cheap enough that the lazy CR0.TS / #NM scheme
 * is not worth its complexity here.  SSE is not used (user code is built for
 * plain i686 x87), so FXSAVE is not needed.
 */
#include <stdint.h>
#include <kernel/fpu.h>
#include <kernel/process.h>

void fpu_init(void)
{
    uint32_t cr0;
    __asm__ volatile ("mov %%cr0, %0" : "=r"(cr0));
    cr0 &= ~(1u << 2);                 /* EM = 0: real x87 instructions   */
    cr0 &= ~(1u << 3);                 /* TS = 0                          */
    cr0 |= (1u << 1) | (1u << 5);      /* MP, NE: native FP error reports */
    __asm__ volatile ("mov %0, %%cr0" :: "r"(cr0));
    __asm__ volatile ("fninit");
}

void fpu_switch(process_t *prev, process_t *next)
{
    __asm__ volatile ("fnsave %0" : "=m"(*(uint8_t (*)[108])prev->fpu_state));
    prev->fpu_valid = 1;
    if (next->fpu_valid)
        __asm__ volatile ("frstor %0" :: "m"(*(uint8_t (*)[108])next->fpu_state));
    /* else: fnsave left the FPU in its init state, which is what a new
     * process wants. */
}
