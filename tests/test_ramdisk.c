/*
 * Quilon OS -- ramdisk unit tests (ROADMAP3 19.2).
 *
 * The ramdisk is a block device over a memory range with the same signature as
 * ata_sector_read/write.  Checked here: sector addressing and bounds, write
 * persistence, and that fat16_mount() / the VFS work on top of it unchanged.
 */
#include "framework.h"

#include <string.h>
#include <stdint.h>
#include <kernel/ramdisk.h>
#include <kernel/fat16.h>
#include <kernel/vfs.h>

#define DISK_SECTORS 10
static uint8_t disk[DISK_SECTORS * 512];

static void build_image(void)
{
    memset(disk, 0, sizeof(disk));

    /* -- Sector 0: Boot sector / BPB -- */
    uint8_t *b = disk;
    /* JMP short + NOP */
    b[0x00] = 0xEB; b[0x01] = 0x58; b[0x02] = 0x90;
    /* OEM name */
    b[0x03] = 'Q'; b[0x04] = 'U'; b[0x05] = 'I'; b[0x06] = 'L';
    b[0x07] = 'O'; b[0x08] = 'N'; b[0x09] = ' '; b[0x0A] = ' ';
    /* bytes_per_sector = 512 = 0x0200 (little-endian) */
    b[0x0B] = 0x00; b[0x0C] = 0x02;
    /* sectors_per_cluster = 1 */
    b[0x0D] = 0x01;
    /* reserved_sectors = 1 */
    b[0x0E] = 0x01; b[0x0F] = 0x00;
    /* num_fats = 1 */
    b[0x10] = 0x01;
    /* root_entry_count = 16 */
    b[0x11] = 0x10; b[0x12] = 0x00;
    /* total_sectors_16 = 10 */
    b[0x13] = 0x0A; b[0x14] = 0x00;
    /* media_type = 0xF8 (fixed disk) */
    b[0x15] = 0xF8;
    /* sectors_per_fat = 1 */
    b[0x16] = 0x01; b[0x17] = 0x00;
    /* sectors_per_track = 63 */
    b[0x18] = 0x3F; b[0x19] = 0x00;
    /* num_heads = 255 */
    b[0x1A] = 0xFF; b[0x1B] = 0x00;
    /* hidden_sectors = 0, total_sectors_32 = 0: already zeroed */
    /* Boot signature */
    b[0x1FE] = 0x55; b[0x1FF] = 0xAA;

    /* -- Sector 1: FAT -- */
    uint8_t *fat = disk + 512;
    /* entry[0]: 0xFFF8 media descriptor copy */
    fat[0] = 0xF8; fat[1] = 0xFF;
    /* entry[1]: 0xFFFF reserved */
    fat[2] = 0xFF; fat[3] = 0xFF;
    /* entry[2]: 0xFFFF end-of-chain (HELLO.TXT) */
    fat[4] = 0xFF; fat[5] = 0xFF;
    /* entry[3]: 0xFFFF end-of-chain (WORLD.TXT) */
    fat[6] = 0xFF; fat[7] = 0xFF;

    /* -- Sector 2: Root directory -- */
    uint8_t *root = disk + 2 * 512;

    /* Entry 0: HELLO.TXT, cluster=2, size=13
     * FAT dirent layout:
     *   [0..7]   name (space-padded)
     *   [8..10]  ext
     *   [11]     attr
     *   [12..25] reserved/time/date fields
     *   [26..27] first_cluster (little-endian)
     *   [28..31] file_size     (little-endian)
     */
    memcpy(root +  0, "HELLO   ", 8);
    memcpy(root +  8, "TXT",      3);
    root[11] = 0x20;                     /* archive attribute */
    root[26] = 0x02; root[27] = 0x00;   /* first_cluster = 2 */
    root[28] = 0x0D;                     /* file_size = 13    */

    /* Entry 1: WORLD.TXT, cluster=3, size=12 (at byte offset 32) */
    memcpy(root + 32, "WORLD   ", 8);
    memcpy(root + 40, "TXT",      3);
    root[43] = 0x20;
    root[58] = 0x03; root[59] = 0x00;   /* first_cluster = 3 */
    root[60] = 0x0C;                     /* file_size = 12    */

    /* Entry 2 (byte offset 64): 0x00 = end of directory */
    root[64] = 0x00;

    /* -- Sector 3: cluster 2 data (HELLO.TXT content) -- */
    memcpy(disk + 3 * 512, "Hello, World!", 13);

    /* -- Sector 4: cluster 3 data (WORLD.TXT content) -- */
    memcpy(disk + 4 * 512, "Hello World!", 12);
}


static void test_sectors(void)
{
    static uint8_t mem[8 * 512];
    for (unsigned i = 0; i < sizeof mem; i++) mem[i] = (uint8_t)(i / 512 * 16 + i % 7);
    ramdisk_t rd;
    ramdisk_init(&rd, (uintptr_t)mem, sizeof mem);
    ASSERT_EQ(ramdisk_sectors(&rd), 8u, "sector count");

    uint8_t buf[512];
    ASSERT_EQ(ramdisk_sector_read(&rd, 3, buf), 0, "read sector 3");
    ASSERT(memcmp(buf, mem + 3 * 512, 512) == 0, "sector 3 contents");
    ASSERT_EQ(ramdisk_sector_read(&rd, 8, buf), -1, "read past the end fails");
    ASSERT_EQ(ramdisk_sector_read(&rd, 0xFFFFFFFFu, buf), -1, "huge lba fails (no overflow)");

    uint8_t before4 = mem[4 * 512 + 511], before6 = mem[6 * 512];
    memset(buf, 0xAB, sizeof buf);
    ASSERT_EQ(ramdisk_sector_write(&rd, 5, buf), 0, "write sector 5");
    ASSERT(memcmp(mem + 5 * 512, buf, 512) == 0, "write landed in memory");
    uint8_t back[512];
    ramdisk_sector_read(&rd, 5, back);
    ASSERT(memcmp(back, buf, 512) == 0, "write then read round-trips");
    ASSERT(mem[4 * 512 + 511] == before4 && mem[6 * 512] == before6,
           "neighbouring sectors untouched");
    ASSERT_EQ(ramdisk_sector_write(&rd, 8, buf), -1, "write past the end fails");
}

static void test_mount_fat16(void)
{
    build_image();
    ramdisk_t rd;
    ramdisk_init(&rd, (uintptr_t)disk, sizeof disk);
    fat16_ctx_t fs;
    memset(&fs, 0, sizeof fs);
    fs.sector_read  = ramdisk_sector_read;
    fs.sector_write = ramdisk_sector_write;
    fs.ctx          = &rd;
    ASSERT_EQ(fat16_mount(&fs), 0, "fat16_mount on a ramdisk");

    vfs_node_t node;
    ASSERT_EQ(fat16_vfs_ops.open(&fs, "HELLO.TXT", &node), 0, "open HELLO.TXT");
    char buf[16] = {0};
    ASSERT(fat16_vfs_ops.read(&fs, &node, 0, 5, (uint8_t *)buf) == 5 && memcmp(buf, "Hello", 5) == 0,
           "read HELLO.TXT through the ramdisk");

    /* FAT16 stays writable in RAM. */
    ASSERT_EQ(fat16_vfs_ops.create(&fs, "RAMTEST.TXT"), 0, "create on a ramdisk");
    ASSERT_EQ(fat16_vfs_ops.open(&fs, "RAMTEST.TXT", &node), 0, "open the new file");
    ASSERT_EQ(fat16_vfs_ops.write(&fs, &node, 0, 3, (const uint8_t *)"abc"), 3, "write on a ramdisk");
    ASSERT_EQ(fat16_vfs_ops.open(&fs, "RAMTEST.TXT", &node), 0, "reopen");
    ASSERT(fat16_vfs_ops.read(&fs, &node, 0, 3, (uint8_t *)buf) == 3 && memcmp(buf, "abc", 3) == 0,
           "written data reads back");
}

int main(void)
{
    RUN_SUITE(test_sectors);
    RUN_SUITE(test_mount_fat16);
    TEST_SUMMARY();
}
