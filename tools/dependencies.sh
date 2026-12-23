#!/bin/bash
#
# tools/dependencies.sh — Install host dependencies for ios-jflte.
#
# Installs (via apt on Debian/Ubuntu/Mint):
#   gcc-arm-none-eabi, binutils-arm-none-eabi   (bare-metal ARM cross-compiler)
#   python3 + python3-cryptography              (fw.py, mkxnu.py, mkboot.py, etc.)
#   android-tools-adb                            (adb for TWRP/device scripts)
#   heimdall-flash                               (heimdall for Odin-like flashing on Linux)
#   dmg2img                                       (UDIF -> raw disk image)
#   hfsprogs                                      (mkfs.hfsplus, fsck.hfsplus)
#
# Usage:
#   ./tools/dependencies.sh
#
# Safe to re-run — skips packages already installed.
set -euo pipefail

###############################################################################
# Helpers
###############################################################################

have() { command -v "$1" >/dev/null 2>&1; }

need_sudo=0
if [ "$(id -u)" -ne 0 ]; then
    need_sudo=1
fi
SUDO=""
if [ "$need_sudo" -eq 1 ]; then
    SUDO="sudo"
    if ! have sudo; then
        echo "ERROR: not root and sudo not installed. Run as root or install sudo." >&2
        exit 1
    fi
fi

apt_update_done=0
apt_update() {
    if [ "$apt_update_done" -eq 0 ]; then
        $SUDO apt-get update
        apt_update_done=1
    fi
}

apt_install() {
    local pkg="$1"
    if dpkg -s "$pkg" >/dev/null 2>&1; then
        echo "[ok]   $pkg already installed"
        return 0
    fi
    echo "[inst] $pkg"
    apt_update
    $SUDO apt-get install -y --no-install-recommends "$pkg"
}

###############################################################################
# Detect package manager
###############################################################################

if ! have apt-get; then
    echo "ERROR: apt-get not found. This script targets Debian/Ubuntu/Mint." >&2
    echo "       Install these manually: arm-none-eabi-gcc, binutils-arm-none-eabi," >&2
    echo "       python3, python3-cryptography, adb, heimdall, dmg2img, hfsprogs." >&2
    exit 1
fi

echo "==> Installing host dependencies for ios-jflte (apt)"

###############################################################################
# ARM bare-metal cross-compiler (loader + XNU shim)
###############################################################################
apt_install gcc-arm-none-eabi
apt_install binutils-arm-none-eabi   # objcopy, ld, readelf, size

if ! have arm-none-eabi-gcc; then
    echo "ERROR: arm-none-eabi-gcc still missing after install." >&2
    exit 1
fi
echo "[ok]   arm-none-eabi-gcc $(arm-none-eabi-gcc --version | head -1)"

###############################################################################
# Python 3 + cryptography (fw.py, mkxnu.py, mkboot.py, extract_hfs.py, tests)
###############################################################################
apt_install python3
apt_install python3-cryptography

if ! python3 -c "import cryptography" 2>/dev/null; then
    echo "[inst] cryptography via pip (apt package insufficient)"
    apt_install python3-pip
    $SUDO pip3 install --break-system-packages cryptography 2>/dev/null \
        || $SUDO pip3 install cryptography 2>/dev/null \
        || { echo "ERROR: could not install Python cryptography module." >&2; exit 1; }
fi
python3 -c "import cryptography; print('[ok]   python3-cryptography', cryptography.__version__)"

###############################################################################
# adb (Android Debug Bridge — pull_boot.sh, backup/restore scripts)
###############################################################################
apt_install android-tools-adb
if ! have adb; then
    echo "WARN: adb not found after android-tools-adb install. Check PATH."
else
    echo "[ok]   adb $(adb version 2>/dev/null | head -1)"
fi

###############################################################################
# heimdall (Odin replacement for Linux — flash stock firmware)
###############################################################################
apt_install heimdall-flash || true
if ! have heimdall; then
    echo "WARN: heimdall not installed (may not be in your apt repos)."
    echo "        Build from https://github.com/Benjamin-Dobell/Heimdall if needed."
else
    echo "[ok]   heimdall $(heimdall version 2>/dev/null | head -1)"
fi

###############################################################################
# dmg2img (UDIF -> raw disk image — rootfs preparation)
###############################################################################
apt_install dmg2img || true
if ! have dmg2img; then
    echo "WARN: dmg2img not installed. Rootfs conversion may need 7z or manual steps."
else
    echo "[ok]   dmg2img"
fi

###############################################################################
# hfsprogs (mkfs.hfsplus, fsck.hfsplus — HFS/HFS+ volume creation)
###############################################################################
apt_install hfsprogs || true
if ! have mkfs.hfsplus; then
    echo "WARN: mkfs.hfsplus not installed. /private/var image creation needs hfsprogs."
else
    echo "[ok]   hfsprogs (mkfs.hfsplus, fsck.hfsplus)"
fi

###############################################################################
# Verify core toolchain works
###############################################################################
echo
echo "==> Toolchain check"
arm-none-eabi-gcc --version | head -1
python3 --version
echo "All core dependencies present."
