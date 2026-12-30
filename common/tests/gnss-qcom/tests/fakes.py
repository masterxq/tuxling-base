# SPDX-License-Identifier: GPL-2.0-or-later
"""A modem and a ModemManager that exist only in memory."""

import collections
import os
import struct
import types

from tuxling_gnss import loc, modem, nmea, qmi

NODE, PORT = 0, 77


class FakeModem:
    """Speaks QMI LOC to any number of clients."""

    def __init__(self):
        self.sockets = []
        self.requests = []
        self.present = True
        self.running = False
        self.registered = set()
        self.refuse = {}              # message id -> QMI error
        self.status = {}              # message id -> list of indication states
        self.indication_first = False
        self.silent_parts = set()
        self.validity = (0, 0)
        self.new_validity = None
        self.servers = ["https://path1.xtracloud.net/orbits.bin"]
        self.wrong_part_first = False

    def socket(self):
        sock = FakeSocket(self)
        self.sockets.append(sock)
        return sock

    def ids(self):
        return [m.id for _s, m in self.requests]

    def last(self, message_id):
        return [m for _s, m in self.requests if m.id == message_id][-1]

    def handle(self, sock, message):
        self.requests.append((sock, message))
        error = self.refuse.get(message.id, 0)
        response = qmi.encode(qmi.RESPONSE, message.transaction, message.id,
                              [(2, struct.pack("<HH", bool(error), error))])
        if error:
            sock.push(response)
            return
        indications = []
        if message.id == loc.REGISTER_EVENTS:
            self.registered.add(sock)
        elif message.id == loc.START:
            self.running = True
        elif message.id == loc.STOP:
            self.running = False
        else:
            states = self.status.get(message.id)
            status = states.pop(0) if states else 0
            tlvs = [(1, struct.pack("<I", status))]
            if message.id in (loc.INJECT_XTRA, loc.INJECT_ORBITS):
                number, = struct.unpack("<H", message.tlvs[3])
                if number in self.silent_parts:
                    sock.push(response)
                    return
                if self.wrong_part_first:
                    indications.append([(1, struct.pack("<I", 1)), (0x10, struct.pack("<H", number + 1))])
                tlvs.append((0x10, struct.pack("<H", number)))
                if status == 0 and message.tlvs[2] == message.tlvs[3] and self.new_validity:
                    self.validity = self.new_validity
            elif message.id == loc.ORBITS_VALIDITY:
                tlvs.append((0x10, struct.pack("<QH", *self.validity)))
            elif message.id == loc.ORBITS_SOURCE:
                names = b"".join(bytes([len(s)]) + s.encode() for s in self.servers)
                tlvs += [(0x10, struct.pack("<II", 200000, 1024)),
                         (0x11, bytes([len(self.servers)]) + names)]
            indications.append(tlvs)
        packets = [qmi.encode(qmi.INDICATION, 0, message.id, i) for i in indications]
        for packet in packets + [response] if self.indication_first else [response] + packets:
            sock.push(packet)

    def indicate(self, message_id, tlvs=()):
        for sock in self.registered:
            sock.push(qmi.encode(qmi.INDICATION, 0, message_id, tlvs))

    def restart(self):
        self.running = False
        for sock in list(self.sockets):
            sock.control(qmi.QRTR_TYPE_DEL_SERVER)
        self.registered.clear()


class FakeSocket:
    node = 1

    def __init__(self, modem_):
        self.modem = modem_
        self.queue = collections.deque()
        self.reader, self.writer = os.pipe()

    def fileno(self):
        return self.reader

    def push(self, data, address=(NODE, PORT)):
        self.queue.append((data, address))
        os.write(self.writer, b"x")

    def control(self, command):
        self.push(qmi.CTRL.pack(command, loc.SERVICE, 0, NODE, PORT), (1, qmi.QRTR_PORT_CTRL))

    def send(self, data, address):
        if address[1] == qmi.QRTR_PORT_CTRL:
            if self.modem.present:
                self.control(qmi.QRTR_TYPE_NEW_SERVER)
            return
        self.modem.handle(self, qmi.decode(data))

    def receive(self):
        if not self.queue:
            raise BlockingIOError
        os.read(self.reader, 1)
        return self.queue.popleft()

    def close(self):
        # Like the kernel: the modem ends the session of a client that is gone.
        if self in self.modem.sockets:
            self.modem.sockets.remove(self)
            self.modem.registered.discard(self)
            os.close(self.reader)
            os.close(self.writer)


class FakeBus:
    """ModemManager with one modem."""

    def __init__(self, capabilities=0xFF, enabled=0):
        self.path = "/org/freedesktop/ModemManager1/Modem/3"
        self.capabilities, self.enabled = capabilities, enabled
        self.signals = False
        self.setups = []
        self.failure = None
        self.present = True
        self.text = ""

    def modems(self):
        if not self.present:
            raise modem.ModemError("ModemManager is not running")
        return [self.path]

    def location(self, path):
        self.modems()
        return {"Capabilities": self.capabilities, "Enabled": self.enabled,
                "SignalsLocation": self.signals}

    def setup(self, path, sources, signals):
        if self.failure:
            raise modem.ModemError(self.failure)
        self.setups.append((sources, signals))
        self.enabled = sources

    def nmea(self, path):
        return self.text


class FakeClock:
    def __init__(self, wall, uncertainty=1000):
        self.wall, self.uncertainty = wall, uncertainty

    def uncertainty_ms(self):
        return self.uncertainty

    def utc(self):
        return None if self.uncertainty is None else (round(self.wall() * 1000), self.uncertainty)


def settings(**changes):
    values = dict(enabled=True, owner="auto", node=0, min_satellites=4, linger=0.2, block_files=[],
                  time=True, position=True, xtra=True, xtra_hosts=["xtracloud.net", "izatcloud.net"])
    values.update(changes)
    return types.SimpleNamespace(**values)


def gga(time="120000.00", quality=1, satellites=9, talker="GN"):
    return nmea.sentence("%sGGA,%s,5000.0000,N,00800.0000,E,%d,%02d,0.9,100.0,M,47.0,M,," %
                         (talker, time, quality, satellites))


def rmc(time="120000.00", status="A", talker="GN"):
    return nmea.sentence("%sRMC,%s,%s,5000.0000,N,00800.0000,E,0.0,,301226,,,A" % (talker, time, status))


def report(utc_ms=43200000, error=7.0, satellites=9, technology=1, status=0):
    tlvs = [(0x01, struct.pack("<I", status)), (0x02, b"\x01"),
            (0x10, struct.pack("<d", 50.0)), (0x11, struct.pack("<d", 8.0)),
            (0x12, struct.pack("<f", error)), (0x16, bytes([68])),
            (0x23, struct.pack("<I", technology)), (0x25, struct.pack("<Q", utc_ms))]
    if satellites is not None:
        tlvs.append((0x2C, bytes([satellites]) + struct.pack("<%dH" % satellites, *range(satellites))))
    return tlvs
