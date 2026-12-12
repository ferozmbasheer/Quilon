#ifndef _KERNEL_RAMDISK_H
#define _KERNEL_RAMDISK_H
/*
 * ramdisk -- a block device over a memory range (ROADMAP3 19.2).
 *
 * GRUB loads the whole root image as a Multiboot module, so no disk driver is
 * needed on real hardware.  The ops have the same signature as
 * ata_sector_read/ata_sector_write, so ext2_probe/ext2_mount and fat16_mount
 * work on it unchanged.  Writes go to RAM and vanish at power-off.
 *
 * Module memory may lie above the 4 MiB identity map, so the kernel build
 * reaches it a page at a time through kmap(); the host build treats `base` as
 * a plain pointer.
 */
#include <stdint.h>
#include <stddef.h>

#define RAMDISK_SECTOR 512u

typedef struct {
    uintptr_t base;      /* physical address (kernel) / pointer (host tests) */
    uint32_t  size;      /* bytes                                            */
} ramdisk_t;

void ramdisk_init(ramdisk_t *rd, uintptr_t base, uint32_t size);
uint32_t ramdisk_sectors(const ramdisk_t *rd);

/* Same shape as ata_sector_read / ata_sector_write: 0 on success, -1 on error. */
int ramdisk_sector_read(void *ctx, uint32_t lba, void *buf);
int ramdisk_sector_write(void *ctx, uint32_t lba, const void *buf);

#endif
