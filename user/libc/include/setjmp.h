/* Quilon user libc -- setjmp.h (i386: saves ebx esi edi ebp esp eip). */
#ifndef _SETJMP_H
#define _SETJMP_H
typedef unsigned int jmp_buf[6];
int  setjmp(jmp_buf env);
void longjmp(jmp_buf env, int val) __attribute__((noreturn));
#define _setjmp setjmp
#define _longjmp longjmp
#endif
