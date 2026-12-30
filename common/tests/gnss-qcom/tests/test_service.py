# SPDX-License-Identifier: GPL-2.0-or-later
import asyncio
import json
import os
import socket
import struct
import tempfile
import time
import unittest
from unittest import mock

from tuxling_gnss import assist, daemon, loc, qmi, xtra
from tests import fakes

DAY = 86400


class ServiceTest(unittest.IsolatedAsyncioTestCase):
    async def asyncSetUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.directory = temporary.name
        self.path = os.path.join(self.directory, "nmea.sock")
        self.modem, self.bus = fakes.FakeModem(), fakes.FakeBus()
        self.off = False
        self.clock = fakes.FakeClock(time.time)
        self.writers, self.task = [], None
        for name, value in (("TICK", 0.03), ("BLOCK_INTERVAL", 0.03), ("ALIVE_TIMEOUT", 0.3),
                            ("SILENCE_TIMEOUT", 30), ("OWNER_INTERVAL", 0.05), ("HEAD_START", 0.3),
                            ("NETWORK_WAIT", 0.2), ("REQUEST_INTERVAL", 0.05), ("HINT_INTERVAL", 0.2),
                            ("RETRIES", (0.05,))):
            patch = mock.patch.object(daemon, name, value)
            patch.start()
            self.addCleanup(patch.stop)

    async def asyncTearDown(self):
        for writer in self.writers:
            writer.close()
        if self.task is not None and not self.task.done():
            self.service.stopping.set()
            self.service.changed.set()
            await asyncio.wait_for(self.task, 5)
        self.assertEqual(self.modem.sockets, [])

    def start(self, **changes):
        paths = daemon.Paths(*(os.path.join(self.directory, n)
                               for n in ("marker", "status", "position", "cache", "request", "sleep")))
        self.service = daemon.Service(fakes.settings(**changes), paths, self.bus, self.modem.socket,
                                      self.clock, self.blocked)
        listener = socket.socket(socket.AF_UNIX)
        listener.bind(self.path)
        listener.listen()
        self.task = asyncio.create_task(daemon.serve(self.service, listener))

    def blocked(self):
        return "location is switched off" if self.off else self.service._blocked()

    async def connect(self):
        reader, writer = await asyncio.open_unix_connection(self.path)
        self.writers.append(writer)
        return reader, writer

    async def until(self, condition, timeout=4):
        end = time.monotonic() + timeout
        while not condition():
            if self.task.done():
                self.task.result()
            self.assertLess(time.monotonic(), end, "condition not met")
            await asyncio.sleep(0.005)

    async def running(self):
        await self.until(lambda: self.service.state == "running")

    def store_orbits(self, size=2500, age=0):
        data = bytes(i * 7 % 251 for i in range(size))
        with open(os.path.join(self.directory, "cache"), "wb") as file:
            file.write(xtra.pack(data, time.time() - age, "path1.xtracloud.net"))
        return data

    # Life cycle and owner

    async def test_receiver_only_while_a_client_is_connected(self):
        self.start()
        reader, writer = await self.connect()
        await self.running()
        self.assertEqual(self.service.owner, "modemmanager")
        self.assertEqual(self.bus.enabled, 4)
        self.assertNotIn(loc.START, self.modem.ids())
        writer.close()
        await asyncio.wait_for(self.task, 3)
        self.assertEqual(self.bus.enabled, 0)
        self.assertTrue(os.path.exists(self.path))

    async def test_second_client_within_the_linger_time(self):
        daemon.ALIVE_TIMEOUT = 30
        self.start(linger=0.5)
        _reader, writer = await self.connect()
        await self.running()
        writer.close()
        await asyncio.sleep(0.1)
        await self.connect()
        await asyncio.sleep(0.7)
        self.assertFalse(self.task.done())
        self.assertEqual(len(self.bus.setups), 1)

    async def test_without_sim_the_modem_is_asked_directly(self):
        self.bus.failure = "WrongState"
        self.start()
        _reader, writer = await self.connect()
        await self.running()
        self.assertEqual(self.service.owner, "direct")
        self.assertTrue(self.modem.running)
        writer.close()
        await asyncio.wait_for(self.task, 3)
        self.assertFalse(self.modem.running)
        self.assertIn(loc.STOP, self.modem.ids())

    async def test_modemmanager_accepts_but_nothing_comes(self):
        self.start()
        await self.connect()
        await self.until(lambda: self.service.owner == "direct" and self.modem.running)
        self.assertEqual(self.bus.enabled, 0)

    async def test_without_modemmanager(self):
        self.bus.present = False
        self.start()
        await self.connect()
        await self.until(lambda: self.modem.running)

    async def test_direct_is_never_used_against_the_profile(self):
        self.bus.failure = "WrongState"
        self.start(owner="modemmanager")
        await self.connect()
        await asyncio.sleep(0.5)
        self.assertNotIn(loc.START, self.modem.ids())

    async def test_without_qmi_the_sentences_of_modemmanager_pass(self):
        self.modem.present = False
        with mock.patch.object(qmi.QmiClient.connect, "__defaults__", (0.05,)):
            self.start()
            reader, _writer = await self.connect()
            await self.running()
        await asyncio.sleep(0.1)
        self.bus.text = fakes.gga()
        self.assertEqual((await asyncio.wait_for(reader.readline(), 3)).decode().strip(), fakes.gga())
        await self.until(lambda: self.service.first_fix is not None)
        self.assertEqual(self.service.store.load().longitude, 8)

    async def test_location_off_and_on(self):
        self.off = True
        self.start()
        reader, _writer = await self.connect()
        await asyncio.sleep(0.15)
        self.assertEqual((self.bus.setups, self.modem.requests), ([], []))
        self.off = False
        await self.running()
        self.off = True
        await self.until(lambda: self.bus.enabled == 0)
        await self.until(lambda: not self.modem.sockets)
        await asyncio.sleep(0.5)
        self.assertFalse(self.task.done())
        self.assertFalse(reader.at_eof())
        self.off = False
        await self.until(lambda: self.bus.enabled == 4)

    async def test_receiver_is_off_while_the_phone_sleeps(self):
        self.start(owner="direct")
        reader, _writer = await self.connect()
        await self.running()
        self.service._write_status()
        self.assertTrue(await asyncio.to_thread(daemon.prepare_sleep, self.service.paths, 3))
        self.assertFalse(self.modem.running)
        await asyncio.sleep(0.2)
        self.assertFalse(self.modem.running)
        self.assertFalse(reader.at_eof())
        os.unlink(self.service.paths.sleep)
        await self.until(lambda: self.modem.running)
        await self.until(lambda: self.modem.ids().count(loc.INJECT_TIME) == 2)

    async def test_sleep_does_not_wait_for_a_service_that_hangs_or_never_ran(self):
        paths = daemon.Paths(*(os.path.join(self.directory, n) for n in "abcdef"))
        self.assertTrue(daemon.prepare_sleep(paths, 0.2))
        with open(paths.status, "w") as file:
            json.dump({"state": "running"}, file)
        self.assertFalse(daemon.prepare_sleep(paths, 0.2))

    async def test_stop_switches_the_receiver_off(self):
        self.start()
        await self.connect()
        await self.running()
        self.service.stopping.set()
        self.service.changed.set()
        await asyncio.wait_for(self.task, 3)
        self.assertEqual(self.bus.enabled, 0)

    async def test_modem_restart(self):
        self.start(owner="direct")
        await self.connect()
        await self.running()
        self.modem.restart()
        await self.until(lambda: self.modem.ids().count(loc.START) == 2)
        await self.until(lambda: self.modem.ids().count(loc.INJECT_TIME) == 2)

    async def test_source_switched_off_by_somebody_else(self):
        self.start()
        await self.connect()
        await self.running()
        self.bus.enabled = 0
        await self.until(lambda: self.bus.enabled == 4)

    async def test_ninth_client_is_refused(self):
        self.start()
        for _ in range(8):
            await self.connect()
        reader, _writer = await self.connect()
        self.assertEqual(await asyncio.wait_for(reader.read(), 3), b"")

    # Data

    async def test_position_with_error_in_metres(self):
        self.start()
        reader, _writer = await self.connect()
        await self.running()
        self.modem.indicate(loc.NMEA, [(1, fakes.gga().encode() + b"\r\n\0")])
        self.modem.indicate(loc.NMEA, [(1, fakes.rmc().encode() + b"\r\n")])
        self.modem.indicate(loc.POSITION_REPORT, fakes.report())
        lines = [(await asyncio.wait_for(reader.readline(), 3)).decode() for _ in range(3)]
        self.assertEqual([l[3:6] for l in lines], ["GST", "GGA", "RMC"])
        self.assertEqual(self.service.store.load().latitude, 50)
        self.service._write_status()
        with open(os.path.join(self.directory, "status")) as file:
            text = file.read()
        status = json.loads(text)
        self.assertTrue(status["fix"])
        self.assertIsNone(self.service._position())
        self.assertEqual(status["epochs"], {"with-error": 1, "without-error": 0, "rejected": 0, "no-fix": 0})
        self.assertEqual(status["reports"], {"status=0": 1})
        for word in ("latitude", "longitude", "5000.0", "50.0"):
            self.assertNotIn(word, text)

    async def test_position_does_not_wait_for_the_tick(self):
        daemon.TICK = 5
        self.start(owner="direct")
        reader, _writer = await self.connect()
        await self.running()
        for second in range(2):
            self.modem.indicate(loc.NMEA, [(1, fakes.gga("12000%d.00" % second).encode())])
            begin = time.monotonic()
            await asyncio.wait_for(reader.readline(), 3)
            self.assertLess(time.monotonic() - begin, 0.6)

    async def test_no_position_after_location_was_switched_off(self):
        self.start(owner="direct")
        reader, _writer = await self.connect()
        await self.running()
        self.modem.indicate(loc.NMEA, [(1, fakes.gga().encode())])
        await self.until(lambda: self.service.assembler.next_deadline() is not None)
        self.off = True
        with self.assertRaises(asyncio.TimeoutError):
            await asyncio.wait_for(reader.readline(), 0.6)

    async def test_hint_never_becomes_a_fix(self):
        self.start()
        reader, writer = await self.connect()
        writer.write(b"HINT 50000000 8000000 %d 20000\n" % time.time())
        await self.running()
        await self.until(lambda: loc.INJECT_POSITION in self.modem.ids())
        self.modem.indicate(loc.POSITION_REPORT, fakes.report(satellites=0, technology=1 << 5))
        self.modem.indicate(loc.NMEA, [(1, fakes.gga(satellites=0).encode())])
        with self.assertRaises(asyncio.TimeoutError):
            await asyncio.wait_for(reader.readline(), 0.5)
        self.assertIsNone(self.service.store.load())

    # Assistance

    async def test_time_and_position_before_the_start(self):
        with open(os.path.join(self.directory, "position"), "w") as file:
            json.dump({"latitude": 50, "longitude": 8, "time": time.time()}, file)
        self.start(owner="direct")
        await self.connect()
        await self.running()
        ids = self.modem.ids()
        self.assertLess(ids.index(loc.INJECT_TIME), ids.index(loc.START))
        self.assertLess(ids.index(loc.INJECT_POSITION), ids.index(loc.START))
        sent = self.modem.last(loc.INJECT_TIME).tlvs
        self.assertAlmostEqual(struct.unpack("<Q", sent[1])[0] / 1000, time.time(), delta=3)
        self.assertEqual(struct.unpack("<I", sent[2])[0], 1000)

    async def test_wrong_clock_gives_no_time_until_it_is_set(self):
        self.clock.uncertainty = None
        self.start()
        await self.connect()
        await self.running()
        await asyncio.sleep(0.2)
        self.assertNotIn(loc.INJECT_TIME, self.modem.ids())
        self.clock.uncertainty = 1200
        await self.until(lambda: loc.INJECT_TIME in self.modem.ids())

    async def test_unknown_time_makes_the_stored_position_vague(self):
        with open(os.path.join(self.directory, "position"), "w") as file:
            json.dump({"latitude": 50, "longitude": 8, "time": time.time()}, file)
        self.clock.uncertainty = None
        self.start()
        await self.connect()
        await self.until(lambda: loc.INJECT_POSITION in self.modem.ids())
        error, = struct.unpack("<f", self.modem.last(loc.INJECT_POSITION).tlvs[0x12])
        self.assertEqual(error, assist.MAX_ERROR)

    async def test_modem_asks_for_the_time_again(self):
        self.start()
        await self.connect()
        await self.until(lambda: self.modem.ids().count(loc.INJECT_TIME) == 1)
        await self.running()
        await asyncio.sleep(0.1)
        self.modem.indicate(loc.TIME_REQUEST)
        await self.until(lambda: self.modem.ids().count(loc.INJECT_TIME) == 2)

    async def test_refused_assistance_does_not_stop_the_receiver(self):
        self.modem.refuse = {i: 94 for i in (loc.INJECT_TIME, loc.INJECT_POSITION, loc.ORBITS_VALIDITY)}
        self.start()
        reader, _writer = await self.connect()
        await self.running()
        self.modem.indicate(loc.NMEA, [(1, fakes.gga().encode())])
        self.assertIn(b"GGA", await asyncio.wait_for(reader.readline(), 3))
        await self.until(lambda: not self.service.time_due)
        await asyncio.sleep(0.4)
        self.assertEqual(self.modem.ids().count(loc.INJECT_TIME), daemon.ASSIST_TRIES)

    # Orbit data

    async def accepted(self, **changes):
        now = int(time.time())
        self.modem.new_validity = (now - 3600, 168)
        self.start(**changes)
        with self.assertLogs("gnss", "INFO") as logs:
            await self.connect()
            await self.until(lambda: self.service.orbits.get("confirmed"))
        return [r.getMessage() for r in logs.records if "XTRA" in r.getMessage()]

    async def test_orbits_are_confirmed_part_by_part(self):
        data = self.store_orbits()
        self.modem.indication_first = self.modem.wrong_part_first = True
        self.assertEqual(await self.accepted(), ["GNSS assistance XTRA accepted=3/3"])
        sent = [m.tlvs for _s, m in self.modem.requests if m.id == loc.INJECT_XTRA]
        self.assertEqual(b"".join(t[4][2:] for t in sent), data)
        self.assertEqual([struct.unpack("<H", t[3])[0] for t in sent], [1, 2, 3])

    async def test_every_run_has_its_own_confirmation(self):
        self.store_orbits()
        self.modem.validity = (int(time.time()) - 3600, 168)
        self.assertEqual(await self.accepted(), ["GNSS assistance XTRA accepted=3/3"])

    async def test_older_message_if_the_new_one_is_unknown(self):
        self.store_orbits()
        self.modem.refuse[loc.INJECT_XTRA] = qmi.ERROR_NOT_SUPPORTED
        self.assertEqual(await self.accepted(), ["GNSS assistance XTRA accepted=3/3"])
        self.assertEqual(self.modem.ids().count(loc.INJECT_XTRA), 1)

    async def test_older_message_if_the_indication_says_unsupported(self):
        self.store_orbits()
        self.modem.status[loc.INJECT_XTRA] = [loc.STATUS_UNSUPPORTED]
        self.assertEqual(await self.accepted(), ["GNSS assistance XTRA accepted=3/3"])

    async def no_success(self):
        self.start()
        with self.assertLogs("gnss", "INFO") as logs:
            await self.connect()
            await self.until(lambda: any("XTRA:" in r.getMessage() for r in logs.records))
        self.assertFalse([r for r in logs.records if "accepted=" in r.getMessage()])
        self.assertFalse(self.service.orbits.get("confirmed"))
        return " ".join(r.getMessage() for r in logs.records)

    async def test_refused_part_is_no_success(self):
        self.store_orbits()
        self.modem.status[loc.INJECT_XTRA] = [0, 1]
        self.assertIn("rejected after 1 of 3 parts", await self.no_success())

    async def test_parts_taken_but_not_valid_is_no_success(self):
        self.store_orbits()
        self.modem.validity = (int(time.time()) - 21 * DAY, 168)
        self.assertIn("no valid orbit data", await self.no_success())

    async def test_download_is_asked_for_and_delivered_late(self):
        real = asyncio.wait_for

        async def quick(awaitable, timeout):
            return await real(awaitable, min(timeout, 0.1) if timeout == 5 else timeout)
        self.modem.new_validity = (int(time.time()) - 3600, 168)
        with mock.patch.object(daemon.asyncio, "wait_for", quick):
            self.start()
            await self.connect()
            request = os.path.join(self.directory, "request")
            await self.until(lambda: os.path.exists(request))
            with open(request) as file:
                self.assertEqual(json.load(file)["servers"], self.modem.servers)
            self.assertEqual(self.service.state, "running")
            self.store_orbits()
            await self.until(lambda: self.service.orbits.get("confirmed"))

    async def test_expired_file_and_unknown_time_are_not_used(self):
        self.store_orbits(age=8 * DAY)
        self.start()
        await self.connect()
        await self.until(lambda: os.path.exists(os.path.join(self.directory, "request")))
        self.assertNotIn(loc.INJECT_XTRA, self.modem.ids())

    async def test_unknown_time_keeps_orbits_back(self):
        self.store_orbits()
        self.clock.uncertainty = None
        self.start()
        await self.connect()
        await self.running()
        await asyncio.sleep(0.2)
        self.assertNotIn(loc.ORBITS_VALIDITY, self.modem.ids())

    async def test_foreign_servers_are_ignored(self):
        self.modem.servers = ["https://example.org/a", "http://path1.xtracloud.net/a"]
        self.start()
        with self.assertLogs("gnss", "WARNING") as logs:
            await self.connect()
            await self.until(lambda: any("no usable server" in r.getMessage() for r in logs.records))
        self.assertFalse(os.path.exists(os.path.join(self.directory, "request")))

    async def test_nothing_that_the_modem_stores_is_changed(self):
        self.store_orbits()
        await self.accepted(owner="direct")
        self.assertLessEqual(set(self.modem.ids()), {
            loc.REGISTER_EVENTS, loc.START, loc.STOP, loc.INJECT_TIME, loc.INJECT_POSITION,
            loc.ORBITS_SOURCE, loc.ORBITS_VALIDITY, loc.INJECT_XTRA})


if __name__ == "__main__":
    unittest.main()
