"""The screen stack and Pi status block (sim/protocol.py, 51 ops 18-1C / 58-5C, hello caps bit 4; S8h): round trips,
the status reply's TLV and its parts, and no clash with the other 51 ops or caps bits.

    python3 -m unittest sim/tests/test_protocol_scr.py
"""
import os
import sys
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, ".."))
import protocol as P  # noqa: E402


def dec(m):
    cmd, payload = P.parse(m)
    assert cmd == P.STORE
    return P.decode_scr(payload)


class ScreenStack(unittest.TestCase):
    def test_box_ops(self):
        self.assertEqual(P.scr_list(5), bytes([0xF0, 0x7D, 0x52, 0x54, 0x51, 1, 0x18, 5, 0xF7]))
        self.assertEqual(dec(P.scr_list(5)), dict(op="list", seq=5))
        self.assertEqual(dec(P.scr_top(3)), dict(op="top", client=3, flags=0))
        self.assertEqual(dec(P.scr_top()), dict(op="top", client=0x7F, flags=0))
        self.assertEqual(dec(P.scr_closed(15)), dict(op="closed", client=15, flags=0))
        # the Pi display flag (S8k): an optional third byte; left out = 0 = this box's screen
        self.assertEqual(len(P.scr_top(3)), 9)
        self.assertEqual(dec(P.scr_top(3, P.SCR_ON_PI_DISPLAY)), dict(op="top", client=3, flags=1))
        self.assertEqual(dec(P.scr_closed(3, P.SCR_ON_PI_DISPLAY))["flags"], 1)
        self.assertEqual(dec(P.scr_keys(P.SCR_KEYS_RYTM)), dict(op="keys", box_type=1, version=1))
        self.assertEqual(dec(P.status_ask(9, P.STATUS_PI)), dict(op="status_ask", seq=9, groups=4))
        self.assertIsNone(P.decode_scr(bytes([1, P.SCRTOP, 16])))     # no client 16
        self.assertIsNone(P.decode_scr(bytes([1, P.SCRCLOSED, 0x7F])))   # 7F is "none", never a client to close

    def test_pi_ops(self):
        m = P.scr_clients([(0, "menu"), (7, "scopes")], seq=4)
        self.assertEqual(len(m), 8 + 2 + 2 * 9)
        self.assertEqual(dec(m), dict(op="clients", seq=4, clients=[(0, "MENU"), (7, "SCOPES")]))
        self.assertEqual(dec(P.scr_clients([]))["seq"], P.SCR_UNSOLICITED)
        self.assertEqual(dec(P.scr_want(2, True)), dict(op="want", client=2, open=1))
        self.assertEqual(dec(P.scr_want(2, False))["open"], 0)
        self.assertIsNone(P.decode_scr(bytes([1, P.SCRCLIENTS, 0, 1, 3])))   # a short entry

    def test_status(self):
        vals = dict(slot=1, link=0, box_type=1, uid="0A1B2C3D", project="~T STACK", project_id=0xDEADBEEF,
                    clock=[1, 1200 >> 7, 1200 & 0x7F, 3], records=300, lock_sets=2, route_points=0, wifi=2,
                    address="192.168.4.1", uptime_s=86400 * 3, temp_c=55, power=4, card_free_mb=29000,
                    other_type=2, other_link=1, other_project="KIT A")
        tlv = P.status_tlv(vals)
        self.assertTrue(all(b < 0x80 for b in tlv))
        self.assertEqual(P.decode_status_tlv(tlv), vals)
        vals.update(other_uid="00112233445566778899AABB", code_blobs=4, proc_slots=3, paired=2)
        tlv = tlv + P.status_tlv(dict(other_uid="00112233445566778899AABB", code_blobs=4, proc_slots=3, paired=2))
        self.assertGreater(len(tlv), P.SCR_STATUS_PART)
        parts = P.status_parts(7, tlv)
        self.assertEqual(len(parts), 2)
        got = []
        for k, m in enumerate(parts):
            d = dec(m)
            self.assertEqual((d["op"], d["seq"], d["part"], d["nparts"]), ("status", 7, k, len(parts)))
            self.assertLessEqual(len(d["tlv"]), P.SCR_STATUS_PART)
            P.decode_status_tlv(d["tlv"])   # each part stands alone (no entry split)
            got += d["tlv"]
        self.assertEqual(got, tlv)
        self.assertEqual(P.decode_status_tlv(got), vals)
        # an unknown tag is skipped by a reader that does not know it
        self.assertEqual(P.decode_status_tlv([0x7E, 2, 1, 2] + P.status_tlv(dict(slot=0))), {0x7E: [1, 2], "slot": 0})
        self.assertEqual(len(P.status_parts(1, [])), 1)   # nothing to say: one empty part

    def test_block_clear(self):
        box, pi = set(P.SCR_BOX_OPS), set(P.SCR_PI_OPS)
        self.assertEqual(box, {0x18, 0x19, 0x1A, 0x1B, 0x1C})
        self.assertEqual(pi, {0x58, 0x59, 0x5A, 0x5B, 0x5C})
        taken = set(range(0x00, 0x05)) | set(range(0x10, 0x16)) | set(range(0x20, 0x25)) | set(range(0x30, 0x3E)) \
            | set(range(0x40, 0x44)) | {0x60, 0x61} | set(range(0x70, 0x78)) | {0x7F}
        self.assertFalse((box | pi) & taken)
        self.assertEqual(P.CAPS_SCREEN_STACK, 0x10)
        self.assertFalse(P.CAPS_SCREEN_STACK & 0x0F)   # bits 0-3: 36, 16 label tables, slot prints, the arpeggiator

class KeyTables(unittest.TestCase):
    """1B's tables (S8 gap 1): the A4's 89 keys, the codes it shares with the Rytm, the ones that mean other keys."""

    def test_a4_table(self):
        a, r = P.A4_KEYS, P.RUI_KEYS
        self.assertEqual(len(a), 89)
        self.assertEqual(len(set(a.values())), 89)
        for k in ("LEFT", "RIGHT", "UP", "DOWN", "YES", "NO", "FUNC", "PAGE", "RECORD", "PLAY", "STOP", "GLOBAL", "QPER",
                  "FILL", "CHAIN", "TEMPO", "T1", "T16", "BANK_A", "BANK_H", "PUSH_A", "PUSH_H"):
            self.assertEqual(a[k], r[k], k)
        self.assertEqual(r["PUSH_LEVEL"], 0x70 + 8)
        self.assertEqual(a["PUSH_LEVEL"], 0x70 + 10)
        self.assertNotIn(0x86, a.values())   # the Rytm's TRK: an empty slot on the A4
        self.assertEqual({v for v in a.values() if 0x10 <= v <= 0x1C}, set(range(0x10, 0x1D)))   # its keyboard
        self.assertEqual(P.SCRKEYS_TABLES[1][2], 9)
        self.assertEqual(P.SCRKEYS_TABLES[2][2], 11)
        self.assertEqual(dec(P.scr_keys(2, 1)), dict(op="keys", box_type=2, version=1))


if __name__ == "__main__":
    unittest.main()
