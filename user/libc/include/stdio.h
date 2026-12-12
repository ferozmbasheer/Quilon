/*
 * Quilon user-space libc -- stdio.h
 *
 * printf and puts are implemented on top of the write() syscall.
 * There is no FILE abstraction -- all output goes to stdout (fd 1).
 */

#ifndef _STDIO_H
#define _STDIO_H

#include <stdarg.h>
#include <stddef.h>

#ifndef NULL
#define NULL ((void*)0)
#endif
#define EOF (-1)

int printf(const char *fmt, ...);
int snprintf(char *out, size_t cap, const char *fmt, ...);
int vsnprintf(char *out, size_t cap, const char *fmt, va_list ap);
int sprintf(char *out, const char *fmt, ...);
int vsprintf(char *out, const char *fmt, va_list ap);
int vprintf(const char *fmt, va_list ap);
int puts(const char *s);
int putchar(int c);

/* -- FILE streams (file.c) ----------------------------------------------- *
 * stdin/stdout/stderr wrap fds 0/1/2; stdout/stderr are unbuffered, regular
 * files get a 512-byte buffer.  Modes: r w a r+ w+ a+ (b is ignored).  "w"
 * truncates by remove+create (the VFS has no O_TRUNC). */
typedef struct _FILE FILE;
extern FILE *stdin, *stdout, *stderr;
#define SEEK_SET 0
#define SEEK_CUR 1
#define SEEK_END 2
#define BUFSIZ   512
#define _IOFBF 0
#define _IOLBF 1
#define _IONBF 2

FILE  *fopen(const char *path, const char *mode);
int    fclose(FILE *f);
size_t fread(void *buf, size_t size, size_t n, FILE *f);
size_t fwrite(const void *buf, size_t size, size_t n, FILE *f);
int    fflush(FILE *f);
int    fgetc(FILE *f);
int    getc(FILE *f);
int    getchar(void);
int    ungetc(int c, FILE *f);
char  *fgets(char *buf, int n, FILE *f);
int    fputc(int c, FILE *f);
int    putc(int c, FILE *f);
int    fputs(const char *s, FILE *f);
int    fprintf(FILE *f, const char *fmt, ...);
int    vfprintf(FILE *f, const char *fmt, va_list ap);
int    fseek(FILE *f, long off, int whence);
long   ftell(FILE *f);
void   rewind(FILE *f);
int    feof(FILE *f);
int    ferror(FILE *f);
void   clearerr(FILE *f);
int    fileno(FILE *f);
int    setvbuf(FILE *f, char *buf, int mode, size_t size);
int    remove(const char *path);
int    sscanf(const char *s, const char *fmt, ...);
int    vsscanf(const char *s, const char *fmt, va_list ap);
FILE  *fdopen(int fd, const char *mode);
int    rename(const char *oldpath, const char *newpath);
FILE  *freopen(const char *path, const char *mode, FILE *f);
FILE  *tmpfile(void);                 /* unsupported: always NULL */
char  *tmpnam(char *buf);             /* unsupported: always NULL */
void   perror(const char *msg);
#define L_tmpnam 32
#define FILENAME_MAX 128

#endif /* _STDIO_H */
