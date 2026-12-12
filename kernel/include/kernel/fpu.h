#ifndef _KERNEL_FPU_H
#define _KERNEL_FPU_H
struct process;
/* fpu_init -- enable the x87 unit (CR0.EM=0, MP=1, NE=1) and fninit. */
void fpu_init(void);
/* fpu_switch -- save prev's x87 state and load next's (fresh if never run).
 * Called with interrupts off, immediately before context_switch(). */
void fpu_switch(struct process *prev, struct process *next);
#endif
