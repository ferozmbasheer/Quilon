/* locale.c -- the "C" locale only. */
#include <locale.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>

static struct lconv lc = { ".", "", "" };

char *setlocale(int category, const char *locale)
{
    (void)category;
    if (!locale || !*locale || strcmp(locale, "C") == 0 || strcmp(locale, "POSIX") == 0)
        return "C";
    return (char *)0;
}

struct lconv *localeconv(void) { return &lc; }

void __assert_fail(const char *expr, const char *file, int line)
{
    fprintf(stderr, "assertion failed: %s (%s:%d)\n", expr, file, line);
    abort();
}
