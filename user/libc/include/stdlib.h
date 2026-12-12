/*
 * Quilon user-space libc -- stdlib.h
 *
 * malloc/free are implemented on top of the sbrk() syscall using a simple
 * first-fit block allocator.  The heap starts at USER_HEAP_START (0x800000)
 * on the first allocation.
 */

#ifndef _STDLIB_H
#define _STDLIB_H

#include <stddef.h>

void  *malloc(size_t size);
void   free(void *ptr);
void  *calloc(size_t n, size_t size);
void  *realloc(void *ptr, size_t size);
int    atoi(const char *s);
long   atol(const char *s);
double strtod(const char *s, char **end);
float  strtof(const char *s, char **end);
long double strtold(const char *s, char **end);
double atof(const char *s);
long   strtol(const char *s, char **end, int base);
unsigned long strtoul(const char *s, char **end, int base);
int    abs(int v);
long long llabs(long long v);
long long strtoll(const char *s, char **end, int base);
unsigned long long strtoull(const char *s, char **end, int base);
long long atoll(const char *s);
int    system(const char *cmd);
long   labs(long v);
void   srand(unsigned int seed);
int    rand(void);
#define RAND_MAX 0x7FFF
void   qsort(void *base, size_t n, size_t size, int (*cmp)(const void *, const void *));
void  *bsearch(const void *key, const void *base, size_t n, size_t size,
               int (*cmp)(const void *, const void *));
void   exit(int code) __attribute__((noreturn));
void   _exit(int code) __attribute__((noreturn));
void   abort(void) __attribute__((noreturn));
int    atexit(void (*fn)(void));
char  *getenv(const char *name);
#define EXIT_SUCCESS 0
#define EXIT_FAILURE 1

#ifndef NULL
#define NULL ((void*)0)
#endif

#endif /* _STDLIB_H */
