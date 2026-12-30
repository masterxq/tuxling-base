# SPDX-License-Identifier: GPL-2.0-or-later
import itertools
import json
import math
import os
import stat
import struct
import tempfile
import unittest

from tuxling_gnss import assist, config, daemon, loc, modem, nmea, qmi, xtra
from tests import fakes


def message(message_id, tlvs):
    return qmi.decode(qmi.encode(qmi.INDICATION, 0, message_id, tlvs))


class Coding(unittest.TestCase):
    def test_known_bytes(self):
        self.assertEqual(qmi.encode(0, 1, 0x23, [(1, b"\x01")]).hex(), "0001002300040001010001")

    def test_damaged_data_is_refused(self):
        data = qmi.encode(4, 0, 0x26, [(1, b"abc")])
        for size in range(len(data)):
            self.assertIsNone(qmi.decode(data[:size]))
        self.assertIsNone(qmi.decode(data + b"x"))

    def test_strings(self):
        self.assertEqual(loc.parse_strings(b"\x02\x01a\x02bc"), ["a", "bc"])
        self.assertEqual(loc.parse_strings(b"\x02\x01a\x05bc"), [])
        self.assertEqual(loc.parse_strings(b""), [])

    def test_satellites(self):
        def element(system, snr, valid=0xFF):
            return struct.pack("<IIHBIBfff", valid, system, 1, 1, 0, 0, 10, 20, snr)
        data = bytes([3]) + element(1, 30) + element(1, 0) + element(2, 25)
        self.assertEqual(loc.parse_satellites(message(0x25, [(0x10, data)])),
                         {"GPS": {"visible": 2, "received": 1}, "Galileo": {"visible": 1, "received": 1}})
        self.assertEqual(loc.parse_satellites(message(0x25, [(0x10, data[:-1])])), {})


class Error(unittest.TestCase):
    def axes(self, *tlvs):
        return loc.error_axes(message(0x24, tlvs))

    def test_circle_keeps_its_radius(self):
        self.assertAlmostEqual(math.hypot(*self.axes((0x12, struct.pack("<f", 10)))), 10, 5)

    def test_ellipse_is_turned(self):
        def ellipse(azimuth):
            return self.axes(*((t, struct.pack("<f", v)) for t, v in ((0x13, 3), (0x14, 9), (0x15, azimuth))))
        north, east = ellipse(0)
        self.assertAlmostEqual(north, 9, 4)
        self.assertAlmostEqual(east, 3, 4)
        north, east = ellipse(90)
        self.assertAlmostEqual(north, 3, 4)
        self.assertAlmostEqual(east, 9, 4)

    def test_other_confidence_is_converted(self):
        self.assertLess(math.hypot(*self.axes((0x12, struct.pack("<f", 10)), (0x16, b"\x5f"))), 7)

    def test_no_error_no_value(self):
        self.assertIsNone(self.axes())
        self.assertIsNone(self.axes((0x12, struct.pack("<f", float("nan")))))


class Assembler(unittest.TestCase):
    def setUp(self):
        self.lines, self.fixes = [], []
        self.a = nmea.Assembler(self.lines.append, 4, self.fixes.append)

    def report(self, **values):
        return loc.parse_report(message(0x24, fakes.report(**values)))

    def kinds(self):
        return [l[3:6] for l in self.lines]

    def test_error_precedes_position_in_any_order(self):
        steps = [lambda: self.a.feed(fakes.gga(), 0), lambda: self.a.feed(fakes.rmc(), 0),
                 lambda: self.a.report(self.report(), 0)]
        for order in ((0, 1, 2), (2, 1, 0), (1, 2, 0)):
            self.lines.clear()
            self.setUp()
            for index in order:
                steps[index]()
            self.assertEqual(self.lines, [])
            self.a.flush(nmea.HOLD)
            self.assertEqual(self.kinds(), ["GST", "GGA", "RMC"])

    def test_geoclue_can_read_the_error(self):
        self.a.feed(fakes.gga(), 0)
        self.a.report(self.report(error=7), 0)
        self.a.flush(1)
        fields = nmea.split(self.lines[0])
        self.assertGreaterEqual(len(fields), 9)
        self.assertEqual(fields[1], nmea.split(self.lines[1])[1])
        self.assertAlmostEqual(math.hypot(float(fields[6]), float(fields[7])), 7, 1)

    def test_late_report_is_not_attached_to_the_next_epoch(self):
        self.a.feed(fakes.gga(), 0)
        self.a.flush(1)
        self.assertEqual(self.kinds(), ["GGA"])
        self.a.report(self.report(), 1)
        self.a.feed(fakes.gga("120001.00"), 1)
        self.a.flush(2)
        self.assertEqual(self.kinds(), ["GGA", "GGA"])

    def epoch(self, lines, report=None):
        """Feed one epoch and return the sentences that come out."""
        self.setUp()
        if report:
            self.a.report(report, 0)
        for line in lines:
            self.a.feed(line, 0)
        self.a.flush(1)
        return self.lines

    def test_injected_position_is_no_fix(self):
        for text, report, reason in (
                (fakes.gga(satellites=0), None, "gga-few-satellites"),
                (fakes.gga(quality=6), None, "estimated"),
                (fakes.gga(), self.report(technology=1 << 5), "report-not-from-satellites"),
                (fakes.gga(), self.report(satellites=2), "report-few-satellites")):
            self.assertEqual(self.epoch([text, fakes.rmc()], report), [])
            self.assertEqual(self.fixes, [])
            self.assertEqual((self.a.epochs, self.a.reasons), ({"rejected": 1}, {reason: 1}))

    def test_sentence_of_a_system_with_few_satellites(self):
        lines = [fakes.gga(talker="GP", satellites=8), fakes.rmc(talker="GP"),
                 fakes.gga(talker="GA", satellites=2), fakes.rmc(talker="GA")]
        for order in itertools.permutations(lines):
            for report in (None, self.report(satellites=13)):
                out = self.epoch(order, report)
                self.assertEqual([l for l in out if "GST" not in l], lines[:2])
                self.assertEqual(len(out), 3 if report else 2)
                self.assertEqual(self.a.epochs["rejected"], 0)
                self.assertEqual(len(self.fixes), 1)

    def test_sentence_of_a_system_without_a_fix_does_not_replace_the_position(self):
        out = self.epoch([fakes.gga(talker="GP"), fakes.rmc(talker="GP"),
                          fakes.gga(talker="GA", quality=0, satellites=0), fakes.rmc(talker="GA", status="V")])
        self.assertEqual(out, [fakes.gga(talker="GP"), fakes.rmc(talker="GP")])

    def test_satellites_of_all_systems_count(self):
        lines = [fakes.gga(talker="GP", satellites=3), fakes.gga(talker="GA", satellites=2)]
        self.assertEqual(self.epoch(lines), [])
        self.assertEqual(self.epoch(lines, self.report(satellites=5))[1:], lines[:1])

    def test_rmc_of_another_system_is_not_paired(self):
        self.assertEqual(self.epoch([fakes.gga(talker="GP"), fakes.rmc(talker="GA")]), [fakes.gga(talker="GP")])
        self.assertEqual(len(self.epoch([fakes.gga(talker="GP"), fakes.rmc(talker="GN")])), 2)

    def test_late_sentences_do_not_open_the_epoch_again(self):
        self.a.report(self.report(), 0)
        self.a.feed(fakes.gga(talker="GP"), 0)
        self.a.feed(fakes.rmc(talker="GP"), 0)
        self.a.flush(0.3)
        self.assertEqual(self.kinds(), ["GST", "GGA", "RMC"])
        self.a.feed(fakes.gga(talker="GA", satellites=2), 0.4)
        self.a.feed(fakes.rmc(talker="GA"), 0.4)
        self.a.flush(1)
        self.assertEqual(len(self.lines), 3)
        self.assertEqual(self.a.epochs, {"with-error": 1})

    def test_reasons_for_a_missing_error(self):
        self.epoch([fakes.gga()], self.report(error=0))
        self.assertEqual(self.a.reasons, {"report-without-error": 1})
        self.epoch([fakes.gga()])
        self.assertEqual(self.a.reasons, {"no-report": 1})
        self.a.report(self.report(), 1.1)
        self.a.report(self.report(), 1.2)
        self.assertEqual(self.a.reasons, {"no-report": 1, "report-late": 1})

    def test_values_hold_no_position(self):
        self.epoch([fakes.gga(talker="GA", satellites=2), fakes.rmc(talker="GA")], self.report(satellites=3))
        self.assertEqual(self.a.values, {"GAGGA quality=1 satellites=2": 1, "GARMC status=A": 1,
                                         "report technology=1 satellites=3": 1})

    def test_run_with_a_late_fix(self):
        """26 epochs without a fix, then 44 with 8 GPS and 2 Galileo satellites."""
        for second in range(70):
            self.a.flush(second)
            time = "1200%02d.00" % second if second < 60 else "1201%02d.00" % (second - 60)
            fix = second >= 26
            for talker, count in (("GP", 8), ("GA", 2)):
                self.a.feed(fakes.gga(time, int(fix), count if fix else 0, talker), second)
                self.a.feed(fakes.rmc(time, "A" if fix else "V", talker), second)
            if fix:
                self.a.report(self.report(utc_ms=43200000 + second * 1000, satellites=13), second + 0.1)
        self.a.flush(100)
        self.assertEqual(self.a.epochs, {"no-fix": 26, "with-error": 44})
        self.assertEqual(self.kinds().count("GGA"), 70)
        self.assertEqual(self.kinds().count("GST"), 44)
        self.assertNotIn("$GAGGA", "".join(self.lines))

    def test_fix_counts_without_a_report(self):
        self.a.feed(nmea.sentence("GNGGA,120000.00,5030.0000,S,00815.0000,W,1,09,0.9,1.0,M,1.0,M,,"), 0)
        self.a.flush(1)
        self.assertEqual(self.kinds(), ["GGA"])
        self.assertEqual(self.fixes[0][:3], (None, -50.5, -8.25))

    def test_rmc_alone_proves_nothing(self):
        self.a.feed(fakes.rmc(), 0)
        self.a.flush(1)
        self.assertEqual(self.lines, [])

    def test_no_fix_and_other_sentences_pass(self):
        lines = [fakes.gga(quality=0, satellites=0), fakes.rmc(status="V"), nmea.sentence("GPGSV,1,1,00")]
        for line in lines:
            self.a.feed(line, 0)
        self.a.flush(1)
        self.assertEqual(sorted(self.lines), sorted(lines))

    def test_damaged_sentence_is_dropped(self):
        self.a.feed(fakes.gga()[:-1] + "x", 0)
        self.a.feed("$" + "A" * 200, 0)
        self.a.flush(1)
        self.assertEqual(self.lines, [])

    def test_midnight(self):
        self.assertTrue(nmea.same_epoch(nmea.DAY_MS - 100, 100))
        self.assertFalse(nmea.same_epoch(1000, 2000))


class Systems(unittest.TestCase):
    def test_counted_separately(self):
        s = nmea.Satellites()
        for body in ("GPGSV,1,1,03,01,10,20,30,02,10,20,,40,10,20,33,1", "GLGSV,1,1,01,70,10,20,25,1",
                     "GAGSV,1,1,01,05,10,20,,7", "PQGSV,1,1,02,205,10,20,30,195,10,20,31",
                     "GNGSA,A,3,01,,,,,,,,,,,,1,1,1,1", "GNGSA,A,3,70,71,,,,,,,,,,,1,1,1,2"):
            s.feed(nmea.sentence(body))
        self.assertEqual(s.visible, {
            "GPS": {"visible": 2, "received": 1}, "SBAS": {"visible": 1, "received": 1},
            "GLONASS": {"visible": 1, "received": 1}, "Galileo": {"visible": 1, "received": 0},
            "BeiDou": {"visible": 1, "received": 1}, "QZSS": {"visible": 1, "received": 1}})
        self.assertEqual(s.used, {"GPS": 1, "GLONASS": 2})

    def test_two_signals_of_one_satellite_count_once(self):
        s = nmea.Satellites()
        s.feed(nmea.sentence("GPGSV,1,1,01,01,10,20,30,1"))
        s.feed(nmea.sentence("GPGSV,1,1,01,01,10,20,,8"))
        self.assertEqual(s.visible, {"GPS": {"visible": 1, "received": 1}})


class Assistance(unittest.TestCase):
    def test_hint(self):
        self.assertEqual(assist.parse_hint("HINT 50000000 -8000000 100 25000"),
                         assist.Position(50, -8, 100, 25000))
        self.assertEqual(assist.parse_hint("HINT 1 1 100 5").error, 10000)
        for bad in ("", "HINT", "HINT 1 2 3", "HINT a 1 1 1", "HINT 91000000 0 1 1", "HINT 1 1 0 1",
                    "HINT 1 1 1 -1", "HINT nan 1 1 1"):
            self.assertIsNone(assist.parse_hint(bad))

    def test_smaller_error_wins(self):
        own, network = assist.Position(1, 1, 1000, 2000), assist.Position(2, 2, 1000, 10000)
        self.assertIs(assist.best((own, network), 1010)[0], own)
        network = network._replace(time=2000)
        self.assertIs(assist.best((own, network), 2000)[0], network)
        self.assertEqual(assist.grown_error(own, 1e9), 200000)
        self.assertEqual(assist.grown_error(own, 0), 200000)
        self.assertIsNone(assist.best((None, None), 1))

    def test_clock(self):
        with tempfile.TemporaryDirectory() as directory:
            stamp = os.path.join(directory, "stamp")

            def clock(state, wall=1e6):
                return assist.Clock(lambda: state, lambda: wall, stamp)
            self.assertEqual(clock((True, 0.25)).utc(), (10**9, 1250))
            self.assertIsNone(clock((False, 16)).utc())
            open(stamp, "w").close()
            os.utime(stamp, (1e6 - 100000, 1e6 - 100000))
            self.assertEqual(clock((False, 16)).utc(), (10**9, 21000))
            self.assertIsNone(clock((False, 16), wall=1000).utc())

    def test_kernel_clock_answers(self):
        synchronised, error = assist.kernel_clock()
        self.assertIsInstance(synchronised, bool)
        self.assertGreaterEqual(error, 0)

    def test_store(self):
        with tempfile.TemporaryDirectory() as directory:
            path = os.path.join(directory, "position")
            store = assist.PositionStore(path)
            self.assertIsNone(store.load())
            store.save(50, 8, 1000, 0)
            store.save(51, 8, 1010, 30)
            self.assertEqual(store.load(), assist.Position(50, 8, 1000, 2000))
            self.assertEqual(stat.S_IMODE(os.stat(path).st_mode), 0o600)
            store.save(51, 8, 1070, 61)
            self.assertEqual(store.load().latitude, 51)
            for damage in ("", "{}", "[]", '{"latitude": 99, "longitude": 0, "time": 1}'):
                with open(path, "w") as file:
                    file.write(damage)
                self.assertIsNone(store.load())
            self.assertEqual(os.listdir(directory), ["position"])


class Orbits(unittest.TestCase):
    hosts = ["xtracloud.net"]
    data = bytes(range(256)) * 8

    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.request = os.path.join(temporary.name, "request")
        self.cache = os.path.join(temporary.name, "cache")
        self.url = "https://path1.xtracloud.net/a.bin"

    def fetch(self, get, now=10**6):
        return xtra.fetch(self.request, self.cache, self.hosts, get, lambda: now, lambda text: None)

    def test_only_named_hosts_over_https(self):
        for good in (self.url, "https://xtracloud.net/a", "https://a.xtracloud.net:443/a"):
            self.assertTrue(xtra.allowed(good, self.hosts))
        for bad in ("http://xtracloud.net/a", "https://evilxtracloud.net/a", "https://xtracloud.net.evil.org/",
                    "https://u:p@xtracloud.net/", "https://xtracloud.net:99999/", "https://xtracloud.net:8443/",
                    "file:///etc/passwd", ""):
            self.assertFalse(xtra.allowed(bad, self.hosts), bad)

    def test_redirect_to_another_host_is_refused(self):
        with self.assertRaises(OSError):
            xtra._Redirects(self.hosts).redirect_request(None, None, 302, "", {}, "https://example.org/")

    def test_failures_keep_the_stored_data(self):
        xtra.request_download(self.request, [self.url, "https://path2.xtracloud.net/a"], self.hosts, 5000)
        self.assertEqual(self.fetch(lambda *a: (self.data, "application/octet-stream")), 0)

        def offline(*arguments):
            raise OSError("offline")
        later = 10**6 + 5 * 3600
        for get in (offline, lambda *a: (b"<html>" * 500, ""), lambda *a: (self.data, "text/html"),
                    lambda *a: (b"x", ""), lambda *a: (self.data * 9, ""), lambda *a: (bytes(4000), "")):
            self.assertEqual(self.fetch(get, later), 1)
            self.assertEqual(xtra.read(self.cache).data, self.data)
            self.assertEqual(xtra.read(self.cache).fetched, 10**6)

    def test_second_server_and_interval(self):
        xtra.request_download(self.request, [self.url, "https://path2.xtracloud.net/a"], self.hosts, 0)
        calls = []

        def get(url, hosts, limit):
            calls.append(url)
            if "path1" in url:
                raise OSError("down")
            return self.data, ""
        self.assertEqual(self.fetch(get), 0)
        self.assertEqual(self.fetch(get, 10**6 + 3600), 0)
        self.assertEqual(len(calls), 2)
        self.assertEqual(xtra.read(self.cache).host, "path2.xtracloud.net")

    def test_damaged_store(self):
        with open(self.cache, "wb") as file:
            file.write(xtra.pack(self.data, 1, "h")[:-1])
        self.assertIsNone(xtra.read(self.cache))
        self.assertFalse(xtra.request_download(self.request, ["http://xtracloud.net/"], self.hosts, 0))


class Manager(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.marker = os.path.join(temporary.name, "marker")

    def test_other_sources_stay(self):
        bus = fakes.FakeBus(enabled=1)
        session = modem.ManagedSession(bus, self.marker)
        session.start()
        bus.enabled |= 2
        session.stop()
        self.assertEqual(bus.setups, [(5, False), (3, False)])
        self.assertFalse(os.path.exists(self.marker))

    def test_source_of_somebody_else_stays_on(self):
        bus = fakes.FakeBus(enabled=4)
        session = modem.ManagedSession(bus, self.marker)
        session.start()
        session.stop()
        self.assertEqual(bus.setups, [])

    def test_old_sentences_are_not_new(self):
        bus = fakes.FakeBus()
        bus.text = fakes.gga()
        session = modem.ManagedSession(bus, self.marker)
        session.start()
        self.assertEqual(session.poll(), [])
        bus.text = "\r\n".join((fakes.gga("120001.00"), fakes.rmc()))
        self.assertEqual(len(session.poll()), 2)
        self.assertEqual(session.poll(), [])

    def test_release_after_a_crash(self):
        bus = fakes.FakeBus()
        modem.ManagedSession(bus, self.marker).start()
        self.assertTrue(modem.release(bus, self.marker))
        self.assertEqual(bus.enabled, 0)
        self.assertFalse(modem.release(bus, self.marker))
        with open(self.marker, "w") as file:
            json.dump({"path": "/gone/1"}, file)
        bus.enabled = 4
        self.assertTrue(modem.release(bus, self.marker))
        self.assertEqual(bus.enabled, 4)


class Settings(unittest.TestCase):
    def test_profile(self):
        with tempfile.NamedTemporaryFile("w", suffix=".conf") as file:
            file.write("[receiver]\nowner = direct\nblock-files = /a /b\n[assistance]\nxtra = no\n")
            file.flush()
            settings = config.load([file.name])
        self.assertEqual((settings.owner, settings.block_files, settings.xtra, settings.time),
                         ("direct", ["/a", "/b"], False, True))

    def test_rfkill(self):
        with tempfile.TemporaryDirectory() as root:
            for number, kind, soft in ((0, "wlan", 1), (1, "gnss", 0)):
                os.mkdir("%s/rfkill%d" % (root, number))
                for name, value in (("type", kind), ("soft", soft), ("hard", 0)):
                    with open("%s/rfkill%d/%s" % (root, number, name), "w") as file:
                        file.write("%s\n" % value)
            self.assertFalse(daemon.rfkill_blocked(root))
            with open(root + "/rfkill1/soft", "w") as file:
                file.write("1\n")
            self.assertTrue(daemon.rfkill_blocked(root))


if __name__ == "__main__":
    unittest.main()
