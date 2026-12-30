# SPDX-License-Identifier: GPL-2.0-or-later
"""The service: clients on a Unix socket, receiver on only while they need it."""

import asyncio
import collections
import concurrent.futures
import glob
import json
import logging
import os
import signal
import socket
import sys
import time

from . import assist, config, loc, modem, nmea, qmi, xtra

log = logging.getLogger("gnss")

MAX_CLIENTS = 8
MAX_BACKLOG = 65536
TICK = 1
BLOCK_INTERVAL = 1
SLEEP_TIMEOUT = 4             # the phone does not wait longer for the receiver
ALIVE_TIMEOUT = 8             # ModemManager accepted the session, but the receiver says nothing
SILENCE_TIMEOUT = 30
DIRECT_SILENCE = 5
OWNER_INTERVAL = 5
HEAD_START = 1.5              # time and position may take this long before the start
HINT_INTERVAL = 15
HINT_PERIOD = 60
NETWORK_WAIT = 8
REQUEST_INTERVAL = 10
DAY = 86400
RETRIES = (2, 4, 8, 15, 30)
XTRA_TRIES = 3
ASSIST_TRIES = 3             # until the modem asks again

Paths = collections.namedtuple("Paths", "marker status position cache request sleep")


class Restart(Exception):
    """The session has to be set up again."""


def rfkill_blocked(root="/sys/class/rfkill"):
    for directory in glob.glob(os.path.join(root, "rfkill*")):
        try:
            values = []
            for name in ("type", "soft", "hard"):
                with open(os.path.join(directory, name), encoding="ascii") as file:
                    values.append(file.read().strip())
        except OSError:
            continue
        if values[0] == "gps" and "1" in values[1:]:
            return True
    return False


class Service:
    def __init__(self, settings, paths, bus, socket_factory=qmi.QrtrSocket, clock=None,
                 blocked=None, wall=time.time):
        self.settings, self.paths = settings, paths
        self.bus, self.socket_factory = bus, socket_factory
        self.clock = clock or assist.Clock()
        self.blocked = blocked or self._blocked
        self.wall = wall
        self.clients = set()
        self.hint = None
        self.store = assist.PositionStore(paths.position)
        self.stopping = asyncio.Event()
        self.changed = asyncio.Event()
        self.loc = None
        self.owner = None
        self.state = "idle"
        self.orbits = {}
        self.time_error = None
        self.engine = None
        self.skip_manager = False
        self.tried = collections.Counter()
        self.executor = concurrent.futures.ThreadPoolExecutor(1)
        self._status = None
        self._timer = None
        self._reset()

    def _reset(self):
        self.assembler = nmea.Assembler(self.send, self.settings.min_satellites, self._fix)
        self.satellites = nmea.Satellites()
        self.system_info = {}
        self.reports = collections.Counter()
        self.started = None
        self.first_fix = None
        self.last_data = None
        self.last_direct = None
        self.gone = asyncio.Event()
        self.time_due = self.position_due = True
        self.orbits_due = asyncio.Event()
        self.last_time = self.last_position = None
        self.failed = collections.Counter()
        self.positions_left = HINT_PERIOD // HINT_INTERVAL

    @staticmethod
    def now():
        return time.monotonic()

    def _blocked(self):
        """Why the receiver has to stay off, or None."""
        if os.path.exists(self.paths.sleep):
            return "the phone goes to sleep"
        if rfkill_blocked() or any(os.path.exists(p) for p in self.settings.block_files):
            return "location is switched off"
        return None

    # Clients

    async def client(self, reader, writer):
        if len(self.clients) >= MAX_CLIENTS:
            writer.close()
            return
        self.clients.add(writer)
        self.changed.set()
        try:
            while line := await reader.readline():
                hint = assist.parse_hint(line.decode("ascii", "replace"))
                if hint is not None:
                    self.hint = hint
                    self.position_due = True
        except (OSError, ValueError):
            pass
        finally:
            self.clients.discard(writer)
            self.changed.set()
            writer.close()

    def send(self, line):
        data = line.encode("ascii") + b"\r\n"
        for writer in list(self.clients):
            if writer.transport.get_write_buffer_size() > MAX_BACKLOG:
                writer.transport.abort()
                self.clients.discard(writer)
            else:
                writer.write(data)

    # Data from the receiver

    def _sentence(self, line):
        self.last_data = self.now()
        self.satellites.feed(line)
        self.assembler.feed(line, self.now())
        self._schedule()

    def _schedule(self):
        """Give an epoch out as soon as its time is over, independent of the tick."""
        deadline = self.assembler.next_deadline()
        if self._timer is None and deadline is not None:
            self._timer = asyncio.get_running_loop().call_later(
                max(deadline - self.now(), 0.001), self._flush)

    def _flush(self):
        self._timer = None
        self.assembler.flush(self.now())
        self._schedule()

    def _end_epochs(self):
        if self._timer is not None:
            self._timer.cancel()
            self._timer = None

    def _indication(self, message):
        if message.id == loc.NMEA:
            self.last_direct = self.now()
            self._sentence(loc.parse_nmea(message))
        elif message.id == loc.POSITION_REPORT:
            self.last_data = self.now()
            self.reports[loc.report_state(message)] += 1
            report = loc.parse_report(message)
            if report is not None:
                self.assembler.report(report, self.now())
        elif message.id == loc.SATELLITE_INFO:
            self.last_data = self.now()
            self.system_info = loc.parse_satellites(message)
        elif message.id == loc.ENGINE_STATE:
            self.engine = {1: "on", 2: "off"}.get(int.from_bytes(message.tlvs.get(1, b""), "little"))
        elif message.id == loc.TIME_REQUEST:
            self.time_due = True
        elif message.id == loc.POSITION_REQUEST:
            self.position_due = True
        elif message.id == loc.ORBITS_REQUEST:
            self.orbits_due.set()

    def _fix(self, report):
        if self.first_fix is None:
            self.first_fix = self.now()
            log.info("first position after %.1f s", self.first_fix - (self.started or self.first_fix))
        satellites = report.satellites
        if satellites is None or satellites < self.settings.min_satellites:
            return
        if report.utc_ms is not None:
            stamp = report.utc_ms / 1000
        elif self.clock.utc() is not None:
            stamp = self.wall()
        else:
            return
        try:
            self.store.save(report.latitude, report.longitude, stamp, self.now())
        except OSError as error:
            log.warning("position not stored: %s", error.strerror)

    # Life cycle

    async def run(self):
        """Returns when no client is left or when the service is stopped."""
        receiver, idle_since = None, self.now()
        try:
            while not self.stopping.is_set():
                off = await asyncio.to_thread(self.blocked)
                if self.clients:
                    idle_since = None
                elif idle_since is None:
                    idle_since = self.now()
                idle = None if idle_since is None else self.now() - idle_since
                if idle is not None and idle >= self.settings.linger:
                    break
                if off and receiver is not None:
                    log.info("receiver off: %s", off)
                    await self._cancel(receiver)
                    receiver = None
                if not off and receiver is None and self.clients:
                    receiver = asyncio.create_task(self._receiver())
                if receiver is not None and receiver.done():
                    receiver.result()
                if off:
                    self.state = "blocked"
                self._write_status()
                wait = BLOCK_INTERVAL
                if idle is not None:
                    wait = min(wait, max(self.settings.linger - idle, 0.01))
                self.changed.clear()
                try:
                    await asyncio.wait_for(self.changed.wait(), wait)
                except asyncio.TimeoutError:
                    pass
        finally:
            if receiver is not None:
                await self._cancel(receiver)
            self.state = "idle"
            self._write_status()
            for writer in list(self.clients):
                writer.close()
            self.executor.shutdown(wait=False)

    @staticmethod
    async def _cancel(*tasks):
        for task in tasks:
            task.cancel()
        await asyncio.gather(*tasks, return_exceptions=True)

    async def _block(self, function, *arguments):
        return await asyncio.get_running_loop().run_in_executor(self.executor, function, *arguments)

    async def _receiver(self):
        failures, reason = 0, None
        while True:
            self._reset()
            self.state = "starting"
            try:
                await self._session()
            except (Restart, qmi.QmiError, modem.ModemError) as error:
                if self.first_fix is not None:
                    failures = 0
                if str(error) != reason:
                    log.warning("receiver: %s", error)
                    reason = str(error)
            except Exception:
                log.exception("receiver")
            self.state = "waiting"
            if self.gone.is_set():
                self.skip_manager = False
                self.tried.clear()
            await asyncio.sleep(RETRIES[min(failures, len(RETRIES) - 1)])
            failures += 1

    async def _session(self):
        client = qmi.QmiClient(loc.SERVICE, self.settings.node, self._indication,
                               lambda: self.gone.set(), self.socket_factory)
        tasks, stop = [], None
        try:
            try:
                await client.connect()
                self.loc = loc.Loc(client)
                await self.loc.register()
            except qmi.QmiError as error:
                client.close()
                self.loc = None
                if self.settings.owner == "direct":
                    raise
                log.warning("no assistance: %s", error)
            if self.loc is not None:
                tasks.append(asyncio.create_task(self._assist()))
                await asyncio.wait(tasks, timeout=0.05)
                deadline = self.now() + HEAD_START
                while (self.time_due or self.position_due) and self.now() < deadline:
                    if tasks[0].done() or not self._pending_assistance():
                        break
                    await asyncio.sleep(0.05)

            session = None
            if self.settings.owner != "direct" and not self.skip_manager:
                session = modem.ManagedSession(self.bus, self.paths.marker)
                stop = lambda: self._block(session.stop)
                try:
                    await self._block(session.start)
                except modem.ModemError as error:
                    await self._stop(stop)
                    session = stop = None
                    if self.settings.owner == "modemmanager" or self.loc is None:
                        raise
                    log.info("ModemManager does not start the receiver (%s)", error)
            if session is None:
                if self.loc is None:
                    raise Restart("neither ModemManager nor the modem is available")
                stop = self.loc.stop
                await self.loc.start()
            self.owner = "direct" if session is None else "modemmanager"
            self.state = "running"
            self.started = self.now()
            log.info("receiver started, session of %s", self.owner)
            if self.loc is not None and self.settings.xtra:
                tasks.append(asyncio.create_task(self._orbits()))
            await self._watch(session, tasks)
        finally:
            self._end_epochs()
            await self._cancel(*tasks)
            if stop is not None:
                await asyncio.shield(asyncio.ensure_future(self._stop(stop)))
                log.info("receiver stopped")
            client.close()
            self._end_epochs()
            self.loc = self.owner = None

    async def _stop(self, stop):
        try:
            await stop()
        except (qmi.QmiError, modem.ModemError) as error:
            log.warning("receiver not stopped: %s", error)

    async def _watch(self, session, tasks):
        checked = self.now()
        while True:
            await asyncio.sleep(TICK)
            now = self.now()
            if self.gone.is_set():
                raise Restart("the modem restarted")
            for task in tasks:
                if task.done():
                    task.result()
            silent = now - (self.last_data or self.started)
            if session is not None:
                if self.last_direct is None or now - self.last_direct > DIRECT_SILENCE:
                    if self.last_direct is not None:
                        self.last_direct, session._seen = None, None
                    for line in await self._block(session.poll):
                        self._sentence(line)
                if now - checked >= OWNER_INTERVAL:
                    checked = now
                    if not await self._block(session.running):
                        raise Restart("another program switched the receiver off")
                if self.last_data is None and silent > ALIVE_TIMEOUT:
                    self.skip_manager = self.settings.owner == "auto"
                    raise Restart("no data in the session of ModemManager")
            if silent > SILENCE_TIMEOUT:
                raise Restart("no data from the receiver")

    # Assistance

    def _position(self):
        """(position, error) to inject now, or None."""
        utc = self.clock.utc()
        # A fix saved by this session must not become its own starting hint.
        if self.first_fix is not None:
            return None
        own = self.store.load()
        if own is not None and utc is None:
            own = own._replace(time=float("inf"))
        found = assist.best((own, self.hint), self.wall())
        waited = self.now() - self.began
        if found and found[1] > assist.NETWORK_ERROR and self.hint is None and waited < NETWORK_WAIT:
            return None
        return found

    def _pending_assistance(self):
        return (self.settings.time and self.time_due and self.clock.utc() is not None or
                self.settings.position and self.position_due and self._position() is not None)

    async def _assist(self):
        self.began = self.now()
        while True:
            now = self.now()
            if self.settings.time and self.time_due and (
                    self.last_time is None or now - self.last_time >= REQUEST_INTERVAL):
                await self._inject_time(now)
            if self.settings.position:
                if (self.first_fix is None and self.last_position is not None and self.positions_left and
                        now - self.began < HINT_PERIOD and now - self.last_position >= HINT_INTERVAL):
                    self.position_due = True
                if self.position_due and (self.last_position is None or
                                          now - self.last_position >= REQUEST_INTERVAL):
                    await self._inject_position(now)
            await asyncio.sleep(0.2 if now - self.began < NETWORK_WAIT else TICK)

    async def _inject_time(self, now):
        utc = self.clock.utc()
        if utc is None:
            return
        self.last_time = now
        try:
            if await self.loc.inject_time(self.clock.utc):
                self.time_due, self.time_error = False, utc[1]
                log.info("GNSS assistance time accepted, uncertainty %d ms", utc[1])
        except qmi.QmiGone:
            raise
        except qmi.QmiError as error:
            self._failure("time", error)

    async def _inject_position(self, now):
        found = self._position()
        if found is None:
            return
        self.last_position = now
        self.positions_left -= 1
        position, error = found
        try:
            await self.loc.inject_position(position.latitude, position.longitude, error)
            self.position_due = False
            log.info("GNSS assistance position accepted, uncertainty %d km", round(error / 1000))
        except qmi.QmiGone:
            raise
        except qmi.QmiError as failure:
            self._failure("position", failure)

    def _failure(self, kind, error):
        log.warning("GNSS assistance %s: %s", kind, error)
        self.failed[kind] += 1
        if self.failed[kind] >= ASSIST_TRIES:
            self.failed[kind] = 0
            if kind == "time":
                self.time_due = False
            else:
                self.position_due, self.positions_left = False, 0

    async def _orbits(self):
        """Keep the orbit data in the modem valid for at least another day."""
        requested, pause = None, 60
        while True:
            self.orbits_due.clear()
            delay = 5
            try:
                if self.clock.utc() is not None:
                    done = await self._inject_orbits()
                    if done:
                        delay = 3600
                    elif requested is None or self.now() - requested >= pause:
                        if requested is not None:
                            pause = min(pause * 2, 900)
                        requested = self.now()
                        await self._request_orbits()
            except qmi.QmiGone:
                raise
            except (qmi.QmiError, OSError) as error:
                log.warning("GNSS assistance XTRA: %s", error)
                delay = 30 if getattr(error, "code", 0) != qmi.ERROR_NOT_SUPPORTED else 3600
            try:
                await asyncio.wait_for(self.orbits_due.wait(), delay)
                await asyncio.sleep(REQUEST_INTERVAL)
            except asyncio.TimeoutError:
                pass

    def _valid(self, validity, margin):
        return validity is not None and validity[0] <= self.wall() + DAY / 24 and \
            validity[1] - self.wall() > margin

    def _note_validity(self, validity):
        self.orbits["valid-from"], self.orbits["valid-until"] = validity or (None, None)

    async def _inject_orbits(self):
        """True once the modem has orbit data for at least another day.

        Every run of the service hands the stored data over once, also when the
        modem still has valid ones: the confirmation belongs to this run.
        """
        before = await self.loc.orbits_validity()
        self._note_validity(before)
        stored = await asyncio.to_thread(xtra.read, self.paths.cache)
        if (stored is None or not 0 <= self.wall() - stored.fetched < xtra.MAX_AGE or
                before and before[0] - stored.fetched > DAY or
                self.tried[stored.digest] >= XTRA_TRIES):
            return bool(self.orbits.get("confirmed")) and self._valid(before, DAY)
        self.tried[stored.digest] += 1
        count = [0, 0]

        def progress(accepted, total):
            count[:] = accepted, total

        source = await self.loc.orbits_source()
        if source.max_file and len(stored.data) > source.max_file:
            raise qmi.QmiError("the file is larger than the modem allows")
        try:
            await self.loc.inject_xtra(stored.data, source.max_part, progress)
        except qmi.QmiGone:
            raise
        except qmi.QmiError as error:
            raise qmi.QmiError("rejected after %d of %d parts: %s" % (*count, error)) from None
        finally:
            self.orbits.update({"accepted": count[0], "total": count[1],
                                "fetched": stored.fetched, "source": stored.host, "confirmed": False})
        after = await self.loc.orbits_validity()
        self._note_validity(after)
        if not self._valid(after, 0) or before and after[1] < before[1]:
            raise qmi.QmiError("all parts taken, but the modem reports no valid orbit data")
        self.orbits["confirmed"] = True
        self.tried[stored.digest] = XTRA_TRIES
        log.info("GNSS assistance XTRA accepted=%d/%d", *count)
        return self._valid(after, DAY)

    async def _request_orbits(self):
        source = await self.loc.orbits_source()
        if not await asyncio.to_thread(xtra.request_download, self.paths.request, source.servers,
                                       self.settings.xtra_hosts, source.max_file):
            log.warning("GNSS assistance XTRA: the modem names no usable server")

    # Status

    def _write_status(self):
        systems = {}
        for name, counts in {**self.system_info, **self.satellites.visible}.items():
            systems.setdefault(name, {}).update(counts)
        for name, used in self.satellites.used.items():
            systems.setdefault(name, {})["used"] = used
        content = json.dumps({
            "state": self.state, "owner": self.owner, "engine": self.engine,
            "clients": len(self.clients), "fix": self.first_fix is not None,
            "time-to-first-fix": round(self.first_fix - self.started, 1)
            if self.first_fix is not None and self.started is not None else None,
            "clock-known": self.clock.uncertainty_ms() is not None,
            "time-uncertainty-ms": self.time_error, "systems": systems, "xtra": self.orbits,
            "epochs": {name: self.assembler.epochs[name]
                       for name in ("with-error", "without-error", "rejected", "no-fix")},
            "reasons": self.assembler.reasons, "values": self.assembler.values,
            "reports": self.reports}, indent=1, sort_keys=True).encode()
        if content == self._status:
            return
        self._status = content
        try:
            assist.write_atomic(self.paths.status, content, 0o644)
        except OSError as error:
            log.warning("status not written: %s", error.strerror)


def prepare_sleep(paths, timeout=SLEEP_TIMEOUT):
    """Keep the receiver off until the marker is gone; return once it is off.

    The modem would go on reporting every second and keep waking the phone.
    """
    assist.write_atomic(paths.sleep, b"", 0o644)
    end = time.monotonic() + timeout
    while time.monotonic() < end:
        try:
            with open(paths.status, encoding="ascii") as file:
                if json.load(file)["state"] in ("idle", "blocked"):
                    return True
        except FileNotFoundError:
            return True
        except (OSError, ValueError, KeyError):
            pass
        time.sleep(0.05)
    return False


def activated_socket():
    if os.environ.get("LISTEN_PID") != str(os.getpid()) or os.environ.get("LISTEN_FDS") != "1":
        raise SystemExit("start this service through its socket unit")
    return socket.socket(fileno=3)


async def serve(service, listener):
    loop = asyncio.get_running_loop()
    for number in (signal.SIGTERM, signal.SIGINT):
        loop.add_signal_handler(number, lambda: (service.stopping.set(), service.changed.set()))
    # The path belongs to the socket unit and stays.
    options = {"cleanup_socket": False} if sys.version_info >= (3, 13) else {}
    server = await asyncio.start_unix_server(service.client, sock=listener, limit=1024, **options)
    try:
        await service.run()
    finally:
        server.close()


def main():
    logging.basicConfig(level=logging.INFO, format="%(message)s", stream=sys.stdout)
    runtime, state = os.environ["RUNTIME_DIRECTORY"], os.environ.get("STATE_DIRECTORY", "")
    paths = Paths(os.path.join(runtime, "modemmanager-session"), os.path.join(runtime, "status.json"),
                  os.path.join(state, "position.json"), os.environ.get("XTRA_CACHE", ""),
                  os.path.join(runtime, "xtra-request"), os.path.join(runtime, "sleep"))
    if sys.argv[1:] == ["--sleep"]:
        if not prepare_sleep(paths):
            log.warning("the receiver is still on")
        return 0
    if sys.argv[1:] == ["--wake"]:
        if os.path.exists(paths.sleep):
            os.unlink(paths.sleep)
        return 0
    bus = modem.Bus()
    try:
        if modem.release(bus, paths.marker):
            log.info("switched off the receiver of an earlier run")
    except modem.ModemError as error:
        log.warning("receiver of an earlier run: %s", error)
    if sys.argv[1:] == ["--release"]:
        return 0
    settings = config.load()
    if not settings.enabled:
        return 0

    async def start():
        await serve(Service(settings, paths, bus), activated_socket())
    asyncio.run(start())
    return 0


if __name__ == "__main__":
    sys.exit(main())
