/*
 * Quilon user-space libc -- stdlib.c
 *
 * malloc/free -- first-fit block allocator on top of sbrk().
 * atoi        -- string to integer conversion.
 * exit        -- declared here for stdlib.h but implemented in syscall.S.
 *
 * Heap layout
 * -----------
 * The heap grows upward from USER_HEAP_START (0x800000, set by SYS_SBRK
 * when heap_end == 0 in the process's PCB).  Each allocation is preceded
 * by a block_t header:
 *
 *   [ block_t header (12 bytes) ][ user data (size bytes) ]
 *
 * The linked list runs through all headers.  malloc() does a first-fit
 * search; free() marks a block free.  Adjacent free blocks are coalesced
 * on the next malloc pass.
 *
 * Thread safety: malloc/free are guarded by a spinlock.  CLONE_VM threads
 * (e.g. the window manager and its apps) share one heap and are preemptively
 * scheduled -- and may run on different CPUs under SMP -- so unsynchronised
 * access would corrupt the free list (a classic symptom is a hang in the
 * coalescing walk).  The lock serialises every heap mutation, including the
 * sbrk() that extends it.
 */

#include <stdlib.h>
#include <unistd.h>
#include <string.h>
#include <errno.h>
#include <limits.h>
#include <math.h>
#include <float.h>

/* -- Block header ------------------------------------------------------- */

typedef struct block {
    unsigned int   size;    /* usable bytes (not including the header)    */
    int            free;    /* 1 = available, 0 = in use                  */
    struct block  *next;    /* next block in the list, or NULL            */
} block_t;

#define BLOCK_HDR_SZ  sizeof(block_t)   /* 12 bytes on i386 */

static block_t *heap_head = (block_t *)0;  /* NULL -- not yet initialised  */

/* -- Heap lock ----------------------------------------------------------- *
 * A minimal test-and-set spinlock.  xchg is atomic on x86 (it asserts LOCK
 * implicitly), so this is correct across both preemption and multiple CPUs.
 * The critical sections are short (free-list walks), so spinning is fine. */
static volatile int heap_lock = 0;

static void heap_lock_acquire(void)
{
    while (__sync_lock_test_and_set(&heap_lock, 1))
        /* spin until the previous holder releases */;
}

static void heap_lock_release(void)
{
    __sync_lock_release(&heap_lock);
}

/* -- Helpers ------------------------------------------------------------ */

/* Align size up to the next 4-byte boundary. */
static unsigned int align4(unsigned int n)
{
    return (n + 3u) & ~3u;
}

/* Extend the heap by (BLOCK_HDR_SZ + size) bytes and return a new block. */
static block_t *heap_extend(unsigned int size)
{
    block_t *b = (block_t *)sbrk((int)(BLOCK_HDR_SZ + size));
    if ((int)(unsigned int)(unsigned long)b == -1)
        return (block_t *)0;   /* OOM */
    b->size = size;
    b->free = 0;
    b->next = (block_t *)0;
    return b;
}

/* -- Public API --------------------------------------------------------- */

/* Heap allocation core -- caller must hold heap_lock. */
static void *malloc_locked(unsigned int size)
{
    /* First call: initialise the heap. */
    if (!heap_head) {
        heap_head = heap_extend(size);
        if (!heap_head) return (void *)0;
        return (void *)(heap_head + 1);
    }

    /* Search for a suitable free block (first-fit with coalescing). */
    block_t *b    = heap_head;
    block_t *prev = (block_t *)0;

    while (b) {
        /* Coalesce adjacent free blocks before checking fit. */
        while (b->free && b->next && b->next->free) {
            b->size += BLOCK_HDR_SZ + b->next->size;
            b->next  = b->next->next;
        }
        if (b->free && b->size >= size) {
            /* Split the block if there is enough room for another header
             * plus at least 4 bytes of usable space. */
            if (b->size >= size + BLOCK_HDR_SZ + 4u) {
                block_t *split = (block_t *)((char *)(b + 1) + size);
                split->size    = b->size - size - BLOCK_HDR_SZ;
                split->free    = 1;
                split->next    = b->next;
                b->next        = split;
                b->size        = size;
            }
            b->free = 0;
            return (void *)(b + 1);
        }
        prev = b;
        b    = b->next;
    }

    /* No free block found: extend the heap. */
    block_t *new_block = heap_extend(size);
    if (!new_block) return (void *)0;
    if (prev) prev->next = new_block;
    return (void *)(new_block + 1);
}

void *malloc(size_t sz)
{
    if (sz == 0) return (void *)0;

    unsigned int size = align4((unsigned int)sz);

    heap_lock_acquire();
    void *p = malloc_locked(size);
    heap_lock_release();
    return p;
}

void free(void *ptr)
{
    if (!ptr) return;
    /* The store to b->free races with malloc's free-list walk if unlocked. */
    heap_lock_acquire();
    block_t *b = (block_t *)ptr - 1;
    b->free = 1;
    /* Coalescing deferred to the next malloc() pass. */
    heap_lock_release();
}

void *calloc(size_t n, size_t sz)
{
    if (sz && n > (size_t)-1 / sz) return (void *)0;   /* overflow */
    size_t total = n * sz;
    void *p = malloc(total);
    if (p) memset(p, 0, total);
    return p;
}

void *realloc(void *ptr, size_t sz)
{
    if (!ptr)  return malloc(sz);
    if (!sz)   { free(ptr); return (void *)0; }

    unsigned int want = align4((unsigned int)sz);
    heap_lock_acquire();
    block_t *b = (block_t *)ptr - 1;
    /* Absorb following free blocks so an in-place grow is possible. */
    while (b->next && b->next->free &&
           (char *)b->next == (char *)(b + 1) + b->size && b->size < want) {
        b->size += BLOCK_HDR_SZ + b->next->size;
        b->next  = b->next->next;
    }
    if (b->size >= want) {
        if (b->size >= want + BLOCK_HDR_SZ + 4u) {   /* give the tail back */
            block_t *split = (block_t *)((char *)(b + 1) + want);
            split->size = b->size - want - BLOCK_HDR_SZ;
            split->free = 1;
            split->next = b->next;
            b->next     = split;
            b->size     = want;
        }
        heap_lock_release();
        return ptr;
    }
    unsigned int old = b->size;
    void *np = malloc_locked(want);
    if (np) {
        memcpy(np, ptr, old);
        b->free = 1;
    }
    heap_lock_release();
    return np;      /* on failure the original block is untouched */
}

int abs(int v)   { return v < 0 ? -v : v; }
long labs(long v) { return v < 0 ? -v : v; }

static int is_space(int c) { return c == ' ' || (c >= '\t' && c <= '\r'); }

static unsigned long parse_ul(const char *s, char **end, int base, int *overflow)
{
    const char *p = s;
    int neg = 0;
    while (is_space(*p)) p++;
    if (*p == '-') { neg = 1; p++; } else if (*p == '+') p++;
    if ((base == 0 || base == 16) && p[0] == '0' && (p[1] == 'x' || p[1] == 'X')
        && ((p[2] >= '0' && p[2] <= '9') || ((p[2] | 32) >= 'a' && (p[2] | 32) <= 'f'))) {
        p += 2; base = 16;
    } else if (base == 0) {
        base = (p[0] == '0') ? 8 : 10;
    }
    unsigned long v = 0;
    int any = 0, over = 0;
    for (;; p++) {
        int d;
        if (*p >= '0' && *p <= '9')            d = *p - '0';
        else if ((*p | 32) >= 'a' && (*p | 32) <= 'z') d = (*p | 32) - 'a' + 10;
        else break;
        if (d >= base) break;
        any = 1;
        if (v > (0xFFFFFFFFul - (unsigned long)d) / (unsigned long)base) over = 1;
        else v = v * (unsigned long)base + (unsigned long)d;
    }
    if (end) *end = (char *)(any ? p : s);
    *overflow = over;
    return neg ? 0ul - v : v;
}

unsigned long strtoul(const char *s, char **end, int base)
{
    int over;
    unsigned long v = parse_ul(s, end, base, &over);
    if (over) { errno = ERANGE; return 0xFFFFFFFFul; }
    return v;
}

long strtol(const char *s, char **end, int base)
{
    const char *p = s;
    while (is_space(*p)) p++;
    int neg = (*p == '-');
    int over;
    unsigned long v = parse_ul(s, end, base, &over);
    if (neg && !over) v = 0ul - v;          /* back to the magnitude */
    if (over || v > (neg ? 0x80000000ul : 0x7FFFFFFFul)) {
        errno = ERANGE;
        return neg ? LONG_MIN : LONG_MAX;
    }
    return neg ? (long)(0ul - v) : (long)v;
}

long atol(const char *s) { return strtol(s, (char **)0, 10); }

static unsigned long rand_state = 1;
void srand(unsigned int seed) { rand_state = seed; }
int  rand(void)
{
    rand_state = rand_state * 1103515245ul + 12345ul;
    return (int)((rand_state >> 16) & 0x7FFF);
}

/* In-place heapsort: O(n log n), no recursion, no allocation. */
static void sift(char *a, size_t sz, size_t root, size_t n,
                 int (*cmp)(const void *, const void *))
{
    for (;;) {
        size_t child = 2 * root + 1;
        if (child >= n) return;
        if (child + 1 < n && cmp(a + child * sz, a + (child + 1) * sz) < 0) child++;
        if (cmp(a + root * sz, a + child * sz) >= 0) return;
        for (size_t i = 0; i < sz; i++) {
            char t = a[root * sz + i];
            a[root * sz + i] = a[child * sz + i];
            a[child * sz + i] = t;
        }
        root = child;
    }
}

void qsort(void *base, size_t n, size_t sz, int (*cmp)(const void *, const void *))
{
    char *a = (char *)base;
    if (n < 2 || sz == 0) return;
    for (size_t i = n / 2; i-- > 0; ) sift(a, sz, i, n, cmp);
    for (size_t end = n - 1; end > 0; end--) {
        for (size_t i = 0; i < sz; i++) {
            char t = a[i]; a[i] = a[end * sz + i]; a[end * sz + i] = t;
        }
        sift(a, sz, 0, end, cmp);
    }
}

void *bsearch(const void *key, const void *base, size_t n, size_t sz,
              int (*cmp)(const void *, const void *))
{
    size_t lo = 0, hi = n;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        const void *e = (const char *)base + mid * sz;
        int c = cmp(key, e);
        if (c == 0) return (void *)e;
        if (c < 0) hi = mid; else lo = mid + 1;
    }
    return (void *)0;
}

int atoi(const char *s)
{
    int n    = 0;
    int sign = 1;
    while (*s == ' ' || *s == '\t') s++;
    if      (*s == '-') { sign = -1; s++; }
    else if (*s == '+') {             s++; }
    while (*s >= '0' && *s <= '9')
        n = n * 10 + (*s++ - '0');
    return sign * n;
}

/* Parse "a.b.c.d" into a host-byte-order IPv4 address (a in the high octet).
 * Returns 1 on success, 0 on malformed input. */
int inet_aton(const char *s, unsigned int *out_ip)
{
    unsigned int ip = 0;
    for (int octet = 0; octet < 4; octet++) {
        if (*s < '0' || *s > '9') return 0;   /* need at least one digit */
        unsigned int v = 0;
        while (*s >= '0' && *s <= '9') {
            v = v * 10u + (unsigned int)(*s++ - '0');
            if (v > 255u) return 0;
        }
        ip = (ip << 8) | v;
        if (octet < 3) {
            if (*s != '.') return 0;
            s++;
        }
    }
    if (*s != '\0') return 0;   /* trailing garbage */
    if (out_ip) *out_ip = ip;
    return 1;
}

/* -- Process-level helpers ---------------------------------------------- */

#define ATEXIT_MAX 32
static void (*atexit_fns[ATEXIT_MAX])(void);
static int atexit_n;

int atexit(void (*fn)(void))
{
    if (atexit_n >= ATEXIT_MAX) return -1;
    atexit_fns[atexit_n++] = fn;
    return 0;
}

/* Run atexit handlers (LIFO) then terminate.  Real exit() is in syscall.S;
 * programs that want handlers call this via the stdlib.h macro below. */
void __run_atexit(void)
{
    while (atexit_n > 0) atexit_fns[--atexit_n]();
}

void _exit(int code) __attribute__((noreturn));

void exit(int code)
{
    __run_atexit();
    _exit(code);
}

void abort(void)
{
    for (;;) _exit(134);
}

char *getenv(const char *name) { (void)name; return (char *)0; }   /* no environment */

/* -- strtod ---------------------------------------------------------------- *
 * Decimal mantissa accumulated in 80-bit long double (up to 19 significant
 * digits exactly), scaled by 10^exp via binary exponentiation.  Handles
 * inf/infinity/nan; hex floats are not supported. */
static int lower_(int c) { return (c >= 'A' && c <= 'Z') ? c + 32 : c; }

static int match_word(const char *p, const char *w)
{
    int i = 0;
    while (w[i] && lower_(p[i]) == w[i]) i++;
    return w[i] == '\0' ? i : 0;
}

long double strtold(const char *s, char **end)
{
    const char *p = s;
    while (is_space(*p)) p++;
    int neg = 0;
    if (*p == '-') { neg = 1; p++; } else if (*p == '+') p++;

    int k;
    if ((k = match_word(p, "infinity")) || (k = match_word(p, "inf"))) {
        if (end) *end = (char *)(p + k);
        return neg ? -(long double)HUGE_VAL : (long double)HUGE_VAL;
    }
    if ((k = match_word(p, "nan"))) {
        if (end) *end = (char *)(p + k);
        return NAN;
    }

    long double m = 0;
    int any = 0, dexp = 0, sig = 0;
    for (; *p >= '0' && *p <= '9'; p++) {
        any = 1;
        if (sig < 19) { m = m * 10 + (*p - '0'); if (m != 0) sig++; }
        else dexp++;
    }
    if (*p == '.') {
        p++;
        for (; *p >= '0' && *p <= '9'; p++) {
            any = 1;
            if (sig < 19) { m = m * 10 + (*p - '0'); if (m != 0) sig++; dexp--; }
        }
    }
    if (!any) { if (end) *end = (char *)s; return 0.0; }

    if ((*p | 32) == 'e') {
        const char *q = p + 1;
        int eneg = 0, ev = 0, edig = 0;
        if (*q == '-') { eneg = 1; q++; } else if (*q == '+') q++;
        for (; *q >= '0' && *q <= '9'; q++) { edig = 1; if (ev < 100000) ev = ev * 10 + (*q - '0'); }
        if (edig) { dexp += eneg ? -ev : ev; p = q; }
    }
    if (end) *end = (char *)p;

    long double r = m;
    if (m != 0) {
        long double sc = 1, b = 10;
        int e = dexp < 0 ? -dexp : dexp;
        if (e > 5000) e = 5000;
        while (e) { if (e & 1) sc *= b; b *= b; e >>= 1; }
        r = dexp < 0 ? r / sc : r * sc;
    }
    if (r > (long double)DBL_MAX) errno = ERANGE;
    return neg ? -r : r;
}

double strtod(const char *s, char **end)
{
    long double v = strtold(s, end);
    double d = (double)v;
    if (isinf(d)) errno = ERANGE;
    return d;
}

float strtof(const char *s, char **end) { return (float)strtold(s, end); }

double atof(const char *s) { return strtod(s, (char **)0); }

int system(const char *cmd) { return cmd ? -1 : 0; }   /* no shell to run */

long long llabs(long long v) { return v < 0 ? -v : v; }

/* strtoll/strtoull: same grammar as strtol, 64-bit accumulator. */
static unsigned long long parse_ull(const char *s, char **end, int base, int *neg, int *over)
{
    const char *p = s;
    while (is_space(*p)) p++;
    *neg = 0;
    if (*p == '-') { *neg = 1; p++; } else if (*p == '+') p++;
    if ((base == 0 || base == 16) && p[0] == '0' && (p[1] == 'x' || p[1] == 'X')
        && ((p[2] >= '0' && p[2] <= '9') || ((p[2] | 32) >= 'a' && (p[2] | 32) <= 'f'))) {
        p += 2; base = 16;
    } else if (base == 0) {
        base = (p[0] == '0') ? 8 : 10;
    }
    unsigned long long v = 0;
    int any = 0;
    *over = 0;
    for (;; p++) {
        int d;
        if (*p >= '0' && *p <= '9') d = *p - '0';
        else if ((*p | 32) >= 'a' && (*p | 32) <= 'z') d = (*p | 32) - 'a' + 10;
        else break;
        if (d >= base) break;
        any = 1;
        if (v > (0xFFFFFFFFFFFFFFFFull - (unsigned)d) / (unsigned)base) *over = 1;
        else v = v * (unsigned)base + (unsigned)d;
    }
    if (end) *end = (char *)(any ? p : s);
    return v;
}

unsigned long long strtoull(const char *s, char **end, int base)
{
    int neg, over;
    unsigned long long v = parse_ull(s, end, base, &neg, &over);
    if (over) { errno = ERANGE; return 0xFFFFFFFFFFFFFFFFull; }
    return neg ? 0ull - v : v;
}

long long strtoll(const char *s, char **end, int base)
{
    int neg, over;
    unsigned long long v = parse_ull(s, end, base, &neg, &over);
    if (over || v > (neg ? 0x8000000000000000ull : 0x7FFFFFFFFFFFFFFFull)) {
        errno = ERANGE;
        return neg ? LLONG_MIN : LLONG_MAX;
    }
    return neg ? (long long)(0ull - v) : (long long)v;
}

long long atoll(const char *s) { return strtoll(s, (char **)0, 10); }
