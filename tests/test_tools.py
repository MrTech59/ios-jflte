import hashlib
import os
import struct
import sys
import tempfile
import unittest

sys.path.insert(0, os.path.join(os.path.dirname(__file__), "..", "tools"))
import fetch_rootfs
import fw
import mkboot
import mkxnu
import vfdecrypt


class ToolTests(unittest.TestCase):
    def test_fw_lzss_selftest(self):
        fw.selftest()

    def test_mkxnu_selftest(self):
        mkxnu.selftest()

    def test_vfdecrypt_roundtrip(self):
        # Build one encrcdsa block with known key and decrypt it back.
        from cryptography.hazmat.primitives.ciphers import Cipher, algorithms, modes
        key = bytes(range(36))
        aes, hmac_key = key[:16], key[16:]
        iv = __import__("hmac").new(hmac_key, (0).to_bytes(4, "big"),
                                    hashlib.sha1).digest()[:16]
        plain = b"A" * 512
        enc = Cipher(algorithms.AES(aes), modes.CBC(iv)).encryptor()
        cipher = enc.update(plain) + enc.finalize()
        hdr = bytearray(0x48)
        hdr[:8] = b"encrcdsa"
        struct.pack_into(">I", hdr, 0x34, 512)
        struct.pack_into(">Q", hdr, 0x38, len(plain))
        struct.pack_into(">Q", hdr, 0x40, len(hdr))
        with tempfile.TemporaryDirectory() as d:
            src, dst = os.path.join(d, "in.dmg"), os.path.join(d, "out.dmg")
            open(src, "wb").write(bytes(hdr) + cipher)
            vfdecrypt.decrypt(src, dst, key.hex())
            self.assertEqual(open(dst, "rb").read(), plain)

    def test_fetch_rootfs_probe_stream(self):
        import io
        import zlib
        from cryptography.hazmat.primitives.ciphers import Cipher, algorithms, modes
        key = bytes(range(36))
        aes, hmac_key = key[:16], key[16:]
        plain = b"ER" + b"\0" * 510
        compressed = zlib.compress(plain)
        compressed += b"\0" * ((-len(compressed)) % 512)
        cipher = bytearray()
        for i in range(0, len(compressed), 512):
            iv = __import__("hmac").new(hmac_key, (i // 512).to_bytes(4, "big"),
                                        hashlib.sha1).digest()[:16]
            enc = Cipher(algorithms.AES(aes), modes.CBC(iv)).encryptor()
            cipher += enc.update(compressed[i:i + 512]) + enc.finalize()
        hdr = bytearray(0x48)
        hdr[:8] = b"encrcdsa"
        struct.pack_into(">I", hdr, 0x34, 512)
        struct.pack_into(">Q", hdr, 0x38, len(cipher))
        struct.pack_into(">Q", hdr, 0x40, len(hdr))
        self.assertEqual(fetch_rootfs.probe_stream(io.BytesIO(bytes(hdr) + cipher), key.hex()),
                         plain)

    def test_mkboot_repacks_kernel(self):
        page = 2048
        stock_kernel = b"\x11" * 4096
        ramdisk = b"\x22" * 100
        dt = b"QCDT" + b"\0" * 60
        hdr = bytearray(page)
        hdr[:8] = b"ANDROID!"
        struct.pack_into("<10I", hdr, 8, len(stock_kernel), 0x80208000, len(ramdisk),
                         0x82000000, 0, 0x81000000, 0x82200000, page, len(dt), 0)
        def pad(n):
            return (-n) % page
        stock = bytes(hdr) + stock_kernel + b"\0" * pad(len(stock_kernel)) \
            + ramdisk + b"\0" * pad(len(ramdisk)) \
            + dt + b"\0" * pad(len(dt)) + b"SEANDROIDENFORCE"
        loader = b"\x33" * 100
        with tempfile.TemporaryDirectory() as d:
            sp, lp, op = (os.path.join(d, n) for n in ("stock.img", "loader.bin", "out.img"))
            open(sp, "wb").write(stock)
            open(lp, "wb").write(loader)
            old = sys.argv
            sys.argv = ["mkboot.py", sp, lp, op]
            try:
                mkboot.main()
            finally:
                sys.argv = old
            out = open(op, "rb").read()
        self.assertEqual(out[:8], b"ANDROID!")
        ksz, kaddr, rsz = struct.unpack_from("<3I", out, 8)
        self.assertEqual((ksz, kaddr, rsz), (len(loader), 0x80208000, len(ramdisk)))
        self.assertTrue(out.endswith(b"SEANDROIDENFORCE"))
        self.assertEqual(out[page:page + len(loader)], loader)
        # Header id is SHA1(kernel||len, ramdisk||len, second||len, dt||len)
        sha = hashlib.sha1()
        for blob in (loader, ramdisk, b"", dt):
            sha.update(blob)
            sha.update(struct.pack("<I", len(blob)))
        self.assertEqual(out[0x240:0x254], sha.digest())


if __name__ == "__main__":
    unittest.main()
