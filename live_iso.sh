#!/bin/sh
# live_iso.sh -- build quilon-live.iso, a self-contained hybrid BIOS+UEFI ISO for
# a USB stick (Ventoy) or a laptop (ROADMAP3 19.1/19.2).
#
# Unlike quilon.iso (which expects the root filesystem on an IDE disk), this
# one carries the whole user-space disk image as a GRUB module ("root") that
# the kernel mounts as a RAM disk, so it needs no disk driver at all.  Writes
# to it live only in RAM.  The machine's own disks are never touched.
#
#   ./live_iso.sh              # root = disk.img (FAT16)
#   ROOT_IMG=ext2.img ./live_iso.sh
set -e
. ./build.sh

ROOT_IMG="${ROOT_IMG:-disk.img}"
./create_disk.sh
[ -f "$ROOT_IMG" ] || { echo "live_iso: $ROOT_IMG not found" >&2; exit 1; }

D=isodir-live
mkdir -p $D/boot/grub
cp sysroot/boot/quilon.kernel $D/boot/quilon.kernel
python3 tools/make_initrd.py $D/boot/initrd.img \
    FONT.PSF=tools/Uni2-TerminusBold16-psf2.psf
cp "$ROOT_IMG" $D/boot/root.img

cat > $D/boot/grub/grub.cfg << 'CFG'
# Video mode: the kernel's Multiboot header asks for 1280x800x32 (GRUB-on-UEFI
# ignores gfxpayload for Multiboot 1, so the header is the only lever).
insmod all_video
set timeout=3
set default=0
menuentry "Quilon (live, RAM disk root)" {
	multiboot /boot/quilon.kernel
	module /boot/initrd.img initrd
	module /boot/root.img root
}
CFG

for plat in i386-pc x86_64-efi; do
	if [ ! -d "/usr/lib/grub/$plat" ] && [ ! -d "/usr/share/grub/$plat" ]; then
		echo "live_iso: warning: GRUB platform '$plat' not installed -- no boot under that firmware" >&2
	fi
done

grub-mkrescue -o quilon-live.iso $D
echo "live_iso: quilon-live.iso ($(du -h quilon-live.iso | cut -f1)), root = $ROOT_IMG"
