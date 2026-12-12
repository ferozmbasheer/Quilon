#ifndef _KERNEL_SYSCALL_H
#define _KERNEL_SYSCALL_H

#include <stdint.h>

/* -- System call numbers -----------------------------------------------------
 *
 * Convention (mirrors the classic Linux i386 ABI):
 *   EAX = syscall number on entry; return value on exit
 *   EBX = argument 1
 *   ECX = argument 2
 *   EDX = argument 3
 *
 * User code invokes a system call with:
 *   asm volatile("int $0x80" : "=a"(ret) : "a"(num), "b"(a1), ...);
 */
#define SYS_WRITE   1   /* write(fd, buf, len) -> bytes written              */
#define SYS_GETPID  2   /* getpid() -> current process PID                   */
#define SYS_EXIT    3   /* exit(code) -> does not return                      */
#define SYS_OPEN    4   /* open(path) -> fd (>= 3) or -1                      */
#define SYS_READ    5   /* read(fd, buf, len) -> bytes read, 0=EOF, -1=err    */
#define SYS_CLOSE   6   /* close(fd) -> 0 or -1                               */
#define SYS_WAIT    7   /* wait(pid, &exit_code) -> 0 on success, -1 on error */
#define SYS_EXEC    8   /* exec(path) -> child PID on success, -1 on failure  */
#define SYS_FORK    9   /* fork() -> child PID in parent, 0 in child, -1 err  */
#define SYS_SBRK    10  /* sbrk(increment) -> old break (void*), or -1 on OOM */
#define SYS_SIGRETURN 11 /* sigreturn() -- restore context after signal handler */
#define SYS_READDIR  12  /* readdir(index, dirent_buf) -> 0 on success, -1 at end */
#define SYS_CREATE   13  /* create(path) -> 0 on success, -1 on failure           */
#define SYS_REMOVE   14  /* remove(path) -> 0 on success, -1 on failure           */
#define SYS_GETTICKS 15  /* getticks() -> current PIT tick count (uint32_t)       */
#define SYS_GETHZ    16  /* gethz() -> PIT frequency in Hz (uint32_t)             */
#define SYS_PIPE     17  /* pipe(int fds[2]) -> 0 on success, -1 on failure       */
#define SYS_PCI_READ   18  /* pci_read(bus, (slot<<8)|func, offset) -> 32-bit dword */
#define SYS_NET_SEND   19  /* net_send(buf, len) -> 0 ok, -1 err                    */
#define SYS_NET_RECV   20  /* net_recv(buf, maxlen) -> bytes copied, 0=none, -1=err */
#define SYS_NET_STATUS 21  /* net_status(mac6_buf) -> 1=NIC ready, 0=not ready      */
#define SYS_NET_PING   22  /* net_ping(dst_ip) -> 1=reply, 0=timeout, -1=err        */
#define SYS_NET_DHCP   23  /* net_dhcp() -> 0=IP obtained, -1=timeout               */
#define SYS_NET_GETIP  24  /* net_getip() -> host-order IPv4 address (0 if uncfg'd) */
#define SYS_VBE_INFO   25  /* vbe_info(uint32_t out[3]) -> 1 if VBE active, 0 if not */
#define SYS_STAT    26  /* stat(path, vfs_stat_t*) -> 0 or -1                      */
#define SYS_MKDIR   27  /* mkdir(path) -> 0 or -1                                   */
#define SYS_CHDIR   28  /* chdir(path) -> 0 or -1                                   */
#define SYS_GETCWD  29  /* getcwd(buf, len) -> 0 or -1                              */
#define SYS_LSEEK   30  /* lseek(fd, offset, whence) -> new position or -1         */
#define SYS_RENAME  31  /* rename(oldpath, newpath) -> 0 or -1                      */
#define SYS_CLONE   32  /* clone(fn, stack, flags) -> tid or -1                     */
#define SYS_MOUSE_READ 33 /* mouse_read(mouse_event_t *out) -> 1 if event, 0 if none */
#define SYS_DUP2    34  /* dup2(oldfd, newfd) -> 0 or -1 (newfd must be 0, 1, or 2) */
#define SYS_READ_NB 35  /* read_nonblock(fd, buf, len) -> bytes read, 0 if none, -1 err */
#define SYS_EXEC_REDIR 36 /* exec_redir(path, in_fd, out_fd) -> child PID; sets child's
                           * stdin/stdout to the given pipe fds without touching ours */
#define SYS_GFX_INFO   40 /* gfx_info(gfx_info_t *out) -> 0 on success, -1 if no VBE */
#define SYS_GFX_MAP    41 /* gfx_map() -> user-space VA of shadow buffer, or -1        */
#define SYS_GFX_FLUSH  42 /* gfx_flush() -> 0; copies shadow buffer to hw framebuffer  */
#define SYS_PS         43 /* ps(proc_info_t *buf, int max) -> # procs written, -1 err  */
/* BSD socket API (section 15.1).  Single-connection TCP/UDP stack underneath. */
#define SYS_SOCKET     44 /* socket(domain, type, proto) -> fd or -1                   */
#define SYS_BIND       45 /* bind(fd, port) -> 0 or -1                                 */
#define SYS_CONNECT    46 /* connect(fd, ip, port) -> 0 or -1 (ip host byte order)     */
#define SYS_SEND       47 /* send(fd, buf, len) -> bytes sent or -1                    */
#define SYS_RECV       48 /* recv(fd, buf, len) -> bytes received, 0=none, -1=err      */
#define SYS_LISTEN     49 /* listen(fd) -> 0 or -1                                     */
#define SYS_ACCEPT     50 /* accept(fd) -> connected fd or -1 (single-conn: same fd)   */
#define SYS_DNS_RESOLVE 51 /* dns_resolve(host, uint32_t *out_ip) -> 0 or -1 (sec 15.2) */
#define SYS_FSINFO     52 /* fsinfo(fsinfo_t *out) -> 0 or -1 (section 16.2)           */
#define SYS_MEMINFO    53 /* free_pages() -> free physical page count (REVIEW.md)       */
/* Signals & foreground jobs (ROADMAP3 17.0.1) */
#define SYS_KILL       54 /* kill(pid, sig) -> 0 or -1                                  */
#define SYS_SIGNAL     55 /* signal(sig, SIG_DFL|SIG_IGN) -> old (0/1) or -1           */
#define SYS_SETFG      56 /* setfg(pid) -> 0 or -1; pid<0 clears (caller's fg job)      */
#define SYS_INTR       57 /* intr(shell_pid) -> 1 SIGINT sent, 0 no fg job, -1 err      */
/* Idle, damage-driven desktop (ROADMAP3 18.1) */
#define SYS_WAIT_INPUT 58 /* wait_input(timeout_ms, const int *fds, nfds) -> ready mask */
#define SYS_GFX_FLUSH_RECT 59 /* gfx_flush_rect(x, y, w, h) -> 0; flush only that band */

/* Power (shell `poweroff`, desktop Power button) */
#define SYS_POWEROFF   60 /* poweroff() -> never returns                              */

/* Wall clock (taskbar tray clock, ROADMAP3 18.4) */
#define SYS_GETTIME    61 /* gettime() -> Unix seconds (UTC) from the CMOS RTC, 0 = n/a */

/* errno (ROADMAP3 17.0.2): syscalls still return -1; this fetches why */
#define SYS_ERRNO      62 /* errno() -> errno of the caller's last failed syscall */

/* Debug / OS-development aid (kernel/demos.h) */
#define SYS_DEMO       63 /* demo(name) -> 0, or -1 for an unknown demo; NULL lists them */

/* SYS_WAIT_INPUT result bits (0 = timed out or interrupted by a signal).
 * Keep in sync with user/libc/include/unistd.h. */
#define WAIT_INPUT_KBD      0x001u          /* fd 0 has input (kbd or pipe) */
#define WAIT_INPUT_MOUSE    0x002u          /* a mouse packet since the last
                                             * SYS_MOUSE_READ                */
#define WAIT_INPUT_FD(i)    (0x100u << (i)) /* fds[i] has bytes to read     */
#define WAIT_INPUT_MAX_FDS  16
#define WAIT_INPUT_FOREVER  (-1)            /* timeout_ms: no timeout       */

/* Timer ticks for a timeout of `ms` at `hz`, rounded UP so a short timeout
 * never becomes "no wait at all".  0 ms -> 0 ticks (poll). */
static inline uint32_t wait_input_ticks(uint32_t ms, uint32_t hz)
{
    if (ms == 0 || hz == 0) return 0;
    uint64_t t = ((uint64_t)ms * hz + 999u) / 1000u;
    if (t > 0x7FFFFFFFu) t = 0x7FFFFFFFu;   /* stay inside tick_reached's range */
    return (uint32_t)t;
}

/* mouse_event_t -- filled by SYS_MOUSE_READ; matches user/libc/include/mouse.h */
typedef struct {
    int     x;        /* absolute cursor x in pixels */
    int     y;        /* absolute cursor y in pixels */
    uint8_t buttons;  /* bitmask: bit 0 = left, bit 1 = right, bit 2 = middle */
    uint8_t pressed;  /* buttons that went DOWN since the last read (18.2) */
    uint8_t released; /* buttons that went UP since the last read   (18.2) */
    uint8_t _pad;
    int     wheel;    /* wheel notches since the last read, + = towards the
                       * user (scroll down); 0 without a wheel mouse (18.2) */
} mouse_event_t;

/* proc_info_t -- one entry filled by SYS_PS.  Mirrors user/libc/include/unistd.h;
 * name[] matches PROCESS_NAME_LEN (16).  state holds a proc_state_t value. */
typedef struct {
    uint32_t pid;
    uint32_t parent_pid;
    uint32_t state;    /* 1=running 2=ready 3=blocked 4=zombie */
    char     name[16];
} proc_info_t;

/* clone() flag bits (match Linux subset) */
#define CLONE_VM    0x0100u  /* share address space (thread, not process)           */
#define CLONE_FS    0x0200u  /* share cwd                                           */
#define CLONE_FILES 0x0400u  /* share fd table                                      */

/* -- File descriptor numbers (used as EBX with SYS_WRITE) -------------------
 * FD_STDIN  -> unsupported; SYS_WRITE returns 0.
 * FD_STDOUT / FD_STDERR -> both map to the VGA terminal.
 */
#define FD_STDIN    0
#define FD_STDOUT   1
#define FD_STDERR   2

/* -- Register save-area ------------------------------------------------------
 *
 * Mirrors the exact stack layout constructed by int80_stub in boot.S.
 * Fields are ordered from lowest to highest address (first field = [esp]).
 *
 * Full stack layout when syscall_handler is called (push %esp; call …):
 *
 *   [esp+ 0]  -> (argument: pointer to this struct, added by `push %esp`)
 *   [esp+ 4]  ds           ← `push %eax` after `mov %ds, %ax`
 *   [esp+ 8]  edi          \
 *   [esp+12]  esi           |
 *   [esp+16]  ebp           |  `pusha` save area
 *   [esp+20]  (orig) esp    |    (pusha snapshots esp before the push)
 *   [esp+24]  ebx           |
 *   [esp+28]  edx           |
 *   [esp+32]  ecx           |
 *   [esp+36]  eax          /
 *   [esp+40]  int_no=0x80  \  pushed by int80_stub
 *   [esp+44]  err_code=0   /
 *   [esp+48]  eip          \
 *   [esp+52]  cs            |  pushed by CPU on int $0x80
 *   [esp+56]  eflags       /
 *   [esp+60]  useresp      \  only present on ring-3 -> ring-0 transition
 *   [esp+64]  ss           /  handled transparently by `iret`
 *
 * The pointer arg is removed by `add $4, %esp` before popa, so `regs`
 * itself points to the `ds` field (first member of the struct).
 *
 * Returning a value: set regs->eax before syscall_handler returns.
 * int80_stub runs `popa` which restores all registers from the save area,
 * so the value in regs->eax becomes the caller's EAX.
 */
typedef struct {
    uint32_t ds;
    uint32_t edi, esi, ebp, esp, ebx, edx, ecx, eax; /* pusha save area */
    uint32_t int_no, err_code;                        /* pushed by stub  */
    uint32_t eip, cs, eflags;                         /* pushed by CPU   */
    /* useresp, ss follow on ring-3 entry -- not in struct; iret uses them */
} syscall_regs_t;

/* -- Public API --------------------------------------------------------------
 *
 * Call order in kernel_main:
 *   idt_initialize();
 *   syscall_initialize();   ← must come after idt_initialize()
 *
 * syscall_initialize registers int $0x80 in the IDT with DPL=3 so that
 * ring-3 (user mode) code can invoke `int $0x80` without a GPF.
 */
void syscall_initialize(void);

/* SYS_WAIT option (EDX): return 1 at once instead of blocking if the child
 * is still running.  Lets the single-threaded WM reap terminal shells. */
#define WAIT_NOHANG  1

/* Give up the graphics surface if `pid` owns it (process exit path). */
void gfx_release_owner(uint32_t pid);

/* Kernel-side dispatcher.  Called from int80_stub via `push %esp; call …`.
 * Dispatch is on regs->eax (syscall number); return value is stored in
 * regs->eax before returning so int80_stub's `popa` delivers it to the
 * caller's EAX.
 */
void syscall_handler(syscall_regs_t *regs);

#endif /* _KERNEL_SYSCALL_H */
