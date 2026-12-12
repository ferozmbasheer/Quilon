#ifndef _KERNEL_DEMOS_H
#define _KERNEL_DEMOS_H

/*
 * Kernel self-demos for OS development and debugging.
 *
 * These used to run on every boot.  They now run only on request, through the
 * `demo` shell command (kernel ring-0 shell and ring-3 shell via SYS_DEMO), so
 * a normal boot stays quiet and fast.  Everything here is safe to run on a
 * live system: no demo resets the process table or leaves a process behind.
 *
 *   demo            list the demos
 *   demo <name>     run one
 *   demo all        run every demo
 */

/* Run the demo called `name` ("all" runs every one).  Returns 0, or -1 if
 * there is no such demo. */
int  demo_run(const char *name);

/* Print the available demos. */
void demo_list(void);

#endif
