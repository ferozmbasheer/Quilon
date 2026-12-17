# Quilon — guide for Claude Code

Quilon is an educational i386 (x86-32) operating system. Read
[ARCHITECTURE.md](ARCHITECTURE.md) for the system map and [BUILD.md](BUILD.md)
for toolchain details.

## Commands

```sh
make          # build kernel + libc (needs i686-elf cross toolchain)
make test     # host unit-test suite (host gcc only) — run on every change
make run      # boot under QEMU (GUI)
make smoke    # headless QEMU boot smoke test
make ktest    # headless in-OS kernel regression tests (user/ktest) — run on kernel changes
make wmtest   # headless desktop test: open/close terminals via the mouse, then
              #   resize / maximize / restore / minimize + Alt-Tab restore (18.3),
              #   then taskbar focus / minimize / restore (18.4)
make kbdtest  # headless keyboard test: shift, arrows, Ctrl-C (text + desktop)
make termtest # headless: `exit` in a terminal window closes it (nested shell doesn't)
make eventtest # headless 18.2 events: fast click, Alt-Tab, Alt-F4, wheel present
make powertest # headless: shell `poweroff` and the desktop Power button stop QEMU
make tcctest  # headless 17.3: cc.elf (TinyCC) compiles TCCTEST.C inside the OS, then runs it
make edtest   # headless 17.2: ed.elf edits + saves a file, then the shell cats it
make luatest  # headless 17.1: lua.elf runs user/lua/test.lua inside the OS
make hwsimtest # headless UEFI boot of the live ISO on the hwsim machine (q35 + OVMF, no IDE/NIC);
              #   needs the ring-3 banner and a 32 bpp framebuffer
make appstest # headless 18.5: Files opens a .txt in Textview and runs an .elf
              #   in a Terminal (which closes on a key after the program exits)
make disk     # rebuild the FAT16 disk.img
make ext2disk # rebuild ext2.img (needs host mke2fs)
make clean
```

`make` wraps the shell scripts (`config.sh` → `headers.sh`/`build.sh` →
`iso.sh` → `qemu.sh`), which remain the source of truth.

## Layout

- `kernel/arch/i386/` — boot, GDT/IDT, paging, PMM, PIT, SMP/APIC, drivers
  (ata, mouse, rtl8139, pci, vbe, psf, tty, serial).
- `kernel/kernel/` — portable kernel: scheduler, process, syscall, signal, vfs,
  fat16, elf, initrd, pipe, vma, net, kmalloc, keyboard, and the in-kernel shell.
- `kernel/include/kernel/` — public kernel headers.
- `libc/` — freestanding libc (built as `libk.a` for the kernel).
- `user/` — ring-3: `libc`, `libgfx`, `wm` (+ compositor), `shell`, and apps.
- `tests/` — host unit tests + `framework.h`.
- `tools/` — disk/initrd builders, font converter, `smoke_test.sh`,
  `new_test.sh`.

## Conventions to respect

- **Dual shell:** changes to shell commands must be made in BOTH
  `kernel/kernel/shell.c` and `user/shell/main.c`.
- **Validate user pointers** in any new syscall: use the existing
  `uap_ok` / `uap_str_ok` / `copyout` helpers in `kernel/kernel/syscall.c`
  (they check the range against the process VMA table). Do not dereference raw
  user pointers.
- **IRQ-safe locks:** a lock or state shared between thread and interrupt/
  exception context MUST disable interrupts while held
  (`spinlock_acquire_irqsave`). This was the source of multiple hard freezes.
- **Tests are host-compiled.** Add one for new kernel logic
  (`tools/new_test.sh <name>`, then wire into `tests/Makefile`). Guard
  hardware-only code with `#ifdef __is_kernel`.
- **Don't commit build artifacts** — `.gitignore` already covers them.

## Build gotcha (important)

`make disk` rebuilds **only** the userspace disk image (`disk.img`); it does
**not** rebuild the kernel ISO. To test a **kernel** change you must run
`./iso.sh` (or top-level `make`/`make run`, which chain it). Booting after a
bare `make disk` runs a stale kernel — this wasted real debugging time.

## Roadmap / progress

Current status and plan: [ROADMAP3.md](ROADMAP3.md). **Section 17 is done: libc + FPU (17.0.3), Lua (17.1), ed (17.2), TinyCC self-hosting (17.3)**; **done through Section 16**
(graphical desktop stable; BSD sockets + DNS + wget; ATA Bus Master DMA; ext2
read-only, booting off an ext2 disk) and Section 18 (desktop polish; 18.1 idle, damage-driven WM loop,
18.2 richer input events, 18.3 window operations, 18.4 taskbar (Apps menu,
window list, RTC tray clock) and 18.5 widget kit + app upgrades (scrollbars,
Files path bar / open .elf in a Terminal, terminal scrollback + scrollbar, a
demo wallpaper on both disks -- `WALLPAPER=file.bmp|none` overrides) are
done). Section 19 (added
2026-12) covers booting real laptops from a Ventoy USB: hybrid BIOS/UEFI ISO,
ramdisk root, `make hwsim`, ACPI lite, klog/panic screen; independent of 17.
19.1/19.2/19.4 are partly done (the live ISO boots under BIOS, **not yet UEFI**).
**Next:** all eight "Open Gaps (review 2026-12-17)" in ROADMAP3 are fixed (the live ISO
now boots to the desktop under UEFI; gap 5's safe-mode entry / `make usb` / `i386-efi`
and gap 3's 24 bpp libgfx, USB-only input and Ventoy runs are left). Then the rest of
17.0 (writable root / ext2 write, precise errnos) and Section 19 (19.3 command line,
19.5 ACPI/MADT). The WM was reworked from CLONE_VM threads to a
**single-threaded event loop** (apps = callbacks) — see `resume.md` and the
"WM architecture" / "thread concurrency" project memories.

A pre-§17 stability review is tracked in [REVIEW.md](REVIEW.md) (items A–J
fixed -- J was `context_switch` not saving EFLAGS; precise errnos and a few
polish items still open). Keep its
statuses current when touching those areas, and add a `user/ktest` check
(shown to fail without the fix) for any new kernel bug fix.

Two filesystems are mounted through the same VFS: the kernel probes **ext2**
first and falls back to **FAT16**. `make disk` builds the FAT16 `disk.img`;
`make ext2disk` builds `ext2.img` (needs host `mke2fs`).
`VFS_NAME_MAX` (kernel) and `DIRENT_NAME_MAX` (user libc) are a shared ABI and
must stay equal.

A longer-form project memory lives under
`.claude/projects/.../memory/` (indexed by `MEMORY.md`). **`resume.md`** at the
repo root is the handoff doc for continuing after a context reset.
