#!/bin/bash
#
# tools/backup_partitions.sh — Back up the Galaxy S4's critical partitions
# from TWRP via adb before any flashing.
#
# Backs up (read-only on the device; files written to the host):
#   BOOT, RECOVERY, SYSTEM, CACHE, USERDATA (by-name block devices)
#   EFS, PIT, bootloaders (mmcblk0boot0, mmcblk0boot1)
#
# Usage:
#   ./tools/backup_partitions.sh [out-dir]
#   (default: backup/)
#
# Prerequisites:
#   - Phone booted into TWRP with adb enabled (adb sideload or adb shell).
#   - `adb` installed on the host.
#   - Enough free host disk space (SYSTEM+USERDATA can be 8–16 GiB each).
#
# WARNING: This script only READS from the phone. It does not flash or erase.
# Restoring is destructive — review tools/restore_partitions.sh before use.
set -euo pipefail

OUT_DIR="${1:-backup}"

echo "==> tools/backup_partitions.sh: backing up S4 partitions from TWRP via adb"

if ! command -v adb >/dev/null 2>&1; then
    echo "ERROR: adb not found. Install android-tools-adb and retry." >&2
    exit 1
fi

if ! adb get-state >/dev/null 2>&1; then
    echo "ERROR: adb cannot reach the device. Boot TWRP and enable adb, then retry." >&2
    exit 1
fi

echo "==> adb device state: $(adb get-state)"

# Discover by-name block devices. Some S4 builds use different prefixes.
# Glob expansion happens on the device via adb shell so the wildcard
# matches the phone's actual /dev/block/platform/*/by-name/ directory.
resolve_by_name() {
    local name="$1"
    local path=""
    for p in $(adb shell "ls -d /dev/block/platform/*/by-name/$name /dev/block/platform/*/by-name/$(echo "$name" | tr '[:lower:]' '[:upper:]') 2>/dev/null" | tr -d '\r'); do
        if [ -n "$p" ]; then
            path="$p"
            break
        fi
    done
    echo "$path"
}

# Read a block device via adb dd to a host file.
pull_partition() {
    local name="$1" out="$2"
    local src
    src="$(resolve_by_name "$name")"
    if [ -z "$src" ]; then
        echo "WARN: no block device for $name; skipping."
        return 0
    fi
    echo "==> Backing up $name ($src) -> $out"
    adb shell "dd if=$src bs=4096" 2>/dev/null | dd of="$out" bs=4096 status=progress
    echo "==>   wrote $out ($(stat -c %s "$out" 2>/dev/null || echo 0) bytes)"
}

# Read an mmcblk boot device (bootloader area).
pull_mmcblk_boot() {
    local dev="$1" out="$2"
    if ! adb shell "[ -b \"$dev\" ]" 2>/dev/null; then
        echo "WARN: $dev not present; skipping."
        return 0
    fi
    echo "==> Backing up $dev -> $out"
    adb shell "dd if=$dev bs=4096" 2>/dev/null | dd of="$out" bs=4096 status=progress
    echo "==>   wrote $out ($(stat -c %s "$out" 2>/dev/null || echo 0) bytes)"
}

mkdir -p "$OUT_DIR"

# Main Android partitions (by-name).
pull_partition boot     "$OUT_DIR/boot.img"
pull_partition recovery "$OUT_DIR/recovery.img"
pull_partition system   "$OUT_DIR/system.img"
pull_partition cache    "$OUT_DIR/cache.img"
pull_partition userdata "$OUT_DIR/userdata.img"

# EFS and PIT (by-name if present, else mmcblk).
pull_partition efs      "$OUT_DIR/efs.img"   2>/dev/null || true
pull_partition pit      "$OUT_DIR/pit.bin"   2>/dev/null || true

# Bootloaders (eMMC boot partitions — not accessible via by-name typically).
pull_mmcblk_boot /dev/block/mmcblk0boot0 "$OUT_DIR/boot0.bin"
pull_mmcblk_boot /dev/block/mmcblk0boot1 "$OUT_DIR/boot1.bin"

# Record what was backed up.
{
    echo "S4 partition backup $(date -u +%Y-%m-%dT%H:%M:%SZ)"
    echo "Device state: $(adb get-state 2>/dev/null || echo unknown)"
    ls -1 "$OUT_DIR"
} > "$OUT_DIR/backup-manifest.txt"

echo
echo "==> Backup complete in $OUT_DIR/"
echo "    Manifest: $OUT_DIR/backup-manifest.txt"
echo "    Keep these files safe — they are your escape hatch if flashing goes wrong."
echo
echo "==> Next: do NOT flash anything until you have verified these backups exist."
echo "    See tools/restore_partitions.sh for how to restore (destructive)."
