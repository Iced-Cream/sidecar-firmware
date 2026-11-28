"""The audio route and processor-slot constants (sim/protocol.py, core/route/route.h, core/proc/proc.h), per box (S8d).

    python3 -m unittest sim/tests/test_protocol_route.py
"""
import os
import re
import sys
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, ".."))
import protocol as P  # noqa: E402

ROOT = os.path.join(HERE, "..", "..")


def constant(path, name):
    with open(os.path.join(ROOT, path), encoding="utf-8") as f:
        m = re.search(r"constexpr int %s = (\d+);" % name, f.read())
    return int(m.group(1))


class Route(unittest.TestCase):
    def test_matches_core(self):
        self.assertEqual(P.ROUTE_POINTS, constant("core/route/route.h", "kPoints"))
        self.assertEqual(P.ROUTE_TARGET, constant("core/route/route.h", "kTarget"))
        self.assertEqual(P.PROC_SLOTS, constant("core/proc/proc.h", "kSlots"))

    def test_slot_channels(self):
        self.assertEqual(P.route_slot_chan(0, 0), 12)
        self.assertEqual(P.route_slot_chan(P.PROC_SLOTS - 1, 1), 19)
        self.assertTrue(all(c < 0x80 for c in (P.route_slot_chan(s, k) for s in range(P.PROC_SLOTS) for k in (0, 1))))

    def test_ops(self):
        ops = (P.ROUTE, P.MOVE, P.UNROUTE, P.ROUTE_GAIN, P.PLACE, P.FREE, P.DSP_INFO)
        answers = (P.ROUTED, P.ROUTE_REFUSED, P.PLACED, P.DSP_REFUSED, P.DSP_TEXT)
        self.assertEqual(len(set(ops + answers)), len(ops + answers))


if __name__ == "__main__":
    unittest.main()
