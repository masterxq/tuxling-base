# SPDX-License-Identifier: GPL-2.0-or-later
"""QMI LOC uses both the old COMPASS identifier and the newer BeiDou one."""
import struct
import unittest
from types import SimpleNamespace
from tuxling_gnss.loc import parse_satellites


class Systems(unittest.TestCase):
    def test_constellations(self):
        def satellite(system, level):
            return struct.pack('<IIHBIBfff', 129, system, 1, 0, 0, 0, 0, 0, level)
        data = bytes([4]) + satellite(6, 28) + satellite(6, 0) + satellite(7, 33) + satellite(4, 17)
        result = parse_satellites(SimpleNamespace(tlvs={16: data}))
        self.assertEqual(result['BeiDou'], {'visible': 3, 'received': 2})
        self.assertEqual(result['QZSS'], {'visible': 1, 'received': 1})
