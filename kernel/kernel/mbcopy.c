/* mbcopy.c -- see kernel/include/kernel/mbcopy.h. */
#include <string.h>
#include <kernel/mbcopy.h>

int mbcopy(const multiboot_info_t *src, mbcopy_t *dst,
           mbcopy_rd_fn rd, mbcopy_addr_fn addr_of)
{
    if (!src || !dst) return -1;

    memcpy(&dst->info, src, sizeof(multiboot_info_t));

    /* Memory map: entries are variable-length (size field excludes itself). */
    if (src->flags & MULTIBOOT_FLAG_MMAP) {
        const uint8_t *m = (const uint8_t *)rd(src->mmap_addr);
        uint32_t len = src->mmap_length, kept = 0;
        while (kept + 4u <= len) {
            uint32_t esz;
            memcpy(&esz, m + kept, 4);
            uint32_t total = esz + 4u;
            if (kept + total > len || kept + total > MBCOPY_MMAP_MAX) break;
            kept += total;
        }
        memcpy(dst->mmap, m, kept);
        dst->info.mmap_length = kept;
        dst->info.mmap_addr   = addr_of(dst->mmap);
    }

    /* Modules and their strings. */
    if (src->flags & MULTIBOOT_FLAG_MODS) {
        const multiboot_module_t *ms =
            (const multiboot_module_t *)rd(src->mods_addr);
        uint32_t n = src->mods_count, used = 0;
        if (n > MBCOPY_MODS_MAX) n = MBCOPY_MODS_MAX;
        for (uint32_t i = 0; i < n; i++) {
            dst->mods[i] = ms[i];
            dst->mods[i].string = 0;
            if (ms[i].string) {
                const char *s = (const char *)rd(ms[i].string);
                uint32_t l = 0;
                while (s[l]) l++;
                if (used + l + 1u <= MBCOPY_STR_MAX) {
                    memcpy(dst->strs + used, s, l + 1u);
                    dst->mods[i].string = addr_of(dst->strs + used);
                    used += l + 1u;
                }
            }
        }
        dst->info.mods_count = n;
        dst->info.mods_addr  = addr_of(dst->mods);
    }
    return 0;
}
