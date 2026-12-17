/*
 * Quilon OS -- FAT16 Filesystem Driver
 *
 * FAT16 on-disk layout
 * --------------------
 *
 *   Sector 0:           Boot sector / BIOS Parameter Block (BPB)
 *   Sectors 1 … R-1:   Reserved (R = bpb.reserved_sectors)
 *   Sectors R … :      FAT table(s)  (bpb.num_fats copies, each sectors_per_fat long)
 *   Next region:        Root directory  (bpb.root_entry_count × 32-byte entries)
 *   Remaining:          Data clusters   (cluster 2 is the first usable cluster)
 *
 * Cluster addressing
 * ------------------
 *   A "cluster" is the allocation unit: sectors_per_cluster contiguous sectors.
 *   Cluster numbers in FAT entries and directory entries start at 2.
 *   LBA of cluster N = data_lba + (N - 2) × sectors_per_cluster
 *
 * FAT entry values
 * ----------------
 *   0x0000          free cluster
 *   0x0002–0xFFEF   next cluster in chain
 *   0xFFF8–0xFFFF   end-of-chain marker
 *
 * Testability
 * -----------
 *   All disk I/O is done through the fat16_ctx_t.sector_read callback, so
 *   unit tests can supply a RAM-backed reader without touching hardware.
 *
 * Limitations (intentional for a hobby OS)
 * -----------------------------------------
 *   • Only the root directory is searched (no subdirectory support).
 *   • No write support.
 *   • Long File Name (LFN) entries are silently skipped.
 *   • Filenames are compared case-insensitively (path is uppercased).
 */

#include <stdint.h>
#include <string.h>   /* memcmp, memcpy */
#include <kernel/fat16.h>
#include <kernel/vfs.h>

/* -- On-disk structures (packed to match the FAT specification exactly) --- */

typedef struct __attribute__((packed)) {
    uint8_t  jmp[3];              /* 0x00 Jump instruction (EB xx 90)     */
    char     oem[8];              /* 0x03 OEM name                        */
    uint16_t bytes_per_sector;    /* 0x0B Must be 512 for this driver     */
    uint8_t  sectors_per_cluster; /* 0x0D Cluster size in sectors         */
    uint16_t reserved_sectors;    /* 0x0E Sectors before the first FAT    */
    uint8_t  num_fats;            /* 0x10 Usually 2                       */
    uint16_t root_entry_count;    /* 0x11 Max root dir entries (FAT16)    */
    uint16_t total_sectors_16;    /* 0x13 Total sectors (0 if > 65535)    */
    uint8_t  media_type;          /* 0x15 0xF8 = fixed disk               */
    uint16_t sectors_per_fat;     /* 0x16 Sectors per FAT copy            */
    uint16_t sectors_per_track;   /* 0x18 For CHS geometry (ignored)      */
    uint16_t num_heads;           /* 0x1A For CHS geometry (ignored)      */
    uint32_t hidden_sectors;      /* 0x1C Sectors before this partition   */
    uint32_t total_sectors_32;    /* 0x20 Total sectors if > 65535        */
} fat16_bpb_t;

/*
 * FAT16 directory entry -- 32 bytes per entry.
 *
 * name[8] and ext[3] are space-padded uppercase ASCII (8.3 format).
 * first_cluster_hi is always 0 in FAT16 (non-zero only in FAT32).
 */
typedef struct __attribute__((packed)) {
    char     name[8];
    char     ext[3];
    uint8_t  attr;
    uint8_t  nt_reserved;
    uint8_t  crt_time_tenth;
    uint16_t crt_time;
    uint16_t crt_date;
    uint16_t last_access_date;
    uint16_t first_cluster_hi;
    uint16_t write_time;
    uint16_t write_date;
    uint16_t first_cluster;
    uint32_t file_size;
} fat16_dirent_t;

/* Directory entry attribute flags */
#define FAT_ATTR_VOLUME_ID  0x08
#define FAT_ATTR_DIRECTORY  0x10
#define FAT_ATTR_LFN        0x0F   /* all 4 low attr bits set = LFN entry */

/* FAT entry end-of-chain range */
#define FAT16_EOC  0xFFF8u

/* -- Forward declarations -------------------------------------------------- */
static uint16_t fat16_next_cluster(fat16_ctx_t *fs, uint16_t cluster);

/* -- Shared sector buffers ------------------------------------------------- */
/*
 * sector_buf:  metadata I/O -- FAT table reads/writes and root-directory
 *              sector reads/writes.
 * data_buf:    data-cluster read-modify-write in fat16_write().
 *
 * Using two buffers prevents fat16_alloc_cluster() (which reads a FAT sector
 * into sector_buf) from clobbering an in-progress data-sector modification.
 * Safe for a single-task, non-preemptive kernel.
 */
static uint8_t sector_buf[512];
static uint8_t data_buf[512];

/* -- Internal helpers ------------------------------------------------------ */

/*
 * fat16_write_fat_entry -- set the FAT entry for `cluster` to `value`.
 *
 * Performs a read-modify-write on the FAT sector containing the entry.
 * Uses sector_buf.  Returns 0 on success, -1 on I/O error.
 */
static int fat16_write_fat_entry(fat16_ctx_t *fs,
                                  uint16_t cluster, uint16_t value)
{
    if (!fs->sector_write) return -1;

    uint32_t fat_offset = (uint32_t)cluster * 2;
    uint32_t fat_sector = fs->fat_lba + fat_offset / 512;
    uint32_t entry_off  = fat_offset % 512;

    if (fs->sector_read(fs->ctx, fat_sector, sector_buf) < 0) return -1;
    sector_buf[entry_off]     = (uint8_t)(value & 0xFF);
    sector_buf[entry_off + 1] = (uint8_t)(value >> 8);
    if (fs->sector_write(fs->ctx, fat_sector, sector_buf) < 0) return -1;
    return 0;
}

/*
 * fat16_alloc_cluster -- find a free FAT entry, mark it end-of-chain (0xFFFF),
 *                       and return the cluster number.
 *
 * Returns a cluster number >= 2 on success, 0 on disk-full or I/O error.
 * Uses sector_buf.
 */
static uint16_t fat16_alloc_cluster(fat16_ctx_t *fs)
{
    if (!fs->sector_write) return 0;

    /* Each 512-byte FAT sector holds 256 two-byte entries. */
    int entries_per_sector = (int)(512 / 2);

    for (uint32_t sec = 0; sec < fs->sectors_per_fat; sec++) {
        if (fs->sector_read(fs->ctx, fs->fat_lba + sec, sector_buf) < 0)
            return 0;

        for (int i = 0; i < entries_per_sector; i++) {
            uint16_t cluster = (uint16_t)(sec * (uint32_t)entries_per_sector + i);
            if (cluster < 2) continue;   /* entries 0 and 1 are reserved */

            uint16_t entry = (uint16_t)( (uint16_t)sector_buf[i * 2]
                                       | ((uint16_t)sector_buf[i * 2 + 1] << 8) );
            if (entry == 0x0000) {
                /* Mark as end-of-chain and write back */
                sector_buf[i * 2]     = 0xFF;
                sector_buf[i * 2 + 1] = 0xFF;
                if (fs->sector_write(fs->ctx, fs->fat_lba + sec, sector_buf) < 0)
                    return 0;
                return cluster;
            }
        }
    }
    return 0;   /* disk full */
}

/*
 * fat16_free_chain -- walk the FAT chain from `first_cluster` and mark every
 *                    entry as free (0x0000).  Used by fat16_remove().
 *
 * Uses sector_buf.  Returns 0 on success, -1 on error.
 */
static int fat16_free_chain(fat16_ctx_t *fs, uint16_t first_cluster)
{
    uint16_t cluster = first_cluster;
    while (cluster >= 2 && cluster < (uint16_t)FAT16_EOC) {
        uint16_t next = fat16_next_cluster(fs, cluster);   /* reads sector_buf */
        if (fat16_write_fat_entry(fs, cluster, 0x0000) < 0)
            return -1;
        cluster = next;
    }
    return 0;
}

/*
 * fat16_update_dirent -- update the directory entry at `dir_sector`[`idx`]
 *                       with the new file size and (optionally) first_cluster.
 *
 * Pass first_cluster = 0 to leave the existing cluster field unchanged.
 * Uses sector_buf.  Returns 0 on success, -1 on error.
 */
static int fat16_update_dirent(fat16_ctx_t *fs,
                                uint32_t dir_sector, uint8_t idx,
                                uint32_t new_size, uint16_t new_first_cluster)
{
    if (!fs->sector_write) return -1;
    if (fs->sector_read(fs->ctx, dir_sector, sector_buf) < 0) return -1;

    fat16_dirent_t *dir = (fat16_dirent_t *)(void *)sector_buf;
    dir[idx].file_size = new_size;
    if (new_first_cluster != 0)
        dir[idx].first_cluster = new_first_cluster;

    if (fs->sector_write(fs->ctx, dir_sector, sector_buf) < 0) return -1;
    return 0;
}

/*
 * fat16_next_cluster -- look up the FAT entry for `cluster`.
 *
 * Returns the next cluster number (2..0xFFF7), FAT16_EOC (>= 0xFFF8) for
 * end-of-chain, or 0 on read error.
 */
static uint16_t fat16_next_cluster(fat16_ctx_t *fs, uint16_t cluster)
{
    uint32_t fat_offset = (uint32_t)cluster * 2;
    uint32_t fat_sector = fs->fat_lba + fat_offset / 512;
    uint32_t entry_off  = fat_offset % 512;

    if (fs->sector_read(fs->ctx, fat_sector, sector_buf) < 0)
        return 0;

    uint16_t next = (uint16_t)( (uint16_t)sector_buf[entry_off] |
                                ((uint16_t)sector_buf[entry_off + 1] << 8) );
    return next;
}

/*
 * fat16_cluster_lba -- first sector LBA for data cluster `cluster` (>= 2).
 */
static uint32_t fat16_cluster_lba(fat16_ctx_t *fs, uint16_t cluster)
{
    return fs->data_lba + (uint32_t)(cluster - 2) * fs->sectors_per_cluster;
}

/*
 * path_to_83 -- convert a path string to a space-padded uppercase 8.3 name.
 *
 * Writes exactly 8 bytes to out_name and 3 bytes to out_ext (no NUL).
 * Returns 0 on success, -1 if the name is empty, too long, or has multiple dots.
 */
static int fat_bad_char(char c)
{
    static const char bad[] = "/\\\"*+,:;<=>?[]|";
    for (const char *b = bad; *b; b++)
        if (*b == c) return 1;
    return 0;
}

static int path_to_83(const char *path, char out_name[8], char out_ext[3])
{
    /* Strip leading '/' */
    if (*path == '/') path++;

    for (int i = 0; i < 8; i++) out_name[i] = ' ';
    for (int i = 0; i < 3; i++) out_ext[i]  = ' ';

    int ni = 0, ei = 0, in_ext = 0;

    for (; *path; path++) {
        char c = *path;
        /* '/' (a path leaf never contains one), control chars and the
         * characters FAT forbids in short names. */
        if ((unsigned char)c < 0x20 || c == 0x7F || fat_bad_char(c))
            return -1;
        if (c >= 'a' && c <= 'z') c = (char)(c - 32);  /* to uppercase */

        if (c == '.') {
            if (in_ext) return -1;  /* multiple dots not allowed */
            in_ext = 1;
            continue;
        }

        if (!in_ext) {
            if (ni >= 8) return -1;
            out_name[ni++] = c;
        } else {
            if (ei >= 3) return -1;
            out_ext[ei++] = c;
        }
    }

    return (ni > 0) ? 0 : -1;
}

/*
 * is_valid_entry -- return 1 if this directory entry represents a real file
 * or directory that should be visible to the caller.
 */
static int is_valid_entry(const fat16_dirent_t *e)
{
    uint8_t first = (uint8_t)e->name[0];
    if (first == 0x00) return -1;   /* end of directory (signal via -1) */
    if (first == 0xE5) return 0;    /* deleted entry */
    if (e->attr == FAT_ATTR_LFN)    return 0;   /* long file name helper */
    if (e->attr & FAT_ATTR_VOLUME_ID) return 0; /* volume label */
    return 1;
}

/* -- Directory search with subdirectory support --------------------------- *
 * dir_cl == 0 is the fixed root area; otherwise a cluster chain.  Uses
 * sector_buf (also clobbered by fat16_next_cluster, so the chain is advanced
 * only after a cluster's sectors have been scanned).  On a hit, *ent is a copy
 * of the entry and *lba / *idx say where it lives (for size write-back). */
static int fat16_dir_find(fat16_ctx_t *fs, uint16_t dir_cl,
                          const char name83[8], const char ext83[3],
                          fat16_dirent_t *ent, uint32_t *lba, uint8_t *idx)
{
    const int ppe = 512 / (int)sizeof(fat16_dirent_t);
    uint32_t nsec;
    uint16_t cl = dir_cl;

    if (dir_cl == 0)
        nsec = ((uint32_t)fs->root_entry_count * 32u + 511u) / 512u;
    else
        nsec = fs->sectors_per_cluster;

    for (;;) {
        for (uint32_t sec = 0; sec < nsec; sec++) {
            uint32_t l = (dir_cl == 0) ? fs->root_dir_lba + sec
                                       : fat16_cluster_lba(fs, cl) + sec;
            if (fs->sector_read(fs->ctx, l, sector_buf) < 0) return -1;
            fat16_dirent_t *dir = (fat16_dirent_t *)(void *)sector_buf;
            for (int i = 0; i < ppe; i++) {
                int v = is_valid_entry(&dir[i]);
                if (v < 0) return -1;            /* end of directory */
                if (v == 0) continue;
                if (memcmp(dir[i].name, name83, 8) == 0 &&
                    memcmp(dir[i].ext,  ext83,  3) == 0) {
                    *ent = dir[i]; *lba = l; *idx = (uint8_t)i;
                    return 0;
                }
            }
        }
        if (dir_cl == 0) return -1;
        cl = fat16_next_cluster(fs, cl);
        if (cl < 2 || cl >= 0xFFF8) return -1;
    }
}

/* Resolve "/a/b/c.ext" to its directory entry.  Returns 0 on success, -1 if
 * missing or a non-final component is not a directory, 1 for the root itself. */
static int fat16_resolve(fat16_ctx_t *fs, const char *path,
                         fat16_dirent_t *ent, uint32_t *lba, uint8_t *idx)
{
    uint16_t dir = 0;
    const char *p = path;
    while (*p == '/') p++;
    if (!*p) return 1;
    for (;;) {
        char comp[16];
        int n = 0;
        while (*p && *p != '/') {
            if (n >= 15) return -1;
            comp[n++] = *p++;
        }
        comp[n] = '\0';
        while (*p == '/') p++;
        char name83[8], ext83[3];
        if (path_to_83(comp, name83, ext83) < 0) return -1;
        if (fat16_dir_find(fs, dir, name83, ext83, ent, lba, idx) < 0) return -1;
        if (!*p) return 0;
        if (!(ent->attr & FAT_ATTR_DIRECTORY) || ent->first_cluster == 0) return -1;
        dir = ent->first_cluster;
    }
}

/* -- VFS driver functions -------------------------------------------------- */

static int fat16_open(void *ctx, const char *path, vfs_node_t *out)
{
    fat16_ctx_t *fs = (fat16_ctx_t *)ctx;
    fat16_dirent_t e;
    uint32_t lba;
    uint8_t  idx;

    if (fat16_resolve(fs, path, &e, &lba, &idx) != 0)
        return -1;

    out->inode         = e.first_cluster;
    out->size          = e.file_size;
    out->type          = (e.attr & FAT_ATTR_DIRECTORY) ? VFS_TYPE_DIR : VFS_TYPE_FILE;
    out->in_use        = 1;
    out->offset        = 0;
    out->dir_sector    = lba;
    out->dir_entry_idx = idx;
    return 0;
}

/*
 * fat16_read -- read `size` bytes from `node` starting at byte `offset`.
 *
 * Navigation:
 *   1. Walk the cluster chain from node->inode to find the cluster that
 *      contains byte `offset`.
 *   2. Read sector by sector within and across clusters until `size`
 *      bytes have been copied.
 *
 * Returns bytes read, or -1 on I/O error.
 */
static int fat16_read(void *ctx, vfs_node_t *node, uint32_t offset,
                      uint32_t size, uint8_t *buf)
{
    fat16_ctx_t *fs = (fat16_ctx_t *)ctx;

    if (size == 0) return 0;

    /* Clamp to file size -- do not read past end of file */
    if (offset >= node->size) return 0;
    if (size > node->size - offset) size = node->size - offset;

    uint32_t cluster_size =
        (uint32_t)fs->sectors_per_cluster * fs->bytes_per_sector;

    /* Walk the cluster chain to the one that holds byte `offset` */
    uint32_t start_cluster_idx = offset / cluster_size;
    uint16_t cluster = (uint16_t)node->inode;

    for (uint32_t i = 0; i < start_cluster_idx; i++) {
        uint16_t next = fat16_next_cluster(fs, cluster);
        if (next < 2 || next >= (uint16_t)FAT16_EOC) return 0;
        cluster = next;
    }

    uint32_t bytes_read = 0;
    uint32_t pos = offset;   /* absolute byte position within the file */

    while (bytes_read < size) {
        if (cluster < 2 || cluster >= (uint16_t)FAT16_EOC) break;

        uint32_t cur_cluster_idx = pos / cluster_size;
        uint32_t byte_in_cluster = pos - cur_cluster_idx * cluster_size;
        uint32_t sec_in_cluster  = byte_in_cluster / fs->bytes_per_sector;
        uint32_t byte_in_sector  = byte_in_cluster % fs->bytes_per_sector;

        uint32_t lba = fat16_cluster_lba(fs, cluster) + sec_in_cluster;
        if (fs->sector_read(fs->ctx, lba, sector_buf) < 0)
            return (bytes_read > 0) ? (int)bytes_read : -1;

        /* Copy as many bytes as fit in the rest of this sector */
        uint32_t avail   = fs->bytes_per_sector - byte_in_sector;
        uint32_t to_copy = size - bytes_read;
        if (to_copy > avail) to_copy = avail;

        memcpy(buf + bytes_read, sector_buf + byte_in_sector, to_copy);

        bytes_read += to_copy;
        pos        += to_copy;

        /* Did we cross a cluster boundary? */
        if (pos / cluster_size != cur_cluster_idx) {
            uint16_t next = fat16_next_cluster(fs, cluster);
            if (next < 2 || next >= (uint16_t)FAT16_EOC) break;
            cluster = next;
        }
    }

    return (int)bytes_read;
}

/*
 * fat16_readdir -- return the `index`-th valid directory entry at `path`.
 *
 * path "/" (or empty) -> lists the FAT16 root directory.
 * path "DIRNAME"      -> finds that entry in root, then lists its cluster.
 *                        If first_cluster == 0 the directory is empty.
 * Returns 0 on success, -1 on end-of-directory or I/O error.
 */
static int fat16_readdir(void *ctx, const char *path, uint32_t index,
                          vfs_dirent_t *out)
{
    fat16_ctx_t *fs = (fat16_ctx_t *)ctx;

    int list_root = (!path || path[0] == '\0' ||
                     (path[0] == '/' && path[1] == '\0'));

    if (!list_root) {
        fat16_dirent_t e;
        uint32_t lba;
        uint8_t  idx;
        if (fat16_resolve(fs, path, &e, &lba, &idx) != 0) return -1;
        if (!(e.attr & FAT_ATTR_DIRECTORY) || e.first_cluster == 0) return -1;

        const int ppe = 512 / (int)sizeof(fat16_dirent_t);
        uint32_t count = 0;
        uint16_t cl = e.first_cluster;
        for (;;) {
            for (uint32_t sec = 0; sec < fs->sectors_per_cluster; sec++) {
                if (fs->sector_read(fs->ctx, fat16_cluster_lba(fs, cl) + sec, sector_buf) < 0)
                    return -1;
                fat16_dirent_t *dir = (fat16_dirent_t *)(void *)sector_buf;
                for (int i = 0; i < ppe; i++) {
                    int v = is_valid_entry(&dir[i]);
                    if (v < 0) return -1;
                    if (v == 0 || dir[i].name[0] == '.') continue;   /* skip . and .. */
                    if (count == index) {
                        int oi = 0;
                        for (int k = 0; k < 8 && dir[i].name[k] != ' '; k++)
                            out->name[oi++] = dir[i].name[k];
                        if (dir[i].ext[0] != ' ') {
                            out->name[oi++] = '.';
                            for (int k = 0; k < 3 && dir[i].ext[k] != ' '; k++)
                                out->name[oi++] = dir[i].ext[k];
                        }
                        out->name[oi] = '\0';
                        out->size = dir[i].file_size;
                        out->type = (dir[i].attr & FAT_ATTR_DIRECTORY) ? VFS_TYPE_DIR : VFS_TYPE_FILE;
                        return 0;
                    }
                    count++;
                }
            }
            cl = fat16_next_cluster(fs, cl);
            if (cl < 2 || cl >= 0xFFF8) return -1;
        }
    }

    /* -- Root directory listing (original behaviour) ---------------------- */
    uint32_t root_sectors =
        ((uint32_t)fs->root_entry_count * 32u + 511u) / 512u;
    uint32_t count = 0;

    for (uint32_t sec = 0; sec < root_sectors; sec++) {
        if (fs->sector_read(fs->ctx, fs->root_dir_lba + sec, sector_buf) < 0)
            return -1;

        fat16_dirent_t *dir = (fat16_dirent_t *)(void *)sector_buf;
        int ppe = 512 / (int)sizeof(fat16_dirent_t);

        for (int i = 0; i < ppe; i++) {
            int v = is_valid_entry(&dir[i]);
            if (v < 0) return -1;   /* end of directory */
            if (v == 0) continue;

            if (count == index) {
                /* Build a human-readable "NAME.EXT" string */
                int oi = 0;
                for (int k = 0; k < 8 && dir[i].name[k] != ' '; k++)
                    out->name[oi++] = dir[i].name[k];
                if (dir[i].ext[0] != ' ') {
                    out->name[oi++] = '.';
                    for (int k = 0; k < 3 && dir[i].ext[k] != ' '; k++)
                        out->name[oi++] = dir[i].ext[k];
                }
                out->name[oi] = '\0';
                out->size = dir[i].file_size;
                out->type = (dir[i].attr & FAT_ATTR_DIRECTORY)
                              ? VFS_TYPE_DIR : VFS_TYPE_FILE;
                return 0;
            }
            count++;
        }
    }

    return -1;
}

/*
 * fat16_write -- write `size` bytes from `buf` into `node` starting at byte
 *               `offset`.
 *
 * Behaviour:
 *   • offset must be <= node->size (no sparse-file gaps).
 *   • Existing clusters are reused; new clusters are allocated and chained
 *     when the write extends past the last cluster.
 *   • For a freshly created file with inode == 0, the first cluster is
 *     allocated here and the directory entry's first_cluster field is updated.
 *   • The directory entry's file_size is updated whenever the write extends
 *     the file.
 *   • Write order: FAT chain first, data second, directory entry last.
 *     On a crash between these steps the old directory entry still points to
 *     valid (old) data.
 *
 * Returns bytes written, 0 if nothing was written, -1 on error.
 * Uses sector_buf for FAT/dir-entry operations and data_buf for data sectors.
 */
static int fat16_write(void *ctx, vfs_node_t *node, uint32_t offset,
                       uint32_t size, const uint8_t *buf)
{
    fat16_ctx_t *fs = (fat16_ctx_t *)ctx;

    if (!fs->sector_write) return -1;
    if (!buf || size == 0) return 0;
    if (offset > node->size) return -1;   /* gaps not supported */

    uint32_t cluster_size =
        (uint32_t)fs->sectors_per_cluster * fs->bytes_per_sector;

    /* -- If the file has no clusters yet, allocate the first one ----------- */
    if (node->inode == 0) {
        uint16_t first = fat16_alloc_cluster(fs);
        if (first == 0) return -1;   /* disk full */

        /* Update the in-memory node and the on-disk directory entry. */
        node->inode = first;
        if (fat16_update_dirent(fs, node->dir_sector,
                                node->dir_entry_idx, 0, first) < 0) {
            fat16_write_fat_entry(fs, first, 0x0000);   /* rollback */
            node->inode = 0;
            return -1;
        }
    }

    /* -- Walk the FAT chain to the cluster containing byte `offset` -------- */
    uint32_t start_cluster_idx = offset / cluster_size;
    uint16_t cluster     = (uint16_t)node->inode;
    uint16_t prev_cluster = 0;

    for (uint32_t i = 0; i < start_cluster_idx; i++) {
        uint16_t next = fat16_next_cluster(fs, cluster);
        if (next < 2 || next >= (uint16_t)FAT16_EOC) {
            /* File ended before reaching `offset` -- allocate and chain. */
            uint16_t nc = fat16_alloc_cluster(fs);
            if (nc == 0) return 0;   /* disk full, wrote nothing */
            if (fat16_write_fat_entry(fs, cluster, nc) < 0) {
                fat16_write_fat_entry(fs, nc, 0x0000);
                return 0;
            }
            cluster = nc;
        } else {
            prev_cluster = cluster;
            cluster = next;
        }
        (void)prev_cluster;
    }

    /* -- Write loop: sector by sector ------------------------------------- */
    uint32_t bytes_written = 0;
    uint32_t pos = offset;

    while (bytes_written < size) {
        /* If we've walked off the end of the chain, extend it. */
        if (cluster < 2 || cluster >= (uint16_t)FAT16_EOC) {
            uint16_t nc = fat16_alloc_cluster(fs);
            if (nc == 0) break;   /* disk full */
            /* chain: the cluster we just consumed -> new cluster */
            if (fat16_write_fat_entry(fs,
                    (uint16_t)(pos > 0 ?
                        fat16_next_cluster(fs, (uint16_t)node->inode) :
                        (uint16_t)node->inode),
                    nc) < 0) {
                fat16_write_fat_entry(fs, nc, 0x0000);
                break;
            }
            cluster = nc;
        }

        uint32_t cur_cluster_idx = pos / cluster_size;
        uint32_t byte_in_cluster = pos - cur_cluster_idx * cluster_size;
        uint32_t sec_in_cluster  = byte_in_cluster / fs->bytes_per_sector;
        uint32_t byte_in_sector  = byte_in_cluster % fs->bytes_per_sector;

        uint32_t lba = fat16_cluster_lba(fs, cluster) + sec_in_cluster;

        /* Read-modify-write: preserve bytes not covered by this write. */
        if (fs->sector_read(fs->ctx, lba, data_buf) < 0) break;

        uint32_t avail   = fs->bytes_per_sector - byte_in_sector;
        uint32_t to_copy = size - bytes_written;
        if (to_copy > avail) to_copy = avail;

        memcpy(data_buf + byte_in_sector, buf + bytes_written, to_copy);

        if (fs->sector_write(fs->ctx, lba, data_buf) < 0) break;

        bytes_written += to_copy;
        pos           += to_copy;

        /* Advance to the next cluster when we cross a cluster boundary. */
        if (pos / cluster_size != cur_cluster_idx) {
            uint16_t next = fat16_next_cluster(fs, cluster);
            cluster = next;   /* may be EOC; the loop guard handles that */
        }
    }

    /* -- Update file size in the directory entry if the file grew ----------- */
    uint32_t new_end = offset + bytes_written;
    if (new_end > node->size) {
        node->size = new_end;
        fat16_update_dirent(fs, node->dir_sector,
                            node->dir_entry_idx, new_end, 0);
    }

    return (int)bytes_written;
}

/* -- Directory helpers for create / remove / mkdir / rename ----------------- */

/* Zero every sector of data cluster `cl`.  Uses data_buf. */
static int fat16_zero_cluster(fat16_ctx_t *fs, uint16_t cl)
{
    memset(data_buf, 0, sizeof(data_buf));
    for (uint32_t s = 0; s < fs->sectors_per_cluster; s++)
        if (fs->sector_write(fs->ctx, fat16_cluster_lba(fs, cl) + s, data_buf) < 0)
            return -1;
    return 0;
}

/*
 * fat16_split_parent -- split "/a/b/leaf" into the cluster of directory
 * "/a/b" (0 = root) and the 8.3 form of "leaf".  Returns 0, or -1 if the
 * parent does not exist / is not a directory (or has no cluster yet), or the
 * leaf is not a valid short name.  Uses sector_buf.
 */
static int fat16_split_parent(fat16_ctx_t *fs, const char *path,
                              uint16_t *parent_cl,
                              char name83[8], char ext83[3])
{
    size_t len = strlen(path);
    while (len > 1 && path[len - 1] == '/') len--;      /* trailing slashes */
    size_t slash = len;
    while (slash > 0 && path[slash - 1] != '/') slash--;
    /* leaf = path[slash..len), parent = path[0..slash) */
    char leaf[16];
    size_t ll = len - slash;
    if (ll == 0 || ll >= sizeof(leaf)) return -1;
    memcpy(leaf, path + slash, ll);
    leaf[ll] = '\0';
    if (path_to_83(leaf, name83, ext83) < 0) return -1;

    char parent[96];
    if (slash >= sizeof(parent)) return -1;
    memcpy(parent, path, slash);
    parent[slash] = '\0';

    *parent_cl = 0;
    fat16_dirent_t e; uint32_t lba; uint8_t idx;
    int r = fat16_resolve(fs, parent, &e, &lba, &idx);
    if (r == 1) return 0;                               /* the root */
    if (r != 0) return -1;
    if (!(e.attr & FAT_ATTR_DIRECTORY) || e.first_cluster < 2) return -1;
    *parent_cl = e.first_cluster;
    return 0;
}

/*
 * fat16_dir_alloc_slot -- locate a free (0x00 / 0xE5) entry in directory
 * `dir_cl` (0 = root), extending a full subdirectory by one zeroed cluster.
 * On success *lba / *idx name the slot.  The root cannot grow: -1 if full.
 * Clobbers sector_buf and data_buf.
 */
static int fat16_dir_alloc_slot(fat16_ctx_t *fs, uint16_t dir_cl,
                                uint32_t *lba, uint8_t *idx)
{
    const int ppe = 512 / (int)sizeof(fat16_dirent_t);
    uint32_t nsec = (dir_cl == 0)
        ? ((uint32_t)fs->root_entry_count * 32u + 511u) / 512u
        : fs->sectors_per_cluster;
    uint16_t cl = dir_cl;

    for (;;) {
        for (uint32_t sec = 0; sec < nsec; sec++) {
            uint32_t l = (dir_cl == 0) ? fs->root_dir_lba + sec
                                       : fat16_cluster_lba(fs, cl) + sec;
            if (fs->sector_read(fs->ctx, l, sector_buf) < 0) return -1;
            fat16_dirent_t *dir = (fat16_dirent_t *)(void *)sector_buf;
            for (int i = 0; i < ppe; i++) {
                uint8_t first = (uint8_t)dir[i].name[0];
                if (first == 0x00 || first == 0xE5) {
                    *lba = l; *idx = (uint8_t)i;
                    return 0;
                }
            }
        }
        if (dir_cl == 0) return -1;                     /* root is full */
        uint16_t next = fat16_next_cluster(fs, cl);
        if (next < 2 || next >= 0xFFF8) {               /* end: extend */
            uint16_t n = fat16_alloc_cluster(fs);
            if (n == 0) return -1;
            if (fat16_zero_cluster(fs, n) < 0 ||
                fat16_write_fat_entry(fs, cl, n) < 0) {
                fat16_write_fat_entry(fs, n, 0x0000);
                return -1;
            }
            *lba = fat16_cluster_lba(fs, n); *idx = 0;
            return 0;
        }
        cl = next;
    }
}

/* Store a new entry in the slot at lba/idx.  Uses sector_buf. */
static int fat16_put_dirent(fat16_ctx_t *fs, uint32_t lba, uint8_t idx,
                            const char name83[8], const char ext83[3],
                            uint8_t attr, uint16_t first_cluster)
{
    if (fs->sector_read(fs->ctx, lba, sector_buf) < 0) return -1;
    fat16_dirent_t *dir = (fat16_dirent_t *)(void *)sector_buf;
    memset(&dir[idx], 0, sizeof(fat16_dirent_t));
    memcpy(dir[idx].name, name83, 8);
    memcpy(dir[idx].ext,  ext83,  3);
    dir[idx].attr          = attr;
    dir[idx].first_cluster = first_cluster;
    dir[idx].file_size     = 0;
    return fs->sector_write(fs->ctx, lba, sector_buf) < 0 ? -1 : 0;
}

/* 1 if subdirectory `cl` holds no entries besides "." and "..". */
static int fat16_dir_is_empty(fat16_ctx_t *fs, uint16_t cl)
{
    const int ppe = 512 / (int)sizeof(fat16_dirent_t);
    while (cl >= 2 && cl < 0xFFF8) {
        for (uint32_t sec = 0; sec < fs->sectors_per_cluster; sec++) {
            if (fs->sector_read(fs->ctx, fat16_cluster_lba(fs, cl) + sec, sector_buf) < 0)
                return 0;
            fat16_dirent_t *dir = (fat16_dirent_t *)(void *)sector_buf;
            for (int i = 0; i < ppe; i++) {
                int v = is_valid_entry(&dir[i]);
                if (v < 0) return 1;
                if (v == 0 || dir[i].name[0] == '.') continue;
                return 0;
            }
        }
        cl = fat16_next_cluster(fs, cl);
    }
    return 1;
}

/* Shared by create and mkdir: new entry `name` in the parent of `path`. */
static int fat16_make_entry(fat16_ctx_t *fs, const char *path, int is_dir)
{
    if (!fs->sector_write) return -1;
    char name83[8], ext83[3];
    uint16_t parent;
    if (fat16_split_parent(fs, path, &parent, name83, ext83) < 0) return -1;

    fat16_dirent_t e; uint32_t lba; uint8_t idx;
    if (fat16_dir_find(fs, parent, name83, ext83, &e, &lba, &idx) == 0)
        return -1;                                      /* already exists */

    uint16_t cl = fat16_alloc_cluster(fs);
    if (cl == 0) return -1;                             /* disk full */

    if (is_dir) {
        /* "." and ".." in the new directory's first sector. */
        if (fat16_zero_cluster(fs, cl) < 0) goto fail;
        fat16_dirent_t *d = (fat16_dirent_t *)(void *)data_buf;
        memset(data_buf, 0, sizeof(data_buf));
        memset(d[0].name, ' ', 8); memset(d[0].ext, ' ', 3);
        memset(d[1].name, ' ', 8); memset(d[1].ext, ' ', 3);
        d[0].name[0] = '.';
        d[1].name[0] = '.'; d[1].name[1] = '.';
        d[0].attr = d[1].attr = FAT_ATTR_DIRECTORY;
        d[0].first_cluster = cl;
        d[1].first_cluster = parent;
        if (fs->sector_write(fs->ctx, fat16_cluster_lba(fs, cl), data_buf) < 0)
            goto fail;
    }

    if (fat16_dir_alloc_slot(fs, parent, &lba, &idx) < 0) goto fail;
    if (fat16_put_dirent(fs, lba, idx, name83, ext83,
                         is_dir ? FAT_ATTR_DIRECTORY : 0x20, cl) < 0)
        goto fail;
    return 0;
fail:
    fat16_write_fat_entry(fs, cl, 0x0000);              /* roll back */
    return -1;
}

/*
 * fat16_create -- create a new empty file at `path` in the root directory.
 *
 * Steps:
 *   1. Convert path to 8.3 name.
 *   2. Verify the name does not already exist.
 *   3. Allocate one cluster (the file's initial first_cluster; size = 0).
 *   4. Find a free root directory entry (first byte 0x00 or 0xE5).
 *   5. Write the entry: name, ext, attr = 0x20 (archive), first_cluster, size=0.
 *
 * Returns 0 on success, -1 on error.
 * Uses sector_buf.
 */
static int fat16_create(void *ctx, const char *path)
{
    return fat16_make_entry((fat16_ctx_t *)ctx, path, 0);
}

/*
 * fat16_remove -- delete the file at `path`.
 *
 * Steps:
 *   1. Find the directory entry.
 *   2. Walk and free the entire FAT cluster chain.
 *   3. Mark the directory entry as deleted (first byte = 0xE5).
 *
 * Returns 0 on success, -1 if the file is not found or I/O fails.
 * Uses sector_buf.
 */
static int fat16_remove(void *ctx, const char *path)
{
    fat16_ctx_t *fs = (fat16_ctx_t *)ctx;
    if (!fs->sector_write) return -1;

    char name83[8], ext83[3];
    uint16_t parent;
    if (fat16_split_parent(fs, path, &parent, name83, ext83) < 0) return -1;

    fat16_dirent_t e; uint32_t lba; uint8_t idx;
    if (fat16_dir_find(fs, parent, name83, ext83, &e, &lba, &idx) < 0) return -1;

    if ((e.attr & FAT_ATTR_DIRECTORY) && e.first_cluster >= 2 &&
        !fat16_dir_is_empty(fs, e.first_cluster))
        return -1;                                      /* rmdir of non-empty dir */

    fat16_free_chain(fs, e.first_cluster);              /* clobbers sector_buf */

    if (fs->sector_read(fs->ctx, lba, sector_buf) < 0) return -1;
    ((fat16_dirent_t *)(void *)sector_buf)[idx].name[0] = (char)0xE5;
    return fs->sector_write(fs->ctx, lba, sector_buf) < 0 ? -1 : 0;
}

/*
 * fat16_stat -- return metadata for the file/directory at `path`.
 *
 * Scans the root directory; "/" is handled as a special case (root dir).
 * Returns 0 and fills `out` on success, -1 if not found.
 */
static int fat16_stat(void *ctx, const char *path, vfs_stat_t *out)
{
    fat16_ctx_t *fs = (fat16_ctx_t *)ctx;

    /* "/" is always the root directory */
    if (path[0] == '/' && path[1] == '\0') {
        out->size = 0;
        out->type = VFS_TYPE_DIR;
        return 0;
    }

    fat16_dirent_t e;
    uint32_t lba;
    uint8_t  idx;
    if (fat16_resolve(fs, path, &e, &lba, &idx) != 0) return -1;
    out->size = e.file_size;
    out->type = (e.attr & FAT_ATTR_DIRECTORY) ? VFS_TYPE_DIR : VFS_TYPE_FILE;
    return 0;
}

/*
 * fat16_mkdir -- create a directory (in the root or any subdirectory): one
 * zeroed cluster holding "." and ".." entries.
 *
 * Returns 0 on success, -1 on duplicate name, disk full, or I/O error.
 */
static int fat16_mkdir(void *ctx, const char *path)
{
    return fat16_make_entry((fat16_ctx_t *)ctx, path, 1);
}

/*
 * fat16_rename -- rename the file or directory at `oldpath` to `newpath`.
 *
 * Finds the old directory entry and updates the name/ext fields in-place.
 * Returns -1 if the old name is not found, the new name already exists,
 * or an I/O error occurs.
 */
static int fat16_rename(void *ctx, const char *oldpath, const char *newpath)
{
    fat16_ctx_t *fs = (fat16_ctx_t *)ctx;
    if (!fs->sector_write) return -1;

    char old83[8], oldext83[3], new83[8], newext83[3];
    uint16_t op, np;
    if (fat16_split_parent(fs, oldpath, &op, old83, oldext83) < 0) return -1;
    if (fat16_split_parent(fs, newpath, &np, new83, newext83) < 0) return -1;
    if (op != np) return -1;                            /* across directories */

    fat16_dirent_t e; uint32_t lba; uint8_t idx;
    if (fat16_dir_find(fs, op, new83, newext83, &e, &lba, &idx) == 0)
        return -1;                                      /* destination exists */
    if (fat16_dir_find(fs, op, old83, oldext83, &e, &lba, &idx) < 0)
        return -1;                                      /* source missing */

    if (fs->sector_read(fs->ctx, lba, sector_buf) < 0) return -1;
    fat16_dirent_t *dir = (fat16_dirent_t *)(void *)sector_buf;
    memcpy(dir[idx].name, new83, 8);
    memcpy(dir[idx].ext, newext83, 3);
    return fs->sector_write(fs->ctx, lba, sector_buf) < 0 ? -1 : 0;
}

static void fat16_close(void *ctx, vfs_node_t *node)
{
    (void)ctx;
    (void)node;
    /* FAT16 has no per-file kernel state to release */
}

/* -- VFS operations table -------------------------------------------------- */

/*
 * fat16_fsinfo -- report the filesystem type and geometry (section 16.2).
 *
 * The reported "block" is a cluster, FAT16's allocation unit, so the numbers
 * mean the same thing as the ext2 driver's blocks.
 */
static int fat16_fsinfo(void *ctx, vfs_fsinfo_t *out)
{
    fat16_ctx_t *fs = (fat16_ctx_t *)ctx;
    if (!fs || !out) return -1;

    const char *name = "FAT16";
    uint32_t    i    = 0;
    while (name[i] && i < VFS_FSNAME_MAX - 1) { out->type[i] = name[i]; i++; }
    out->type[i] = '\0';

    uint32_t cluster_bytes =
        (uint32_t)fs->bytes_per_sector * fs->sectors_per_cluster;

    out->block_size   = cluster_bytes;
    out->total_blocks = (cluster_bytes && fs->sectors_per_cluster)
                          ? fs->total_sectors / fs->sectors_per_cluster
                          : 0;
    /* FAT16 8.3 names are always short, whatever the VFS limit allows. */
    out->name_max     = 12;
    return 0;
}

const vfs_ops_t fat16_vfs_ops = {
    .open    = fat16_open,
    .read    = fat16_read,
    .write   = fat16_write,
    .readdir = fat16_readdir,
    .close   = fat16_close,
    .create  = fat16_create,
    .remove  = fat16_remove,
    .stat    = fat16_stat,
    .mkdir   = fat16_mkdir,
    .rename  = fat16_rename,
    .fsinfo  = fat16_fsinfo,
};

/* -- Public API ------------------------------------------------------------ */

int fat16_mount(fat16_ctx_t *fs)
{
    /* Read the boot sector */
    if (fs->sector_read(fs->ctx, 0, sector_buf) < 0)
        return -1;

    /* Verify the 0x55 0xAA signature at bytes 510–511 */
    if (sector_buf[510] != 0x55 || sector_buf[511] != 0xAA)
        return -1;

    /* Parse the BPB -- it starts at byte 0 of the boot sector */
    fat16_bpb_t *bpb = (fat16_bpb_t *)(void *)sector_buf;

    fs->bytes_per_sector    = bpb->bytes_per_sector;
    fs->sectors_per_cluster = bpb->sectors_per_cluster;
    fs->reserved_sectors    = bpb->reserved_sectors;
    fs->num_fats            = bpb->num_fats;
    fs->root_entry_count    = bpb->root_entry_count;
    fs->sectors_per_fat     = bpb->sectors_per_fat;

    /* Volume size: total_sectors_16 is zero on volumes above 65535 sectors,
     * where the 32-bit field carries it instead (section 16.2, for fsinfo). */
    fs->total_sectors       = bpb->total_sectors_16
                                ? (uint32_t)bpb->total_sectors_16
                                : bpb->total_sectors_32;

    /* Derive key LBA addresses */
    fs->fat_lba      = fs->reserved_sectors;
    fs->root_dir_lba = fs->fat_lba +
                       (uint32_t)fs->num_fats * fs->sectors_per_fat;
    fs->data_lba     = fs->root_dir_lba +
                       ((uint32_t)fs->root_entry_count * 32u + 511u) / 512u;

    return 0;
}
