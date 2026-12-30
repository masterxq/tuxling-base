# SPDX-License-Identifier: GPL-2.0-or-later
"""QMI messages and the QRTR socket that carries them."""

import asyncio
import collections
import errno
import os
import socket
import struct

AF_QIPCRTR = getattr(socket, "AF_QIPCRTR", 42)
QRTR_PORT_CTRL = 0xFFFFFFFE
QRTR_TYPE_NEW_SERVER = 4
QRTR_TYPE_DEL_SERVER = 5
QRTR_TYPE_NEW_LOOKUP = 10

REQUEST = 0
RESPONSE = 2
INDICATION = 4

ERROR_INVALID_COMMAND = 71
ERROR_NOT_SUPPORTED = 94

HEADER = struct.Struct("<BHHH")
CTRL = struct.Struct("<IIIII")

Message = collections.namedtuple("Message", "kind transaction id tlvs")


class QmiError(Exception):
    """The modem refused a request."""

    def __init__(self, text, code=0):
        super().__init__(text)
        self.code = code


class QmiGone(QmiError):
    """The service on the modem is not reachable (any more)."""


def encode(kind, transaction, message_id, tlvs):
    body = b"".join(struct.pack("<BH", t, len(v)) + v for t, v in tlvs)
    return HEADER.pack(kind, transaction, message_id, len(body)) + body


def decode(data):
    """Return a Message, or None if the data is damaged."""
    if len(data) < HEADER.size:
        return None
    kind, transaction, message_id, length = HEADER.unpack_from(data)
    body = data[HEADER.size:]
    if kind not in (REQUEST, RESPONSE, INDICATION) or length != len(body):
        return None
    tlvs, at = {}, 0
    while at < length:
        if at + 3 > length:
            return None
        tag, size = struct.unpack_from("<BH", body, at)
        at += 3
        if at + size > length:
            return None
        tlvs[tag] = body[at:at + size]
        at += size
    return Message(kind, transaction, message_id, tlvs)


class QrtrSocket:
    """Datagram socket; the only part that a test has to replace."""

    def __init__(self):
        self._sock = socket.socket(AF_QIPCRTR, socket.SOCK_DGRAM)
        self._sock.setblocking(False)
        self.node = self._sock.getsockname()[0]

    def fileno(self):
        return self._sock.fileno()

    def send(self, data, address):
        self._sock.sendto(data, address)

    def receive(self):
        return self._sock.recvfrom(65536)

    def close(self):
        self._sock.close()


class QmiClient:
    """Client of one QMI service on one QRTR node.

    on_indication(message) gets every indication, on_gone() is called when the
    service disappears, for example because the modem restarts.
    """

    def __init__(self, service, node, on_indication, on_gone, socket_factory=QrtrSocket):
        self.service = service
        self.node = node
        self.on_indication = on_indication
        self.on_gone = on_gone
        self._factory = socket_factory
        self._sock = None
        self._address = None
        self._found = asyncio.Event()
        self._transaction = 0
        self._pending = {}
        self._waiters = []

    @property
    def connected(self):
        return self._address is not None

    async def connect(self, timeout=5):
        self.close()
        loop = asyncio.get_running_loop()
        self._found.clear()
        try:
            self._sock = self._factory()
            loop.add_reader(self._sock.fileno(), self._readable)
            lookup = CTRL.pack(QRTR_TYPE_NEW_LOOKUP, self.service, 0, 0, 0)
            self._sock.send(lookup, (self._sock.node, QRTR_PORT_CTRL))
            await asyncio.wait_for(self._found.wait(), timeout)
        except asyncio.TimeoutError:
            self.close()
            raise QmiGone("QMI service %d not found on node %d" % (self.service, self.node)) from None
        except OSError as error:
            self.close()
            raise QmiGone("QRTR: %s" % error.strerror) from None

    def close(self):
        if self._sock is not None:
            asyncio.get_running_loop().remove_reader(self._sock.fileno())
            self._sock.close()
        self._sock = None
        self._address = None
        gone = QmiGone("connection to the modem closed")
        for future in list(self._pending.values()) + [w[2] for w in self._waiters]:
            if not future.done():
                future.set_exception(gone)
                future.exception()
        self._pending.clear()
        self._waiters.clear()

    def _lost(self):
        self.close()
        self.on_gone()

    def _readable(self):
        # Bounded, so that a stream of indications cannot starve the loop.
        for _ in range(64):
            if self._sock is None:
                return
            try:
                data, address = self._sock.receive()
            except (BlockingIOError, InterruptedError):
                return
            except OSError:
                self._lost()
                return
            if address[1] == QRTR_PORT_CTRL:
                self._control(data)
            elif address == self._address:
                self._message(data)

    def _control(self, data):
        if len(data) < CTRL.size:
            return
        command, service, _instance, node, port = CTRL.unpack_from(data)
        if service != self.service or node != self.node:
            return
        if command == QRTR_TYPE_NEW_SERVER and self._address is None:
            self._address = (node, port)
            self._found.set()
        elif command == QRTR_TYPE_DEL_SERVER and self._address == (node, port):
            self._lost()

    def _message(self, data):
        message = decode(data)
        if message is None:
            return
        if message.kind == RESPONSE:
            future = self._pending.pop(message.transaction, None)
            if future is not None and not future.done():
                future.set_result(message)
        elif message.kind == INDICATION:
            for waiter in list(self._waiters):
                message_id, accept, future = waiter
                if message_id == message.id and not future.done() and accept(message):
                    future.set_result(message)
            self.on_indication(message)

    async def request(self, message_id, tlvs=(), timeout=5):
        """Send a request; return the response or raise QmiError."""
        if self._address is None:
            raise QmiGone("no connection to the modem")
        self._transaction = self._transaction % 0xFFFF + 1
        transaction = self._transaction
        future = asyncio.get_running_loop().create_future()
        self._pending[transaction] = future
        try:
            self._sock.send(encode(REQUEST, transaction, message_id, tlvs), self._address)
            response = await asyncio.wait_for(future, timeout)
        except asyncio.TimeoutError:
            raise QmiError("no response to message 0x%04x" % message_id) from None
        except OSError as error:
            if error.errno in (errno.EAGAIN, errno.ENOBUFS):
                raise QmiError("QRTR: %s" % os.strerror(error.errno)) from None
            self._lost()
            raise QmiGone("QRTR: %s" % os.strerror(error.errno or 0)) from None
        finally:
            self._pending.pop(transaction, None)
        result = response.tlvs.get(2, b"")
        if len(result) < 4:
            raise QmiError("response to message 0x%04x without a result" % message_id)
        failed, code = struct.unpack_from("<HH", result)
        if failed:
            raise QmiError("message 0x%04x refused, error %d" % (message_id, code), code)
        return response

    async def request_indication(self, message_id, tlvs=(), accept=lambda message: True, timeout=10):
        """Send a request whose outcome is an indication with the same id.

        The wait starts before the request: the indication can be earlier than
        the response.
        """
        future = asyncio.get_running_loop().create_future()
        waiter = (message_id, accept, future)
        self._waiters.append(waiter)
        try:
            await self.request(message_id, tlvs)
            return await asyncio.wait_for(future, timeout)
        except asyncio.TimeoutError:
            raise QmiError("no indication for message 0x%04x" % message_id) from None
        finally:
            if waiter in self._waiters:
                self._waiters.remove(waiter)
