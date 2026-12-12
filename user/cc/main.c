/*
 * cc -- tiny driver around TinyCC (ROADMAP3 17.3).
 *
 *   exec cc.elf hello.c            -> hello.elf
 *   exec cc.elf -o out.elf a.c b.c
 *
 * Runs `tcc.elf -static -nostdlib -o OUT /tcc/lib/crt0.o SRC... libc.a libtcc1.a`
 * and waits for it.  exec() takes one command line (<= 159 chars, 16 args).
 */
#include <stdio.h>
#include <string.h>
#include <unistd.h>

int main(int argc, char **argv)
{
    char cmd[160];
    char out[40] = "";
    const char *srcs[8];
    int nsrc = 0;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-o") == 0 && i + 1 < argc) {
            snprintf(out, sizeof out, "%s", argv[++i]);
        } else if (nsrc < 8) {
            srcs[nsrc++] = argv[i];
        }
    }
    if (nsrc == 0) {
        printf("usage: cc [-o out.elf] file.c [file.c ...]\n");
        return 2;
    }
    if (!out[0]) {                       /* hello.c -> hello.elf */
        const char *s = srcs[0];
        const char *slash = strrchr(s, '/');
        if (slash) s = slash + 1;
        snprintf(out, sizeof out, "%s", s);
        char *dot = strrchr(out, '.');
        if (dot) *dot = '\0';
        strncat(out, ".elf", sizeof out - strlen(out) - 1);
    }

    int n = snprintf(cmd, sizeof cmd, "tcc.elf -static -nostdlib -o %s /tcc/lib/crt0.o", out);
    for (int i = 0; i < nsrc; i++)
        n += snprintf(cmd + n, sizeof cmd - (size_t)n, " %s", srcs[i]);
    n += snprintf(cmd + n, sizeof cmd - (size_t)n, " /tcc/lib/libc.a /tcc/lib/libtcc1.a");
    if (n >= (int)sizeof cmd) {
        printf("cc: command line too long\n");
        return 2;
    }

    int pid = exec(cmd);
    if (pid < 0) { printf("cc: cannot run tcc.elf\n"); return 2; }
    int code = 0;
    wait(pid, &code);
    if (code == 0) printf("cc: wrote %s\n", out);
    return code;
}
