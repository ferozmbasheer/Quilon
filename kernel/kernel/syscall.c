/*
 * Quilon OS -- System Call Dispatcher
 *
 * System calls are the only safe channel through which user-mode (ring-3)
 * code can ask the kernel to perform privileged operations.
 *
 * Mechanism
 * ---------
 * User code executes `int $0x80`.  The CPU looks up vector 0x80 in the IDT.
 * Because we set DPL=3 on that gate, ring-3 code is allowed to trigger it
 * (a DPL=0 gate would raise a GPF).  The CPU then:
 *   1. Switches to ring 0 using esp0/ss0 from the TSS.
 *   2. Pushes ss, useresp, eflags, cs, eip onto the kernel stack.
 *   3. Jumps to int80_stub (boot.S).
 *
 * int80_stub saves all registers, loads the kernel data segment, and calls
 * syscall_handler with a pointer to the register save area.  On return,
 * int80_stub restores registers and `iret`s back to ring 3.
 *
 * Return value convention
 * -----------------------
 * syscall_handler writes the return value into regs->eax.  int80_stub's
 * subsequent `popa` restores EAX from that slot, so the caller sees the
 * return value in EAX after `int $0x80`.
 *
 * Adding a new syscall
 * --------------------
 * 1. Add a #define SYS_xxx constant to syscall.h.
 * 2. Add a case in the switch below.
 * 3. Document the register arguments next to the case.
 */

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#include <kernel/errno.h>
#include <kernel/syscall.h>
#include <kernel/tty.h>

#ifdef __is_kernel
#include <kernel/interrupts.h>
#include <kernel/serial.h>
#include <kernel/keyboard.h>
#include <kernel/vfs.h>
#include <kernel/usermode.h>
#include <kernel/process.h>
#include <kernel/scheduler.h>
#include <kernel/elf.h>
#include <kernel/paging.h>
#include <kernel/pmm.h>
#include <kernel/signal.h>
#include <kernel/pit.h>
#include <kernel/vma.h>
#include <kernel/pci.h>
#include <kernel/rtl8139.h>
#include <kernel/net.h>
#include <kernel/vbe.h>
#include <kernel/mouse.h>
#include <kernel/waitq.h>
#include <kernel/power.h>
#include <kernel/rtc.h>
#include <kernel/demos.h>
#include <string.h>
#endif

/* Virtual address where the user heap starts (just above typical ELF range). */
#define USER_HEAP_START  0x00800000u

/* Upper bound for the heap break.  Kept well below the gfx mapping
 * (0x60000000) and the user stack so a runaway sbrk cannot collide with them. */
#define USER_HEAP_MAX    0x40000000u

/* Fixed user-space VA where SYS_GFX_MAP maps the kernel shadow framebuffer. */
#define GFX_MAP_UADDR    0x60000000u

/* Upper bound on the length of a user-supplied string (e.g. a path) that the
 * kernel will scan while validating it.  Keeps a bad pointer from making the
 * validator walk forever. */
#define UAP_STR_MAX      1024u

#ifdef __is_kernel
/* PID of the process that currently owns the graphics surface (the WM), or -1.
 * Set by the first SYS_GFX_MAP; a second mapper is refused (prevents a second
 * WM from fighting over the framebuffer).  While a process owns the surface,
 * its stdout/stderr writes go to serial ONLY -- not the VBE text console --
 * so app diagnostics never flash on top of the composited desktop.  Cleared
 * when the owner exits (SYS_EXIT). */
int gfx_owner_pid = -1;

void gfx_release_owner(uint32_t pid)
{
    /* Release the surface so a later startx can claim it again, and leave
     * graphics mode so the kernel text console / cursor work again. */
    if (gfx_owner_pid >= 0 && (uint32_t)gfx_owner_pid == pid) {
        gfx_owner_pid = -1;
        vbe_set_graphics_mode(0);
    }
}
#endif

/* -- Kernel-only initialisation ----------------------------------------------
 * int80_stub and IDT[] only exist in the kernel build (boot.S / interrupts.c).
 * Guard them so that syscall.c compiles cleanly on the host for unit tests.  */
#ifdef __is_kernel

/* Assembly entry point defined in arch/i386/boot.S.
 * Saves registers, sets up kernel segments, and calls syscall_handler. */
extern void int80_stub(void);

/*
 * syscall_initialize -- register the int $0x80 gate in the IDT.
 *
 * IDT_TYPE_USER_TRAP_GATE = 0xEF = P=1 | DPL=3 | type=0xF (32-bit trap gate).
 *
 * A trap gate (type=0xF) does NOT clear IF on entry, so hardware interrupts
 * (IRQ0 PIT timer, IRQ1 keyboard, etc.) remain enabled while the syscall
 * handler runs.  This is essential for SYS_READ on stdin: keyboard_getchar()
 * spins until IRQ1 fires and fills the ring buffer; if IF were cleared by an
 * interrupt gate the spin would deadlock.
 *
 * DPL=3 allows ring-3 code to trigger the gate; hardware interrupts always
 * bypass the DPL check.
 *
 * Must be called after idt_initialize() has loaded the IDTR.
 */
void syscall_initialize(void)
{
    idt_set_gate(0x80, (uint32_t)(uintptr_t)int80_stub,
                 IDT_SELECTOR_KERNEL_CODE, IDT_TYPE_USER_TRAP_GATE);
}

/* -- User-pointer validation (copyin/copyout layer) --------------------------
 *
 * Ring-3 hands the kernel raw pointers in syscall registers.  Before the kernel
 * dereferences one it must confirm the whole range is backed by the calling
 * process's address space with the right permission; otherwise a hostile or
 * buggy program could fault the kernel (ring-0) or read/write kernel memory.
 *
 * These helpers consult the current process's VMA table via vma_range_ok().
 * When there is no process context (current_process == NULL on the ring-0 boot
 * / exec_setjmp path) there is no VMA table to consult, so the access is
 * permitted -- this preserves the kernel-internal call paths that predate this
 * layer.  There is no munmap in this kernel, so validate-then-use is free of
 * time-of-check/time-of-use races: a range that validates stays mapped.
 * ------------------------------------------------------------------------- */

/* -- Interrupt-disable critical section --------------------------------------
 * fork/clone publish a new PCB (process_create marks it PROC_READY) and only
 * then rebuild its kernel_esp with the real iret frame.  int $0x80 is a trap
 * gate, so IRQ0 stays enabled and the scheduler could preempt mid-build and run
 * the half-initialised thread.  These wrap that build in a cli/sti window.
 * irq_save preserves the prior IF so nesting is harmless.                    */
static inline uint32_t irq_save(void)
{
    uint32_t flags;
    asm volatile("pushf\n\tpop %0\n\tcli" : "=r"(flags) :: "memory");
    return flags;
}
static inline void irq_restore(uint32_t flags)
{
    asm volatile("push %0\n\tpopf" :: "r"(flags) : "memory", "cc");
}

/* Is [uaddr, uaddr+len) accessible with the requested permission?
 * Validates against the address-space owner's VMA table -- for a CLONE_VM
 * thread that is the group leader, whose table reflects later heap growth
 * (a thread's own copy is a stale snapshot from clone time). */
static int uap_ok(uint32_t uaddr, uint32_t len, int need_write)
{
    if (!current_process) return 1;
    process_t *owner = process_group_leader(current_process);
    return vma_range_ok(owner->vmas, PROC_VMA_MAX,
                        uaddr, len, need_write);
}

/* Is the NUL-terminated user string at uaddr fully readable (within UAP_STR_MAX
 * bytes)?  Validates each page before touching it, so it never dereferences an
 * unmapped address while searching for the terminator. */
static int uap_str_ok(uint32_t uaddr)
{
    if (!current_process) return 1;
    if (uaddr == 0) return 0;

    uint32_t scanned = 0;
    while (scanned < UAP_STR_MAX) {
        if (!uap_ok(uaddr, 1, 0))   /* routes through the group leader's VMAs */
            return 0;
        /* Scan within the validated page until NUL, page end, or the cap. */
        do {
            if (*(const char *)(uintptr_t)uaddr == '\0') return 1;
            uaddr++;
            scanned++;
        } while ((uaddr & 0xFFFu) != 0 && scanned < UAP_STR_MAX);
    }
    return 0;   /* no terminator within the cap -- treat as invalid */
}

/* "[kernel] pid N exited (code C)" to the serial log only (no snprintf in
 * libk).  tools/smoke_test.sh and `make wmtest` read exits from serial. */
static void serial_put_int(int v)
{
    char d[12];
    int  n = 0;
    unsigned u = (v < 0) ? (unsigned)-(long)v : (unsigned)v;
    if (v < 0) serial_putchar('-');
    do { d[n++] = (char)('0' + u % 10u); u /= 10u; } while (u);
    while (n) serial_putchar(d[--n]);
}

static void log_exit_to_serial(int pid, int code)
{
    static const char a[] = "\r\n[kernel] pid ", b[] = " exited (code ";
    serial_write(a, sizeof a - 1);
    serial_put_int(pid);
    serial_write(b, sizeof b - 1);
    serial_put_int(code);
    serial_write(")\r\n", 3);
}

/* Copy len bytes from a kernel buffer into a validated user range. 0 / -1. */
static int copyout(uint32_t udst, const void *ksrc, uint32_t len)
{
    if (!uap_ok(udst, len, 1)) return -1;
    memcpy((void *)(uintptr_t)udst, ksrc, len);
    return 0;
}

#endif /* __is_kernel */

/*
 * syscall_handler -- C-level dispatcher for int $0x80.
 *
 * Called from int80_stub with a pointer to the register save area built on
 * the kernel stack.  Dispatch is on regs->eax (the syscall number).
 * The return value must be written into regs->eax before returning;
 * int80_stub's popa delivers it to the caller's EAX register.
 */
/* Best-effort errno for a syscall that returned -1 (ROADMAP3 17.0.2).  The
 * handlers still return a bare -1; this classifies the failure by syscall so
 * user libc can expose a meaningful errno.  Refine per call site over time. */
#ifdef __is_kernel
/* user fd -> global open-file fd (-1 = closed, or console for fds 0..2).
 * With no process context (ring-0 boot) the fd is used as-is. */
static int ufd_global(int ufd)
{
    if (!current_process) return ufd;
    return process_fd_get(current_process, ufd);
}

/* Give the calling process a user fd for a freshly opened global fd g.
 * Returns the user fd, or -1 (and drops g) if the table is full. */
static int ufd_install(int g)
{
    if (g < 0) return -1;
    if (!current_process) return g;
    int u = process_fd_install(current_process, g);
    if (u < 0) vfs_close(g);
    return u;
}

static int errno_default(uint32_t sysno)
{
    switch (sysno) {
    case SYS_OPEN: case SYS_STAT: case SYS_REMOVE: case SYS_CHDIR:
    case SYS_RENAME: case SYS_EXEC: case SYS_EXEC_REDIR:
        return ENOENT;
    case SYS_READ: case SYS_READ_NB: case SYS_WRITE: case SYS_CLOSE:
    case SYS_LSEEK: case SYS_DUP2: case SYS_SEND: case SYS_RECV:
        return EBADF;
    case SYS_CREATE: case SYS_MKDIR:
        return EEXIST;
    case SYS_WAIT:
        return ECHILD;
    case SYS_KILL:
        return ESRCH;
    case SYS_FORK: case SYS_SBRK: case SYS_CLONE:
        return ENOMEM;
    default:
        return EINVAL;
    }
}
#endif

void syscall_handler(syscall_regs_t *regs)
{
    uint32_t ret = (uint32_t)-1; /* default: -1 = ENOSYS (no such syscall) */

    switch (regs->eax) {

    /* ------------------------------------------------------------------------
     * SYS_WRITE (1)
     *   EBX = fd    -- FD_STDOUT (1) or FD_STDERR (2) go to the VGA terminal.
     *                 FD_STDIN (0) or any other fd -> returns 0.
     *   ECX = buf   -- pointer to the bytes to write (user-space address).
     *   EDX = len   -- number of bytes.
     *   Returns: bytes written on success, 0 on unsupported fd / NULL buf.
     *
     * The buffer is validated with uap_ok() against the caller's VMAs before
     * it is touched (a NULL or unmapped buffer returns -1).
     * ------------------------------------------------------------------------ */
    case SYS_WRITE: {
        const char *buf = (const char *)(uintptr_t)regs->ecx;
        uint32_t    len = regs->edx;

#ifdef __is_kernel
        /* Reject a source buffer that is not entirely readable user memory. */
        if (buf != NULL && len > 0 &&
            !uap_ok((uint32_t)(uintptr_t)buf, len, 0)) {
            ret = (uint32_t)-1;
            break;
        }
#endif

        if ((regs->ebx == FD_STDOUT || regs->ebx == FD_STDERR) &&
            buf != NULL) {
#ifdef __is_kernel
            int wg = ufd_global((int)regs->ebx);
            if (current_process && wg >= 0) {
                ret = (uint32_t)vfs_write(wg, buf, len);
            } else if (current_process &&
                       (int)current_process->pid == gfx_owner_pid) {
                /* The graphics owner (WM) is compositing the shadow buffer that
                 * the VBE text console also draws into.  Send its diagnostics to
                 * serial ONLY so they don't flash on top of the desktop. */
                for (uint32_t i = 0; i < len; i++)
                    serial_putchar(buf[i]);
                ret = len;
            } else {
                terminal_write(buf, (size_t)len);
                for (uint32_t i = 0; i < len; i++)
                    serial_putchar(buf[i]);
                ret = len;
            }
#else
            terminal_write(buf, (size_t)len);
            ret = len;
#endif
#ifdef __is_kernel
        } else if ((int)regs->ebx >= VFS_FD_BASE && buf != NULL) {
            /* Forward file-descriptor writes to the VFS layer (§8.1). */
            int wg = ufd_global((int)regs->ebx);
            ret = wg >= 0 ? (uint32_t)vfs_write(wg, buf, len) : (uint32_t)-1;
#endif
        } else {
            ret = 0;
        }
        break;
    }

    /* ------------------------------------------------------------------------
     * SYS_GETPID (2)
     *   No arguments.
     *   Returns: the current process's PID.
     * ------------------------------------------------------------------------ */
    case SYS_GETPID:
#ifdef __is_kernel
        ret = current_process ? current_process->pid : 0;
#else
        ret = 0;
#endif
        break;

    /* ------------------------------------------------------------------------
     * SYS_EXIT (3)
     *   EBX = exit code.
     *   Does not return.
     *
     * Without a scheduler, "exit" means halting the CPU.  A future
     * implementation would mark the task as ZOMBIE/DEAD and call schedule()
     * to switch to the next runnable task.
     * ------------------------------------------------------------------------ */
    /* ------------------------------------------------------------------------
     * SYS_EXIT (3)
     *   EBX = exit code.
     *   Does not return.
     *
     * Marks the process ZOMBIE, wakes the parent if it is blocked in
     * wait(), and calls scheduler_yield() to hand off the CPU.  The
     * shell's exec_return_active path is kept for the longjmp-based
     * shell-exec flow (when the shell drives exec directly).
     * ------------------------------------------------------------------------ */
    case SYS_EXIT:
#ifdef __is_kernel
        /* Serial only: on the console this line landed in the middle of
         * whatever the user's terminal was showing after every command. */
        log_exit_to_serial(current_process ? (int)current_process->pid : -1,
                           (int)regs->ebx);
#else
        printf("\r\n[kernel] pid %d exited (code %d)\r\n", -1, (int)regs->ebx);
#endif
#ifdef __is_kernel
        if (exec_return_active &&
            (!current_process || current_process->thread_group == 0)) {
            /* Shell launched this program via exec_setjmp -- longjmp back.
             * CLONE_VM threads (thread_group != 0) must NOT longjmp: they
             * share the WM's address space and their exit must go through the
             * normal ZOMBIE path so the WM can pthread_join them.           */
            exec_longjmp(&exec_return_buf, 1);
            __builtin_unreachable();
        }
        if (current_process)
            process_exit((int)regs->ebx);   /* fds, gfx, zombie, wake parent */
        for (;;) asm volatile("hlt");
        __builtin_unreachable();
#else
        regs->eax = 0;
        return;
#endif

    /* ------------------------------------------------------------------------
     * SYS_OPEN (4)
     *   EBX = pointer to null-terminated path string (user-space address).
     *   Returns: file descriptor (>= VFS_FD_BASE) on success, -1 on failure.
     *
     * The path string is validated with uap_str_ok() (every byte up to the NUL
     * must lie in a readable VMA) before the VFS sees it.
     * ------------------------------------------------------------------------ */
    case SYS_OPEN: {
#ifdef __is_kernel
        const char *path = (const char *)(uintptr_t)regs->ebx;
        if (!uap_str_ok(regs->ebx)) { ret = (uint32_t)-1; break; }
        ret = (uint32_t)ufd_install(vfs_open(path));
#else
        ret = (uint32_t)-1;   /* filesystem not available in host build */
#endif
        break;
    }

    /* ------------------------------------------------------------------------
     * SYS_READ (5)
     *   EBX = fd -- FD_STDIN (0) reads from the keyboard ring buffer.
     *              fd >= VFS_FD_BASE reads from a VFS file.
     *   ECX = buf -- pointer to the receive buffer (user-space address).
     *   EDX = len -- maximum bytes to read.
     *   Returns: bytes read (0 = EOF), or -1 on error.
     *
     * FD_STDIN path: calls keyboard_getchar() in a loop for `len` bytes.
     * The ring-3 shell reads one character at a time (len=1), so each call
     * blocks until one key is pressed and returns exactly 1 byte.
     * ------------------------------------------------------------------------ */
    case SYS_READ: {
#ifdef __is_kernel
        char    *buf = (char *)(uintptr_t)regs->ecx;
        uint32_t len = regs->edx;
        if (!buf || len == 0) { ret = (uint32_t)-1; break; }
        /* Reject a destination buffer that is not writable user memory. */
        if (!uap_ok((uint32_t)(uintptr_t)buf, len, 1)) { ret = (uint32_t)-1; break; }
        if ((int)regs->ebx == FD_STDIN) {
            int rg = ufd_global(FD_STDIN);
            if (current_process && rg >= 0) {
                ret = (uint32_t)vfs_read(rg, buf, len);
            } else {
                /* Interruptible: Ctrl-C / kill readies a process blocked
                 * here, and it must return so signal_dispatch() runs. */
                uint32_t n = 0;
                char     c;
                while (n < len && keyboard_getchar_intr(&c) == 0)
                    buf[n++] = c;
                ret = n ? n : (uint32_t)-1;
            }
        } else {
            int rg = ufd_global((int)regs->ebx);
            ret = rg >= 0 ? (uint32_t)vfs_read(rg, buf, len) : (uint32_t)-1;
        }
#else
        ret = (uint32_t)-1;
#endif
        break;
    }

    /* ------------------------------------------------------------------------
     * SYS_READ_NB (35) -- non-blocking read.
     *   EBX = fd, ECX = buf, EDX = len.
     *   Returns: bytes read (0 if nothing was ready), or -1 on error.
     *
     * Never blocks: used by the single-threaded WM event loop, which must not
     * stall waiting on the keyboard or a shell pipe.  FD_STDIN reads only
     * already-buffered keystrokes; other fds read only what vfs_readable()
     * reports as available.
     * ------------------------------------------------------------------------ */
    case SYS_READ_NB: {
#ifdef __is_kernel
        char    *buf = (char *)(uintptr_t)regs->ecx;
        uint32_t len = regs->edx;
        if (!buf || len == 0) { ret = (uint32_t)-1; break; }
        if (!uap_ok((uint32_t)(uintptr_t)buf, len, 1)) { ret = (uint32_t)-1; break; }

        if ((int)regs->ebx == FD_STDIN && ufd_global(FD_STDIN) < 0) {
            /* Raw keyboard: drain only what is already buffered. */
            uint32_t n = 0;
            while (n < len && keyboard_available())
                buf[n++] = keyboard_getchar();
            ret = n;
        } else {
            int fd = ufd_global((int)regs->ebx);
            if (fd < 0) { ret = (uint32_t)-1; break; }
            int avail = vfs_readable(fd);
            if (avail <= 0) { ret = 0; break; }   /* nothing ready */
            if (len > (uint32_t)avail) len = (uint32_t)avail;
            ret = (uint32_t)vfs_read(fd, buf, len);
        }
#else
        ret = (uint32_t)-1;
#endif
        break;
    }

    /* ------------------------------------------------------------------------
     * SYS_CLOSE (6)
     *   EBX = fd.
     *   Returns: 0 on success, -1 on error.
     * ------------------------------------------------------------------------ */
    case SYS_CLOSE: {
#ifdef __is_kernel
        int ufd = (int)regs->ebx;
        int g   = ufd_global(ufd);
        if (g < 0) { ret = (uint32_t)-1; break; }
        if (current_process) current_process->fdmap[ufd] = -1;
        ret = (uint32_t)vfs_close(g);
#else
        ret = (uint32_t)-1;
#endif
        break;
    }

    /* ------------------------------------------------------------------------
     * SYS_WAIT (7)
     *   EBX = child PID to wait for.
     *   ECX = pointer to int where exit code is written (may be 0/NULL).
     *   Returns: 0 on success, -1 if the child PID is unknown.
     *
     * Blocks the caller (sets state PROC_BLOCKED) and yields the CPU.
     * The SYS_EXIT handler wakes us when the child becomes ZOMBIE.
     * We then read the exit code and reap the child (set it PROC_UNUSED).
     * ------------------------------------------------------------------------ */
    case SYS_WAIT: {
#ifdef __is_kernel
        uint32_t   child_pid    = regs->ebx;
        int       *exit_code_p  = (int *)(uintptr_t)regs->ecx;
        int        nohang       = (regs->edx & WAIT_NOHANG) != 0;

        /* Reject an exit-code pointer that is not writable user memory. */
        if (exit_code_p && !uap_ok(regs->ecx, sizeof(int), 1)) {
            ret = (uint32_t)-1;
            break;
        }

        /* Only a parent (or its thread group) may reap a child -- otherwise a
         * stray wait() could steal another process's exit status. */
        process_t *_child = process_find(child_pid);
        if (!_child || !current_process ||
            !process_is_waitable_by(_child, current_process)) {
            ret = (uint32_t)-1;
            break;
        }

        if (nohang && _child->state != PROC_ZOMBIE) { ret = 1; break; }

        /*
         * Block until the child becomes a zombie.  Re-resolve the child by PID
         * on every wake instead of trusting the cached pointer: another path
         * could reap the slot (or recycle the PID) while we are blocked, which
         * would otherwise leave us spinning on a stale or reused PCB.  If the
         * child disappears without us reaping it, treat the wait as failed.
         */
        /* Re-block on EVERY iteration, before looking at the child.  The
         * parent is woken by ANY child's exit; it used to set BLOCKED only
         * once, so after a sibling's exit woke it, it went back to sleep
         * still RUNNING and the awaited child's exit -- which only wakes a
         * BLOCKED parent -- was lost: wait() hung forever.  Setting BLOCKED
         * before the check also covers an exit landing between the check
         * and the yield (that exit makes us READY again). */
        for (;;) {
            current_process->state = PROC_BLOCKED;
            _child = process_find(child_pid);
            if (!_child) { ret = (uint32_t)-1; break; }
            if (_child->state == PROC_ZOMBIE) break;
            /* A signal for the waiter itself (kill, or Ctrl-C reaching a
             * process that is waiting on its own child): give up so the
             * syscall returns and signal_dispatch() can act. */
            if (signal_pending(current_process)) { _child = NULL; ret = (uint32_t)-1; break; }
            scheduler_yield();
        }
        current_process->state = PROC_RUNNING;
        if (!_child) break;

        if (exit_code_p) *exit_code_p = _child->exit_code;
        process_reap(_child);   /* frees the slot AND its address space */
        ret = 0;
#else
        ret = (uint32_t)-1;
#endif
        break;
    }

    /* ------------------------------------------------------------------------
     * SYS_EXEC (8)
     *   EBX = pointer to null-terminated path string.
     *   Returns: child PID on success, -1 on failure.
     *
     * Creates a new address space, loads the ELF into it, and adds a new
     * PROC_READY entry to the process table.  The child runs when the
     * scheduler picks it.  The caller can use SYS_WAIT to synchronise.
     * ------------------------------------------------------------------------ */
    case SYS_EXEC:
    case SYS_EXEC_REDIR: {
#ifdef __is_kernel
        const char *path = (const char *)(uintptr_t)regs->ebx;
        if (!uap_str_ok(regs->ebx)) { ret = (uint32_t)-1; break; }

        /* SYS_EXEC_REDIR: caller passes explicit stdin/stdout fds for the child
         * (ECX=in_fd, EDX=out_fd) instead of inheriting the caller's overrides.
         * This lets the WM spawn a shell wired to pipes WITHOUT redirecting its
         * own stdin/stdout (the single-threaded loop keeps reading the real
         * keyboard).  -1 means "inherit / none". */
        int redir = (regs->eax == SYS_EXEC_REDIR);
        int in_u   = redir ? (int)regs->ecx : -1;   /* caller's user fds */
        int out_u  = redir ? (int)regs->edx : -1;
        int in_fd  = -1, out_fd = -1;               /* global fds        */
        if (redir) {
            in_fd  = in_u  >= 0 ? ufd_global(in_u)  : -1;
            out_fd = out_u >= 0 ? ufd_global(out_u) : -1;
            if ((in_u >= 0 && in_fd < 0) || (out_u >= 0 && out_fd < 0)) {
                ret = (uint32_t)-1; break;          /* not open in the caller */
            }
        }

        /* 1. Allocate a new page directory (kernel half shared). */
        uint32_t *child_pd = paging_create_address_space();
        if (!child_pd) { ret = (uint32_t)-1; break; }

        /* 2. Load the ELF into the child's address space.
         *    Use a local VMA array so the process slot is not created until
         *    the load succeeds -- avoids scheduling a process with entry=0. */
        vma_t child_vmas[PROC_VMA_MAX];
        vma_init(child_vmas, PROC_VMA_MAX);

        /* The path may carry arguments ("prog a b"): split it into argv. */
        char  cmdline[160];
        char *argv_[ELF_MAX_ARGS + 1];
        int   argc_ = 0;
        {
            size_t n = 0;
            while (n < sizeof cmdline - 1 && path[n]) { cmdline[n] = path[n]; n++; }
            cmdline[n] = '\0';
            char *q = cmdline;
            while (*q && argc_ < ELF_MAX_ARGS) {
                while (*q == ' ') q++;
                if (!*q) break;
                argv_[argc_++] = q;
                while (*q && *q != ' ') q++;
                if (*q) *q++ = '\0';
            }
            if (argc_ == 0) { paging_destroy_address_space(child_pd); ret = (uint32_t)-1; break; }
            argv_[argc_] = NULL;
        }
        path = argv_[0];
        uint32_t _sp = USER_INITIAL_ESP;
        uint32_t _entry = elf_load_into_args(path, child_pd, child_vmas,
                                             argc_, argv_, &_sp);
        if (!_entry) {
            /* elf_load_into may have mapped some segments before failing. */
            paging_destroy_address_space(child_pd);
            ret = (uint32_t)-1;
            break;
        }

        /* 3. Create the PCB and mark it READY for the scheduler. */
        process_t *_child = process_create(path, _entry,
                                           (uint32_t)(uintptr_t)child_pd);
        if (!_child) {
            paging_destroy_address_space(child_pd);
            ret = (uint32_t)-1;
            break;
        }

        _child->user_esp = _sp;

        /* 4. Copy the VMAs populated by elf_load_into into the PCB. */
        for (int _v = 0; _v < PROC_VMA_MAX; _v++)
            _child->vmas[_v] = child_vmas[_v];

        /* 5. Wire up the child's stdin/stdout. */
        if (redir) {
            /* exec_redir MOVES the named fds from the caller to the child
             * (callers rely on not closing them afterwards): the child gets
             * its own reference as fd 0 / 1 / 2, then the caller's are
             * dropped. */
            if (in_fd >= 0)  { vfs_ref(in_fd);  _child->fdmap[0] = in_fd; }
            if (out_fd >= 0) {
                vfs_ref(out_fd); _child->fdmap[1] = out_fd;
                vfs_ref(out_fd); _child->fdmap[2] = out_fd;
            }
            if (current_process) {
                if (in_u >= 0)  { current_process->fdmap[in_u] = -1; vfs_close(in_fd); }
                if (out_u >= 0 && out_u != in_u) {
                    current_process->fdmap[out_u] = -1; vfs_close(out_fd);
                }
            }
        } else if (current_process) {
            /* Plain exec inherits the spawner's std fds (0..2) by reference;
             * the vfs refcount keeps a pipe the ancestor still uses open. */
            process_fd_inherit(_child, current_process, 3);
        }
        if (current_process) process_cwd_inherit(_child, current_process);

        ret = _child->pid;
#else
        ret = (uint32_t)-1;
#endif
        break;
    }

    /* ------------------------------------------------------------------------
     * SYS_FORK (9)
     *   No arguments.
     *   Returns: child PID in parent, 0 in child, -1 on failure.
     *
     * Steps (see ROADMAP2.md section 6.2):
     *   1. Allocate child page directory (kernel half shared).
     *   2. Copy all user pages: paging_fork_address_space().
     *   3. Allocate child PCB via process_create().
     *   4. Copy parent's syscall iret frame into child's kernel stack.
     *   5. Patch child EAX = 0 (fork returns 0 in child).
     *   6. Install the context_switch frame pointing to fork_child_return.
     *   7. Return child PID to parent (regs->eax set at end of handler).
     *
     * The child is placed in PROC_READY and will be scheduled by IRQ0.
     * When first scheduled, context_switch rets to fork_child_return (boot.S),
     * which restores the full register set and irets to the user's return EIP
     * with EAX == 0.
     * ------------------------------------------------------------------------ */
    case SYS_FORK: {
#ifdef __is_kernel
        if (!current_process) { ret = (uint32_t)-1; break; }

        /* 1. Allocate child page directory. */
        uint32_t *fork_pd = paging_create_address_space();
        if (!fork_pd) { ret = (uint32_t)-1; break; }

        /* 2. CoW-fork: share user pages, mark writable ones read-only+COW. */
        uint32_t *parent_pd = (uint32_t *)(uintptr_t)current_process->cr3;
        if (paging_fork_address_space(parent_pd, fork_pd) != 0) {
            pmm_free_page(fork_pd);
            ret = (uint32_t)-1;
            break;
        }

        /* paging_fork_address_space modified the parent's PTEs (cleared
         * PAGE_WRITABLE on writable pages).  Reload CR3 to flush stale
         * TLB entries so the parent will take CoW faults on next write. */
        paging_switch(current_process->cr3);

        /* 3. Allocate PCB.  entry=0 because kernel_esp is set manually.
         * Disable interrupts across PCB publish + frame build so the scheduler
         * cannot run this child before its kernel_esp is valid. */
        uint32_t fork_irq = irq_save();
        process_t *fork_child = process_create(
            current_process->name, 0, (uint32_t)(uintptr_t)fork_pd);
        if (!fork_child) {
            irq_restore(fork_irq);
            pmm_free_page(fork_pd);
            ret = (uint32_t)-1;
            break;
        }
        fork_child->parent_pid = current_process->pid;
        fork_child->heap_end   = current_process->heap_end;
        process_fd_inherit(fork_child, current_process, PROC_MAX_FDS);
        process_cwd_inherit(fork_child, current_process);

        /* 3.5. Copy VMAs: child inherits parent's address-space layout.
         * VMA flags retain VMA_W even though PTEs are now read-only --
         * the VMA records logical permission; PTEs enforce it until CoW. */
        for (int _v = 0; _v < PROC_VMA_MAX; _v++)
            fork_child->vmas[_v] = current_process->vmas[_v];

        /* 4. Copy the 64-byte int80_stub frame from parent's kernel stack.
         *
         * regs points to the ds slot at (kstack_top - 64).  The frame
         * extends 64 bytes upward to kstack_top (including useresp/ss beyond
         * the struct).
         *
         * We copy to the corresponding position in the child's kernel stack
         * so the iret frame is at the same offset from the top.
         */
        uint8_t *child_ktop =
            fork_child->kernel_stack + sizeof(fork_child->kernel_stack);

        memcpy(child_ktop - 64, (const uint8_t *)regs, 64);

        /* 5. Patch child EAX = 0.  EAX is at offset 32 from the ds slot
         *    (i.e. 8 uint32_ts from the struct start: ds,edi,esi,ebp,esp,ebx,
         *     edx,ecx = 8 × 4 = 32 bytes before eax).                      */
        *((uint32_t *)(child_ktop - 64 + 32)) = 0u;

        /* 6. Build the context_switch frame just below the iret frame:
         * context_switch pops eflags, edi, esi, ebx, ebp, then rets to
         * fork_child_return (see ctx_frame_build in process.h). */
        extern void fork_child_return(void);
        uint32_t *fork_sp = ctx_frame_build((uint32_t *)(child_ktop - 64),
                                            (uint32_t)(uintptr_t)fork_child_return);
        fork_child->kernel_esp = (uint32_t)(uintptr_t)fork_sp;
        irq_restore(fork_irq);

        ret = fork_child->pid;
#else
        ret = (uint32_t)-1;
#endif
        break;
    }

    /* ------------------------------------------------------------------------
     * SYS_SBRK (10)
     *   EBX = increment (bytes, signed).  Negative increments shrink the heap.
     *   Returns: old program break (void*) on success, -1 on OOM.
     *
     * sbrk(0) is a no-op that returns the current break (standard Unix idiom
     * for querying the break without changing it).
     *
     * The heap starts at USER_HEAP_START (0x800000) the first time sbrk is
     * called for a process whose heap_end == 0.
     *
     * If current_process is NULL (ring-3 code called from exec_setjmp path),
     * a static anonymous break is used so the shell's `sbrk` command works
     * without a scheduler-managed process context.
     * ------------------------------------------------------------------------ */
    case SYS_SBRK: {
#ifdef __is_kernel
        int32_t  sbrk_inc = (int32_t)regs->ebx;

        /*
         * Resolve the break pointer.  CLONE_VM threads share one address space
         * and one user-space malloc free-list, so they must also share ONE
         * program break -- the thread-group leader's heap_end.  (Each PCB has
         * its own heap_end field; using a thread's private copy would hand out
         * overlapping heap regions to sibling threads and corrupt the shared
         * free-list -- the classic "hang on the second app" failure.)  The same
         * leader owns the heap VMA, so heap growth is recorded in one place.
         */
        static uint32_t anon_break = 0;   /* fallback when no PCB */
        process_t *heap_owner = current_process
                              ? process_group_leader(current_process) : NULL;
        uint32_t *break_ptr =
            heap_owner ? &heap_owner->heap_end : &anon_break;

        /* Serialise against sibling threads mutating the same shared break. */
        uint32_t sbrk_irq = irq_save();

        if (*break_ptr == 0)
            *break_ptr = USER_HEAP_START;

        uint32_t old_brk = *break_ptr;
        if (sbrk_inc == 0) { irq_restore(sbrk_irq); ret = old_brk; break; }

        /*
         * Compute the new break with bounds checking.  Doing the arithmetic in
         * signed 64-bit space catches both a negative increment that would
         * underflow the heap below USER_HEAP_START and a positive one that would
         * overflow past USER_HEAP_MAX -- either of which would otherwise wrap a
         * uint32_t and corrupt the heap VMA (whose end could end up < start).
         */
        int64_t  new_brk64 = (int64_t)old_brk + (int64_t)sbrk_inc;
        if (new_brk64 < (int64_t)USER_HEAP_START ||
            new_brk64 > (int64_t)USER_HEAP_MAX) {
            irq_restore(sbrk_irq);
            ret = (uint32_t)-1;
            break;
        }
        uint32_t new_brk = (uint32_t)new_brk64;

        if (heap_owner) {
            /*
             * Demand-paged heap (section 9.2):
             *
             * Instead of allocating physical pages immediately, we just extend
             * (or create) the heap VMA.  Physical pages are allocated by the
             * page-fault handler the first time the program writes to each page.
             *
             * vma_extend finds the existing heap VMA by its start address
             * (USER_HEAP_START) and updates its end.  On the very first sbrk
             * call the VMA does not exist yet, so vma_add creates it.
             */
            if (vma_extend(heap_owner->vmas, PROC_VMA_MAX,
                           USER_HEAP_START, new_brk) != 0) {
                if (vma_add(heap_owner->vmas, PROC_VMA_MAX,
                            USER_HEAP_START, new_brk,
                            VMA_R | VMA_W | VMA_ANON) != 0) {
                    irq_restore(sbrk_irq);
                    ret = (uint32_t)-1;
                    break;
                }
            }
            *break_ptr = new_brk;
            irq_restore(sbrk_irq);
            ret = old_brk;
        } else {
            /*
             * No process context (ring-0 exec_setjmp path) -- fall back to
             * eager allocation since there is no VMA table to populate.
             */
            uint32_t active_cr3;
            asm volatile("mov %%cr3, %%eax" : "=a"(active_cr3));
            uint32_t *active_pd = (uint32_t *)(uintptr_t)active_cr3;

            uint32_t page_addr = old_brk & ~(PAGE_SIZE - 1u);
            int sbrk_ok = 1;
            while (page_addr < new_brk && sbrk_ok) {
                /* Data page above the identity map; the user writes it via the
                 * active VA mapping, so we never touch phys directly here. */
                void *phys = pmm_alloc_data_page();
                if (!phys) { sbrk_ok = 0; break; }
                if (paging_map_page_alloc_into(active_pd, page_addr,
                        (uint32_t)(uintptr_t)phys,
                        PAGE_PRESENT | PAGE_WRITABLE | PAGE_USER) != 0) {
                    pmm_free_page(phys);
                    sbrk_ok = 0;
                    break;
                }
                page_addr += PAGE_SIZE;
            }
            if (sbrk_ok) { *break_ptr = new_brk; ret = old_brk; }
            else            ret = (uint32_t)-1;
            irq_restore(sbrk_irq);
        }
#else
        ret = (uint32_t)-1;
#endif
        break;
    }

    /* ------------------------------------------------------------------------
     * SYS_SIGRETURN (11)
     *   No arguments.
     *   Called by the signal handler trampoline stub after the user handler
     *   returns.  Restores the original register context that was saved before
     *   the signal was delivered.
     *
     *   TODO: actual signal stack frame restore.  For now this is a no-op
     *   stub that satisfies the syscall table without crashing.
     * ------------------------------------------------------------------------ */
    case SYS_SIGRETURN:
        ret = 0;
        break;

    /* ------------------------------------------------------------------------
     * SYS_READDIR (12)
     *   EBX = index -- zero-based directory entry index.
     *   ECX = pointer to a user-space struct compatible with vfs_dirent_t:
     *         { char name[VFS_NAME_MAX+1]; uint32_t size; uint8_t type; }
     *   Returns: 0 on success, -1 at end-of-directory or error.
     *
     * Enables ring-3 programs to enumerate the root directory without access
     * to kernel VFS internals.  Used by the ring-3 shell's `ls` command.
     * ------------------------------------------------------------------------ */
    case SYS_READDIR: {
#ifdef __is_kernel
        if (regs->ecx == 0) { ret = (uint32_t)-1; break; }
        vfs_dirent_t kent;
        int rdr = vfs_readdir(regs->ebx, &kent);
        if (rdr == 0 && copyout(regs->ecx, &kent, sizeof kent) != 0)
            rdr = -1;
        ret = (uint32_t)rdr;
#else
        ret = (uint32_t)-1;
#endif
        break;
    }

    /* ------------------------------------------------------------------------
     * SYS_CREATE (13)
     *   EBX = pointer to null-terminated path string (user-space address).
     *   Returns: 0 on success, -1 on failure.
     *
     * Creates a new empty file in the root directory.
     * ------------------------------------------------------------------------ */
    case SYS_CREATE: {
#ifdef __is_kernel
        const char *path = (const char *)(uintptr_t)regs->ebx;
        if (!uap_str_ok(regs->ebx)) { ret = (uint32_t)-1; break; }
        ret = (uint32_t)vfs_create(path);
#else
        ret = (uint32_t)-1;
#endif
        break;
    }

    /* ------------------------------------------------------------------------
     * SYS_REMOVE (14)
     *   EBX = pointer to null-terminated path string.
     *   Returns: 0 on success, -1 on failure.
     * ------------------------------------------------------------------------ */
    case SYS_REMOVE: {
#ifdef __is_kernel
        const char *path = (const char *)(uintptr_t)regs->ebx;
        if (!uap_str_ok(regs->ebx)) { ret = (uint32_t)-1; break; }
        ret = (uint32_t)vfs_remove(path);
#else
        ret = (uint32_t)-1;
#endif
        break;
    }

    /* ------------------------------------------------------------------------
     * SYS_GETTICKS (15)
     *   No arguments.
     *   Returns: current PIT tick count as uint32_t.
     * ------------------------------------------------------------------------ */
    case SYS_GETTICKS:
#ifdef __is_kernel
        ret = pit_get_ticks();
#else
        ret = 0;
#endif
        break;

    /* ------------------------------------------------------------------------
     * SYS_GETHZ (16)
     *   No arguments.
     *   Returns: PIT frequency in Hz as uint32_t.
     * ------------------------------------------------------------------------ */
    case SYS_GETHZ:
#ifdef __is_kernel
        ret = pit_get_hz();
#else
        ret = 0;
#endif
        break;

    /* ------------------------------------------------------------------------
     * SYS_PIPE (17)
     *   EBX = pointer to int[2] array in user space.
     *         fds[0] = read end, fds[1] = write end.
     *   Returns: 0 on success, -1 on failure (pool full or fd table full).
     *
     * Creates an anonymous in-memory channel between two file descriptors.
     * The write end is written to with SYS_WRITE; the read end is read with
     * SYS_READ.  Data flows through a PIPE_BUF_SIZE kernel ring buffer.
     * ------------------------------------------------------------------------ */
    case SYS_PIPE: {
#ifdef __is_kernel
        int *fds = (int *)(uintptr_t)regs->ebx;
        if (!fds || !uap_ok(regs->ebx, sizeof(int) * 2, 1)) {
            ret = (uint32_t)-1;
            break;
        }
        int g[2];
        if (vfs_pipe(g) != 0) { ret = (uint32_t)-1; break; }
        int u0 = ufd_install(g[0]);
        if (u0 < 0) { vfs_close(g[1]); ret = (uint32_t)-1; break; }
        int u1 = ufd_install(g[1]);
        if (u1 < 0) {
            if (current_process) current_process->fdmap[u0] = -1;
            vfs_close(g[0]);
            ret = (uint32_t)-1; break;
        }
        fds[0] = u0; fds[1] = u1;
        ret = 0;
#else
        ret = (uint32_t)-1;
#endif
        break;
    }

    /* ------------------------------------------------------------------------
     * SYS_PCI_READ -- read a 32-bit DWORD from PCI configuration space.
     * EBX = bus (uint8_t)
     * ECX = (slot << 8) | func
     * EDX = byte offset (DWORD-aligned; low 2 bits ignored)
     * Returns: 32-bit config dword, or 0xFFFFFFFF on host builds.
     * ------------------------------------------------------------------------ */
    case SYS_PCI_READ: {
        uint8_t bus  = (uint8_t)(regs->ebx & 0xFF);
        uint8_t slot = (uint8_t)((regs->ecx >> 8) & 0x1F);
        uint8_t func = (uint8_t)(regs->ecx & 0x07);
        uint8_t off  = (uint8_t)(regs->edx & 0xFC);
#ifdef __is_kernel
        ret = pci_read(bus, slot, func, off);
#else
        (void)bus; (void)slot; (void)func; (void)off;
        ret = (uint32_t)-1;
#endif
        break;
    }

    /* ------------------------------------------------------------------------
     * SYS_NET_SEND (19) -- transmit one raw Ethernet frame via the RTL8139.
     *   EBX = pointer to frame bytes in user space (destination MAC first).
     *   ECX = frame byte count (must be ≤ RTL8139_TX_BUF_SIZE = 1792).
     *   Returns: 0 on success, -1 on error (NIC absent, frame too long, etc.).
     *
     * The kernel copies the frame into a kernel DMA buffer before passing it
     * to the card, so the user buffer only needs to be readable during the
     * syscall -- it need not be page-aligned or physically contiguous.
     * ------------------------------------------------------------------------ */
    case SYS_NET_SEND: {
#ifdef __is_kernel
        const void *buf = (const void *)(uintptr_t)regs->ebx;
        uint16_t    len = (uint16_t)(regs->ecx & 0xFFFFu);
        if (!buf || len == 0 || !uap_ok(regs->ebx, len, 0)) {
            ret = (uint32_t)-1;
            break;
        }
        ret = (uint32_t)rtl8139_send(buf, len);
#else
        ret = (uint32_t)-1;
#endif
        break;
    }

    /* ------------------------------------------------------------------------
     * SYS_NET_RECV (20) -- poll for a received Ethernet frame.
     *   EBX = pointer to receive buffer in user space.
     *   ECX = maximum bytes to copy (should be ≥ RTL8139_MAX_ETH_FRAME).
     *   Returns: frame byte count on success, 0 if ring buffer empty,
     *            -1 on hardware error or bad packet.
     *
     * This is a non-blocking poll: it returns 0 immediately if no frame is
     * waiting in the ring buffer.  The caller should loop with a delay or
     * use it in a spin loop for a bounded number of iterations.
     * ------------------------------------------------------------------------ */
    case SYS_NET_RECV: {
#ifdef __is_kernel
        void    *buf    = (void *)(uintptr_t)regs->ebx;
        uint16_t maxlen = (uint16_t)(regs->ecx & 0xFFFFu);
        if (!buf || maxlen == 0 || !uap_ok(regs->ebx, maxlen, 1)) {
            ret = (uint32_t)-1;
            break;
        }
        ret = (uint32_t)rtl8139_recv(buf, maxlen);
#else
        ret = (uint32_t)-1;
#endif
        break;
    }

    /* ------------------------------------------------------------------------
     * SYS_NET_STATUS (21) -- query NIC readiness and MAC address.
     *   EBX = pointer to a 6-byte buffer to receive the MAC address,
     *         or 0/NULL to skip the MAC copy (status-only query).
     *   Returns: 1 if the RTL8139 is initialised and ready, 0 if not present.
     *
     * Allows ring-3 code to check whether the kernel successfully initialised
     * the NIC at boot and to read the hardware MAC address without needing
     * direct I/O port access.
     * ------------------------------------------------------------------------ */
    case SYS_NET_STATUS: {
#ifdef __is_kernel
        uint8_t *mac_out = (uint8_t *)(uintptr_t)regs->ebx;
        if (mac_out && !uap_ok(regs->ebx, 6, 1)) { ret = (uint32_t)-1; break; }
        if (rtl8139_is_ready()) {
            if (mac_out)
                rtl8139_get_mac(mac_out);
            ret = 1;
        } else {
            ret = 0;
        }
#else
        ret = 0;
#endif
        break;
    }

    /* ------------------------------------------------------------------------
     * SYS_NET_PING (22) -- send an ICMP echo request and wait for a reply.
     *   EBX = destination IPv4 address (host byte order).
     *   Returns: 1 if an echo reply was received, 0 on timeout, -1 on error.
     * ------------------------------------------------------------------------ */
    case SYS_NET_PING: {
#ifdef __is_kernel
        ret = (uint32_t)net_ping(regs->ebx);
#else
        ret = 0;
#endif
        break;
    }

    /* ------------------------------------------------------------------------
     * SYS_NET_DHCP (23) -- run DHCP discovery to obtain an IPv4 address.
     *   No arguments.
     *   Returns: 0 on success (IP configured), -1 on timeout or NIC absent.
     * ------------------------------------------------------------------------ */
    case SYS_NET_DHCP: {
#ifdef __is_kernel
        ret = (uint32_t)net_dhcp();
#else
        ret = (uint32_t)-1;
#endif
        break;
    }

    /* ------------------------------------------------------------------------
     * SYS_NET_GETIP (24) -- read the currently configured IPv4 address.
     *   No arguments.
     *   Returns: host-byte-order IPv4 address, or 0 if not yet configured.
     * ------------------------------------------------------------------------ */
    case SYS_NET_GETIP: {
#ifdef __is_kernel
        uint32_t _ip = 0;
        net_get_ip(&_ip);
        ret = _ip;
#else
        ret = 0;
#endif
        break;
    }

    /* ------------------------------------------------------------------------
     * SYS_VBE_INFO (25) -- query VBE framebuffer parameters.
     *   EBX = pointer to uint32_t[3] in user space.
     *         out[0] = framebuffer width  (pixels)
     *         out[1] = framebuffer height (pixels)
     *         out[2] = bits per pixel
     *   Returns: 1 if VBE is active, 0 if not (text mode only).
     *
     * Lets ring-3 programs know the display dimensions and colour depth.
     * ------------------------------------------------------------------------ */
    case SYS_VBE_INFO: {
#ifdef __is_kernel
        uint32_t *out = (uint32_t *)(uintptr_t)regs->ebx;
        if (out && !uap_ok(regs->ebx, sizeof(uint32_t) * 3, 1)) {
            ret = (uint32_t)-1;
            break;
        }
        if (vbe_active() && out) {
            const vbe_info_t *info = vbe_get_info();
            out[0] = info->width;
            out[1] = info->height;
            out[2] = info->bpp;
            ret = 1;
        } else {
            ret = 0;
        }
#else
        ret = 0;
#endif
        break;
    }

    /* ------------------------------------------------------------------------
     * SYS_STAT (26) -- query file or directory metadata.
     *   EBX = pointer to null-terminated path string.
     *   ECX = pointer to vfs_stat_t in user space
     *         { uint32_t size; uint8_t type; }
     *   Returns: 0 on success, -1 if not found or no driver support.
     * ------------------------------------------------------------------------ */
    case SYS_STAT: {
#ifdef __is_kernel
        const char *path = (const char *)(uintptr_t)regs->ebx;
        if (!uap_str_ok(regs->ebx) || regs->ecx == 0) { ret = (uint32_t)-1; break; }
        vfs_stat_t kst;
        int sr = vfs_stat(path, &kst);
        if (sr == 0 && copyout(regs->ecx, &kst, sizeof kst) != 0)
            sr = -1;
        ret = (uint32_t)sr;
#else
        ret = (uint32_t)-1;
#endif
        break;
    }

    /* ------------------------------------------------------------------------
     * SYS_MKDIR (27) -- create a new directory.
     *   EBX = pointer to null-terminated path string.
     *   Returns: 0 on success, -1 on failure.
     * ------------------------------------------------------------------------ */
    case SYS_MKDIR: {
#ifdef __is_kernel
        const char *path = (const char *)(uintptr_t)regs->ebx;
        if (!uap_str_ok(regs->ebx)) { ret = (uint32_t)-1; break; }
        ret = (uint32_t)vfs_mkdir(path);
#else
        ret = (uint32_t)-1;
#endif
        break;
    }

    /* ------------------------------------------------------------------------
     * SYS_CHDIR (28) -- change the working directory.
     *   EBX = pointer to null-terminated path string.
     *   Returns: 0 on success, -1 on failure (not a directory, not found).
     * ------------------------------------------------------------------------ */
    case SYS_CHDIR: {
#ifdef __is_kernel
        const char *path = (const char *)(uintptr_t)regs->ebx;
        if (!uap_str_ok(regs->ebx)) { ret = (uint32_t)-1; break; }
        ret = (uint32_t)vfs_chdir(path);
#else
        ret = (uint32_t)-1;
#endif
        break;
    }

    /* ------------------------------------------------------------------------
     * SYS_GETCWD (29) -- get the current working directory.
     *   EBX = pointer to output buffer in user space.
     *   ECX = buffer length.
     *   Returns: 0 on success, -1 on failure.
     * ------------------------------------------------------------------------ */
    case SYS_GETCWD: {
#ifdef __is_kernel
        char    *buf = (char *)(uintptr_t)regs->ebx;
        uint32_t len = regs->ecx;
        if (!buf || len == 0 || !uap_ok(regs->ebx, len, 1)) {
            ret = (uint32_t)-1;
            break;
        }
        ret = (uint32_t)vfs_getcwd(buf, len);
#else
        ret = (uint32_t)-1;
#endif
        break;
    }

    /* ------------------------------------------------------------------------
     * SYS_LSEEK (30) -- reposition the file offset.
     *   EBX = fd.
     *   ECX = offset (treated as signed int32_t).
     *   EDX = whence: 0=SEEK_SET, 1=SEEK_CUR, 2=SEEK_END.
     *   Returns: new absolute offset on success, -1 on error.
     * ------------------------------------------------------------------------ */
    case SYS_LSEEK: {
#ifdef __is_kernel
        int lg = ufd_global((int)regs->ebx);
        ret = lg >= 0 ? (uint32_t)vfs_lseek(lg, (int32_t)regs->ecx,
                                            (int)regs->edx)
                      : (uint32_t)-1;
#else
        ret = (uint32_t)-1;
#endif
        break;
    }

    /* ------------------------------------------------------------------------
     * SYS_RENAME (31) -- rename a file or directory.
     *   EBX = pointer to old path (null-terminated).
     *   ECX = pointer to new path (null-terminated).
     *   Returns: 0 on success, -1 on failure.
     * ------------------------------------------------------------------------ */
    case SYS_RENAME: {
#ifdef __is_kernel
        const char *oldpath = (const char *)(uintptr_t)regs->ebx;
        const char *newpath = (const char *)(uintptr_t)regs->ecx;
        if (!uap_str_ok(regs->ebx) || !uap_str_ok(regs->ecx)) {
            ret = (uint32_t)-1;
            break;
        }
        ret = (uint32_t)vfs_rename(oldpath, newpath);
#else
        ret = (uint32_t)-1;
#endif
        break;
    }

    /* ------------------------------------------------------------------------
     * SYS_CLONE (32) -- create a kernel thread sharing the caller's address space.
     *   EBX = fn    -- user-space function pointer where the thread will start.
     *   ECX = stack -- user-space stack pointer (caller must allocate and set up).
     *   EDX = flags -- CLONE_VM | CLONE_FS | CLONE_FILES.
     *   Returns: new thread's PID (tid) on success, -1 on failure.
     *
     * Implementation (CLONE_VM path -- the normal pthread case):
     *   1. Allocate a new process_t slot.
     *   2. Share the parent's cr3 (same page directory, no copy).
     *   3. Set thread_group to the process-group leader's PID.
     *   4. Build a 64-byte iret frame at the top of the thread's kernel stack
     *      with eip=fn, useresp=stack, cs/ss/eflags from the parent's saved regs.
     *   5. Build a context_switch frame pointing to fork_child_return so
     *      the scheduler can pick up this thread like any other process.
     *   6. Mark PROC_READY.
     *
     * Without CLONE_VM, a fresh page directory is allocated (clone-as-process).
     * the child gets a copy of the fd table and the cwd (CLONE_FS sharing is not modelled).
     * ------------------------------------------------------------------------ */
    case SYS_CLONE: {
#ifdef __is_kernel
        if (!current_process) { ret = (uint32_t)-1; break; }

        uint32_t clone_fn    = regs->ebx;
        uint32_t clone_stack = regs->ecx;
        uint32_t clone_flags = regs->edx;

        if (!clone_fn || !clone_stack) { ret = (uint32_t)-1; break; }

        /* Validate the entry point is readable and the top of the new thread's
         * user stack is writable in the caller's address space (CLONE_VM shares
         * it).  A bogus stack here would otherwise fault ring-0 on first switch.
         * An underflowed clone_stack makes uap_ok's range wrap and be rejected. */
        if (!uap_ok(clone_fn, 1, 0) || !uap_ok(clone_stack - 16u, 16, 1)) {
            ret = (uint32_t)-1;
            break;
        }

        uint32_t thread_cr3;
        int      owns_cr3 = 0;   /* 1 if we must free cr3 on failure */

        if (clone_flags & CLONE_VM) {
            /* Share the parent's address space -- both see the same pages. */
            thread_cr3 = current_process->cr3;
        } else {
            /* New address space: fresh page directory with kernel half shared. */
            uint32_t *new_pd = paging_create_address_space();
            if (!new_pd) { ret = (uint32_t)-1; break; }
            thread_cr3 = (uint32_t)(uintptr_t)new_pd;
            owns_cr3 = 1;
        }

        /* Allocate PCB.  entry=0: kernel_esp is set manually below.
         * Disable interrupts across PCB publish + frame build so the scheduler
         * cannot run this thread before its kernel_esp is valid. */
        uint32_t clone_irq = irq_save();
        process_t *thread = process_create(current_process->name, 0, thread_cr3);
        if (!thread) {
            irq_restore(clone_irq);
            if (owns_cr3) pmm_free_page((void *)(uintptr_t)thread_cr3);
            ret = (uint32_t)-1;
            break;
        }

        thread->parent_pid = current_process->pid;
        /* Snapshot of the fd table (CLONE_FILES sharing is by reference). */
        process_fd_inherit(thread, current_process, PROC_MAX_FDS);
        process_cwd_inherit(thread, current_process);

        if (clone_flags & CLONE_VM) {
            /* Record thread-group membership: all threads share the leader PID. */
            thread->thread_group = current_process->thread_group
                                   ? current_process->thread_group
                                   : current_process->pid;
            thread->heap_end = current_process->heap_end;
            /* Copy VMAs so demand-paging faults are resolved correctly. */
            for (int _v = 0; _v < PROC_VMA_MAX; _v++)
                thread->vmas[_v] = current_process->vmas[_v];
        }

        /*
         * Build the 64-byte iret frame at the top of the thread's kernel stack.
         *
         * Layout (mirrors syscall_regs_t + useresp/ss, low addr to high):
         *   frame[ 0] = ds        (user data segment)
         *   frame[1..8]           (pusha save: edi..eax -- all 0)
         *   frame[ 9] = int_no    (0)
         *   frame[10] = err_code  (0)
         *   frame[11] = eip       (clone_fn -- where the thread starts)
         *   frame[12] = cs        (user code segment, from parent)
         *   frame[13] = eflags    (parent's eflags, IF ensured set)
         *   frame[14] = useresp   (clone_stack -- user stack pointer)
         *   frame[15] = ss        (user stack segment = data segment)
         */
        uint8_t  *child_ktop = thread->kernel_stack + sizeof(thread->kernel_stack);
        uint32_t *frame      = (uint32_t *)(child_ktop - 64);
        memset(frame, 0, 64);

        frame[0]  = regs->ds;                  /* user data segment */
        frame[11] = clone_fn;                  /* eip */
        frame[12] = regs->cs;                  /* user code segment */
        frame[13] = regs->eflags | 0x200u;    /* eflags with IF set */
        frame[14] = clone_stack;               /* useresp */
        frame[15] = regs->ds;                  /* ss = data segment */

        /*
         * Build the context_switch frame just below the iret frame.
         * Identical to SYS_FORK: context_switch pops eflags/edi/esi/ebx/ebp
         * then rets to fork_child_return, which does popa + iret into ring 3
         * at clone_fn.
         */
        extern void fork_child_return(void);
        uint32_t *cs_sp = ctx_frame_build(frame,
                                          (uint32_t)(uintptr_t)fork_child_return);
        thread->kernel_esp = (uint32_t)(uintptr_t)cs_sp;
        irq_restore(clone_irq);

        ret = thread->pid;
#else
        ret = (uint32_t)-1;
#endif
        break;
    }

#ifdef __is_kernel
    /* ------------------------------------------------------------------------
     * SYS_MOUSE_READ (33) -- copy current mouse state to a user buffer.
     *
     *   EBX = pointer to mouse_event_t in user space
     *
     * Besides the position and button state, reports the button presses /
     * releases and wheel notches latched since the previous read, and clears
     * them (ROADMAP3 18.2) -- so a click shorter than the reader's loop is
     * not lost between two samples.
     *
     * Returns 1 always (the current position is always available).
     * Returns -1 if the pointer is NULL.
     * ------------------------------------------------------------------------ */
    case SYS_MOUSE_READ: {
        mouse_event_t ev;
        /* Sample the packet sequence BEFORE the state: a packet landing in
         * between leaves seq != seen, so SYS_WAIT_INPUT still reports it
         * (ROADMAP3 18.1).  The other order could lose that packet. */
        uint32_t seq = mouse_get_seq();
        if (!uap_ok(regs->ebx, sizeof ev, 1)) { ret = (uint32_t)-1; break; }
        ev.x       = mouse_get_x();
        ev.y       = mouse_get_y();
        ev.buttons = mouse_get_buttons();
        ev._pad    = 0;
        /* Edges + wheel since the last read; taking them clears them, so
         * validate the buffer first and never lose them to a bad pointer. */
        mouse_take_events(&ev.pressed, &ev.released, &ev.wheel);
        if (copyout(regs->ebx, &ev, sizeof ev) != 0) { ret = (uint32_t)-1; break; }
        if (current_process) current_process->mouse_seq_seen = seq;
        ret = 1;
        break;
    }

    /* ------------------------------------------------------------------------
     * SYS_DUP2 (34) -- redirect a standard fd (0, 1, or 2) to a pipe fd.
     *
     *   EBX = oldfd  -- existing pipe fd (>= VFS_FD_BASE)
     *   ECX = newfd  -- target standard fd (0 = stdin, 1/2 = stdout/stderr)
     *
     * Stores the redirect in the current process's PCB so that subsequent
     * SYS_READ(0) and SYS_WRITE(1/2) use the pipe instead of keyboard/VGA.
     *
     * Returns: 0 on success, -1 on error.
     * ------------------------------------------------------------------------ */
    case SYS_DUP2: {
        int oldfd = (int)regs->ebx;
        int newfd = (int)regs->ecx;
        if (!current_process || oldfd < 0 || oldfd >= PROC_MAX_FDS ||
            newfd < 0 || newfd >= PROC_MAX_FDS) { ret = (uint32_t)-1; break; }
        int og = current_process->fdmap[oldfd];
        if (og < 0 && oldfd >= 3) { ret = (uint32_t)-1; break; }   /* not open */
        if (oldfd == newfd) { ret = (uint32_t)newfd; break; }
        if (og >= 0) vfs_ref(og);              /* console (-1) needs no ref */
        int ng = current_process->fdmap[newfd];
        current_process->fdmap[newfd] = og;
        if (ng >= 0) vfs_close(ng);
        ret = (uint32_t)newfd;
        break;
    }
#endif

    /* ------------------------------------------------------------------------
     * SYS_GFX_INFO (40) -- query framebuffer geometry for the 2D graphics library.
     *   EBX = pointer to gfx_info_t in user space.
     *   Returns: 0 on success, -1 if VBE is not active or pointer is NULL.
     * ------------------------------------------------------------------------ */
    case SYS_GFX_INFO: {
#ifdef __is_kernel
        if (!vbe_active()) { ret = (uint32_t)-1; break; }
        const vbe_info_t *info = vbe_get_info();
        gfx_info_t kinfo;
        kinfo.width  = info->width;
        kinfo.height = info->height;
        kinfo.pitch  = info->pitch;
        kinfo.bpp    = info->bpp;
        if (copyout(regs->ebx, &kinfo, sizeof kinfo) != 0) { ret = (uint32_t)-1; break; }
        ret = 0;
#else
        ret = (uint32_t)-1;
#endif
        break;
    }

    /* ------------------------------------------------------------------------
     * SYS_GFX_MAP (41) -- map the kernel shadow buffer into user address space.
     *
     * Maps all shadow buffer pages read-write at a fixed user-space virtual
     * address (GFX_MAP_UADDR = 0x60000000).  Only the compositor/WM should call
     * this; other apps draw into their own off-screen canvases.
     *
     *   No arguments (EBX ignored).
     *   Returns: user-space virtual address of the shadow buffer, or -1 on error.
     * ------------------------------------------------------------------------ */
    case SYS_GFX_MAP: {
#ifdef __is_kernel
        if (!vbe_active() || !current_process) { ret = (uint32_t)-1; break; }

        /* Single owner: refuse a second concurrent mapper so a second WM
         * cannot launch and fight over the framebuffer.  (-1 = unowned.) */
        if (gfx_owner_pid >= 0 &&
            gfx_owner_pid != (int)current_process->pid) {
            ret = (uint32_t)-1;
            break;
        }

        uint32_t npages = vbe_shadow_page_count();
        if (npages == 0) { ret = (uint32_t)-1; break; }

        /* Map each shadow page into the current process's page directory at
         * GFX_MAP_UADDR.  current_process->cr3 is a physical address that is
         * also the virtual address (identity-mapped in the first 4 MiB).    */
        uint32_t *pd = (uint32_t *)(uintptr_t)current_process->cr3;
        for (uint32_t i = 0; i < npages; i++) {
            uint32_t phys = vbe_shadow_page_phys(i);
            if (!phys) { ret = (uint32_t)-1; break; }
            /* PAGE_NOFREE: the shadow buffer is kernel memory; tearing down
             * the WM's address space must not free it (REVIEW.md C). */
            paging_map_page_alloc_into(pd, GFX_MAP_UADDR + i * PAGE_SIZE,
                                       phys,
                                       PAGE_PRESENT | PAGE_WRITABLE | PAGE_USER |
                                       PAGE_NOFREE);
        }
        /* Full TLB flush to make the new user mappings visible immediately. */
        paging_switch(current_process->cr3);

        /* Record the mapping as a VMA so the copyin/copyout validator accepts
         * pointers into the gfx buffer.  Best-effort: if the table is full the
         * mapping still works, the range just won't pass uap_ok. */
        if (!vma_find_start(current_process->vmas, PROC_VMA_MAX, GFX_MAP_UADDR))
            vma_add(current_process->vmas, PROC_VMA_MAX, GFX_MAP_UADDR,
                    GFX_MAP_UADDR + npages * PAGE_SIZE,
                    VMA_R | VMA_W | VMA_ANON);

        /* This process now owns the graphics surface.  Enter graphics mode so
         * the kernel stops drawing the text console / mouse cursor into the
         * shadow buffer the WM is compositing. */
        gfx_owner_pid = (int)current_process->pid;
        vbe_set_graphics_mode(1);
        ret = GFX_MAP_UADDR;
#else
        ret = (uint32_t)-1;
#endif
        break;
    }

    /* ------------------------------------------------------------------------
     * SYS_GFX_FLUSH (42) -- copy the shadow buffer to the hardware framebuffer.
     *
     * Marks all rows dirty so vbe_flush() copies the entire shadow buffer,
     * including any pixels written by user space via the SYS_GFX_MAP mapping.
     *
     *   No arguments.
     *   Returns: 0 on success, -1 if VBE is not active.
     * ------------------------------------------------------------------------ */
    case SYS_GFX_FLUSH: {
#ifdef __is_kernel
        if (!vbe_active()) { ret = (uint32_t)-1; break; }
        const vbe_info_t *info = vbe_get_info();
        vbe_dirty_rows(0, info->height);
        vbe_flush();
        ret = 0;
#else
        ret = (uint32_t)-1;
#endif
        break;
    }

    /* ------------------------------------------------------------------------
     * SYS_PS (43) -- enumerate live processes.
     *   EBX = pointer to proc_info_t[max] buffer (user-space, writable).
     *   ECX = max number of entries the buffer can hold.
     *   Returns: number of live processes written, or -1 on error.
     * ------------------------------------------------------------------------ */
    case SYS_PS: {
#ifdef __is_kernel
        int max = (int)regs->ecx;
        if (regs->ebx == 0 || max <= 0) { ret = (uint32_t)-1; break; }
        if (!uap_ok(regs->ebx, sizeof(proc_info_t) * (uint32_t)max, 1)) {
            ret = (uint32_t)-1; break;
        }
        int n = 0, err = 0;
        for (int i = 0; i < PROCESS_MAX && n < max; i++) {
            const process_t *p = &process_table[i];
            if (p->state == PROC_UNUSED) continue;
            proc_info_t info;
            info.pid        = p->pid;
            info.parent_pid = p->parent_pid;
            info.state      = (uint32_t)p->state;
            int j;
            for (j = 0; j < (int)sizeof(info.name) - 1 && p->name[j]; j++)
                info.name[j] = p->name[j];
            info.name[j] = '\0';
            if (copyout(regs->ebx + (uint32_t)n * sizeof(proc_info_t),
                        &info, sizeof info) != 0) { err = 1; break; }
            n++;
        }
        ret = err ? (uint32_t)-1 : (uint32_t)n;
#else
        ret = (uint32_t)-1;
#endif
        break;
    }

    /* ------------------------------------------------------------------------
     * SYS_SOCKET (44) -- create a socket fd.
     *   EBX = domain (AF_INET), ECX = type (SOCK_STREAM/SOCK_DGRAM), EDX = proto.
     *   Returns: fd (>= 3) or -1.
     * ------------------------------------------------------------------------ */
    case SYS_SOCKET: {
#ifdef __is_kernel
        if (regs->ebx != AF_INET) { ret = (uint32_t)-1; break; }
        ret = (uint32_t)ufd_install(vfs_socket((int)regs->ecx));
#else
        ret = (uint32_t)-1;
#endif
        break;
    }

    /* ------------------------------------------------------------------------
     * SYS_BIND (45) -- assign a local port to a socket.
     *   EBX = fd, ECX = port (host byte order).  Returns 0 or -1.
     * ------------------------------------------------------------------------ */
    case SYS_BIND: {
#ifdef __is_kernel
        vfs_node_t *n = vfs_node_for_fd(ufd_global((int)regs->ebx));
        if (!n || !n->is_socket) { ret = (uint32_t)-1; break; }
        n->sock_lport = (uint16_t)regs->ecx;
        ret = 0;
#else
        ret = (uint32_t)-1;
#endif
        break;
    }

    /* ------------------------------------------------------------------------
     * SYS_CONNECT (46) -- connect a socket to a remote peer.
     *   EBX = fd, ECX = ip (host byte order), EDX = port.  Returns 0 or -1.
     *   For SOCK_STREAM this performs the TCP handshake (blocks); for
     *   SOCK_DGRAM it just records the peer for subsequent send().
     * ------------------------------------------------------------------------ */
    case SYS_CONNECT: {
#ifdef __is_kernel
        vfs_node_t *n = vfs_node_for_fd(ufd_global((int)regs->ebx));
        if (!n || !n->is_socket) { ret = (uint32_t)-1; break; }
        n->sock_rip   = regs->ecx;
        n->sock_rport = (uint16_t)regs->edx;
        if (n->sock_type == SOCK_STREAM) {
            ret = (uint32_t)net_tcp_connect(regs->ecx, (uint16_t)regs->edx);
        } else {
            if (n->sock_lport == 0) n->sock_lport = 49152;  /* default src port */
            ret = 0;
        }
#else
        ret = (uint32_t)-1;
#endif
        break;
    }

    /* ------------------------------------------------------------------------
     * SYS_SEND (47) -- send on a socket.  EBX = fd, ECX = buf, EDX = len.
     *   Returns bytes sent or -1.  Equivalent to write() on a socket fd.
     * ------------------------------------------------------------------------ */
    case SYS_SEND: {
#ifdef __is_kernel
        uint32_t len = regs->edx;
        if (len == 0 || !uap_ok(regs->ecx, len, 0)) { ret = (uint32_t)-1; break; }
        vfs_node_t *n = vfs_node_for_fd(ufd_global((int)regs->ebx));
        if (!n || !n->is_socket) { ret = (uint32_t)-1; break; }
        ret = (uint32_t)vfs_write(ufd_global((int)regs->ebx),
                                  (const void *)(uintptr_t)regs->ecx, len);
#else
        ret = (uint32_t)-1;
#endif
        break;
    }

    /* ------------------------------------------------------------------------
     * SYS_RECV (48) -- receive on a socket.  EBX = fd, ECX = buf, EDX = len.
     *   Returns bytes received (0 = none), or -1.  Like read() on a socket fd.
     * ------------------------------------------------------------------------ */
    case SYS_RECV: {
#ifdef __is_kernel
        uint32_t len = regs->edx;
        if (len == 0 || !uap_ok(regs->ecx, len, 1)) { ret = (uint32_t)-1; break; }
        vfs_node_t *n = vfs_node_for_fd(ufd_global((int)regs->ebx));
        if (!n || !n->is_socket) { ret = (uint32_t)-1; break; }
        ret = (uint32_t)vfs_read(ufd_global((int)regs->ebx),
                                 (void *)(uintptr_t)regs->ecx, len);
#else
        ret = (uint32_t)-1;
#endif
        break;
    }

    /* ------------------------------------------------------------------------
     * SYS_LISTEN (49) -- put a stream socket into the passive-open state.
     *   EBX = fd.  Returns 0 or -1.  Uses the port set by bind().
     * ------------------------------------------------------------------------ */
    case SYS_LISTEN: {
#ifdef __is_kernel
        vfs_node_t *n = vfs_node_for_fd(ufd_global((int)regs->ebx));
        if (!n || !n->is_socket || n->sock_type != SOCK_STREAM ||
            n->sock_lport == 0) { ret = (uint32_t)-1; break; }
        ret = (uint32_t)net_tcp_listen(n->sock_lport);
#else
        ret = (uint32_t)-1;
#endif
        break;
    }

    /* ------------------------------------------------------------------------
     * SYS_ACCEPT (50) -- block until an inbound connection is established.
     *   EBX = fd.  Returns a connected fd or -1.  The single-connection stack
     *   reuses the listening fd as the connected fd.
     * ------------------------------------------------------------------------ */
    case SYS_ACCEPT: {
#ifdef __is_kernel
        vfs_node_t *n = vfs_node_for_fd(ufd_global((int)regs->ebx));
        if (!n || !n->is_socket || n->sock_type != SOCK_STREAM) {
            ret = (uint32_t)-1; break;
        }
        /* Poll until the handshake completes (or the listener is torn down). */
        for (int iter = 0; iter < 50000000; iter++) {
            net_poll();
            tcp_state_t st = net_tcp_state();
            if (st == TCP_STATE_ESTABLISHED) { ret = regs->ebx; goto accept_done; }
            if (st == TCP_STATE_CLOSED)      break;
        }
        ret = (uint32_t)-1;
    accept_done:;
#else
        ret = (uint32_t)-1;
#endif
        break;
    }

    /* ------------------------------------------------------------------------
     * SYS_DNS_RESOLVE (51) -- resolve a hostname to an IPv4 address.
     *   EBX = hostname (user C string), ECX = uint32_t* out_ip (host order).
     *   Returns 0 on success (*out_ip written), -1 on failure.
     * ------------------------------------------------------------------------ */
    case SYS_DNS_RESOLVE: {
#ifdef __is_kernel
        if (!uap_str_ok(regs->ebx) ||
            !uap_ok(regs->ecx, sizeof(uint32_t), 1)) { ret = (uint32_t)-1; break; }
        uint32_t ip = 0;
        if (net_dns_lookup((const char *)(uintptr_t)regs->ebx,
                           net_dns_server(), &ip) != 0) {
            ret = (uint32_t)-1; break;
        }
        ret = (copyout(regs->ecx, &ip, sizeof ip) == 0) ? 0 : (uint32_t)-1;
#else
        ret = (uint32_t)-1;
#endif
        break;
    }

    /* ------------------------------------------------------------------------
     * SYS_FSINFO (52) -- section 16.2
     *   EBX = pointer to a user-space struct compatible with vfs_fsinfo_t:
     *         { char type[8]; uint32_t block_size, total_blocks, name_max; }
     *   Returns: 0 on success, -1 if nothing is mounted or the driver cannot
     *            identify itself.
     *
     * Lets the ring-3 shell's `fs` command report which filesystem is mounted
     * (ext2 or FAT16) without any knowledge of kernel VFS internals.
     * ------------------------------------------------------------------------ */
    case SYS_FSINFO: {
#ifdef __is_kernel
        if (!uap_ok(regs->ebx, sizeof(vfs_fsinfo_t), 1)) {
            ret = (uint32_t)-1; break;
        }
        vfs_fsinfo_t info;
        if (vfs_fsinfo(&info) != 0) { ret = (uint32_t)-1; break; }
        ret = (copyout(regs->ebx, &info, sizeof info) == 0) ? 0 : (uint32_t)-1;
#else
        ret = (uint32_t)-1;
#endif
        break;
    }

    /* ------------------------------------------------------------------------
     * SYS_MEMINFO (53) -- number of free physical pages.  No arguments.
     * Lets user space (ktest) check that exit/wait really return memory.
     * ------------------------------------------------------------------------ */
    case SYS_MEMINFO:
#ifdef __is_kernel
        ret = pmm_free_page_count();
#else
        ret = 0;
#endif
        break;

    /* ------------------------------------------------------------------------
     * SYS_KILL (54) -- kill(pid, sig)                    (ROADMAP3 17.0.1)
     *   EBX = target PID, ECX = signal number (1..NSIG-1).
     *   Returns 0 if the signal was posted, -1 for an unknown/dead PID or a
     *   bad signal.  Quilon is single-user, so there is no permission check
     *   beyond refusing zombies and empty slots.  An ignored signal is
     *   discarded by signal_send (still returns 0, as on POSIX).
     * ------------------------------------------------------------------------ */
    case SYS_KILL: {
#ifdef __is_kernel
        process_t *t = process_find(regs->ebx);
        int sig = (int)regs->ecx;
        if (!t || t->state == PROC_ZOMBIE || sig <= 0 || sig >= NSIG) {
            ret = (uint32_t)-1;
            break;
        }
        signal_send(t, sig);
        ret = 0;
#else
        ret = (uint32_t)-1;
#endif
        break;
    }

    /* ------------------------------------------------------------------------
     * SYS_SIGNAL (55) -- signal(sig, handler)            (ROADMAP3 17.0.1)
     *   EBX = signal number, ECX = SIG_DFL (0) or SIG_IGN (1).
 *   Returns the previous disposition (0 or 1), or -1.
     *   User-function handlers are rejected (-1): delivery to ring 3 is not
     *   implemented, and accepting one would silently mean "terminate".
     *   The WM uses signal(SIGINT, SIG_IGN) so Ctrl-C reaches it as a 0x03
     *   key, which it forwards to the focused terminal.
     * ------------------------------------------------------------------------ */
    case SYS_SIGNAL:
#ifdef __is_kernel
    {
        /* Returns the previous disposition (0 = SIG_DFL, 1 = SIG_IGN), so
         * libc's signal() can return the old handler as POSIX does. */
        int sig = (int)regs->ebx;
        void (*old)(int) = (current_process && sig > 0 && sig < NSIG)
                           ? current_process->signal_handlers[sig] : SIG_DFL;
        if (signal_set_handler(current_process, sig,
                               (void (*)(int))(uintptr_t)regs->ecx) < 0)
            ret = (uint32_t)-1;
        else
            ret = (old == SIG_IGN) ? 1u : 0u;
    }
#else
        ret = (uint32_t)-1;
#endif
        break;

    /* ------------------------------------------------------------------------
     * SYS_SETFG (56) -- setfg(pid)                        (ROADMAP3 17.0.1)
     *   EBX = PID of one of the caller's children to make its foreground
     *   job, or a negative value to clear it.  A shell calls this around
     *   wait() so Ctrl-C reaches the program it is running.
     * ------------------------------------------------------------------------ */
    case SYS_SETFG: {
#ifdef __is_kernel
        if (!current_process) { ret = (uint32_t)-1; break; }
        int pid = (int)regs->ebx;
        if (pid < 0) { current_process->fg_child = -1; ret = 0; break; }
        process_t *c = process_find((uint32_t)pid);
        if (!c || c->parent_pid != current_process->pid) {
            ret = (uint32_t)-1;
            break;
        }
        current_process->fg_child = pid;
        ret = 0;
#else
        ret = (uint32_t)-1;
#endif
        break;
    }

    /* ------------------------------------------------------------------------
     * SYS_INTR (57) -- intr(shell_pid)                    (ROADMAP3 17.0.1)
     *   EBX = PID of a shell the caller owns (its child) or the caller itself.
     *   Sends SIGINT to that shell's foreground job (process_intr_target).
     *   Returns 1 if a signal was sent, 0 if there is no job to interrupt --
     *   the caller (gterm) then passes the 0x03 byte to the shell as input,
     *   so Ctrl-C at a prompt cancels the line -- or -1 on a bad PID.
     *   This is the desktop's Ctrl-C: the WM, not the shell, reads the
     *   keyboard, so the kernel can't route it from the IRQ.
     * ------------------------------------------------------------------------ */
    case SYS_INTR: {
#ifdef __is_kernel
        process_t *root = process_find(regs->ebx);
        if (!root || !current_process ||
            (root != current_process &&
             root->parent_pid != current_process->pid)) {
            ret = (uint32_t)-1;
            break;
        }
        process_t *t = process_intr_target(root);
        if (t) signal_send(t, SIGINT);
        ret = t ? 1 : 0;
#else
        ret = (uint32_t)-1;
#endif
        break;
    }

    /* ------------------------------------------------------------------------
     * SYS_WAIT_INPUT (58) -- wait_input(timeout_ms, fds, nfds)   (ROADMAP3 18.1)
     *
     *   EBX = timeout in ms; 0 = just poll, WAIT_INPUT_FOREVER (-1) = no limit
     *   ECX = const int fds[nfds] (user space; may be NULL when nfds == 0)
     *   EDX = nfds (0..WAIT_INPUT_MAX_FDS)
     *
     * Sleeps until one of: fd 0 has input (raw keyboard, or the stdin pipe
     * when redirected), a mouse packet arrived since the caller's last
     * SYS_MOUSE_READ, one of fds[] has bytes to read (or is a pipe at EOF --
     * its writers all closed, as poll() reports POLLHUP), the timeout passes,
     * or a signal is pending.  Returns the WAIT_INPUT_* mask of ready sources
     * (0 on timeout / signal), -1 on a bad argument.
     *
     * This is what lets the WM stop spinning: it used to poll the mouse and
     * keyboard in a tight loop.  All sources wake the single input_wq, and
     * the timer wakes a sleeper whose wake_tick has passed.
     * ------------------------------------------------------------------------ */
    case SYS_WAIT_INPUT: {
#ifdef __is_kernel
        int32_t  tmo  = (int32_t)regs->ebx;
        uint32_t nfds = regs->edx;
        int      fds[WAIT_INPUT_MAX_FDS];
        if (!current_process || nfds > WAIT_INPUT_MAX_FDS ||
            (tmo < 0 && tmo != WAIT_INPUT_FOREVER)) {
            ret = (uint32_t)-1; break;
        }
        if (nfds) {
            if (!uap_ok(regs->ecx, nfds * sizeof(int), 0)) {
                ret = (uint32_t)-1; break;
            }
            memcpy(fds, (const void *)(uintptr_t)regs->ecx, nfds * sizeof(int));
        }

        uint32_t deadline = 0;
        if (tmo > 0) {
            deadline = pit_get_ticks() + wait_input_ticks((uint32_t)tmo, pit_get_hz());
            if (deadline == 0) deadline = 1;      /* 0 means "no timeout" */
        }

        process_t *me = current_process;
        for (;;) {
            uint32_t mask = 0;
            if (me->fdmap[0] >= 0) {
                if (vfs_readable(me->fdmap[0]) > 0) mask |= WAIT_INPUT_KBD;
            } else if (keyboard_available()) {
                mask |= WAIT_INPUT_KBD;
            }
            if (mouse_get_seq() != me->mouse_seq_seen) mask |= WAIT_INPUT_MOUSE;
            for (uint32_t i = 0; i < nfds; i++)
                if (process_fd_get(me, fds[i]) >= 0 &&
                    (vfs_readable(process_fd_get(me, fds[i])) > 0 ||
                     vfs_hung_up(process_fd_get(me, fds[i]))))
                    mask |= WAIT_INPUT_FD(i);

            if (mask || tmo == 0 || signal_pending(me)) { ret = mask; break; }
            if (deadline && tick_reached(pit_get_ticks(), deadline)) {
                ret = 0; break;
            }

            me->wake_tick = deadline;
            waitq_sleep(&input_wq);
            me->wake_tick = 0;
        }
#else
        ret = (uint32_t)-1;
#endif
        break;
    }

    /* ------------------------------------------------------------------------
     * SYS_GFX_FLUSH_RECT (59) -- gfx_flush_rect(x, y, w, h)       (ROADMAP3 18.1)
     *
     * Like SYS_GFX_FLUSH, but marks only the rows [y, y+h) dirty, so the copy
     * from the shadow buffer to VRAM covers just the band the caller changed
     * (the kernel's dirty tracking is per row, so x/w are accepted for the
     * API's sake and the whole width of those rows is copied).  The rect is
     * clipped to the screen; an empty rect is a no-op.  Returns 0, -1 if no
     * VBE framebuffer.  Only the surface owner may flush.
     * ------------------------------------------------------------------------ */
    case SYS_GFX_FLUSH_RECT: {
#ifdef __is_kernel
        if (!vbe_active() || !current_process ||
            gfx_owner_pid != (int)current_process->pid) {
            ret = (uint32_t)-1; break;
        }
        const vbe_info_t *info = vbe_get_info();
        int32_t y = (int32_t)regs->ecx, h = (int32_t)regs->esi;
        int32_t y0 = y < 0 ? 0 : y;
        int64_t y1 = (int64_t)y + h;
        if (y1 > (int64_t)info->height) y1 = info->height;
        if (h > 0 && y1 > y0) {
            vbe_dirty_rows((uint32_t)y0, (uint32_t)(y1 - y0));
            vbe_flush();
        }
        ret = 0;
#else
        ret = (uint32_t)-1;
#endif
        break;
    }

    /* ------------------------------------------------------------------------
     * SYS_POWEROFF (60) -- poweroff()
     *
     * Switches the machine off (kernel/power.h).  Never returns.  Quilon has
     * no users or privileges, so any process may call it -- the shell's
     * `poweroff` command and the desktop's Power button do.
     * ------------------------------------------------------------------------ */
    case SYS_POWEROFF:
#ifdef __is_kernel
        power_off();
#else
        ret = (uint32_t)-1;
        break;
#endif

    /* ------------------------------------------------------------------------
     * SYS_GETTIME (61) -- gettime()
     *
     * Wall-clock time from the CMOS RTC (kernel/rtc.h) as Unix seconds, UTC;
     * 0 if the clock can't be read.  No arguments.  ROADMAP3 18.4 (tray
     * clock).
     * ------------------------------------------------------------------------ */
    case SYS_GETTIME:
#ifdef __is_kernel
        ret = rtc_now();
#else
        ret = 0;
#endif
        break;

    /* SYS_ERRNO (62) -- errno of the caller's last failed syscall (0 if none). */
    case SYS_ERRNO:
#ifdef __is_kernel
        ret = current_process ? (uint32_t)current_process->last_errno : 0;
#else
        ret = 0;
#endif
        break;

    /* SYS_DEMO (63) -- run a kernel demo by name (EBX = NUL-terminated name,
     * or 0 to list them).  Output goes to the kernel console; for OS debugging. */
    case SYS_DEMO:
#ifdef __is_kernel
        if (regs->ebx == 0) { demo_list(); ret = 0; break; }
        if (!uap_str_ok(regs->ebx)) { ret = (uint32_t)-1; break; }
        ret = (uint32_t)demo_run((const char *)(uintptr_t)regs->ebx);
#else
        ret = (uint32_t)-1;
#endif
        break;

    /* ------------------------------------------------------------------------
     * Unknown syscall
     * ------------------------------------------------------------------------ */
    default:
        printf("[kernel] unknown syscall %d\r\n", (int)regs->eax);
        ret = (uint32_t)-1;
        break;
    }

#ifdef __is_kernel
    if (ret == (uint32_t)-1 && regs->eax != SYS_ERRNO && current_process)
        current_process->last_errno =
            (regs->eax < SYS_ERRNO) ? errno_default(regs->eax) : ENOSYS;
#endif

    regs->eax = ret;

    /* Deliver any pending signals after the syscall return value is set.
     * SYS_EXIT and scheduler_yield() are noreturn, so this only fires for
     * syscalls that return normally.  signal_dispatch() is a no-op when
     * current_process is NULL or has no pending signals.                   */
#ifdef __is_kernel
    signal_dispatch();
#endif
}
