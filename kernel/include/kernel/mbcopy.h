#ifndef _KERNEL_MBCOPY_H
#define _KERNEL_MBCOPY_H

#include <stdint.h>
#include <kernel/multiboot.h>

/*
 * mbcopy -- keep a private copy of the Multiboot boot information.
 *
 * GRUB puts the info struct, memory map, module list and module strings
 * wherever it likes (under UEFI that can be well above the first 4 MiB, and
 * the PMM may later hand those pages out).  kernel_main copies everything it
 * needs into .bss, while the boot-time identity map (16 MiB) still reaches
 * GRUB's copy, and uses only the copy afterwards.  The module *contents* are
 * not copied; they are reached through kmap() (ramdisk) or must lie in the
 * identity-mapped first 4 MiB (initrd).
 */

#define MBCOPY_MMAP_MAX  4096u    /* bytes of memory map kept   */
#define MBCOPY_MODS_MAX  8u       /* modules kept               */
#define MBCOPY_STR_MAX   1024u    /* bytes of module strings    */

/* The boot-time identity map reaches this far (boot.S); GRUB's info must be below it. */
#define MBCOPY_BOOT_MAP_LIMIT  (16u * 1024u * 1024u)

typedef struct {
    multiboot_info_t   info;
    uint8_t            mmap[MBCOPY_MMAP_MAX];
    multiboot_module_t mods[MBCOPY_MODS_MAX];
    char               strs[MBCOPY_STR_MAX];
} mbcopy_t;

/* Address translation hooks so the logic can run on the host: `rd` turns a
 * Multiboot physical address into a readable pointer; `addr_of` turns a
 * pointer into `dst` into the 32-bit value stored in the copied info.  The
 * kernel passes identity functions. */
typedef const void *(*mbcopy_rd_fn)(uint32_t phys);
typedef uint32_t    (*mbcopy_addr_fn)(const void *p);

/* Copy `src` (and what it points to) into `dst`, repointing dst->info.  The
 * memory map / module list are truncated to the buffer sizes (flags and
 * counts are adjusted to match).  Returns 0, or -1 if `src` is NULL. */
int mbcopy(const multiboot_info_t *src, mbcopy_t *dst,
           mbcopy_rd_fn rd, mbcopy_addr_fn addr_of);

/* 1 if [addr, addr+len) lies entirely below `limit`. */
static inline int mb_below(uint32_t addr, uint32_t len, uint32_t limit)
{
    return (uint64_t)addr + len <= limit;
}

#endif /* _KERNEL_MBCOPY_H */
