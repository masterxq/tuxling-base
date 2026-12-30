#!/usr/bin/python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""update-camera-tuning: slot, download, and what is taken from the results of the script"""

import contextlib
import http.server
import importlib.machinery
import importlib.util
import io
import os
import stat
import subprocess
import sys
import tempfile
import threading
import unittest

sys.dont_write_bytecode = True
PROGRAM = os.path.join(os.path.dirname(os.path.abspath(__file__)), "../files/usr/sbin/update-camera-tuning")
loader = importlib.machinery.SourceFileLoader("update_camera_tuning", PROGRAM)
uct = importlib.util.module_from_spec(importlib.util.spec_from_loader("update_camera_tuning", loader))
loader.exec_module(uct)

GOOD = "%YAML 1.1\n---\nversion: 1\nalgorithms:\n  - Agc:\n      a: 1\n  - Awb:\n"


class Case(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.at = lambda *x: os.path.join(folder.name, *x)

    def write(self, name, content):
        os.makedirs(os.path.dirname(self.at(name)), exist_ok=True)
        with open(self.at(name), "w") as f:
            f.write(content)


class Results(Case):
    def setUp(self):
        super().setUp()
        for sensor in uct.SENSORS:
            self.write("installed/%s.yaml" % sensor, GOOD + "  - Af:\n")
            self.write("results/%s-model.yaml" % sensor, GOOD)

    def take(self):
        out = io.StringIO()
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(out):
            failed = uct.take(self.at("results"), self.at("output"), self.at("installed"))
        return failed, out.getvalue()

    def test_written_then_current(self):
        self.assertEqual(self.take()[0], 0)
        path = self.at("output/imx519-model.yaml")
        before = os.stat(path)
        self.assertEqual(stat.S_IMODE(before.st_mode), 0o644)
        failed, text = self.take()
        self.assertEqual((failed, text.count("is up to date")), (0, 3))
        self.assertEqual(os.stat(path).st_ino, before.st_ino)
        self.assertEqual(len(os.listdir(self.at("output"))), 3)

    def test_old_file_stays(self):
        self.take()
        for bad in ("", "nonsense", GOOD.replace("version: 1", "version: 2"), GOOD + "  - Unknown:\n"):
            self.write("results/imx376-model.yaml", bad)
            failed, text = self.take()
            self.assertEqual(failed, 1)
            self.assertIn("the old file stays", text)
            with open(self.at("output/imx376-model.yaml")) as f:
                self.assertEqual(f.read(), GOOD)

    def test_missing_one_does_not_stop_the_others(self):
        os.unlink(self.at("results/imx519-model.yaml"))
        failed, text = self.take()
        self.assertEqual(failed, 1)
        self.assertIn("neutral", text)
        self.assertEqual(sorted(os.listdir(self.at("output"))), ["imx371-model.yaml", "imx376-model.yaml"])

    def test_only_plain_files(self):
        self.write("secret", GOOD)
        for make in (lambda p: os.symlink(self.at("secret"), p), os.mkfifo, os.mkdir):
            path = self.at("results/imx371-model.yaml")
            if os.path.lexists(path):
                (os.unlink if not os.path.isdir(path) or os.path.islink(path) else os.rmdir)(path)
            make(path)
            self.assertEqual(self.take()[0], 1)
        self.assertFalse(os.path.exists(self.at("output/imx371-model.yaml")))

    def test_too_large(self):
        self.write("results/imx371-model.yaml", GOOD + "#" * uct.LIMIT)
        self.assertEqual(self.take()[0], 1)

    def test_libcamera_without_these_cameras(self):
        with self.assertRaises(uct.Failed):
            uct.take(self.at("results"), self.at("output"), self.at("nothing"))


class Slot(Case):
    def test_command_line(self):
        self.write("cmdline", "quiet androidboot.slot_suffix=_b rw")
        self.assertEqual(uct.running_slot(self.at("cmdline")), "b")

    def test_partition_table(self):
        self.write("cmdline", "quiet")
        for slot in "ab":
            self.write("boot_" + slot, "")
        number = os.stat(self.at("boot_a")).st_rdev
        self.write("db/b%d:%d" % (os.major(number), os.minor(number)), "E:ID_PART_ENTRY_FLAGS=0x4000000000000\n")
        # both names are the same device here, so both are active and nothing can be told
        with self.assertRaises(uct.Failed):
            uct.running_slot(self.at("cmdline"), self.at("%s_%s"), self.at("db"))
        os.unlink(self.at("boot_b"))
        self.assertEqual(uct.running_slot(self.at("cmdline"), self.at("%s_%s"), self.at("db")), "a")


class Apt(Case):
    def test_waits_for_the_lock(self):
        self.write("lock", "")
        uct.wait_for_apt(self.at("lock"), 0)
        code = ("import fcntl,sys; f=open(sys.argv[1],'r+'); fcntl.lockf(f,fcntl.LOCK_EX); print(flush=True); "
                "sys.stdin.read()")
        with subprocess.Popen([sys.executable, "-c", code, self.at("lock")], stdin=subprocess.PIPE,
                              stdout=subprocess.PIPE) as p:
            p.stdout.readline()
            with self.assertRaises(uct.Failed):
                uct.wait_for_apt(self.at("lock"), 0)
            p.stdin.close()
            p.wait(10)
        uct.wait_for_apt(self.at("lock"), 0)


class Download(unittest.TestCase):
    def test_answers(self):
        class Handler(http.server.BaseHTTPRequestHandler):
            def do_GET(self):
                self.send_response(200 if self.path != "/missing" else 404)
                self.end_headers()
                self.wfile.write(b"script" if self.path == "/good" else b"")

            def log_message(self, *_):
                pass

        server = http.server.HTTPServer(("127.0.0.1", 0), Handler)
        self.addCleanup(server.server_close)
        self.addCleanup(server.shutdown)
        threading.Thread(target=server.serve_forever, daemon=True).start()
        base = "http://127.0.0.1:%d" % server.server_port
        self.assertEqual(uct.fetch(base + "/good", 1), b"script")
        for bad in ("/empty", "/missing"):
            with self.assertRaises(uct.Failed):
                uct.fetch(base + bad, 1)
        with self.assertRaises(uct.Failed):
            uct.fetch("http://127.0.0.1:1/", 1)


if __name__ == "__main__":
    unittest.main()
