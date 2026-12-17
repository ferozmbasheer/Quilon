/*
 * Quilon OS -- ktest: in-OS kernel regression tests (REVIEW.md)
 *
 * The host unit tests (tests/) cover the kernel's pure-C policy code; this
 * program covers the paths that only exist on real (emulated) hardware --
 * page faults taken in ring 0, CR0.WP, process teardown.  Each check prints
 * "ktest: <name> ... ok|FAIL", and the run ends with exactly one of
 *
 *     KTEST: ALL PASS
 *     KTEST: n FAILED
 *
 * which tools/smoke_test.sh greps for (SMOKE_KEYS / SMOKE_SENTINEL), so the
 * whole suite runs headless:  make ktest
 *
 * Launch by hand from the ring-3 shell with:  exec ktest.elf
 *
 * Every check must be a regression test for a real bug: written so that it
 * FAILS (or panics the kernel) on the unfixed code.
 */

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <stdint.h>
#include <sys/stat.h>
#include <gfx.h>
#include <signal.h>
#include <setjmp.h>
#include <math.h>

static int failures;
static int me_pid;

static void report(const char *name, int ok)
{
    printf("ktest: %s ... %s\r\n", name, ok ? "ok" : "FAIL");
    if (!ok) failures++;
}

/* The largest file on the disk is the WM; any big file will do. */
#define BIG_FILE   "wm.elf"
#define BIG_READ   (96 * 1024)       /* spans 24 untouched heap pages */
#define CHUNK      512

/*
 * REVIEW.md A -- a single read() into a large, freshly-malloc'd (so not yet
 * demand-paged) buffer.  The kernel's copy into the buffer page-faults in
 * ring 0; before the fix that fault was a kernel panic.  The data is checked
 * against the same bytes read in small chunks through a stack buffer.
 */
static void test_read_into_untouched_heap(void)
{
    stat_t st;
    if (stat(BIG_FILE, &st) != 0 || st.st_size < 2 * 4096) {
        report("read() into untouched heap pages (no big file)", 0);
        return;
    }
    int want = st.st_size < BIG_READ ? (int)st.st_size : BIG_READ;

    char *buf = (char *)malloc(BIG_READ);
    if (!buf) { report("read() into untouched heap pages (malloc)", 0); return; }

    int fd = open(BIG_FILE);
    int got = (fd >= 0) ? read(fd, buf, want) : -1;   /* the ring-0 faults */
    if (fd >= 0) close(fd);

    int ok = (got == want);
    if (ok) {
        char chunk[CHUNK];
        fd = open(BIG_FILE);
        for (int off = 0; ok && off < want; off += CHUNK) {
            int n = want - off < CHUNK ? want - off : CHUNK;
            ok = (read(fd, chunk, n) == n) && memcmp(chunk, buf + off, n) == 0;
        }
        close(fd);
    }
    free(buf);
    report("read() into untouched heap pages", ok);
}

/*
 * REVIEW.md B -- copy-on-write isolation for kernel writes.  The parent
 * touches a heap page (so it is present, and CoW-shared after fork); the
 * child read()s file data into that same page.  The kernel's write must break
 * CoW: before CR0.WP was set, ring 0 ignored the read-only PTE and wrote the
 * shared frame, so the file data showed up in the parent.
 */
static void test_kernel_write_respects_cow(void)
{
    char *buf = (char *)malloc(4096);
    if (!buf) { report("kernel write breaks CoW after fork", 0); return; }
    memset(buf, 'P', 4096);

    int pid = fork();
    if (pid == 0) {
        int fd = open(BIG_FILE);
        int n  = (fd >= 0) ? read(fd, buf, 4096) : -1;
        exit(n == 4096 ? 0 : 1);
    }
    int code = -1;
    if (pid > 0) wait(pid, &code);

    int intact = 1;
    for (int i = 0; i < 4096; i++)
        if (buf[i] != 'P') { intact = 0; break; }
    free(buf);
    report("kernel write breaks CoW after fork", pid > 0 && code == 0 && intact);
}

/* -- helpers for the lifecycle checks -------------------------------------- */

static void sleep_ms(unsigned ms)
{
    unsigned hz = gethz(), t0 = getticks();
    unsigned want = (ms * hz + 999) / 1000;
    while (getticks() - t0 < want) { }
}

/* Pages leaked by `rounds` runs of fn (after one warm-up run). */
static int leaked_pages(void (*fn)(void), int rounds)
{
    fn();                                   /* warm-up: first-touch growth */
    unsigned before = free_pages();
    for (int i = 0; i < rounds; i++) fn();
    unsigned after = free_pages();
    return (int)before - (int)after;
}

/* A leak of even one address space is >= 3 pages (PD + PT + stack); a tiny
 * tolerance absorbs unrelated kernel bookkeeping. */
#define LEAK_SLACK 2

static void fork_touch_exit(void)
{
    int pid = fork();
    if (pid == 0) {
        char *p = (char *)malloc(64 * 1024);
        for (int i = 0; p && i < 64 * 1024; i += 4096) p[i] = 1;
        exit(0);
    }
    if (pid > 0) wait(pid, (int *)0);
}

static void exec_exit(void)
{
    int pid = exec("hello.elf");
    if (pid > 0) wait(pid, (int *)0);
}

/*
 * REVIEW.md C -- exit + wait must return the child's whole address space.
 * Before the fix only the slot state changed: every fork/exec leaked its page
 * directory, page tables and every page it touched.
 */
static void test_exit_frees_memory(void)
{
    int f = leaked_pages(fork_touch_exit, 4);
    printf("ktest:   fork+exit x4 leaked %d pages\r\n", f);
    report("fork+exit returns all memory", f <= LEAK_SLACK);

    int e = leaked_pages(exec_exit, 4);
    printf("ktest:   exec+exit x4 leaked %d pages\r\n", e);
    report("exec+exit returns all memory", e <= LEAK_SLACK);
}

static void fork_segv(void)
{
    int pid = fork();
    if (pid == 0) {
        *(volatile int *)0 = 1;             /* SIGSEGV */
        exit(0);
    }
    int code = 0;
    if (pid > 0) wait(pid, &code);
}

/*
 * REVIEW.md D -- death by signal goes through the same exit path: memory is
 * returned and the graphics surface is released, so a crashed WM no longer
 * blocks the next startx.  The child also maps the framebuffer, so its
 * teardown exercises PAGE_NOFREE: freeing the kernel's shadow buffer would
 * show up as ~1000 pages "gained".
 */
static void test_signal_death_cleans_up(void)
{
    unsigned before = free_pages();
    int pid = fork();
    if (pid == 0) {
        gfx_info_t info;
        if (!gfx_screen_init(&info)) exit(2);   /* take the screen */
        *(volatile int *)0 = 1;                 /* ...and crash */
        exit(0);
    }
    int code = 0;
    if (pid > 0) wait(pid, &code);
    int delta = (int)free_pages() - (int)before;
    report("SIGSEGV child reports exit code -11", code == -11);
    printf("ktest:   framebuffer owner crash: free pages %+d\r\n", delta);
    report("teardown keeps the kernel framebuffer (PAGE_NOFREE)",
           delta <= LEAK_SLACK && delta >= -LEAK_SLACK);

    int l = leaked_pages(fork_segv, 3);
    printf("ktest:   segv x3 leaked %d pages\r\n", l);
    report("SIGSEGV death returns all memory", l <= LEAK_SLACK);

    /* The crashed child owned the screen; it must be free again.  PIDs are
     * slot numbers, so a placeholder child takes the crashed child's slot
     * first: the claimant gets a DIFFERENT pid and cannot pass on a stale
     * owner record by accident.  Claiming from a child keeps this process out
     * of graphics mode. */
    int hold = fork();
    if (hold == 0) { sleep_ms(300); exit(0); }
    int claim = fork();
    if (claim == 0) {
        gfx_info_t info;
        exit(gfx_screen_init(&info) ? 0 : 1);
    }
    code = -1;
    if (claim > 0) wait(claim, &code);
    if (hold > 0)  wait(hold, (int *)0);
    report("graphics surface released after the owner crashed",
           claim > 0 && claim != pid && code == 0);
}

static void orphan_round(void)
{
    int pid = fork();
    if (pid == 0) {
        if (fork() == 0) {                  /* grandchild outlives its parent */
            sleep_ms(30);
            exit(0);
        }
        exit(0);                            /* parent exits first */
    }
    if (pid > 0) wait(pid, (int *)0);
    sleep_ms(80);                           /* grandchild has exited by now */
}

/*
 * REVIEW.md E -- an orphan (parent exited first) is reaped when it exits,
 * instead of holding its slot and memory forever.  The next process creation
 * (the following round's fork) sweeps it up.
 */
static void test_orphans_are_reaped(void)
{
    int l = leaked_pages(orphan_round, 3);
    printf("ktest:   orphan x3 leaked %d pages\r\n", l);
    report("orphaned processes are reaped", l <= LEAK_SLACK + 4);
}

/*
 * REVIEW.md E -- a shell whose terminal goes away (stdin pipe writer closed)
 * must exit.  It used to retry read() forever, so every closed WM terminal
 * left an orphan shell spinning at 100% CPU.
 */
static void test_shell_exits_on_eof(void)
{
    int in[2], out[2];
    if (pipe(in) || pipe(out)) { report("shell exits on stdin EOF (pipe)", 0); return; }
    int pid = exec_redir("shell.elf", in[0], out[1]);
    if (pid < 0) { report("shell exits on stdin EOF (exec)", 0); return; }
    close(in[1]);                           /* the terminal "closes" */

    int state = 1;
    char sink[256];
    unsigned hz = gethz(), t0 = getticks();
    while (state == 1 && getticks() - t0 < 2 * hz) {
        while (read_nonblock(out[0], sink, sizeof sink) > 0) { }  /* drain */
        state = wait_nohang(pid, (int *)0);
    }
    close(out[0]);
    report("shell exits on stdin EOF (and is reaped)", state == 0);
}

/*
 * REVIEW.md H -- ring 3 must not reach kernel memory.  usermode_initialize()
 * used to set PAGE_USER on the identity map AND the kernel-high window (they
 * share one page table) for the old in-kernel ring-3 demos, so every process
 * could read and write the kernel image, PCBs and page tables: a stray app
 * pointer silently corrupted the kernel instead of raising SIGSEGV.
 * Each probe runs in a child; being killed by SIGSEGV (-11) is the pass.
 */
static int probe_kernel(char which)
{
    int in[2];
    if (pipe(in)) return 99;
    write(in[1], &which, 1);
    int pid = exec_redir("kprobe.elf", in[0], -1);   /* child owns in[0] */
    close(in[1]);
    int code = 99;
    if (pid > 0) wait(pid, &code);
    return code;
}

static void test_kernel_memory_isolated(void)
{
    report("ring 3 cannot read kernel text (0xC0100000)",
           probe_kernel('k') == -11);
    report("ring 3 cannot read the identity map (0x00100000)",
           probe_kernel('i') == -11);
}

/*
 * REVIEW.md F -- the VFS and the FAT16/ext2 drivers had no locking.  Syscalls
 * are preemptible, and the drivers share static scratch buffers, so two
 * processes reading files at once could get each other's sectors.  Several
 * processes read the same file in small chunks (many driver calls, many
 * chances to be preempted mid-read) and compare checksums with a reference.
 */
static unsigned file_checksum(const char *path, int limit)
{
    char chunk[512];
    unsigned sum = 2166136261u;             /* FNV-1a */
    int fd = open(path);
    if (fd < 0) return 0;
    int total = 0, n;
    while (total < limit && (n = read(fd, chunk, sizeof chunk)) > 0) {
        for (int i = 0; i < n; i++) sum = (sum ^ (unsigned char)chunk[i]) * 16777619u;
        total += n;
    }
    close(fd);
    return sum;
}

#define RACE_PROCS  4
#define RACE_ROUNDS 150
#define RACE_LIMIT  (8 * 1024)

/* Each racer uses a DIFFERENT file: if two concurrent open()s are handed the
 * same fd slot, one process silently reads the other's file -- invisible if
 * they all read the same one.  (The vfs_open window is the driver's whole
 * directory lookup: several disk reads, easily preempted.) */
static const char *race_files[RACE_PROCS] = {
    "wm.elf", "shell.elf", "wget.elf", "gterm.elf"
};

static int race_worker(int p, unsigned ref)
{
    int bad = 0;
    for (int r = 0; r < RACE_ROUNDS; r++)
        if (file_checksum(race_files[p], RACE_LIMIT) != ref) bad++;
    return bad;
}

static void test_concurrent_reads(void)
{
    unsigned ref[RACE_PROCS];
    int refs_ok = 1;
    for (int p = 0; p < RACE_PROCS; p++) {
        ref[p] = file_checksum(race_files[p], RACE_LIMIT);
        if (!ref[p]) refs_ok = 0;
    }
    unsigned t0 = getticks();
    int pids[RACE_PROCS];
    for (int p = 1; p < RACE_PROCS; p++) {
        pids[p] = fork();
        if (pids[p] == 0) exit(race_worker(p, ref[p]));
    }
    int bad = race_worker(0, ref[0]);
    for (int p = 1; p < RACE_PROCS; p++) {
        int code = 99;
        if (pids[p] > 0) wait(pids[p], &code);
        bad += code;
    }
    printf("ktest:   %d of %d concurrent file reads got wrong data (%u ticks)\r\n",
           bad, RACE_PROCS * RACE_ROUNDS, getticks() - t0);
    report("concurrent opens/reads of different files stay correct",
           refs_ok && bad == 0);
}

/*
 * Lost wakeup in wait() (found by the concurrent-read check, which hung ~1 run
 * in 4): the parent is woken by ANY child's exit, but SYS_WAIT set BLOCKED
 * only once -- after a sibling's exit woke it, it slept again still RUNNING
 * and the awaited child's exit, which only wakes a BLOCKED parent, was lost.
 * Deterministic: wait for a slow child while a fast sibling exits first.
 * On the old kernel this hangs (no KTEST line -> the run fails).
 */
static void test_wait_survives_sibling_exit(void)
{
    int slow = fork();
    if (slow == 0) { sleep_ms(300); exit(7); }
    int fast = fork();
    if (fast == 0) exit(0);                 /* exits while we wait for slow */
    int code = -1, fcode = -1;
    int r1 = (slow > 0) ? wait(slow, &code) : -1;
    int r2 = (fast > 0) ? wait(fast, &fcode) : -1;
    report("wait() for one child survives a sibling exiting first",
           r1 == 0 && code == 7 && r2 == 0 && fcode == 0);
}

/*
 * REVIEW.md J -- the intermittent hang right after a child exits.
 *
 * context_switch did not save EFLAGS, so a process resumed with whatever
 * interrupt flag the switcher had.  A process dying in an exception or at
 * the timer (IF=0) handed IF=0 to the parent it woke; the parent, asleep in
 * wait() for a different child, then went round its wait loop with
 * interrupts off -- and when nothing else was runnable it spun there
 * forever, so the timer could never wake the child it was waiting for.
 *
 * Made deterministic: wait for a child that sleeps (in wait_input, so it is
 * BLOCKED and needs the timer) while a sibling faults.  On the old kernel
 * this hangs (no KTEST line -> the run fails).
 */
static int wait_code(int pid);

static void test_wait_survives_sibling_fault(void)
{
    int sleeper = fork();
    if (sleeper == 0) {
        mouse_event_t me;
        unsigned hz = gethz(), t0 = getticks();
        while ((getticks() - t0) * 1000u / hz < 300) {
            mouse_read(&me);            /* no stale mouse bit: really sleep */
            wait_input(50, (const int *)0, 0);
        }
        exit(7);
    }
    int faulter = fork();
    if (faulter == 0) {
        sleep_ms(100);                  /* parent is blocked in wait() now */
        *(volatile int *)0 = 1;         /* dies in the page-fault handler  */
        exit(0);
    }
    int code = -1;
    int r = (sleeper > 0) ? wait(sleeper, &code) : -1;
    int fcode = wait_code(faulter);
    report("wait() survives a sibling dying in an exception (J)",
           r == 0 && code == 7 && fcode != 0 && fcode != 12345);
}

/*
 * ROADMAP3 17.0.1 -- signals reach a process wherever it is.
 *
 * Before: there was no kill() syscall, and signals were acted on only at
 * syscall exit -- a process spinning in user code, or asleep in a blocking
 * read, could never be stopped (so Ctrl-C could not work).  On the old kernel
 * these checks hang (kill() is an unknown syscall, the child never dies, and
 * wait() never returns), so the run fails with no KTEST line.
 */
static int wait_code(int pid)
{
    int code = 12345;
    if (pid <= 0 || wait(pid, &code) != 0) return 12345;
    return code;
}

static void test_kill_reaches_any_state(void)
{
    /* Spinning in ring 3, never making a syscall: needs the timer-IRQ path. */
    int spin = fork();
    if (spin == 0) { for (;;) { } }
    sleep_ms(50);
    int k = kill(spin, SIGTERM);
    report("kill() stops a child spinning in user code (-15)",
           k == 0 && wait_code(spin) == -SIGTERM);

    /* Asleep in a pipe read with no writer activity. */
    int fds[2];
    if (pipe(fds) != 0) { report("kill() wakes a blocked pipe reader (pipe)", 0); return; }
    int rd = fork();
    if (rd == 0) {
        char c;
        read(fds[0], &c, 1);            /* blocks: nobody writes */
        exit(0);
    }
    sleep_ms(50);
    k = kill(rd, SIGINT);
    report("kill() wakes a child blocked in a pipe read (-2)",
           k == 0 && wait_code(rd) == -SIGINT);
    close(fds[0]);
    close(fds[1]);

    /* Asleep reading the keyboard (stdin is the console under ktest). */
    int kb = fork();
    if (kb == 0) {
        char c;
        read(STDIN_FILENO, &c, 1);      /* blocks: nobody types */
        exit(0);
    }
    sleep_ms(50);
    k = kill(kb, SIGKILL);
    report("kill() wakes a child blocked reading the keyboard (-9)",
           k == 0 && wait_code(kb) == -SIGKILL);

    report("kill() of a nonexistent pid fails", kill(1000, SIGTERM) == -1);
}

/*
 * ROADMAP3 17.0.1 -- Ctrl-C reaches the foreground job, and only it.  intr()
 * is what the desktop terminal calls on Ctrl-C (the console path runs the
 * same process_intr_target() from the keyboard IRQ).
 */
static void test_ctrl_c_foreground_job(void)
{
    me_pid = getpid();
    report("intr() with no foreground job sends nothing", intr(me_pid) == 0);

    int job = fork();
    if (job == 0) { for (;;) { } }
    setfg(job);
    int r = intr(me_pid);
    int code = wait_code(job);
    setfg(-1);
    report("intr() SIGINTs the foreground job (-2)", r == 1 && code == -SIGINT);

    /* A job that ignores SIGINT (like the WM) gets the key as data instead. */
    int ready[2];
    if (pipe(ready) != 0) { report("SIG_IGN job is not interrupted (pipe)", 0); return; }
    int ign = fork();
    if (ign == 0) {
        signal(SIGINT, SIG_IGN);
        write(ready[1], "r", 1);
        for (;;) { }
    }
    char c;
    read(ready[0], &c, 1);              /* child has ignored SIGINT */
    setfg(ign);
    r = intr(me_pid);
    int k2 = kill(ign, SIGINT);         /* ignored: discarded, still alive */
    sleep_ms(30);
    int alive = (wait_nohang(ign, (int *)0) == 1);
    kill(ign, SIGKILL);
    code = wait_code(ign);
    setfg(-1);
    close(ready[0]);
    close(ready[1]);
    report("a job ignoring SIGINT is not interrupted (intr()==0, survives)",
           r == 0 && k2 == 0 && alive && code == -SIGKILL);

    report("signal() rejects ignoring SIGKILL",
           signal(SIGKILL, SIG_IGN) == SIG_ERR);
}

/*
 * ROADMAP3 18.1 -- wait_input(), the sleep the desktop's event loop is built
 * on.  It must time out (not return at once, not hang), wake early when a
 * watched pipe gets data -- from another process, which can only run because
 * we are asleep rather than spinning -- and be killable.
 */
static void test_wait_input(void)
{
    mouse_event_t me;
    mouse_read(&me);                    /* sync "mouse seen": no stale bit */
    unsigned hz = gethz();

    unsigned t0 = getticks();
    int r = wait_input(100, (const int *)0, 0);
    unsigned ms = (getticks() - t0) * 1000u / hz;
    report("wait_input() times out after ~100 ms with nothing ready",
           r == 0 && ms >= 90 && ms < 1000);

    report("wait_input() rejects bad arguments",
           wait_input(10, (const int *)0, WAIT_INPUT_MAX_FDS + 1) == -1 &&
           wait_input(-5, (const int *)0, 0) == -1);

    int p[2];
    if (pipe(p) != 0) { report("wait_input() pipe checks (pipe)", 0); return; }
    report("wait_input(0) polls an empty pipe without sleeping",
           wait_input(0, &p[0], 1) == 0);

    int w = fork();
    if (w == 0) { sleep_ms(100); write(p[1], "x", 1); exit(0); }
    t0 = getticks();
    r = wait_input(3000, &p[0], 1);
    ms = (getticks() - t0) * 1000u / hz;
    char c;
    read(p[0], &c, 1);
    wait_code(w);
    report("wait_input() wakes early when a watched pipe gets data",
           (r & (int)WAIT_INPUT_FD(0)) && ms < 1500);
    close(p[0]);
    close(p[1]);

    int sl = fork();
    if (sl == 0) { wait_input(WAIT_INPUT_FOREVER, (const int *)0, 0); exit(0); }
    sleep_ms(50);
    int k = kill(sl, SIGTERM);
    report("kill() wakes a child asleep in wait_input() (-15)",
           k == 0 && wait_code(sl) == -SIGTERM);
}

/*
 * ROADMAP3 18.4 -- gettime() reads the CMOS RTC.  It must return a sane date
 * (after 2020-01-01, before 2100), and advance with the PIT: ~2 s later it
 * reads 1..4 s more (the RTC ticks on whole seconds).
 */
static void test_gettime(void)
{
    unsigned t0 = gettime();
    sleep_ms(2000);
    unsigned t1 = gettime();
    printf("ktest: gettime %u -> %u\r\n", t0, t1);
    report("gettime() returns a plausible date",
           t0 >= 1577836800u && t0 < 4102444800u);
    report("gettime() advances with real time", t1 - t0 >= 1 && t1 - t0 <= 4);
}

/* 17.0.2: a failed syscall leaves a meaningful errno. */
static void test_errno(void)
{
    errno = 0;
    int fd = open("/no/such/file");
    report("open(missing) fails with ENOENT", fd < 0 && errno == ENOENT);
    errno = 0;
    char c;
    int r = read(77, &c, 1);
    report("read(bad fd) fails with EBADF", r < 0 && errno == EBADF);
}

/* 17.0.2: per-process working directory. */
static void test_cwd(void)
{
    mkdir("cwdtest");                       /* may already exist */
    int pid = fork();
    if (pid == 0) {
        char b[64];
        int ok = chdir("cwdtest") == 0 && getcwd(b, sizeof b) &&
                 strcmp(b, "/cwdtest") == 0;
        exit(ok ? 0 : 1);
    }
    int code = -1;
    wait(pid, &code);
    char b[64];
    getcwd(b, sizeof b);
    report("a child's chdir() works", code == 0);
    report("...and does not change the parent's cwd", strcmp(b, "/") == 0);

    chdir("cwdtest");
    pid = fork();
    if (pid == 0) {
        char c[64];
        getcwd(c, sizeof c);
        exit(strcmp(c, "/cwdtest") == 0 ? 0 : 1);
    }
    wait(pid, &code);
    report("a forked child inherits the parent's cwd", code == 0);
    chdir("/");
    fremove("cwdtest");                     /* leave the disk as we found it */
}

/* 17.0.2: per-process fd tables. */
static void test_fd_tables(void)
{
    /* Every process numbers its fds from 3, and a child cannot use a number
     * it was never given. */
    int fd = open("shell.elf");
    report("open() returns a small per-process fd", fd == 3 || fd == 4 || fd == 5);

    int pid = fork();
    if (pid == 0) {
        /* Inherited fd works; an unrelated number does not. */
        char c;
        int ok = read(fd, &c, 1) == 1 && read(20, &c, 1) < 0;
        close(fd);
        exit(ok ? 0 : 1);
    }
    int code = -1;
    wait(pid, &code);
    report("fork() child inherits fds and cannot use others", code == 0);

    /* The child's close() dropped only its reference. */
    char c;
    report("parent's fd survives the child closing its copy", read(fd, &c, 1) == 1);
    close(fd);
    report("close() invalidates the fd", read(fd, &c, 1) < 0);

    /* General dup2: any target fd, shared open file. */
    int p[2];
    pipe(p);
    int d = dup2(p[1], 9);
    report("dup2() to a non-standard fd works", d == 9);
    write(9, "x", 1);
    close(9);
    close(p[1]);
    char b;
    report("data written via the dup'd fd arrives", read(p[0], &b, 1) == 1 && b == 'x');
    report("EOF once every duplicate is closed", read(p[0], &b, 1) == 0);
    close(p[0]);
}

/* libc setjmp/longjmp (17.0.3): non-local return, value passing, and that
 * callee-saved registers/locals survive the jump. */
static jmp_buf jb;
static void jumper(int v) { longjmp(jb, v); }

static void test_setjmp(void)
{
    volatile int local = 7;
    int r = setjmp(jb);
    if (r == 0) {
        local = 9;
        jumper(42);
        report("longjmp does not return", 0);
        return;
    }
    report("setjmp returns longjmp's value and locals survive", r == 42 && local == 9);
    r = setjmp(jb);
    if (r == 0) longjmp(jb, 0);
    report("longjmp(env, 0) makes setjmp return 1", r == 1);
}

/* FILE* stdio over the real VFS (17.0.3). */
static void test_file_stdio(void)
{
    FILE *f = fopen("stdiotst", "w");
    if (!f) { report("FILE*: fopen(w) (skipped: read-only fs)", 1); return; }
    fprintf(f, "hello %d\nsecond\n", 42);
    fclose(f);
    char line[32];
    f = fopen("stdiotst", "r");
    int ok = f && fgets(line, sizeof line, f) && strcmp(line, "hello 42\n") == 0
             && fgets(line, sizeof line, f) && strcmp(line, "second\n") == 0
             && fgets(line, sizeof line, f) == NULL && feof(f);
    if (f) fclose(f);
    report("FILE*: write, reopen, fgets round-trip", ok);
    f = fopen("stdiotst", "a");
    fputs("more\n", f);
    fclose(f);
    stat_t st;
    report("FILE*: append extends the file", stat("stdiotst", &st) == 0 && st.st_size == 9 + 7 + 5);
    fremove("stdiotst");
}

/* Gap 6: writes under a subdirectory land in that directory, never as a
 * "DIR/NAME" junk entry in the root. */
static void test_subdir_writes(void)
{
    if (mkdir("ktsub") != 0) { report("subdir writes (skipped: read-only fs)", 1); return; }
    FILE *f = fopen("ktsub/in.txt", "w");
    int ok = f != NULL;
    if (f) { fputs("sub\n", f); fclose(f); }
    stat_t st;
    ok = ok && stat("ktsub/in.txt", &st) == 0 && st.st_size == 4;
    report("subdir: create + write + stat under a directory", ok);
    report("subdir: the file is not in the root", stat("in.txt", &st) != 0);
    char line[8];
    f = fopen("ktsub/in.txt", "r");
    report("subdir: read back", f && fgets(line, sizeof line, f) && strcmp(line, "sub\n") == 0);
    if (f) fclose(f);
    report("subdir: FAT-illegal name refused", fopen("ktsub/a*b.txt", "w") == NULL);
    report("subdir: non-empty directory not removed", fremove("ktsub") != 0);
    fremove("ktsub/in.txt");
    report("subdir: rmdir of the emptied directory", fremove("ktsub") == 0);
}

/* x87 on the real i386 target + per-process FPU state across context switches
 * (17.0.3).  Parent and child each run a long float loop with a different
 * seed while the timer preempts them; if the kernel did not save/restore the
 * FPU, the accumulators would be corrupted. */
static double fp_work(double seed)
{
    /* The accumulator stays on the x87 stack for the whole loop (st0), so a
     * context switch that does not save the FPU corrupts it. */
    double out;
    __asm__ volatile (
        "fldl  %1\n"
        "movl  $1, %%ecx\n"
        "1:\n"
        "pushl %%ecx\n"
        "fiaddl (%%esp)\n"
        "addl  $4, %%esp\n"
        "incl  %%ecx\n"
        "cmpl  $3000000, %%ecx\n"
        "jle   1b\n"
        "fstpl %0\n"
        : "=m"(out) : "m"(seed) : "ecx", "memory", "cc");
    return out;
}

static void test_fpu(void)
{
    char b[64];
    snprintf(b, sizeof b, "%.4f %g %e", 3.14159265, 0.5, 12345.678);
    report("float printf on i386", strcmp(b, "3.1416 0.5 1.234568e+04") == 0);
    report("libm on i386", sqrt(2.0) > 1.41421 && sqrt(2.0) < 1.41422 &&
           fabs(sin(M_PI / 6) - 0.5) < 1e-12 && pow(2.0, 10.0) == 1024.0 &&
           strtod("2.5e3", NULL) == 2500.0);

    int p[2];
    pipe(p);
    int pid = fork();
    if (pid == 0) {
        double r = fp_work(1000.0);
        write(p[1], &r, sizeof r);
        exit(0);
    }
    double mine = fp_work(5.0), theirs = 0;
    read(p[0], &theirs, sizeof theirs);
    int code;
    wait(pid, &code);
    double h = 3000000.0 * 3000001.0 / 2.0;     /* sum of 1..3000000 */
    report("FPU state is per-process across context switches",
           mine == 5.0 + h && theirs == 1000.0 + h);
}

/* exec() argument passing (17.2): ktest re-executes itself as its own child. */
static void test_exec_args(void)
{
    int pid = exec("ktest.elf --argv-child one two  three");
    int code = -1;
    if (pid > 0) wait(pid, &code);
    report("exec passes argc/argv to the child", pid > 0 && code == 42);
}

/* Gap 5: SYS_FSINFO reports the backing device (shared kernel/libc ABI). */
static void test_fsinfo_dev(void)
{
    fsinfo_t fi;
    memset(&fi, 0xAA, sizeof fi);
    int ok = fsinfo(&fi) == 0 && fi.type[0] != 0 && fi.dev[0] != 0 &&
             (strcmp(fi.dev, "ata0") == 0 || strcmp(fi.dev, "ata1") == 0 ||
              strcmp(fi.dev, "ramdisk") == 0 || strcmp(fi.dev, "initrd") == 0);
    report("fsinfo reports the backing device", ok);
}

/* Gap 7: the loader streams segments from the file; bigelf.elf has loaded data
 * more than 300 KiB into the file (the old loader read at most 256 KiB). */
static void test_big_elf(void)
{
    int pid = exec("bigelf.elf");
    int code = -1;
    if (pid > 0) wait(pid, &code);
    report("exec of an ELF with data past 256 KiB", pid > 0 && code == 0);
}

int main(int argc, char **argv)
{
    if (argc >= 2 && strcmp(argv[1], "--argv-child") == 0)
        exit(argc == 5 && strcmp(argv[0], "ktest.elf") == 0 && strcmp(argv[2], "one") == 0 &&
             strcmp(argv[3], "two") == 0 && strcmp(argv[4], "three") == 0 &&
             argv[5] == NULL ? 42 : 1);
    printf("ktest: kernel regression tests\r\n");
    test_read_into_untouched_heap();
    test_kernel_write_respects_cow();
    test_exit_frees_memory();
    test_signal_death_cleans_up();
    test_orphans_are_reaped();
    test_shell_exits_on_eof();
    test_kernel_memory_isolated();
    test_wait_survives_sibling_exit();
    test_concurrent_reads();
    test_kill_reaches_any_state();
    test_ctrl_c_foreground_job();
    test_wait_input();
    test_wait_survives_sibling_fault();
    test_gettime();
    test_errno();
    test_fd_tables();
    test_cwd();
    test_setjmp();
    test_file_stdio();
    test_subdir_writes();
    test_fpu();
    test_exec_args();
    test_big_elf();
    test_fsinfo_dev();

    if (failures == 0) printf("KTEST: ALL PASS\r\n");
    else               printf("KTEST: %d FAILED\r\n", failures);
    return failures ? 1 : 0;
}
