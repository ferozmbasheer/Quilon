/* Compiled and run *inside* Quilon by `make tcctest` (ROADMAP3 17.3). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

struct point { int x, y; };

static int fib(int n) { return n < 2 ? n : fib(n - 1) + fib(n - 2); }

int main(void)
{
    struct point p = { 3, 4 };
    char buf[64];
    long long big = 1LL << 40;
    snprintf(buf, sizeof buf, "%d|%lld|%.2f", fib(15), big / 3, sqrt((double)(p.x * p.x + p.y * p.y)));
    printf("TCC_OK: %s\n", buf);
    return strlen(buf) == 0;
}
