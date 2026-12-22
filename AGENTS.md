# Working on ios-jflte

- Target: Samsung Galaxy S4 GT-I9505 (`jfltexx`, APQ8064, 2 GB RAM, 1080x1920
  AMOLED, 16/32 GB eMMC), iPhone4S iOS 9.3.5 (13G36) XNU kernelcache/userland.
- Read `NOTES.md` before starting: it records what is built, what is assumed vs
  measured, and the next concrete actions. Update the handoff after milestones.
- No Apple/Samsung binaries in git. Keep `fw/`, `out/`, boot/root images,
  device logs, serials, backups and `*.img` ignored.
- Build offline checks:
  - `bash firmware/loader/build.sh`
  - `python3 tools/mkxnu.py --emmc-root --normal-boot`
  - `python3 -m unittest discover -s tests` (if present)
- Hardware paths in this tree are **not yet verified on an S4**; never claim a
  boot/display/touch result without a fresh device log/screenshot.
- Flashing BOOT/CACHE/SYSTEM/USERDATA is destructive. Confirm with the user
  before any destructive device action; back up BOOT, recovery, EFS, PIT and
  bootloaders first. The loader itself writes recovery restart reason
  `0x77665502` on failure; keep TWRP/stock recovery available.
- A5 kernelcache patch addresses are for `kernelcache.n94.macho` (13G36) only.
  Keep `tools/mkxnu.py` byte assertions in place; they catch wrong firmware.
- Use the project conventions: bare-metal code is freestanding, no libc, no
  VLAs/allocations in the loader; shim `.text` must fit `0x800c5110..0x800c6000`,
  larger drivers go in `.drv` (`0x81100a48..0x81124ef8`).
