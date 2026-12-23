# ios-jflte — iOS 9.3.5 (XNU) on the Samsung Galaxy S4 GT-I9505 (APQ8064)

Experimental bare-metal port of Apple's ARMv7 iOS 9.3.5 (`iPhone4,1`, `n94ap`,
build `13G36`) XNU kernelcache to the Samsung Galaxy S4 GT-I9505 (`jfltexx`,
Qualcomm APQ8064 Snapdragon 600). This is the last 32-bit iOS generation; iOS
10 and later are ARM64-only and cannot run on Krait.

> **Status:** early bring-up; **not hardware-tested yet**. The loader, patched
> XNU payload and Samsung boot.img generator build offline, but no S4 has run
> this image in this tree. The repo contains no Apple/Samsung proprietary
> binaries; you supply your own iOS 9.3.5 IPSW and boot.img backup.

## What is implemented

| Area | Hardware / approach | State |
| --- | --- | --- |
| Boot | Samsung BOOT image (`ANDROID!` + QCDT/DTB) -> `firmware/loader` stub -> GPT `cache` partition payload | Built; untested on device |
| Loader | SDCC1 PIO + GPT parser, finds `cache`/`system`/`userdata`, copies `JFXNULDR` payload, CRC32, publishes partition/log mailbox, sets recovery restart reason `0x77665502`, jumps with MMU/caches off | Built (`loader.bin`, 4.8 KiB); untested |
| XNU | iPhone4S 9.3.5 kernelcache patched by `tools/mkxnu.py` (Mach-O flatten, DT fixup, boot_args, trampoline) | Builds offline (`out/xnu-jflte.bin`) |
| Interrupts | APQ8064 QGIC2 translated from A5 AppleInterruptController (`jf_aic_read/write`); SGI0 IPIs | Implemented; untested |
| Timer | GPT0 PPI2 (INTID 18) as group-1 IRQ; `jf_irq_entry` tail-jumps to XNU `fleh_decirq` (non-secure world cannot use group-0 FIQ). Timebase is DGT at 6.75 MHz extended to 64 bits | Implemented; untested |
| Watchdog | APQ8064 APCS watchdog at TMR0+0x38, bark/bite rearmed from `set_decrementer` and timer IRQ | Implemented |
| Console | RAM log ring + MDP4 RGB1/overlayproc0 scanout of a 1080x1920 RGBX framebuffer (bootloader panel/DSI left intact) | Implemented; untested |
| Storage | SDCC1 (0x12400000) polled PIO; md0 read-only GPT `system`, md1 read/write bounded to start of GPT `userdata` for `/private/var` | Implemented; untested |
| RTC | Monotonic synthetic epoch around the DGT timebase (PM8921 RTC not driven yet) | Implemented |
| Input | PM8921 SSBI keys (Home/Vol+/Vol-/Power) + GSBI3 QUP I2C / Synaptics RMI4 touch polled driver + `jf_input_mailbox` for the userspace HID bridge (ExyTouchd) | Implemented; untested |

## Not implemented yet

- No hardware verification at all (no S4 in this session); treat every hardware
  path as a best-effort draft until a boot log/screen confirms it.
- No touchscreen interrupt driver, no PMIC LDO enable for touch rails,
  battery, audio, Wi-Fi/Bluetooth, cellular, GPU. Keys/touch polling is
  implemented but UNVERIFIED on device; whether iOS 9 backboardd accepts
  injected HID events is unknown.
- No Apple IOSurface/IOMobileFramebuffer bridge: SpringBoard/backboardd will
  stop at the missing display service even once the kernel mounts root. The MDP4
  console is text-only and intended for bring-up logs.
- PM8921 PMIC (eMMC rails are assumed left enabled by LK, as on S4 Mini ports),
  PM8921 RTC and GPIO keys are not driven.
- Root image preparation (`dmg2img` + `extract_hfs.py`, HFS `/private/var`
  image) is documented but not automated/verified end-to-end. The remote range
  probe (`python3 tools/fetch_rootfs.py --probe`) is verified: it decrypts and
  decompresses the first zlib chunk of the real 13G36 root DMG to an Apple
  partition map; the full ~1.5 GiB fetch/extract has not been run.

## Stock firmware & recovery

The boot chain assumes the phone is on **stock Samsung firmware** with an
unlocked bootloader. Samsung LK loads our loader from the stock BOOT image, and
`tools/pull_boot.sh` / `tools/mkboot.py` depend on the stock GPT layout and
by-name block-device names. If you are on a custom ROM, revert to stock first.

Getting stock firmware (GT-I9505 / jfltexx):

- Download the stock firmware package for your exact model and region from a
  Samsung firmware mirror (e.g. SamMobile, FirmwareScience, or XDA Developers
  forums). Verify the model matches your device before flashing.
- The package is typically a `.zip` or `.tar.md5` containing `AP`, `CP`, `CSC`
  and sometimes `BOOT` images. Extract it on your host.

Flashing stock firmware:

- **Odin** (Windows): flash the extracted images to the corresponding slots
  (AP/PDA, CP, CSC, BOOT if present). This wipes userdata.
- **heimdall** (Linux): alternative open-source Odin replacement for flashing
  Samsung firmware over USB in download mode.
- **TWRP**: install TWRP in recovery, then use it to pull/flash individual
  partitions (`tools/pull_boot.sh`, `dd` from TWRP adb shell).

**Before flashing anything:** back up BOOT, recovery, EFS, PIT and bootloaders
from TWRP (`tools/backup_partitions.sh`). Flashing is destructive and can
hard-brick the phone if the wrong image goes to the wrong partition. Keep
TWRP available as the recovery escape hatch.

## Repository layout

```text
firmware/loader/          Bare-metal Samsung BOOT kernel loader (ARM, linked at 0x80208000)
tools/
  fw.py                   Fetch/decrypt iPhone4S 9.3.5 kernelcache + DeviceTree + restore ramdisk
  fetch_rootfs.py         Fetch/decrypt 058-48374-036.dmg root filesystem DMG
  vfdecrypt.py            Decrypt an encrcdsa rootfs DMG
  extract_hfs.py          Extract HFS/HFSX volume from Apple partition map window
  mkxnu.py                Patch XNU kernelcache + DT + APQ8064 shim -> JFXNULDR payload
  mkboot.py               Replace stock boot.img kernel with loader, recompute SHA-1 id
  xnushim/                Kernel shim: shim.c, timer.S, taps.S, drivers.c, disp.c, font.h
docs/INSTALL.md           Build/flash/recovery guide and hardware notes
NOTES.md                  Active handoff, observations vs assumptions, next steps
```

## Quick build (Linux/WSL with arm-none-eabi-gcc, Python 3 + cryptography)

```bash
python3 tools/fw.py fw                    # or copy kernelcache.n94.macho + DeviceTree.n94ap.bin into fw/
bash firmware/loader/build.sh             # -> firmware/loader/out/loader.bin
python3 tools/mkxnu.py --emmc-root --normal-boot -o out/xnu-jflte.bin
python3 tools/mkboot.py stock-boot.img firmware/loader/out/loader.bin out/boot-jflte.img
```

Then write `out/xnu-jflte.bin` to GPT `cache` and `out/boot-jflte.img` to BOOT
(`dd` from TWRP or Odin/heimdall). See [docs/INSTALL.md](docs/INSTALL.md).

## Credits and license

- A5 kernelcache patch addresses, `taps.S`/`shim.ld` structure and many bring-up
  ideas come from [m0xnu](https://github.com/dipa-studio/m0xnu) (GPL-3.0).
- Samsung BOOT image packing and S-Boot loader diagnostic framing were informed
  by [Floppikrob/ios-galaxy-s8](https://github.com/Floppikrob/ios-galaxy-s8).
- Hardware constants: Qualcomm APQ8064 vendor kernel (`board-8064*.c`,
  `clock-8960.c`, `msm_sdcc*`, `mdp4*`), mainline Linux `qcom-apq8064` DTS and
  `timer-qcom.c`/`qcom-wdt.c`, and the MSM8930 S4 Mini SDCC work in
  [ios7-klte](https://github.com/aaronjwood/ios7-klte).
- Apple XNU source (`darwin-xnu`) for `fiq_context_init`, exception vectors and
  `fleh_decirq`/`fleh_irq` behavior.

New code in this repository is released under the GNU GPL v3.0 (see
[LICENSE](LICENSE)); upstream references retain their own licenses.
