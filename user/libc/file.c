/*
 * Quilon user libc -- file.c: FILE* stdio over open/read/write/lseek.
 *
 * Each FILE has one 512-byte buffer used for either reading or writing at a
 * time (mode switches flush / discard it and re-sync the kernel offset).
 * Unbuffered streams (stdout/stderr) write straight through.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <signal.h>

struct _FILE {
    int  fd;
    int  can_read, can_write, append;
    int  unbuf;
    int  eof, err;
    int  ungot;                 /* pushed-back char or -1 */
    int  wmode;                 /* buffer holds pending writes */
    int  rpos, rlen;            /* read buffer cursor / valid bytes */
    int  wlen;                  /* pending write bytes */
    char buf[BUFSIZ];
};

static FILE std_in  = { 0, 1, 0, 0, 0, 0, 0, -1, 0, 0, 0, 0, {0} };
static FILE std_out = { 1, 0, 1, 0, 1, 0, 0, -1, 0, 0, 0, 0, {0} };
static FILE std_err = { 2, 0, 1, 0, 1, 0, 0, -1, 0, 0, 0, 0, {0} };
FILE *stdin = &std_in, *stdout = &std_out, *stderr = &std_err;

#define MAX_OPEN 16
static FILE  pool[MAX_OPEN];
static char  pool_used[MAX_OPEN];

static int flush_write(FILE *f)
{
    int off = 0;
    while (off < f->wlen) {
        int n = write(f->fd, f->buf + off, f->wlen - off);
        if (n <= 0) { f->err = 1; f->wlen = 0; return EOF; }
        off += n;
    }
    f->wlen = 0;
    return 0;
}

/* Drop unread buffered input so the kernel offset matches the logical one. */
static void sync_read(FILE *f)
{
    if (f->rlen > f->rpos)
        lseek(f->fd, -(f->rlen - f->rpos), SEEK_CUR);
    f->rpos = f->rlen = 0;
    f->ungot = -1;
}

int fflush(FILE *f)
{
    if (!f) {                                   /* flush every open stream */
        int rc = 0;
        for (int i = 0; i < MAX_OPEN; i++)
            if (pool_used[i] && fflush(&pool[i])) rc = EOF;
        return rc;
    }
    return f->wmode ? flush_write(f) : 0;
}

FILE *fopen(const char *path, const char *mode)
{
    int rd = 0, wr = 0, app = 0, trunc = 0, plus = 0;
    switch (mode ? mode[0] : 0) {
    case 'r': rd = 1; break;
    case 'w': wr = 1; trunc = 1; break;
    case 'a': wr = 1; app = 1; break;
    default: errno = EINVAL; return NULL;
    }
    for (const char *m = mode + 1; *m; m++) if (*m == '+') plus = 1;
    if (plus) rd = wr = 1;

    stat_t st;
    int exists = (stat(path, &st) == 0);
    if (exists && S_ISDIR(st.st_type) && wr) { errno = EISDIR; return NULL; }
    if (!exists && mode[0] == 'r') { errno = ENOENT; return NULL; }
    if (trunc && exists) fremove(path);
    if (mode[0] != 'r' && (trunc || !exists))
        if (create(path) != 0) return NULL;

    int slot = -1;
    for (int i = 0; i < MAX_OPEN; i++) if (!pool_used[i]) { slot = i; break; }
    if (slot < 0) { errno = EMFILE; return NULL; }

    int fd = open(path);
    if (fd < 0) return NULL;
    if (app) lseek(fd, 0, SEEK_END);

    FILE *f = &pool[slot];
    memset(f, 0, sizeof *f);
    pool_used[slot] = 1;
    f->fd = fd; f->can_read = rd; f->can_write = wr; f->append = app; f->ungot = -1;
    return f;
}

int fclose(FILE *f)
{
    int rc = fflush(f);
    if (f->wmode == 0) sync_read(f);
    if (f->fd > 2 && close(f->fd) != 0) rc = EOF;
    int i = (int)(f - pool);
    if (i >= 0 && i < MAX_OPEN) pool_used[i] = 0;
    return rc;
}

/* stdin is the raw keyboard (or a terminal-window pipe): one byte per read(),
 * no echo, Enter arrives as '\r'.  Give it a tiny line discipline -- echo,
 * backspace, Ctrl-C, Ctrl-D, arrow-key escapes dropped -- and deliver whole
 * lines ending in '\n', like a cooked tty. */
static int tty_fill(FILE *f)
{
    int n = 0;
    char c;
    f->rpos = f->rlen = 0;
    for (;;) {
        if (read(f->fd, &c, 1) <= 0) {
            if (n == 0) { f->eof = 1; return 0; }
            break;
        }
        if (c == '\r' || c == '\n') {
            write(STDOUT_FILENO, "\r\n", 2);
            f->buf[n++] = '\n';
            break;
        }
        if ((c == '\b' || c == 127)) {
            if (n > 0) { n--; write(STDOUT_FILENO, "\b \b", 3); }
            continue;
        }
        if (c == 0x03) {                       /* Ctrl-C */
            write(STDOUT_FILENO, "^C\r\n", 4);
            kill(getpid(), SIGINT);
            n = 0;
            f->buf[n++] = '\n';
            break;
        }
        if (c == 0x04) {                       /* Ctrl-D: EOF on an empty line */
            if (n == 0) { f->eof = 1; return 0; }
            break;
        }
        if (c == 0x1b) {                       /* ESC [ x  (arrows etc.): drop */
            char d;
            if (read(f->fd, &d, 1) > 0 && d == '[') {
                while (read(f->fd, &d, 1) > 0 && d >= '0' && d <= '?') ;
            }
            continue;
        }
        if ((unsigned char)c < 32) continue;
        if (n < BUFSIZ - 1) { f->buf[n++] = c; write(STDOUT_FILENO, &c, 1); }
    }
    f->rlen = n;
    return n;
}

/* Refill the read buffer; returns bytes available (0 at EOF/error). */
static int fill(FILE *f)
{
    if (f->fd == 0) return tty_fill(f);
    if (f->wmode) { if (flush_write(f)) return 0; f->wmode = 0; }
    int n = read(f->fd, f->buf, BUFSIZ);
    if (n < 0) { f->err = 1; n = 0; }
    if (n == 0) f->eof = 1;
    f->rpos = 0; f->rlen = n;
    return n;
}

int fgetc(FILE *f)
{
    if (!f->can_read) { f->err = 1; errno = EBADF; return EOF; }
    if (f->ungot >= 0) { int c = f->ungot; f->ungot = -1; return c; }
    if (f->rpos >= f->rlen && !fill(f)) return EOF;
    return (unsigned char)f->buf[f->rpos++];
}
int getc(FILE *f)  { return fgetc(f); }
int getchar(void)  { return fgetc(stdin); }

int ungetc(int c, FILE *f)
{
    if (c == EOF || f->ungot >= 0) return EOF;
    f->ungot = (unsigned char)c;
    f->eof = 0;
    return c;
}

size_t fread(void *buf, size_t size, size_t n, FILE *f)
{
    size_t total = size * n, got = 0;
    char *p = (char *)buf;
    if (!size || !n) return 0;
    while (got < total) {
        int c = fgetc(f);
        if (c == EOF) break;
        p[got++] = (char)c;
    }
    return got / size;
}

char *fgets(char *buf, int n, FILE *f)
{
    int i = 0;
    if (n <= 0) return NULL;
    while (i < n - 1) {
        int c = fgetc(f);
        if (c == EOF) break;
        buf[i++] = (char)c;
        if (c == '\n') break;
    }
    if (i == 0) return NULL;
    buf[i] = '\0';
    return buf;
}

int fputc(int c, FILE *f)
{
    if (!f->can_write) { f->err = 1; errno = EBADF; return EOF; }
    if (!f->wmode) {
        sync_read(f);
        f->wmode = 1; f->wlen = 0;
        if (f->append) lseek(f->fd, 0, SEEK_END);
    }
    f->buf[f->wlen++] = (char)c;
    if (f->unbuf || f->wlen == BUFSIZ) { if (flush_write(f)) return EOF; }
    return (unsigned char)c;
}
int putc(int c, FILE *f) { return fputc(c, f); }

size_t fwrite(const void *buf, size_t size, size_t n, FILE *f)
{
    const char *p = (const char *)buf;
    size_t total = size * n;
    if (!size || !n) return 0;
    if (f->unbuf && !f->wmode) {          /* write straight through */
        size_t off = 0;
        while (off < total) {
            int w = write(f->fd, p + off, (int)(total - off));
            if (w <= 0) { f->err = 1; break; }
            off += (size_t)w;
        }
        return off / size;
    }
    for (size_t i = 0; i < total; i++)
        if (fputc(p[i], f) == EOF) return i / size;
    return n;
}

int fputs(const char *s, FILE *f)
{
    size_t n = strlen(s);
    return fwrite(s, 1, n, f) == n ? 0 : EOF;
}

int vfprintf(FILE *f, const char *fmt, va_list ap)
{
    char small[256];
    va_list ap2;
    va_copy(ap2, ap);
    int n = vsnprintf(small, sizeof small, fmt, ap);
    if (n < 0) { va_end(ap2); return n; }
    if ((size_t)n < sizeof small) { va_end(ap2); fwrite(small, 1, (size_t)n, f); return n; }
    char *big = malloc((size_t)n + 1);
    if (!big) { va_end(ap2); return -1; }
    vsnprintf(big, (size_t)n + 1, fmt, ap2);
    va_end(ap2);
    fwrite(big, 1, (size_t)n, f);
    free(big);
    return n;
}

int fprintf(FILE *f, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int n = vfprintf(f, fmt, ap);
    va_end(ap);
    return n;
}

int fseek(FILE *f, long off, int whence)
{
    if (f->wmode) { if (flush_write(f)) return -1; f->wmode = 0; }
    else if (whence == SEEK_CUR) off -= (f->rlen - f->rpos) + (f->ungot >= 0);
    f->rpos = f->rlen = 0; f->ungot = -1;
    f->eof = 0;
    return lseek(f->fd, (int)off, whence) < 0 ? -1 : 0;
}

long ftell(FILE *f)
{
    int pos = lseek(f->fd, 0, SEEK_CUR);
    if (pos < 0) return -1;
    if (f->wmode) return pos + f->wlen;
    return pos - (f->rlen - f->rpos) - (f->ungot >= 0);
}

void rewind(FILE *f) { fseek(f, 0, SEEK_SET); f->err = 0; }
int  feof(FILE *f)   { return f->eof; }
int  ferror(FILE *f) { return f->err; }
void clearerr(FILE *f) { f->eof = f->err = 0; }
int  fileno(FILE *f) { return f->fd; }
int  setvbuf(FILE *f, char *buf, int mode, size_t size)
{
    (void)buf; (void)size;
    f->unbuf = (mode == _IONBF);
    return 0;
}
int  remove(const char *path) { return fremove(path); }

FILE *freopen(const char *path, const char *mode, FILE *f)
{
    if (!path) return f;                     /* mode change: unsupported */
    FILE *n = fopen(path, mode);
    if (!n) { fclose(f); return NULL; }
    int slot = (int)(n - pool);
    FILE keep = *n;
    pool_used[slot] = 0;                     /* n's slot is free again */
    if (f->fd > 2) fclose(f); else fflush(f);
    *f = keep;
    int fi = (int)(f - pool);
    if (fi >= 0 && fi < MAX_OPEN) pool_used[fi] = 1;
    return f;
}

FILE *tmpfile(void) { errno = ENOSYS; return NULL; }
char *tmpnam(char *buf) { (void)buf; errno = ENOSYS; return NULL; }

void perror(const char *msg)
{
    if (msg && *msg) fprintf(stderr, "%s: ", msg);
    fprintf(stderr, "%s\n", strerror(errno));
}

/* -- flag-taking open() (see fcntl.h) -------------------------------------- */
#include <fcntl.h>
#include <sys/time.h>

int quilon_open(const char *path, int flags, ...)
{
    stat_t st;
    int exists = (stat(path, &st) == 0);
    if ((flags & O_CREAT) && (flags & O_EXCL) && exists) { errno = EEXIST; return -1; }
    if (!exists && !(flags & O_CREAT)) { errno = ENOENT; return -1; }
    if (exists && S_ISDIR(st.st_type) && (flags & 3) != O_RDONLY) { errno = EISDIR; return -1; }
    if (exists && (flags & O_TRUNC) && (flags & 3) != O_RDONLY) { fremove(path); exists = 0; }
    if (!exists && create(path) != 0) return -1;
    int fd = open(path);
    if (fd >= 0 && (flags & O_APPEND)) lseek(fd, 0, SEEK_END);
    return fd;
}

int unlink(const char *path) { return fremove(path); }

int gettimeofday(struct timeval *tv, void *tz)
{
    (void)tz;
    if (tv) {
        unsigned long long ms = (unsigned long long)clock();
        tv->tv_sec  = (long)time(NULL);
        tv->tv_usec = (long)(ms % 1000) * 1000;
    }
    return 0;
}

FILE *fdopen(int fd, const char *mode)
{
    int slot = -1;
    for (int i = 0; i < MAX_OPEN; i++) if (!pool_used[i]) { slot = i; break; }
    if (slot < 0) { errno = EMFILE; return NULL; }
    FILE *f = &pool[slot];
    memset(f, 0, sizeof *f);
    pool_used[slot] = 1;
    f->fd = fd; f->ungot = -1;
    f->can_read  = mode[0] == 'r' || strchr(mode, '+') != NULL;
    f->can_write = mode[0] != 'r' || strchr(mode, '+') != NULL;
    f->append    = mode[0] == 'a';
    return f;
}

#include <sys/mman.h>
int mprotect(void *addr, size_t len, int prot) { (void)addr; (void)len; (void)prot; return 0; }

/* -- sscanf (minimal: %d %i %u %x %o %c %s %n %% and * suppression) ---------- */
int vsscanf(const char *s, const char *fmt, va_list ap)
{
    int count = 0;
    const char *start = s;
    for (; *fmt; fmt++) {
        if (*fmt == ' ' || *fmt == '\t' || *fmt == '\n') { while (*s == ' ' || (*s >= '\t' && *s <= '\r')) s++; continue; }
        if (*fmt != '%') { if (*s != *fmt) return count; s++; continue; }
        fmt++;
        int suppress = 0, lng = 0;
        if (*fmt == '*') { suppress = 1; fmt++; }
        int width = 0;
        while (*fmt >= '0' && *fmt <= '9') width = width * 10 + (*fmt++ - '0');
        if (*fmt == 'l') { lng = 1; fmt++; } else if (*fmt == 'h') fmt++;
        char c = *fmt;
        if (c == '%') { if (*s != '%') return count; s++; continue; }
        if (c == 'n') { if (!suppress) *va_arg(ap, int *) = (int)(s - start); continue; }
        if (c != 'c') while (*s == ' ' || (*s >= '\t' && *s <= '\r')) s++;
        if (!*s && c != 'n') return count ? count : EOF;
        if (c == 'd' || c == 'i' || c == 'u' || c == 'x' || c == 'X' || c == 'o') {
            char *end;
            int base = (c == 'x' || c == 'X') ? 16 : c == 'o' ? 8 : c == 'i' ? 0 : 10;
            long v = (c == 'u' || c == 'x' || c == 'X' || c == 'o') ? (long)strtoul(s, &end, base)
                                                                    : strtol(s, &end, base);
            if (end == s) return count;
            s = end;
            if (!suppress) { if (lng) *va_arg(ap, long *) = v; else *va_arg(ap, int *) = (int)v; count++; }
        } else if (c == 's') {
            char *d = suppress ? NULL : va_arg(ap, char *);
            int n = 0;
            while (*s && !(*s == ' ' || (*s >= '\t' && *s <= '\r')) && (!width || n < width)) { if (d) d[n] = *s; n++; s++; }
            if (d) d[n] = '\0';
            if (!suppress) count++;
        } else if (c == 'c') {
            if (!suppress) { *va_arg(ap, char *) = *s; count++; }
            s++;
        } else return count;
    }
    return count;
}

int sscanf(const char *s, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int n = vsscanf(s, fmt, ap);
    va_end(ap);
    return n;
}

int execvp(const char *file, char *const argv[]) { (void)file; (void)argv; errno = ENOSYS; return -1; }
