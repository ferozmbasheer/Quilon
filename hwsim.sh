#!/bin/sh
# hwsim.sh -- boot quilon-live.iso the way a modern laptop would (ROADMAP3 19.4):
# q35 (AHCI, no IDE at 0x1F0), OVMF UEFI firmware, no NIC, no serial, 4 GiB, 4 CPUs.
#   ./hwsim.sh            GUI window
#   HWSIM_HEADLESS=1 HWSIM_SHOT=out.ppm HWSIM_SECS=25 ./hwsim.sh   boot, screendump, quit
set -e
. ./config.sh
[ -f quilon-live.iso ] || ./live_iso.sh
BIOS=/usr/share/ovmf/OVMF.fd
[ -f "$BIOS" ] || BIOS=/usr/share/OVMF/OVMF_CODE_4M.fd
RES="${HWSIM_RES:-}"
VGA="-device VGA${RES:+,xres=${RES%x*},yres=${RES#*x}}"
COMMON="-machine q35 -m 4G -smp 4 -bios $BIOS -cdrom quilon-live.iso -boot d -nic none $VGA"
if [ "$HWSIM_HEADLESS" = 1 ]; then
    MON=$(mktemp -u /tmp/hwsim.XXXXXX.mon)
    qemu-system-x86_64 $COMMON -display none -monitor "unix:$MON,server,nowait" &
    Q=$!
    sleep "${HWSIM_SECS:-25}"
    [ -n "$HWSIM_SHOT" ] && echo "screendump $HWSIM_SHOT" | python3 -c "
import socket,sys,time
s=socket.socket(socket.AF_UNIX);s.connect('$MON');time.sleep(.3)
s.send((sys.stdin.read()+'\n').encode());time.sleep(1)"
    kill $Q 2>/dev/null || true
    rm -f "$MON"
else
    exec qemu-system-x86_64 $COMMON -display gtk
fi
