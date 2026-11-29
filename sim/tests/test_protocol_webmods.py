"""sim/protocol.py's 51 mods' web bundles (S8j, core/webmods/webmods.h): message layout, the bundle, the op space."""
import hashlib
import os
import sys
import unittest

sys.path.insert(0, os.path.join(os.path.dirname(__file__), ".."))
import protocol as P  # noqa: E402


class WebModsTest(unittest.TestCase):
    def body(self, m):
        self.assertEqual(m[:5], bytes([0xF0, 0x7D, 0x52, 0x54, P.STORE]))
        self.assertEqual(m[-1], 0xF7)
        self.assertTrue(all(b < 0x80 for b in m[1:-1]))
        return m[6], list(m[7:-1])

    def test_bundle(self):
        b = P.web_bundle([("index.html", b"<p>"), ("a/b.js", b"x()")])
        self.assertEqual(b[:8], b"SCWB\x01\x00\x02\x00")
        self.assertEqual(b[8], 10)
        self.assertEqual(b[9:19], b"index.html")
        self.assertEqual(b[19:23], (3).to_bytes(4, "little"))
        self.assertEqual(len(b), 8 + (1 + 10 + 4) + (1 + 6 + 4) + 6)
        self.assertTrue(b.endswith(b"<p>x()"))
        with self.assertRaises(AssertionError):
            P.web_bundle([("app.js", b"")])   # no index.html

    def test_offer_drop(self):
        d = P.web_bundle([("index.html", b"hi")])
        op, b = self.body(P.web_offer(3, 5, hashlib.sha256(d).digest(), len(d), "SCOPE"))
        self.assertEqual(op, P.WEB_OFFER)
        self.assertEqual(len(b), 52)   # as core/webmods from_host wants
        self.assertEqual(b[:2], [3, 5])
        self.assertEqual(b[39:44], P._u32_5(len(d)))
        self.assertEqual(b[44:], [ord(c) for c in "SCOPE"] + [0] * 3)
        op, b = self.body(P.web_drop(5, "SCOPE"))
        self.assertEqual((op, len(b)), (P.WEB_DROP, 9))
        op, b = self.body(P.web_upload_open(4, 5, len(d), "SCOPE", hashlib.sha256(d).digest()))
        self.assertEqual((op, b[2], b[3]), (P.BULK_OPEN, P.BULK_UP, P.BULK_KIND_WEB))

    def test_answers(self):
        r = P.decode_web_answer([P.PROTO_VER, P.WEB_READY, 3, 5] + [ord(c) for c in "SCOPE"] + [0] * 3)
        self.assertEqual(r, {"op": "ready", "seq": 3, "owner": 5, "name": "SCOPE"})
        self.assertEqual(P.decode_web_answer([P.PROTO_VER, P.WEB_SEND, 3, 5]), {"op": "send", "seq": 3, "owner": 5})
        self.assertEqual(P.decode_web_answer([P.PROTO_VER, P.WEB_REFUSED, 3, 5, P.WEB_CLASH])["code"], 12)

    def test_op_space(self):
        mine = set(P.STORE_OPS["web bundles (S8j)"])
        for name, ops in P.STORE_OPS.items():
            if name != "web bundles (S8j)":
                self.assertFalse(mine & set(ops), name)
        self.assertEqual(mine, {P.WEB_OFFER, P.WEB_DROP, P.WEB_READY, P.WEB_SEND, P.WEB_REFUSED})


if __name__ == "__main__":
    unittest.main()
