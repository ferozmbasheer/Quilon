/* errno support (ROADMAP3 17.0.2).  Syscalls return -1 on failure; the stubs in
 * syscall.S then call __errno_refresh to copy the kernel's reason (SYS_ERRNO)
 * into this process-wide variable.  Not per-thread (see pthread.h). */
#include <errno.h>

int errno;

/* Called from syscall.S with EAX = -1: must preserve EAX and all other
 * registers the stub's caller expects (ECX/EDX are caller-saved in the C ABI
 * but the stubs' callers may not assume that, so save them too). */
void __errno_refresh_c(void)
{
    int e;
    __asm__ volatile ("int $0x80" : "=a"(e) : "a"(62) : "memory");
    errno = e;
}

__asm__(
    ".global __errno_refresh\n"
    "__errno_refresh:\n"
    "    pushl %eax\n    pushl %ecx\n    pushl %edx\n"
    "    call  __errno_refresh_c\n"
    "    popl  %edx\n    popl  %ecx\n    popl  %eax\n"
    "    ret\n");
