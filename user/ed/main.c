/*
 * Quilon ed -- the POSIX line editor (ROADMAP3 17.2).
 *
 *   exec ed.elf [file]
 *
 * Addresses: N  .  $  +N  -N  /re/  ?re?  ,  %  ;   (e.g. 1,3p  /foo/,$d  .+2)
 * Commands:  a i c d p n l = j m t s w W q Q e E f r h H   and "." ends input.
 * Regular expressions are the small Kernighan/Pike subset: c . * ^ $ [..] \c
 * The replacement of s/re/new/[g][p] understands & and \&.
 *
 * Plain C over <stdio.h>, so it also builds with the host compiler:
 *   cc -o /tmp/ed user/ed/main.c
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* -- Buffer: an array of heap lines, numbered 1..n --------------------------- */
static char **L;                 /* L[1..n] */
static int    n, cap, cur;
static char   fname[128];
static int    dirty;
static char   lastre[128];
static char   errmsg[64] = "";
static int    verbose;           /* H: print messages instead of just '?' */

static int fail(const char *m)
{
    snprintf(errmsg, sizeof errmsg, "%s", m);
    puts(verbose ? m : "?");
    return -1;
}

static int grow(void)
{
    if (n + 2 >= cap) {
        int nc = cap ? cap * 2 : 64;
        char **p = realloc(L, (size_t)nc * sizeof *L);
        if (!p) return -1;
        L = p; cap = nc;
    }
    return 0;
}

static int insert_line(int after, const char *text)   /* text is copied */
{
    if (after < 0 || after > n || grow()) return -1;
    char *c = strdup(text);
    if (!c) return -1;
    memmove(&L[after + 2], &L[after + 1], (size_t)(n - after) * sizeof *L);
    L[after + 1] = c;
    n++;
    dirty = 1;
    return 0;
}

static void delete_range(int a, int b)
{
    for (int i = a; i <= b; i++) free(L[i]);
    memmove(&L[a], &L[b + 1], (size_t)(n - b) * sizeof *L);
    n -= b - a + 1;
    cur = a <= n ? a : n;
    dirty = 1;
}

/* -- Tiny regex (Kernighan & Pike) with bracket classes ------------------------ */
static int matchhere(const char *re, const char *t);

static int match_class(const char *re, int c, const char **end)
{
    int neg = 0, ok = 0;
    re++;                                   /* past '[' */
    if (*re == '^') { neg = 1; re++; }
    int first = 1;
    while (*re && (*re != ']' || first)) {
        first = 0;
        if (re[1] == '-' && re[2] && re[2] != ']') {
            if (c >= (unsigned char)re[0] && c <= (unsigned char)re[2]) ok = 1;
            re += 3;
        } else {
            if (c == (unsigned char)*re) ok = 1;
            re++;
        }
    }
    *end = *re ? re + 1 : re;
    return ok != neg;
}

/* One regex atom at re: length in bytes, and whether it matches char c. */
static int atom_len(const char *re)
{
    if (*re == '\\' && re[1]) return 2;
    if (*re == '[') {
        const char *e = re + 1;
        if (*e == '^') e++;
        if (*e == ']') e++;
        while (*e && *e != ']') e++;
        return (int)(e - re) + (*e ? 1 : 0);
    }
    return 1;
}

static int atom_match(const char *re, int c)
{
    if (c == '\0') return 0;
    if (*re == '.') return 1;
    if (*re == '\\' && re[1]) return c == (unsigned char)re[1];
    if (*re == '[') { const char *e; return match_class(re, c, &e); }
    return c == (unsigned char)*re;
}

static int matchstar(const char *atom, int alen, const char *re, const char *t)
{
    const char *p = t;
    while (atom_match(atom, (unsigned char)*p)) p++;     /* greedy */
    for (;; p--) {
        if (matchhere(re, p)) return 1;
        if (p == t) return 0;
    }
    (void)alen;
}

static const char *match_end;   /* end of the last successful match */

static int matchhere(const char *re, const char *t)
{
    if (re[0] == '\0') { match_end = t; return 1; }
    if (re[0] == '$' && re[1] == '\0') { if (*t == '\0') { match_end = t; return 1; } return 0; }
    int al = atom_len(re);
    if (re[al] == '*') return matchstar(re, al, re + al + 1, t);
    if (atom_match(re, (unsigned char)*t)) return matchhere(re + al, t + 1);
    return 0;
}

/* Find the first match at or after `from` in `line`; sets *ms and match_end. */
static int regex_find(const char *re, const char *line, const char *from, const char **ms)
{
    if (re[0] == '^') {
        if (from != line) return 0;
        if (matchhere(re + 1, from)) { *ms = from; return 1; }
        return 0;
    }
    const char *t = from;
    do {
        if (matchhere(re, t)) { *ms = t; return 1; }
    } while (*t++);
    return 0;
}

/* -- Address parsing ------------------------------------------------------------ */
static const char *ip;          /* cursor in the command line */

static void skipws(void) { while (*ip == ' ' || *ip == '\t') ip++; }

/* Read a delimited regex into dst (empty => reuse the last one). */
static int read_re(char delim, char *dst, size_t sz)
{
    size_t k = 0;
    while (*ip && *ip != delim) {
        if (*ip == '\\' && ip[1]) {
            if (ip[1] == delim) { ip++; }
            else if (k + 1 < sz) dst[k++] = *ip++;
        }
        if (k + 1 < sz) dst[k++] = *ip;
        ip++;
    }
    dst[k] = '\0';
    if (*ip == delim) ip++;
    if (k == 0) { if (!lastre[0]) return -1; strcpy(dst, lastre); }
    else strcpy(lastre, dst);
    return 0;
}

static int search(const char *re, int dir)
{
    for (int k = 1; k <= n; k++) {
        int i = ((cur - 1 + dir * k) % n + n) % n + 1;
        const char *ms;
        if (regex_find(re, L[i], L[i], &ms)) return i;
    }
    return -1;
}

#define NOADDR (-100)

/* Parse one address; returns a line number (0 is valid), NOADDR if none was
 * given, or -1 on error. */
static int parse_one(void)
{
    int a = -2;
    skipws();
    if (*ip == '.') { a = cur; ip++; }
    else if (*ip == '$') { a = n; ip++; }
    else if (*ip >= '0' && *ip <= '9') { a = 0; while (*ip >= '0' && *ip <= '9') a = a * 10 + (*ip++ - '0'); }
    else if (*ip == '/' || *ip == '?') {
        char d = *ip++; char re[128];
        if (read_re(d, re, sizeof re)) return fail("no previous pattern");
        a = search(re, d == '/' ? 1 : -1);
        if (a < 0) return fail("no match");
    }
    for (;;) {
        skipws();
        if (*ip == '+' || *ip == '-') {
            int sign = *ip == '+' ? 1 : -1; ip++;
            int v = 0, have = 0;
            while (*ip >= '0' && *ip <= '9') { v = v * 10 + (*ip++ - '0'); have = 1; }
            if (!have) v = 1;
            if (a == -2) a = cur;
            a += sign * v;
        } else if (a == -2 && *ip >= '0' && *ip <= '9') {
            continue;
        } else break;
    }
    return a == -2 ? NOADDR : a;
}

/* -- File I/O ----------------------------------------------------------------- */
static int read_file(const char *path, int after)
{
    FILE *f = fopen(path, "r");
    if (!f) return fail("cannot open file");
    char line[1024];
    long bytes = 0;
    int at = after;
    while (fgets(line, sizeof line, f)) {
        size_t len = strlen(line);
        bytes += (long)len;
        if (len && line[len - 1] == '\n') line[len - 1] = '\0';
        if (insert_line(at, line)) { fclose(f); return fail("out of memory"); }
        at++;
    }
    fclose(f);
    cur = at;
    printf("%ld\n", bytes);
    return 0;
}

static int write_file(const char *path, int a, int b, const char *mode)
{
    FILE *f = fopen(path, mode);
    if (!f) return fail("cannot open file");
    long bytes = 0;
    for (int i = a; i <= b; i++) {
        fputs(L[i], f); fputc('\n', f);
        bytes += (long)strlen(L[i]) + 1;
    }
    if (fclose(f)) return fail("write error");
    printf("%ld\n", bytes);
    return 0;
}

static int read_text_lines(int after)       /* a/i/c input until a lone "." */
{
    char line[1024];
    int at = after;
    for (;;) {
        if (!fgets(line, sizeof line, stdin)) break;
        size_t len = strlen(line);
        if (len && line[len - 1] == '\n') line[--len] = '\0';
        if (strcmp(line, ".") == 0) break;
        if (insert_line(at, line)) return fail("out of memory");
        at++;
    }
    cur = at;
    return 0;
}

/* -- Substitution --------------------------------------------------------------- */
static int substitute(int a, int b)
{
    char re[128], rep[256];
    char d = *ip;
    if (!d || d == ' ') return fail("bad s command");
    ip++;
    if (read_re(d, re, sizeof re)) return fail("no previous pattern");
    size_t k = 0;
    while (*ip && *ip != d) {
        if (*ip == '\\' && ip[1]) { if (k + 2 < sizeof rep) { rep[k++] = *ip; rep[k++] = ip[1]; } ip += 2; }
        else { if (k + 1 < sizeof rep) rep[k++] = *ip; ip++; }
    }
    rep[k] = '\0';
    if (*ip == d) ip++;
    int global = 0, print = 0;
    while (*ip == 'g' || *ip == 'p') { if (*ip == 'g') global = 1; else print = 1; ip++; }

    int changed = 0;
    for (int i = a; i <= b; i++) {
        char out[2048]; size_t o = 0;
        const char *line = L[i], *p = line;
        int did = 0;
        for (;;) {
            const char *ms;
            if (!regex_find(re, line, p, &ms)) break;
            const char *me = match_end;
            size_t pre = (size_t)(ms - p);
            if (o + pre + 1 >= sizeof out) break;
            memcpy(out + o, p, pre); o += pre;
            for (const char *r = rep; *r; r++) {
                if (*r == '&') { size_t ml = (size_t)(me - ms); if (o + ml + 1 < sizeof out) { memcpy(out + o, ms, ml); o += ml; } }
                else if (*r == '\\' && r[1]) { r++; if (o + 2 < sizeof out) out[o++] = *r; }
                else if (o + 2 < sizeof out) out[o++] = *r;
            }
            did = 1;
            if (me == ms) {                           /* empty match: step over a char */
                if (!*ms) { p = ms; break; }
                if (o + 2 < sizeof out) out[o++] = *ms;
                p = ms + 1;
            } else p = me;
            if (!global || !*p) { if (!global) break; }
            if (!*p) break;
        }
        if (!did) continue;
        size_t rest = strlen(p);
        if (o + rest + 1 >= sizeof out) return fail("line too long");
        memcpy(out + o, p, rest + 1);
        char *nl = strdup(out);
        if (!nl) return fail("out of memory");
        free(L[i]); L[i] = nl;
        cur = i; changed = 1; dirty = 1;
    }
    if (!changed) return fail("no match");
    if (print) puts(L[cur]);
    return 0;
}

/* -- Main loop ------------------------------------------------------------------ */
static void print_lines(int a, int b, int num, int list)
{
    for (int i = a; i <= b; i++) {
        if (num) printf("%d\t", i);
        if (list) {
            for (const char *c = L[i]; *c; c++) {
                if (*c == '\t') fputs("\\t", stdout);
                else if (*c == '\\') fputs("\\\\", stdout);
                else if ((unsigned char)*c < 32) printf("\\%03o", (unsigned char)*c);
                else putchar(*c);
            }
            puts("$");
        } else puts(L[i]);
    }
    cur = b;
}

int main(int argc, char **argv)
{
    if (argc > 1) {
        snprintf(fname, sizeof fname, "%s", argv[1]);
        FILE *probe = fopen(fname, "r");
        if (probe) { fclose(probe); read_file(fname, 0); dirty = 0; }
        else printf("%s: no such file\n", fname);
    }

    char line[1024];
    int quit_warned = 0;
    for (;;) {
        if (!fgets(line, sizeof line, stdin)) break;
        size_t len = strlen(line);
        if (len && line[len - 1] == '\n') line[len - 1] = '\0';
        ip = line;

        /* -- address range -- */
        int a = 0, b = 0, have = 0;
        skipws();
        if (*ip == '%') { a = 1; b = n; have = 2; ip++; }
        else {
            int x = parse_one();
            if (x == -1) continue;
            if (*ip == ',' || *ip == ';') {
                int semi = (*ip == ';');
                ip++;
                int savecur = cur;
                if (semi && x != NOADDR) cur = x;
                int y = parse_one();
                if (y == -1) { cur = savecur; continue; }
                if (x == NOADDR) x = semi ? cur : 1;
                if (y == NOADDR) y = n;
                a = x; b = y; have = 2;
            } else if (x != NOADDR) { a = b = x; have = 1; }
        }
        skipws();
        char cmd = *ip ? *ip++ : 'p';
        int implicit = (*(ip - 1) == 0 && *line == 0);   /* empty line => print next */
        if (!*line) { cmd = 'p'; a = b = cur + 1; have = 1; implicit = 1; }
        (void)implicit;
        if (!have) { a = b = cur; }
        else if (have == 1 && cmd != 'a' && cmd != 'i' && cmd != 'r' && cmd != 'm' && cmd != 't') { /* single address */ }

        int needs_lines = (cmd=='d'||cmd=='p'||cmd=='n'||cmd=='l'||cmd=='c'||cmd=='j'||cmd=='s'||cmd=='m'||cmd=='t');
        if (needs_lines && n == 0) { fail("invalid address"); continue; }
        if (needs_lines || cmd == '=') {
            if (cmd != '=' || have) {
                if (a < 1 || b > n || a > b) { fail("invalid address"); continue; }
            }
        }
        if ((cmd == 'a' || cmd == 'i' || cmd == 'r') && (b < 0 || b > n)) { fail("invalid address"); continue; }

        switch (cmd) {
        case 'p': print_lines(a, b, 0, 0); break;
        case 'n': print_lines(a, b, 1, 0); break;
        case 'l': print_lines(a, b, 0, 1); break;
        case '=': printf("%d\n", have ? b : n); break;
        case 'a': read_text_lines(have ? b : cur); break;
        case 'i': { int at = (have ? b : cur) - 1; if (at < 0) at = 0; read_text_lines(at); break; }
        case 'c': delete_range(a, b); read_text_lines(a - 1); break;
        case 'd': delete_range(a, b); break;
        case 'j':
            if (a == b) { if (b < n) b++; else break; }
            {
                size_t tot = 1;
                for (int i = a; i <= b; i++) tot += strlen(L[i]);
                char *j = malloc(tot);
                if (!j) { fail("out of memory"); break; }
                j[0] = '\0';
                for (int i = a; i <= b; i++) strcat(j, L[i]);
                free(L[a]); L[a] = j;
                for (int i = a + 1; i <= b; i++) free(L[i]);
                memmove(&L[a + 1], &L[b + 1], (size_t)(n - b) * sizeof *L);
                n -= b - a; cur = a; dirty = 1;
            }
            break;
        case 'm': case 't': {
            int dest = parse_one();
            if (dest == NOADDR) dest = cur;
            if (dest < 0 || dest > n || (cmd == 'm' && dest > a && dest < b)) { fail("invalid destination"); break; }
            if (cmd == 'm' && dest >= a - 1 && dest <= b) { cur = b; break; }   /* no-op move */
            int cnt = b - a + 1;
            char **tmp = malloc((size_t)cnt * sizeof *tmp);
            if (!tmp) { fail("out of memory"); break; }
            for (int i = 0; i < cnt; i++) tmp[i] = strdup(L[a + i]);
            if (cmd == 'm') {
                int d = dest; delete_range(a, b);
                if (d > b) d -= cnt;
                for (int i = 0; i < cnt; i++) { insert_line(d + i, tmp[i]); free(tmp[i]); }
                cur = d + cnt;
            } else {
                for (int i = 0; i < cnt; i++) { insert_line(dest + i, tmp[i]); free(tmp[i]); }
                cur = dest + cnt;
            }
            free(tmp);
            break;
        }
        case 's': substitute(a, b); break;
        case 'f': {
            skipws();
            if (*ip) snprintf(fname, sizeof fname, "%s", ip);
            puts(fname[0] ? fname : "no current filename");
            break;
        }
        case 'r': {
            skipws();
            const char *p = *ip ? ip : fname;
            if (!*p) { fail("no current filename"); break; }
            read_file(p, have ? b : n);
            break;
        }
        case 'e': case 'E': {
            if (cmd == 'e' && dirty && !quit_warned) { quit_warned = 1; fail("warning: buffer modified"); continue; }
            skipws();
            if (*ip) snprintf(fname, sizeof fname, "%s", ip);
            if (!fname[0]) { fail("no current filename"); break; }
            while (n > 0) delete_range(1, n);
            cur = 0;
            if (read_file(fname, 0) == 0) dirty = 0;
            break;
        }
        case 'w': case 'W': {
            skipws();
            const char *p = *ip ? ip : fname;
            if (!*p) { fail("no current filename"); break; }
            if (!fname[0]) snprintf(fname, sizeof fname, "%s", p);
            int wa = have ? a : 1, wb = have ? b : n;
            if (n == 0) { wa = 1; wb = 0; }
            if (write_file(p, wa, wb, cmd == 'W' ? "a" : "w") == 0 && !have) dirty = 0;
            break;
        }
        case 'q': case 'Q':
            if (cmd == 'q' && dirty && !quit_warned) { quit_warned = 1; fail("warning: buffer modified"); continue; }
            return 0;
        case 'h': if (errmsg[0]) puts(errmsg); break;
        case 'H': verbose = !verbose; if (verbose && errmsg[0]) puts(errmsg); break;
        default: fail("unknown command"); break;
        }
        if (cmd != 'q' && cmd != 'e') quit_warned = 0;
    }
    return 0;
}
