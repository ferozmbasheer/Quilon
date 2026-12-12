/*
 * Quilon OS -- User libc Unit Tests (section 7.1)
 *
 * Compiled with the native host gcc -- no cross-compiler or QEMU needed.
 *
 * What is tested (pure C, host build):
 *   String functions  -- strlen, strcmp, strncmp, memcpy, memset, memcmp,
 *                        memmove, strncpy, strchr
 *   stdlib: atoi      -- string-to-integer conversion
 *   stdlib: malloc/free -- first-fit block allocator with mock sbrk()
 *   stdio:  printf    -- format specifiers %d, %u, %x, %s, %c, %%
 *                        via a mock write() that captures stdout output
 *
 * What is NOT tested (requires cross-compiled ring-3 execution):
 *   syscall.S         -- int $0x80 stubs (x86 assembly, not runnable on host)
 *   crt0.S            -- startup trampoline
 *   exit()            -- SYS_EXIT syscall
 *
 * Build & run:  cd tests && make
 *
 * Mock strategy
 * -------------
 * framework.h declares:  extern long write(int, const void *, unsigned long)
 * Our mock below matches that signature.  It captures writes to fd=1
 * (stdout) in out_buf so printf tests can inspect the output.  Writes to
 * fd=2 (stderr) go into the same buffer too -- we always reset out_pos
 * before each printf call and NUL-terminate immediately after, so
 * subsequent ASSERT output doesn't corrupt the check.
 *
 * stdlib.c calls sbrk(int increment) -- we provide a mock backed by a
 * 64-KiB static array.
 *
 * NOTE: do NOT include <unistd.h> from user libc here.  That header
 * declares `int write(int, const void *, int)` which conflicts with
 * framework.h's `extern long write(int, const void *, unsigned long)`.
 * We only need <string.h>, <stdio.h>, <stdlib.h> for the tests.
 */

#include "framework.h"

/* User libc headers -- resolved to user/libc/include/ via Makefile -I flag.
 * Intentionally NOT including <unistd.h>; see note above.               */
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <ctype.h>
#include <math.h>
#include <locale.h>
#include <sys/stat.h>
#include <time.h>

/* -- Mocks -------------------------------------------------------��----------
 *
 * write() -- matches framework.h's extern declaration.
 *   All writes (stdout from printf AND stderr from ASSERT) go into out_buf.
 *   Reset out_pos = 0 before a printf call and NUL-terminate after to
 *   isolate the output under test.
 *
 * sbrk() -- backed by a static 64-KiB heap array.
 * ------------------------------------------------------------------------ */

static char   out_buf[4096];
static int    out_pos = 0;


/* -- In-memory filesystem mock for FILE* tests ------------------------------ */
#define MF_MAX 4
static struct { char name[16]; char data[2048]; int size, used; } mf[MF_MAX];
static struct { int file, pos; } mfd[8];     /* fd = index + 3 */

static int mf_find(const char *p)
{
    for (int i = 0; i < MF_MAX; i++) if (mf[i].used && strcmp(mf[i].name, p) == 0) return i;
    return -1;
}
int create(const char *p)
{
    if (mf_find(p) >= 0) return -1;
    for (int i = 0; i < MF_MAX; i++) if (!mf[i].used) {
        mf[i].used = 1; mf[i].size = 0; strncpy(mf[i].name, p, 15); return 0;
    }
    return -1;
}
int fremove(const char *p) { int i = mf_find(p); if (i < 0) return -1; mf[i].used = 0; return 0; }
int stat(const char *p, stat_t *o)
{
    int i = mf_find(p); if (i < 0) return -1;
    o->st_size = (unsigned)mf[i].size; o->st_type = 0; return 0;
}
int open(const char *p)
{
    int i = mf_find(p); if (i < 0) return -1;
    for (int d = 0; d < 8; d++) if (!mfd[d].file) { mfd[d].file = i + 1; mfd[d].pos = 0; return d + 3; }
    return -1;
}
int close(int fd) { if (fd < 3 || fd > 10) return -1; mfd[fd-3].file = 0; return 0; }
int read(int fd, void *buf, int len)
{
    if (fd < 3 || !mfd[fd-3].file) return -1;
    int f = mfd[fd-3].file - 1, left = mf[f].size - mfd[fd-3].pos;
    if (len > left) len = left;
    if (len < 0) len = 0;
    memcpy(buf, mf[f].data + mfd[fd-3].pos, (size_t)len);
    mfd[fd-3].pos += len;
    return len;
}
int lseek(int fd, int off, int whence)
{
    if (fd < 3 || !mfd[fd-3].file) return -1;
    int f = mfd[fd-3].file - 1;
    int base = whence == 0 ? 0 : whence == 1 ? mfd[fd-3].pos : mf[f].size;
    if (base + off < 0) return -1;
    return mfd[fd-3].pos = base + off;
}
static int mf_write(int fd, const char *buf, int len)
{
    if (fd < 3 || !mfd[fd-3].file) return -1;
    int f = mfd[fd-3].file - 1;
    memcpy(mf[f].data + mfd[fd-3].pos, buf, (size_t)len);
    mfd[fd-3].pos += len;
    if (mfd[fd-3].pos > mf[f].size) mf[f].size = mfd[fd-3].pos;
    return len;
}

/*
 * write() mock -- matches framework.h: extern long write(int, const void *, unsigned long)
 *
 * fd=1 (stdout): captured in out_buf for printf assertions.
 * fd=2 (stderr): passed through to the real kernel write syscall so
 *   that framework PASS/FAIL messages appear in the terminal.
 *   We call the syscall directly via inline asm to avoid re-entering
 *   this function (the kernel's write(2) ABI on x86-64 Linux: rax=1,
 *   rdi=fd, rsi=buf, rdx=count, syscall instruction).
 */
long write(int fd, const void *buf, unsigned long len)
{
    if (fd == 1) {
        const char *s = (const char *)buf;
        unsigned long i;
        for (i = 0; i < len && out_pos < (int)(sizeof(out_buf) - 1); i++)
            out_buf[out_pos++] = s[i];
        return (long)len;
    }
    if (fd >= 3) return mf_write(fd, (const char *)buf, (int)len);
    /* Pass through to the real kernel write (x86-64 Linux syscall 1). */
    long ret;
    __asm__ volatile (
        "syscall"
        : "=a"(ret)
        : "a"(1L), "D"((long)fd), "S"(buf), "d"(len)
        : "rcx", "r11", "memory"
    );
    return ret;
}

unsigned int gettime(void)  { return 1700000000u; }   /* 2023-11-14 22:13:20 UTC */
unsigned int getticks(void) { return 250; }
unsigned int gethz(void)    { return 100; }

int errno;   /* user libc errno (errno.c is not linked on the host) */

static char mock_heap[65536];
static int  mock_heap_pos = 0;
static int  mock_sbrk_calls = 0;

/* Matches user libc's unistd.h: void *sbrk(int increment) */
void *sbrk(int increment)
{
    mock_sbrk_calls++;
    if (mock_heap_pos + increment < 0 ||
        mock_heap_pos + increment > (int)sizeof(mock_heap))
        return (void *)-1;   /* simulate OOM */
    void *old = &mock_heap[mock_heap_pos];
    mock_heap_pos += increment;
    return old;
}

/* ==============���==============================���=============================
 * 1. String functions
 * =========================================================================== */

static void test_strlen(void)
{
    ASSERT_EQ((int)strlen(""),       0, "strlen empty");
    ASSERT_EQ((int)strlen("a"),      1, "strlen single char");
    ASSERT_EQ((int)strlen("hello"),  5, "strlen hello");
    ASSERT_EQ((int)strlen("abc"),    3, "strlen three chars");
}

static void test_strcmp(void)
{
    ASSERT_EQ(strcmp("",    ""),     0, "strcmp both empty");
    ASSERT_EQ(strcmp("abc", "abc"),  0, "strcmp equal strings");
    ASSERT(   strcmp("abc", "abd") < 0, "strcmp abc < abd");
    ASSERT(   strcmp("abd", "abc") > 0, "strcmp abd > abc");
    ASSERT(   strcmp("ab",  "abc") < 0, "strcmp prefix < full");
    ASSERT(   strcmp("abc", "ab")  > 0, "strcmp full > prefix");
}

static void test_strncmp(void)
{
    ASSERT_EQ(strncmp("abc", "abd", 2), 0,  "strncmp first 2 equal");
    ASSERT(   strncmp("abc", "abd", 3) < 0, "strncmp 3 chars abc<abd");
    ASSERT_EQ(strncmp("xyz", "abc", 0), 0,  "strncmp n=0 always 0");
}

static void test_memcpy(void)
{
    char dst[8] = {0};
    const char src[] = "hello";
    memcpy(dst, src, 6);
    ASSERT_EQ(dst[0], 'h',  "memcpy byte 0");
    ASSERT_EQ(dst[4], 'o',  "memcpy byte 4");
    ASSERT_EQ(dst[5], '\0', "memcpy NUL byte");
}

static void test_memset(void)
{
    char buf[8];
    memset(buf, 0xAB, 8);
    ASSERT_EQ((unsigned char)buf[0], 0xAB, "memset fills byte 0");
    ASSERT_EQ((unsigned char)buf[7], 0xAB, "memset fills byte 7");
    memset(buf, 0, 8);
    ASSERT_EQ((unsigned char)buf[0], 0x00, "memset zero");
}

static void test_memcmp(void)
{
    ASSERT_EQ(memcmp("abc", "abc", 3), 0,  "memcmp equal");
    ASSERT(   memcmp("abc", "abd", 3) < 0, "memcmp first < second");
    ASSERT(   memcmp("abd", "abc", 3) > 0, "memcmp first > second");
    ASSERT_EQ(memcmp("xyz", "abc", 0), 0,  "memcmp n=0 is 0");
}

static void test_memmove(void)
{
    char buf[] = "abcdef";
    memmove(buf + 2, buf + 1, 4);   /* overlapping: shift right */
    ASSERT_EQ(buf[2], 'b', "memmove overlap dst[0]");
    ASSERT_EQ(buf[5], 'e', "memmove overlap dst[3]");

    char a[4] = {1, 2, 3, 4};
    char b[4] = {0};
    memmove(b, a, 4);
    ASSERT_EQ((int)b[0], 1, "memmove non-overlap [0]");
    ASSERT_EQ((int)b[3], 4, "memmove non-overlap [3]");
}

static void test_strncpy(void)
{
    char dst[8];
    memset(dst, 0xFF, 8);
    strncpy(dst, "hi", 8);
    ASSERT_EQ(dst[0], 'h',  "strncpy char 0");
    ASSERT_EQ(dst[1], 'i',  "strncpy char 1");
    ASSERT_EQ(dst[2], '\0', "strncpy NUL pad 2");
    ASSERT_EQ(dst[7], '\0', "strncpy NUL pad 7");
}

static void test_strchr(void)
{
    const char *s = "hello";
    ASSERT(strchr(s, 'e')  == s + 1,       "strchr found 'e'");
    ASSERT(strchr(s, 'z')  == (char *)0,   "strchr not found 'z'");
    ASSERT(strchr(s, '\0') == s + 5,       "strchr NUL terminator");
}

/* =================��=========================================================
 * 2. stdlib: atoi
 * =============================��====================================��======== */

static void test_atoi(void)
{
    ASSERT_EQ(atoi("0"),     0,   "atoi zero");
    ASSERT_EQ(atoi("42"),    42,  "atoi positive");
    ASSERT_EQ(atoi("-17"),  -17,  "atoi negative");
    ASSERT_EQ(atoi("+5"),    5,   "atoi explicit plus");
    ASSERT_EQ(atoi("  10"), 10,   "atoi leading spaces");
    ASSERT_EQ(atoi("99abc"), 99,  "atoi stops at non-digit");
    ASSERT_EQ(atoi(""),      0,   "atoi empty string");
}

/* ===========================================================================
 * 3. stdlib: malloc / free
 *
 * All malloc tests run sequentially on a single heap (heap_head is a
 * static in stdlib.c and persists across test functions).  Tests are
 * designed so each one leaves the heap in a sensible state for the next.
 * ==================================================��======================== */

static void test_malloc_basic(void)
{
    void *p = malloc(16);
    ASSERT(p != (void *)0, "malloc non-NULL");

    void *q = malloc(16);
    ASSERT(q != (void *)0, "second malloc non-NULL");
    ASSERT(p != q,          "two allocations differ");

    memset(p, 0xAA, 16);
    memset(q, 0xBB, 16);
    ASSERT_EQ(((unsigned char *)p)[0], 0xAA, "p data intact after q write");
    ASSERT_EQ(((unsigned char *)q)[0], 0xBB, "q data correct");

    free(p);
    free(q);
}

static void test_malloc_free_reuse(void)
{
    /* After free, first-fit should reuse the freed block. */
    void *p = malloc(32);
    ASSERT(p != (void *)0, "alloc 32 bytes");
    free(p);

    int calls_before = mock_sbrk_calls;
    void *q = malloc(32);
    ASSERT(q != (void *)0, "realloc 32 bytes");
    ASSERT(q == p,          "freed block is reused (first-fit)");
    ASSERT_EQ(mock_sbrk_calls, calls_before, "no extra sbrk on reuse");
    free(q);
}

static void test_malloc_zero(void)
{
    void *p = malloc(0);
    ASSERT(p == (void *)0, "malloc(0) returns NULL");
}

static void test_malloc_growing(void)
{
    void *ptrs[4];
    int   i;
    for (i = 0; i < 4; i++) {
        ptrs[i] = malloc((size_t)(16 * (i + 1)));
        ASSERT(ptrs[i] != (void *)0, "growing alloc non-NULL");
        memset(ptrs[i], (int)(0x10 * (i + 1)), 16 * (i + 1));
    }
    for (i = 0; i < 4; i++) {
        ASSERT_EQ(((unsigned char *)ptrs[i])[0],
                  (int)(unsigned char)(0x10 * (i + 1)),
                  "sentinel byte intact");
        free(ptrs[i]);
    }
}

/* ===========================================================================
 * 4. stdio: printf format specifiers
 *
 * We reset out_pos = 0 before each printf call and NUL-terminate
 * out_buf[out_pos] immediately after.  The ASSERT macros that follow may
 * append to out_buf via fw_write -> write(), but they do so past the NUL
 * terminator and do not affect the strcmp check below.
 * ==============================���=====================================��====== */

static void test_printf_decimal(void)
{
    out_pos = 0; printf("%d", 42);    out_buf[out_pos] = '\0';
    ASSERT_STR_EQ(out_buf, "42",  "printf %d positive");

    out_pos = 0; printf("%d", -7);    out_buf[out_pos] = '\0';
    ASSERT_STR_EQ(out_buf, "-7",  "printf %d negative");

    out_pos = 0; printf("%d", 0);     out_buf[out_pos] = '\0';
    ASSERT_STR_EQ(out_buf, "0",   "printf %d zero");
}

static void test_printf_unsigned(void)
{
    out_pos = 0; printf("%u", 255u);  out_buf[out_pos] = '\0';
    ASSERT_STR_EQ(out_buf, "255", "printf %u 255");

    out_pos = 0; printf("%u", 0u);    out_buf[out_pos] = '\0';
    ASSERT_STR_EQ(out_buf, "0",   "printf %u zero");
}

static void test_printf_hex(void)
{
    out_pos = 0; printf("%x", 0xdead); out_buf[out_pos] = '\0';
    ASSERT_STR_EQ(out_buf, "dead", "printf %x 0xdead");

    out_pos = 0; printf("%x", 0u);    out_buf[out_pos] = '\0';
    ASSERT_STR_EQ(out_buf, "0",   "printf %x zero");
}

static void test_printf_string(void)
{
    out_pos = 0; printf("%s", "hello"); out_buf[out_pos] = '\0';
    ASSERT_STR_EQ(out_buf, "hello",  "printf %s basic");

    out_pos = 0; printf("%s", (char *)0); out_buf[out_pos] = '\0';
    ASSERT_STR_EQ(out_buf, "(null)", "printf %s NULL -> (null)");
}

static void test_printf_char(void)
{
    out_pos = 0; printf("%c", 'Q'); out_buf[out_pos] = '\0';
    ASSERT_EQ(out_buf[0], 'Q', "printf %c");
}

static void test_printf_percent(void)
{
    out_pos = 0; printf("100%%"); out_buf[out_pos] = '\0';
    ASSERT_STR_EQ(out_buf, "100%", "printf %%");
}

static void test_printf_mixed(void)
{
    out_pos = 0;
    printf("pid=%d hex=0x%x str=%s", 3, 0xffu, "ok");
    out_buf[out_pos] = '\0';
    ASSERT_STR_EQ(out_buf, "pid=3 hex=0xff str=ok", "printf mixed format");
}

static void test_printf_width(void)
{
    /* Left-aligned string with field width -- the bug that broke ls */
    out_pos = 0; printf("%-14s|", "hi"); out_buf[out_pos] = '\0';
    ASSERT_STR_EQ(out_buf, "hi            |", "printf %-14s left-align");

    /* Right-aligned string */
    out_pos = 0; printf("%6s|", "hi"); out_buf[out_pos] = '\0';
    ASSERT_STR_EQ(out_buf, "    hi|", "printf %6s right-align");

    /* Right-aligned unsigned with zero-pad */
    out_pos = 0; printf("%05u", 42u); out_buf[out_pos] = '\0';
    ASSERT_STR_EQ(out_buf, "00042", "printf %05u zero-pad");

    /* Width + multiple args -- subsequent args must not be skewed */
    out_pos = 0; printf("%-8s%u", "file.txt", 1234u); out_buf[out_pos] = '\0';
    ASSERT_STR_EQ(out_buf, "file.txt1234", "printf %-8s%u no arg skew");
}

static void test_puts(void)
{
    out_pos = 0;
    puts("world");
    out_buf[out_pos] = '\0';
    ASSERT_EQ(out_buf[0], 'w',  "puts first char");
    ASSERT_EQ(out_buf[5], '\n', "puts appends newline");
}

/* ===========================================================================
 * Runner
 * ========================================��================================��= */


/* -- 17.0.3: realloc/calloc, strto*, qsort, snprintf, extra string fns ----- */

static void test_realloc_calloc(void)
{
    int *z = calloc(8, sizeof(int));
    ASSERT(z != NULL, "calloc non-NULL");
    int ok = 1;
    for (int i = 0; i < 8; i++) if (z[i]) ok = 0;
    ASSERT(ok, "calloc zeroes memory");
    ASSERT(calloc((size_t)-1, 4) == NULL, "calloc overflow -> NULL");

    char *p = realloc(NULL, 10);
    ASSERT(p != NULL, "realloc(NULL) acts as malloc");
    memcpy(p, "0123456789", 10);
    char *q = realloc(p, 5000);
    ASSERT(q != NULL, "realloc grow");
    ASSERT(memcmp(q, "0123456789", 10) == 0, "realloc preserves contents");
    char *r = realloc(q, 4);
    ASSERT(r == q, "realloc shrink stays in place");
    ASSERT(memcmp(r, "0123", 4) == 0, "shrink preserves prefix");
    ASSERT(realloc(r, 0) == NULL, "realloc(p,0) frees");
    free(z);
}

static void test_strto(void)
{
    char *end;
    ASSERT_EQ((int)strtol("  -42xyz", &end, 10), -42, "strtol negative");
    ASSERT_EQ((int)(*end), 'x', "strtol end pointer");
    ASSERT_EQ((int)strtol("0x1F", NULL, 0), 31, "strtol 0x auto base");
    ASSERT_EQ((int)strtol("017", NULL, 0), 15, "strtol octal auto base");
    ASSERT_EQ((int)strtol("zz", NULL, 36), 1295, "strtol base 36");
    const char *bad = "abc";
    strtol(bad, &end, 10);
    ASSERT(end == bad, "strtol no digits -> end == start");
    ASSERT(strtol("99999999999", NULL, 10) == 2147483647L, "strtol clamps to LONG_MAX");
    ASSERT(strtol("-99999999999", NULL, 10) == -2147483647L - 1, "strtol clamps to LONG_MIN");
    ASSERT(strtol("-2147483648", NULL, 10) == -2147483647L - 1, "strtol LONG_MIN exact");
    ASSERT(strtoul("4294967295", NULL, 10) == 4294967295UL, "strtoul max");
    ASSERT(strtoul("ff", NULL, 16) == 255, "strtoul hex");
    ASSERT(atol("123") == 123, "atol");
}

static int cmp_int(const void *a, const void *b)
{
    int x = *(const int *)a, y = *(const int *)b;
    return (x > y) - (x < y);
}

static void test_qsort_bsearch(void)
{
    int a[] = { 5, 2, 9, 1, 5, 6, -3, 0, 12, 7 };
    int n = (int)(sizeof a / sizeof a[0]);
    qsort(a, (size_t)n, sizeof a[0], cmp_int);
    int sorted = 1;
    for (int i = 1; i < n; i++) if (a[i-1] > a[i]) sorted = 0;
    ASSERT(sorted, "qsort sorts ints");
    int key = 9;
    int *hit = bsearch(&key, a, (size_t)n, sizeof a[0], cmp_int);
    ASSERT(hit && *hit == 9, "bsearch finds element");
    key = 4;
    ASSERT(bsearch(&key, a, (size_t)n, sizeof a[0], cmp_int) == NULL, "bsearch miss");
    qsort(a, 0, sizeof a[0], cmp_int);   /* must not crash */
    ASSERT_EQ(abs(-5), 5, "abs");
}

static void test_snprintf(void)
{
    char b[32];
    ASSERT_EQ(snprintf(b, sizeof b, "%d-%s", 42, "ab"), 5, "snprintf returns length");
    ASSERT_EQ(strcmp(b, "42-ab"), 0, "snprintf output");
    ASSERT_EQ(snprintf(b, 4, "abcdefgh"), 8, "snprintf returns untruncated length");
    ASSERT_EQ(strcmp(b, "abc"), 0, "snprintf truncates + NUL");
    ASSERT_EQ(snprintf(NULL, 0, "%05d", 12), 5, "snprintf(NULL,0) sizes");
    sprintf(b, "%5.2s|%-4d|%+d|% d", "hello", 7, 3, 4);
    ASSERT_EQ(strcmp(b, "   he|7   |+3| 4"), 0, "width/precision/flags");
    sprintf(b, "%X %#x %o %#o", 0xBEEF, 255, 8, 8);
    ASSERT_EQ(strcmp(b, "BEEF 0xff 10 010"), 0, "X # o");
    sprintf(b, "%ld %lu %hhd", -5L, 4000000000UL, 257);
    ASSERT_EQ(strcmp(b, "-5 4000000000 1"), 0, "length modifiers");
    sprintf(b, "%.3d|%08.3d|%*d", 5, 5, 4, 9);
    ASSERT_EQ(strcmp(b, "005|     005|   9"), 0, "precision on ints, star width");
    sprintf(b, "%d", -2147483647 - 1);
    ASSERT_EQ(strcmp(b, "-2147483648"), 0, "INT_MIN");
    sprintf(b, "%p", (void *)0x1234);
    ASSERT_EQ(strcmp(b, "0x1234"), 0, "%p");
}

static void test_string_extra(void)
{
    char b[32];
    strcpy(b, "foo"); strcat(b, "bar"); strncat(b, "bazqux", 3);
    ASSERT_EQ(strcmp(b, "foobarbaz"), 0, "strcpy/strcat/strncat");
    ASSERT(strrchr("a/b/c", '/') == (char *)"a/b/c" + 3, "strrchr");
    ASSERT(strstr("hello world", "o w") != NULL, "strstr hit");
    ASSERT(strstr("hello", "xyz") == NULL, "strstr miss");
    ASSERT(memchr("abc", 'c', 3) != NULL, "memchr");
    ASSERT_EQ((int)strspn("aabbc", "ab"), 4, "strspn");
    ASSERT_EQ((int)strcspn("abc:d", ":"), 3, "strcspn");
    char *d = strdup("dup");
    ASSERT(d && strcmp(d, "dup") == 0, "strdup");
    free(d);
    ASSERT_EQ(strcmp(strerror(2), "No such file or directory"), 0, "strerror ENOENT");
}


static void test_ctype(void)
{
    ASSERT(isalpha('a') && isalpha('Z') && !isalpha('1'), "isalpha");
    ASSERT(isdigit('0') && !isdigit('a'), "isdigit");
    ASSERT(isalnum('x') && isalnum('7') && !isalnum('-'), "isalnum");
    ASSERT(isspace(' ') && isspace('\n') && isspace('\t') && !isspace('a'), "isspace");
    ASSERT(isxdigit('f') && isxdigit('A') && !isxdigit('g'), "isxdigit");
    ASSERT(ispunct('!') && !ispunct('a') && !ispunct(' '), "ispunct");
    ASSERT(isprint(' ') && !isprint('\n') && isgraph('a') && !isgraph(' '), "isprint/isgraph");
    ASSERT(iscntrl('\n') && iscntrl(127) && !iscntrl('a'), "iscntrl");
    ASSERT_EQ(toupper('q'), 'Q', "toupper");
    ASSERT_EQ(tolower('Q'), 'q', "tolower");
    ASSERT_EQ(toupper('1'), '1', "toupper non-letter");
}

static void test_time(void)
{
    time_t t = time(NULL);
    ASSERT(t == 1700000000L, "time() reads SYS_GETTIME");
    struct tm *tm = gmtime(&t);
    ASSERT(tm->tm_year == 123 && tm->tm_mon == 10 && tm->tm_mday == 14, "gmtime date");
    ASSERT(tm->tm_hour == 22 && tm->tm_min == 13 && tm->tm_sec == 20, "gmtime time");
    ASSERT_EQ(tm->tm_wday, 2, "gmtime weekday (Tuesday)");
    ASSERT_EQ(tm->tm_yday, 317, "gmtime yday");
    ASSERT(mktime(tm) == t, "mktime inverts gmtime");
    time_t leapday = 951782400L;   /* 2000-02-29 00:00:00 UTC */
    tm = gmtime(&leapday);
    ASSERT(tm->tm_mon == 1 && tm->tm_mday == 29 && tm->tm_year == 100, "gmtime leap day");
    ASSERT(clock() == 2500, "clock() in ms from ticks/hz");
}

static int atexit_order;
static void ae_a(void) { atexit_order = atexit_order * 10 + 1; }
static void ae_b(void) { atexit_order = atexit_order * 10 + 2; }

static void test_atexit(void)
{
    extern void __run_atexit(void);
    ASSERT_EQ(atexit(ae_a), 0, "atexit register a");
    ASSERT_EQ(atexit(ae_b), 0, "atexit register b");
    __run_atexit();
    ASSERT_EQ(atexit_order, 21, "atexit handlers run LIFO");
    ASSERT(getenv("HOME") == NULL, "getenv: no environment");
}


static void test_file_stdio(void)
{
    ASSERT(fopen("nofile", "r") == NULL, "fopen missing file for read -> NULL");
    FILE *f = fopen("a.txt", "w");
    ASSERT(f != NULL, "fopen w creates");
    fprintf(f, "line %d\n", 1);
    fputs("second line\n", f);
    fputc('x', f);
    ASSERT_EQ(mf[0].size, 0, "writes are buffered until flush");
    ASSERT_EQ(fclose(f), 0, "fclose flushes");
    ASSERT_EQ(mf[0].size, 7 + 12 + 1, "file size after close");

    f = fopen("a.txt", "r");
    char line[64];
    ASSERT(fgets(line, sizeof line, f) == line && strcmp(line, "line 1\n") == 0, "fgets line 1");
    int c = fgetc(f);
    ASSERT_EQ(c, 's', "fgetc");
    ASSERT_EQ(ungetc(c, f), 's', "ungetc");
    ASSERT(fgets(line, sizeof line, f) && strcmp(line, "second line\n") == 0, "fgets after ungetc");
    ASSERT_EQ(ftell(f), 19, "ftell mid-file");
    char rest[8];
    ASSERT_EQ((int)fread(rest, 1, 8, f), 1, "fread short at EOF");
    ASSERT(feof(f), "feof set");
    ASSERT(fgets(line, sizeof line, f) == NULL, "fgets at EOF -> NULL");
    ASSERT_EQ(fseek(f, 2, SEEK_SET), 0, "fseek set");
    ASSERT_EQ(fgetc(f), 'n', "read after fseek");
    ASSERT_EQ(fseek(f, 1, SEEK_CUR), 0, "fseek cur accounts for buffer");
    ASSERT_EQ(fgetc(f), ' ', "fseek cur position");
    rewind(f);
    ASSERT_EQ(fgetc(f), 'l', "rewind");
    ASSERT(fputc('z', f) == EOF, "write to read-only stream fails");
    fclose(f);

    f = fopen("a.txt", "a");
    fputs("!!", f);
    fclose(f);
    ASSERT_EQ(mf[0].size, 22, "append adds at end");
    f = fopen("a.txt", "r+");
    fseek(f, 0, SEEK_SET);
    fputc('L', f);
    fseek(f, 0, SEEK_SET);
    ASSERT_EQ(fgetc(f), 'L', "r+ read-after-write");
    fclose(f);
    f = fopen("a.txt", "w");
    fclose(f);
    ASSERT_EQ(mf[0].size, 0, "w truncates");
    ASSERT_EQ(remove("a.txt"), 0, "remove");

    char big[600];
    memset(big, 'q', sizeof big - 1); big[sizeof big - 1] = 0;
    f = fopen("big", "w");
    ASSERT_EQ(fprintf(f, "%s", big), 599, "fprintf longer than the stack buffer");
    fclose(f);
    ASSERT_EQ(mf[0].size, 599, "long fprintf written");
    remove("big");

    out_pos = 0;
    fprintf(stdout, "hi %d", 5);
    out_buf[out_pos] = 0;
    ASSERT_EQ(strcmp(out_buf, "hi 5"), 0, "stdout is unbuffered");
}


static int near_(double a, double b, double rel)
{
    double d = a - b; if (d < 0) d = -d;
    double m = b < 0 ? -b : b;
    return d <= rel * (m > 1e-300 ? m : 1);
}

static void test_math(void)
{
    ASSERT(near_(sqrt(2.0), 1.4142135623730951, 1e-15), "sqrt");
    ASSERT(floor(-1.5) == -2.0 && floor(2.9) == 2.0, "floor");
    ASSERT(ceil(-1.5) == -1.0 && ceil(2.1) == 3.0, "ceil");
    ASSERT(trunc(-2.7) == -2.0, "trunc");
    ASSERT(floor(5.0) == 5.0, "floor integer");
    ASSERT(near_(fmod(7.5, 2.0), 1.5, 1e-15), "fmod");
    ASSERT(near_(fmod(-7.5, 2.0), -1.5, 1e-15), "fmod negative");
    ASSERT(near_(sin(M_PI / 6), 0.5, 1e-14), "sin");
    ASSERT(near_(cos(M_PI / 3), 0.5, 1e-14), "cos");
    ASSERT(near_(tan(M_PI / 4), 1.0, 1e-14), "tan");
    ASSERT(near_(atan2(1.0, 1.0), M_PI / 4, 1e-15), "atan2");
    ASSERT(near_(atan2(1.0, -1.0), 3 * M_PI / 4, 1e-15), "atan2 quadrant 2");
    ASSERT(near_(asin(0.5), M_PI / 6, 1e-14), "asin");
    ASSERT(near_(acos(0.5), M_PI / 3, 1e-14), "acos");
    ASSERT(near_(exp(1.0), M_E, 1e-15), "exp(1)");
    ASSERT(near_(exp(-2.5), 0.0820849986238988, 1e-14), "exp negative");
    ASSERT(near_(log(M_E), 1.0, 1e-15), "log");
    ASSERT(near_(log10(1000.0), 3.0, 1e-14), "log10");
    ASSERT(near_(log2(8.0), 3.0, 1e-14), "log2");
    ASSERT(pow(2.0, 10.0) == 1024.0, "pow exact integer power");
    ASSERT(pow(-2.0, 3.0) == -8.0, "pow negative base odd");
    ASSERT(near_(pow(2.0, 0.5), 1.4142135623730951, 1e-14), "pow fractional");
    ASSERT(pow(2.0, -2.0) == 0.25, "pow negative exponent");
    ASSERT(isnan(pow(-2.0, 0.5)), "pow negative base fractional -> NaN");
    ASSERT(near_(pow(10.0, 100.0), 1e100, 1e-12), "pow big");
    ASSERT(ldexp(1.5, 4) == 24.0, "ldexp");
    int e;
    double m = frexp(24.0, &e);
    ASSERT(m == 0.75 && e == 5, "frexp");
    double ip;
    ASSERT(near_(modf(3.25, &ip), 0.25, 1e-15) && ip == 3.0, "modf");
    ASSERT(isinf(log(0.0)) && isnan(log(-1.0)), "log edge cases");
    ASSERT(near_(tanh(0.5), 0.46211715726000974, 1e-12), "tanh");
}

static void test_strtod(void)
{
    char *end;
    ASSERT(strtod("3.14159", &end) == 3.14159 && *end == 0, "strtod simple");
    ASSERT(strtod("  -2.5e3xyz", &end) == -2500.0 && *end == 'x', "strtod exponent + end");
    ASSERT(strtod("1e-2", NULL) == 0.01, "strtod negative exp exact");
    ASSERT(strtod(".5", NULL) == 0.5, "strtod leading dot");
    ASSERT(strtod("100", NULL) == 100.0, "strtod integer");
    ASSERT(near_(strtod("123456789012345678", NULL), 123456789012345678.0, 1e-15), "strtod long mantissa");
    ASSERT(isinf(strtod("inf", NULL)) && isnan(strtod("nan", NULL)), "strtod inf/nan");
    const char *bad = "abc";
    strtod(bad, &end);
    ASSERT(end == bad, "strtod no digits");
    ASSERT(strtod("1e", &end) == 1.0 && *end == 'e', "strtod dangling e");
    ASSERT(atof("2.5") == 2.5, "atof");
    ASSERT(near_(strtod("1.7976931348623157e308", NULL), 1.7976931348623157e308, 1e-15), "strtod DBL_MAX");
}

static void test_printf_float(void)
{
    char b[400];
    snprintf(b, sizeof b, "%f", 3.14159265);   ASSERT_EQ(strcmp(b, "3.141593"), 0, "%f default precision");
    snprintf(b, sizeof b, "%.2f", 2.675);      ASSERT_EQ(strcmp(b, "2.67") == 0 || strcmp(b, "2.68") == 0, 1, "%.2f");
    snprintf(b, sizeof b, "%.0f", 0.5);        ASSERT(strcmp(b, "0") == 0 || strcmp(b, "1") == 0, "%.0f half");
    snprintf(b, sizeof b, "%.1f", 0.05);       ASSERT(strcmp(b, "0.1") == 0 || strcmp(b, "0.0") == 0, "%.1f small");
    snprintf(b, sizeof b, "%f", 0.0);          ASSERT_EQ(strcmp(b, "0.000000"), 0, "%f zero");
    snprintf(b, sizeof b, "%f", -1.5);         ASSERT_EQ(strcmp(b, "-1.500000"), 0, "%f negative");
    snprintf(b, sizeof b, "%8.3f|", 3.14159);  ASSERT_EQ(strcmp(b, "   3.142|"), 0, "%f width");
    snprintf(b, sizeof b, "%-8.1f|", 2.0);     ASSERT_EQ(strcmp(b, "2.0     |"), 0, "%f left");
    snprintf(b, sizeof b, "%08.2f", -3.14159); ASSERT_EQ(strcmp(b, "-0003.14"), 0, "%f zero pad sign");
    snprintf(b, sizeof b, "%+.1f", 2.0);       ASSERT_EQ(strcmp(b, "+2.0"), 0, "%f plus");
    snprintf(b, sizeof b, "%f", 123456789.125);ASSERT_EQ(strcmp(b, "123456789.125000"), 0, "%f large");
    snprintf(b, sizeof b, "%.0f", 1e15);       ASSERT_EQ(strcmp(b, "1000000000000000"), 0, "%.0f 1e15");
    snprintf(b, sizeof b, "%e", 12345.678);    ASSERT_EQ(strcmp(b, "1.234568e+04"), 0, "%e");
    snprintf(b, sizeof b, "%.2E", 0.000123);   ASSERT_EQ(strcmp(b, "1.23E-04"), 0, "%E small");
    snprintf(b, sizeof b, "%e", 0.0);          ASSERT_EQ(strcmp(b, "0.000000e+00"), 0, "%e zero");
    snprintf(b, sizeof b, "%g", 100000.0);     ASSERT_EQ(strcmp(b, "100000"), 0, "%g 1e5");
    snprintf(b, sizeof b, "%g", 1000000.0);    ASSERT_EQ(strcmp(b, "1e+06"), 0, "%g 1e6 switches to exp");
    snprintf(b, sizeof b, "%g", 0.0001);       ASSERT_EQ(strcmp(b, "0.0001"), 0, "%g 1e-4");
    snprintf(b, sizeof b, "%g", 0.00001);      ASSERT_EQ(strcmp(b, "1e-05"), 0, "%g 1e-5");
    snprintf(b, sizeof b, "%g", 3.5);          ASSERT_EQ(strcmp(b, "3.5"), 0, "%g strips zeros");
    snprintf(b, sizeof b, "%g", 0.0);          ASSERT_EQ(strcmp(b, "0"), 0, "%g zero");
    snprintf(b, sizeof b, "%.14g", 3.14159265358979); ASSERT_EQ(strcmp(b, "3.1415926535898"), 0, "%.14g (Lua)");
    snprintf(b, sizeof b, "%.14g", 0.1);       ASSERT_EQ(strcmp(b, "0.1"), 0, "%.14g 0.1");
    snprintf(b, sizeof b, "%.14g", 1e100);     ASSERT_EQ(strcmp(b, "1e+100"), 0, "%.14g 1e100");
    snprintf(b, sizeof b, "%.14g", 123456789012.0); ASSERT_EQ(strcmp(b, "123456789012"), 0, "%.14g integer-valued");
    snprintf(b, sizeof b, "%g", 1.0 / 3.0);    ASSERT_EQ(strcmp(b, "0.333333"), 0, "%g one third");
    snprintf(b, sizeof b, "%f %f", INFINITY, -INFINITY); ASSERT_EQ(strcmp(b, "inf -inf"), 0, "%f inf");
    snprintf(b, sizeof b, "%F", NAN);          ASSERT_EQ(strcmp(b, "NAN"), 0, "%F nan");
    snprintf(b, sizeof b, "%.3f", 1e300 > 0 ? 0.0004 : 0); ASSERT_EQ(strcmp(b, "0.000"), 0, "%.3f rounds to zero");
    snprintf(b, sizeof b, "%.3f", 0.0006);     ASSERT_EQ(strcmp(b, "0.001"), 0, "%.3f rounds up from below");
    snprintf(b, sizeof b, "%.2f", 9.999);      ASSERT_EQ(strcmp(b, "10.00"), 0, "%.2f carries");
}


static void test_ll_strftime_misc(void)
{
    char b[64];
    snprintf(b, sizeof b, "%lld %llu %llx", -9223372036854775807LL - 1, 18446744073709551615ULL, 0x123456789abcdefLL);
    ASSERT_EQ(strcmp(b, "-9223372036854775808 18446744073709551615 123456789abcdef"), 0, "printf %lld/%llu/%llx");
    snprintf(b, sizeof b, "%5ld|%ld", 42L, -1L);
    ASSERT_EQ(strcmp(b, "   42|-1"), 0, "printf %ld still works");
    ASSERT(strtoll("-9223372036854775808", NULL, 10) == (-9223372036854775807LL - 1), "strtoll min");
    ASSERT(strtoll("9223372036854775808", NULL, 10) == 9223372036854775807LL, "strtoll clamps");
    ASSERT(strtoull("ffffffffffffffff", NULL, 16) == 18446744073709551615ULL, "strtoull max");
    ASSERT(strtoll("0x7fffffffffffffff", NULL, 0) == 9223372036854775807LL, "strtoll hex");

    time_t t = 1700000000;
    struct tm *tm = gmtime(&t);
    size_t n = strftime(b, sizeof b, "%Y-%m-%d %H:%M:%S %a %b %j %p", tm);
    ASSERT(n > 0 && strcmp(b, "2023-11-14 22:13:20 Tue Nov 318 PM") == 0, "strftime fields");
    ASSERT_EQ((int)strftime(b, 5, "%Y-%m-%d", tm), 0, "strftime too small -> 0");
    ASSERT(strftime(b, sizeof b, "%c", tm) > 0 && strcmp(b, "Tue Nov 14 22:13:20 2023") == 0, "strftime %c");

    ASSERT(setlocale(LC_ALL, "") != NULL && strcmp(localeconv()->decimal_point, ".") == 0, "locale C");
    ASSERT(strpbrk("hello", "xl") == (char *)"hello" + 2 || strpbrk("hello", "xl") != NULL, "strpbrk");
    ASSERT_EQ(strcoll("a", "b") < 0, 1, "strcoll");
}

int main(void)
{
    /* String */
    RUN_SUITE(test_strlen);
    RUN_SUITE(test_strcmp);
    RUN_SUITE(test_strncmp);
    RUN_SUITE(test_memcpy);
    RUN_SUITE(test_memset);
    RUN_SUITE(test_memcmp);
    RUN_SUITE(test_memmove);
    RUN_SUITE(test_strncpy);
    RUN_SUITE(test_strchr);

    /* stdlib */
    RUN_SUITE(test_atoi);
    RUN_SUITE(test_malloc_basic);
    RUN_SUITE(test_malloc_free_reuse);
    RUN_SUITE(test_malloc_zero);
    RUN_SUITE(test_malloc_growing);

    RUN_SUITE(test_realloc_calloc);
    RUN_SUITE(test_strto);
    RUN_SUITE(test_qsort_bsearch);
    RUN_SUITE(test_snprintf);
    RUN_SUITE(test_string_extra);

    RUN_SUITE(test_ctype);
    RUN_SUITE(test_time);
    RUN_SUITE(test_atexit);

    RUN_SUITE(test_file_stdio);

    RUN_SUITE(test_math);
    RUN_SUITE(test_strtod);
    RUN_SUITE(test_printf_float);

    RUN_SUITE(test_ll_strftime_misc);

    /* stdio */
    RUN_SUITE(test_printf_decimal);
    RUN_SUITE(test_printf_unsigned);
    RUN_SUITE(test_printf_hex);
    RUN_SUITE(test_printf_string);
    RUN_SUITE(test_printf_char);
    RUN_SUITE(test_printf_percent);
    RUN_SUITE(test_printf_mixed);
    RUN_SUITE(test_printf_width);
    RUN_SUITE(test_puts);

    TEST_SUMMARY();
}
