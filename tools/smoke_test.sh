#!/bin/sh
# smoke_test.sh — headless QEMU boot smoke test.
#
# Boots the freshly built ISO under QEMU with no graphical display, captures the
# serial console to a log, and decides pass/fail without human interaction. This
# is the automatable version of `./qemu.sh` and is intended for use from
# `make smoke` (and, later, CI).
#
# Pass/fail logic:
#   * FAIL  if the serial log contains a panic / CPU-exception marker
#           (see FAIL_PATTERN below), OR if QEMU itself errors out.
#   * If SMOKE_SENTINEL is set, additionally REQUIRE that string to appear in
#     the log (strong check — proves boot reached a known-good point).
#   * If SMOKE_SENTINEL is empty, PASS as long as QEMU ran for the full timeout
#     without hitting a FAIL_PATTERN (weak check — proves it didn't crash).
#
# Tunables (environment variables):
#   SMOKE_TIMEOUT   seconds to let the VM run            (default 30)
#   SMOKE_SENTINEL  success string to require in the log (default empty)
#   FAIL_PATTERN    egrep pattern marking a crash        (default below)
#   SMOKE_DISK      disk image to attach                 (default disk.img)
#                   e.g. SMOKE_DISK=ext2.img to boot the ext2 image built by
#                   `make -C user ext2disk` (section 16.2)
#   RAMROOT=1       boot quilon-live.iso with NO disk: the root filesystem is the
#                   RAM disk module inside the ISO (ROADMAP3 19.2)
#   HWSIM=1         like RAMROOT=1 but on the laptop-like machine of hwsim.sh:
#                   q35 + OVMF (UEFI), no IDE/NIC, 4 GiB, 4 CPUs; only a serial
#                   log is added so the result can be read (`make hwsimtest`,
#                   ROADMAP3 19.4).  HWSIM_RES=WxH picks the VGA mode.
#   SMOKE_SHOT=f.ppm  save a screendump to f.ppm when the sentinel is reached.
#   SMOKE_KEYS      text to type into the shell once its prompt is up, via the
#                   QEMU monitor (tools/qemu_type.py); "\n" is Enter.
#                   e.g. SMOKE_KEYS='exec ktest.elf\n' SMOKE_SENTINEL='KTEST: ALL PASS'
#                   is what `make ktest` runs.  Braces add mouse/pacing
#                   commands -- see tools/qemu_type.py.
#   SMOKE_SENTINEL_COUNT  require the sentinel at least this many times
#                   (default 1); `make wmtest` uses it to count shell exits.
#   SMOKE_ALSO / SMOKE_ALSO_COUNT  a second string the log must contain at
#                   least SMOKE_ALSO_COUNT (default 1) times, checked once the
#                   sentinel has stopped the run -- `make termtest`.
#   SMOKE_EXPECT_EXIT  1 = the VM must switch itself off (QEMU exits on its
#                   own before the timeout) -- `make powertest`.  The sentinel
#                   no longer stops the run early; it is still required.
#
# Example (strong check — the kernel prints these milestone banners on boot):
#   SMOKE_SENTINEL='=== Section 7'         make smoke   # reached user space
#   SMOKE_SENTINEL='launching SHELL.ELF'   make smoke   # ring-3 shell launched
set -e

SCRIPT_DIR=$(cd "$(dirname "$0")/.." && pwd)
cd "$SCRIPT_DIR"

SMOKE_TIMEOUT="${SMOKE_TIMEOUT:-30}"
# Default: the ring-3 shell's banner, so a boot that hangs before user space
# fails instead of "passing" by not crashing.  SMOKE_SENTINEL='' disables it.
SMOKE_SENTINEL="${SMOKE_SENTINEL-Type 'help' for a list of commands.}"
SMOKE_DISK="${SMOKE_DISK:-disk.img}"
SMOKE_KEYS="${SMOKE_KEYS:-}"
SMOKE_SENTINEL_COUNT="${SMOKE_SENTINEL_COUNT:-1}"
SMOKE_EXPECT_EXIT="${SMOKE_EXPECT_EXIT:-0}"
SMOKE_ALSO="${SMOKE_ALSO:-}"
SMOKE_ALSO_COUNT="${SMOKE_ALSO_COUNT:-1}"
SMOKE_PROMPT="${SMOKE_PROMPT:-Type 'help' for a list of commands.}"
FAIL_PATTERN="${FAIL_PATTERN:-PANIC|Kernel panic|Exception|Unhandled interrupt|Triple fault|General Protection}"

# Build the ISO and user disk (reuses the existing script chain).
. ./config.sh
RAMROOT="${RAMROOT:-0}"
HWSIM="${HWSIM:-0}"
[ "$HWSIM" = 1 ] && RAMROOT=1
if [ "$RAMROOT" = 1 ]; then
    # Live image: root filesystem is a RAM disk module inside the ISO, and the
    # VM gets no disk at all (ROADMAP3 19.2).
    ./live_iso.sh
    BOOT_ISO=quilon-live.iso
    DISK_ARGS=""
else
    ./iso.sh
    ./create_disk.sh
    BOOT_ISO=quilon.iso
    DISK_ARGS="-drive file=$SMOKE_DISK,format=raw,if=ide,index=1"
fi

LOG=$(mktemp /tmp/quilon-smoke.XXXXXX.log)
MON=$(mktemp -u /tmp/quilon-smoke.XXXXXX.mon)
FAIL_LOG="${SMOKE_FAIL_LOG:-$SCRIPT_DIR/smoke-fail.log}"
trap 'rm -f "$LOG" "$MON"' EXIT
# Keep the full serial log of a failing run for diagnosis (gitignored).
fail() { cp "$LOG" "$FAIL_LOG" 2>/dev/null; echo "$1"; echo "smoke: full serial log kept in $FAIL_LOG"; exit 1; }

QEMU="qemu-system-$(./target-triplet-to-arch.sh "$HOST")"
if [ "$HWSIM" = 1 ]; then
    # The 64-bit OVMF firmware needs the x86_64 binary (same as hwsim.sh).
    QEMU=qemu-system-x86_64
    BIOS=/usr/share/ovmf/OVMF.fd
    [ -f "$BIOS" ] || BIOS=/usr/share/OVMF/OVMF_CODE_4M.fd
    [ -f "$BIOS" ] || { echo "smoke: OVMF firmware not found"; exit 2; }
    HW_RES="${HWSIM_RES:-}"
    HW_VGA="-device VGA${HW_RES:+,xres=${HW_RES%x*},yres=${HW_RES#*x}}"
    MACHINE_ARGS="-machine q35 -m 4G -smp 4 -bios $BIOS -nic none $HW_VGA"
else
    MACHINE_ARGS="-device rtl8139,netdev=net0 -netdev user,id=net0 -smp 2"
fi
command -v "$QEMU" >/dev/null 2>&1 || {
    echo "smoke: $QEMU not found on PATH"; exit 2; }
command -v timeout >/dev/null 2>&1 || {
    echo "smoke: 'timeout' (coreutils) not found on PATH"; exit 2; }

echo "smoke: booting (timeout ${SMOKE_TIMEOUT}s, sentinel='${SMOKE_SENTINEL:-<none>}')..."

# -display none + -serial file: fully headless. -no-reboot so a triple fault
# stops the VM instead of looping. timeout bounds the run; 124 == timed out,
# which is the EXPECTED exit for a VM that boots and idles at a prompt.
set +e
TYPER_PID=
if [ -n "$SMOKE_KEYS" ]; then
    python3 tools/qemu_type.py "$MON" "$LOG" "$SMOKE_PROMPT" "$SMOKE_KEYS" &
    TYPER_PID=$!
fi
timeout "${SMOKE_TIMEOUT}" "$QEMU" \
    -monitor "unix:$MON,server,nowait" \
    -boot order=d \
    -cdrom "$BOOT_ISO" \
    $DISK_ARGS \
    $MACHINE_ARGS \
    -display none \
    -no-reboot \
    -serial "file:$LOG" &
QEMU_PID=$!

shot() {
    [ -n "$SMOKE_SHOT" ] || return 0
    echo "screendump $SMOKE_SHOT" | python3 -c "
import socket,sys,time
s=socket.socket(socket.AF_UNIX);s.connect('$MON');time.sleep(.3)
s.send((sys.stdin.read()+'\\n').encode());time.sleep(1)" 2>/dev/null || true
}
SMOKE_SHOT="${SMOKE_SHOT:-}"

# Stop early once the outcome is known -- the sentinel has appeared often
# enough, or a crash marker has -- instead of always sitting out the timeout.
# Without a sentinel the run must last the full timeout (that IS the test).
# Give a just-matched sentinel a moment so trailing output lands in the log.
while kill -0 "$QEMU_PID" 2>/dev/null; do
    sleep 1
    if grep -Eq "$FAIL_PATTERN" "$LOG" 2>/dev/null; then
        sleep 1; kill "$QEMU_PID" 2>/dev/null; break
    fi
    if [ "$SMOKE_EXPECT_EXIT" != 1 ] && [ -n "$SMOKE_SENTINEL" ] &&
       [ "$(grep -cF "$SMOKE_SENTINEL" "$LOG" 2>/dev/null || true)" -ge "$SMOKE_SENTINEL_COUNT" ]; then
        sleep 1; shot; kill "$QEMU_PID" 2>/dev/null; break
    fi
done
wait "$QEMU_PID"
qrc=$?
[ -n "$TYPER_PID" ] && { kill "$TYPER_PID" 2>/dev/null; wait "$TYPER_PID" 2>/dev/null; }
set -e

echo "----- serial log (tail) -----"
tail -n 40 "$LOG" || true
echo "-----------------------------"

if grep -Eq "$FAIL_PATTERN" "$LOG"; then
    fail "smoke: FAIL — crash marker found in serial log"
fi

# The VM had to power itself off: QEMU exits 0 on an ACPI shutdown, 124 if
# `timeout` had to stop it.
if [ "$SMOKE_EXPECT_EXIT" = 1 ] && [ "$qrc" != 0 ]; then
    fail "smoke: FAIL — the VM did not power off (QEMU status $qrc)"
fi

if [ -n "$SMOKE_ALSO" ]; then
    also=$(grep -cF "$SMOKE_ALSO" "$LOG" || true)
    [ "$also" -ge "$SMOKE_ALSO_COUNT" ] ||
        fail "smoke: FAIL — '$SMOKE_ALSO' found $also/$SMOKE_ALSO_COUNT times"
fi

if [ -n "$SMOKE_SENTINEL" ]; then
    found=$(grep -cF "$SMOKE_SENTINEL" "$LOG" || true)
    if [ "$found" -ge "$SMOKE_SENTINEL_COUNT" ]; then
        echo "smoke: PASS — sentinel found ($found/$SMOKE_SENTINEL_COUNT)"
        exit 0
    fi
    fail "smoke: FAIL — sentinel '$SMOKE_SENTINEL' found $found/$SMOKE_SENTINEL_COUNT times"
fi

# No sentinel configured: a clean run (timed out == still alive, or exited 0)
# with no crash markers counts as a pass.
if [ "$qrc" = "124" ] || [ "$qrc" = "0" ]; then
    echo "smoke: PASS — booted ${SMOKE_TIMEOUT}s with no crash markers"
    echo "       (set SMOKE_SENTINEL to a boot-banner string for a stronger check)"
    exit 0
fi

fail "smoke: FAIL — QEMU exited with status $qrc"
