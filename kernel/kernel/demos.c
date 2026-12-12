/*
 * demos.c -- on-demand kernel demos and smoke checks (see kernel/demos.h).
 *
 * Moved out of kernel_main() so the normal boot path only initialises
 * hardware and starts the shell.  Interactive demos that already have their
 * own shell command (cow, initrd, pci, net, smp, thread, waitq, mouse, vga,
 * fs) stay there; `demo list` points at them.
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <kernel/demos.h>
#include <kernel/kmalloc.h>
#include <kernel/paging.h>
#include <kernel/pmm.h>
#include <kernel/process.h>
#include <kernel/signal.h>
#include <kernel/syscall.h>
#include <kernel/vfs.h>

/* -- mem: paging, PMM and heap smoke tests ---------------------------------- */
static void demo_mem(void)
{
	uint32_t cr0;
	asm volatile("mov %%cr0, %0" : "=r"(cr0));
	printf("paging: CR0=0x%x  PG bit=%d\r\n",
	       (unsigned)cr0, (int)((cr0 >> 31) & 1));
	printf("pmm: %d KB free\r\n",
	       (int)(pmm_free_page_count() * (PAGE_SIZE / 1024)));

	void *pa = pmm_alloc_page();
	void *pb = pmm_alloc_page();
	printf("pmm: alloc 0x%x 0x%x\r\n", (unsigned)(uintptr_t)pa,
	       (unsigned)(uintptr_t)pb);
	pmm_free_page(pa);
	pmm_free_page(pb);

	/* Two independent heap blocks, free + reuse, then a larger split. */
	uint32_t *a = kmalloc(sizeof *a);
	uint32_t *b = kmalloc(sizeof *b);
	*a = 0xCAFEBABEu;
	*b = 0xDEADBEEFu;
	printf("heap: a=0x%x b=0x%x  values %s\r\n", (unsigned)(uintptr_t)a,
	       (unsigned)(uintptr_t)b,
	       (*a == 0xCAFEBABEu && *b == 0xDEADBEEFu) ? "intact" : "CORRUPT");

	kfree(a);
	uint32_t *c = kmalloc(sizeof *c);
	printf("heap: free+realloc reuses address: %s\r\n", c == a ? "yes" : "no");

	char *big = kmalloc(256);
	printf("heap: 256-byte block at 0x%x\r\n", (unsigned)(uintptr_t)big);
	kfree(big);
	kfree(b);
	kfree(c);
	kmalloc_dump();
}

/* -- hh: higher-half kernel mapping ----------------------------------------- */
static void demo_hh(void)
{
	extern uint32_t kernel_start, kernel_end;
	uint32_t k_virt = (uint32_t)(uintptr_t)&kernel_start;
	uint32_t k_phys = k_virt - KERNEL_OFFSET;

	printf("higher-half: KERNEL_OFFSET=0x%x  PD index=%d\r\n",
	       (unsigned)KERNEL_OFFSET, (int)KERNEL_PD_IDX);
	printf("higher-half: kernel virt=0x%x phys=0x%x size=%d bytes\r\n",
	       (unsigned)k_virt, (unsigned)k_phys,
	       (int)((uintptr_t)&kernel_end - (uintptr_t)&kernel_start));
	printf("higher-half: kernel PD (CR3) = 0x%x\r\n",
	       (unsigned)paging_kernel_cr3());

	/* The same physical page must be readable through both mappings. */
	volatile uint32_t *lo = (volatile uint32_t *)(uintptr_t)k_phys;
	volatile uint32_t *hi = (volatile uint32_t *)(uintptr_t)k_virt;
	printf("higher-half: identity 0x%x -> 0x%x, high 0x%x -> 0x%x : %s\r\n",
	       (unsigned)k_phys, (unsigned)*lo, (unsigned)k_virt, (unsigned)*hi,
	       *lo == *hi ? "alias match" : "MISMATCH");
}

/* -- isolation: independent address spaces ---------------------------------- */
static void demo_isolation(void)
{
	uint32_t *pd_a = paging_create_address_space();
	uint32_t *pd_b = paging_create_address_space();
	uint32_t *pd_k = paging_get_kernel_pd();

	if (!pd_a || !pd_b) {
		printf("isolation: out of memory\r\n");
	} else {
		printf("isolation: kernel PD 0x%x, A 0x%x, B 0x%x -> %s\r\n",
		       (unsigned)(uintptr_t)pd_k, (unsigned)(uintptr_t)pd_a,
		       (unsigned)(uintptr_t)pd_b,
		       pd_a != pd_b ? "separate address spaces" : "SHARED (bug)");
		printf("isolation: kernel entry[0]=0x%x shared by all\r\n", pd_k[0]);
	}
	if (pd_a) pmm_free_page(pd_a);
	if (pd_b) pmm_free_page(pd_b);
}

/* -- signals: pending-bit bookkeeping --------------------------------------- */
static void demo_signals(void)
{
	/* A detached PCB: signal_send() only sets bits on it, so no process-table
	 * slot is used and the scheduler never sees it. */
	static process_t fake;
	memset(&fake, 0, sizeof fake);

	printf("signals: NSIG=%d SIGKILL=%d SIGSEGV=%d SIGCHLD=%d\r\n",
	       NSIG, SIGKILL, SIGSEGV, SIGCHLD);

	signal_send(&fake, SIGKILL);
	signal_send(&fake, SIGSEGV);
	uint32_t want = (1u << SIGKILL) | (1u << SIGSEGV);
	printf("signals: pending=0x%x (expect 0x%x) %s\r\n",
	       (unsigned)fake.pending_signals, (unsigned)want,
	       fake.pending_signals == want ? "ok" : "FAIL");

	fake.pending_signals = 0;
	fake.signal_handlers[SIGCHLD] = SIG_IGN;
	signal_send(&fake, SIGCHLD);
	printf("signals: SIG_IGN signal discarded at send: %s\r\n",
	       fake.pending_signals == 0 ? "ok" : "FAIL");
}

/* -- posix: stat / getcwd / lseek on the mounted filesystem ------------------ */
static void demo_posix(void)
{
	if (!vfs_mounted()) {
		printf("posix: no filesystem mounted\r\n");
		return;
	}

	char cwd[VFS_PATH_MAX];
	vfs_getcwd(cwd, sizeof cwd);
	printf("posix: getcwd = \"%s\"\r\n", cwd);

	/* Find the first regular file of at least 4 bytes. */
	vfs_dirent_t e;
	uint32_t i = 0;
	int found = 0;
	while (vfs_readdir(i++, &e) == 0)
		if (e.type == VFS_TYPE_FILE && e.size >= 4) { found = 1; break; }
	if (!found) {
		printf("posix: no file with >= 4 bytes to probe\r\n");
		return;
	}

	vfs_stat_t st;
	if (vfs_stat(e.name, &st) == 0)
		printf("posix: stat(\"%s\") = %s, %d bytes\r\n", e.name,
		       st.type == VFS_TYPE_DIR ? "dir" : "file", (int)st.size);

	int fd = vfs_open(e.name);
	if (fd < 0) return;
	uint8_t head[4], tail[2];
	int hn = vfs_read(fd, head, 4);
	int pos = vfs_lseek(fd, 2, VFS_SEEK_SET);
	int tn = vfs_read(fd, tail, 2);
	vfs_close(fd);
	if (hn == 4 && tn == 2)
		printf("posix: lseek(\"%s\", 2, SET) -> %d; bytes[2..3] %s re-read\r\n",
		       e.name, pos,
		       (head[2] == tail[0] && head[3] == tail[1]) ? "match" : "DIFFER from");
}

/* -- elf: list runnable programs on the mounted filesystem ------------------- */
static int has_elf_suffix(const char *n)
{
	size_t len = strlen(n);
	return len >= 4 && (strcmp(n + len - 4, ".ELF") == 0 ||
	                    strcmp(n + len - 4, ".elf") == 0);
}

static void demo_elf(void)
{
	if (!vfs_mounted()) {
		printf("elf: no filesystem mounted\r\n");
		return;
	}
	vfs_dirent_t e;
	int n = 0;
	for (uint32_t i = 0; vfs_readdir(i, &e) == 0; i++) {
		if (!has_elf_suffix(e.name)) continue;
		printf("elf: %s (%d bytes)  run with: exec %s\r\n",
		       e.name, (int)e.size, e.name);
		n++;
	}
	if (!n) printf("elf: no .ELF files in the current directory\r\n");
}

/* -- registry ---------------------------------------------------------------- */
static const struct {
	const char *name;
	const char *what;
	void      (*fn)(void);
} demos[] = {
	{ "mem",       "paging, PMM and kmalloc smoke tests",       demo_mem },
	{ "hh",        "higher-half kernel mapping",                demo_hh },
	{ "isolation", "independent process address spaces",        demo_isolation },
	{ "signals",   "signal_send pending-bit bookkeeping",       demo_signals },
	{ "posix",     "getcwd / stat / lseek on the mounted FS",   demo_posix },
	{ "elf",       "list .ELF programs in the current dir",     demo_elf },
};
#define NDEMOS ((int)(sizeof demos / sizeof demos[0]))

void demo_list(void)
{
	printf("demos (demo <name>, or demo all):\r\n");
	/* The kernel printf has no field widths, so pad the name by hand. */
	for (int i = 0; i < NDEMOS; i++) {
		printf("  %s", demos[i].name);
		for (size_t n = strlen(demos[i].name); n < 10; n++)
			printf(" ");
		printf(" %s\r\n", demos[i].what);
	}
	printf("also: cow initrd pci net netsend smp thread waitq mouse vga fs\r\n");
}

int demo_run(const char *name)
{
	if (strcmp(name, "all") == 0) {
		for (int i = 0; i < NDEMOS; i++) {
			printf("--- %s ---\r\n", demos[i].name);
			demos[i].fn();
		}
		return 0;
	}
	for (int i = 0; i < NDEMOS; i++) {
		if (strcmp(name, demos[i].name) == 0) {
			demos[i].fn();
			return 0;
		}
	}
	return -1;
}
