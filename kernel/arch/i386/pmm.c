#include <stdint.h>
#include <string.h>
#include <stdio.h>

#include <kernel/pmm.h>
#include <kernel/multiboot.h>
#include <kernel/paging.h>
#include <kernel/spinlock.h>

/* -- Bitmap --------------------------------------------------------------- */
/* One bit per 4 KiB page for the first 1 GiB of physical memory.
 * 1 GiB / 4 KiB = 262 144 pages -> bitmap is 32 KiB, stored in .bss.
 * Bit = 1 -> page is used/reserved.  Bit = 0 -> page is free.
 *
 * The cap is deliberate: the kernel heap and these tables live in .bss, and
 * the kernel image + the pages the paging code needs must all fit in the
 * identity-mapped first 4 MiB.  Covering 4 GiB cost ~1 MiB more .bss and
 * left only ~26 free low pages.  RAM above 1 GiB is simply not used.       */

#define MAX_PAGES   (0x40000u)            /* 1 GiB / 4 KiB               */
#define BITMAP_WORDS (MAX_PAGES / 32u)    /* 32 pages per uint32_t word  */

static uint32_t bitmap[BITMAP_WORDS];
static uint32_t free_pages = 0;

/* Protects bitmap and free_pages against concurrent access from multiple
 * CPUs (SMP section 10.5).  Initialised statically so it is ready before
 * any kernel code runs.                                                    */
static spinlock_t pmm_lock = SPINLOCK_INIT;

/* -- Reference counts (section 9.3 -- CoW) -------------------------------- */
/* One byte per physical page.  Starts at 1 on alloc; pmm_ref_page
 * increments it; pmm_free_page decrements it and only releases the
 * page when the count reaches 0.  max refcount per page: 255. */
static uint8_t refcount[MAX_PAGES];

/* Linker-defined symbols -- use their *addresses*, not their contents. */
extern uint32_t kernel_start;
extern uint32_t kernel_end;

/* -- Bitmap primitives ----------------------------------------------------- */

static inline void page_set(uint32_t page)
{
    bitmap[page / 32] |= (1u << (page % 32));
}

static inline void page_clear(uint32_t page)
{
    bitmap[page / 32] &= ~(1u << (page % 32));
}

static inline int page_test(uint32_t page)
{
    if (page >= MAX_PAGES)
        return 0;   /* beyond the managed range: not an allocated page */
    return (bitmap[page / 32] >> (page % 32)) & 1u;
}

/* -- Range helpers --------------------------------------------------------- */

static void pmm_free_range(uint32_t base, uint32_t length)
{
    uint32_t first = base / PAGE_SIZE;
    uint32_t last  = (base + length) / PAGE_SIZE;   /* exclusive */
    for (uint32_t p = first; p < last && p < MAX_PAGES; p++) {
        if (page_test(p)) {
            page_clear(p);
            free_pages++;
        }
    }
}

static void pmm_reserve_range(uint32_t base, uint32_t length)
{
    /* Round base down, round end up -- never leave a partial page free. */
    uint32_t first = base / PAGE_SIZE;
    uint32_t last  = (base + length + PAGE_SIZE - 1) / PAGE_SIZE;
    for (uint32_t p = first; p < last && p < MAX_PAGES; p++) {
        if (!page_test(p)) {
            page_set(p);
            free_pages--;
        }
    }
}

/* -- Public API ------------------------------------------------------------ */

void pmm_initialize(void *multiboot_info)
{
    multiboot_info_t *mbi = (multiboot_info_t *)multiboot_info;

    /* Start with every page marked used; we'll free what GRUB says is safe. */
    memset(bitmap, 0xFF, sizeof(bitmap));
    free_pages = 0;

    if (mbi->flags & MULTIBOOT_FLAG_MMAP) {
        /* Walk the variable-length memory map provided by GRUB. */
        uintptr_t pos = (uintptr_t)mbi->mmap_addr;
        uintptr_t end = pos + mbi->mmap_length;

        while (pos < end) {
            multiboot_mmap_entry_t *e = (multiboot_mmap_entry_t *)pos;

            if (e->type == MULTIBOOT_MEMORY_AVAILABLE && e->addr < 0x100000000ULL) {
                uint32_t base = (uint32_t)e->addr;
                uint64_t len  = e->len;
                /* Clamp to the 32-bit address space boundary. */
                if (e->addr + len > 0x100000000ULL)
                    len = 0x100000000ULL - e->addr;
                pmm_free_range(base, (uint32_t)len);
            }

            pos += e->size + sizeof(e->size);   /* advance past this entry */
        }
    } else if (mbi->flags & MULTIBOOT_FLAG_MEM) {
        /* Fallback: GRUB at least told us how much upper memory there is.
         * Upper memory starts at 1 MiB.                                   */
        pmm_free_range(0x100000, mbi->mem_upper * 1024);
    }

    /* Page 0 (the null page) must never be allocated -- keeps NULL special. */
    pmm_reserve_range(0, PAGE_SIZE);

    /* Reserve pages occupied by the kernel image (text + rodata + data + bss,
     * which includes this bitmap array itself).
     * kernel_start/end are linked at high VA; subtract KERNEL_OFFSET for physical. */
    pmm_reserve_range((uint32_t)&kernel_start - KERNEL_OFFSET,
                      (uint32_t)&kernel_end - (uint32_t)&kernel_start);

    /* Reserve Multiboot modules (e.g. the initrd image).
     * Without this, pmm_alloc_page() hands out initrd pages to callers who
     * then overwrite them -- corrupting any zero-copy pointers (like the PSF
     * font glyph data) that the kernel holds into the module.              */
    if (mbi->flags & MULTIBOOT_FLAG_MODS) {
        multiboot_module_t *mods = (multiboot_module_t *)(uintptr_t)mbi->mods_addr;
        for (uint32_t i = 0; i < mbi->mods_count; i++) {
            if (pmm_ranges_overlap(mods[i].mod_start,
                                   mods[i].mod_end - mods[i].mod_start,
                                   (uint32_t)&kernel_start - KERNEL_OFFSET,
                                   (uint32_t)&kernel_end - (uint32_t)&kernel_start))
                printf("pmm: ERROR module %u [0x%x,0x%x) overlaps the kernel image\r\n",
                       (unsigned)i, (unsigned)mods[i].mod_start,
                       (unsigned)mods[i].mod_end);
            pmm_reserve_range(mods[i].mod_start,
                              mods[i].mod_end - mods[i].mod_start);
        }
    }
}

void *pmm_alloc_page(void)
{
    /* IRQ-safe: pmm_lock is also taken by the page-fault handler (IF=0), so a
     * thread-context holder must not be preemptible while holding it. */
    uint32_t flags = spinlock_acquire_irqsave(&pmm_lock);
    void *result = NULL;
    for (uint32_t i = 0; i < BITMAP_WORDS; i++) {
        if (bitmap[i] == 0xFFFFFFFFu)
            continue;   /* all 32 pages in this word are used */

        for (int bit = 0; bit < 32; bit++) {
            uint32_t page = i * 32 + bit;
            if (!page_test(page)) {
                page_set(page);
                free_pages--;
                refcount[page] = 1;
                result = (void *)(uintptr_t)(page * PAGE_SIZE);
                goto done;
            }
        }
    }
done:
    spinlock_release_irqrestore(&pmm_lock, flags);
    return result;   /* NULL = out of memory */
}

/*
 * pmm_alloc_page_above_4mib -- allocate a page from physical RAM above 4 MiB.
 *
 * Shadow-buffer data pages and other large kernel buffers that are only ever
 * accessed through virtual addresses (not via physical address directly) should
 * use this variant so that the identity-mapped sub-4 MiB pages are kept in
 * reserve for paging structures (page directories, page tables) which MUST be
 * accessed through the identity map.
 *
 * Returns NULL only if no pages are available above 4 MiB.
 */
void *pmm_alloc_page_above_4mib(void)
{
    /* First word whose pages all start at or above 0x400000 (page 1024). */
    static const uint32_t LOW_WORDS = (0x400000u / PAGE_SIZE) / 32u;  /* = 32 */

    uint32_t flags = spinlock_acquire_irqsave(&pmm_lock);
    void *result = NULL;
    for (uint32_t i = LOW_WORDS; i < BITMAP_WORDS; i++) {
        if (bitmap[i] == 0xFFFFFFFFu) continue;
        for (int bit = 0; bit < 32; bit++) {
            uint32_t page = i * 32 + (uint32_t)bit;
            if (!page_test(page)) {
                page_set(page);
                free_pages--;
                refcount[page] = 1;
                result = (void *)(uintptr_t)(page * PAGE_SIZE);
                goto done;
            }
        }
    }
done:
    spinlock_release_irqrestore(&pmm_lock, flags);
    return result;
}

void pmm_free_page(void *addr)
{
    uint32_t flags = spinlock_acquire_irqsave(&pmm_lock);
    uint32_t page = (uint32_t)(uintptr_t)addr / PAGE_SIZE;
    if (!page_test(page)) goto done;   /* page not allocated -- no-op */
    if (refcount[page] > 1) {
        refcount[page]--;
        goto done;                     /* still referenced */
    }
    /* Last reference: release the page back to the pool. */
    refcount[page] = 0;
    page_clear(page);
    free_pages++;
done:
    spinlock_release_irqrestore(&pmm_lock, flags);
}

void pmm_ref_page(void *addr)
{
    /* Locked like pmm_free_page: an unlocked ++ could be preempted between
     * load and store and lose a concurrent decrement (or vice versa). */
    uint32_t flags = spinlock_acquire_irqsave(&pmm_lock);
    uint32_t page = (uint32_t)(uintptr_t)addr / PAGE_SIZE;
    if (page_test(page) && refcount[page] < 255u)
        refcount[page]++;
    spinlock_release_irqrestore(&pmm_lock, flags);
}

uint8_t pmm_page_refcount(void *addr)
{
    uint32_t page = (uint32_t)(uintptr_t)addr / PAGE_SIZE;
    return page < MAX_PAGES ? refcount[page] : 0;
}

uint32_t pmm_free_page_count(void)
{
    return free_pages;
}

void pmm_init_range(uint32_t free_base, uint32_t free_len,
                    uint32_t reserved_base, uint32_t reserved_len)
{
    memset(bitmap, 0xFF, sizeof(bitmap));
    memset(refcount, 0, sizeof(refcount));
    free_pages = 0;

    pmm_free_range(free_base, free_len);
    pmm_reserve_range(0, PAGE_SIZE);           /* null page always reserved */
    if (reserved_len > 0)
        pmm_reserve_range(reserved_base, reserved_len);
}
