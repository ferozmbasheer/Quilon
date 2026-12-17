/*
 * Quilon OS -- mbcopy unit tests (ROADMAP3 Open Gaps, gap 4): the kernel keeps
 * a private copy of GRUB's Multiboot info (memory map, modules, strings).
 *
 * "Physical memory" is an arena; a physical address is an offset into it.  The
 * copy's own addresses are reported as offsets into the destination struct.
 */
#include "framework.h"

#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <kernel/mbcopy.h>

static uint8_t arena[0x4000];
static mbcopy_t dst;

static const void *rd(uint32_t phys) { return arena + phys; }
static uint32_t addr_of(const void *p) { return (uint32_t)((const uint8_t *)p - (const uint8_t *)&dst); }

static void put_mmap(uint8_t *p, uint64_t addr, uint64_t len, uint32_t type)
{
    uint32_t size = 20;                       /* excludes the size field itself */
    memcpy(p, &size, 4);
    memcpy(p + 4, &addr, 8);
    memcpy(p + 12, &len, 8);
    memcpy(p + 20, &type, 4);
}

static multiboot_info_t *build(void)
{
    memset(arena, 0, sizeof(arena));
    memset(&dst, 0xAA, sizeof(dst));
    multiboot_info_t *mbi = (multiboot_info_t *)(void *)(arena + 0x100);
    memset(mbi, 0, sizeof(*mbi));
    mbi->flags = MULTIBOOT_FLAG_MMAP | MULTIBOOT_FLAG_MODS;
    mbi->mmap_addr = 0x1000;
    mbi->mmap_length = 48;
    put_mmap(arena + 0x1000, 0, 0x9F000, 1);
    put_mmap(arena + 0x1000 + 24, 0x100000, 0x7F00000, 1);
    mbi->mods_addr = 0x2000;
    mbi->mods_count = 2;
    multiboot_module_t *m = (multiboot_module_t *)(void *)(arena + 0x2000);
    m[0].mod_start = 0x29c000; m[0].mod_end = 0x29e000; m[0].string = 0x3000;
    m[1].mod_start = 0x29e000; m[1].mod_end = 0x69e000; m[1].string = 0x3040;
    memcpy(arena + 0x3000, "/boot/initrd.img initrd", 24);
    memcpy(arena + 0x3040, "/boot/root.img root", 20);
    return mbi;
}

static void test_copies_everything(void)
{
    multiboot_info_t *mbi = build();
    ASSERT_EQ(mbcopy(mbi, &dst, rd, addr_of), 0, "mbcopy succeeds");
    ASSERT_EQ(dst.info.flags, mbi->flags, "flags copied");
    ASSERT_EQ(dst.info.mmap_length, 48u, "memory map length");
    ASSERT_EQ(dst.info.mmap_addr, (uint32_t)offsetof(mbcopy_t, mmap), "mmap repointed");
    ASSERT(memcmp(dst.mmap, arena + 0x1000, 48) == 0, "memory map bytes copied");
    ASSERT_EQ(dst.info.mods_count, 2u, "module count");
    ASSERT_EQ(dst.info.mods_addr, (uint32_t)offsetof(mbcopy_t, mods), "module list repointed");
    ASSERT_EQ(dst.mods[1].mod_start, 0x29e000u, "module range kept (contents are not copied)");
    ASSERT_EQ(dst.mods[1].mod_end, 0x69e000u, "module end kept");
    ASSERT(strcmp((char *)&dst + dst.mods[0].string, "/boot/initrd.img initrd") == 0, "string 0 copied + repointed");
    ASSERT(strcmp((char *)&dst + dst.mods[1].string, "/boot/root.img root") == 0, "string 1 copied + repointed");
}

static void test_survives_source_being_overwritten(void)
{
    multiboot_info_t *mbi = build();
    mbcopy(mbi, &dst, rd, addr_of);
    memset(arena, 0xEE, sizeof(arena));       /* the PMM reuses GRUB's pages */
    ASSERT_EQ(dst.info.mods_count, 2u, "info intact");
    ASSERT(strcmp((char *)&dst + dst.mods[0].string, "/boot/initrd.img initrd") == 0, "strings intact");
    ASSERT_EQ(dst.mods[0].mod_start, 0x29c000u, "modules intact");
}

static void test_truncation(void)
{
    multiboot_info_t *mbi = build();
    mbi->mods_count = 20;                     /* more than MBCOPY_MODS_MAX */
    mbi->mmap_length = 48;
    mbcopy(mbi, &dst, rd, addr_of);
    ASSERT_EQ(dst.info.mods_count, MBCOPY_MODS_MAX, "module list truncated to the buffer");

    mbi = build();
    mbi->mmap_length = 30;                    /* second entry cut off */
    mbcopy(mbi, &dst, rd, addr_of);
    ASSERT_EQ(dst.info.mmap_length, 24u, "a partial memory-map entry is dropped");

    mbi = build();
    mbi->mmap_length = 20000;                 /* garbage length: never over-read the buffer */
    mbcopy(mbi, &dst, rd, addr_of);
    ASSERT(dst.info.mmap_length <= MBCOPY_MMAP_MAX, "memory map never exceeds the buffer");
}

static void test_missing_parts(void)
{
    multiboot_info_t *mbi = build();
    mbi->flags = 0;
    ASSERT_EQ(mbcopy(mbi, &dst, rd, addr_of), 0, "no mmap / modules is fine");
    ASSERT_EQ(dst.info.flags, 0u, "flags stay clear");
    ASSERT_EQ(mbcopy(NULL, &dst, rd, addr_of), -1, "NULL source is refused");

    mbi = build();
    ((multiboot_module_t *)(void *)(arena + 0x2000))[0].string = 0;
    mbcopy(mbi, &dst, rd, addr_of);
    ASSERT_EQ(dst.mods[0].string, 0u, "a module without a string stays without");
}

static void test_below(void)
{
    ASSERT(mb_below(0x100000, 0x1000, MBCOPY_BOOT_MAP_LIMIT), "low range is inside the boot map");
    ASSERT(mb_below(MBCOPY_BOOT_MAP_LIMIT - 0x1000, 0x1000, MBCOPY_BOOT_MAP_LIMIT), "ends exactly at the limit");
    ASSERT(!mb_below(MBCOPY_BOOT_MAP_LIMIT - 0x1000, 0x1001, MBCOPY_BOOT_MAP_LIMIT), "one byte past the limit");
    ASSERT(!mb_below(0xFFFFF000u, 0x2000, MBCOPY_BOOT_MAP_LIMIT), "no 32-bit wrap");
}

int main(void)
{
    RUN_SUITE(test_copies_everything);
    RUN_SUITE(test_survives_source_being_overwritten);
    RUN_SUITE(test_truncation);
    RUN_SUITE(test_missing_parts);
    RUN_SUITE(test_below);
    TEST_SUMMARY();
}
