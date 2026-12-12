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

static const char *wday_[] = { "Sunday","Monday","Tuesday","Wednesday","Thursday","Friday","Saturday" };
static const char *mon_[]  = { "January","February","March","April","May","June","July",
                               "August","September","October","November","December" };

typedef struct { char *p; size_t left; int over; } sbuf_t;

static void sput(sbuf_t *b, const char *s)
{
    while (*s) {
        if (b->left <= 1) { b->over = 1; return; }   /* keep room for NUL */
        *b->p++ = *s++; b->left--;
    }
}

static void snum(sbuf_t *b, int v, int width, char pad)
{
    char t[16]; int n = 0;
    unsigned u = v < 0 ? (unsigned)-v : (unsigned)v;
    do { t[n++] = (char)('0' + u % 10); u /= 10; } while (u);
    while (n < width) t[n++] = pad;
    if (v < 0) t[n++] = '-';
    char o[17]; int k = 0;
    while (n) o[k++] = t[--n];
    o[k] = 0;
    sput(b, o);
}

static void sfmt(sbuf_t *b, const char *fmt, const struct tm *tm);

static void sconv(sbuf_t *b, char c, const struct tm *tm)
{
    switch (c) {
    case 'Y': snum(b, tm->tm_year + 1900, 1, '0'); break;
    case 'y': snum(b, tm->tm_year % 100, 2, '0'); break;
    case 'C': snum(b, (tm->tm_year + 1900) / 100, 2, '0'); break;
    case 'm': snum(b, tm->tm_mon + 1, 2, '0'); break;
    case 'd': snum(b, tm->tm_mday, 2, '0'); break;
    case 'e': snum(b, tm->tm_mday, 2, ' '); break;
    case 'H': snum(b, tm->tm_hour, 2, '0'); break;
    case 'I': snum(b, tm->tm_hour % 12 ? tm->tm_hour % 12 : 12, 2, '0'); break;
    case 'M': snum(b, tm->tm_min, 2, '0'); break;
    case 'S': snum(b, tm->tm_sec, 2, '0'); break;
    case 'j': snum(b, tm->tm_yday + 1, 3, '0'); break;
    case 'p': sput(b, tm->tm_hour < 12 ? "AM" : "PM"); break;
    case 'a': { char t[4] = { wday_[tm->tm_wday % 7][0], wday_[tm->tm_wday % 7][1], wday_[tm->tm_wday % 7][2], 0 }; sput(b, t); break; }
    case 'A': sput(b, wday_[tm->tm_wday % 7]); break;
    case 'b': case 'h': { const char *m = mon_[tm->tm_mon % 12]; char t[4] = { m[0], m[1], m[2], 0 }; sput(b, t); break; }
    case 'B': sput(b, mon_[tm->tm_mon % 12]); break;
    case 'w': snum(b, tm->tm_wday, 1, '0'); break;
    case 'Z': sput(b, "UTC"); break;
    case 'z': sput(b, "+0000"); break;
    case 'n': sput(b, "\n"); break;
    case 't': sput(b, "\t"); break;
    case '%': sput(b, "%"); break;
    case 'D': sfmt(b, "%m/%d/%y", tm); break;
    case 'F': sfmt(b, "%Y-%m-%d", tm); break;
    case 'T': case 'X': sfmt(b, "%H:%M:%S", tm); break;
    case 'R': sfmt(b, "%H:%M", tm); break;
    case 'r': sfmt(b, "%I:%M:%S %p", tm); break;
    case 'x': sfmt(b, "%m/%d/%y", tm); break;
    case 'c': sfmt(b, "%a %b %e %H:%M:%S %Y", tm); break;
    default:  sput(b, "%"); { char t[2] = { c, 0 }; sput(b, t); } break;
    }
}

static void sfmt(sbuf_t *b, const char *fmt, const struct tm *tm)
{
    for (; *fmt; fmt++) {
        if (*fmt != '%') { char t[2] = { *fmt, 0 }; sput(b, t); continue; }
        fmt++;
        if (*fmt == 'E' || *fmt == 'O') fmt++;      /* modifiers: ignored */
        if (!*fmt) break;
        sconv(b, *fmt, tm);
    }
}

size_t strftime(char *out, size_t max, const char *fmt, const struct tm *tm)
{
    sbuf_t b = { out, max, 0 };
    if (!max) return 0;
    sfmt(&b, fmt, tm);
    *b.p = 0;
    return b.over ? 0 : (size_t)(b.p - out);
}
