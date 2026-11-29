"""sim/protocol.py's 51 bulk transfer (S8n, core/bulk/bulk.h): message layout and the op space."""
import os
import sys
import unittest

sys.path.insert(0, os.path.join(os.path.dirname(__file__), ".."))
import protocol as P  # noqa: E402


class BulkTest(unittest.TestCase):
    def body(self, m):
        self.assertEqual(m[:5], bytes([0xF0, 0x7D, 0x52, 0x54, P.STORE]))
        self.assertEqual(m[-1], 0xF7)
        self.assertTrue(all(b < 0x80 for b in m[1:-1]))
        return m[6], list(m[7:-1])

    def test_open(self):
        op, b = self.body(P.bulk_open(1, 4, P.BULK_UP, P.BULK_KIND_BOX_PROJECT, 5000, "PROJ"))
        self.assertEqual(op, P.BULK_OPEN)
        self.assertEqual(len(b), 17)
        self.assertEqual(b[:4], [1, 4, 0, 0])
        self.assertEqual(b[4:9], [0, 0, 0, 5000 >> 7, 5000 & 0x7F])
        self.assertEqual(b[9:17], [ord(c) for c in "PROJ"] + [0] * 4)
        _, b = self.body(P.bulk_open(1, 4, P.BULK_UP, 0, 5000, "PROJ", bytes(range(200, 232))))
        self.assertEqual(len(b), 17 + 37)

    def test_chunk_commit_close(self):
        op, b = self.body(P.bulk_chunk(2, 4, 224, bytes(range(112))))
        self.assertEqual((op, len(b)), (P.BULK_CHUNK, 7 + 128))
        _, b = self.body(P.bulk_chunk(2, 4, 224))   # a pull
        self.assertEqual(len(b), 7)
        self.assertEqual(self.body(P.bulk_commit(3, 4)), (P.BULK_COMMIT, [3, 4]))
        self.assertEqual(self.body(P.bulk_close(3, 4)), (P.BULK_CLOSE, [3, 4]))

    def test_op_space(self):
        mine = set(P.STORE_OPS["bulk"])
        for name, ops in P.STORE_OPS.items():
            if name != "bulk":
                self.assertFalse(mine & set(ops), name)
        self.assertEqual(mine, {P.BULK_OPEN, P.BULK_CHUNK, P.BULK_COMMIT, P.BULK_CLOSE,
                                P.BULK_WANT, P.BULK_DATA, P.BULK_DONE, P.BULK_REFUSED})


class BundleTest(unittest.TestCase):
    def test_ops(self):
        m = P.bundle_export(2, 3, "LIVE SET")
        self.assertEqual(list(m[6:-1]), [P.BUNDLE_EXPORT, 2, 3, 8] + [ord(c) for c in "LIVE SET"])
        m = P.bundle_import(4, 3, "LIVE SET.sidecar.zip")
        self.assertEqual(m[6], P.BUNDLE_IMPORT)
        self.assertEqual(list(P.bundle_cancel(5, 3)[6:-1]), [P.BUNDLE_CANCEL, 5, 3])
        with self.assertRaises(AssertionError):
            P.bundle_export(1, 1, "A" * 17)

    def test_done(self):
        body = [P.PROTO_VER, P.BUNDLE_DONE, 8, 3, 0, 0, 0, 0, 1, 2, 0, 0, 0, 39, 8, 8] + [ord(c) for c in "LIVE SET"]
        d = P.decode_bundle_done(bytes(body))
        self.assertEqual((d["seq"], d["code"], d["project"], d["size"], d["text"]), (8, 0, 0x82, 5000, "LIVE SET"))

    def test_op_space(self):
        mine = set(P.STORE_OPS["bundles"])
        for name, ops in P.STORE_OPS.items():
            if name != "bundles":
                self.assertFalse(mine & set(ops), name)


if __name__ == "__main__":
    unittest.main()
