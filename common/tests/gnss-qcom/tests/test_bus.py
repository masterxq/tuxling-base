# SPDX-License-Identifier: GPL-2.0-or-later
"""The D-Bus calls against a private bus with a stand-in for ModemManager."""

import os
import shutil
import subprocess
import sys
import tempfile
import unittest

from tuxling_gnss import modem

SERVER = '''
import dbus, dbus.service, dbus.mainloop.glib
from gi.repository import GLib
dbus.mainloop.glib.DBusGMainLoop(set_as_default=True)
L = "org.freedesktop.ModemManager1.Modem.Location"
P = "/org/freedesktop/ModemManager1"
bus = dbus.SystemBus()
class Manager(dbus.service.Object):
    @dbus.service.method("org.freedesktop.DBus.ObjectManager", out_signature="a{oa{sa{sv}}}")
    def GetManagedObjects(self):
        return {P + "/Modem/10": {L: {}}, P + "/Modem/9": {L: {}}, P + "/Modem/1": {"x.y": {}}}
class Modem(dbus.service.Object):
    enabled = 1
    @dbus.service.method("org.freedesktop.DBus.Properties", in_signature="s", out_signature="a{sv}")
    def GetAll(self, name):
        return {"Capabilities": dbus.UInt32(7), "Enabled": dbus.UInt32(self.enabled), "SignalsLocation": False}
    @dbus.service.method(L, in_signature="ub")
    def Setup(self, sources, signals):
        if sources & 64:
            raise dbus.DBusException("no", name="org.freedesktop.ModemManager1.Error.Core.WrongState")
        self.enabled = sources
    @dbus.service.method(L, out_signature="a{uv}")
    def GetLocation(self):
        return {dbus.UInt32(4): "$A\\r\\n$B"} if self.enabled & 4 else {}
manager, device = Manager(bus, P), Modem(bus, P + "/Modem/9")
name = dbus.service.BusName("org.freedesktop.ModemManager1", bus)
print("ready", flush=True)
GLib.MainLoop().run()
'''


@unittest.skipUnless(shutil.which("dbus-daemon"), "needs dbus-daemon")
class BusTest(unittest.TestCase):
    def setUp(self):
        try:
            import dbus                      # noqa: F401
            from gi.repository import GLib   # noqa: F401
        except ImportError:
            self.skipTest("needs python3-dbus and python3-gi")
        self.daemon = subprocess.Popen(["dbus-daemon", "--session", "--nofork", "--print-address"],
                                       stdout=subprocess.PIPE, text=True)
        self.addCleanup(self.end, self.daemon)
        before = os.environ.get("DBUS_SYSTEM_BUS_ADDRESS")
        self.addCleanup(lambda: os.environ.pop("DBUS_SYSTEM_BUS_ADDRESS") if before is None
                        else os.environ.update(DBUS_SYSTEM_BUS_ADDRESS=before))
        os.environ["DBUS_SYSTEM_BUS_ADDRESS"] = self.daemon.stdout.readline().strip()

    @staticmethod
    def end(process):
        process.terminate()
        process.wait()
        process.stdout.close()

    def test_calls(self):
        bus = modem.Bus()
        with self.assertRaises(modem.ModemError):
            bus.modems()
        server = subprocess.Popen([sys.executable, "-c", SERVER], stdout=subprocess.PIPE, text=True)
        self.addCleanup(self.end, server)
        self.assertEqual(server.stdout.readline().strip(), "ready")
        path = modem.PATH + "/Modem/9"
        self.assertEqual(bus.modems(), [path, modem.PATH + "/Modem/10"])
        with tempfile.TemporaryDirectory() as directory:
            session = modem.ManagedSession(bus, os.path.join(directory, "marker"))
            session.start()
            self.assertEqual(session.path, path)
            self.assertTrue(session.running())
            self.assertEqual(session.poll(), [])
            self.assertEqual(bus.nmea(path), "$A\r\n$B")
            session.stop()
        self.assertEqual(int(bus.location(path)["Enabled"]), 1)
        with self.assertRaisesRegex(modem.ModemError, "WrongState"):
            bus.setup(path, 64, False)


if __name__ == "__main__":
    unittest.main()
