/* Quilon has no mmap; user pages are already readable/writable/executable, so
 * mprotect is a successful no-op (TinyCC's -run needs it). */
#ifndef _SYS_MMAN_H
#define _SYS_MMAN_H
#include <stddef.h>
#define PROT_NONE  0
#define PROT_READ  1
#define PROT_WRITE 2
#define PROT_EXEC  4
int mprotect(void *addr, size_t len, int prot);
#endif
