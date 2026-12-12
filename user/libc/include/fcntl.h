/* Quilon user libc -- fcntl.h.  The raw syscall open(path) has no flags; the
 * flag-taking POSIX open() is quilon_open(), which quilon_compat.h-style code
 * can #define open to.  Semantics are emulated on the VFS (no truncate or
 * O_CREAT syscalls): O_TRUNC = remove + create, O_CREAT = create if missing. */
#ifndef _FCNTL_H
#define _FCNTL_H
#define O_RDONLY 0
#define O_WRONLY 1
#define O_RDWR   2
#define O_CREAT  0x040
#define O_EXCL   0x080
#define O_TRUNC  0x200
#define O_APPEND 0x400
#define O_BINARY 0
int quilon_open(const char *path, int flags, ...);
#endif
