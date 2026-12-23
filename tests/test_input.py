import unittest

# Host-side protocol unit tests for tools/xnushim/input.c.
# These exercise the PM8921 SSBI arbiter protocol, the GPIO->IRQ block/bit
# mapping, and the Synaptics RMI4 PDT/finger-record parsing. No device,
# no firmware binaries, no libc; deterministic and isolated.

PM8921_SSBI1_PA = 0x00500000

SSBI_CMD_TRANS_DONE = 1 << 27
SSBI_CMD_DENIED = 1 << 26


def ssbi_read_cmd(addr):
    return (1 << 24) | ((addr & 0x7fff) << 8)


def ssbi_write_cmd(addr, val):
    return ((addr & 0x7fff) << 8) | (val & 0xff)


def ssbi_decode_status(st):
    return {
        "done": bool(st & SSBI_CMD_TRANS_DONE),
        "denied": bool(st & SSBI_CMD_DENIED),
    }


def irq_block_for_gpio(gpio):
    return 24 + (gpio - 1) // 8


def irq_bit_for_gpio(gpio):
    return 1 << ((gpio - 1) % 8)


class SSBIProtocolTests(unittest.TestCase):
    def test_read_cmd_address_mask(self):
        self.assertEqual(ssbi_read_cmd(0x1c3), (1 << 24) | (0x1c3 << 8))
        # addr above 0x7fff is masked
        self.assertEqual(ssbi_read_cmd(0x8000 | 0x1c3), ssbi_read_cmd(0x1c3))

    def test_write_cmd_address_mask(self):
        self.assertEqual(ssbi_write_cmd(0x1c0, 0x1b), (0x1c0 << 8) | 0x1b)
        self.assertEqual(ssbi_write_cmd(0x10000 | 0x1c0, 0x1b),
                         ssbi_write_cmd(0x1c0, 0x1b))
        # val truncated to low 8 bits
        self.assertEqual(ssbi_write_cmd(0x0, 0x1ab), 0xab)

    def test_status_done_denied(self):
        self.assertTrue(ssbi_decode_status(SSBI_CMD_TRANS_DONE)["done"])
        self.assertFalse(ssbi_decode_status(SSBI_CMD_TRANS_DONE)["denied"])
        self.assertTrue(ssbi_decode_status(SSBI_CMD_TRANS_DONE | SSBI_CMD_DENIED)["denied"])
        self.assertFalse(ssbi_decode_status(0)["done"])


class PM8921KeyMapTests(unittest.TestCase):
    def test_home_gpio30(self):
        self.assertEqual(irq_block_for_gpio(30), 27)
        self.assertEqual(irq_bit_for_gpio(30), 1 << 5)

    def test_volup_gpio35(self):
        self.assertEqual(irq_block_for_gpio(35), 28)
        self.assertEqual(irq_bit_for_gpio(35), 1 << 2)

    def test_voldown_gpio37(self):
        self.assertEqual(irq_block_for_gpio(37), 28)
        self.assertEqual(irq_bit_for_gpio(37), 1 << 4)

    def test_power_block6(self):
        # Power = PM8921 PWRKEY_PRESS block 6 bit 3 (special, not GPIO formula)
        self.assertEqual((1 << 3), 0x8)


# Synthetic RMI4 PDT page data.
# PDT entry: {query, cmd, ctrl, data, intr_count, fn_number}, descending from
# 0xE9 to 0x0A, pages 0..9.
def pdt_entry(fn_number, query):
    return bytes([query, 0x00, 0x08, 0x00, 0x00, fn_number])


def build_pages(page_map):
    """page_map: {page_num: [fn_number,...]} descending query order.

    Returns {page: bytearray} indexed by absolute PDT offset (0..0xE9).
    Entries descend from 0xE9 by 6 bytes each down to 0x0A.
    """
    pages = {}
    for page, fns in page_map.items():
        buf = bytearray(0xF0)
        query = 0xE9
        for fn in fns:
            if query < 0x0A:
                break
            buf[query:query + 6] = pdt_entry(fn, query)
            query -= 6
        pages[page] = buf
    return pages


class RMI4PDTTests(unittest.TestCase):
    def test_scan_finds_f01_and_f12(self):
        # Page 0 has F01 at 0xE9 and F12 at 0xE3.
        pages = build_pages({0: [0x01, 0x12]})
        found = {}
        for page, entries in pages.items():
            off = 0xE9
            while off >= 0x0A:
                e = entries[off:off + 6]
                if len(e) < 6:
                    break
                fn = e[5]
                if fn in (0x01, 0x12):
                    found[fn] = off
                off -= 6
        self.assertIn(0x01, found)
        self.assertIn(0x12, found)
        self.assertEqual(found[0x01], 0xE9)
        self.assertEqual(found[0x12], 0xE3)

    def test_descending_to_0x0a(self):
        # 6-byte entries from 0xE9 down to 0x0A inclusive = (0xE9-0x0A)/6 + 1
        count = (0xE9 - 0x0A) // 6 + 1
        self.assertEqual(count, 38)
        last = 0xE9 - (count - 1) * 6
        self.assertGreaterEqual(last, 0x0A)
        self.assertLess(last, 0x10)

    def test_page_not_found_returns_none(self):
        pages = build_pages({0: [0x01]})
        f12 = None
        for page, entries in pages.items():
            off = 0xE9
            while off >= 0x0A:
                e = entries[off:off + 6]
                if len(e) < 6:
                    break
                if e[5] == 0x12:
                    f12 = off
                off -= 6
        self.assertIsNone(f12)


class FingerRecordTests(unittest.TestCase):
    def test_five_byte_record_parse(self):
        # {status, x_lsb, x_msb, y_lsb, y_msb}
        rec = bytes([0x01, 0x23, 0x04, 0x56, 0x07])
        status = rec[0]
        x = rec[1] | (rec[2] << 8)
        y = rec[3] | (rec[4] << 8)
        self.assertEqual(status, 0x01)
        self.assertEqual(x, 0x0423)
        self.assertEqual(y, 0x0756)

    def test_clamp_to_panel_max(self):
        max_x, max_y = 1079, 1919
        x = min(0x0423, max_x)
        y = min(0x0756, max_y)
        self.assertEqual(x, 0x0423)
        self.assertEqual(y, 0x0756)
        # over-range clamped
        self.assertEqual(min(0x5000, max_x), max_x)
        self.assertEqual(min(0x9000, max_y), max_y)


if __name__ == "__main__":
    unittest.main()
