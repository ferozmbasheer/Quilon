/* Quilon user libc -- time.h (UTC only, no time zones). */
#ifndef _TIME_H
#define _TIME_H
#include <stddef.h>
typedef long time_t;
typedef unsigned long clock_t;
#define CLOCKS_PER_SEC 1000
struct tm {
    int tm_sec, tm_min, tm_hour, tm_mday, tm_mon, tm_year, tm_wday, tm_yday, tm_isdst;
};
time_t     time(time_t *t);
clock_t    clock(void);           /* ms since boot (PIT ticks scaled)      */
struct tm *gmtime(const time_t *t);
struct tm *localtime(const time_t *t);   /* == gmtime */
time_t     mktime(struct tm *tm);
double     difftime(time_t a, time_t b);
size_t     strftime(char *out, size_t max, const char *fmt, const struct tm *tm);
#endif
