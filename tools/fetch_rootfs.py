#!/usr/bin/env python3
"""Fetch and decrypt the iPhone4,1 iOS 9.3.5 (13G36) root filesystem DMG.

Uses HTTP Range reads through the IPSW zip central directory (no full IPSW
download), then decrypts the encrcdsa DMG. The result is a raw/UDIF Apple disk
image containing an Apple partition map; extract the HFS volume with
dmg2img + tools/extract_hfs.py.

Usage: python3 tools/fetch_rootfs.py [outdir]   (default: fw/)
"""
import io
import os
import sys
import tempfile
import urllib.request
import zipfile
from cryptography.hazmat.primitives.ciphers import Cipher, algorithms, modes
import hashlib
import hmac
import struct

IPSW = ("https://secure-appldnld.apple.com/iOS9.3.5/031-73068-20160825-6A2B99DE-6711-11E6-BB8F-133834D2D062/"
        "iPhone4,1_9.3.5_13G36_Restore.ipsw")
ROOTFS_MEMBER = "058-48374-036.dmg"
ROOTFS_KEY = "677d05afbb9a1eaa5f5e353829df15c4a5a6a2f7c2f354dadbff11e4aad7e97bf8f9275d"


class HttpFile(io.RawIOBase):
    def __init__(self, url):
        self.url, self.pos = url, 0
        with urllib.request.urlopen(urllib.request.Request(url, method="HEAD")) as r:
            self.size = int(r.headers["Content-Length"])

    def seekable(self): return True
    def readable(self): return True
    def tell(self): return self.pos
    def seek(self, off, whence=0):
        self.pos = {0: off, 1: self.pos + off, 2: self.size + off}[whence]
        return self.pos
    def read(self, n=-1):
        if n < 0: n = self.size - self.pos
        if n == 0 or self.pos >= self.size: return b""
        end = min(self.pos + n, self.size) - 1
        req = urllib.request.Request(self.url, headers={"Range": f"bytes={self.pos}-{end}"})
        with urllib.request.urlopen(req) as r:
            data = r.read()
        self.pos += len(data)
        return data
    def readinto(self, buf):
        data = self.read(len(buf))
        buf[:len(data)] = data
        return len(data)


def decrypt(src, dst, hexkey):
    key = bytes.fromhex(hexkey)
    assert len(key) == 36
    aes_key, hmac_key = key[:16], key[16:]
    fin = open(src, "rb")
    hdr = fin.read(0x48)
    assert hdr[:8] == b"encrcdsa", "not an encrcdsa image"
    blocksize = struct.unpack(">I", hdr[0x34:0x38])[0]
    datasize = struct.unpack(">Q", hdr[0x38:0x40])[0]
    dataoff = struct.unpack(">Q", hdr[0x40:0x48])[0]
    base = hmac.new(hmac_key, digestmod=hashlib.sha1)
    fin.seek(dataoff)
    with open(dst, "wb") as out:
        done = i = 0
        while done < datasize:
            chunk = fin.read(blocksize)
            if not chunk:
                break
            h = base.copy()
            h.update(struct.pack(">I", i))
            dec = Cipher(algorithms.AES(aes_key), modes.CBC(h.digest()[:16])).decryptor()
            out.write(dec.update(chunk) + dec.finalize())
            done += len(chunk)
            i += 1
            if i % 200000 == 0:
                print(f"{done >> 20} MiB", flush=True)
        out.truncate(datasize)
    fin.close()


def main():
    outdir = sys.argv[1] if len(sys.argv) > 1 else "fw"
    os.makedirs(outdir, exist_ok=True)
    out = os.path.join(outdir, "rootfs.dmg")
    if os.path.exists(out):
        print("skip", out)
        return
    z = zipfile.ZipFile(io.BufferedReader(HttpFile(IPSW), buffer_size=1 << 20))
    print("fetch", ROOTFS_MEMBER, f"({z.getinfo(ROOTFS_MEMBER).file_size >> 20} MiB)")
    with tempfile.TemporaryDirectory() as d:
        enc = os.path.join(d, "rootfs.enc.dmg")
        with z.open(ROOTFS_MEMBER) as src, open(enc, "wb") as dst:
            while True:
                buf = src.read(4 << 20)
                if not buf:
                    break
                dst.write(buf)
        decrypt(enc, out, ROOTFS_KEY)
    print("->", out)


if __name__ == "__main__":
    main()
