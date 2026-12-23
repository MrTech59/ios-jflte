# ios-jflte handoff notes

## Goal and status

Boot the stock iPhone4S (iPhone4,1 / n94ap) iOS 9.3.5 (13G36) ARMv7 XNU
kernelcache on the Samsung Galaxy S4 GT-I9505 (APQ8064, Snapdragon 600), using
iOS 9.3.5 because it is the last 32-bit iOS and needs an ARMv7 A5 kernel.

**Status as of 2026-12-23:** offline build complete when `fw/` binaries are present; **currently blocked offline** — `fw/kernelcache.n94.macho` and `fw/DeviceTree.n94ap.bin` are absent from the tree (user-supplied, not in git), so `python3 tools/mkxnu.py --emmc-root --normal-boot -o out/xnu-jflte.bin` fails at `FileNotFoundError: fw/kernelcache.n94.macho` before any shim/input wiring or byte assertions run. **no hardware run yet**.
Do not describe anything below as working on a phone until a device log/screen
proves it.

Verified offline in WSL (Ubuntu, arm-none-eabi-gcc 14.2, Python 3.12):

- `firmware/loader/build.sh` -> `out/loader.bin` 4,780 bytes, linked at
  0x80208000; static asserts and zero-padding checks pass.
- `tools/mkxnu.py --emmc-root --normal-boot` -> `out/xnu-jflte.bin`
  19,460,608 bytes (payload 0x128f000), all kernelcache byte assertions pass,
  header CRC32 matches payload. **(Last good run with user-supplied fw binaries
  present; cannot reproduce offline now because fw/ binaries are missing.)**
- `tools/fw.py` fetch/decrypt verified against a fresh temp directory:
  `kernelcache.n94.macho` (18,931,712 bytes), `DeviceTree.n94ap.bin`
  (83,156 bytes), `restore_ramdisk.dmg` (20,774,912 bytes).
- `python3 -m unittest discover -s tests` -> 30 tests OK (17 existing +
  13 input protocol tests).
- `python3 tools/fetch_rootfs.py --probe` against the real 13G36 IPSW:
  `058-48374-036.dmg` (1475 MiB), range-fetched header + 64 blocks, decrypted
  block 0, zlib-decompressed first chunk starts with `ER` (Apple partition map).
  The full 1.5 GiB download/extract was not run.

## What was built (details)

### Boot flow

Samsung LK loads BOOT kernel at `kernel_addr` from the stock boot.img header
(verified expected 0x80208000; `tools/mkboot.py` refuses a different address).
The stock header/QCDT is reused; only the kernel field is replaced by
`firmware/loader/out/loader.bin`. The loader:

1. Masks IRQ/FIQ, zeros BSS, writes restart_reason 0x77665502 at IMEM+0x65c.
2. Programs APQ8064 watchdog (TMR0 0x0208a000: RST +0x38, EN +0x40,
   BARK +0x4c, BITE +0x5c, 32,768 Hz) to 45 s bark / 48 s bite.
3. Drives SDCC1 (0x12400000) polled PIO. It first tries reading GPT LBA1 with the
   state LK left (fast path; assumed card still selected and clocked). If that
   fails it configures GCC SDC1 (0x00900000: HCLK 0x2820, MD 0x2828, NS 0x282c,
   400 kHz 0x0001000f/0x00100b5b then 48 MHz 0x000100fd/0x00fe0b5b), runs eMMC
   CMD0/CMD1/CMD2/CMD3/CMD9/CMD7/CMD16, and retries.
4. Parses GPT entries for `cache`, `system`, `userdata` (case-insensitive UTF-16
   names, 128-byte entries).
5. Reads a one-sector `JFXNULDR` header from `cache`, validates sizes/CRC, loads
   the payload to `load_pa`, verifies CRC32, and writes a `partinfo` mailbox
   (magic "JFPI", partition LBAs, loader log) to `pinfo_pa` (PHYS+MEMSIZE).
6. Cleans/invalidates D-cache by set/way, invalidates I-cache, clears MMU/caches
   in SCTLR (XNU expects MMU off), and branches to the payload trampoline.

On failure the loader writes status/log to the mailbox if known, sets recovery
restart reason, and bites the watchdog so TWRP/stock recovery should appear.
This reset behavior is untested on hardware.

### Payload format (`JFXNULDR`, v1)

Header is 512 bytes little-endian:
`magic[8]="JFXNULDR"`, version=1, header_size=512, payload_offset=512,
payload_size, load_pa, tramp_pa, entry_pa, boot_args_pa, phys_base, mem_size,
dt_pa, dt_size, pinfo_pa, payload_crc32, flags, reserved[111].

Default RAM window: PHYS=0x90000000, MEMSIZE=0x20000000 (512 MiB,
0x90000000..0xB0000000); `--phys/--mem` override. `pinfo_pa` = PHYS+MEMSIZE,
DT pram = pinfo_pa+0x1000, console FB = pinfo_pa+0x20000 (1080x1920x4 =
8,294,400 bytes, ends ~0xB0810000). These are assumptions about APQ8064 RAM
layout; if firmware carve-outs/real RAM end differ, adjust `--phys/--mem` and
the FB/pinfo addresses in `mkxnu.py`/`shim.c`.

### XNU patches and shim

Same A5 kernelcache (13G36) patch sites as m0xnu:

- KPATCH: 0x800be3a4 vector-page vtop offset, 0x8027bb8a bsd_init IORTC wait
  shortened to 1 ms, 0x8054c5c2 AppleARMCPU::start branch.
- AMFI: bootarg gate nop at 0x80764fec; trust-cache init hook at 0x807650da ->
  `jf_amfi_init_tc` (optionally populated with `--trust-cache` CDHashes).
- timer init: 26-byte replacement at 0x80388958 -> `jf_timer_init`.
- tbd_ops at 0x803f5790 -> ARM `jf_fiq`, `jf_get_timebase`,
  `jf_get_decrementer`, `jf_set_decrementer`.
- HOOKS: serial_putc 0x803891bc -> `jf_putc`; PE_cpu_signal 0x80366e40;
  conslog tap 0x800287bc -> `jf_tap_conslog`; GMT/UTC time hooks;
  cons_putc 0x800ce390 -> `jf_cons_putc`; PEHaltRestart 0x80364390.
- vtable slots: AIC read/write 0x80f0c420/0x80f0c424 -> GIC translation;
  memdev strategy 0x80404908 -> `jf_md_strategy`; AppleARMCPU quiesce/start
  0x80579038/0x8057903c -> no-op/single-core.
- Vector entry 0x800c5018 (IRQ) replaced with ARM `b jf_irq_entry` inside the
  vector page. `jf_irq_entry` peeks `GICC_HPPIR` (offset 0x18):
  - ID 18 (GPT0 PPI2): EOI, stop GPT0, pet WDT, set cpu_decrementer=-1, then
    tail-jump to XNU `fleh_decirq` at 0x800c6ae0.
  - other IRQ: tail-jump to `fleh_irq` at 0x800c68e0.
  - spurious: return from IRQ.
  This avoids relying on group-0 FIQ, which the non-secure APQ8064 QGIC2 view
  cannot receive. This is a design assumption; verify GICC_HPPIR behavior on
  hardware (if HPPIR is absent/odd on QGIC2, fallback is needed).
- Timer: GPT0 registers at 0x0200a000 (match +4, count +8, enable +0xc,
  clear +0x10) at 32768 Hz; DGT free-running counter at 0x0208a028 (6.75 MHz,
  wrap extended to 64 bits). GPT delta = (v * 0x013e254f) >> 32, min 1.
  DGT clock divider 3 written to both 0x0200a034 and 0x0208a034 (vendor vs
  mainline spelling ambiguity). Timebase-frequency in DT is 6,750,000.
- Console: RAM ring 128 KiB at `jf_log` (symbol logged by mkxnu; magic "XLOG")
  and MDP4 console in `disp.c`. MDP4 RGB1 base pipe (0x40000) + overlayproc0
  (0x10000) directout + layer mixer 0x10100/0x18000 point at the FB; DSI
  timing and MDP_DISP_INTF_SEL are left as LK configured them. MDP4 register
  offsets/format taken from vendor `mdp4_overlay.c`/`mdp4.h`; untested.
- Storage: `drivers.c` maps SDCC1 and implements md0 (GPT SYSTEM, read-only)
  and md1 (USERDATA first 0x7ffff000 bytes, read/write) through
  `mdevbdevsw.d_strategy`. md0 size comes from `/chosen/memory-map/RAMDisk` =
  0x7ffff000 when `--emmc-root`; md1 is added lazily via devfs_make_node by
  `md1_add`. SDCC PIO chunks 128 sectors; writes use CMD24/CMD25. Assumes LK
  left eMMC powered/clocked/selected; there is **no PMIC rail init** yet.
- RTC: synthetic epoch 1766400000 + DGT ticks/6.75M; hooks avoid XNU's 30 s
  IORTC waits. No PM8921 RTC access.

### Hardware facts collected (from vendor/mainline sources, not measured here)

- APQ8064: GICD 0x02000000 4K, GICC 0x02002000 4K, QGIC2 compatible GICv2.
- Timer block: GPT/DGT common block 0x0200a000; CPU0/TMR0 frame 0x0208a000
  (reg <0x0200a000 0x100>, `cpu-offset = 0x80000`); watchdog at TMR0+0x38,
  offsets RST 0x0/EN 0x8/STS 0xc/BARK 0x14/BITE 0x24; 32768 Hz.
- SDCC1 internal eMMC 0x12400000; GPT partitions named `cache`, `system`,
  `userdata` (assumption from S4 GPT tooling; verify serial log).
- MDP4 base 0x05100000; DSI video base 0xe0000 (vendor overlay) / 0xf0000
  (older code ambiguity left untouched); 1080x1920 AMOLED.
- PM8921 LDO5 supplies eMMC VDD, LDO/S4 1.8 V IO; PM8921 GPIO30/35/37 are
  Home/VolUp/VolDown (mainline DTS). Touchscreen controller varies (Synaptics
  or Atmel on jf_eur); not implemented.
- GPU Adreno 320 not supported; iOS 9 CoreAnimation would need CPU/software
  path or GLES shim from ios7-klte style later.

### Input bring-up research (implemented in tools/xnushim/input.c, NOT hardware-tested)

- **PM8921 access:** PM8921 is on SSBI1 (`0x00500000`, PMIC arbiter; the second
  SSBI at `0x00C00000` is PM8821). Vendor `msm_ssbi` / mainline `drivers/mfd/ssbi.c`
  arbiter protocol: write command at base+0, poll base+4 bit 27
  (`TRANS_DONE`, bit 26 = denied), read data in low 8 bits; read command =
  `(1<<24) | ((addr & 0x7fff)<<8)`; write command = `((addr & 0x7fff)<<8) | val`.
  PM8921 IRQ base `0x1BB`: block select `0x1C0`, status `0x1C1`, real-time
  status `0x1C3`. PMIC GPIO config registers start at `0x150 + (gpio-1)`;
  read input state via block select + RT status (`0x1C3`).
- **Keys (polled, active-low, pulled up):** Home = PM8921 GPIO30 -> IRQ block
  27 bit 5 (`(30-1)/8=3`, bit 5); Vol+ = GPIO35 -> block 28 bit 2;
  Vol- = GPIO37 -> block 28 bit 4. Power = PM8921 PWRKEY_PRESS block 6 bit 3.
  IRQ block formula: block `24 + (gpio-1)/8`, bit `(gpio-1)%8`.
  `board-8064-pmic.c` also has GPIO35/38 as inputs; mainline jflte DTS says
  30/35/37 (and vendor `board-jf_eur.c` uses 35/37 for volume, 30 for home).
- **Touch (S4 Synaptics S5000B / RMI4):** GSBI3 QUP I2C master at
  `0x16280000` (GSBI3 base `0x16200000`, TLMM GPIO8 SDA / GPIO9 SCL, IRQ
  GPIO57 or 67 depending board rev), 384 kHz, 24 MHz source clock; I2C 7-bit
  address `0x20`. Vendor `drivers/i2c/busses/i2c-qup.c` (v1.1.1) and
  `drivers/input/touchscreen/synaptics_i2c_rmi.c` give the register protocol.
  RMI4 PDT starts at `0xE9`, entries 6 bytes descending to `0x0A`, pages 0..9:
  `{query, cmd, ctrl, data, intr_count, fn_number}`. Find F01 and F12;
  F12 query+5 bytes give control presence bits, query+8 byte 0 gives
  `data0_is_present`, ctrl8 gives max X/Y (1079/1919), ctrl23 byte 1 gives max
  reported objects, write ctrl+ctrl28 offset `0x1F` (type + X/Y LSB/MSB) and
  set F01 ctrl bit `0x80`; finger records are 5 bytes each
  `{type/status, x_lsb, x_msb, y_lsb, y_msb}` when W/Z bits are off.
  Touch power rails are PM8921 LDO17 (3.3 V) + LDO22 (1.8 V); touch is on
  GSBI3, not GSBI1/GSBI7. Panel max X/Y from vendor board-s5000-tsp.c is
  1079 x 1919.
- **iOS 9 HID bridge:** m0xnu's working design is a userspace `ExyTouchd`
  daemon that polls a kernel mailbox through a fake `IOAcceleratorES`
  user-client external method and calls `IOHIDEventSystemClientDispatchEvent`
  (plus `IOHIDUserDevice`/keyboard consumer usages 0x40 Home, 0x30 Power,
  0xE9 Vol+, 0xEA Vol-). A5 SGX vtable patch addresses are identical in our
  13G36 kernelcache (`sgx_vt 0x80e012b8`, `uc_vt 0x80e01cc4`; slots 90/91/146
  and 90/91/208, originals confirmed matching). The daemon is ad-hoc signed
  (`tools/codesign.py` from m0xnu) with HID entitlements and its 20-byte CDHash
  passed to `mkxnu.py --trust-cache`; installed at `/usr/libexec/ExyTouchd`.
  No iOS armv7 linker is installed in the current WSL image (need clang/lld or
  m0xnu's cctools `arm-apple-darwin11-ld`), and the rootfs image is not yet
  prepared for installing it.

### Blocker: missing user-supplied fw binaries (T6)

`python3 tools/mkxnu.py --emmc-root --normal-boot -o out/xnu-jflte.bin` cannot run
offline in this environment. Exact missing files:

- `fw/kernelcache.n94.macho` (iPhone4,1 / n94ap iOS 9.3.5 13G36 A5 kernelcache,
  32-bit ARM Mach-O; ~18.9 MB when fetched via `tools/fw.py`)
- `fw/DeviceTree.n94ap.bin` (DeviceTree blob; ~83 KB when fetched via `tools/fw.py`)

Both are gitignored / not in git and must be supplied by the user (e.g. from a
13G36 IPSW via `tools/fw.py`). mkxnu.py reads them at build time (KERNEL/DTREE
constants) and asserts on kernelcache bytes; without them no payload is built and
no header CRC32 can be verified. input.c shim wiring (T2) and STUB_AREA/DRV_AREA
constraints are verified separately only when the binaries are present.

Prerequisite to unblock: user places `fw/kernelcache.n94.macho` and
`fw/DeviceTree.n94ap.bin` in the tree, then re-run:
`python3 tools/mkxnu.py --emmc-root --normal-boot -o out/xnu-jflte.bin`

### What to try next on a real S4

1. In TWRP, back up BOOT, recovery, EFS, PIT, bootloaders; confirm partition
   LBAs with a baseline TWRP shell (GPT). Record whether SDCC1 direct read worked
   (loader log appears in XNU banner: `JFLTE loader log:`).
2. Flash `out/xnu-jflte.bin` to `cache` (raw dd; ~19 MB) and boot.img to BOOT;
   keep TWRP in recovery. On reset/failure the loader writes recovery reason
   0x77665502; verify whether S4 LK actually boots TWRP from that reason.
3. Watch console. Expected banner:
   `JFLTE: APQ8064 shim, GPT0 timer, SDCC1 root`, loader log with cache/system/
   userdata LBAs, SDCC version/clk/pwr, then XNU `Darwin Kernel Version ...`.
   If display stays on Samsung logo: check MDP4/DSI state; if kernel prints on
   RAM log only there is no way to read it without a display or eMMC log flush
   (next tool: persistent log to unused eMMC tail or UART).
4. If XNU hangs after version line: debug timer (DGT count increments? GPT0 IRQ
   firing? GICC_HPPIR? fleh_decirq entry). Add checkpoint values to the MDP4
   banner; keep small.
5. Once launchd runs: mount root/var; prepare Apple IOSurface/IOMobileFramebuffer
   bridge (port m0xnu disp/AKS hooks into disp.c) and CPU/GLES rendering path;
   then touch/keys/PMIC.

### Input driver implemented (tools/xnushim/input.c)

- `jf_input_init()` maps PM8921 SSBI1 (PA 0x00500000) and GSBI3 QUP (PA 0x16280000)
  once from `jf_timer_init()`; no libc, no allocations, no VLAs.
- `jf_input_poll()` reads keys (PM8921 SSBI RT status, active-low) + touch
  (GSBI3 polled I2C, RMI4 PDT scan 0xE9..0x0A pages 0..9, F01/F12, 5-byte
  finger records), updates the exported mailbox `jf_input_mailbox`
  (`magic "JFIN"`, `seq`, `ticks`, `keys` bit0 Home/bit1 Vol+/bit2 Vol-/bit3
  Power, `n_touch`, `touch[JF_INPUT_MAX_TOUCH]` {valid,status,x,y,ts}) and logs
  changes to the RAM/MDP4 console.
- `jf_input_init()` is called from `jf_timer_init()` (shim.c timer_init
  context) once at boot; `jf_input_poll()` runs from `jf_irq_dispatch_c()` on
  every GPT0 timer tick (INTID 18). Userspace HID bridge (ExyTouchd) reads the
  mailbox via an external method; not ported here (no iOS armv7 linker/codesign
  in WSL).
- NOT hardware-tested: PM8921 SSBI timing, GSBI3 QUP clock/pinmux left by LK,
  touch LDO state (LDO17/LDO22 not enabled; unverified), backboardd HID
  injection. No PMIC LDO writes (conservative).
- `mkxnu.py build_shim` compiles `input.c` with `--prefix-alloc-sections=.drv`
  and exports `jf_input_mailbox` address in its info dict (`mailbox` key,
  virtual address of the exported symbol) for the HID bridge; STUB_AREA and
  DRV_AREA overflow asserts pass offline.

## Open risks / unverified assumptions

- LK may not leave SDCC1 powered/selected or its load address may differ from
  0x80208000 (stock boot.img header check in mkboot.py catches address only).
- Loader GPT read assumes sector addressing (high-capacity eMMC); direct fast
  path assumes card remains selected.
- IRQ vector patching/behavior with high vectors and 0xFFFF0000 alias; branch
  target is within the same 4 KiB vector page, so PC-relative branch works, but
  this is untested on Krait.
- QGIC2 non-secure GICC_HPPIR/CTLR semantics and group assignment.
- GPT0 event timer at 32.768 kHz may be too coarse for XNU; if timers misbehave,
  switch event to DGT match at 6.75 MHz (TMR0+0x24 block) or test GPT1/DGT.
- MDP4 register writes may be overwritten by LK/DSI or wrong format/pattern;
  panel stays on LK splash if so.
- Memory window 0x90000000..0xB0000000 and framebuffer 0xB0020000..0xB0810000
  could overlap firmware/ION/XPU carveouts or exceed actual RAM end.
- `mkxnu.py` emits `payload_crc32`; loader verifies. If patching, keep header
  layout in sync with loader.c and README/NOTES.
- Touch/key code is unverified hardware behavior: PM8921 SSBI timing, GSBI3
  QUP clock/pinmux state left by LK, touch LDO state, and whether iOS 9's
  backboardd accepts injected HID events all need real-device logs.
- Full rootfs preparation (`dmg2img` -> raw disk -> `extract_hfs.py` -> HFS
  root/var images) is still manual; probe only proves key/decryption.

## Credits / references

- m0xnu (dipa-studio) GPL-3.0: A5 addresses, taps.S/shim.ld, AIC emulation,
  md_strategy/devfs pattern, AKS/time patches.
- Floppikrob/ios-galaxy-s8: Samsung BOOT image packing pattern and S-Boot
  loader/framebuffer diagnostics approach (user suggested it; useful reference).
- Qualcomm APQ8064 vendor kernel in this session's `/g/Dev/ref/jf-kernel`, mainline
  qcom-apq8064 DTS/timer-qcom/qcom-wdt, ios7-klte MSM SDCC S4 Mini code.
