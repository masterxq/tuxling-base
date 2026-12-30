# SPDX-License-Identifier: GPL-2.0-or-later
"""Receiver session owned by ModemManager.

Setup() of ModemManager sets the complete set of sources. Sources of others stay
as they are, and only the source that this service added is taken away again.
All calls block; the service makes them in a thread of their own.
"""

import json
import os

NAME = "org.freedesktop.ModemManager1"
PATH = "/org/freedesktop/ModemManager1"
MODEM = NAME + ".Modem"
LOCATION = NAME + ".Modem.Location"
PROPERTIES = "org.freedesktop.DBus.Properties"
SOURCE_GPS_NMEA = 1 << 2
TIMEOUT = 15


class ModemError(Exception):
    pass


class Bus:
    """D-Bus calls to ModemManager; replaced in the tests."""

    def __init__(self):
        import dbus
        self._dbus = dbus
        self._bus = None

    def _call(self, path, interface, method, *arguments):
        try:
            if self._bus is None:
                self._bus = self._dbus.SystemBus(private=True)
            # Without ModemManager running there is nothing to ask; do not start it.
            if not self._bus.name_has_owner(NAME):
                raise ModemError("ModemManager is not running")
            proxy = self._bus.get_object(NAME, path, introspect=False)
            return proxy.get_dbus_method(method, interface)(*arguments, timeout=TIMEOUT)
        except self._dbus.DBusException as error:
            if self._bus is not None and not self._bus.get_is_connected():
                self._bus = None
            raise ModemError(error.get_dbus_name() or "D-Bus error") from None

    def modems(self):
        """Paths of the modems that have the location interface, oldest first."""
        objects = self._call(PATH, "org.freedesktop.DBus.ObjectManager", "GetManagedObjects")
        paths = [str(p) for p, interfaces in objects.items() if LOCATION in interfaces]
        return sorted(paths, key=lambda p: int(p.rsplit("/", 1)[1]))

    def location(self, path):
        return self._call(path, PROPERTIES, "GetAll", LOCATION)

    def setup(self, path, sources, signals):
        self._call(path, LOCATION, "Setup", self._dbus.UInt32(sources), self._dbus.Boolean(signals))

    def nmea(self, path):
        return str(self._call(path, LOCATION, "GetLocation").get(SOURCE_GPS_NMEA, ""))


class ManagedSession:
    def __init__(self, bus, marker):
        self.bus = bus
        self.marker = marker
        self.path = None
        self._added = False
        self._seen = None

    def start(self):
        for path in self.bus.modems():
            state = self.bus.location(path)
            if int(state.get("Capabilities", 0)) & SOURCE_GPS_NMEA:
                break
        else:
            raise ModemError("no modem with a GNSS receiver")
        self.path, self._seen = path, None
        enabled = int(state.get("Enabled", 0))
        if enabled & SOURCE_GPS_NMEA:
            return
        # The marker comes first: after a crash the receiver must not stay on.
        with open(self.marker, "w", encoding="ascii") as file:
            json.dump({"path": path}, file)
        self._added = True
        self.bus.setup(path, enabled | SOURCE_GPS_NMEA, bool(state.get("SignalsLocation", False)))

    def running(self):
        """False once somebody else switched the source off."""
        return bool(int(self.bus.location(self.path).get("Enabled", 0)) & SOURCE_GPS_NMEA)

    def poll(self):
        """Sentences that are new since the last call.

        ModemManager keeps the last sentence of every type, so the first answer
        can hold old ones and only serves as the reference.
        """
        lines = [l.strip() for l in self.bus.nmea(self.path).splitlines() if l.strip()]
        seen, self._seen = self._seen, set(lines)
        return [] if seen is None else [l for l in lines if l not in seen]

    def stop(self):
        if self._added and self.path is not None:
            state = self.bus.location(self.path)
            enabled = int(state.get("Enabled", 0))
            if enabled & SOURCE_GPS_NMEA:
                self.bus.setup(self.path, enabled & ~SOURCE_GPS_NMEA,
                               bool(state.get("SignalsLocation", False)))
        self._added = False
        self.path = None
        if os.path.exists(self.marker):
            os.unlink(self.marker)


def release(bus, marker):
    """Switch off what a crashed service left switched on."""
    try:
        with open(marker, encoding="ascii") as file:
            path = json.load(file)["path"]
    except FileNotFoundError:
        return False
    except (OSError, ValueError, KeyError):
        path = None
    session = ManagedSession(bus, marker)
    if path in bus.modems():
        session.path, session._added = path, True
    session.stop()
    return True
