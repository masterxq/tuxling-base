#!/usr/bin/python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""camera-calibration with made-up contents of the EEPROMs: what is written, skipped, refused and removed"""

import importlib.machinery
import importlib.util
import os
import stat
import struct
import subprocess
import sys
import tempfile
import unittest

sys.dont_write_bytecode = True
PROGRAM = os.path.join(os.path.dirname(os.path.abspath(__file__)), "../files/usr/lib/tuxling/camera-calibration")
loader = importlib.machinery.SourceFileLoader("camera_calibration", PROGRAM)
cal = importlib.util.module_from_spec(importlib.util.spec_from_loader("camera_calibration", loader))
loader.exec_module(cal)


def seal(sensor, data):
    for start, end, flag in cal.SECTIONS[sensor].values():
        data[flag], data[flag + 1] = 1, sum(data[start:end]) % 255
    return data


def module(sensor, red=300, number=1):
    """An EEPROM with simple values"""
    data = bytearray(b"\xff" * cal.SIZE)
    supplier, *ids = next(iter(cal.KINDS[sensor]))
    struct.pack_into("<HI3H", data, 0x00, supplier, 0, *ids)
    struct.pack_into("<4H", data, 0x0C, red, 510, 500, 250)
    struct.pack_into("<2H", data, 0x24, 800, 200)
    struct.pack_into("<I", data, 0xE0, number)
    for i in range(cal.POINTS):
        value = 512 + i
        point = 0x200 + i // 51 * 256 + i % 51 * 5
        data[point : point + 5] = bytes([(value + c) & 255 for c in range(4)] +
                                        [sum((value + c) >> 8 << (6 - 2 * c) for c in range(4))])
    if sensor == "imx519":
        struct.pack_into("<48H", data, 0x800, *[1024 * 30 + 512 * i for i in range(48)])
    if sensor == "imx376":
        struct.pack_into("<3H", data, 0x700, 4, 17, 13)
        struct.pack_into("<221H", data, 0x706, *range(1000, 1221))
        struct.pack_into("<221H", data, 0x8C0, *range(2000, 2221))
        struct.pack_into("<3H48H", data, 0xB06, 1, 8, 6, *[16 * 50 + i for i in range(48)])
    return seal(sensor, data)


def unknown(sensor, **kw):
    data = module(sensor, **kw)
    struct.pack_into("<H", data, 0x00, 0x55)
    return seal(sensor, data)


class CameraCalibration(unittest.TestCase):
    def setUp(self):
        self.folder = tempfile.TemporaryDirectory()
        self.addCleanup(self.folder.cleanup)
        self.out = os.path.join(self.folder.name, "out")

    def path(self, sensor):
        return os.path.join(self.out, sensor + "-unit.yaml")

    def run_export(self, sensor, data, phone="a", program=PROGRAM):
        source = os.path.join(self.folder.name, sensor + ".bin")
        with open(source, "wb") as f:
            f.write(data)
        r = subprocess.run([program, "--dump", "%s=%s" % (sensor, source), "--output", self.out], text=True,
                           env={"PHONE": phone}, stderr=subprocess.PIPE)
        self.assertNotIn("Traceback", r.stderr)
        leftovers = [x for x in os.listdir(self.out) if x.startswith(".")] if os.path.isdir(self.out) else []
        self.assertEqual(leftovers, [])
        return r.returncode, r.stderr

    def content(self, sensor):
        with open(self.path(sensor)) as f:
            return f.read()

    def assert_written(self, sensor, data, **kw):
        code, message = self.run_export(sensor, data, **kw)
        self.assertEqual((code, "exported" in message), (0, True), message)

    def assert_skipped(self, sensor, data, **kw):
        self.assertEqual(self.run_export(sensor, data, **kw), (0, ""))

    def assert_refused(self, sensor, data, reason, **kw):
        code, message = self.run_export(sensor, data, **kw)
        self.assertEqual(code, 1)
        self.assertIn(reason, message)

    def test_values(self):
        for sensor in cal.SECTIONS:
            self.assert_written(sensor, module(sensor))
            text = self.content(sensor)
            self.assertTrue(text.startswith("# camera-calibration: export %d, phone " % cal.EXPORT))
            self.assertTrue(text.endswith("...\n"))
            self.assertIn("module: [0.6, 0.5]\n", text)
            for c in range(4):
                self.assertIn("[%d, %d, " % (512 + c, 513 + c), text)
                self.assertIn(", %d]" % (732 + c), text)
            self.assertEqual("lens: [200, 800]" in text, sensor != "imx371")
            self.assertEqual("phaseGains" in text, sensor == "imx376")
            self.assertEqual(stat.S_IMODE(os.stat(self.path(sensor)).st_mode), 0o644)
        self.assertIn("phaseMap: [30, 30.5, 31,", self.content("imx519"))
        self.assertIn("phaseMap: [50, 50.0625,", self.content("imx376"))
        self.assertIn("left: [2000, 2001,", self.content("imx376"))
        self.assertIn("right: [1000, 1001,", self.content("imx376"))

    def test_done_already(self):
        data = module("imx519")
        self.assert_written("imx519", data)
        self.assert_skipped("imx519", data)
        # Only the first bytes are read then
        self.assert_skipped("imx519", data[: cal.HEAD])

    def test_other_module(self):
        self.assert_written("imx371", module("imx371"))
        self.assert_written("imx371", module("imx371", red=310))
        self.assertIn("module: [0.62, 0.5]", self.content("imx371"))
        # The same measurements, but another one
        self.assert_written("imx371", module("imx371", red=310, number=2))
        self.assert_skipped("imx371", module("imx371", red=310, number=2))

    def test_new_export(self):
        data = module("imx376")
        self.assert_written("imx376", data)
        newer = os.path.join(self.folder.name, "newer")
        with open(PROGRAM) as f, open(newer, "w") as g:
            g.write(f.read().replace("\nEXPORT = %d\n" % cal.EXPORT, "\nEXPORT = %d\n" % (cal.EXPORT + 1)))
        os.chmod(newer, 0o755)
        self.assert_refused("imx376", data[:4096], "the old file stays", program=newer)
        self.assert_written("imx376", data, program=newer)
        self.assert_skipped("imx376", data, program=newer)
        self.assertIn("export %d," % (cal.EXPORT + 1), self.content("imx376"))

    def test_file_without_marks(self):
        os.mkdir(self.out)
        for old in ("", "%YAML 1.1\n---\n"):
            with open(self.path("imx519"), "w") as f:
                f.write(old)
            self.assert_refused("imx519", unknown("imx519"), "the old file stays")
            self.assertEqual(self.content("imx519"), old)
            self.assert_written("imx519", module("imx519"))

    def test_other_phone(self):
        for data, reason in ((b"", "bytes"), (unknown("imx519"), "unknown kind")):
            self.assert_written("imx519", module("imx519"))
            self.assert_refused("imx519", data, reason, phone="b")
            self.assertFalse(os.path.exists(self.path("imx519")))
        self.assert_written("imx519", module("imx519"))
        self.assert_written("imx519", module("imx519"), phone="b")
        self.assert_skipped("imx519", module("imx519"), phone="b")

    def test_unknown_module(self):
        self.assert_written("imx519", module("imx519"))
        self.assert_refused("imx519", unknown("imx519"), "supplier 0x55 with the ids 0x52 0x27 0x47")
        self.assertFalse(os.path.exists(self.path("imx519")))

    def test_unusable(self):
        for sensor in cal.SECTIONS:
            self.assert_written(sensor, module(sensor))
            before = self.content(sensor)
            other = module(sensor, red=320)

            self.assert_refused(sensor, b"\xff" * cal.SIZE, "empty")
            self.assert_refused(sensor, bytes(cal.SIZE), "empty")
            self.assert_refused(sensor, b"", "0 instead of")
            self.assert_refused(sensor, other[:4096], "4096 instead of 8192 bytes")
            for name, (start, end, flag) in cal.SECTIONS[sensor].items():
                broken = bytearray(other)
                broken[end - 3] ^= 0x10
                self.assert_refused(sensor, broken, "wrong checksum of the %s data" % name)
                broken = bytearray(other)
                broken[flag] = 0xFF
                self.assert_refused(sensor, broken, "no valid %s data" % name)
            strange = bytearray(other)
            struct.pack_into("<H", strange, 0x10, 0)
            self.assert_refused(sensor, seal(sensor, strange), "implausible white balance")

            # The old file is still there, and the next start tries again
            self.assertEqual(self.content(sensor), before)
            self.assert_written(sensor, other)

    def test_lens(self):
        data = module("imx519")
        struct.pack_into("<2H", data, 0x24, 200, 800)
        self.assert_refused("imx519", seal("imx519", data), "implausible positions of the lens")
        self.assertFalse(os.path.exists(self.path("imx519")))

    def test_phase_layout(self):
        data = module("imx376")
        struct.pack_into("<H", data, 0x702, 16)
        self.assert_refused("imx376", seal("imx376", data), "unknown layout")

    @unittest.skipIf(os.geteuid() == 0, "root may write everywhere")
    def test_no_place(self):
        self.assert_written("imx519", module("imx519"))
        before = self.content("imx519")
        os.chmod(self.out, 0o555)
        self.addCleanup(os.chmod, self.out, 0o755)
        self.assert_refused("imx519", module("imx519", red=310), "the old file stays")
        self.assertEqual(self.content("imx519"), before)


if __name__ == "__main__":
    unittest.main()
