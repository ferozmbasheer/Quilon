/* time.c -- time()/clock() over SYS_GETTIME / SYS_GETTICKS; UTC calendar math. */
#include <time.h>
#include <unistd.h>

time_t time(time_t *t)
{
    time_t v = (time_t)gettime();
    if (t) *t = v;
    return v;
}

clock_t clock(void)
{
    unsigned long long hz = gethz();
    if (!hz) hz = 100;
    return (clock_t)((unsigned long long)getticks() * 1000ull / hz);
}

static int leap(int y) { return (y % 4 == 0 && y % 100 != 0) || y % 400 == 0; }
static const int mdays[12] = { 31,28,31,30,31,30,31,31,30,31,30,31 };

struct tm *gmtime(const time_t *tp)
{
    static struct tm tm;
    unsigned long t = (unsigned long)*tp;
    unsigned long days = t / 86400ul, rem = t % 86400ul;
    tm.tm_hour = (int)(rem / 3600); tm.tm_min = (int)(rem % 3600 / 60);
    tm.tm_sec = (int)(rem % 60);
    tm.tm_wday = (int)((days + 4) % 7);           /* 1970-01-01 was Thursday */
    int y = 1970;
    while (days >= (unsigned long)(leap(y) ? 366 : 365)) { days -= leap(y) ? 366 : 365; y++; }
    tm.tm_year = y - 1900; tm.tm_yday = (int)days;
    int m = 0;
    while (days >= (unsigned long)(mdays[m] + (m == 1 && leap(y)))) {
        days -= (unsigned long)(mdays[m] + (m == 1 && leap(y))); m++;
    }
    tm.tm_mon = m; tm.tm_mday = (int)days + 1; tm.tm_isdst = 0;
    return &tm;
}

struct tm *localtime(const time_t *t) { return gmtime(t); }

time_t mktime(struct tm *tm)
{
    int y = tm->tm_year + 1900, mon = tm->tm_mon;
    y += mon / 12; mon %= 12; if (mon < 0) { mon += 12; y--; }
    long days = 0;
    for (int i = 1970; i < y; i++) days += leap(i) ? 366 : 365;
    for (int i = 0; i < mon; i++) days += mdays[i] + (i == 1 && leap(y));
    days += tm->tm_mday - 1;
    return days * 86400L + tm->tm_hour * 3600L + tm->tm_min * 60L + tm->tm_sec;
}

double difftime(time_t a, time_t b) { return (double)(a - b); }
