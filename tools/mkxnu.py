#!/usr/bin/env python3
"""Build out/xnu-jflte.bin: patched iPhone4,1 iOS 9.3.5 XNU + APQ8064 shim.

The flat image starts with a 512-byte loader header followed by the flattened
XNU Mach-O image, DeviceTree, boot_args, trampoline and shim data. The Samsung
S4 loader stub (firmware/loader) reads this file from the GPT "cache" partition
and jumps to the trampoline.

The A5 kernelcache addresses and most patch constants follow m0xnu (GPL-3.0),
retargeted from Exynos 4412 to APQ8064 (QGIC2, GPT0/DGT, SDCC1, MDP4).

Usage: python3 tools/mkxnu.py [--args "..."] [--emmc-root] [--normal-boot] [-o out/xnu-jflte.bin]
"""
import argparse
import hashlib
import os
import struct
import subprocess
import tempfile
import zlib

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
KERNEL = os.path.join(ROOT, "fw/kernelcache.n94.macho")
DTREE = os.path.join(ROOT, "fw/DeviceTree.n94ap.bin")

VIRT = 0x80000000
PHYS = 0x90000000
MEMSIZE = 0x20000000          # 512 MiB window 0x90000000..0xB0000000 (override with --phys/--mem)
PAGE = 0x1000
EMMC_ROOT_SIZE = 0x7ffff000   # md0 size ceiling (memdev keeps size<<12 in 32 bits)

DT_SET = {
    ("cpu0", "timebase-frequency"): 6_750_000,      # DGT 27 MHz / 4
    ("cpu0", "fixed-frequency"): 6_750_000,
    ("cpu0", "clock-frequency"): 1_900_000_000,
    ("cpu0", "bus-frequency"): 400_000_000,
    ("cpu0", "memory-frequency"): 800_000_000,
    ("cpu0", "peripheral-frequency"): 100_000_000,
    # Apple I/O window; AIC register reads/writes are intercepted in the shim.
    ("arm-io", "ranges"): (0, 0x10000000, 0x10000000),
    ("uart0", "reg"): (0x03820000, 0x1000),
    # panic-log region above XNU RAM; pinfo mailbox occupies the first page
    ("pram", "reg"): (PHYS + MEMSIZE + 0x1000, 0x10000),
    ("chosen", "random-seed"): os.urandom,
    ("chosen", "nvram-proxy-data"): lambda n: nvram_image(n),
    ("chosen", "display-scale"): 2,
    ("chosen", "board-id"): 8,
    ("chosen", "chip-id"): 0x8940,
    ("chosen", "unique-chip-id"): (0x4558594E, 0x34343132),
    ("clcd", "dot-pitch"): 441,
}

DT_RENAME = {
    ("device-tree", "secure-root-prefix"): "x-secure-root-prefix",
    ("arm-io", "bus-timeout"): "x-bus-timeout",
    ("cpu0", "function-cpu_idle"): "x-function-cpu_idle",
    ("cpu0", "function-platform_cache"): "x-function-platform_cache",
    ("cpu0", "function-enable_core"): "x-function-enable_core",
    ("cpu1", "function-cpu_idle"): "x-function-cpu_idle",
    ("cpu1", "function-platform_cache"): "x-function-platform_cache",
    ("cpu1", "function-enable_core"): "x-function-enable_core",
    ("cpu2", "function-cpu_idle"): "x-function-cpu_idle",
    ("cpu2", "function-platform_cache"): "x-function-platform_cache",
    ("cpu2", "function-enable_core"): "x-function-enable_core",
    ("cpu3", "function-cpu_idle"): "x-function-cpu_idle",
    ("cpu3", "function-platform_cache"): "x-function-platform_cache",
    ("cpu3", "function-enable_core"): "x-function-enable_core",
}

ARM_IO_KEEP = {"aic", "uart0"}
TOP_OFF = {"buttons", "dock", "charger", "baseband", "backlight", "sacm"}


def nvram_image(n):
    """CHRP NVRAM image with a platform-uuid so IOPlatformUUID / gethostuuid work."""
    def part(sig, size, name, body=b""):
        h = bytearray(struct.pack("<BBH12s", sig, 0, size // 16, name))
        c = h[0]
        for b in h[2:]:
            c += b
            c = (c & 0xFF) + (c >> 8)
        h[1] = c
        return bytes(h) + body + bytes(size - 16 - len(body))
    half = n // 2 & ~15
    common_vars = b"platform-uuid=S4IOS935JFLTE!\x00"
    img = part(0x70, half, b"common", common_vars) + part(0x7F, n - half, b"wwwwwwwwwwww")
    assert len(img) == n and n % 16 == 0
    return img


def align(x, a):
    return (x + a - 1) & ~(a - 1)


def p2v(p):
    return p - PHYS + VIRT


def v2p(v):
    return v - VIRT + PHYS


def macho_segments(m):
    assert struct.unpack_from("<II", m) == (0xFEEDFACE, 12), "need 32-bit ARM Mach-O"
    segs, entry, off = [], None, 28
    for _ in range(struct.unpack_from("<I", m, 16)[0]):
        cmd, size = struct.unpack_from("<II", m, off)
        if cmd == 1:
            name = m[off + 8:off + 24].rstrip(b"\0").decode()
            va, vs, fo, fs = struct.unpack_from("<IIII", m, off + 24)
            if vs:
                segs.append((name, va, vs, fo, fs))
        elif cmd == 5:
            entry = struct.unpack_from("<I", m, off + 16 + 15 * 4)[0]
        off += size
    return sorted(segs, key=lambda s: s[1]), entry


def arm_b(site, target):
    off = target - (site + 8)
    assert off % 4 == 0 and -(1 << 25) <= off < (1 << 25)
    return 0xEA000000 | ((off >> 2) & 0xFFFFFF)


def arm_bl(site, target):
    off = target - (site + 8)
    assert off % 4 == 0 and -(1 << 25) <= off < (1 << 25)
    return 0xEB000000 | ((off >> 2) & 0xFFFFFF)


def thumb_bl(site, target):
    assert target & 1
    off = (target & ~1) - (site + 4)
    assert -(1 << 24) <= off < (1 << 24)
    s = (off >> 24) & 1
    i1, i2 = (off >> 23) & 1, (off >> 22) & 1
    j1, j2 = (~i1 ^ s) & 1, (~i2 ^ s) & 1
    return 0xF000 | (s << 10) | ((off >> 12) & 0x3FF), 0xD000 | (j1 << 13) | (j2 << 11) | ((off >> 1) & 0x7FF)


def selftest():
    assert thumb_bl(0x800be856, 0x800bded8 | 1) == (0xF7FF, 0xFB3F)
    assert thumb_bl(0x80388958, 0x800c5111) != 0
    assert arm_b(0x800c5018, 0x800c5110) & 0xFF000000 == 0xEA000000
    assert len(nvram_image(0x100)) == 0x100


def assemble(src, base):
    with tempfile.TemporaryDirectory() as d:
        s, o, e, b = (os.path.join(d, n) for n in ("a.S", "a.o", "a.elf", "a.bin"))
        open(s, "w").write(".global _start\n_start:\n" + src)
        subprocess.run(["arm-none-eabi-as", "-march=armv7-a", s, "-o", o], check=True)
        subprocess.run(["arm-none-eabi-ld", f"-Ttext={base:#x}", o, "-o", e], check=True)
        subprocess.run(["arm-none-eabi-objcopy", "-O", "binary", e, b], check=True)
        return open(b, "rb").read()


def dt_fixup(dt, ramdisk=None, keep=ARM_IO_KEEP):
    dt = bytearray(dt)

    def walk(off, parent=None):
        nprops, nchildren = struct.unpack_from("<II", dt, off)
        off += 8
        name, props = None, {}
        for _ in range(nprops):
            ln = struct.unpack_from("<I", dt, off + 32)[0]
            struct.pack_into("<I", dt, off + 32, ln & 0x7FFFFFFF)
            pname = dt[off:off + 32].split(b"\0")[0].decode()
            props[pname] = (off + 36, ln & 0x7FFFFFFF)
            if pname == "name":
                name = dt[off + 36:off + 36 + (ln & 0x7FFFFFFF)].split(b"\0")[0].decode()
            off += 36 + align(ln & 0x7FFFFFFF, 4)
        for (node, pname), val in DT_SET.items():
            if node == name and pname in props:
                if callable(val):
                    val = val(props[pname][1])
                if not isinstance(val, bytes):
                    val = struct.pack(f"<{len(val)}I", *val) if isinstance(val, tuple) else struct.pack("<I", val)
                assert props[pname][1] == len(val), f"{node}.{pname}: DT length {props[pname][1]} != {len(val)}"
                dt[props[pname][0]:props[pname][0] + len(val)] = val
        for (node, pname), new in DT_RENAME.items():
            if node == name and pname in props:
                o = props[pname][0] - 36
                dt[o:o + 32] = new.encode().ljust(32, b"\0")
        if ramdisk and name == "memory-map":
            o, ln = props["MemoryMapReserved-0"]
            assert ln == 8
            dt[o - 36:o - 4] = b"RAMDisk".ljust(32, b"\0")
            dt[o:o + 8] = struct.pack("<II", *ramdisk)
        if (parent == "arm-io" and name not in keep) or (parent == "device-tree" and name in TOP_OFF):
            for k in ["compatible"] if "compatible" in props else ["device_type", "name"]:
                if k in props:
                    o, ln = props[k]
                    dt[o:o + ln] = b"disabled".ljust(ln, b"\0")[:ln - 1].ljust(ln, b"\0")
        for _ in range(nchildren):
            off = walk(off, name)
        return off

    assert walk(0) <= len(dt)
    return bytes(dt)


# A5 iPhone4,1 9.3.5 kernelcache patches (same file m0xnu targets).
KPATCH = {
    0x800be3a4: (bytes.fromhex("dbf80000"), bytes.fromhex("5bf8040c")),
    0x8027bb8a: (bytes.fromhex("4af60041" "0546" "cff62341" "0622"),
                 bytes.fromhex("44f24021" "0546" "c0f20f01" "0022")),
    0x8054c5c2: (bytes.fromhex("59d0"), bytes.fromhex("00bf")),
}

STUB_AREA = (0x800c5110, 0x800c6000)
DRV_AREA = (0x81100a48, 0x81124ef8)
DRV_KEXT_MATCH = (b"vxe,s5l8940x", b"vxe,s5l8945x")
PRELINK_INFO_VA, PRELINK_INFO_SIZE = 0x811ac000, 0xac000

TIMER_INIT_SITE = 0x80388958
TIMER_INIT_ORIG = bytes.fromhex("42f214016ff00042425042f210010122425042f21801002c4250")
AMFI_BOOTARG_GATE = 0x80764fec
AMFI_BOOTARG_ORIG = bytes.fromhex("71d0")
AMFI_TC_INIT_SITE = 0x807650da
AMFI_TC_INIT_ORIG = bytes.fromhex("c0f80080")
TBD_OPS = 0x803f5790
TBD_OPS_ORIG = struct.pack("<4I", 0x800c8bcc, 0x800c8be0, 0x800c8c0c, 0x800c8c20)
HOOKS = {
    0x803891bc: (bytes.fromhex("b0b502af04464df2"), "jf_putc"),
    0x80366e40: (bytes.fromhex("b0b502af05460c46"), "jf_cpu_signal"),
    0x800287bc: (bytes.fromhex("b0b502af4df69e65"), "jf_tap_conslog"),
    0x80364c94: (bytes.fromhex("80b56f4682b043f6"), "jf_gmt_time"),
    0x80364cc4: (bytes.fromhex("014643f61e30c0f2"), "jf_set_gmt_time"),
    0x80363c08: (bytes.fromhex("b0b502af0d460168"), "jf_get_utc_time"),
    0x80363c20: (bytes.fromhex("0268d2f888231047"), "jf_set_utc_time"),
    0x8055189c: (bytes.fromhex("f0b503af4df8048d"), "jf_get_utc_time"),
    0x80551938: (bytes.fromhex("b0b502af87b01748"), "jf_set_utc_time"),
    0x800ce390: (bytes.fromhex("b0b502af48f24e10"), "jf_cons_putc"),
    0x80364390: (bytes.fromhex("f0b503af2de9000d"), "jf_halt_restart"),
}
VTABLE_HOOKS = {
    0x80f0c420: (0x80f0b5a9, "jf_aic_read"),
    0x80f0c424: (0x80f0b5c1, "jf_aic_write"),
    0x80404908: (0x800d4461, "jf_md_strategy"),
    0x80579038: (0x8054cb9d, "jf_cpu_quiesce"),
    0x8057903c: (0x8054cbcd, "jf_cpu_start"),
}
USER_FAULT_SITE = 0x800ccbc2
VM_FAULT_INTERNAL = 0x800792c5
IRQ_VECTOR_SITE = 0x800c5018
IRQ_VECTOR_ORIG = 0xe28ff060        # adr pc, Lexc_irq_vector
SHIM_DIR = os.path.join(ROOT, "tools/xnushim")


def build_shim(text_va, data_va):
    cflags = ["-mthumb", "-march=armv7-a", "-mfloat-abi=soft", "-fcall-used-r9", "-Os",
              "-ffreestanding", "-fno-builtin", "-nostdlib", "-Wall", "-Werror",
              f"-I{SHIM_DIR}"]
    with tempfile.TemporaryDirectory() as d:
        elf = os.path.join(d, "shim.elf")
        drvs = []
        for src in ("drivers.c", "disp.c", "input.c", "mmu.c"):
            obj = os.path.join(d, src[:-2] + ".o")
            subprocess.run(["arm-none-eabi-gcc", *cflags, "-c", "-o", obj,
                            os.path.join(SHIM_DIR, src)], check=True)
            subprocess.run(["arm-none-eabi-objcopy", "--prefix-alloc-sections=.drv", obj], check=True)
            drvs.append(obj)
        subprocess.run(["arm-none-eabi-gcc", *cflags,
                        f"-Wl,--defsym=TEXT_BASE={text_va:#x}",
                        f"-Wl,--defsym=DATA_BASE={data_va:#x}",
                        f"-Wl,--defsym=DRV_BASE={DRV_AREA[0]:#x}",
                        f"-Wl,-T,{os.path.join(SHIM_DIR, 'shim.ld')}", "-Wl,-e,0", "-o", elf,
                        os.path.join(SHIM_DIR, "timer.S"), os.path.join(SHIM_DIR, "taps.S"),
                        os.path.join(SHIM_DIR, "shim.c"), *drvs, "-lgcc"], check=True)
        st = subprocess.run(["arm-none-eabi-readelf", "-sW", elf], capture_output=True, text=True, check=True).stdout
        syms = {}
        for line in st.splitlines():
            f = line.split()
            if len(f) == 8 and f[0][:-1].isdigit() and f[6] != "UND":
                syms[f[7]] = int(f[1], 16)
        out = []
        for sec in (".text", ".data", ".drv"):
            b = os.path.join(d, sec[1:] + ".bin")
            subprocess.run(["arm-none-eabi-objcopy", "-O", "binary", "-j", sec, elf, b], check=True)
            out.append(open(b, "rb").read())
        return out[0], out[1], out[2], syms


def boot_args(top, dt_phys, dt_len, cmdline):
    cmd_b = cmdline.encode()
    if len(cmd_b) >= 256:
        raise ValueError(f"boot-args too long ({len(cmd_b)} >= 256 bytes): {cmdline!r}")
    video = (0, 0, 0, 0, 0, 0)
    ba = struct.pack("<HHIIII6IIII256sII", 1, 2, VIRT, PHYS, MEMSIZE, top, *video,
                     0, p2v(dt_phys), dt_len, cmd_b, 0, MEMSIZE)
    assert len(ba) == 0x140
    return ba


def trampoline(mailbox_unused, ba_phys, entry_pa, stop):
    return f"""
	.syntax unified
	.arm
	cpsid	if
	@ Recovery reason + sane APQ8064 watchdog (TMR0+0x38; bark +0x14, bite +0x24, en +0x08)
	ldr	r0, =0x2a03f65c
	ldr	r1, =0x77665502
	str	r1, [r0]
	ldr	r0, =0x00903820
	mov	r1, #1
	str	r1, [r0]
	ldr	r0, =0x0208a038
	mov	r1, #1
	str	r1, [r0]
	ldr	r1, =983040		@ 30 s at 32768 Hz
	str	r1, [r0, #0x14]
	ldr	r1, =1081344		@ 33 s
	str	r1, [r0, #0x24]
	mov	r1, #1
	str	r1, [r0, #0x08]
	{"b ." if stop else ""}
	ldr	r0, ={ba_phys:#x}
	ldr	pc, ={entry_pa:#x}
	.ltorg
"""


def build(cmdline, emmc_root=False, normal_boot=False, ramdisk=None, stop=False, trust_cache=()):
    m = open(KERNEL, "rb").read()
    segs, entry = macho_segments(m)
    start = v2p(segs[0][1])
    kend = v2p(max(va + vs for _, va, vs, _, _ in segs))

    text_va, gap_end = STUB_AREA
    assert m[text_va - segs[0][1] + segs[0][3]:gap_end - segs[0][1] + segs[0][3]].count(0) == gap_end - text_va

    dt = open(DTREE, "rb").read()
    dt_phys = align(kend, PAGE)
    ba_phys = align(dt_phys + len(dt), PAGE)
    tr_phys = ba_phys + PAGE
    data_phys = tr_phys + PAGE
    shim, shim_data, drv, syms = build_shim(text_va, p2v(data_phys))
    assert text_va + len(shim) <= gap_end, f"shim overflows STUB_AREA by {text_va + len(shim) - gap_end:#x}"
    assert DRV_AREA[0] + len(drv) <= DRV_AREA[1], f"drivers overflow DRV_AREA by {DRV_AREA[0] + len(drv) - DRV_AREA[1]:#x}"

    tc = b""
    if trust_cache:
        tc = pack_trust_cache(load_trust_cache_hashes(trust_cache))
    tc_phys = align(data_phys + len(shim_data), PAGE)
    rd_phys = align(tc_phys + len(tc), PAGE)
    rd = open(ramdisk, "rb").read() if ramdisk else b""
    top = align(rd_phys + len(rd), 0x4000)
    assert top <= PHYS + MEMSIZE, f"image top {top:#x} exceeds XNU RAM end {PHYS + MEMSIZE:#x}"

    dt = dt_fixup(dt, (rd_phys, len(rd)) if rd else (rd_phys, EMMC_ROOT_SIZE) if emmc_root else None)

    img = bytearray(top - start)

    def put(phys, data):
        o = phys - start
        assert 0 <= o and o + len(data) <= len(img), f"put({phys:#x}, {len(data):#x}) out of bounds"
        img[o:o + len(data)] = data

    for _, va, vs, fo, fs in segs:
        put(v2p(va), m[fo:fo + min(fs, vs)])
    for va, (old, new) in KPATCH.items():
        o = v2p(va) - start
        assert img[o:o + len(old)] == old, f"KPATCH {va:#x}: unexpected bytes"
        img[o:o + len(new)] = new
    put(v2p(text_va), shim)
    put(data_phys, shim_data)
    put(v2p(DRV_AREA[0]), drv)
    info_lo = v2p(PRELINK_INFO_VA) - start
    for name in DRV_KEXT_MATCH:
        n = img.count(name, info_lo, info_lo + PRELINK_INFO_SIZE)
        assert n == 1, f"{name}: {n} matches in __PRELINK_INFO"
        o = img.index(name, info_lo, info_lo + PRELINK_INFO_SIZE)
        img[o:o + len(name)] = b"vxe,disabled"

    pinfo_pa = PHYS + MEMSIZE
    fb_pa = pinfo_pa + 0x20000
    put(v2p(syms["jf_pinfo_pa"]), struct.pack("<I", pinfo_pa))
    put(v2p(syms["jf_fb_pa"]), struct.pack("<I", fb_pa))
    put(v2p(syms["jf_phys_base"]), struct.pack("<I", PHYS))
    put(v2p(syms["jf_mem_size"]), struct.pack("<I", MEMSIZE))
    if tc:
        put(tc_phys, tc)
        put(v2p(syms["jf_tc_head"]), struct.pack("<I", p2v(tc_phys)))

    o = v2p(AMFI_BOOTARG_GATE) - start
    assert img[o:o + len(AMFI_BOOTARG_ORIG)] == AMFI_BOOTARG_ORIG
    img[o:o + 2] = bytes.fromhex("00bf")
    o = v2p(AMFI_TC_INIT_SITE) - start
    assert img[o:o + len(AMFI_TC_INIT_ORIG)] == AMFI_TC_INIT_ORIG
    img[o:o + 4] = struct.pack("<HH", *thumb_bl(AMFI_TC_INIT_SITE, syms["jf_amfi_init_tc"]))

    o = v2p(TIMER_INIT_SITE) - start
    assert img[o:o + len(TIMER_INIT_ORIG)] == TIMER_INIT_ORIG
    call = struct.pack("<HH", *thumb_bl(TIMER_INIT_SITE, syms["jf_timer_init"]))
    img[o:o + 26] = call + bytes.fromhex("00bf") * 9 + bytes.fromhex("002c00bf")

    o = v2p(TBD_OPS) - start
    assert img[o:o + 16] == TBD_OPS_ORIG
    img[o:o + 16] = struct.pack("<4I", *(syms[s] for s in (
        "jf_fiq", "jf_get_timebase", "jf_get_decrementer", "jf_set_decrementer")))

    o = v2p(USER_FAULT_SITE) - start
    assert img[o:o + 4] == struct.pack("<HH", *thumb_bl(USER_FAULT_SITE, VM_FAULT_INTERNAL))
    img[o:o + 4] = struct.pack("<HH", *thumb_bl(USER_FAULT_SITE, syms["jf_user_vm_fault"]))

    for va, (orig, sym) in HOOKS.items():
        assert va % 4 == 0
        o = v2p(va) - start
        assert img[o:o + len(orig)] == orig, f"HOOK {va:#x} ({sym}): unexpected bytes {img[o:o + 8].hex()}"
        img[o:o + 8] = bytes.fromhex("dff800f0") + struct.pack("<I", syms[sym])

    for va, (orig, sym) in VTABLE_HOOKS.items():
        o = v2p(va) - start
        assert img[o:o + 4] == struct.pack("<I", orig), f"vtable slot {va:#x}: unexpected"
        img[o:o + 4] = struct.pack("<I", syms[sym])

    # IRQ vector entry -> ARM branch to jf_irq_entry (same 4 KiB vector page).
    assert syms["jf_irq_entry"] % 4 == 0, "jf_irq_entry must be ARM code"
    o = v2p(IRQ_VECTOR_SITE) - start
    assert struct.unpack_from("<I", img, o)[0] == IRQ_VECTOR_ORIG, "IRQ vector unexpected bytes"
    struct.pack_into("<I", img, o, arm_b(IRQ_VECTOR_SITE, syms["jf_irq_entry"]))

    put(dt_phys, dt)
    put(rd_phys, rd)
    put(ba_phys, boot_args(top, dt_phys, len(dt), cmdline))
    tramp = assemble(trampoline(0, ba_phys, v2p(entry), stop), tr_phys)
    assert len(tramp) <= PAGE
    put(tr_phys, tramp)

    info = dict(start=start, entry=v2p(entry), tramp=tr_phys, boot_args=ba_phys,
                dt=dt_phys, dt_size=len(dt), pinfo=pinfo_pa, fb=fb_pa, top=top,
                shim=text_va, shim_data=data_phys, drv=DRV_AREA[0],
                log=syms.get("jf_log", 0), pinfo_sym=syms.get("jf_pinfo_pa", 0),
                mailbox=syms.get("jf_input_mailbox", 0))
    return bytes(img), info


def pack_trust_cache(hashes):
    uniq = sorted(set(hashes))
    uuid = hashlib.sha1(b"".join(uniq)).digest()[:16]
    return struct.pack("<I16sI", 0, uuid, len(uniq)) + b"".join(uniq)


def macho_cdhash(data):
    magic, _, _, _, ncmds, _, _ = struct.unpack_from("<7I", data, 0)
    assert magic == 0xFEEDFACE, "not a 32-bit Mach-O"
    off = 28
    for _ in range(ncmds):
        cmd, cmdsize = struct.unpack_from("<II", data, off)
        if cmd == 0x1D:
            doff, _ = struct.unpack_from("<II", data, off + 8)
            smagic, _, count = struct.unpack_from(">III", data, doff)
            assert smagic == 0xFADE0CC0, "bad SuperBlob magic"
            for i in range(count):
                slot, boff = struct.unpack_from(">II", data, doff + 12 + i * 8)
                bmagic, blen = struct.unpack_from(">II", data, doff + boff)
                if slot == 0 and bmagic == 0xFADE0C02:
                    return hashlib.sha1(data[doff + boff:doff + boff + blen]).digest()
            raise ValueError("no CodeDirectory in LC_CODE_SIGNATURE")
        off += cmdsize
    raise ValueError("no LC_CODE_SIGNATURE in Mach-O")


def load_trust_cache_hashes(paths):
    hashes = []
    for p in paths:
        data = open(p, "rb").read()
        if data[:4] == b"\xce\xfa\xed\xfe":
            hashes.append(macho_cdhash(data))
        else:
            for line in data.decode().splitlines():
                s = line.split("#", 1)[0].strip()
                if s:
                    h = bytes.fromhex(s)
                    assert len(h) == 20
                    hashes.append(h)
    return hashes


def write_image(payload, out, info):
    hdr = bytearray(512)
    hdr[0:8] = b"JFXNULDR"
    struct.pack_into("<I", hdr, 8, 1)                 # version
    struct.pack_into("<I", hdr, 12, 512)              # header_size
    struct.pack_into("<I", hdr, 16, 512)              # payload_offset
    struct.pack_into("<I", hdr, 20, len(payload))     # payload_size
    struct.pack_into("<I", hdr, 24, info["start"])    # load_pa
    struct.pack_into("<I", hdr, 28, info["tramp"])    # tramp_pa
    struct.pack_into("<I", hdr, 32, info["entry"])    # entry_pa
    struct.pack_into("<I", hdr, 36, info["boot_args"])# boot_args_pa
    struct.pack_into("<I", hdr, 40, PHYS)
    struct.pack_into("<I", hdr, 44, MEMSIZE)
    struct.pack_into("<I", hdr, 48, info["dt"])       # dt_pa
    struct.pack_into("<I", hdr, 52, info["dt_size"])
    struct.pack_into("<I", hdr, 56, info["pinfo"])
    struct.pack_into("<I", hdr, 60, zlib.crc32(payload) & 0xffffffff)
    struct.pack_into("<I", hdr, 64, 0)                # flags
    data = bytes(hdr) + payload
    pad = (-len(data)) & 511
    data += b"\0" * pad
    os.makedirs(os.path.dirname(os.path.abspath(out)), exist_ok=True)
    open(out, "wb").write(data)
    return data


def main():
    global PHYS, MEMSIZE
    selftest()
    ap = argparse.ArgumentParser()
    ap.add_argument("--args", default="-v cpus=1 debug=0x8 serial=3")
    ap.add_argument("--emmc-root", action="store_true", help="root md0 from GPT SYSTEM (read-only)")
    ap.add_argument("--normal-boot", action="store_true", help="rootdev=md0 instead of rd=md0 (needs md1 /private/var)")
    ap.add_argument("--ramdisk", help="raw HFS+ image to boot as md0")
    ap.add_argument("--phys", type=lambda v: int(v, 0), default=PHYS, help="XNU physical RAM base")
    ap.add_argument("--mem", type=lambda v: int(v, 0), default=MEMSIZE, help="XNU RAM size")
    ap.add_argument("--trust-cache", action="append", default=[])
    ap.add_argument("--stop", action="store_true", help="stop in the trampoline")
    ap.add_argument("-o", "--output", default=os.path.join(ROOT, "out/xnu-jflte.bin"))
    a = ap.parse_args()
    PHYS, MEMSIZE = a.phys, a.mem
    DT_SET[("pram", "reg")] = (PHYS + MEMSIZE + 0x1000, 0x10000)
    root = " rootdev=md0" if a.normal_boot else " rd=md0"
    args = a.args + (root if (a.ramdisk or a.emmc_root) else "")
    payload, info = build(args, a.emmc_root, a.normal_boot, a.ramdisk, a.stop, a.trust_cache)
    data = write_image(payload, a.output, info)
    print(" ".join(f"{k}={v:#x}" if isinstance(v, int) else f"{k}={v}" for k, v in info.items()),
          f"payload={len(payload):#x} file={len(data):#x}")
    print(f"wrote {a.output}")


if __name__ == "__main__":
    main()
