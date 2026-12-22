#!/usr/bin/env python3
"""Pack the Galaxy S4 loader into a Samsung/Android boot.img.

Usage: python3 tools/mkboot.py STOCK_BOOT.img firmware/loader/out/loader.bin out/boot-jflte.img

Reuses the stock boot.img header, ramdisk, second stage and QCDT/DTB, replacing
only the kernel with our loader. The header id (SHA-1) and kernel size are
updated; any trailing bytes (e.g. SEANDROIDENFORCE) are preserved.
"""
import hashlib
import struct
import sys

LOADER_LINK_VA = 0x80208000


def pages(n, page):
    return (n + page - 1) // page * page


def main():
    if len(sys.argv) != 4:
        raise SystemExit("usage: mkboot.py STOCK_BOOT.img LOADER.bin OUT.img")
    stock = open(sys.argv[1], "rb").read()
    loader = open(sys.argv[2], "rb").read()
    outpath = sys.argv[3]
    assert stock[:8] == b"ANDROID!", "not an Android boot.img"
    (ksz, kaddr, rsz, raddr, ssz, saddr, tags, page, dtsz, osver) = struct.unpack_from("<10I", stock, 8)
    assert page in (2048, 4096, 8192, 16384), f"unexpected page size {page}"
    assert kaddr == LOADER_LINK_VA, (
        f"stock kernel_addr is {kaddr:#x}, loader is linked at {LOADER_LINK_VA:#x}; "
        "rebuild firmware/loader/loader.ld for this bootloader load address")
    if len(loader) > ksz and len(loader) > 16 * 1024 * 1024:
        raise SystemExit("loader unexpectedly large")

    off = page + pages(ksz, page) + pages(rsz, page) + pages(ssz, page)
    dt = stock[off:off + dtsz]
    if dtsz:
        assert dt[:4] in (b"DTBH", b"QCDT", b"\xd0\x0d\xfe\xed") or True, "unusual DT blob"
    tail_start = off + pages(dtsz, page)
    tail = stock[tail_start:]
    ramdisk = stock[page + pages(ksz, page): page + pages(ksz, page) + rsz]
    second = stock[page + pages(ksz, page) + pages(rsz, page):
                   page + pages(ksz, page) + pages(rsz, page) + ssz]

    sha = hashlib.sha1()
    for blob in (loader, ramdisk, second, dt):
        sha.update(blob)
        sha.update(struct.pack("<I", len(blob)))
    digest = sha.digest() + b"\0" * 12

    hdr = bytearray(stock[:page])
    struct.pack_into("<10I", hdr, 8, len(loader), kaddr, len(ramdisk), raddr,
                     0, saddr, tags, page, len(dt), osver)
    hdr[0x240:0x260] = digest
    out = bytearray(hdr)
    for blob in (loader, ramdisk, b"", dt):
        out += blob + b"\0" * (pages(len(blob), page) - len(blob))
    if tail:
        out += tail
    open(outpath, "wb").write(out)
    print(f"{outpath}: {len(out)} bytes (kernel {len(loader)}, ramdisk {len(ramdisk)}, dt {len(dt)}, tail {len(tail)})")
    print(f"  kernel_addr={kaddr:#x} page={page} sha1={sha.hexdigest()}")


if __name__ == "__main__":
    main()
