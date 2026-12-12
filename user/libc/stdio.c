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
#include <math.h>

/* -- Internal helpers --------------------------------------------------- */

/* Convert unsigned int to string in `base`; return length written. */
static int uint_to_str(char *out, unsigned long long v, int base, int upper)
{
    const char *digits = upper ? "0123456789ABCDEF" : "0123456789abcdef";
    char tmp[68];
    int  i = 0;

    if (v == 0) {
        out[0] = '0';
        out[1] = '\0';
        return 1;
    }
    while (v > 0) {
        tmp[i++] = digits[v % (unsigned)base];
        v /= (unsigned)base;
    }
    /* reverse into out */
    for (int j = 0; j < i; j++)
        out[j] = tmp[i - 1 - j];
    out[i] = '\0';
    return i;
}


/* -- Floating point formatting ------------------------------------------- *
 * Digits are produced in 80-bit long double: scale to [1,10), multiply by
 * 10^(nd-1), round to an integer of nd digits (nd <= 17 is exact enough for
 * "%.14g" and friends; beyond that the tail is zero-filled). */
static long double pow10l_(int k)
{
    long double r = 1.0L, b = 10.0L;
    int neg = k < 0;
    if (neg) k = -k;
    while (k) { if (k & 1) r *= b; b *= b; k >>= 1; }
    return neg ? 1.0L / r : r;
}

/* x > 0, finite.  Writes exactly nd (1..17) digits to dig, returns the
 * decimal exponent of the first digit. */
static int sig_digits(long double x, int nd, char *dig)
{
    int e = (int)floor(log10((double)x));
    if (e > 4900) e = 4900;
    long double sc = x / pow10l_(e);
    if (sc >= 10.0L) { sc /= 10.0L; e++; }
    else if (sc < 1.0L) { sc *= 10.0L; e--; }
    unsigned long long n = (unsigned long long)(sc * pow10l_(nd - 1) + 0.5L);
    unsigned long long lim = 1;
    for (int i = 0; i < nd; i++) lim *= 10;
    if (n >= lim) { n /= 10; e++; }
    for (int i = nd - 1; i >= 0; i--) { dig[i] = (char)('0' + n % 10); n /= 10; }
    return e;
}

#define FP_MAXPREC 50

/* Format |x| (finite, >= 0) for conversion c in f/e/g into out; returns length. */
static int fmt_float(char *out, char c, int prec, int alt, long double x)
{
    int upper = (c == 'E' || c == 'G' || c == 'F');
    c = (char)(c | 32);
    if (prec < 0) prec = 6;
    if (prec > FP_MAXPREC) prec = FP_MAXPREC;
    if (c == 'g' && prec == 0) prec = 1;

    char dig[18];
    int e10 = 0, nd = 0;           /* nd: significant digits generated  */
    int zero = (x == 0);
    int use_e = (c == 'e');
    int p = prec;                  /* digits after the point in the output */

    if (c == 'g') {
        if (zero) { e10 = 0; }
        else {
            nd = prec > 17 ? 17 : prec;
            e10 = sig_digits(x, nd, dig);
        }
        use_e = (e10 < -4 || e10 >= prec);
        p = use_e ? prec - 1 : prec - 1 - e10;
    }

    char buf[FP_MAXPREC + 340];
    int len = 0;
    if (use_e) {
        if (!zero && c == 'e') { nd = (prec + 1 > 17) ? 17 : prec + 1; e10 = sig_digits(x, nd, dig); }
        buf[len++] = zero ? '0' : dig[0];
        int frac = p;
        if (frac > 0 || alt) buf[len++] = '.';
        for (int i = 1; i <= frac; i++) buf[len++] = (!zero && i < nd) ? dig[i] : '0';
        buf[len++] = upper ? 'E' : 'e';
        int ee = zero ? 0 : e10;
        buf[len++] = ee < 0 ? '-' : '+';
        if (ee < 0) ee = -ee;
        if (ee >= 100) buf[len++] = (char)('0' + ee / 100);
        buf[len++] = (char)('0' + ee / 10 % 10);
        buf[len++] = (char)('0' + ee % 10);
    } else {
        /* fixed: digits before the point from e10 (>=0) else a single 0 */
        if (!zero && c == 'f') {
            int want = floor(log10((double)x)) + 1 + prec;     /* tentative */
            if (want > 17) want = 17;
            if (want >= 1) { nd = want; e10 = sig_digits(x, nd, dig); }
            else if (want == 0) {
                char d1[2]; int e1 = sig_digits(x, 1, d1);
                /* round up to one unit in the last place if >= 5 * 10^-(prec+1) */
                if (e1 == -prec - 1 && d1[0] >= '5') { dig[0] = '1'; nd = 1; e10 = -prec; }
                else zero = 1;
            } else zero = 1;
            if (!zero && e10 + 1 + prec < 1) zero = 1;
        }
        int ip = (!zero && e10 >= 0) ? e10 + 1 : 1;
        for (int i = 0; i < ip; i++)
            buf[len++] = (!zero && e10 >= 0 && i < nd) ? dig[i] : '0';
        if (p > 0 || alt) buf[len++] = '.';
        for (int i = 0; i < p; i++) {
            char d = '0';
            if (!zero) {
                /* first digit has place 10^e10, so the i-th fractional digit
                 * (place 10^-(i+1)) is dig[e10 + 1 + i]. */
                int di = e10 + 1 + i;
                if (di >= 0 && di < nd) d = dig[di];
            }
            buf[len++] = d;
        }
    }
    if (c == 'g' && !alt) {                  /* strip trailing zeros */
        int mant_end = len;
        int epos = -1;
        for (int i = 0; i < len; i++) if (buf[i] == 'e' || buf[i] == 'E') { epos = i; mant_end = i; break; }
        int has_dot = 0;
        for (int i = 0; i < mant_end; i++) if (buf[i] == '.') has_dot = 1;
        if (has_dot) {
            int j = mant_end;
            while (j > 0 && buf[j - 1] == '0') j--;
            if (j > 0 && buf[j - 1] == '.') j--;
            if (epos >= 0) { memmove(buf + j, buf + epos, (size_t)(len - epos)); len = j + (len - epos); }
            else len = j;
        }
    }
    memcpy(out, buf, (size_t)len);
    return len;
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
            if      (*fmt == 'l') lng = (lng == 1) ? 3 : 1;   /* l, then ll */
            else if (*fmt == 'h') lng = (lng == -1) ? -2 : -1;
            else if (*fmt == 'z' || *fmt == 't') lng = 1;
            else if (*fmt == 'j') lng = 3;
            else if (*fmt == 'L') lng = 2;
            else break;
            fmt++;
        }

        char  tmp[72];
        char  fbuf[FP_MAXPREC + 360];
        int   isfloat = 0;
        const char *body = tmp;
        int   n = 0;          /* body length (digits, or string chars)  */
        char  sign = 0;       /* '-', '+', ' ' or 0                     */
        const char *prefix = "";
        int   numeric = 0;
        char  conv = *fmt;
        if (conv) fmt++;

        switch (conv) {
        case 'd': case 'i': {
            long long v = (lng == 3) ? va_arg(ap, long long)
                        : (lng == 1) ? va_arg(ap, long) : va_arg(ap, int);
            if (lng == -1) v = (short)v; else if (lng == -2) v = (signed char)v;
            unsigned long long u = (v < 0) ? 0ull - (unsigned long long)v : (unsigned long long)v;
            sign = (v < 0) ? '-' : plus ? '+' : space ? ' ' : 0;
            n = uint_to_str(tmp, u, 10, 0);
            numeric = 1;
            break;
        }
        case 'u': case 'x': case 'X': case 'o': {
            unsigned long long v = (lng == 3) ? va_arg(ap, unsigned long long)
                                 : (lng == 1) ? va_arg(ap, unsigned long)
                                              : va_arg(ap, unsigned int);
            if (lng == -1) v = (unsigned short)v; else if (lng == -2) v = (unsigned char)v;
            int base = (conv == 'u') ? 10 : (conv == 'o') ? 8 : 16;
            n = uint_to_str(tmp, v, base, conv == 'X');
            if (alt && v) prefix = (conv == 'x') ? "0x" : (conv == 'X') ? "0X"
                                 : (conv == 'o') ? "0" : "";
            numeric = 1;
            break;
        }
        case 'f': case 'F': case 'e': case 'E': case 'g': case 'G': {
            long double v = (lng == 2) ? va_arg(ap, long double) : (long double)va_arg(ap, double);
            int neg = signbit((double)v);
            if (neg) v = -v;
            sign = neg ? '-' : plus ? '+' : space ? ' ' : 0;
            isfloat = 1; numeric = 1;
            body = fbuf;
            if (isnan((double)v) || isinf((double)v)) {
                const char *w = isnan((double)v) ? (conv < 'a' ? "NAN" : "nan")
                                                 : (conv < 'a' ? "INF" : "inf");
                n = 3; memcpy(fbuf, w, 3); zero = 0;
            } else {
                n = fmt_float(fbuf, conv, prec, alt, v);
            }
            break;
        }
        case 'p': {
            unsigned long long v = (unsigned long)va_arg(ap, void *);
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
        if (numeric && !isfloat) {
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
