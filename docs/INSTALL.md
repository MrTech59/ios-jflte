# Galaxy S4 (GT-I9505 / jfltexx) iOS 9.3.5 bring-up guide

> **Experimental, NOT hardware-tested.** The project builds offline but no
> GT-I9505 has booted this tree yet. Flashing BOOT/CACHE/SYSTEM/USERDATA is
> destructive. Back up BOOT, recovery, EFS, PIT, bootloaders (`mmcblk0boot0/1`)
> and any data you care about from TWRP first; confirm every destructive step
> yourself. Keep TWRP available as the recovery escape hatch.

## Target facts

- Samsung Galaxy S4 GT-I9505 (`jfltexx`), Qualcomm APQ8064 (Krait 300, ARMv7-A,
  4 cores, 2 GB RAM), 1080x1920 AMOLED, 16/32 GB eMMC.
- iOS 9.3.5 (13G36), iPhone4S (`iPhone4,1`, n94ap, A5) kernelcache and rootfs.
  iOS 10+ is ARM64-only and cannot run on Krait.
- Boot path: stock Samsung BOOT (`ANDROID!` header + QCDT/DTB) -> our loader
  (`firmware/loader`) -> GPT `cache` payload (`JFXNULDR`) -> XNU.

**The phone should be on stock Samsung firmware with an unlocked bootloader.**
The loader is loaded by Samsung LK from the stock BOOT image, and `pull_boot.sh`
/`mkboot.py` depend on the stock partition layout and by-name paths. Custom
ROMs, relocked bootloaders, or different regional firmware may have different
GPT layouts, block-device names, or bootloader behavior that breaks this chain.

## Prerequisites

- Linux or WSL with: `arm-none-eabi-gcc`/binutils, Python 3, `cryptography`,
  `dmg2img` (or `7z`), `hfsprogs` (`mkfs.hfsplus`, `fsck.hfsplus`), optional
  `adb`/TWRP and Odin/heimdall.

## 0. Back up the phone before flashing (required)

Flashing BOOT/CACHE/SYSTEM/USERDATA is destructive and can hard-brick the phone
if something goes wrong. Back up everything from TWRP **before** you flash
`out/boot-jflte.img` or `out/xnu-jflte.bin`:

```bash
./tools/backup_partitions.sh   # -> backup/boot.img backup/system.img ... backup/backup-manifest.txt
```

This reads BOOT, RECOVERY, SYSTEM, CACHE, USERDATA, EFS, PIT and the eMMC
bootloaders (`mmcblk0boot0/1`) from the phone via `adb shell dd` and writes
them to `backup/` on your host. It only reads; it does not flash or erase.

If you ever need to go back:

```bash
./tools/restore_partitions.sh  # restores from backup/ (DESTRUCTIVE — confirm first)
```

Restore is interactive (type `RESTORE` to confirm) and skips EFS/PIT/bootloaders
by default because restoring those from the wrong device can hard-brick.

You also need your S4's stock `boot.img` so `mkboot.py` can reuse its header,
ramdisk and QCDT/DTB. From TWRP (adb enabled):

```bash
./tools/pull_boot.sh           # -> backup/boot.img
# or, if adb sees a different by-name path:
./tools/pull_boot.sh /tmp/stock-boot.img
```

The script scans common Samsung BOOT by-name paths, pulls the raw block device
via `adb shell dd`, and sanity-checks the `ANDROID!` magic. It only reads; it
does not flash or erase anything.

## Reverting to stock Samsung firmware (if you are on a custom ROM)

The boot chain assumes stock Samsung firmware with an unlocked bootloader.
Samsung LK loads our loader from the stock BOOT image, and `pull_boot.sh` /
`mkboot.py` depend on the stock GPT layout and by-name block-device names.
If you are on a custom ROM, revert to stock first.

### Firmware package

Download the stock firmware `.zip` or `.tar.md5` for your exact model
(**GT-I9505**, not GT-I9500) and region/CSC from a Samsung firmware mirror
(SamMobile, SamFrew, XDA Developers). Extract it. You should see files named
like:

```
AP_I9505XXUHQK1.tar.md5   (or just AP)
CP_I9505XXUHQK1.tar.md5   (modem)
CSC_I9505XEUHQK1.tar.md5  (region/CSC)
HOME_CSC_I9505XEUHQK1.tar.md5  (optional, keeps userdata)
BOOT_I9505XXUHQK1.tar.md5   (if BOOT is separate)
```

File names vary by region and Android version; match your model exactly.

### Odin (Windows)

1. Power off the phone. Boot into **Download mode**: hold `Volume Down +
   Home + Power` together, then press `Volume Up` to confirm.
2. Open Odin as Administrator. Connect the phone via USB. Odin should show an
   **ID:COM** box turning blue.
3. Click the slot buttons and select the extracted files:
   - **AP** → `AP_....tar.md5` (main system image)
   - **CP** → `CP_....tar.md5` (modem/baseband)
   - **CSC** → `CSC_....tar.md5` (region/CSC — **not** HOME_CSC if you want
     to keep userdata; HOME_CSC preserves data, CSC wipes it)
   - **BOOT** → `BOOT_....tar.md5` (only if your package has a separate BOOT;
     otherwise skip it)
4. Make sure **Auto Reboot** and **F. Reset Time** are checked.
5. Click **Start**. Wait for **PASS** (green) and the phone to reboot.
6. If the phone bootloops, wipe data/factory reset from TWRP and retry.

Odin flashes multiple partitions at once and wipes userdata unless you use
HOME_CSC. Back up first.

### heimdall (Linux)

heimdall is the open-source Odin replacement. Flashing with heimdall is done
one partition at a time:

```bash
# Put the phone in Download mode (Vol Down + Home + Power, then Vol Up)
# Connect USB, then:
heimdall detect

# Flash each partition (examples; adjust filenames to your extracted files)
heimdall flash --AP AP_I9505XXUHQK1.tar.md5
heimdall flash --CP CP_I9505XXUHQK1.tar.md5
heimdall flash --CSC CSC_I9505XEUHQK1.tar.md5
```

 heimdall partition names vary by Samsung build; run `heimdall print-pit` to
list the actual partition names on your device. Common Samsung names include
`AP`, `CP`, `CSC`, `BOOT`, `RECOVERY`. Do not guess partition names — flash
the wrong file to the wrong partition and you can hard-brick.

After flashing, unplug, hold `Power` to reboot, or use:
```bash
heimdall reboot
```

### After reverting to stock

Boot into Android once to confirm stock works, then:

1. Install TWRP in recovery (Odin/heimdall flash the TWRP recovery image to
   the RECOVERY partition, or use the TWRP installer).
2. Boot TWRP, enable adb, back up partitions:
   ```bash
   ./tools/backup_partitions.sh   # -> backup/
   ./tools/pull_boot.sh           # -> backup/boot.img
   ```
3. Build the loader and payload:
   ```bash
   bash firmware/loader/build.sh
   python3 tools/mkxnu.py --emmc-root --normal-boot -o out/xnu-jflte.bin
   python3 tools/mkboot.py backup/boot.img firmware/loader/out/loader.bin out/boot-jflte.img
   ```

**Destructive warning:** Flashing stock firmware wipes userdata. Flashing our
`out/boot-jflte.img` to BOOT replaces Android boot entirely. Back up BOOT,
recovery, EFS, PIT and bootloaders from TWRP first and keep TWRP available as
the recovery escape hatch. Never flash a partition image from a different
phone or a different model.

## 1. Fetch firmware pieces

```bash
python3 tools/fw.py fw
# -> fw/kernelcache.n94.macho, fw/DeviceTree.n94ap.bin, fw/restore_ramdisk.dmg
```

Root filesystem DMG (large download; optional for kernel-only bring-up):

```bash
# Fetch + decrypt the full ~1.5 GiB rootfs DMG (network; only run once).
python3 tools/fetch_rootfs.py fw        # -> fw/rootfs.dmg (decrypted UDIF)
# Convert UDIF to a raw disk image containing the Apple partition map.
dmg2img fw/rootfs.dmg fw/rootfs-raw.img
# Inspect the partition map (look for Apple_HFS / Apple_HFSX entries).
python3 tools/extract_hfs.py fw/rootfs-raw.img fw/rootfs.hfs
# fw/rootfs.hfs is the bare HFS/HFSX volume (expected <= 2 GiB for iOS 9.3.5).
# Do not commit fw/rootfs.dmg, fw/rootfs-raw.img or fw/rootfs.hfs (.gitignored).
```

If `dmg2img` is unavailable, decrypt with `tools/vfdecrypt.py` and use `7z`/`hfsutils`
as appropriate. Verify the extracted HFS volume mounts read-only and fits in the
first 0x7ffff000 bytes of the SYSTEM partition.

## Input: PM8921 keys + GSBI3/RMI4 touch (implemented, NOT hardware-tested)

`tools/xnushim/input.c` polls hardware keys and the Synaptics S5000B/RMI4
touchscreen and publishes a fixed mailbox the userspace HID bridge (ExyTouchd)
reads through an external method:

- Keys (PM8921 SSBI1 arbiter at PA 0x00500000, active-low): Home GPIO30 block
  27 bit 5, Vol+ GPIO35 block 28 bit 2, Vol- GPIO37 block 28 bit 4, Power
  block 6 bit 3. Bit = 1 means pressed.
- Touch: GSBI3 QUP I2C at PA 0x16280000, RMI4 7-bit addr 0x20; PDT scan from
  0xE9 down to 0x0A across pages 0..9 finds F01/F12; 5-byte finger records
  {status, x_lsb, x_msb, y_lsb, y_msb} clamped to panel max 1079x1919.

Exported shim symbol: `jf_input_mailbox` (`struct jf_input_mailbox`):
`magic`, `seq`, `ticks`, `keys` (bit0 Home, bit1 Vol+, bit2 Vol-, bit3 Power),
`n_touch`, `touch[JF_INPUT_MAX_TOUCH]` {valid, status, x, y, ts}.

The mailbox is polled from a kernel context; there is **no interrupt driver**
and **no PMIC LDO enable** for the touch rails (LDO17 3.3 V / LDO22 1.8 V)
because that state is unverified on jflte — LK may already have them on.
iOS 9 backboardd accepting injected HID events is also unverified.

No Apple iOS armv7 linker/codesign toolchain is installed in the build
environment; the ExyTouchd userspace daemon (ad-hoc signed with HID
entitlements, CDHash passed to `mkxnu.py --trust-cache`, installed at
`/usr/libexec/ExyTouchd`) remains a manual porting step.

## 2. Build the loader and XNU payload

```bash
bash firmware/loader/build.sh
python3 tools/mkxnu.py --emmc-root --normal-boot -o out/xnu-jflte.bin
```

- `loader.bin` is linked at 0x80208000 and must stay below the stock kernel
  partition size (currently ~4.8 KiB).
- `out/xnu-jflte.bin` is a 512-byte `JFXNULDR` header + flattened patched XNU
  (~19.5 MB). `mkxnu.py` fails loudly if the kernelcache bytes don't match the
  expected 13G36 A5 addresses.
- Default RAM window is 0x90000000..0xB0000000 (512 MiB). If your device's memory
  map/carveouts require another window, pass `--phys`/`--mem` (and adjust the
  loader/FB assumptions in `NOTES.md`).

## 3. Build the Samsung boot.img

```bash
python3 tools/mkboot.py backup/boot.img firmware/loader/out/loader.bin out/boot-jflte.img
```

This preserves the stock header, ramdisk, QCDT/DTB and trailing bytes (e.g.
SEANDROIDENFORCE), replaces only the kernel field with the loader and recomputes
the header SHA-1 id. It refuses if the stock `kernel_addr` is not 0x80208000; if
your boot.img differs, update `firmware/loader/loader.ld` and `LOADER_LINK_VA` in
`tools/mkboot.py` accordingly.

## 4. Prepare storage partitions (destructive)

The iOS root goes into GPT `system` (read-only md0) and `/private/var` into the
start of GPT `userdata` (rw md1, capped to 0x7ffff000 bytes). This erases
Android system/data (and cache for the payload).

From TWRP (or an equivalent root shell), verify partition paths/by-name/LBAs:

```bash
ls -l /dev/block/platform/*/by-name/cache /dev/block/platform/*/by-name/system /dev/block/platform/*/by-name/userdata
cat /proc/partitions
```

Write the payload to `cache` (e.g. `/dev/block/platform/msm_sdcc.1/by-name/cache`):

```bash
adb push out/xnu-jflte.bin /tmp/xnu-jflte.bin
adb shell "dd if=/tmp/xnu-jflte.bin of=/dev/block/platform/msm_sdcc.1/by-name/cache bs=4096 conv=fsync; sync"
```

Write the rootfs HFS image to the start of `system` (must fit in
0x7ffff000 bytes; raw `dd`):

```bash
adb push fw/rootfs.hfs /tmp/rootfs.hfs
adb shell "dd if=/tmp/rootfs.hfs of=/dev/block/platform/msm_sdcc.1/by-name/system bs=4096 conv=fsync; sync"
```

For normal boot (`rootdev=md0`), `/private/var` is expected on `/dev/md1` (first
0x7ffff000 bytes of `userdata`). Create and populate an HFS+ volume (e.g.
`mkfs.hfsplus -v iOSVar var.img` sized 2 GiB, then mount and add directories such
as `mobile`, `root`, `tmp`, `keybags`, `db`, `containers`, with iOS-compatible
ownership/permissions) and write it to the start of `userdata`. This step is not
automated/tested in this tree; without it use `rd=md0` (restore-mode boot) for
kernel/launchd bring-up. Do not write outside the first 0x7ffff000 bytes of
`userdata`.

## 5. Flash BOOT and boot

From TWRP:

```bash
adb push out/boot-jflte.img /tmp/boot-jflte.img
adb shell "dd if=/tmp/boot-jflte.img of=/dev/block/platform/msm_sdcc.1/by-name/boot bs=4096 conv=fsync; sync"
adb reboot
```

Expected on screen if everything works: loader runs (unchanged Samsung logo
until XNU's MDP4 console initializes), then `JFLTE: APQ8064 shim, GPT0 timer,
SDCC1 root`, the loader log (SDCC version/clk/pwr, cache/system/userdata LBAs),
and `Darwin Kernel Version ...` kernel messages. If it fails, the loader sets
restart reason recovery and bites the watchdog; LK should reboot into TWRP if
that mechanism works on your bootloader.

## Recovery / log notes

- Current logs go to the MDP4 framebuffer console and the RAM log ring (`jf_log`,
  address printed by `mkxnu.py`). There is no persistent disk log yet; if the
  panel stays on the Samsung logo, inspect hardware by adding early progress
  codes to the loader/mailbox or by implementing a persistent eMMC log target
  (a good next step).
- Bootloader/stock recovery/TWRP partitions are not touched by our loader.
- Restart reason 0x77665502 currently means "recovery"; normal iOS reboot from
  `PEHaltRestart` will therefore go to TWRP/stock recovery for bring-up.

## Hardware references and assumptions

See `NOTES.md` for the full list. Highlights: QGIC2 at 0x02000000/0x02002000,
GPT/DGT timer at 0x0200a000 + TMR0 0x0208a000, watchdog TMR0+0x38, SDCC1 eMMC
at 0x12400000, MDP4 at 0x05100000, panel left initialized by LK. PM8921 SSBI
keys + GSBI3/RMI4 touch are implemented in `tools/xnushim/input.c` but NOT
hardware-tested; PM8921 RTC, audio, Wi-Fi, cellular and GPU are not implemented.
