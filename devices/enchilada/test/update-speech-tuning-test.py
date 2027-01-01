#!/usr/bin/python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""update-speech-tuning: the jobs, how the script is called and what is taken from its results. The script here is a
stand-in with the same functions, the files of Android are made up."""

import contextlib
import hashlib
import importlib.machinery
import importlib.util
import io
import os
import stat
import struct
import subprocess
import sys
import tempfile
import unittest
import unittest.mock

sys.dont_write_bytecode = True
PROGRAM = os.path.join(os.path.dirname(os.path.abspath(__file__)), "../files/usr/sbin/update-speech-tuning")
loader = importlib.machinery.SourceFileLoader("update_speech_tuning", PROGRAM)
ust = importlib.util.module_from_spec(importlib.util.spec_from_loader("update_speech_tuning", loader))
loader.exec_module(ust)

# Has two entries per pair, first the one for the wrong rate. Takes the pairs it knows from its input file.
SCRIPT = r'''
import struct, sys
BUILT_IN = {4: 0x10F89, 122: 0x10F89, 123: 0x10F89}
def chain(device):
    return BUILT_IN.get(device, 0x10000000 + (device in (7, 10, 14, 22, 39)))
def load(path):
    with open(path, "rb") as f:
        text = f.read()
    if "/odm/" not in path:		# the general files are for the built-in chains
        return text + b"|"
    pool = struct.pack("<I", 48) + struct.pack("<12I", 2, 0, 0x10000000, 8, 2, 0x10E01, 0x10000005, 0, 0x10000001, 8, 1, 0x10E02)
    for device in devices(text):
        pool += struct.pack("<2I", 4, chain(device))
    return text + b"|" + pool
def devices(text):
    return sorted({int(x) for pair in text.split() for x in pair.split(b":")[:2]})
def datapool(d):
    at = d.index(b"|") + 1
    return at, len(d) - at
def lut(d, name):
    d = d[:d.index(b"|")]
    if name == "GPROPLUT":
        return 0, 0, 2, 8, [(5, 0), (0x131A7, 0)]
    if name == "DPROPLUT":
        return 0, 0, 1, 12, [(x, 0x113AF, 52 + 8 * i) for i, x in enumerate(devices(d))]
    rows = []
    for pair in d.split():
        tx, rx, rate = map(int, pair.split(b":"))
        rows += [(tx, rx, 11025), (tx, rx, rate)]
    return 0, 0, len(rows), 12, rows
def sets(d, name):
    return {}
def cmd_export(d, args):
    tx, rx, variant = map(int, args[:3])
    rows = [r for r in lut(d, "x")[4] if r[:2] == (tx, rx)]
    if not rows:
        sys.exit("no such pair")
    sets(d, "y")
    if "--dyn" in args:
        with open(args[3], "wb") as f:
            f.write(b"Q6VCAL01" + struct.pack("<7I", 1, tx, rx, 0, 0, 1, 4) + struct.pack("<4I", 0x10E02, 3, 4, variant))
        print("key: " + " ".join("0x%08x" % x for x in (1, 0, 8000 + variant // 4 * 8000, 3 - variant % 4, 9)))
        return
    band = 8000 if variant in (61, 38) else 16000
    module = {6: 0x10EE1, 13: 0x10EE1}.get(tx, 0x10F1F if chain(tx) == 0x10F89 or d.endswith(b"|") else 0x10000005)
    if variant < 50:
        module = 0x10EFA
    with open(args[3], "wb") as f:
        f.write(b"Q6VCAL01" + struct.pack("<7I", 1, tx, rx, rows[0][2], rows[0][2], 2, 5))
        f.write(struct.pack("<4I", module, 1, 4, 1) + struct.pack("<3I", module, 2, 1) + b"\x07\0\0\0")
    print("key: 0x00000001 0x%08x" % band)
'''


def block(tx, rx, rate, module=1, data=b"\1\0\0\0", **changes):
    size = changes.get("size", len(data))
    head = struct.pack("<7I", changes.get("version", 1), tx, rx, rate, rate, changes.get("count", 1),
                       changes.get("total", len(data)))
    return (changes.get("mark", b"Q6VCAL01") + head + struct.pack("<3I", module, 1, size) + data
            + changes.get("fill", b"\0" * (-len(data) % 4)))


class Case(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.at = lambda *x: os.path.join(folder.name, *x)

    def write(self, name, content):
        os.makedirs(os.path.dirname(self.at(name)), exist_ok=True)
        with open(self.at(name), "wb" if isinstance(content, bytes) else "w") as f:
            f.write(content)

    def quietly(self, call, *args):
        out = io.StringIO()
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(out):
            return call(*args), out.getvalue()


class Jobs(unittest.TestCase):
    def test_one_file_for_each_name_of_the_kernel(self):
        outputs = ["%s-1mic" % x for x in ("earpiece", "speaker", "headphones", "headset", "bluetooth")]
        outputs += ["%s-2mic" % x for x in ("earpiece", "speaker", "headphones")]
        self.assertEqual({x for x, _ in ust.jobs()}, {"%s-%s.bin" % (x, b) for x in outputs for b in ("nb", "wb")})

    def test_rates_of_the_ports(self):
        rates = {name: {p[3] for p in parts} for name, parts in ust.jobs()}
        self.assertEqual(rates.pop("bluetooth-1mic-nb.bin"), {8000})
        self.assertEqual(rates.pop("bluetooth-1mic-wb.bin"), {16000})
        self.assertEqual(set().union(*rates.values()), {48000})


class Check(unittest.TestCase):
    def test_good(self):
        self.assertEqual(ust.check(block(4, 7, 48000, 5, b"abcde"), 4, 7, 48000), [5])

    def test_refused(self):
        good = block(4, 7, 48000)
        bad = [b"", good[:-1], good + b"\0", good + good, block(4, 7, 8000), block(5, 7, 48000),
               block(4, 7, 48000, mark=b"Q6VCAL02"), block(4, 7, 48000, version=2), block(4, 7, 48000, count=0),
               block(4, 7, 48000, count=2), block(4, 7, 48000, count=1 << 31), block(4, 7, 48000, total=8),
               block(4, 7, 48000, size=0), block(4, 7, 48000, size=0xFFFFFFFF), block(4, 7, 48000, module=0),
               block(4, 7, 48000, data=b"a", fill=b"\0\0\1"), block(4, 7, 48000, data=b"\0" * 4100)]
        for data in bad:
            with self.subTest(data[:40]), self.assertRaises(ust.Failed):
                ust.check(data, 4, 7, 48000)


class WithScript(Case):
    """speech-tuning-export with the stand-in, without the sandbox"""

    def setUp(self):
        super().setUp()
        self.write("script.py", SCRIPT)
        own = {(ust.OWN, file, tx, rx) for _, _, file, tx, rx, *_ in ust.custom_jobs()} | {(ust.OWN, "Global", 1, 1)}
        for folder, file, tx, rx in own | {s for _, parts in ust.jobs() for _, tx, rx, *_, (f, n) in parts
                                     for s in [(f, n, tx, rx)]}:
            path = "android/%s/MTP_%s_cal.acdb" % (folder, file)
            os.makedirs(os.path.dirname(self.at(path)), exist_ok=True)
            with open(self.at(path), "a") as f:
                f.write("%d:%d:%d " % (tx, rx, ust.PORT_RATE.get(rx, 48000)))
        os.mkdir(self.at("results"))

    def export(self):
        return subprocess.run([sys.executable, "-IS", ust.EXPORT, self.at("script.py"), self.at("results")],
                              input=ust.job_lines(self.at("android"), self.at("android")), text=True,
                              stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=60)

    def take(self, custom=True):
        return self.quietly(ust.take, self.at("results"), custom, self.at("output"))

    def test_all_files(self):
        p = self.export()
        self.assertEqual((p.returncode, p.stdout), (0, ""))
        failed, text = self.take()
        self.assertEqual((failed, text.count("written")), ([], 33))
        path = self.at("output/speaker-2mic-wb.bin")
        before = os.stat(path)
        self.assertEqual(stat.S_IMODE(before.st_mode), 0o644)
        with open(path, "rb") as f:
            data = f.read()
        self.assertEqual([struct.unpack_from("<2I", data, x) for x in (12, len(data) // 2 + 12)], [(13, 14), (11, 14)])
        self.assertEqual(self.take()[1].count("is up to date"), 33)
        self.assertEqual((os.stat(path).st_ino, len(os.listdir(self.at("output")))), (before.st_ino, 33))

    def test_missing_pair_and_rate(self):
        self.write("android/%s/MTP_Headset_cal.acdb" % ust.GENERAL, "8:10:44100")
        p = self.export()
        self.assertEqual(p.returncode, 1)
        self.assertIn("headset-1mic-nb.tx: NoMore", p.stdout)
        failed, text = self.take()
        self.assertEqual(failed, ["headset-1mic-nb.bin", "headset-1mic-wb.bin"])
        self.assertIn("such calls work without tuning", text)

    def test_android_without_its_own_folder(self):
        for file in os.listdir(self.at("android", ust.OWN)):
            path = self.at("android", ust.GENERAL, file)
            with open(self.at("android", ust.OWN, file)) as old, open(path, "a") as new:
                new.write(old.read())
            os.unlink(self.at("android", ust.OWN, file))
        self.assertFalse(ust.has_custom(self.at("android")))
        self.assertEqual(self.export().returncode, 0)
        failed, text = self.take(False)
        self.assertEqual((failed, text.count("written")), ([], 16))

    def test_custom_processing(self):
        self.export()
        self.take()
        for name, head, parts in (("speaker-2mic-wb", (0x10000000, 0x10000001, 0x10000005), [(43, 14)] * 3),
                                  ("earpiece-1mic-nb", (0x10F89, 0x10000001, 0x10F1F), [(4, 7)] * 3)):
            with open(self.at("output/custom-%s.bin" % name), "rb") as f:
                data = f.read()
            self.assertEqual((data[:8], struct.unpack_from("<3I", data, 8)), (b"Q6VTOP01", head))
            blocks = [x for x in range(len(data)) if data.startswith(b"Q6VCAL01", x)]
            self.assertEqual([struct.unpack_from("<2I", data, x + 12) for x in blocks], parts)
            # the values of the loudest step, for the rate of the speech
            self.assertEqual(data[-4:], struct.pack("<I", 7 if name.endswith("wb") else 3))

    def test_custom_processing_refused(self):
        self.export()
        for part, content in (("names", struct.pack("<2I", 0x10000009, 0x10000001)), ("names", b"\0" * 4),
                              ("tx", block(43, 14, 48000, 0x10F1F)), ("level", block(43, 14, 48000))):
            with self.subTest(part):
                with open(self.at("results/custom-speaker-2mic-nb." + part), "rb") as f:
                    old = f.read()
                self.write("results/custom-speaker-2mic-nb." + part, content)
                self.assertEqual(self.take()[0], ["custom-speaker-2mic-nb.bin"])
                self.write("results/custom-speaker-2mic-nb." + part, old)
        self.write("results/topologies.bin", b"\1\0\0\0")
        self.assertEqual([x for x in self.take()[0] if "speaker-2mic" in x or x == ust.TOPOLOGIES],
                         [ust.TOPOLOGIES, "custom-speaker-2mic-nb.bin", "custom-speaker-2mic-wb.bin"])

    def test_list_of_chains(self):
        good = struct.pack("<11I", 2, 0, 5, 8, 2, 7, 8, 0, 6, 4, 0)
        self.assertEqual(ust.chains(good), {5: [7, 8], 6: []})
        for bad in (b"", good[:-4], good + b"\0" * 4, good[:-1], b"\3" + good[1:], good[:16] + b"\xff" * 4 + good[20:]):
            with self.subTest(bad), self.assertRaises(ust.Failed):
                ust.chains(bad)

    def test_old_file_stays(self):
        self.export()
        self.take()
        with open(self.at("output/earpiece-1mic-nb.bin"), "rb") as f:
            old = f.read()
        self.write("results/earpiece-1mic-nb.rx", old[: len(old) // 2])	# the uplink again
        self.write("results/earpiece-1mic-wb.tx", b"nonsense")
        os.unlink(self.at("results/earpiece-2mic-nb.tx"))
        os.symlink(self.at("results/earpiece-2mic-nb.rx"), self.at("results/earpiece-2mic-nb.tx"))
        failed, text = self.take()
        self.assertEqual(failed, ["earpiece-1mic-nb.bin", "earpiece-1mic-wb.bin", "earpiece-2mic-nb.bin"])
        self.assertEqual(text.count("the old file stays"), 3)
        with open(self.at("output/earpiece-1mic-nb.bin"), "rb") as f:
            self.assertEqual(f.read(), old)

    def test_tuning_for_another_processing(self):
        self.export()
        self.write("results/earpiece-1mic-nb.tx", block(4, 7, 48000, 0x10EE1))
        self.assertEqual(self.take()[0], ["earpiece-1mic-nb.bin"])

    def test_wrong_variant(self):
        self.write("script.py", SCRIPT.replace("(61, 38)", "(64, 41)"))
        self.assertIn("variant 61 is not for 8000 Hz", self.export().stdout)
        self.assertEqual(len(self.take()[0]), 32)

    def test_script_that_fails(self):
        self.write("script.py", "raise SystemExit('no')")
        self.assertNotEqual(self.export().returncode, 0)
        self.assertEqual(len(self.take()[0]), 33)
        self.assertFalse(os.path.exists(self.at("output")))


class Calls(Case):
    def test_sandbox(self):
        os.makedirs(self.at("android", ust.OWN))
        line, _ = ust.command("/work/script.py", self.at("android"), "/work/results")
        text = " ".join(line)
        for part in ("DynamicUser=yes", "PrivateNetwork=yes", "CapabilityBoundingSet= ",
                     "BindReadOnlyPaths=/work/script.py:", "android/%s:/run/speech-tuning/android/%s" % (ust.OWN, ust.OWN)):
            self.assertIn(part, text)
        self.assertNotIn("/android/%s:" % ust.GENERAL, text)
        self.assertEqual(text.count(" BindPaths="), 1)

    def main(self, script, update):
        with unittest.mock.patch.object(ust.os, "geteuid", lambda: 0), \
                unittest.mock.patch.object(ust.tuning, "fetch", script), unittest.mock.patch.object(ust, "update", update):
            return self.quietly(ust.main, [])

    def test_only_the_known_script(self):
        def never(_):
            self.fail("an unknown script was started")

        code, text = self.main(lambda url: b"something else", never)
        self.assertEqual(code, 1)
        self.assertIn("checksum", text)
        self.assertRegex(ust.URL, r"/[0-9a-f]{40}/")
        self.assertRegex(ust.CHECKSUM, r"^[0-9a-f]{64}$")

    def test_without_network(self):
        def no(url):
            raise ust.Failed("the script cannot be fetched")

        code, text = self.main(no, None)
        self.assertEqual(code, 1)
        self.assertIn("sudo update-speech-tuning", text)

    def test_exit_code(self):
        with unittest.mock.patch.object(ust, "CHECKSUM", hashlib.sha256(b"script").hexdigest()):
            self.assertEqual(self.main(lambda url: b"script", lambda _: [])[0], 0)
            code, text = self.main(lambda url: b"script", lambda _: ["a", "b"])
        self.assertEqual(code, 1)
        self.assertIn("2 of 33", text)


if __name__ == "__main__":
    unittest.main()
