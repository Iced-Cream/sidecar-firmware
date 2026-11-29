"""sim/protocol.py's shipped-code ops (core/code/code.h): OFFER / DROP, the upload as BULK kind 1, the answers, and
34 / 35 retired but kept out of every other service's ops."""
import hashlib
import os
import sys
import unittest

sys.path.insert(0, os.path.join(os.path.dirname(__file__), ".."))
import protocol as P  # noqa: E402


class CodeTest(unittest.TestCase):
    def body(self, m):
        self.assertEqual(list(m[:6]), [0xF0, 0x7D, 0x52, 0x54, P.STORE, P.PROTO_VER])
        self.assertEqual(m[-1], 0xF7)
        return m[6], list(m[7:-1])

    def test_offer_drop(self):
        h = hashlib.sha256(b"blob").digest()
        op, b = self.body(P.code_offer(3, 9, h, 70000, "TGAIN"))
        self.assertEqual((op, len(b)), (P.CODE_OFFER, 2 + 37 + 5 + 8))
        self.assertEqual(b[:2], [3, 9])
        self.assertEqual(b[39:44], [0, 0, 4, 34, 112])   # 70000 as 5 bytes
        self.assertEqual(b[44:], [ord(c) for c in "TGAIN"] + [0, 0, 0])
        op, b = self.body(P.code_drop(9, "TGAIN"))
        self.assertEqual((op, b), (P.CODE_DROP, [9] + [ord(c) for c in "TGAIN"] + [0, 0, 0]))

    def test_upload_is_bulk_kind_1_with_hash(self):
        h = hashlib.sha256(b"blob").digest()
        op, b = self.body(P.code_upload_open(4, 9, 70000, "TGAIN", h))
        self.assertEqual((op, len(b)), (P.BULK_OPEN, 17 + 37))
        self.assertEqual(b[2:4], [P.BULK_UP, P.BULK_KIND_CODE])
        self.assertEqual(P.BULK_KIND_CODE, 1)

    def test_answers(self):
        self.assertEqual(P.decode_code_answer(bytes([1, P.CODE_SEND, 3, 9, 0, 0, 0, 0, 0])),
                         {"op": "send", "seq": 3, "owner": 9, "offset": 0})
        d = P.decode_code_answer(bytes([1, P.CODE_LOADED, 3, 9] + [ord(c) for c in "TGAIN"] + [0, 0, 0]))
        self.assertEqual((d["op"], d["name"]), ("loaded", "TGAIN"))
        self.assertEqual(P.decode_code_answer(bytes([1, P.CODE_REFUSED, 3, 9, 12]))["code"], P.CODE_CLASH)
        self.assertIsNone(P.decode_code_answer(bytes([1, 0x34, 3, 9, 0])))

    def test_op_space(self):
        mine = set(P.STORE_OPS["code"])
        self.assertTrue(set(P.CODE_RETIRED) <= mine)   # retired, still reserved
        for name, ops in P.STORE_OPS.items():
            if name != "code":
                self.assertFalse(mine & set(ops), name)


if __name__ == "__main__":
    unittest.main()
