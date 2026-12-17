/*
 * Quilon user-space libc -- unistd.h
 *
 * Thin wrappers around Quilon's int $0x80 system call interface.
 * Each function loads the syscall number into EAX, arguments into
 * EBX/ECX/EDX, fires int $0x80, and returns EAX.
 *
 * Actual asm stubs live in syscall.S.  This header provides C
 * declarations so that user programs can call them normally.
 *
 * Syscall numbers match kernel/include/kernel/syscall.h exactly.
 */

#ifndef _UNISTD_H
#define _UNISTD_H

#include <stddef.h>
#include <sys/types.h>

/* -- Syscall numbers (mirror kernel/include/kernel/syscall.h) ----------- */
#define SYS_WRITE     1
#define SYS_GETPID    2
#define SYS_EXIT      3
#define SYS_OPEN      4
#define SYS_READ      5
#define SYS_CLOSE     6
#define SYS_WAIT      7
#define SYS_EXEC      8
#define SYS_FORK      9
#define SYS_SBRK      10
#define SYS_SIGRETURN 11
#define SYS_READDIR   12
#define SYS_CREATE    13
#define SYS_REMOVE    14
#define SYS_GETTICKS  15
#define SYS_GETHZ     16
#define SYS_PIPE      17
#define SYS_PCI_READ  18  /* pci_read_u(bus,(slot<<8)|func,offset) -> dword */
#define SYS_NET_SEND   19  /* net_send(buf, len) -> 0 ok, -1 err            */
#define SYS_NET_RECV   20  /* net_recv(buf, maxlen) -> bytes, 0=none, -1=err */
#define SYS_NET_STATUS 21  /* net_status(mac6_buf) -> 1=ready, 0=not ready  */
#define SYS_NET_PING   22  /* net_ping(dst_ip) -> 1=reply, 0=timeout, -1   */
#define SYS_NET_DHCP   23  /* net_dhcp() -> 0=ok, -1=timeout               */
#define SYS_NET_GETIP  24  /* net_getip() -> host-order IP (0 if not set)  */
#define SYS_VBE_INFO   25  /* vbe_info_u(uint32_t out[3]) -> 1=active, 0=text */
#define SYS_STAT    26  /* stat(path, stat_t*) -> 0 or -1                   */
#define SYS_MKDIR   27  /* mkdir(path) -> 0 or -1                            */
#define SYS_CHDIR   28  /* chdir(path) -> 0 or -1                            */
#define SYS_GETCWD  29  /* getcwd(buf, len) -> 0 or -1                       */
#define SYS_LSEEK   30  /* lseek(fd, offset, whence) -> new position or -1  */
#define SYS_RENAME  31  /* rename(oldpath, newpath) -> 0 or -1               */
#define SYS_CLONE      32  /* clone(fn, stack, flags) -> tid or -1            */
#define SYS_MOUSE_READ 33  /* mouse_read(mouse_event_t *) -> 1 or -1          */
#define SYS_DUP2       34  /* dup2(oldfd, newfd) -> 0 or -1 (newfd: 0, 1, 2) */
#define SYS_GFX_INFO   40  /* gfx_info(gfx_info_t *out) -> 0 or -1           */
#define SYS_GFX_MAP    41  /* gfx_map() -> user VA of shadow buffer, or -1   */
#define SYS_GFX_FLUSH  42  /* gfx_flush() -> 0; shadow buf -> hw framebuffer */
#define SYS_PS         43  /* proc_list(proc_info_t *buf, int max) -> count   */
#define SYS_SOCKET     44  /* socket(domain, type, proto) -> fd or -1         */
#define SYS_BIND       45  /* bind(fd, port) -> 0 or -1                       */
#define SYS_CONNECT    46  /* connect(fd, ip, port) -> 0 or -1               */
#define SYS_SEND       47  /* send(fd, buf, len) -> bytes or -1              */
#define SYS_RECV       48  /* recv(fd, buf, len) -> bytes, 0=none, -1=err    */
#define SYS_LISTEN     49  /* listen(fd) -> 0 or -1                          */
#define SYS_ACCEPT     50  /* accept(fd) -> connected fd or -1              */

/* clone() flag bits */
#define CLONE_VM    0x0100  /* share address space (thread, not process)      */
#define CLONE_FS    0x0200  /* share cwd                                      */
#define CLONE_FILES 0x0400  /* share fd table                                 */

/* -- Well-known file descriptors ---------------------------------------- */
#define STDIN_FILENO  0
#define STDOUT_FILENO 1
#define STDERR_FILENO 2

/* -- File I/O ----------------------------------------------------------- */
int  write(int fd, const void *buf, int len);
int  read(int fd, void *buf, int len);
/* read_nonblock -- like read() but never blocks; returns bytes read (0 if none
 * ready), or -1 on error.  Used by the single-threaded WM event loop. */
int  read_nonblock(int fd, void *buf, int len);
int  open(const char *path);
int  close(int fd);
int  dup2(int oldfd, int newfd);  /* SYS_DUP2 -- redirect fd 0/1/2 to pipe */

/* -- Process control ---------------------------------------------------- */
int  getpid(void);
void exit(int code) __attribute__((noreturn));
int  exec(const char *path);
/* exec_redir -- exec `path` with the child's stdin/stdout set to in_fd/out_fd
 * (pipe fds), without redirecting the caller's own stdin/stdout.  Returns the
 * child PID or -1.  Used by the WM terminal so the WM keeps its own keyboard. */
int  exec_redir(const char *path, int in_fd, int out_fd);
int  fork(void);
int  wait(int pid, int *exit_code);
/* Non-blocking wait: 0 = reaped (exit code stored), 1 = still running,
 * -1 = no such child.  Only the parent (or its threads) may reap a child. */
int  wait_nohang(int pid, int *exit_code);
/* Free physical pages right now (SYS_MEMINFO) -- used by ktest leak checks. */
unsigned int free_pages(void);
/* clone(fn, stack, flags) -- create a kernel thread (SYS_CLONE).
 * fn    : user-space function where the thread begins executing.
 * stack : stack pointer (caller must allocate and set up the stack).
 * flags : CLONE_VM | CLONE_FS | CLONE_FILES for a normal thread.
 * Returns the new thread's PID on success, -1 on failure.           */
int  clone(void (*fn)(void), void *stack, int flags);

/* -- Heap control ------------------------------------------------------- */
void *sbrk(int increment);

/* -- Directory enumeration ---------------------------------------------- */
#include <dirent.h>
int readdir(unsigned int index, dirent_t *out);

/* -- Filesystem write operations ---------------------------------------- */
int create(const char *path);   /* SYS_CREATE -- create empty file, 0/-1 */
int fremove(const char *path);  /* SYS_REMOVE -- delete file, 0/-1       */
int unlink(const char *path);
int execvp(const char *file, char *const argv[]);   /* unsupported: -1/ENOSYS */   /* = fremove                             */

/* -- Pipe (section 8.2) ---------------------------------------------------- */
int pipe(int fds[2]);           /* SYS_PIPE -- create anonymous pipe, 0/-1 */

/* -- Timer ------------------------------------------------------------------ */
unsigned int getticks(void);    /* SYS_GETTICKS -- raw PIT tick counter   */
unsigned int gethz(void);       /* SYS_GETHZ    -- PIT frequency in Hz    */

/* -- PCI configuration space (section 10.1) -------------------------------- */
/* Read a 32-bit DWORD from PCI config space.
 * bus  : PCI bus number  (0–255)
 * slot : device slot     (0–31)
 * func : function number (0–7)
 * off  : byte offset (DWORD-aligned; low 2 bits ignored by hardware)
 * Returns: 32-bit config dword (vendor==0xFFFF -> no device in slot)         */
unsigned int pci_read_u(unsigned int bus, unsigned int slot,
                        unsigned int func, unsigned int off);

/* -- Network (section 10.2) ------------------------------------------------- */
int net_send(const void *buf, int len);
int net_recv(void *buf, int maxlen);
int net_status(unsigned char mac[6]);   /* returns 1 if NIC ready, 0 if not */
int net_ping(unsigned int dst_ip);      /* ICMP echo; 1=reply 0=timeout -1=err */
int net_dhcp(void);                     /* DHCP discover->ack; 0=ok -1=timeout  */
unsigned int net_getip(void);           /* current IPv4 addr (0 if not set)    */

/* -- VBE framebuffer query (section 10.4) ----------------------------------- */
/* Fills out[0]=width, out[1]=height, out[2]=bpp.
 * Returns 1 if VBE is active, 0 if in text mode.                             */
int vbe_info_u(unsigned int out[3]);

/* -- File metadata & directory ops (section 12.1) --------------------------- */

#define SEEK_SET  0   /* seek from start of file    */
#define SEEK_CUR  1   /* seek from current position */
#define SEEK_END  2   /* seek from end of file      */

#include <sys/stat.h>

int   lseek(int fd, int offset, int whence);  /* SYS_LSEEK */
int   stat(const char *path, stat_t *out);    /* SYS_STAT  */
int   mkdir(const char *path);                /* SYS_MKDIR */
int   chdir(const char *path);                /* SYS_CHDIR */
char *getcwd(char *buf, unsigned int len);    /* SYS_GETCWD -> buf or NULL */
int   rename(const char *oldpath,
             const char *newpath);            /* SYS_RENAME */

/* -- PS/2 Mouse (section 13) ------------------------------------------------ */

/* Mouse event structure -- filled by mouse_read(). */
typedef struct {
    int           x;        /* absolute cursor x in pixels */
    int           y;        /* absolute cursor y in pixels */
    unsigned char buttons;  /* bitmask: bit 0=left, bit 1=right, bit 2=middle */
    unsigned char pressed;  /* went down since the last mouse_read (18.2)    */
    unsigned char released; /* went up since the last mouse_read   (18.2)    */
    unsigned char _pad;
    int           wheel;    /* wheel notches since the last read, + = down   */
} mouse_event_t;           /* mirrors kernel/include/kernel/syscall.h       */

/* Query the current mouse position and button state, plus the button edges
 * and wheel motion since the previous call (which this call clears).
 * Returns 1 on success, -1 if out is NULL.               */
int mouse_read(mouse_event_t *out);

/* -- Waiting for input (ROADMAP3 18.1) --------------------------------------- */

/* wait_input -- sleep until input is ready, the timeout passes, or a signal
 * arrives.  Sources: fd 0 (keyboard, or the stdin pipe), the mouse (a packet
 * since the last mouse_read), and fds[0..nfds-1] (bytes to read, or a pipe
 * at EOF -- all its writers closed -- as poll() reports POLLHUP).  timeout_ms: 0 = poll, WAIT_INPUT_FOREVER = no limit.
 * Returns a mask of WAIT_INPUT_* bits (0 = timeout/signal), -1 on bad args.
 * Mirrors kernel/include/kernel/syscall.h. */
#define SYS_WAIT_INPUT      58
#define WAIT_INPUT_KBD      0x001u
#define WAIT_INPUT_MOUSE    0x002u
#define WAIT_INPUT_FD(i)    (0x100u << (i))
#define WAIT_INPUT_MAX_FDS  16
#define WAIT_INPUT_FOREVER  (-1)
int wait_input(int timeout_ms, const int *fds, int nfds);

/* poweroff -- switch the machine off.  Never returns.  SYS_POWEROFF (60). */
#define SYS_POWEROFF        60
void poweroff(void) __attribute__((noreturn));

/* gettime -- wall-clock time from the CMOS RTC as Unix seconds (UTC), or 0
 * if the clock can't be read.  SYS_GETTIME (61). */
#define SYS_GETTIME         61
unsigned int gettime(void);

#define MOUSE_BTN_LEFT   0x01
#define MOUSE_BTN_RIGHT  0x02
#define MOUSE_BTN_MIDDLE 0x04

/* -- Process listing -------------------------------------------------------- */

/* proc_info_t -- one entry filled by proc_list() (SYS_PS).
 * Mirrors kernel/include/kernel/syscall.h; name[] matches PROCESS_NAME_LEN. */
typedef struct {
    unsigned int pid;
    unsigned int parent_pid;
    unsigned int state;     /* 1=running 2=ready 3=blocked 4=zombie */
    char         name[16];
} proc_info_t;

/* Fill up to `max` entries describing the live processes.
 * Returns the number of entries written, or -1 on error.  */
int proc_list(proc_info_t *buf, int max);

/* -- Filesystem info (section 16.2) ----------------------------------------- */

/* fsinfo_t -- filled by fsinfo() (SYS_FSINFO).
 * Layout must match vfs_fsinfo_t in kernel/include/kernel/vfs.h exactly;
 * type[] matches VFS_FSNAME_MAX, dev[] VFS_DEVNAME_MAX.  total_blocks is 0 when unknown. */
typedef struct {
    char         type[8];       /* "ext2", "FAT16", "initrd" (NUL-terminated) */
    unsigned int block_size;    /* bytes per allocation unit                  */
    unsigned int total_blocks;  /* volume size in those units, 0 = unknown    */
    unsigned int name_max;      /* longest name readdir can report            */
    char         dev[8];        /* backing device: "ramdisk", "ata0", "ata1",
                                 * "initrd"; "" = not recorded                */
} fsinfo_t;

/* Report the mounted filesystem.  Returns 0 on success, -1 if none. */
int fsinfo(fsinfo_t *out);

/* Run a kernel demo by name, or list them when name is NULL (SYS_DEMO).
 * Returns 0, or -1 for an unknown demo.  Output appears on the kernel console. */
int demo(const char *name);

#endif /* _UNISTD_H */
