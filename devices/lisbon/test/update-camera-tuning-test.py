#!/usr/bin/python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""update-camera-tuning, update-speech-tuning: files from the logical partitions, and what is taken from the results of the script"""

import contextlib
import importlib.machinery
import importlib.util
import io
import json
import os
import shutil
import stat
import struct
import subprocess
import sys
import tempfile
import unittest
import unittest.mock
import zlib

sys.dont_write_bytecode = True
PROGRAM = os.path.join(os.path.dirname(os.path.abspath(__file__)), "../files/usr/sbin/update-camera-tuning")
loader = importlib.machinery.SourceFileLoader("update_camera_tuning", PROGRAM)
uct = importlib.util.module_from_spec(importlib.util.spec_from_loader("update_camera_tuning", loader))
loader.exec_module(uct)

GOOD = "%YAML 1.1\n---\nversion: 1\nalgorithms:\n  - Agc:\n      a: 1\n  - Awb:\n      b: 1\n...\n"
REFERENCE = json.dumps(dict(format=2, sensors={x: dict(light_gains=[[2856, [1, 2]]]) for x in uct.SENSORS}))


class Case(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.at = lambda *x: os.path.join(folder.name, *x)

    def write(self, name, content):
        os.makedirs(os.path.dirname(self.at(name)), exist_ok=True)
        with open(self.at(name), "wb") as f:
            f.write(content.encode() if isinstance(content, str) else content)


class Results(Case):
    def setUp(self):
        super().setUp()
        self.write("ipa.so", b"\0Agc\0Awb\0Af\0")
        patch = unittest.mock.patch.object(uct, "IPA", self.at("ipa.so"))
        patch.start()
        self.addCleanup(patch.stop)
        for sensor in uct.SENSORS:
            self.write("results/%s.yaml" % sensor, GOOD)
        self.write("results/reference.json", REFERENCE)

    def take(self):
        out = io.StringIO()
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(out):
            missing, new = uct.take(uct.KINDS["camera"], self.at("results"), self.at("output"))
        return missing, new, out.getvalue()

    def test_written_then_current(self):
        missing, new, _ = self.take()
        self.assertEqual((missing, len(new)), ([], 5))
        self.assertEqual(stat.S_IMODE(os.stat(self.at("output/ov64b40.yaml")).st_mode), 0o644)
        missing, new, text = self.take()
        self.assertEqual((missing, new, text.count("is up to date")), ([], [], 5))
        self.assertEqual(len(os.listdir(self.at("output"))), 5)

    def test_old_file_stays(self):
        self.take()
        for bad in ("", "nonsense", GOOD.replace("version: 1", "version: 2"), GOOD.replace("Awb", "Unknown"),
                    GOOD[:-10]):
            self.write("results/s5k5e9.yaml", bad)
            missing, _, text = self.take()
            self.assertEqual(missing, ["s5k5e9.yaml"], bad)
            self.assertIn("the old file stays", text)
            with open(self.at("output/s5k5e9.yaml")) as f:
                self.assertEqual(f.read(), GOOD)

    def test_reference(self):
        for bad in ("", "[]", "{}", REFERENCE.replace("2,", "3,", 1), REFERENCE.replace("s5k4h7", "other")):
            self.write("results/reference.json", bad)
            self.assertEqual(self.take()[0], ["reference.json"], bad)

    def test_missing_one_does_not_stop_the_others(self):
        os.unlink(self.at("results/ov64b40.yaml"))
        missing, new, _ = self.take()
        self.assertEqual((missing, len(new)), (["ov64b40.yaml"], 4))

    def test_only_plain_files(self):
        self.write("secret", GOOD)
        path = self.at("results/ov16a1q.yaml")
        for make in (lambda p: os.symlink(self.at("secret"), p), os.mkfifo, os.mkdir):
            os.unlink(path)
            make(path)
            self.assertEqual(self.take()[0], ["ov16a1q.yaml"])
        self.assertFalse(os.path.exists(self.at("output/ov16a1q.yaml")))

    def test_libcamera_without_these_cameras(self):
        os.unlink(self.at("ipa.so"))
        self.assertEqual(self.take()[0], [x + ".yaml" for x in uct.SENSORS])


class Speech(Case):
    def test_only_a_complete_file(self):
        rest = bytes(range(200))
        good = struct.pack("<8sHHII", b"LSPRACHE", 2, 0x60, 20 + len(rest), zlib.crc32(rest)) + rest
        for data, taken in ((good[:-1], False), (good.replace(b"\x02", b"\x03", 1), False), (b"", False), (good, True),
                            (good[:-1] + b"x", False)):
            self.write("results/parameter.bin", data)
            with contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(io.StringIO()):
                missing, new = uct.take(uct.KINDS["speech"], self.at("results"), self.at("output"))
            self.assertEqual((not missing, new), (taken, ["parameter.bin"] if taken else []))
        with open(self.at("output/parameter.bin"), "rb") as f:
            self.assertEqual(f.read(), good)


def metadata(parts):
    """One copy of the metadata of super: [(name, sector)]"""
    entries = b"".join(struct.pack("<36sIIII", name.encode(), 1, i, 1, 0) for i, (name, _) in enumerate(parts))
    extents = b"".join(struct.pack("<QIQI", 8, 0, sector, 0) for _, sector in parts)
    head = struct.pack("<IHHI", 0x414C5030, 10, 0, 128).ljust(80, b"\0")
    head += struct.pack("<IIIIII", 0, len(parts), 52, len(entries), len(parts), 24)
    return (head.ljust(128, b"\0") + entries + extents).ljust(4096, b"\0")


@unittest.skipUnless(shutil.which("mkfs.ext4") and os.path.exists(uct.DEBUGFS), "e2fsprogs")
class Android(Case):
    def test_libraries(self):
        self.write("tree/lib64/mot_lisbon_a_tuning.so", b"library \0\xff")
        self.write("tree/lib64/libCamera_motlisbona_Preview.so", b"tables")
        self.write("tree/lib64/libother.so", b"other")
        self.write("tree/lib64/hw/audio.primary.mt6785.so", b"names")
        self.write("tree/etc/audio_param/Speech_ParamUnitDesc.xml", b"<x/>")
        os.symlink("libother.so", self.at("tree/lib64/libCamera_motlisbonlink.so"))
        subprocess.run(["mkfs.ext4", "-q", "-d", self.at("tree"), self.at("ext4"), "4M"], check=True)
        with open(self.at("ext4"), "rb") as f:
            image = f.read()
        super_ = bytearray(1 << 20) + image + bytes(4096)
        struct.pack_into("<I", super_, 4096, 0x616C4467)
        struct.pack_into("<II", super_, 4096 + 40, 4096, 2)
        # one that is gone, and the same one again in the second copy
        super_[12288:16384] = metadata([("system_b", 1), ("vendor_a", 1024), ("vendor_b", 2048)])
        super_[16384:20480] = metadata([("vendor_b", 2048)])
        self.write("super", bytes(super_))
        self.assertEqual(uct.vendor_partitions(self.at("super")), [1 << 20])
        os.mkdir(self.at("out"))
        folders = uct.copy_files(uct.KINDS["camera"], self.at("super"), self.at("out"))
        self.assertEqual(folders, [self.at("out/0")])
        self.assertEqual(len(os.listdir(folders[0])), 2)
        with open(self.at("out/0/mot_lisbon_a_tuning.so"), "rb") as f:
            self.assertEqual(f.read(), b"library \0\xff")

        os.mkdir(self.at("speech"))
        folders = uct.copy_files(uct.KINDS["speech"], self.at("super"), self.at("speech"))
        self.assertEqual(sorted(os.listdir(folders[0])), ["Speech_ParamUnitDesc.xml", "audio.primary.mt6785.so"])

    def test_no_metadata(self):
        self.write("super", bytes(1 << 16))
        self.assertEqual(uct.vendor_partitions(self.at("super")), [])


if __name__ == "__main__":
    unittest.main()
