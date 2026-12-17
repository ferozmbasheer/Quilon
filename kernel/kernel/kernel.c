#include <kernel/fpu.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <kernel/tty.h>
#include <kernel/interrupts.h>
#include <kernel/gdt.h>
#include <kernel/multiboot.h>
#include <kernel/mbcopy.h>
#include <kernel/pmm.h>
#include <kernel/paging.h>
#include <kernel/kmalloc.h>
#include <kernel/serial.h>
#include <kernel/keyboard.h>
#include <kernel/shell.h>
#include <kernel/pit.h>
#include <kernel/scheduler.h>
#include <kernel/usermode.h>
#include <kernel/syscall.h>
#include <kernel/ata.h>
#include <kernel/ata_dma.h>
#include <kernel/vfs.h>
#include <kernel/fat16.h>
#include <kernel/ramdisk.h>
#include <kernel/ext2.h>
#include <kernel/elf.h>
#include <kernel/process.h>
#include <kernel/signal.h>
#include <kernel/initrd.h>
#include <kernel/pci.h>
#include <kernel/rtl8139.h>
#include <kernel/net.h>
#include <kernel/vbe.h>
#include <kernel/psf.h>
#include <kernel/apic.h>
#include <kernel/smp.h>
#include <kernel/waitq.h>
#include <kernel/mouse.h>

extern uint32_t multiboot_info_ptr;

/* Thin wrapper so fat16_ctx_t can call ata_read_sectors via a function pointer.
 * ctx is the drive index (ATA_MASTER / ATA_SLAVE) cast to void*. */
static int ata_sector_read(void *ctx, uint32_t lba, void *buf)
{
	return ata_read_sectors((int)(uintptr_t)ctx, lba, 1, buf);
}

static int ata_sector_write(void *ctx, uint32_t lba, const void *buf)
{
	return ata_write_sectors((int)(uintptr_t)ctx, lba, 1, buf);
}

static fat16_ctx_t fs_ctx;
static ext2_ctx_t  ext2_fs_ctx;

/*
 * mount_disk -- mount the filesystem on `drive`, preferring ext2 (section 16.2)
 * and falling back to FAT16.
 *
 * ext2 is probed first because its superblock (magic 0xEF53 at byte 1024) is a
 * far stronger signal than FAT16's 0x55AA boot signature, which many non-FAT
 * volumes also carry.  Returns the name of the filesystem mounted, or NULL if
 * the drive holds neither.
 */
typedef int (*sector_read_fn)(void *ctx, uint32_t lba, void *buf);
typedef int (*sector_write_fn)(void *ctx, uint32_t lba, const void *buf);

static const char *mount_blockdev(sector_read_fn rd, sector_write_fn wr, void *ctx,
                                  const char *dev)
{
	ext2_fs_ctx.sector_read  = rd;
	ext2_fs_ctx.sector_write = wr;
	ext2_fs_ctx.ctx          = ctx;

	if (ext2_probe(&ext2_fs_ctx) && ext2_mount(&ext2_fs_ctx) == 0) {
		vfs_mount(&ext2_vfs_ops, &ext2_fs_ctx);
		vfs_set_mount_dev(dev);
		return "ext2";
	}

	fs_ctx.sector_read  = rd;
	fs_ctx.sector_write = wr;
	fs_ctx.ctx          = ctx;

	if (fat16_mount(&fs_ctx) == 0) {
		vfs_mount(&fat16_vfs_ops, &fs_ctx);
		vfs_set_mount_dev(dev);
		return "FAT16";
	}

	return (const char *)0;
}

static const char *mount_disk(int drive)
{
	return mount_blockdev(ata_sector_read, ata_sector_write,
	                      (void *)(uintptr_t)drive,
	                      drive == ATA_MASTER ? "ata0" : "ata1");
}

/* -- Multiboot modules, identified by their string ------------------------- *
 * grub.cfg names them ("module /boot/initrd.img initrd", "... root.img root")
 * so nothing depends on their order.  A module with no string counts as the
 * initrd, for old configs. */
static const multiboot_module_t *find_module(const multiboot_info_t *mbi,
                                             const char *name)
{
	if (!(mbi->flags & MULTIBOOT_FLAG_MODS) || mbi->mods_count == 0)
		return (const multiboot_module_t *)0;
	const multiboot_module_t *mods =
	    (const multiboot_module_t *)(uintptr_t)mbi->mods_addr;
	for (uint32_t i = 0; i < mbi->mods_count; i++) {
		const char *str = mods[i].string
		    ? (const char *)(uintptr_t)mods[i].string : "";
		size_t n = strlen(name);
		if (strncmp(str, name, n) == 0 && (str[n] == '\0' || str[n] == ' '))
			return &mods[i];
		if (strcmp(name, "initrd") == 0 && str[0] == '\0')
			return &mods[i];
	}
	return (const multiboot_module_t *)0;
}

/* What init_initrd() found, reported by report_initrd() once the screen is up. */
typedef struct {
	int mounted;      /* a valid initrd module was mounted             */
	int bad_module;   /* a module was present but not a valid image    */
	int files;        /* file count when mounted                       */
	int font;         /* 0 = none, 1 = FONT.PSF loaded, -1 = parse bad */
} boot_initrd_t;

/*
 * init_initrd -- mount a GRUB Multiboot module as the initrd, if one was
 * passed, and load FONT.PSF from it.  A disk found later replaces it as the
 * VFS root; with no disk the initrd stays the active filesystem.
 *
 * This runs before init_display() because the terminal geometry depends on
 * the font, but it must stay silent: the screen is not up yet, so anything
 * printed here would land in the invisible VGA text buffer.
 */
static boot_initrd_t init_initrd(const multiboot_info_t *mbi)
{
	static initrd_ctx_t ctx;
	boot_initrd_t r = { 0, 0, 0, 0 };

	const multiboot_module_t *mod = find_module(mbi, "initrd");
	if (!mod)
		return r;

	void    *addr = (void *)(uintptr_t)mod->mod_start;
	uint32_t size = mod->mod_end - mod->mod_start;

	/* The initrd (and the PSF font inside it) is read in place through the
	 * identity map, which only covers the first 4 MiB. */
	if (!mb_below(mod->mod_start, size, 4u * 1024u * 1024u)) {
		r.bad_module = 2;
		return r;
	}

	if (initrd_mount(&ctx, addr, size) != 0) {
		r.bad_module = 1;
		return r;
	}
	vfs_mount(&initrd_vfs_ops, &ctx);
	vfs_set_mount_dev("initrd");
	r.mounted = 1;
	r.files   = (int)ctx.file_count;

	for (uint32_t i = 0; i < ctx.file_count; i++) {
		const initrd_entry_t *fe = &ctx.files[i];
		if (strcmp(fe->name, "FONT.PSF") == 0) {
			r.font = psf2_load(fe->data, fe->size) == 0 ? 1 : -1;
			break;
		}
	}
	return r;
}

static void report_initrd(const boot_initrd_t *r)
{
	if (r->bad_module == 2)
		printf("initrd: module lies above the 4 MiB identity map\r\n");
	else if (r->bad_module)
		printf("initrd: module is not a valid initrd image\r\n");
	if (!r->mounted)
		return;
	printf("initrd: %d file(s) from Multiboot module\r\n", r->files);
	if (r->font == 1) {
		const psf2_font_t *pf = psf2_get_font();
		printf("psf: FONT.PSF %dx%d, %d glyphs\r\n",
		       (int)pf->width, (int)pf->height, (int)pf->glyph_count);
	} else if (r->font < 0) {
		printf("psf: FONT.PSF parse failed\r\n");
	}
}

/*
 * init_storage -- probe the ATA bus and mount the first drive carrying a
 * filesystem we recognise (master first).  A real disk replaces any initrd
 * already mounted, which is why the loop is guarded by a local flag rather
 * than vfs_mounted().
 */
static ramdisk_t ramroot;

/* mount_ramroot -- the "root" module, a whole disk image GRUB loaded into RAM
 * (ROADMAP3 19.2).  Returns 1 if it became the VFS root. */
static int mount_ramroot(const multiboot_info_t *mbi)
{
	const multiboot_module_t *mod = find_module(mbi, "root");
	if (!mod)
		return 0;
	ramdisk_init(&ramroot, mod->mod_start, mod->mod_end - mod->mod_start);
	const char *fs = mount_blockdev(ramdisk_sector_read, ramdisk_sector_write,
	                                &ramroot, "ramdisk");
	if (!fs) {
		printf("root: module 'root' (%u KiB) has no recognised filesystem\r\n",
		       (unsigned)(ramroot.size / 1024));
		return 0;
	}
	printf("root: %s on ramdisk (%u KiB)\r\n", fs, (unsigned)(ramroot.size / 1024));
	return 1;
}

static void init_storage(const multiboot_info_t *mbi)
{
	int ram_root = mount_ramroot(mbi);
	printf("ata: %d drive(s)\r\n", ata_initialize());
	if (ram_root)
		return;     /* a live ramdisk root wins; never touch the machine's disks */

	static const int drives[2] = { ATA_MASTER, ATA_SLAVE };
	int any_drive = 0, mounted = 0;

	for (int i = 0; i < 2 && !mounted; i++) {
		if (!ata_drive_present(drives[i]))
			continue;
		any_drive = 1;

		const char *where = drives[i] == ATA_MASTER ? "master" : "slave";
		const char *fs    = mount_disk(drives[i]);
		if (fs) {
			mounted = 1;
			printf("fs: %s on primary %s\r\n", fs, where);
		} else {
			printf("fs: primary %s has no recognised filesystem\r\n", where);
		}
	}
	if (!any_drive)
		printf("fs: no disk detected\r\n");
}

/* init_pci_and_nic -- PCI enumeration, then the devices that hang off it. */
static void init_pci_and_nic(void)
{
	pci_enumerate();
	printf("pci: %d device(s)\r\n", pci_device_count);

	/* IDE Bus Master DMA needs PCI; falls back to PIO on any error. */
	if (ata_dma_init() == 0)
		printf("ata: DMA enabled\r\n");

	if (rtl8139_init() == 0 && net_init() == 0) {
		uint8_t mac[RTL8139_MAC_LEN];
		rtl8139_get_mac(mac);
		printf("net: rtl8139 %02x:%02x:%02x:%02x:%02x:%02x\r\n",
		       (unsigned)mac[0], (unsigned)mac[1], (unsigned)mac[2],
		       (unsigned)mac[3], (unsigned)mac[4], (unsigned)mac[5]);
	} else {
		printf("net: no NIC\r\n");
	}
}

/* init_display -- switch to the linear framebuffer GRUB negotiated, if any. */
static void init_display(const multiboot_info_t *mbi)
{
	if (!(mbi->flags & MULTIBOOT_FLAG_FB) ||
	    mbi->framebuffer_type != MULTIBOOT_FB_TYPE_RGB) {
		printf("vbe: no RGB framebuffer (text mode)\r\n");
		return;
	}

	vbe_info_t fb;
	fb.addr   = mbi->framebuffer_addr;
	fb.pitch  = mbi->framebuffer_pitch;
	fb.width  = mbi->framebuffer_width;
	fb.height = mbi->framebuffer_height;
	fb.bpp    = mbi->framebuffer_bpp;
	fb.type   = mbi->framebuffer_type;
	vbe_init(&fb);
	if (vbe_active())
		printf("vbe: %dx%dx%d framebuffer\r\n",
		       (int)fb.width, (int)fb.height, (int)fb.bpp);
}

/* init_cpus -- Local APIC, MP-table discovery and AP bring-up. */
static void init_cpus(void)
{
	apic_initialize();
	smp_initialize();
	if (smp_cpu_count > 1)
		smp_boot_aps();
	printf("smp: %d/%d CPU(s) online\r\n",
	       (int)(smp_cpu_count > 1 ? smp_cpus_online : 1), (int)smp_cpu_count);
}

static void print_banner(void)
{
	printf("  ___        _ _ \r\n");
	printf(" / _ \\ _   _(_) | ___  _ __  \r\n");
	printf("| | | | | | | | |/ _ \\| '_ \\ \r\n");
	printf("| |_| | |_| | | | (_) | | | |\r\n");
	printf(" \\__\\_\\__,__|_|_|\\___/|_| |_|\r\n\n");
}

/*
 * launch_user_shell -- load SHELL.ELF and enter ring 3 as the first process.
 * Returns only on failure, in which case the caller falls back to the
 * kernel's ring-0 shell.
 */
static void launch_user_shell(void)
{
	if (!vfs_mounted()) {
		printf("init: no filesystem, cannot load SHELL.ELF\r\n");
		return;
	}

	uint32_t *pd = paging_create_address_space();
	if (!pd)
		return;

	vma_t vmas[PROC_VMA_MAX];
	vma_init(vmas, PROC_VMA_MAX);
	uint32_t entry = elf_load_into("SHELL.ELF", pd, vmas);
	process_t *proc = entry ? process_create("shell", entry, (uint32_t)(uintptr_t)pd)
	                        : (process_t *)0;
	if (!proc) {
		pmm_free_page(pd);
		printf("init: SHELL.ELF not found, using the kernel shell "
		       "(build user programs with: cd user && make)\r\n");
		return;
	}

	for (int v = 0; v < PROC_VMA_MAX; v++)
		proc->vmas[v] = vmas[v];

	/* Ctrl-C on the text console interrupts this shell's foreground job. */
	console_shell_pid = (int)proc->pid;
	keyboard_set_intr_handler(process_console_interrupt);

	current_process = proc;
	proc->state     = PROC_RUNNING;
	paging_switch(proc->cr3);

	/* Updates the TSS and irets to ring 3; never returns. */
	process_launch();
	__builtin_unreachable();
}

/* The kernel's private copy of GRUB's boot info (kernel/mbcopy.h). */
static mbcopy_t boot_info;

static const void *mb_identity_rd(uint32_t phys) { return (const void *)(uintptr_t)phys; }
static uint32_t     mb_addr_of(const void *p)    { return (uint32_t)(uintptr_t)p; }

void kernel_main(void) {
	serial_initialize();
	gdt_initialize();
	idt_initialize();
	terminal_initialize();
	keyboard_initialize();
	scheduler_initialize();
	fpu_init();
	process_init();
	pit_initialize(100); /* 100 Hz  - 10 ms tick */
	syscall_initialize();

	/* GRUB's info lives wherever GRUB put it; only the first 16 MiB are mapped
	 * this early, and the PMM would later hand its pages out.  Keep a copy. */
	if (!mb_below(multiboot_info_ptr, sizeof(multiboot_info_t),
	              MBCOPY_BOOT_MAP_LIMIT)) {
		printf("boot: PANIC -- Multiboot info at 0x%x is above 16 MiB\r\n",
		       (unsigned)multiboot_info_ptr);
		for (;;) asm volatile("hlt");
	}
	mbcopy((const multiboot_info_t *)(uintptr_t)multiboot_info_ptr,
	       &boot_info, mb_identity_rd, mb_addr_of);
	multiboot_info_t *mbi = &boot_info.info;
	pmm_initialize(mbi);
	paging_initialize();
	kmalloc_initialize();

	/* Screen first, so every later line is visible.  The initrd (and its
	 * font) has to be mounted before that, but is reported afterwards. */
	boot_initrd_t initrd = init_initrd(mbi);
	init_display(mbi);
	report_initrd(&initrd);

	init_storage(mbi);
	init_pci_and_nic();
	init_cpus();
	mouse_initialize();
	printf("mouse: PS/2%s\r\n", mouse_has_wheel() ? " with wheel" : "");

	print_banner();
	printf("Kernel self-checks: type 'demo' at the shell prompt.\r\n\r\n");

	/* Push the whole shadow buffer to the screen so the background covers
	 * the area below the boot text, not just the rows that were written. */
	if (vbe_active()) {
		vbe_dirty_rows(0, mbi->framebuffer_height);
		vbe_flush();
	}

	launch_user_shell();
	shell_run();
}
