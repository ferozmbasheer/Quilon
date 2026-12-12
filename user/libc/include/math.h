/* Quilon user libc -- math.h: double-precision functions on the x87 FPU. */
#ifndef _MATH_H
#define _MATH_H
#ifdef __TINYC__            /* TinyCC has no __builtin_inf & friends */
#define HUGE_VAL  (1e999)
#define INFINITY  ((float)1e999)
#define NAN       ((float)(0.0 * 1e999))
#else
#define HUGE_VAL  (__builtin_huge_val())
#define INFINITY  (__builtin_inff())
#define NAN       (__builtin_nanf(""))
#endif
#define M_PI      3.14159265358979323846
#define M_E       2.71828182845904523536
#define M_LN2     0.69314718055994530942
#define M_LN10    2.30258509299404568402
#define M_PI_2    1.57079632679489661923
#define M_SQRT2   1.41421356237309504880

#ifdef __TINYC__
#define isnan(x)    ((x) != (x))
#define isinf(x)    ((x) == 1e999 || (x) == -1e999)
#define isfinite(x) (!isnan(x) && !isinf(x))
#define signbit(x)  ((x) < 0)
#else
#define isnan(x)    __builtin_isnan(x)
#define isinf(x)    __builtin_isinf(x)
#define isfinite(x) __builtin_isfinite(x)
#define signbit(x)  __builtin_signbit(x)
#endif

double fabs(double x);
double sqrt(double x);
double floor(double x);
double ceil(double x);
double trunc(double x);
double round(double x);
double fmod(double x, double y);
double sin(double x);
double cos(double x);
double tan(double x);
double asin(double x);
double acos(double x);
double atan(double x);
double atan2(double y, double x);
double sinh(double x);
double cosh(double x);
double tanh(double x);
double exp(double x);
double log(double x);
double log2(double x);
double log10(double x);
double pow(double x, double y);
double ldexp(double x, int e);
double frexp(double x, int *e);
double modf(double x, double *ip);
double fmax(double a, double b);
double fmin(double a, double b);
#endif
