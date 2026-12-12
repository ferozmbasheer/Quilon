/*
 * fddemo -- interactive tour of per-process file descriptor tables
 * (ROADMAP3 17.0.2).  Run it from the shell:  exec fddemo.elf
 *
 * Shows that fds are numbered per process, shared by fork() through a
 * refcounted open-file table, redirectable with the general dup2(), and
 * that a pipe only reaches EOF when every holder has closed it, and that the
 * working directory is per process as well.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>

static int failures;

static void check(const char *what, int ok)
{
    printf("  [%s] %s\r\n", ok ? "ok" : "FAIL", what);
    if (!ok) failures++;
}

static void step(const char *title) { printf("\r\n== %s\r\n", title); }

int main(void)
{
    char c;

    step("1. fds are numbered per process, starting at 3");
    int a = open("hello.elf");
    int b = open("shell.elf");
    printf("  open(hello.elf)=%d  open(shell.elf)=%d\r\n", a, b);
    check("first two opens are fds 3 and 4", a == 3 && b == 4);
    close(a);
    int again = open("hello.elf");
    printf("  after close(3), open() reuses the lowest free fd: %d\r\n", again);
    check("lowest free fd is reused", again == 3);

    step("2. a child inherits fds but cannot use ones it was not given");
    int pid = fork();
    if (pid == 0) {
        printf(" Child process!");
        int ok = read(again, &c, 1) == 1;      /* inherited          */
        int bad = read(25, &c, 1) < 0;         /* never opened       */
        close(again);                          /* drops child's copy */
        exit(ok && bad ? 0 : 1);
    }
    int code = -1;
    wait(pid, &code);
    check("child read inherited fd, rejected fd 25", code == 0);
    check("parent's fd still works after the child's close()",
          read(again, &c, 1) == 1);

    step("3. errno says why a call failed");
    errno = 0;
    int r = read(25, &c, 1);
    printf("  read(25) = %d, errno = %d (EBADF = %d)\r\n", r, errno, EBADF);
    check("bad fd gives EBADF", r < 0 && errno == EBADF);
    close(again);
    close(b);

    step("4. dup2 redirects a child's stdout into a pipe");
    int p[2];
    pipe(p);
    printf("  pipe: read end fd %d, write end fd %d\r\n", p[0], p[1]);
    pid = fork();
    if (pid == 0) {
        dup2(p[1], STDOUT_FILENO);             /* stdout -> pipe     */
        close(p[0]);
        close(p[1]);
        printf("hello through the pipe");
        exit(0);
    }
    close(p[1]);                               /* parent: reader only */
    char buf[64];
    int n = 0, got;
    while ((got = read(p[0], buf + n, (int)sizeof buf - 1 - n)) > 0) n += got;
    buf[n] = 0;
    wait(pid, &code);
    printf("  parent read %d bytes: \"%s\"\r\n", n, buf);
    check("output arrived and read() hit EOF when the child exited",
          strcmp(buf, "hello through the pipe") == 0);
    close(p[0]);

    step("5. dup2 to any fd; EOF only after every duplicate is closed");
    pipe(p);
    int d = dup2(p[1], 20);
    printf("  dup2(%d, 20) = %d\r\n", p[1], d);
    check("dup2 to fd 20 works", d == 20);
    close(p[1]);
    int held = read_nonblock(p[0], &c, 1);
    check("pipe still open: fd 20 holds the write end (no EOF yet)", held == 0);
    write(20, "z", 1);
    close(20);
    check("data arrives", read(p[0], &c, 1) == 1 && c == 'z');
    check("EOF after the last write end closes", read(p[0], &c, 1) == 0);
    close(p[0]);

    step("6. the working directory is per process too");
    mkdir("fdemo");                        /* may already exist */
    pid = fork();
    if (pid == 0) {
        char cwd[64];
        chdir("fdemo");
        getcwd(cwd, sizeof cwd);
        printf("  child cd'd to %s\r\n", cwd);
        exit(strcmp(cwd, "/fdemo") == 0 ? 0 : 1);
    }
    wait(pid, &code);
    char here[64];
    getcwd(here, sizeof here);
    printf("  parent is still in %s\r\n", here);
    check("child's chdir() worked and the parent's cwd is unchanged",
          code == 0 && strcmp(here, "/") == 0);
    fremove("fdemo");                          /* leave the disk as we found it */

    printf("\r\nfddemo: %s\r\n", failures ? "FAILURES" : "ALL OK");
    return failures ? 1 : 0;
}
