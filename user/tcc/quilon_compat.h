/* Included before every TinyCC source (-include): adapts Quilon's libc to the
 * POSIX calls TinyCC expects.  See ROADMAP3 17.3. */
#ifndef QUILON_TCC_COMPAT_H
#define QUILON_TCC_COMPAT_H
#include <unistd.h>
#include <fcntl.h>
#include <sys/types.h>
/* TinyCC calls the POSIX 3-argument open(); route it to the flag-aware version. */
#define open(...) quilon_open(__VA_ARGS__)
#endif
