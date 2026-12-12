/*
 * Quilon user-space libc -- stdio.c
 *
 * printf and friends built on top of the write() syscall.
 *
 * Design: vprintf() formats into a 512-byte stack buffer then issues a
 * single write(STDOUT_FILENO, buf, len) syscall.  No FILE objects, no
 * buffering layer -- correct for a single-process demo shell.
 *
 * Supported format specifiers:
 *   %d  -- signed decimal integer
 *   %u  -- unsigned decimal integer
 *   %x  -- unsigned hexadecimal (lowercase)
 *   %s  -- NUL-terminated string
 *   %c  -- single character
 *   %%  -- literal percent sign
 */

#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

/* -- Internal helpers --------------------------------------------------- */

/* Convert unsigned int to string in `base`; return length written. */
static int uint_to_str(char *out, unsigned long v, int base, int upper)
{
    const char *digits = upper ? "0123456789ABCDEF" : "0123456789abcdef";
    char tmp[34];
    int  i = 0;

    if (v == 0) {
        out[0] = '0';
        out[1] = '\0';
        return 1;
    }
    while (v > 0) {
        tmp[i++] = digits[v % (unsigned long)base];
        v /= (unsigned long)base;
    }
    /* reverse into out */
    for (int j = 0; j < i; j++)
        out[j] = tmp[i - 1 - j];
    out[i] = '\0';
    return i;
}

/* -- Formatter core ------------------------------------------------------ *
 * Writes at most cap-1 bytes plus a NUL into out (when cap > 0) and returns
 * the length the full output would have had, exactly like C99 vsnprintf.
 * Supports flags - 0 + space #, width, .precision (and * for both), length
 * modifiers h hh l, and conversions d i u x X o c s p %. */
typedef struct { char *out; size_t cap; size_t len; } sink_t;

static void put(sink_t *k, char c)
{
    if (k->len + 1 < k->cap) k->out[k->len] = c;
    k->len++;
}

static void put_n(sink_t *k, char c, int n)
{
    while (n-- > 0) put(k, c);
}

static int fmt_core(sink_t *k, const char *fmt, va_list ap)
{
    while (*fmt) {
        if (*fmt != '%') { put(k, *fmt++); continue; }
        fmt++;

        int left = 0, zero = 0, plus = 0, space = 0, alt = 0;
        for (;;) {
            if      (*fmt == '-') left  = 1;
            else if (*fmt == '0') zero  = 1;
            else if (*fmt == '+') plus  = 1;
            else if (*fmt == ' ') space = 1;
            else if (*fmt == '#') alt   = 1;
            else break;
            fmt++;
        }
        int width = 0;
        if (*fmt == '*') {
            width = va_arg(ap, int);
            if (width < 0) { left = 1; width = -width; }
            fmt++;
        } else {
            while (*fmt >= '0' && *fmt <= '9') width = width * 10 + (*fmt++ - '0');
        }
        int prec = -1;
        if (*fmt == '.') {
            fmt++;
            prec = 0;
            if (*fmt == '*') { prec = va_arg(ap, int); fmt++; }
            else while (*fmt >= '0' && *fmt <= '9') prec = prec * 10 + (*fmt++ - '0');
        }
        int lng = 0;   /* 0 = int, 1 = long, -1 = short, -2 = char */
        for (;;) {
            if      (*fmt == 'l') lng = 1;
            else if (*fmt == 'h') lng = (lng == -1) ? -2 : -1;
            else if (*fmt == 'z' || *fmt == 't') lng = 1;
            else break;
            fmt++;
        }

        char  tmp[40];
        const char *body = tmp;
        int   n = 0;          /* body length (digits, or string chars)  */
        char  sign = 0;       /* '-', '+', ' ' or 0                     */
        const char *prefix = "";
        int   numeric = 0;
        char  conv = *fmt;
        if (conv) fmt++;

        switch (conv) {
        case 'd': case 'i': {
            long v = (lng == 1) ? va_arg(ap, long) : va_arg(ap, int);
            if (lng == -1) v = (short)v; else if (lng == -2) v = (signed char)v;
            unsigned long u = (v < 0) ? 0ul - (unsigned long)v : (unsigned long)v;
            sign = (v < 0) ? '-' : plus ? '+' : space ? ' ' : 0;
            n = uint_to_str(tmp, u, 10, 0);
            numeric = 1;
            break;
        }
        case 'u': case 'x': case 'X': case 'o': {
            unsigned long v = (lng == 1) ? va_arg(ap, unsigned long)
                                         : va_arg(ap, unsigned int);
            if (lng == -1) v = (unsigned short)v; else if (lng == -2) v = (unsigned char)v;
            int base = (conv == 'u') ? 10 : (conv == 'o') ? 8 : 16;
            n = uint_to_str(tmp, v, base, conv == 'X');
            if (alt && v) prefix = (conv == 'x') ? "0x" : (conv == 'X') ? "0X"
                                 : (conv == 'o') ? "0" : "";
            numeric = 1;
            break;
        }
        case 'p': {
            unsigned long v = (unsigned long)va_arg(ap, void *);
            n = uint_to_str(tmp, v, 16, 0);
            prefix = "0x";
            numeric = 1;
            break;
        }
        case 's': {
            body = va_arg(ap, const char *);
            if (!body) body = "(null)";
            while (body[n] && (prec < 0 || n < prec)) n++;
            break;
        }
        case 'c':
            tmp[0] = (char)va_arg(ap, int);
            n = 1;
            break;
        case '%':
            tmp[0] = '%';
            n = 1;
            break;
        default:
            put(k, '%');
            if (conv) put(k, conv); else goto done;
            continue;
        }

        int zeros = 0;     /* extra leading zeros from the precision / '0' flag */
        if (numeric) {
            if (prec >= 0) { zero = 0; if (prec > n) zeros = prec - n; }
            if (prec == 0 && n == 1 && tmp[0] == '0' && conv != 'p') n = 0;
        }
        int plen = (int)strlen(prefix);
        int total = n + zeros + plen + (sign ? 1 : 0);
        int pad = (width > total) ? width - total : 0;
        if (numeric && zero && !left) { zeros += pad; pad = 0; }

        if (!left) put_n(k, ' ', pad);
        if (sign) put(k, sign);
        for (int i = 0; i < plen; i++) put(k, prefix[i]);
        put_n(k, '0', zeros);
        for (int i = 0; i < n; i++) put(k, body[i]);
        if (left) put_n(k, ' ', pad);
    }
done:
    if (k->cap > 0)
        k->out[(k->len < k->cap) ? k->len : k->cap - 1] = '\0';
    return (int)k->len;
}

/* -- Public API --------------------------------------------------------- */

int vsnprintf(char *out, size_t cap, const char *fmt, va_list ap)
{
    sink_t k = { out, cap, 0 };
    return fmt_core(&k, fmt, ap);
}

int snprintf(char *out, size_t cap, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(out, cap, fmt, ap);
    va_end(ap);
    return n;
}

int vsprintf(char *out, const char *fmt, va_list ap)
{
    return vsnprintf(out, (size_t)-1 >> 1, fmt, ap);
}

int sprintf(char *out, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int n = vsprintf(out, fmt, ap);
    va_end(ap);
    return n;
}

/* vprintf formats into a 512-byte buffer and issues one write(); output
 * longer than that is truncated (the return value is the bytes written). */
int vprintf(const char *fmt, va_list ap)
{
    char buf[512];
    int n = vsnprintf(buf, sizeof buf, fmt, ap);
    if (n >= (int)sizeof buf) n = (int)sizeof buf - 1;
    if (n > 0)
        write(STDOUT_FILENO, buf, n);
    return n;
}

int printf(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int n = vprintf(fmt, ap);
    va_end(ap);
    return n;
}

int puts(const char *s)
{
    int len = (int)strlen(s);
    write(STDOUT_FILENO, s, len);
    write(STDOUT_FILENO, "\n", 1);
    return 0;
}

int putchar(int c)
{
    char ch = (char)c;
    write(STDOUT_FILENO, &ch, 1);
    return c;
}
