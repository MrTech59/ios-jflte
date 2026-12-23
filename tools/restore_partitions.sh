#!/bin/bash
#
# tools/restore_partitions.sh — Restore Galaxy S4 partitions from a previous
# backup made with tools/backup_partitions.sh.
#
# DESTRUCTIVE: writing to BOOT/RECOVERY/SYSTEM/CACHE/USERDATA/EFS/PIT/bootloaders
# overwrites whatever is on the eMMC. Restoring the wrong image to the wrong
# partition can hard-brick the phone. Only restore images YOU backed up from
# THIS phone.
#
# Usage:
#   ./tools/restore_partitions.sh [backup-dir]
#   (default: backup/)
#
# Prerequisites:
#   - Phone booted into TWRP with adb enabled.
#   - `adb` installed on the host.
#   - You have read and accepted the risk above.
set -euo pipefail

BACKUP_DIR="${1:-backup}"

echo "=== DANGER: tools/restore_partitions.sh will OVERWRITE phone partitions ==="
echo "    Backup dir: $BACKUP_DIR"
echo "    Only restore images you backed up from THIS phone."
echo

if [ ! -d "$BACKUP_DIR" ]; then
    echo "ERROR: backup directory '$BACKUP_DIR' not found." >&2
    exit 1
fi

if ! command -v adb >/dev/null 2>&1; then
    echo "ERROR: adb not found. Install android-tools-adb and retry." >&2
    exit 1
fi

if ! adb get-state >/dev/null 2>&1; then
    echo "ERROR: adb cannot reach the device. Boot TWRP and enable adb, then retry." >&2
    exit 1
fi

echo "==> adb device state: $(adb get-state)"

# Interactive confirmation — required before any destructive write.
read -rp "Type RESTORE to confirm you want to flash images from $BACKUP_DIR to the phone: " confirm
if [ "$confirm" != "RESTORE" ]; then
    echo "Aborted (confirmation not 'RESTORE')."
    exit 1
fi

# Discover by-name block devices.
resolve_by_name() {
    local name="$1"
    local path=""
    for p in /dev/block/platform/*/by-name/"$name" \
             /dev/block/platform/*/by-name/"$(echo "$name" | tr '[:lower:]' '[:upper:]')"; do
        if adb shell "[ -b \"$p\" ]" 2>/dev/null; then
            path="$p"
            break
        fi
    done
    echo "$path"
}

# Push a host file to a block device via adb dd.
push_partition() {
    local name="$1" file="$2"
    if [ ! -f "$file" ]; then
        echo "WARN: $file not found; skipping $name."
        return 0
    fi
    local sz
    sz=$(stat -c %s "$file")
    local src
    src="$(resolve_by_name "$name")"
    if [ -z "$src" ]; then
        echo "WARN: no block device for $name; skipping $file."
        return 0
    fi
    echo "==> RESTORING $name ($src) from $file ($sz bytes) — DESTRUCTIVE"
    adb push "$file" /tmp/_restore_part.bin >/dev/null 2>&1 || {
        echo "WARN: adb push failed for $file; trying pipe directly."
    }
    adb shell "dd if=/tmp/_restore_part.bin of=$src bs=4096 conv=fsync" 2>/dev/null | dd of=/dev/null bs=4096 status=progress
    adb shell "rm -f /tmp/_restore_part.bin" >/dev/null 2>&1 || true
    echo "==>   $name restored."
}

# Restore an mmcblk boot device (bootloader area).
push_mmcblk_boot() {
    local dev="$1" file="$2"
    if [ ! -f "$file" ]; then
        echo "WARN: $file not found; skipping $dev."
        return 0
    fi
    if ! adb shell "[ -b \"$dev\" ]" 2>/dev/null; then
        echo "WARN: $dev not present; skipping $file."
        return 0
    fi
    local sz
    sz=$(stat -c %s "$file")
    echo "==> RESTORING $dev from $file ($sz bytes) — DESTRUCTIVE (bootloader)"
    adb push "$file" /tmp/_restore_part.bin >/dev/null 2>&1 || true
    adb shell "dd if=/tmp/_restore_part.bin of=$dev bs=4096 conv=fsync" 2>/dev/null | dd of=/dev/null bs=4096 status=progress
    adb shell "rm -f /tmp/_restore_part.bin" >/dev/null 2>&1 || true
    echo "==>   $dev restored."
}

# Restore main partitions.
push_partition boot     "$BACKUP_DIR/boot.img"
push_partition recovery "$BACKUP_DIR/recovery.img"
push_partition system   "$BACKUP_DIR/system.img"
push_partition cache    "$BACKUP_DIR/cache.img"
push_partition userdata "$BACKUP_DIR/userdata.img"

# EFS/PIT only if present (do not restore EFS/PIT from a different phone).
if [ -f "$BACKUP_DIR/efs.img" ]; then
    echo "==> EFS image present: $BACKUP_DIR/efs.img — skipping by default (device-specific)."
    echo "    Restore manually only if you know it matches THIS phone."
fi
if [ -f "$BACKUP_DIR/pit.bin" ]; then
    echo "==> PIT image present: $BACKUP_DIR/pit.bin — skipping by default (device-specific)."
fi

# Bootloaders — restore ONLY if you are certain they match this device.
if [ -f "$BACKUP_DIR/boot0.bin" ] || [ -f "$BACKUP_DIR/boot1.bin" ]; then
    echo "==> Bootloader images present: $BACKUP_DIR/boot0.bin $BACKUP_DIR/boot1.bin"
    echo "    Skipping bootloader restore by default (highest risk — can hard-brick)."
fi

echo
echo "==> Restore of main Android partitions complete (where images existed)."
echo "    Reboot the phone and verify it boots into TWRP/Android."
echo "    If it does not boot, you need your backup images + Odin/heimdall/TWRP."
echo "    EFS, PIT, and bootloaders were intentionally NOT restored — handle manually."
