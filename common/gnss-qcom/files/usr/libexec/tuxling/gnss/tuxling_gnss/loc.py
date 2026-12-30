# SPDX-License-Identifier: GPL-2.0-or-later
"""The QMI location service (LOC): the messages this service needs.

Nothing here changes a setting that the modem stores.
"""

import asyncio
import collections
import math
import struct

from . import qmi

SERVICE = 16

REGISTER_EVENTS = 0x21
START = 0x22
STOP = 0x23
POSITION_REPORT = 0x24
SATELLITE_INFO = 0x25
NMEA = 0x26
TIME_REQUEST = 0x28
ORBITS_REQUEST = 0x29
POSITION_REQUEST = 0x2A
ENGINE_STATE = 0x2B
INJECT_ORBITS = 0x35
ORBITS_SOURCE = 0x36
ORBITS_VALIDITY = 0x37
INJECT_TIME = 0x38
INJECT_POSITION = 0x39
INJECT_XTRA = 0xA7

EVENTS = (1 << 0 | 1 << 1 | 1 << 2 |   # position, satellites, NMEA
          1 << 4 | 1 << 5 | 1 << 6 |   # requests for time, orbits, position
          1 << 7)                      # engine state

STATUS_UNSUPPORTED = 2
STATUS_BUSY = 4

SESSION = 1
PERIODIC = 1
NO_INTERMEDIATE_REPORTS = 2
ORBITS_FORMAT_XTRA = 0

TECHNOLOGY_SATELLITE = 1 << 0
PART_SIZE = 1024
CONFIDENCE = 68
POSITION_SOURCE_OTHER = 6

SYSTEMS = {1: "GPS", 2: "Galileo", 3: "SBAS", 4: "BeiDou", 5: "GLONASS",
           6: "BeiDou", 7: "QZSS"}

Report = collections.namedtuple("Report", "utc_ms latitude longitude error satellites technology")
Source = collections.namedtuple("Source", "max_file max_part servers")


class LocStatus(qmi.QmiError):
    """An indication reported a failure."""


def _number(message, tag, layout, default=None):
    value = message.tlvs.get(tag, b"")
    return struct.unpack(layout, value)[0] if len(value) == struct.calcsize(layout) else default


def error_axes(message):
    """Error to the north and to the east in metres at 68 % confidence, or None."""
    minor, major, azimuth = (_number(message, t, "<f") for t in (0x13, 0x14, 0x15))
    circle = _number(message, 0x12, "<f")
    if None not in (minor, major, azimuth) and major > 0:
        angle = math.radians(azimuth)
        north = math.hypot(major * math.cos(angle), minor * math.sin(angle))
        east = math.hypot(major * math.sin(angle), minor * math.cos(angle))
    elif circle is not None:
        north = east = circle / math.sqrt(2)
    else:
        return None
    confidence = _number(message, 0x16, "<B", CONFIDENCE)
    if 0 < confidence < 100:
        scale = math.sqrt(math.log(1 - CONFIDENCE / 100) / math.log(1 - confidence / 100))
        north, east = north * scale, east * scale
    if not (math.isfinite(north) and math.isfinite(east) and north > 0 and east > 0):
        return None
    return north, east


def report_state(message):
    """Session status of a position report and what a Report would lack, for the status."""
    names = {0x10: "latitude", 0x11: "longitude", 0x12: "uncertainty", 0x25: "utc", 0x2C: "satellites"}
    missing = [name for tag, name in names.items() if tag not in message.tlvs]
    return "status=%s%s" % (_number(message, 0x01, "<I"),
                            " without " + ",".join(missing) if missing else "")


def parse_report(message):
    """Return the Report of a finished fix, otherwise None."""
    if _number(message, 0x01, "<I") != 0:
        return None
    latitude, longitude = _number(message, 0x10, "<d"), _number(message, 0x11, "<d")
    utc = _number(message, 0x25, "<Q")
    if latitude is None or longitude is None or utc is None:
        return None
    if not (abs(latitude) <= 90 and abs(longitude) <= 180):
        return None
    used = message.tlvs.get(0x2C)
    satellites = None
    if used and len(used) == 1 + 2 * used[0]:
        satellites = used[0]
    return Report(utc, latitude, longitude, error_axes(message), satellites,
                  _number(message, 0x23, "<I"))


def parse_satellites(message):
    """Per system the number of satellites in view and received."""
    data = message.tlvs.get(0x10, b"")
    element = struct.Struct("<IIHBIBfff")
    result = {}
    if not data or len(data) != 1 + data[0] * element.size:
        return result
    for index in range(data[0]):
        valid, system, *_rest, snr = element.unpack_from(data, 1 + index * element.size)
        if not valid & 1:
            continue
        entry = result.setdefault(SYSTEMS.get(system, "system-%d" % system), {"visible": 0, "received": 0})
        entry["visible"] += 1
        entry["received"] += bool(valid & 1 << 7 and snr > 0)
    return result


def parse_nmea(message):
    return message.tlvs.get(0x01, b"").decode("ascii", "replace").strip("\0\r\n ")


def parse_strings(data):
    """Array with 8 bit count of strings with 8 bit length; damaged data gives []."""
    result, at = [], 1
    for _ in range(data[0] if data else 0):
        if at >= len(data) or at + 1 + data[at] > len(data):
            return []
        result.append(data[at + 1:at + 1 + data[at]].decode("ascii", "replace"))
        at += 1 + data[at]
    return result


def _check(message):
    status = _number(message, 0x01, "<I")
    if status != 0:
        raise LocStatus("message 0x%04x failed, status %s" % (message.id, status), status or 1)
    return message


class Loc:
    """Requests to the location service."""

    def __init__(self, client, busy_delay=2):
        self.client = client
        self.busy_delay = busy_delay

    async def _call(self, message_id, tlvs=(), accept=lambda message: True):
        for attempt in range(5):
            try:
                return _check(await self.client.request_indication(message_id, tlvs, accept))
            except LocStatus as error:
                if error.code != STATUS_BUSY or attempt == 4:
                    raise
            await asyncio.sleep(self.busy_delay)

    async def register(self, events=EVENTS):
        await self.client.request(REGISTER_EVENTS, [(0x01, struct.pack("<Q", events))])

    async def start(self):
        await self.client.request(START, [
            (0x01, struct.pack("<B", SESSION)),
            (0x10, struct.pack("<I", PERIODIC)),
            (0x12, struct.pack("<I", NO_INTERMEDIATE_REPORTS)),
            (0x13, struct.pack("<I", 1000))])

    async def stop(self):
        await self.client.request(STOP, [(0x01, struct.pack("<B", SESSION))], timeout=3)

    async def inject_time(self, now):
        """now() returns (UTC in ms, uncertainty in ms) or None; it is asked right before each try."""
        for attempt in range(5):
            value = now()
            if value is None:
                return False
            try:
                _check(await self.client.request_indication(INJECT_TIME, [
                    (0x01, struct.pack("<Q", value[0])), (0x02, struct.pack("<I", value[1]))]))
                return True
            except LocStatus as error:
                if error.code != STATUS_BUSY or attempt == 4:
                    raise
            await asyncio.sleep(self.busy_delay)

    async def inject_position(self, latitude, longitude, uncertainty):
        await self._call(INJECT_POSITION, [
            (0x10, struct.pack("<d", latitude)), (0x11, struct.pack("<d", longitude)),
            (0x12, struct.pack("<f", uncertainty)), (0x13, struct.pack("<B", CONFIDENCE)),
            (0x1D, struct.pack("<I", POSITION_SOURCE_OTHER))])

    async def orbits_validity(self):
        """(start, end) of the orbit data in the modem as Unix time, or None."""
        data = (await self._call(ORBITS_VALIDITY)).tlvs.get(0x10, b"")
        if len(data) != 10:
            return None
        start, hours = struct.unpack("<QH", data)
        return (start, start + hours * 3600) if start and hours else None

    async def orbits_source(self):
        tlvs = (await self._call(ORBITS_SOURCE)).tlvs
        sizes = tlvs.get(0x10, b"")
        max_file, max_part = struct.unpack("<II", sizes) if len(sizes) == 8 else (0, 0)
        return Source(max_file, max_part, parse_strings(tlvs.get(0x11, b"")))

    async def inject_xtra(self, data, part_size=PART_SIZE, progress=lambda accepted, total: None):
        """Send the orbit data; progress() counts the parts the modem confirmed."""
        part_size = min(part_size or PART_SIZE, PART_SIZE)
        parts = [data[i:i + part_size] for i in range(0, len(data), part_size)]
        if not parts or len(parts) > 0xFFFF:
            raise ValueError("orbit data of unusable size")
        progress(0, len(parts))
        message_id = INJECT_XTRA
        for number, part in enumerate(parts, 1):
            try:
                await self._part(message_id, data, parts, number, part)
            except qmi.QmiError as error:
                unsupported = (error.code == STATUS_UNSUPPORTED if isinstance(error, LocStatus)
                               else error.code in (qmi.ERROR_NOT_SUPPORTED, qmi.ERROR_INVALID_COMMAND))
                if number != 1 or not unsupported:
                    raise
                message_id = INJECT_ORBITS
                await self._part(message_id, data, parts, number, part)
            progress(number, len(parts))

    async def _part(self, message_id, data, parts, number, part):
        tlvs = [(0x01, struct.pack("<I", len(data))), (0x02, struct.pack("<H", len(parts))),
                (0x03, struct.pack("<H", number)), (0x04, struct.pack("<H", len(part)) + part)]
        if message_id == INJECT_ORBITS:
            tlvs.append((0x10, struct.pack("<I", ORBITS_FORMAT_XTRA)))
        # An answer that names another part belongs to an earlier try.
        await self._call(message_id, tlvs, lambda m: _number(m, 0x10, "<H", number) == number)
