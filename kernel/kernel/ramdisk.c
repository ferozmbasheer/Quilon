/* ramdisk.c -- see kernel/include/kernel/ramdisk.h. */
#include <string.h>
#include <kernel/ramdisk.h>

#ifdef __is_kernel
#include <kernel/paging.h>
#endif

void ramdisk_init(ramdisk_t *rd, uintptr_t base, uint32_t size)
{
    rd->base = base;
    rd->size = size;
}

uint32_t ramdisk_sectors(const ramdisk_t *rd) { return rd->size / RAMDISK_SECTOR; }

/* Copy one sector between `buf` and the ramdisk; to_disk selects the direction. */
static int rd_copy(ramdisk_t *rd, uint32_t lba, void *buf, int to_disk)
{
    if (!rd || (uint64_t)lba * RAMDISK_SECTOR + RAMDISK_SECTOR > rd->size) return -1;
    uintptr_t addr = rd->base + (uintptr_t)lba * RAMDISK_SECTOR;
#ifdef __is_kernel
    /* A 512-byte sector never straddles a 4 KiB page (both are aligned). */
    uint32_t page = (uint32_t)addr & ~0xFFFu;
    uint8_t *m = (uint8_t *)kmap(page);
    if (!m) return -1;
    uint8_t *p = m + ((uint32_t)addr & 0xFFFu);
    if (to_disk) memcpy(p, buf, RAMDISK_SECTOR); else memcpy(buf, p, RAMDISK_SECTOR);
    kunmap(m);
#else
    uint8_t *p = (uint8_t *)addr;
    if (to_disk) memcpy(p, buf, RAMDISK_SECTOR); else memcpy(buf, p, RAMDISK_SECTOR);
#endif
    return 0;
}

int ramdisk_sector_read(void *ctx, uint32_t lba, void *buf)
{
    return rd_copy((ramdisk_t *)ctx, lba, buf, 0);
}

int ramdisk_sector_write(void *ctx, uint32_t lba, const void *buf)
{
    return rd_copy((ramdisk_t *)ctx, lba, (void *)buf, 1);
}
