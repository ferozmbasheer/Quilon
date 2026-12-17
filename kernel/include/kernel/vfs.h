#ifndef _KERNEL_VFS_H
#define _KERNEL_VFS_H

#include <stdint.h>

/* -- Constants ------------------------------------------------------------ */

/*
 * VFS_NAME_MAX -- longest directory entry name the VFS reports.
 *
 * Was 12 (FAT16's 8.3 name).  Raised for ext2 (section 16.2), whose names run
 * to 255 characters -- 63 covers every realistic name without making
 * vfs_dirent_t too big to sit on a kernel stack or be copied out to user
 * space on every readdir.  Longer names are truncated by the driver, not
 * hidden.
 *
 * Changing this changes a user-space ABI: DIRENT_NAME_MAX in
 * user/libc/include/dirent.h must be kept identical, because SYS_READDIR
 * writes a vfs_dirent_t straight into a user buffer.
 */
#define VFS_NAME_MAX   63
#define VFS_PATH_MAX  128   /* maximum path length including NUL        */
#define VFS_MAX_FDS    32   /* maximum simultaneously open files (global table).
                             * Each graphical terminal holds 4 (two pipes) for
                             * its shell's lifetime, so 8 ran out at the second
                             * terminal -- raised to allow several at once. */
#define VFS_FD_BASE     3   /* first fd returned by vfs_open;
                               0-2 are reserved for stdin/stdout/stderr */

/* vfs_node_t.type values */
#define VFS_TYPE_FILE  0
#define VFS_TYPE_DIR   1

/* vfs_lseek whence constants */
#define VFS_SEEK_SET  0   /* seek from start of file   */
#define VFS_SEEK_CUR  1   /* seek from current position */
#define VFS_SEEK_END  2   /* seek from end of file      */

/*
 * vfs_stat_t -- minimal file metadata returned by vfs_stat().
 *
 * Layout must match the user-space stat_t in user/libc/include/sys/stat.h
 * exactly, because SYS_STAT writes this struct to a user-space pointer.
 */
typedef struct {
    uint32_t size;   /* file size in bytes (0 for directories) */
    uint8_t  type;   /* VFS_TYPE_FILE or VFS_TYPE_DIR          */
} vfs_stat_t;

/* Longest filesystem name string reported by vfs_fsinfo, including the NUL. */
#define VFS_FSNAME_MAX  8

/* Longest backing-device name reported by vfs_fsinfo, including the NUL. */
#define VFS_DEVNAME_MAX 8

/*
 * vfs_fsinfo_t -- which filesystem is mounted and its basic geometry
 * (section 16.2).
 *
 * Layout must match the user-space fsinfo_t in user/libc/include/unistd.h
 * exactly, because SYS_FSINFO writes this struct to a user-space pointer.
 *
 * `total_blocks` is 0 when the driver cannot report a volume size.
 */
typedef struct {
    char     type[VFS_FSNAME_MAX];  /* "ext2", "FAT16", "initrd" (NUL-term) */
    uint32_t block_size;            /* bytes per allocation unit            */
    uint32_t total_blocks;          /* volume size in those units, 0 = n/a  */
    uint32_t name_max;              /* longest name readdir can report      */
    char     dev[VFS_DEVNAME_MAX];  /* backing device: "ramdisk", "ata0",
                                     * "ata1", "initrd"; "" = not recorded  */
} vfs_fsinfo_t;

/* -- Types ---------------------------------------------------------------- */

/*
 * vfs_node_t -- open file state.
 *
 * An entry in the global file descriptor table.  The driver fills this in
 * during open(); the driver reads it back on read(), write(), and close().
 *
 * `inode` is opaque to the VFS layer: the FAT16 driver stores the starting
 * cluster number here.
 * `dir_sector` and `dir_entry_idx` let the FAT16 driver update the directory
 * entry (size, first_cluster) on write without re-scanning.  Other drivers
 * may leave them zero.
 * `offset` is maintained by the VFS layer and advanced on each read/write.
 */
typedef struct {
    uint32_t  inode;          /* driver-internal node identifier (e.g. cluster) */
    uint32_t  size;           /* file size in bytes                              */
    uint8_t   type;           /* VFS_TYPE_FILE or VFS_TYPE_DIR                   */
    uint8_t   in_use;         /* 1 = slot occupied, 0 = free                     */
    uint8_t   refs;           /* open-file-description refcount: per-process fd
                               * tables share a slot; vfs_close frees at 0        */
    uint32_t  offset;         /* current byte position for reads/writes          */
    uint32_t  dir_sector;     /* LBA of the sector holding this file's dir entry */
    uint8_t   dir_entry_idx;  /* index of the dir entry within that sector       */
    /* Pipe support (section 8.2) */
    uint8_t   is_pipe;        /* 1 = pipe fd, 0 = regular file fd                */
    uint8_t   pipe_write_end; /* 1 = write end, 0 = read end (when is_pipe = 1)  */
    uint8_t   pipe_idx;       /* index into pipe_pool[] (when is_pipe = 1)       */
    /* Socket support (section 15.1) */
    uint8_t   is_socket;      /* 1 = socket fd, 0 = not a socket                 */
    uint8_t   sock_type;      /* SOCK_STREAM / SOCK_DGRAM (when is_socket = 1)   */
    uint16_t  sock_lport;     /* local port (set by bind/connect)               */
    uint16_t  sock_rport;     /* remote port (set by connect)                   */
    uint32_t  sock_rip;       /* remote IPv4, host byte order (set by connect)  */
} vfs_node_t;

/*
 * vfs_dirent_t -- a directory entry as returned by vfs_readdir().
 */
typedef struct {
    char     name[VFS_NAME_MAX + 1];  /* NUL-terminated name, e.g. "FOO.TXT"    */
    uint32_t size;                    /* file size in bytes                       */
    uint8_t  type;                    /* VFS_TYPE_FILE or VFS_TYPE_DIR            */
} vfs_dirent_t;

/*
 * vfs_ops_t -- filesystem driver vtable.
 *
 * Registered once via vfs_mount().  The VFS layer calls these functions and
 * passes the opaque `ctx` pointer supplied to vfs_mount() on every call.
 *
 *   open:    Locate `path` in the filesystem.  Fill `*out` and return 0 on
 *            success; return -1 if not found.
 *   read:    Copy `size` bytes starting at byte `offset` of `node` into
 *            `buf`.  Return bytes actually read, or -1 on error.
 *   write:   Write `size` bytes from `buf` into `node` starting at `offset`.
 *            Extends the file and updates the directory entry if needed.
 *            Return bytes written, or -1 on error.  NULL = write unsupported.
 *   readdir: Return the `index`-th directory entry in `*out` (index starts
 *            at 0).  Return 0 on success, -1 at end-of-directory.
 *   close:   Release driver-side resources for this node.  May be a no-op.
 *   create:  Create a new empty file at `path`.  Return 0 on success, -1 on
 *            error (name invalid, disk full, already exists).  NULL = unsupported.
 *   remove:  Delete the file at `path`: free its cluster chain and mark its
 *            directory entry deleted.  Return 0 on success, -1 on error.
 *            NULL = unsupported.
 */
typedef struct {
    int  (*open)   (void *ctx, const char *path, vfs_node_t *out);
    int  (*read)   (void *ctx, vfs_node_t *node, uint32_t offset,
                    uint32_t size, uint8_t *buf);
    int  (*write)  (void *ctx, vfs_node_t *node, uint32_t offset,
                    uint32_t size, const uint8_t *buf);
    int  (*readdir)(void *ctx, const char *path, uint32_t index, vfs_dirent_t *out);
    void (*close)  (void *ctx, vfs_node_t *node);
    int  (*create) (void *ctx, const char *path);
    int  (*remove) (void *ctx, const char *path);
    /* Section 12.1 -- file metadata & directory ops */
    int  (*stat)   (void *ctx, const char *path, vfs_stat_t *out);
    int  (*mkdir)  (void *ctx, const char *path);
    int  (*rename) (void *ctx, const char *oldpath, const char *newpath);
    /* Section 16.2 -- report the filesystem type and geometry.
     * NULL = driver does not identify itself (vfs_fsinfo then fails). */
    int  (*fsinfo) (void *ctx, vfs_fsinfo_t *out);
} vfs_ops_t;

/* -- Public API ----------------------------------------------------------- */

/*
 * vfs_socket -- allocate a socket fd in the global fd table.
 *
 * `type` is SOCK_STREAM or SOCK_DGRAM.  Returns an fd (>= VFS_FD_BASE) on
 * success, -1 if the fd table is full.  The fd participates in the normal
 * read/write/close path: read/write are routed to the kernel TCP/UDP stack.
 * Kernel build only (returns -1 on the host).
 */
int  vfs_socket(int type);

/*
 * vfs_node_for_fd -- return the fd_table entry for `fd`, or NULL if invalid.
 *
 * Used by the socket syscalls to read/update per-socket fields (ports, peer).
 * Kernel build only.
 */
vfs_node_t *vfs_node_for_fd(int fd);

/*
 * vfs_ref -- add a reference to the open file `fd` (fork / dup2 / exec_redir
 * sharing).  Each reference is dropped by one vfs_close().  0 or -1 if invalid.
 */
int vfs_ref(int fd);

/* VFS lock introspection (REVIEW.md F) -- for host tests: is the lock held
 * right now, and how many times was it taken while already held (nested or
 * unbalanced use; always 0 in a correct build). */
int vfs_lock_is_held(void);
int vfs_lock_contentions(void);


/*
 * vfs_mount -- register a filesystem driver.
 *
 * `ops` and `ctx` must remain valid for the lifetime of the kernel.
 * Only one mounted filesystem is supported (single-mount design).
 * Calling vfs_mount() a second time replaces the previous mount.
 */
void vfs_mount(const vfs_ops_t *ops, void *ctx);

/* Record which device the current mount lives on (reported by vfs_fsinfo).
 * Call right after vfs_mount(), which clears it.  Truncated to
 * VFS_DEVNAME_MAX - 1 characters; NULL clears. */
void vfs_set_mount_dev(const char *dev);

/* Returns 1 if a filesystem is currently mounted, 0 otherwise. */
int  vfs_mounted(void);

/*
 * vfs_open -- open a file by path.
 *
 * Returns a file descriptor (>= VFS_FD_BASE) on success, -1 on failure
 * (no filesystem mounted, file not found, or fd table full).
 */
int  vfs_open(const char *path);

/*
 * vfs_read -- read up to `len` bytes from `fd` into `buf`.
 *
 * Advances the internal offset.  Returns bytes read (0 = EOF), -1 on error.
 */
int  vfs_read(int fd, void *buf, uint32_t len);

/*
 * vfs_readable -- bytes immediately readable from fd without blocking.
 *
 * For a pipe fd this is the number of queued bytes (0 if empty); for a regular
 * file it is the bytes remaining to EOF.  Returns -1 for an invalid fd.
 * Used by SYS_READ_NB to implement non-blocking reads for the WM event loop.
 */
int  vfs_readable(int fd);

/*
 * vfs_hung_up -- 1 if fd is a pipe whose writers have all closed and which
 * is drained (read() returns EOF without blocking), else 0.  SYS_WAIT_INPUT
 * reports such an fd as ready, as poll() does.
 */
int  vfs_hung_up(int fd);

/* vfs_close -- release a file descriptor.  Returns 0 or -1. */
int  vfs_close(int fd);

/*
 * vfs_write -- write up to `len` bytes from `buf` into `fd`.
 *
 * Advances the internal offset.  Extends the file if writing past EOF.
 * Returns bytes written, or -1 if the driver does not support writes.
 */
int  vfs_write(int fd, const void *buf, uint32_t len);

/*
 * vfs_create -- create a new empty file at `path`.
 *
 * Returns 0 on success, -1 on failure (no FS, unsupported, name invalid,
 * disk full, or the file already exists).
 */
int  vfs_create(const char *path);

/*
 * vfs_remove -- delete the file at `path`.
 *
 * Returns 0 on success, -1 on failure.
 */
int  vfs_remove(const char *path);

/*
 * vfs_readdir -- read the `index`-th directory entry into `*out`.
 *
 * Returns 0 on success, -1 on end-of-directory or error.
 * index = 0 is the first entry.
 */
int  vfs_readdir(uint32_t index, vfs_dirent_t *out);

/*
 * vfs_lseek -- reposition the read/write offset of an open file descriptor.
 *
 * whence:
 *   VFS_SEEK_SET (0): new offset = offset
 *   VFS_SEEK_CUR (1): new offset = current + offset
 *   VFS_SEEK_END (2): new offset = file_size + offset
 *
 * Returns the new absolute offset on success, -1 on error (invalid fd,
 * pipe fd, out-of-bounds offset, or unknown whence).
 */
int  vfs_lseek(int fd, int32_t offset, int whence);

/*
 * vfs_stat -- query metadata for the file or directory at `path`.
 *
 * Fills `out` with size and type.  Does not require an open fd.
 * Returns 0 on success, -1 if not found or driver has no stat support.
 */
int  vfs_stat(const char *path, vfs_stat_t *out);

/*
 * vfs_mkdir -- create a new empty directory at `path`.
 *
 * Returns 0 on success, -1 on failure (already exists, disk full, or
 * driver has no mkdir support).
 */
int  vfs_mkdir(const char *path);

/*
 * vfs_rename -- rename the file or directory at `oldpath` to `newpath`.
 *
 * Returns 0 on success, -1 on failure (not found, invalid names, or
 * driver has no rename support).
 */
int  vfs_rename(const char *oldpath, const char *newpath);

/*
 * vfs_chdir -- change the kernel working directory to `path`.
 *
 * If the filesystem has a stat op the path is validated as an existing
 * directory; otherwise the CWD string is updated unconditionally.
 * The CWD is kernel-global (shared by all processes in the current
 * single-mount design).  Returns 0 on success, -1 on failure.
 */
int  vfs_chdir(const char *path);

/*
 * vfs_getcwd -- copy the current working directory string into `buf`.
 *
 * At most `len`-1 bytes are copied; the result is always NUL-terminated.
 * Returns 0 on success, -1 if buf is NULL or len is 0.
 */
int  vfs_getcwd(char *buf, uint32_t len);

/*
 * vfs_set_cwd_provider -- make the working directory per-caller.  `fn` returns
 * a VFS_PATH_MAX-byte buffer holding the current process's normalised cwd (or
 * NULL to fall back to the global one).  Registered by process_init().
 */
void vfs_set_cwd_provider(char *(*fn)(void));

/*
 * vfs_fsinfo -- report the mounted filesystem's type and geometry.
 *
 * Returns 0 on success, -1 if nothing is mounted or the driver has no
 * fsinfo support.  Backs the `fs` shell command and SYS_FSINFO.
 */
int  vfs_fsinfo(vfs_fsinfo_t *out);

/*
 * vfs_pipe -- create an anonymous pipe and return two file descriptors.
 *
 * fds[0] is the read end; fds[1] is the write end.
 * Returns 0 on success, -1 on failure (fd table full or pipe pool full).
 *
 * Kernel build only: returns -1 in the host build.
 */
int  vfs_pipe(int fds[2]);

#endif /* _KERNEL_VFS_H */
