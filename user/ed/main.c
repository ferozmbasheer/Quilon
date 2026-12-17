/*
 * Quilon ed -- the POSIX line editor (ROADMAP3 17.2).
 *
 *   exec ed.elf [file]
 *
 * Addresses: N  .  $  +N  -N  /re/  ?re?  'x  ,  %  ;   (e.g. 1,3p  /foo/,$d  'a,'b)
 * Commands:  a i c d p n l = j m t s w wq W q Q e E f r h H  g v u k z !
 *            and "." ends text input.
 *   g/re/cmd, v/re/cmd  run cmd on every line that matches / does not match
 *   u                   undo the last change (a second u redoes it)
 *   kx  'x              mark a line with a letter a-z / address it
 *   z[N]                print N (default 22) lines
 *   !cmd                run a program (Quilon: exec; host: system)
 * Ctrl-C (a 0x03 byte in the input, since SIGINT is ignored) abandons the
 * current command or text input and prints '?', keeping the buffer.
 * Regular expressions are the small Kernighan/Pike subset: c . * ^ $ [..] \c
 * The replacement of s/re/new/[g][p] understands & and \&.  Lines have no
 * length limit.
 *
 * Plain C over <stdio.h>, so it also builds with the host compiler:
 *   cc -o /tmp/ed user/ed/main.c
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#ifdef QUILON
#include <unistd.h>
#endif

/* -- Buffer: an array of heap lines, numbered 1..n ----------------------------
 * Each line is a malloc'd string preceded by a 32-bit flag word: bits 0-25 are
 * the marks a-z (k/'), bit 26 is the temporary selection used by g and v. */
typedef uint32_t lf_t;
#define GBIT (1u << 26)
#define LF(p) (*(lf_t *)(void *)((char *)(p) - sizeof(lf_t)))

static char **L;                 /* L[1..n] */
static int    n, cap, cur;
static char   fname[128];
static int    dirty;
static char   lastre[128];
static char   errmsg[64] = "";
static int    verbose;           /* H: print messages instead of just '?' */
static unsigned errcount;        /* bumped by every fail() */
static unsigned modcount;        /* bumped by every change to the buffer */
static int    quit_warned;
static int    zwin = 22;         /* z window */

static int fail(const char *m)
{
    snprintf(errmsg, sizeof errmsg, "%s", m);
    errcount++;
    puts(verbose ? m : "?");
    return -1;
}

static char *mkline(const char *text, size_t len, lf_t flags)
{
    char *base = malloc(sizeof(lf_t) + len + 1);
    if (!base) return NULL;
    char *p = base + sizeof(lf_t);
    memcpy(p, text, len);
    p[len] = '\0';
    LF(p) = flags;
    return p;
}
static void freeline(char *p) { free(p - sizeof(lf_t)); }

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
    char *c = mkline(text, strlen(text), 0);
    if (!c) return -1;
    memmove(&L[after + 2], &L[after + 1], (size_t)(n - after) * sizeof *L);
    L[after + 1] = c;
    n++;
    dirty = 1; modcount++;
    return 0;
}

static void delete_range(int a, int b)
{
    for (int i = a; i <= b; i++) freeline(L[i]);
    memmove(&L[a], &L[b + 1], (size_t)(n - b) * sizeof *L);
    n -= b - a + 1;
    cur = a <= n ? a : n;
    dirty = 1; modcount++;
}

/* Read one line of any length from f (no trailing newline); NULL at EOF. */
static char *read_line(FILE *f)
{
    size_t cp = 128, len = 0;
    char *b = malloc(cp);
    if (!b) return NULL;
    for (;;) {
        if (!fgets(b + len, (int)(cp - len), f)) {
            if (len == 0) { free(b); return NULL; }
            break;
        }
        len += strlen(b + len);
        if (len && b[len - 1] == '\n') { b[--len] = '\0'; break; }
        if (len < cp - 1) break;                 /* EOF without a newline */
        char *nb = realloc(b, cp * 2);
        if (!nb) { free(b); return NULL; }
        b = nb; cp *= 2;
    }
    return b;
}

/* -- Undo: one level, a deep copy of the buffer taken before each change ------ */
typedef struct { char **l; int n, cap, cur, dirty; } snap_t;
static snap_t undo_s, pend_s;
static int    have_undo;

static void snap_free(snap_t *s)
{
    for (int i = 1; i <= s->n; i++) freeline(s->l[i]);
    free(s->l);
    memset(s, 0, sizeof *s);
}

static int snap_take(snap_t *s)
{
    snap_free(s);
    s->cap = n + 2;
    s->l = malloc((size_t)s->cap * sizeof *s->l);
    if (!s->l) { s->cap = 0; return -1; }
    for (int i = 1; i <= n; i++) {
        s->l[i] = mkline(L[i], strlen(L[i]), LF(L[i]) & ~GBIT);
        if (!s->l[i]) { s->n = i - 1; snap_free(s); return -1; }
    }
    s->n = n; s->cur = cur; s->dirty = dirty;
    return 0;
}

static void do_undo(void)
{
    if (!have_undo) { fail("nothing to undo"); return; }
    char **tl = L; int tn = n, tc = cap, tcur = cur, td = dirty;
    L = undo_s.l; n = undo_s.n; cap = undo_s.cap; cur = undo_s.cur; dirty = undo_s.dirty;
    undo_s.l = tl; undo_s.n = tn; undo_s.cap = tc; undo_s.cur = tcur; undo_s.dirty = td;
}

/* -- String builder (for s///) --------------------------------------------------- */
typedef struct { char *p; size_t len, cap; } sb_t;

static int sb_add(sb_t *s, const char *d, size_t k)
{
    if (s->len + k + 1 > s->cap) {
        size_t nc = s->cap ? s->cap : 128;
        while (nc < s->len + k + 1) nc *= 2;
        char *np = realloc(s->p, nc);
        if (!np) return -1;
        s->p = np; s->cap = nc;
    }
    memcpy(s->p + s->len, d, k);
    s->len += k;
    s->p[s->len] = '\0';
    return 0;
}
static int sb_addc(sb_t *s, char c) { return sb_add(s, &c, 1); }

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
    else if (*ip == '\'') {
        ip++;
        int c = (unsigned char)*ip;
        if (c < 'a' || c > 'z') return fail("invalid mark character");
        ip++;
        lf_t bit = 1u << (c - 'a');
        for (int i = 1; i <= n; i++) if (LF(L[i]) & bit) { a = i; break; }
        if (a == -2) return fail("no such mark");
    }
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
    char *line;
    long bytes = 0;
    int at = after;
    while ((line = read_line(f)) != NULL) {
        bytes += (long)strlen(line) + 1;
        int bad = insert_line(at, line);
        free(line);
        if (bad) { fclose(f); return fail("out of memory"); }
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
    char *line;
    int at = after;
    while ((line = read_line(stdin)) != NULL) {
        if (strchr(line, 3)) {                 /* Ctrl-C: leave input mode */
            free(line);
            cur = at;
            return fail("interrupted");
        }
        if (strcmp(line, ".") == 0) { free(line); break; }
        int bad = insert_line(at, line);
        free(line);
        if (bad) return fail("out of memory");
        at++;
    }
    cur = at;
    return 0;
}

/* -- Substitution --------------------------------------------------------------- */
static int substitute(int a, int b)
{
    char re[128];
    char d = *ip;
    if (!d || d == ' ') return fail("bad s command");
    char *rep = malloc(strlen(ip) + 1);          /* the replacement: no length limit */
    if (!rep) return fail("out of memory");
    ip++;
    if (read_re(d, re, sizeof re)) { free(rep); return fail("no previous pattern"); }
    size_t k = 0;
    while (*ip && *ip != d) {
        if (*ip == '\\' && ip[1]) { rep[k++] = *ip; rep[k++] = ip[1]; ip += 2; }
        else rep[k++] = *ip++;
    }
    rep[k] = '\0';
    if (*ip == d) ip++;
    int global = 0, print = 0;
    while (*ip == 'g' || *ip == 'p') { if (*ip == 'g') global = 1; else print = 1; ip++; }

    int changed = 0;
    for (int i = a; i <= b; i++) {
        sb_t o = { NULL, 0, 0 };
        const char *line = L[i], *p = line;
        int did = 0, bad = 0;
        for (;;) {
            const char *ms;
            if (!regex_find(re, line, p, &ms)) break;
            const char *me = match_end;
            bad |= sb_add(&o, p, (size_t)(ms - p));
            for (const char *r = rep; *r; r++) {
                if (*r == '&') bad |= sb_add(&o, ms, (size_t)(me - ms));
                else if (*r == '\\' && r[1]) { r++; bad |= sb_addc(&o, *r); }
                else bad |= sb_addc(&o, *r);
            }
            did = 1;
            if (me == ms) {                           /* empty match: step over a char */
                if (!*ms) { p = ms; break; }
                bad |= sb_addc(&o, *ms);
                p = ms + 1;
            } else p = me;
            if (!global) break;
            if (!*p) break;
        }
        if (!did) { free(o.p); continue; }
        bad |= sb_add(&o, p, strlen(p));
        char *nl = bad ? NULL : mkline(o.p, o.len, LF(L[i]));
        free(o.p);
        if (!nl) { free(rep); return fail("out of memory"); }
        freeline(L[i]); L[i] = nl;
        cur = i; changed = 1; dirty = 1; modcount++;
    }
    free(rep);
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

/* Run one command line.  Returns 1 if the editor should quit, else 0 (errors
 * are reported through fail()/errcount).  in_global is set while running the
 * command list of g/v. */
static int do_line(const char *line, int in_global)
{
    ip = line;

    /* -- address range -- */
    int a = 0, b = 0, have = 0;
    skipws();
    if (*ip == '%') { a = 1; b = n; have = 2; ip++; }
    else {
        int x = parse_one();
        if (x == -1) return 0;
        if (*ip == ',' || *ip == ';') {
            int semi = (*ip == ';');
            ip++;
            int savecur = cur;
            if (semi && x != NOADDR) cur = x;
            int y = parse_one();
            if (y == -1) { cur = savecur; return 0; }
            if (x == NOADDR) x = semi ? cur : 1;
            if (y == NOADDR) y = n;
            a = x; b = y; have = 2;
        } else if (x != NOADDR) { a = b = x; have = 1; }
    }
    skipws();
    char cmd = *ip ? *ip++ : 'p';
    if (!*line) { cmd = 'p'; a = b = cur + 1; have = 1; }   /* empty line => print next */
    if (!have) { a = b = cur; }

    if (in_global && strchr("gvqQeEaicu", cmd)) { fail("invalid command in global"); return 0; }

    int needs_lines = (cmd=='d'||cmd=='p'||cmd=='n'||cmd=='l'||cmd=='c'||cmd=='j'||
                       cmd=='s'||cmd=='m'||cmd=='t'||cmd=='k');
    if (needs_lines && n == 0) { fail("invalid address"); return 0; }
    if (needs_lines || cmd == '=') {
        if (cmd != '=' || have) {
            if (a < 1 || b > n || a > b) { fail("invalid address"); return 0; }
        }
    }
    if ((cmd == 'a' || cmd == 'i' || cmd == 'r') && (b < 0 || b > n)) { fail("invalid address"); return 0; }

    /* Commands that change the buffer: take an undo snapshot first, keep it
     * only if the buffer actually changed. */
    int snapped = 0;
    unsigned mod0 = modcount;
    if (!in_global && strchr("aicdjmtsrgv", cmd)) {
        if (snap_take(&pend_s) == 0) snapped = 1;
    }

    int quit = 0;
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
            char *nl = mkline(j, strlen(j), LF(L[a]));
            free(j);
            if (!nl) { fail("out of memory"); break; }
            freeline(L[a]); L[a] = nl;
            for (int i = a + 1; i <= b; i++) freeline(L[i]);
            memmove(&L[a + 1], &L[b + 1], (size_t)(n - b) * sizeof *L);
            n -= b - a; cur = a; dirty = 1; modcount++;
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
    case 'k': {
        int c = (unsigned char)*ip;
        if (c < 'a' || c > 'z') { fail("invalid mark character"); break; }
        lf_t bit = 1u << (c - 'a');
        for (int i = 1; i <= n; i++) LF(L[i]) &= ~bit;
        LF(L[b]) |= bit;
        break;
    }
    case 'u': do_undo(); break;
    case 'z': {
        skipws();
        if (*ip >= '0' && *ip <= '9') zwin = atoi(ip);
        if (zwin < 1) zwin = 22;
        int st = have ? b : cur + 1;
        if (st < 1 || st > n) { fail("invalid address"); break; }
        int en = st + zwin - 1;
        print_lines(st, en > n ? n : en, 0, 0);
        break;
    }
    case '!': {
        skipws();
        if (!*ip) { fail("no command"); break; }
#ifdef QUILON
        int pid = exec(ip);
        if (pid < 0) { fail("cannot run command"); break; }
        int code;
        wait(pid, &code);
        puts("!");
#else
        if (system(ip) == -1) { fail("cannot run command"); break; }
        puts("!");
#endif
        break;
    }
    case 'g': case 'v': {
        int ga = have ? a : 1, gb = have ? b : n;
        skipws();
        char d = *ip;
        if (!d || d == ' ') { fail("bad g command"); break; }
        ip++;
        char re[128];
        if (read_re(d, re, sizeof re)) { fail("no previous pattern"); break; }
        if (ga < 1 || gb > n || ga > gb) { fail("invalid address"); break; }
        char *gcmd = strdup(*ip ? ip : "p");
        if (!gcmd) { fail("out of memory"); break; }
        int marked = 0;
        for (int i = ga; i <= gb; i++) {
            const char *ms;
            if ((regex_find(re, L[i], L[i], &ms) != 0) == (cmd == 'g')) { LF(L[i]) |= GBIT; marked++; }
        }
        if (!marked) { fail("no match"); free(gcmd); break; }
        for (;;) {
            int k = 0;
            for (int i = 1; i <= n; i++) if (LF(L[i]) & GBIT) { k = i; break; }
            if (!k) break;
            LF(L[k]) &= ~GBIT;
            cur = k;
            unsigned e0 = errcount;
            do_line(gcmd, 1);
            if (errcount != e0) break;            /* stop at the first error */
        }
        for (int i = 1; i <= n; i++) LF(L[i]) &= ~GBIT;
        free(gcmd);
        break;
    }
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
        if (cmd == 'e' && dirty && !quit_warned) { quit_warned = 1; fail("warning: buffer modified"); return 0; }
        skipws();
        if (*ip) snprintf(fname, sizeof fname, "%s", ip);
        if (!fname[0]) { fail("no current filename"); break; }
        while (n > 0) delete_range(1, n);
        cur = 0;
        if (read_file(fname, 0) == 0) dirty = 0;
        snap_free(&undo_s); have_undo = 0;          /* a new file is not undoable */
        break;
    }
    case 'w': case 'W': {
        /* "wq" (no space) writes and quits, as in GNU ed. */
        int wq = cmd == 'w' && ip[0] == 'q' && (ip[1] == '\0' || ip[1] == ' ' || ip[1] == '\t');
        if (wq) ip++;
        skipws();
        const char *p = *ip ? ip : fname;
        if (!*p) { fail("no current filename"); break; }
        if (!fname[0]) snprintf(fname, sizeof fname, "%s", p);
        int wa = have ? a : 1, wb = have ? b : n;
        if (n == 0) { wa = 1; wb = 0; }
        if (write_file(p, wa, wb, cmd == 'W' ? "a" : "w") == 0) {
            if (!have) dirty = 0;
            if (wq) quit = 1;
        }
        break;
    }
    case 'q': case 'Q':
        if (cmd == 'q' && dirty && !quit_warned) { quit_warned = 1; fail("warning: buffer modified"); return 0; }
        return 1;
    case 'h': if (errmsg[0]) puts(errmsg); break;
    case 'H': verbose = !verbose; if (verbose && errmsg[0]) puts(errmsg); break;
    default: fail("unknown command"); break;
    }

    if (snapped) {
        if (modcount != mod0) {                    /* it changed something: keep the snapshot */
            snap_free(&undo_s);
            undo_s = pend_s;
            memset(&pend_s, 0, sizeof pend_s);
            have_undo = 1;
        } else snap_free(&pend_s);
    }
    if (cmd != 'q' && cmd != 'e') quit_warned = 0;
    return quit;
}

int main(int argc, char **argv)
{
    signal(SIGINT, SIG_IGN);     /* Ctrl-C then arrives as a 0x03 byte, see above */

    if (argc > 1) {
        snprintf(fname, sizeof fname, "%s", argv[1]);
        FILE *probe = fopen(fname, "r");
        if (probe) { fclose(probe); read_file(fname, 0); dirty = 0; }
        else printf("%s: no such file\n", fname);
    }

    char *line;
    while ((line = read_line(stdin)) != NULL) {
        int quit;
        if (strchr(line, 3)) { fail("interrupted"); quit = 0; }
        else quit = do_line(line, 0);
        free(line);
        if (quit) break;
    }
    return 0;
}
