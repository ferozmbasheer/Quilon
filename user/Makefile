# user/Makefile — build all Quilon user-space programs and the disk image.
#
# Auto-discovery
# ──────────────
# Any subdirectory (except libc/) that contains a main.c is treated as a user
# program.  A new program is added by creating user/<name>/main.c — no changes
# to this Makefile are needed.
#
# Naming convention:  user/<dir>/main.c  →  user/<dir>/<dir>.elf
#                     on disk:               <DIR>.ELF  (uppercased)
#
# Targets
# ───────
#   make            — build libc + all user programs
#   make disk       — build + write every ELF into $(DISK)      (FAT16)
#   make ext2disk   — build + write every ELF into $(EXT2_DISK) (ext2, needs mke2fs)
#   make clean      — remove all build artefacts (including libc/)
#
# Variables
#   DISK       path to the FAT16 disk image  (default: ../disk.img)
#   EXT2_DISK  path to the ext2 disk image   (default: ../ext2.img)

CC = i686-elf-gcc

LIBC_DIR   = libc
LIBC_A     = $(LIBC_DIR)/libc.a
CRT0_O     = $(LIBC_DIR)/crt0.o

LIBGFX_DIR = libgfx
LIBGFX_A   = $(LIBGFX_DIR)/libgfx.a

# Flags for compiling user programs.
#
# -MMD -MP writes a .d file next to each .o listing the headers it included,
# so editing a libc header (dirent.h, sys/stat.h, …) rebuilds the programs
# that use it.  Without this a struct whose layout the kernel also knows —
# dirent_t is the sharp example — could silently go out of sync with the
# kernel after a header change, producing garbage at runtime from a build
# that looked clean.
CFLAGS  = -m32 -ffreestanding -fno-pie -fno-stack-protector -O2 -Wall \
          -MMD -MP \
          -I$(LIBC_DIR)/include -I$(LIBGFX_DIR)/include

# Flags for the final link step.
# LDLIBS must appear AFTER object files (linker scans left-to-right).
# libgfx before libc because libgfx calls malloc/free from libc.
LDFLAGS = -m32 -ffreestanding -nostdlib -fno-pie -T link.ld
LDLIBS  = -L$(LIBGFX_DIR) -lgfx -L$(LIBC_DIR) -lc -lgcc

# ── Auto-discover C programs ──────────────────────────────────────────────────
# Scan for */main.c, strip the filename, exclude libc/ and wm/
# (wm has a custom link rule below that bundles all graphical apps).
PROG_DIRS := $(filter-out libc wm,$(patsubst %/main.c,%,$(wildcard */main.c)))
# Each dir produces <dir>/<dir>.elf; wm is added manually.
PROG_ELFS := $(foreach d,$(PROG_DIRS),$(d)/$(d).elf) wm/wm.elf

# Assembly demo: lives at user/hello.S, defines its own _start, no libc.
ASM_ELFS = hello.elf

# Extra data files copied onto both disk images (name = uppercased basename).
DATA_FILES = lua/test.lua tcc/tcctest.c

# TinyCC's runtime on the FAT16 disk (DEST=SRC pairs, see tools/make_disk.py):
# /TCC/INCLUDE (our libc headers + tcc's stdarg/stddef/stdbool/varargs) and
# /TCC/LIB (libc.a, crt0.o, libtcc1.a).  ext2 would need case-matching names, so
# it is FAT16-only for now.
TCC_LIBC_HDRS := $(shell find libc/include -type f)
TCC_TREE = $(foreach h,$(TCC_LIBC_HDRS),tcc/include/$(patsubst libc/include/%,%,$(h))=$(h)) \
           $(foreach h,stdarg.h stddef.h stdbool.h varargs.h,tcc/include/$(h)=tcc/tccsrc/include/$(h)) \
           tcc/lib/libc.a=$(LIBC_A) tcc/lib/crt0.o=$(CRT0_O) tcc/lib/libtcc1.a=tcc/libtcc1.a

# libtcc1.a: the 64-bit-arithmetic / alloca helpers tcc-compiled code links against.
tcc/libtcc1.o: tcc/tccsrc/lib/libtcc1.c
	$(CC) -m32 -ffreestanding -fno-pie -fno-stack-protector -O2 -w -c -o $@ $<
tcc/alloca86.o: tcc/tccsrc/lib/alloca86.S
	$(CC) -m32 -c -o $@ $<
tcc/libtcc1.a: tcc/libtcc1.o tcc/alloca86.o
	i686-elf-ar rcs $@ $^

# Disk image path (override: make disk DISK=/path/to/disk.img)
DISK ?= ../disk.img

.PHONY: all clean libc libgfx disk ext2disk

all: libc libgfx $(ASM_ELFS) $(PROG_ELFS)

# ── libc ──────────────────────────────────────────────────────────────────────
libc:
	$(MAKE) -C $(LIBC_DIR)

# ── libgfx ────────────────────────────────────────────────────────────────────
libgfx: libc
	$(MAKE) -C $(LIBGFX_DIR)

# ── Assembly hello demo ───────────────────────────────────────────────────────
hello.o: hello.S
	$(CC) -m32 -ffreestanding -fno-pie -c -o $@ $<

hello.elf: hello.o link.ld
	$(CC) -m32 -ffreestanding -nostdlib -fno-pie -T link.ld -o $@ hello.o

# ── Generic compile rule for any discovered main.c ────────────────────────────
%/main.o: %/main.c
	$(CC) $(CFLAGS) -c -o $@ $<

# ed runs programs with exec()/wait() (no system() on Quilon).
ed/main.o: CFLAGS += -DQUILON

# ── Per-program link rule (generated for each discovered directory) ────────────
# A program may also keep extra sources in <dir>/src/*.c (e.g. user/lua, a
# vendored third-party tree); they are compiled with the same flags and linked in.
define PROG_link
$(1)_SRCOBJS := $$(patsubst %.c,%.o,$$(wildcard $(1)/src/*.c))
$(1)/$(1).elf: $$(CRT0_O) $(1)/main.o $$($(1)_SRCOBJS) $$(LIBGFX_A) $$(LIBC_A) link.ld
	$$(CC) $$(LDFLAGS) -o $$@ $$(CRT0_O) $(1)/main.o $$($(1)_SRCOBJS) $$(LDLIBS)
$(1)/src/%.o: $(1)/src/%.c
	$$(CC) $$(CFLAGS) -c -o $$@ $$<
endef
$(foreach d,$(PROG_DIRS),$(eval $(call PROG_link,$(d))))

# TinyCC (ROADMAP3 17.3): single translation unit (tcc.c = main.c includes the rest
# from tccsrc/); target i386, static only, Quilon libc shims via quilon_compat.h.
tcc/%.o: CFLAGS += -Os -std=gnu99 -Itcc/tccsrc -Itcc -DTCC_TARGET_I386=1 -DONE_SOURCE=1 \
                   -include tcc/quilon_compat.h -Wno-unused-function -Wno-misleading-indentation \
                   -Wno-unused-but-set-variable -Wno-implicit-fallthrough -Wno-format -Wno-parentheses

# Lua (ROADMAP3 17.1): vendored C99 sources; only the include path and dialect differ.
lua/%.o: CFLAGS += -std=gnu99 -Ilua/src -Wno-unused-function -Wno-misleading-indentation

# ── Desktop wallpaper (ROADMAP3 18.5) ────────────────────────────────────────
# The disk gets /desktop.bmp, which the WM loads at startup:
#   (default)                 the demo scene from tools/make_wallpaper.py
#   WALLPAPER=path/to/x.bmp   your own (24/32-bit uncompressed BMP)
#   WALLPAPER=none            no wallpaper (plain desktop colour)
# The top-level Makefile turns a path absolute before it gets here.
ifeq ($(WALLPAPER),none)
WALLPAPER_FILES =
else ifeq ($(WALLPAPER),)
WALLPAPER_FILES = desktop.bmp
desktop-demo.bmp: ../tools/make_wallpaper.py
	python3 ../tools/make_wallpaper.py $@
desktop.bmp: desktop-demo.bmp
	cp $< $@
.PHONY: desktop.bmp
else
WALLPAPER_FILES = desktop.bmp
desktop.bmp: $(WALLPAPER)
	cp $< $@
.PHONY: desktop.bmp
endif

# ── Disk image ────────────────────────────────────────────────────────────────
disk: all $(WALLPAPER_FILES) tcc/libtcc1.a
	python3 ../tools/make_disk.py $(DISK) $(ASM_ELFS) $(PROG_ELFS) $(WALLPAPER_FILES) $(DATA_FILES) $(TCC_TREE)

# ext2 image with the same contents (section 16.2).  Needs mke2fs on the host.
# The kernel probes ext2 before FAT16, so booting with this image attached
# instead of disk.img exercises the ext2 driver.
EXT2_DISK ?= ../ext2.img

ext2disk: all $(WALLPAPER_FILES)
	python3 ../tools/make_ext2_disk.py $(EXT2_DISK) $(ASM_ELFS) $(PROG_ELFS) $(WALLPAPER_FILES) $(DATA_FILES)

# ── WM: bundles the compositor + all graphical apps into one ELF ─────────────
# Apps are clone(CLONE_VM) threads; no IPC needed — they share WM heap.

WM_CFLAGS = $(CFLAGS) -Iwm

wm/main.o: wm/main.c wm/wm.h
	$(CC) $(WM_CFLAGS) -c -o $@ wm/main.c

wm/wm_compositor.o: wm/wm_compositor.c wm/wm.h
	$(CC) $(WM_CFLAGS) -c -o $@ wm/wm_compositor.c

gterm/gterm_app.o: gterm/gterm_app.c gterm/gterm.h wm/wm.h
	$(CC) $(WM_CFLAGS) -c -o $@ gterm/gterm_app.c

clock/clock_app.o: clock/clock_app.c wm/wm.h
	$(CC) $(WM_CFLAGS) -c -o $@ clock/clock_app.c

filebr/filebr_app.o: filebr/filebr_app.c wm/wm.h
	$(CC) $(WM_CFLAGS) -c -o $@ filebr/filebr_app.c

wm/widgets.o: wm/widgets.c wm/widgets.h wm/wm.h
	$(CC) $(WM_CFLAGS) -c -o $@ wm/widgets.c

wm/power_app.o: wm/power_app.c wm/wm.h
	$(CC) $(WM_CFLAGS) -c -o $@ wm/power_app.c

textview/textview_app.o: textview/textview_app.c wm/wm.h
	$(CC) $(WM_CFLAGS) -c -o $@ textview/textview_app.c

WM_OBJS = wm/main.o wm/wm_compositor.o wm/power_app.o wm/widgets.o \
          gterm/gterm_app.o \
          clock/clock_app.o \
          filebr/filebr_app.o \
          textview/textview_app.o

wm/wm.elf: $(CRT0_O) $(WM_OBJS) $(LIBGFX_A) $(LIBC_A) link.ld
	$(CC) $(LDFLAGS) -o $@ $(CRT0_O) $(WM_OBJS) $(LDLIBS)

PROG_OBJS := $(foreach d,$(PROG_DIRS),$(d)/main.o) $(patsubst %.c,%.o,$(wildcard */src/*.c))

# ── Header dependencies ───────────────────────────────────────────────────────
# Pull in the .d files written by -MMD (missing ones are ignored on a clean
# tree, hence the leading '-').
DEPS := $(PROG_OBJS:.o=.d) $(WM_OBJS:.o=.d)
-include $(DEPS)

# ── Clean ─────────────────────────────────────────────────────────────────────

clean:
	$(MAKE) -C $(LIBC_DIR) clean
	$(MAKE) -C $(LIBGFX_DIR) clean
	rm -f desktop.bmp desktop-demo.bmp hello.o $(ASM_ELFS) $(PROG_OBJS) $(PROG_ELFS) $(WM_OBJS) \
	      $(PROG_OBJS:.o=.d) $(WM_OBJS:.o=.d)
