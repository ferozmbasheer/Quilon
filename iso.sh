#!/bin/sh
set -e
. ./build.sh

mkdir -p isodir
mkdir -p isodir/boot
mkdir -p isodir/boot/grub

cp sysroot/boot/quilon.kernel isodir/boot/quilon.kernel

# Build initrd containing the PSF2 bitmap font
python3 tools/make_initrd.py isodir/boot/initrd.img \
    FONT.PSF=tools/Uni2-TerminusBold16-psf2.psf

cat > isodir/boot/grub/grub.cfg << EOF
set timeout=1
set default=0
menuentry "quilon" {
	multiboot /boot/quilon.kernel
	module /boot/initrd.img initrd
}
EOF

# A hybrid ISO boots under both BIOS (i386-pc) and UEFI (x86_64-efi) only if
# grub-mkrescue finds both platform directories (Debian: grub-pc-bin and
# grub-efi-amd64-bin).  Warn, don't fail: the dev ISO works either way.
for plat in i386-pc x86_64-efi; do
	if [ ! -d "/usr/lib/grub/$plat" ] && [ ! -d "/usr/share/grub/$plat" ]; then
		echo "iso: warning: GRUB platform '$plat' not installed -- the ISO will not boot that way" >&2
	fi
done

grub-mkrescue -o quilon.iso isodir
