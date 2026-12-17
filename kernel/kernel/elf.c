/*
 * Quilon OS - ELF32 Loader (section 4.12)
 *
 * Loads an ELF32 i386 executable from the VFS into virtual memory and
 * returns the program's entry-point address.
 *
 * Background: what is ELF?
 * ------------------------
 * ELF (Executable and Linkable Format) is the standard binary format on
 * Linux and most Unix-like systems.  A compiled program is an ELF file; so
 * are shared libraries and kernel modules.  An ELF file contains:
 *
 *   ELF header (52 bytes)
 *     Identifies the file (magic bytes, architecture, entry point) and tells
 *     the loader where to find the program header table.
 *
 *   Program header table (array of 32-byte entries)
 *     Each entry describes one "segment" - a contiguous region of the file
 *     that must be placed somewhere in virtual memory before the program runs.
 *     The loader only cares about PT_LOAD entries; all others are ignored.
 *
 *   PT_LOAD segment
 *     p_vaddr:  where in virtual memory this segment lives.
 *     p_offset: where in the file this segment's data starts.
 *     p_filesz: how many bytes to copy from the file.
 *     p_memsz:  how much virtual memory to reserve (>= p_filesz).
 *               The extra p_memsz − p_filesz bytes are BSS (zero-filled data).
 *
 * How this loader works
 * ---------------------
 * 1. Read only the ELF header and program header table (a few hundred bytes).
 *    The file is never buffered whole: there is no size limit beyond the
 *    address space, and no large allocation from the kernel heap.
 *
 * 2. Walk the program header table.  For each PT_LOAD entry:
 *      a. Page-align the virtual range [p_vaddr, p_vaddr + p_memsz).
 *      b. For each page: allocate a fresh physical page, zero it (covering
 *         BSS) and map it at the virtual address with PAGE_PRESENT |
 *         PAGE_WRITABLE | PAGE_USER.
 *      c. Read the segment's file bytes for that page (vfs_lseek + vfs_read)
 *         straight into the page, through a transient kmap().
 *
 * 3. Return e_entry - the first virtual address the CPU should execute.
 *    The caller does:  usermode_enter((void(*)(void))(uintptr_t)entry);
 *
 * Why PAGE_USER on segment pages?
 * --------------------------------
 * Ring-3 code needs the PAGE_USER bit set on every page it touches.
 * The loader maps them PAGE_USER here so usermode_enter() can jump straight
 * to e_entry without any additional page-table adjustments.
 *
 * Why allocate new physical pages instead of reusing existing mappings?
 * ----------------------------------------------------------------------
 * Each process should own its memory privately.  If two processes loaded the
 * same binary, they must each get their own writable copy of BSS and data.
 * Allocating fresh pages guarantees isolation even in our single-process
 * kernel (it prevents the ELF from overwriting kernel or heap data).
 */

#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <stdio.h>

#include <kernel/elf.h>

#ifdef __is_kernel
#include <kernel/vfs.h>
#include <kernel/kmalloc.h>
#include <kernel/pmm.h>
#include <kernel/paging.h>
#include <kernel/usermode.h>
#include <kernel/vma.h>
#endif

/* Header bytes read up front: the ELF header plus at most ELF_MAX_PHNUM
 * program headers.  (Executables here have 1-4; GNU toolchains add a few.) */
#define ELF_MAX_PHNUM 16u
#define ELF_HDR_MAX   (sizeof(elf32_ehdr_t) + ELF_MAX_PHNUM * sizeof(elf32_phdr_t))

/* -- Pure parsing helpers ----------------------------------------------------
 * These functions depend only on the buffer pointer and arithmetic - no
 * kernel services.  They compile and run identically on the host for tests.
 * --------------------------------------------------------------------------- */

int elf_validate(const uint8_t *buf, uint32_t size)
{
    if (buf == NULL)                      return -1;
    if (size < sizeof(elf32_ehdr_t))      return -1;

    const elf32_ehdr_t *h = (const elf32_ehdr_t *)buf;

    /* -- e_ident field checks ----------------------------------------------- */

    /* Bytes 0-3: ELF magic number */
    if (h->e_ident[0] != 0x7Fu ||
        h->e_ident[1] != 'E'   ||
        h->e_ident[2] != 'L'   ||
        h->e_ident[3] != 'F')
        return -1;

    /* Byte 4: EI_CLASS - must be 32-bit */
    if (h->e_ident[4] != ELFCLASS32)  return -1;

    /* Byte 5: EI_DATA - must be little-endian */
    if (h->e_ident[5] != ELFDATA2LSB) return -1;

    /* Byte 6: EI_VERSION - must equal EV_CURRENT */
    if (h->e_ident[6] != EV_CURRENT)  return -1;

    /* -- Header field checks ----------------------------------------------- */

    /* Must be an executable, not a shared library or object file */
    if (h->e_type    != ET_EXEC)           return -1;

    /* Must target Intel 386 */
    if (h->e_machine != EM_386)            return -1;

    /* Program header entry size must exactly match our struct.
     * (Larger entries would indicate a newer ELF variant we don't handle.) */
    if (h->e_phentsize != sizeof(elf32_phdr_t)) return -1;

    /* Program header table must be present */
    if (h->e_phoff == 0)  return -1;

    /* Program header table must fit inside the buffer we have */
    if ((uint32_t)h->e_phoff +
        (uint32_t)h->e_phnum * sizeof(elf32_phdr_t) > size)
        return -1;

    return 0;
}

const elf32_phdr_t *elf_phdr(const uint8_t *buf, uint16_t i)
{
    const elf32_ehdr_t *h = (const elf32_ehdr_t *)buf;
    /* Cast to byte pointer for arithmetic, then step by e_phentsize × i. */
    return (const elf32_phdr_t *)(
        buf + h->e_phoff + (uint32_t)i * h->e_phentsize);
}

int elf_segment_ok(const elf32_phdr_t *ph, uint32_t file_size)
{
    if (ph->p_filesz > ph->p_memsz)                          return -1;
    if ((uint64_t)ph->p_offset + ph->p_filesz > file_size)   return -1;
    /* Entirely inside user space: a segment must not reach the kernel half
     * (it would be mapped over the shared kernel page tables). */
    if ((uint64_t)ph->p_vaddr + ph->p_memsz > ELF_USER_LIMIT) return -1;
    return 0;
}

/* -- Kernel-only: full ELF loader ------------------------------------------- */

#ifdef __is_kernel

/* Map `phys` at `virt` in `pd`, or in the active page directory if pd is NULL. */
static int elf_map_page(uint32_t *pd, uint32_t virt, uint32_t phys)
{
    uint32_t fl = PAGE_PRESENT | PAGE_WRITABLE | PAGE_USER;
    return pd ? paging_map_page_alloc_into(pd, virt, phys, fl)
              : paging_map_page_alloc(virt, phys, fl);
}

/*
 * elf_open_header -- open `path`, read and validate the ELF header + program
 * headers into *hdr (a kmalloc'd ELF_HDR_MAX buffer the caller frees), and
 * report the file size.  Returns the fd (caller closes), or -1 (message printed,
 * nothing left open or allocated).
 */
static int elf_open_header(const char *path, uint8_t **hdr, uint32_t *fsize)
{
    int fd = vfs_open(path);
    if (fd < 0) {
        printf("[elf] cannot open '%s'\r\n", path);
        return -1;
    }
    int end = vfs_lseek(fd, 0, VFS_SEEK_END);
    if (end <= 0 || vfs_lseek(fd, 0, VFS_SEEK_SET) != 0) {
        printf("[elf] '%s' is empty\r\n", path);
        vfs_close(fd);
        return -1;
    }
    *fsize = (uint32_t)end;

    uint8_t *buf = (uint8_t *)kmalloc(ELF_HDR_MAX);
    if (!buf) {
        printf("[elf] out of heap memory for '%s'\r\n", path);
        vfs_close(fd);
        return -1;
    }
    uint32_t want = *fsize < ELF_HDR_MAX ? *fsize : (uint32_t)ELF_HDR_MAX;
    int n = vfs_read(fd, buf, want);
    if (n < 0 || (uint32_t)n != want || elf_validate(buf, want) != 0 ||
        ((const elf32_ehdr_t *)buf)->e_phnum > ELF_MAX_PHNUM) {
        printf("[elf] '%s': not a valid ELF32 i386 executable\r\n", path);
        kfree(buf);
        vfs_close(fd);
        return -1;
    }
    *hdr = buf;
    return fd;
}

/*
 * elf_map_segments -- map and fill every PT_LOAD segment of the open file.
 *
 * With vmas != NULL, pages lying entirely in a segment's BSS are left unmapped
 * (the page-fault handler zero-fills them on first touch) and a VMA is added
 * per segment.  Returns 0, or -1 with a message printed.
 */
static int elf_map_segments(int fd, const uint8_t *hdr, uint32_t fsize,
                            uint32_t *target_pd, vma_t *vmas)
{
    const elf32_ehdr_t *ehdr = (const elf32_ehdr_t *)hdr;

    for (uint16_t i = 0; i < ehdr->e_phnum; i++) {
        const elf32_phdr_t *ph = elf_phdr(hdr, i);

        if (ph->p_type != PT_LOAD) continue;
        if (ph->p_memsz == 0)      continue;   /* nothing to map */

        if (elf_segment_ok(ph, fsize) != 0) {
            printf("[elf] segment %d extends past end of file\r\n", (int)i);
            return -1;
        }

        /* Page-align the virtual range: round p_vaddr down and
         * p_vaddr + p_memsz up (e.g. vaddr 0x401010, memsz 20 -> one page,
         * 0x401000). */
        uint32_t virt_start = ph->p_vaddr & ~(PAGE_SIZE - 1u);
        uint32_t virt_end   = (ph->p_vaddr + ph->p_memsz + PAGE_SIZE - 1u)
                              & ~(PAGE_SIZE - 1u);

        /* First page that is purely BSS (no file bytes). */
        uint32_t file_page_end = (ph->p_filesz == 0)
            ? virt_start
            : (ph->p_vaddr + ph->p_filesz + PAGE_SIZE - 1u) & ~(PAGE_SIZE - 1u);

        printf("[elf] segment %d: vaddr=0x%x  filesz=%d  memsz=%d  "
               "bss_start=0x%x\r\n",
               (int)i, (unsigned)ph->p_vaddr, (int)ph->p_filesz,
               (int)ph->p_memsz, (unsigned)file_page_end);

        for (uint32_t virt = virt_start; virt < virt_end; virt += PAGE_SIZE) {
            if (vmas && virt >= file_page_end && ph->p_filesz < ph->p_memsz)
                continue;                      /* demand-paged BSS */

            /* Data pages come from above the identity map; the allocator
             * zeroes them (covering BSS) through a transient kmap. */
            void *phys = pmm_alloc_data_page();
            if (!phys) {
                printf("[elf] PMM out of pages at virt=0x%x\r\n", (unsigned)virt);
                return -1;
            }
            if (elf_map_page(target_pd, virt, (uint32_t)(uintptr_t)phys) != 0) {
                printf("[elf] mapping failed at virt=0x%x\r\n", (unsigned)virt);
                pmm_free_page(phys);
                return -1;
            }

            /* The part of the file image that falls within this page. */
            uint32_t copy_start = ph->p_vaddr > virt ? ph->p_vaddr : virt;
            uint32_t copy_end   = ph->p_vaddr + ph->p_filesz < virt + PAGE_SIZE
                                  ? ph->p_vaddr + ph->p_filesz : virt + PAGE_SIZE;
            if (copy_start >= copy_end) continue;

            uint8_t *kp = (uint8_t *)kmap((uint32_t)(uintptr_t)phys);
            if (!kp) {
                printf("[elf] kmap failed at virt=0x%x\r\n", (unsigned)virt);
                return -1;
            }
            uint32_t len = copy_end - copy_start;
            int32_t  off = (int32_t)(ph->p_offset + (copy_start - ph->p_vaddr));
            int ok = vfs_lseek(fd, off, VFS_SEEK_SET) == off &&
                     vfs_read(fd, kp + (copy_start - virt), len) == (int)len;
            kunmap(kp);
            if (!ok) {
                printf("[elf] read error in segment %d\r\n", (int)i);
                return -1;
            }
        }

        /* Register a VMA covering the entire segment (including BSS pages);
         * the fault handler uses it to validate demand-page requests. */
        if (vmas) {
            uint32_t seg_flags = VMA_ANON;
            if (ph->p_flags & PF_R) seg_flags |= VMA_R;
            if (ph->p_flags & PF_W) seg_flags |= VMA_W;
            if (ph->p_flags & PF_X) seg_flags |= VMA_X;
            vma_add(vmas, PROC_VMA_MAX, virt_start, virt_end, seg_flags);
        }
    }
    return 0;
}

uint32_t elf_load(const char *path)
{
    uint8_t *hdr;
    uint32_t fsize;
    int fd = elf_open_header(path, &hdr, &fsize);
    if (fd < 0) return 0;

    uint32_t entry = ((const elf32_ehdr_t *)hdr)->e_entry;
    printf("[elf] '%s': entry=0x%x  phnum=%d\r\n", path, (unsigned)entry,
           (int)((const elf32_ehdr_t *)hdr)->e_phnum);

    /* Into the ACTIVE page directory, everything mapped eagerly. */
    int rc = elf_map_segments(fd, hdr, fsize, NULL, NULL);
    kfree(hdr);
    vfs_close(fd);
    if (rc != 0) return 0;

    printf("[elf] loaded '%s' - entry=0x%x\r\n", path, (unsigned)entry);
    return entry;
}

/*
 * elf_load_into - load an ELF32 executable into a specific page directory (the
 * process-isolation version of elf_load()): the child's address space is
 * prepared entirely before it is ever scheduled, which is why the segment
 * pages are filled through kmap() rather than through their virtual address.
 */
/*
 * STACK_VMA_PAGES -- how many pages the stack VMA covers.
 *
 * Only the top page (USER_STACK_TOP - PAGE_SIZE) is mapped eagerly.
 * The remaining STACK_VMA_PAGES-1 pages are demand-paged as the stack grows.
 * 64 pages = 256 KiB of maximum stack depth -- generous for user programs.
 */
#define STACK_VMA_PAGES 64u

uint32_t elf_load_into(const char *path, uint32_t *target_pd, vma_t *vmas)
{
    return elf_load_into_args(path, target_pd, vmas, 0, NULL, NULL);
}

/* Write argc/argv onto the top of the new process's stack page (ROADMAP3
 * 17.2).  Layout at the returned esp:  argc, argv[0..argc-1], NULL, then the
 * strings above it.  Returns the initial user esp, or 0 if it does not fit. */
static uint32_t stack_push_args(uint32_t stack_phys, int argc, char **argv)
{
    uint32_t base = USER_STACK_TOP - PAGE_SIZE;
    uint32_t top  = USER_STACK_TOP;
    uint32_t uptr[ELF_MAX_ARGS];
    if (argc > ELF_MAX_ARGS) return 0;

    uint8_t *pg = (uint8_t *)kmap(stack_phys);
    if (!pg) return 0;
    for (int i = argc - 1; i >= 0; i--) {
        uint32_t len = (uint32_t)strlen(argv[i]) + 1;
        if (top - base < len + 256) { kunmap(pg); return 0; }
        top -= len;
        memcpy(pg + (top - base), argv[i], len);
        uptr[i] = top;
    }
    top &= ~3u;
    top -= 4;  *(uint32_t *)(pg + (top - base)) = 0;                 /* argv[argc] */
    for (int i = argc - 1; i >= 0; i--) {
        top -= 4; *(uint32_t *)(pg + (top - base)) = uptr[i];
    }
    top -= 4;  *(uint32_t *)(pg + (top - base)) = (uint32_t)argc;
    kunmap(pg);
    return top;
}

uint32_t elf_load_into_args(const char *path, uint32_t *target_pd, vma_t *vmas,
                            int argc, char **argv, uint32_t *sp_out)
{
    uint8_t *hdr;
    uint32_t fsize;
    int fd = elf_open_header(path, &hdr, &fsize);
    if (fd < 0) return 0;

    const elf32_ehdr_t *ehdr = (const elf32_ehdr_t *)hdr;
    uint32_t entry = ehdr->e_entry;
    printf("[elf] loading '%s' into pd=0x%x  entry=0x%x  phnum=%d\r\n",
           path, (unsigned)(uintptr_t)target_pd,
           (unsigned)entry, (int)ehdr->e_phnum);

    int rc = elf_map_segments(fd, hdr, fsize, target_pd, vmas);
    kfree(hdr);
    vfs_close(fd);
    if (rc != 0) return 0;

    /* -- Step 5: map the initial stack page and register the stack VMA ---- */
    /*
     * Only the top page [USER_STACK_TOP - PAGE_SIZE, USER_STACK_TOP) is
     * mapped eagerly -- ESP starts here and grows downward into it.
     *
     * The stack VMA covers [USER_STACK_TOP - STACK_VMA_PAGES * PAGE_SIZE,
     * USER_STACK_TOP).  Any access below the initial page but within the VMA
     * is satisfied by the demand-paging fault handler, giving the process up
     * to STACK_VMA_PAGES * 4 KiB of auto-growing stack.
     */
    uint8_t *stack_phys = (uint8_t *)pmm_alloc_data_page();
    if (!stack_phys) {
        printf("[elf] PMM out of pages for stack of '%s'\r\n", path);
        return 0;
    }
    /* pmm_alloc_data_page already zeroed it via a transient kmap. */

    if (paging_map_page_alloc_into(
            target_pd,
            USER_STACK_TOP - PAGE_SIZE,
            (uint32_t)(uintptr_t)stack_phys,
            PAGE_PRESENT | PAGE_WRITABLE | PAGE_USER) != 0) {
        printf("[elf] stack page mapping failed for '%s'\r\n", path);
        pmm_free_page(stack_phys);
        return 0;
    }

    if (vmas) {
        uint32_t stack_start = USER_STACK_TOP - STACK_VMA_PAGES * PAGE_SIZE;
        vma_add(vmas, PROC_VMA_MAX, stack_start, USER_STACK_TOP,
                VMA_R | VMA_W | VMA_ANON | VMA_STACK);
    }

    if (sp_out) {
        uint32_t sp = argc > 0 ? stack_push_args((uint32_t)(uintptr_t)stack_phys, argc, argv)
                               : USER_INITIAL_ESP;
        if (!sp) {
            printf("[elf] arguments for '%s' do not fit\r\n", path);
            return 0;
        }
        *sp_out = sp;
    }
    printf("[elf] '%s' ready in pd=0x%x - entry=0x%x  stack=0x%x\r\n",
           path, (unsigned)(uintptr_t)target_pd,
           (unsigned)entry, (unsigned)USER_STACK_TOP);
    return entry;
}

#endif /* __is_kernel */
