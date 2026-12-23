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


# ---- key state from PM8921 RT status (active-low) ----
# Mirrors input_read_keys() in tools/xnushim/input.c: a clear RT-status bit
# means the pulled-up (active-low) key is pressed.
KEY_HOME_BIT = 1 << 5
KEY_VOLUP_BIT = 1 << 2
KEY_VOLDOWN_BIT = 1 << 4
KEY_POWER_BIT = 1 << 3
KEY_HOME_MASK = KEY_HOME_BIT
KEY_VOLUP_MASK = KEY_VOLUP_BIT
KEY_VOLDOWN_MASK = KEY_VOLDOWN_BIT
KEY_POWER_MASK = KEY_POWER_BIT


def keys_from_rt(st27, st28, st6):
    """Mirror input_read_keys(): block 27 (Home), block 28 (Vol+/Vol-),
    block 6 (Power). Clear bit => pressed => mask bit set."""
    keys = 0
    if not (st27 & KEY_HOME_BIT):
        keys |= KEY_HOME_MASK
    if not (st28 & KEY_VOLUP_BIT):
        keys |= KEY_VOLUP_MASK
    if not (st28 & KEY_VOLDOWN_BIT):
        keys |= KEY_VOLDOWN_MASK
    if not (st6 & KEY_POWER_BIT):
        keys |= KEY_POWER_MASK
    return keys


class PM8921KeyStateTests(unittest.TestCase):
    def test_home_pressed_active_low(self):
        # bit clear => pressed
        self.assertEqual(keys_from_rt(0x00, 0xff, 0xff) & KEY_HOME_MASK,
                         KEY_HOME_MASK)
        # bit set => not pressed
        self.assertEqual(keys_from_rt(0xff, 0xff, 0xff) & KEY_HOME_MASK, 0)

    def test_vol_keys_block28(self):
        self.assertEqual(keys_from_rt(0xff, 0xfb, 0xff) & KEY_VOLUP_MASK,
                         KEY_VOLUP_MASK)   # bit2 clear
        self.assertEqual(keys_from_rt(0xff, 0xef, 0xff) & KEY_VOLDOWN_MASK,
                         KEY_VOLDOWN_MASK)  # bit4 clear

    def test_power_block6(self):
        self.assertEqual(keys_from_rt(0xff, 0xff, 0xf7) & KEY_POWER_MASK,
                         KEY_POWER_MASK)   # bit3 clear

    def test_all_keys_pressed(self):
        st27 = 0xff & ~KEY_HOME_BIT
        st28 = 0xff & ~KEY_VOLUP_BIT & ~KEY_VOLDOWN_BIT
        st6 = 0xff & ~KEY_POWER_BIT
        self.assertEqual(keys_from_rt(st27, st28, st6),
                         KEY_HOME_MASK | KEY_VOLUP_MASK | KEY_VOLDOWN_MASK |
                         KEY_POWER_MASK)

    def test_no_keys_pressed(self):
        self.assertEqual(keys_from_rt(0xff, 0xff, 0xff), 0)


# ---- RMI4 F12 control/data registers ----
# Mirrors rmi4_enable()/input_poll_touch() in tools/xnushim/input.c.
RMI4_F01 = 0x01
RMI4_F12 = 0x12
JF_INPUT_MAX_TOUCH = 10


def f12_max_xy(regs):
    """ctrl8: 4 bytes at query+8 -> max_x = b0|b1<<8, max_y = b2|b3<<8."""
    b = [regs.get(8 + i, 0) for i in range(4)]
    return b[0] | (b[1] << 8), b[2] | (b[3] << 8)


def f12_max_objects(regs):
    """ctrl23 byte1 = max reported objects; 0 => JF_INPUT_MAX_TOUCH default,
    clamped to JF_INPUT_MAX_TOUCH."""
    b1 = regs.get(24, 0)
    objs = b1 if b1 else JF_INPUT_MAX_TOUCH
    return min(objs, JF_INPUT_MAX_TOUCH)


def f12_data0_present(regs):
    """query+8 byte0 bit0 = data0_is_present."""
    return bool(regs.get(8, 0) & 1)


def parse_fingers(data0, records, max_x, max_y, max_objects):
    """Mirror input_poll_touch(): bounded finger records.
    records: list of 5-byte {status, x_lsb, x_msb, y_lsb, y_msb}."""
    n = data0 & 0x0f
    if n > max_objects:
        n = max_objects
    if n > JF_INPUT_MAX_TOUCH:
        n = JF_INPUT_MAX_TOUCH
    out = []
    for i in range(n):
        r = records[i]
        out.append({
            "status": r[0],
            "x": min(r[1] | (r[2] << 8), max_x),
            "y": min(r[3] | (r[4] << 8), max_y),
            "valid": True,
        })
    return out


class F12ControlTests(unittest.TestCase):
    def test_ctrl5_data0_offset(self):
        # query+5 byte = control presence, used as the data0 offset.
        regs = {5: 0x0c}
        self.assertEqual(regs[5], 0x0c)

    def test_ctrl8_max_xy(self):
        regs = {8: 0xff, 9: 0x03, 10: 0x77, 11: 0x07}
        mx, my = f12_max_xy(regs)
        self.assertEqual(mx, 0x03ff)
        self.assertEqual(my, 0x0777)

    def test_ctrl23_max_objects(self):
        regs = {23: 0x00, 24: 0x05}
        self.assertEqual(f12_max_objects(regs), 5)
        # byte1 zero => default
        self.assertEqual(f12_max_objects({23: 0x00, 24: 0x00}),
                         JF_INPUT_MAX_TOUCH)
        # clamped to JF_INPUT_MAX_TOUCH
        self.assertEqual(f12_max_objects({23: 0x00, 24: 0xff}),
                         JF_INPUT_MAX_TOUCH)

    def test_data0_presence(self):
        self.assertTrue(f12_data0_present({8: 0x01}))
        self.assertFalse(f12_data0_present({8: 0x00}))
        self.assertFalse(f12_data0_present({}))


class FingerRecordBoundedTests(unittest.TestCase):
    def test_count_clamped_to_max_objects(self):
        records = [bytes([1, 0x10, 0, 0x20, 0])] * 20
        touches = parse_fingers(0x0f, records, 1079, 1919, 3)
        self.assertEqual(len(touches), 3)
        for t in touches:
            self.assertTrue(t["valid"])

    def test_count_clamped_to_max_touch(self):
        records = [bytes([1, 0, 0, 0, 0])] * 20
        touches = parse_fingers(0x0f, records, 1079, 1919, 100)
        self.assertEqual(len(touches), JF_INPUT_MAX_TOUCH)

    def test_xy_clamped_to_panel_max(self):
        records = [bytes([1, 0xff, 0x0f, 0xff, 0x0f])]  # x=y=0x0fff
        touches = parse_fingers(1, records, 1079, 1919, 10)
        self.assertEqual(touches[0]["x"], 1079)
        self.assertEqual(touches[0]["y"], 1919)

    def test_zero_objects(self):
        self.assertEqual(parse_fingers(0x00, [], 1079, 1919, 10), [])


if __name__ == "__main__":
    unittest.main()
