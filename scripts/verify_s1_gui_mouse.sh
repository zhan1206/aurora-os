#!/bin/bash
# S1 acceptance: "GUI mouse wiring" (docs/RELEASE-1.0-BACKLOG.md S1).
#
# Proves, end to end and on the real UEFI/GOP boot path:
#   1. the compositor's 12x19 cursor bitmap is visible in QMP screendumps and
#      follows QMP `input-send-event` relative motion for the default PS/2
#      mouse (two screendumps, two distinct cursor positions, exact delta);
#   2. clicking a window raises+focuses it: the serial log shows
#      `drm: focus changed to "..."` and the title-bar/overlap pixels change
#      accordingly (two windows, both click targets);
#   3. the two `[PASS] drm-input:` self-test lines and the complete
#      "All Tests Passed (N executed, N recorded, 0 failed)" banner.
#
# The script builds its own ESP image and uses a private temp directory for
# the QMP socket / OVMF VARS / screendumps: the shared /tmp paths some older
# harnesses use are raced by the parallel 1.0 backlog worktrees.
#
# Usage:
#   bash scripts/verify_s1_gui_mouse.sh
# Env:
#   AURORA_ACCEL=kvm|tcg        (default: tcg - portable CI reference)
#   S1_BOOT_TIMEOUT=<seconds>   (default 360 for TCG, 180 for KVM)
#
# Exit: 0 only on RESULT: PASS, 1 on FAIL, 2 on missing build artifacts.
set -u
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]:-$0}")" && pwd)"
WS="$(dirname "$SCRIPT_DIR")"
cd "$WS" || exit 2

AURORA_ACCEL="${AURORA_ACCEL:-tcg}"
BOOT_TIMEOUT="${S1_BOOT_TIMEOUT:-}"
if [ -z "$BOOT_TIMEOUT" ]; then
  case "$AURORA_ACCEL" in
    kvm) BOOT_TIMEOUT=180 ;;
    *)   BOOT_TIMEOUT=360 ;;
  esac
fi

LOADER_EFI="build/BOOTX64.EFI"
KERNEL_ELF="build/kernel.elf"
if [ ! -f "$LOADER_EFI" ] || [ ! -f "$KERNEL_ELF" ]; then
  echo "RESULT: FAIL (build missing; run: make -j8 WERROR=1 && make uefi)"
  exit 2
fi

CODE=""
VARS_SRC=""
for c in /usr/share/OVMF/OVMF_CODE_4M.fd /usr/share/OVMF/OVMF_CODE.fd; do
  [ -f "$c" ] && CODE="$c" && break
done
for v in /usr/share/OVMF/OVMF_VARS_4M.fd /usr/share/OVMF/OVMF_VARS.fd; do
  [ -f "$v" ] && VARS_SRC="$v" && break
done
if [ -z "$CODE" ] || [ -z "$VARS_SRC" ]; then
  echo "RESULT: FAIL (no OVMF firmware in this environment)"
  exit 2
fi

LOGDIR="$WS/scripts/logs"
SHOTS="$LOGDIR/s1_gui_mouse"
mkdir -p "$LOGDIR" "$SHOTS" 2>/dev/null || true
SERIAL="$LOGDIR/s1_gui_mouse_serial.log"
PYLOG="$LOGDIR/s1_gui_mouse_verify.log"

WORK="$(mktemp -d "${TMPDIR:-/tmp}/aurora_s1_verify.XXXXXX")" || {
  echo "RESULT: FAIL (mktemp failed)"; exit 2; }
cleanup() {
  # Leave the small evidence files (serial/screendumps) in scripts/logs/ but
  # drop the multi-megabyte ESP/OVMF images from the temp dir.
  rm -rf "$WORK"
}
trap cleanup EXIT

ESP="$WORK/esp.img"
FAT="$WORK/esp_fat.img"
echo "=== [1/3] building private ESP image in $WORK ==="
dd if=/dev/zero of="$ESP" bs=1M count=64 status=none || {
  echo "RESULT: FAIL (dd ESP)"; exit 2; }
printf 'label: dos\nstart=2048, size=%d, type=ef\n' $((64 * 2048 - 2048)) |
  sfdisk --quiet "$ESP" >/dev/null 2>&1 || {
  echo "RESULT: FAIL (sfdisk)"; exit 2; }
mformat -i "$FAT" -C -F -h 64 -s 32 -t 63 :: >/dev/null 2>&1 || {
  echo "RESULT: FAIL (mformat)"; exit 2; }
mmd -i "$FAT" ::/EFI ::/EFI/BOOT ::/boot >/dev/null 2>&1
mcopy -o -i "$FAT" "$LOADER_EFI" ::/EFI/BOOT/BOOTX64.EFI || {
  echo "RESULT: FAIL (mcopy loader)"; exit 2; }
mcopy -o -i "$FAT" "$KERNEL_ELF" ::/boot/kernel.elf || {
  echo "RESULT: FAIL (mcopy kernel)"; exit 2; }
dd if="$FAT" of="$ESP" bs=512 seek=2048 conv=notrunc status=none || {
  echo "RESULT: FAIL (ESP assembly)"; exit 2; }

echo "=== [2/3] OVMF/QEMU boot: accel=$AURORA_ACCEL boot-timeout=${BOOT_TIMEOUT}s ==="
echo "=== [3/3] driving the GUI with QMP input + screendump analysis ==="
python3 -u scripts/verify_s1_gui_mouse.py \
  --work-dir "$WORK" \
  --esp "$ESP" \
  --ovmf-code "$CODE" \
  --ovmf-vars "$VARS_SRC" \
  --accel "$AURORA_ACCEL" \
  --serial-log "$SERIAL" \
  --shots "$SHOTS" \
  --boot-timeout "$BOOT_TIMEOUT" 2>&1 | tee "$PYLOG"
rc=${PIPESTATUS[0]}

if ! grep -q '^RESULT: ' "$PYLOG" 2>/dev/null; then
  echo "RESULT: FAIL (verification driver produced no verdict)"
  exit 1
fi
exit "$rc"
