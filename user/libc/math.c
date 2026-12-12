/*
 * Quilon user libc -- math.c: libm on the x87 FPU (i386).
 *
 * Results are as accurate as the 80-bit hardware allows, which is plenty for
 * Lua/TinyCC.  The kernel saves x87 state across context switches
 * (kernel/arch/i386/fpu.c), so using the FPU here is process-safe.
 */
#include <math.h>

#define F1(name, ins) \
    double name(double x) { double r; __asm__(ins : "=t"(r) : "0"(x)); return r; }

F1(fabs, "fabs")
F1(sqrt, "fsqrt")

/* Round to integer under an explicit rounding mode (0 nearest, 1 down,
 * 2 up, 3 toward zero), restoring the control word afterwards. */
static double rnd(double x, unsigned mode)
{
    if (isnan(x) || isinf(x)) return x;
    unsigned short cw, ncw;
    double r;
    __asm__ volatile ("fnstcw %0" : "=m"(cw));
    ncw = (unsigned short)((cw & ~0x0C00u) | (mode << 10));
    __asm__ volatile ("fldcw %0" :: "m"(ncw));
    __asm__ volatile ("frndint" : "=t"(r) : "0"(x));
    __asm__ volatile ("fldcw %0" :: "m"(cw));
    return r;
}

double floor(double x) { return rnd(x, 1); }
double ceil(double x)  { return rnd(x, 2); }
double trunc(double x) { return rnd(x, 3); }
double round(double x) { return x < 0 ? -floor(-x + 0.5) : floor(x + 0.5); }

double fmod(double x, double y)
{
    if (y == 0 || isinf(x) || isnan(x) || isnan(y)) return NAN;
    if (isinf(y)) return x;
    double r = x;
    unsigned short sw;
    do {
        __asm__ volatile ("fprem; fnstsw %1" : "+t"(r), "=a"(sw) : "u"(y));
    } while (sw & 0x0400);          /* C2 set: reduction incomplete */
    return r;
}

double sin(double x) { double r; __asm__("fsin" : "=t"(r) : "0"(fmod(x, 2 * M_PI))); return r; }
double cos(double x) { double r; __asm__("fcos" : "=t"(r) : "0"(fmod(x, 2 * M_PI))); return r; }
double tan(double x)
{
    double r, one;
    __asm__("fptan" : "=t"(one), "=u"(r) : "0"(fmod(x, M_PI)));
    return r;
}
double atan2(double y, double x)
{
    double r;
    __asm__("fpatan" : "=t"(r) : "0"(x), "u"(y) : "st(1)");
    return r;
}
double atan(double x) { return atan2(x, 1.0); }
double asin(double x)
{
    if (x > 1 || x < -1) return NAN;
    return atan2(x, sqrt((1 - x) * (1 + x)));
}
double acos(double x)
{
    if (x > 1 || x < -1) return NAN;
    return atan2(sqrt((1 - x) * (1 + x)), x);
}

/* 2^y via f2xm1 + fscale. */
static double exp2_(double y)
{
    if (isnan(y)) return y;
    if (y > 1100) return INFINITY;
    if (y < -1100) return 0;
    double i = rnd(y, 3), f = y - i, r;
    __asm__("f2xm1" : "=t"(r) : "0"(f));
    r += 1.0;
    __asm__("fscale" : "=t"(r) : "0"(r), "u"(i));
    return r;
}

double exp(double x) { return exp2_(x * 1.4426950408889634074); }

#define LOGFN(name, loadins) \
    double name(double x) { \
        if (isnan(x) || x < 0) return NAN; \
        if (x == 0) return -INFINITY; \
        if (isinf(x)) return x; \
        double r; \
        __asm__(loadins "; fxch; fyl2x" : "=t"(r) : "0"(x)); \
        return r; \
    }
LOGFN(log2,  "fld1")
LOGFN(log10, "fldlg2")
LOGFN(log,   "fldln2")

static int is_int(double y) { return y == trunc(y); }

double pow(double x, double y)
{
    if (y == 0) return 1.0;
    if (isnan(x) || isnan(y)) return NAN;
    if (x == 0) {
        if (y < 0) return INFINITY;
        return 0.0;
    }
    int neg = 0;
    if (x < 0) {
        if (!is_int(y)) return NAN;
        neg = (fmod(y, 2) != 0);
        x = -x;
    }
    double r;
    if (isinf(x)) r = (y > 0) ? INFINITY : 0.0;
    else if (isinf(y)) r = ((x > 1) == (y > 0)) ? INFINITY : (x == 1 ? 1.0 : 0.0);
    else r = exp2_(y * log2(x));
    /* Exact result for small integer powers (avoids 2^3 = 7.999999...). */
    if (is_int(y) && y >= -64 && y <= 64 && !isinf(x)) {
        double acc = 1, b = x;
        long n = (long)(y < 0 ? -y : y);
        while (n) { if (n & 1) acc *= b; b *= b; n >>= 1; }
        r = (y < 0) ? 1.0 / acc : acc;
    }
    return neg ? -r : r;
}

double sinh(double x) { double e = exp(x); return (e - 1 / e) / 2; }
double cosh(double x) { double e = exp(x); return (e + 1 / e) / 2; }
double tanh(double x)
{
    if (x > 20) return 1;
    if (x < -20) return -1;
    double e = exp(2 * x); return (e - 1) / (e + 1);
}

double ldexp(double x, int e)
{
    if (x == 0 || isnan(x) || isinf(x)) return x;
    double r, ed = e;
    __asm__("fscale" : "=t"(r) : "0"(x), "u"(ed));
    return r;
}

double frexp(double x, int *e)
{
    if (x == 0 || isnan(x) || isinf(x)) { *e = 0; return x; }
    double sig, ex;
    __asm__("fxtract" : "=t"(sig), "=u"(ex) : "0"(x));
    *e = (int)ex + 1;
    return sig / 2;           /* fxtract gives [1,2); frexp wants [0.5,1) */
}

double modf(double x, double *ip)
{
    double i = trunc(x);
    *ip = i;
    return isinf(x) ? 0.0 : x - i;
}

double fmax(double a, double b) { return isnan(a) ? b : isnan(b) ? a : (a > b ? a : b); }
double fmin(double a, double b) { return isnan(a) ? b : isnan(b) ? a : (a < b ? a : b); }
