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


class Profiles(unittest.TestCase):
    def test_device_and_admin(self):
        import tempfile
        from pathlib import Path
        from tuxling_gnss import config
        with tempfile.TemporaryDirectory() as d:
            root = Path(d)
            node = root / "compatible"
            (root / "profile.conf").write_text("[receiver]\nlinger = 9\n")
            (root / "oneplus,enchilada.conf").write_text("[receiver]\nowner = direct\n")
            (root / "qcom,sdm845.conf").write_text("[receiver]\nowner = modemmanager\n")
            self.assertEqual(config.load(list(config.profiles(root, node))[:-1]).owner, "auto")
            node.write_bytes(b"../bad\0oneplus,enchilada\0qcom,sdm845\0")
            paths = list(config.profiles(root, node))
            self.assertEqual(config.load(paths[:-1]).owner, "direct")
            self.assertEqual(config.load(paths[:-1]).linger, 9)
            paths[-1] = root / "admin.conf"
            paths[-1].write_text("[receiver]\nowner = auto\n")
            self.assertEqual(config.load(paths).owner, "auto")
