#!/bin/bash
#
# tools/pull_boot.sh — Pull the stock Samsung boot.img from a Galaxy S4
# running TWRP via adb, then pack it into a bootable boot-jflte.img.
#
# Prerequisites:
#   - Phone booted into TWRP with adb enabled (Settings -> adb sideload or
#     MTP/adb shell available from TWRP).
#   - `adb` installed on the host.
#   - A stock boot.img backup you own. This script only reads; it does not
#     erase or flash anything.
#
# Usage:
#   ./tools/pull_boot.sh [out-stock-boot.img]
#   (default: backup/boot.img)
#
# Then:
#   python3 tools/mkboot.py backup/boot.img firmware/loader/out/loader.bin out/boot-jflte.img
#
# WARNING: Flashing boot.img is destructive to Android boot. Back up BOOT,
# recovery, EFS, PIT and bootloaders from TWRP before flashing anything.
set -euo pipefail

OUT="${1:-backup/boot.img}"
OUT_DIR="$(dirname "$OUT")"

echo "==> tools/pull_boot.sh: pulling stock boot.img from TWRP via adb"

if ! command -v adb >/dev/null 2>&1; then
    echo "ERROR: adb not found. Install platform-tools/adb and retry." >&2
    exit 1
fi

# Make sure adb sees the device in recovery.
if ! adb get-state >/dev/null 2>&1; then
    echo "ERROR: adb cannot reach the device. Boot TWRP and enable adb, then retry." >&2
    exit 1
fi

echo "==> adb device state: $(adb get-state)"

# Common Samsung by-name paths for the BOOT partition. Order matters: try the
# most likely S4 path first, then fall back to a glob, then mmcblk0 partitions.
CANDIDATES=(
    "/dev/block/platform/msm_sdcc.1/by-name/boot"
    "/dev/block/platform/msm_sdcc.1/by-name/BOOT"
    "/dev/block/platform/*/by-name/boot"
)

BOOT_PATH=""
for c in "${CANDIDATES[@]}"; do
    # Expand glob if present.
    expanded=$(eval echo "$c" 2>/dev/null || true)
    for p in $expanded; do
        if adb shell "[ -b \"$p\" ]" 2>/dev/null; then
            BOOT_PATH="$p"
            break 2
        fi
    done
done

if [ -z "$BOOT_PATH" ]; then
    echo "ERROR: could not find a block device for the BOOT partition via adb." >&2
    echo "       From TWRP adb shell, run: ls -l /dev/block/platform/*/by-name/boot" >&2
    echo "       Then re-run: $0 <path-from-twrp>" >&2
    exit 1
fi

echo "==> Found BOOT partition: $BOOT_PATH"

mkdir -p "$OUT_DIR"

# Pull the raw block device. bs=4096 conv=sync,noerror mirrors dd behaviour.
echo "==> Pulling $BOOT_PATH -> $OUT (this may take a while)"
adb shell "dd if=$BOOT_PATH bs=4096" 2>/dev/null | dd of="$OUT" bs=4096 status=progress

# Sanity check: Android boot.img starts with "ANDROID!".
magic=$(head -c 8 "$OUT")
if [ "$magic" != "ANDROID!" ]; then
    echo "ERROR: $OUT does not start with ANDROID! (got '$magic'). Not a stock boot.img." >&2
    exit 1
fi

echo "==> Wrote $OUT ($(stat -c %s "$OUT") bytes, valid Android boot.img)"

echo
echo "==> Next: pack the loader into a bootable image:"
echo "    python3 tools/mkboot.py $OUT firmware/loader/out/loader.bin out/boot-jflte.img"
echo
echo "==> WARNING: flashing out/boot-jflte.img to BOOT replaces Android boot."
echo "       Back up BOOT, recovery, EFS, PIT and bootloaders from TWRP first."
echo "       Keep TWRP available as the recovery escape hatch."
