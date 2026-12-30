# SPDX-License-Identifier: GPL-2.0-or-later
"""Assistance: time and rough position with an honest uncertainty."""

import collections
import ctypes
import json
import math
import os
import tempfile
import time

TIME_ERROR = 5
STA_UNSYNC = 0x40
SYNC_STAMP = "/run/systemd/timesync/synchronized"
DRIFT = 200e-6                # assumed upper limit of the drift of the clock without a reference
MIN_TIME_ERROR_MS = 1000

OWN_ERROR = 2000              # metres
NETWORK_ERROR = 10000
SPEED = 30                    # metres per second the phone may have moved since
MAX_ERROR = 200000


class _Timex(ctypes.Structure):
    _fields_ = [("modes", ctypes.c_uint), ("offset", ctypes.c_long), ("freq", ctypes.c_long),
                ("maxerror", ctypes.c_long), ("esterror", ctypes.c_long), ("status", ctypes.c_int),
                ("constant", ctypes.c_long), ("precision", ctypes.c_long),
                ("tolerance", ctypes.c_long), ("time", ctypes.c_long * 2), ("tick", ctypes.c_long),
                ("reserve", ctypes.c_long * 32)]


def kernel_clock():
    """(synchronised, maximum error in seconds) as the kernel reports it."""
    timex = _Timex()
    state = ctypes.CDLL(None, use_errno=True).adjtimex(ctypes.byref(timex))
    return state not in (-1, TIME_ERROR) and not timex.status & STA_UNSYNC, timex.maxerror / 1e6


class Clock:
    """UTC, but only while it goes back to a time server since the last boot."""

    def __init__(self, kernel=kernel_clock, wall=time.time, stamp=SYNC_STAMP):
        self._kernel, self._wall, self._stamp = kernel, wall, stamp

    def uncertainty_ms(self):
        synchronised, error = self._kernel()
        if not synchronised:
            # Offline for long: the clock runs on, its error grows with the age of the last synchronisation.
            try:
                age = self._wall() - os.stat(self._stamp).st_mtime
            except OSError:
                return None
            if age < 0:
                return None
            error = age * DRIFT
        return MIN_TIME_ERROR_MS + math.ceil(max(error, 0) * 1000)

    def utc(self):
        """(ms, uncertainty in ms), or None while the time is not known."""
        uncertainty = self.uncertainty_ms()
        return None if uncertainty is None else (round(self._wall() * 1000), uncertainty)


Position = collections.namedtuple("Position", "latitude longitude time error")


def parse_hint(line):
    """HINT <latitude * 1e6> <longitude * 1e6> <Unix time> <accuracy in m>; None if damaged."""
    words = line.split()
    if len(words) != 5 or words[0] != "HINT":
        return None
    try:
        latitude, longitude, stamp, error = (int(w) for w in words[1:])
    except ValueError:
        return None
    if abs(latitude) > 90e6 or abs(longitude) > 180e6 or stamp <= 0 or error < 0:
        return None
    return Position(latitude / 1e6, longitude / 1e6, stamp, max(error, NETWORK_ERROR))


def grown_error(position, now):
    age = now - position.time
    if age < 0:
        return MAX_ERROR
    return min(position.error + age * SPEED, MAX_ERROR)


def best(positions, now):
    """(position, error now) with the smallest error, or None."""
    rated = [(grown_error(p, now), p) for p in positions if p is not None]
    if not rated:
        return None
    error, position = min(rated, key=lambda r: r[0])
    return position, error


class PositionStore:
    """Last own fix; the file is readable for the service only."""

    def __init__(self, path, interval=60):
        self.path, self.interval = path, interval
        self._written = None

    def load(self):
        try:
            with open(self.path, encoding="ascii") as file:
                data = json.load(file)
            position = Position(float(data["latitude"]), float(data["longitude"]),
                                float(data["time"]), float(OWN_ERROR))
        except (OSError, ValueError, KeyError, TypeError):
            return None
        valid = abs(position.latitude) <= 90 and abs(position.longitude) <= 180 and position.time > 0
        return position if valid else None

    def save(self, latitude, longitude, stamp, monotonic):
        if self._written is not None and monotonic - self._written < self.interval:
            return
        self._written = monotonic
        write_atomic(self.path, json.dumps(
            {"latitude": latitude, "longitude": longitude, "time": stamp}).encode(), 0o600)


def write_atomic(path, data, mode):
    descriptor, temporary = tempfile.mkstemp(dir=os.path.dirname(path), prefix=".new-")
    try:
        with os.fdopen(descriptor, "wb") as file:
            os.fchmod(file.fileno(), mode)
            file.write(data)
            file.flush()
            os.fsync(file.fileno())
        os.replace(temporary, path)
    except BaseException:
        os.unlink(temporary)
        raise
