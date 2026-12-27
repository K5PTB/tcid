# tciclient.py - a small TCI client for the tests: standard library only
#
# Part of tcid, a TCI server for radios supported by Hamlib.
# SPDX-License-Identifier: GPL-2.0-or-later

import base64
import os
import select
import socket
import struct
import time


class Closed(Exception):
    pass


class Refused(Exception):
    pass


class Header:
    FIELDS = ("receiver", "rate", "format", "codec", "crc", "length", "type",
              "channels", "count")

    def __init__(self, data):
        for name, value in zip(self.FIELDS, struct.unpack("<9I", data[:36])):
            setattr(self, name, value)


class TciClient:
    """Speaks WebSocket by hand, so that a test can also misbehave."""

    def __init__(self, port, host="127.0.0.1", origin=None, greet=True,
                 host_header=None):
        self.sock = socket.create_connection((host, port), timeout=5)
        self.buf = b""
        self.text = ""
        self.log = []           # every command received, in order
        self.answer_pings = True
        self.pings = 0
        self.frames = []        # every binary message: (time, header, data)
        self.on_chrono = None   # called with the header of each TX_CHRONO
        lines = [
            "GET / HTTP/1.1",
            "Host: %s" % (host_header or "%s:%d" % (host, port)),
            "Upgrade: websocket",
            "Connection: Upgrade",
            "Sec-WebSocket-Key: "
            + base64.b64encode(os.urandom(16)).decode(),
            "Sec-WebSocket-Version: 13",
        ]
        if origin is not None:
            lines.append("Origin: " + origin)
        self.sock.sendall(("\r\n".join(lines) + "\r\n\r\n").encode())
        head = b""
        while b"\r\n\r\n" not in head:
            data = self.sock.recv(4096)
            if not data:
                raise Refused(head.decode(errors="replace"))
            head += data
        head, self.buf = head.split(b"\r\n\r\n", 1)
        if b" 101 " not in head.split(b"\r\n")[0]:
            raise Refused(head.split(b"\r\n")[0].decode())
        if greet:
            self.wait("ready")

    def _frame(self, opcode, payload, fin=True):
        mask = os.urandom(4)
        n = len(payload)
        head = bytes([(0x80 if fin else 0) | opcode])
        if n < 126:
            head += bytes([0x80 | n])
        elif n < 65536:
            head += bytes([0x80 | 126]) + struct.pack(">H", n)
        else:
            head += bytes([0x80 | 127]) + struct.pack(">Q", n)
        body = bytes(b ^ mask[i % 4] for i, b in enumerate(payload))
        self.sock.sendall(head + mask + body)

    def send(self, text):
        self._frame(1, text.encode())

    def send_split(self, first, second):
        """One message in two fragments."""
        self._frame(1, first.encode(), fin=False)
        self._frame(0, second.encode())

    def send_binary(self, data):
        self._frame(2, data)

    def send_audio(self, h, samples):
        """Answers a TX_CHRONO with float32 samples."""
        self.send_binary(struct.pack("<9I", h.receiver, h.rate, 3, 0, 0,
                                     len(samples), 2, h.channels, 0)
                         + bytes(28)
                         + struct.pack("<%df" % len(samples), *samples))

    def _pump(self, timeout):
        """Reads what is there. False if nothing came in time."""
        if self._parse():
            return True
        ready, _, _ = select.select([self.sock], [], [], max(0, timeout))
        if not ready:
            return False
        data = self.sock.recv(65536)
        if not data:
            raise Closed()
        self.buf += data
        self._parse()
        return True

    def _parse(self):
        """Takes whole frames from the buffer. True if there were any."""
        found = False
        while True:
            if len(self.buf) < 2:
                break
            opcode = self.buf[0] & 15
            n = self.buf[1] & 127
            at = 2
            if n == 126:
                if len(self.buf) < 4:
                    break
                n = struct.unpack(">H", self.buf[2:4])[0]
                at = 4
            elif n == 127:
                if len(self.buf) < 10:
                    break
                n = struct.unpack(">Q", self.buf[2:10])[0]
                at = 10
            if len(self.buf) < at + n:
                break
            payload = self.buf[at:at + n]
            self.buf = self.buf[at + n:]
            found = True
            if opcode in (0, 1):
                self.text += payload.decode()
                parts = self.text.split(";")
                self.text = parts.pop()
                self.log += parts
            elif opcode == 2:
                h = Header(payload)
                self.frames.append((time.monotonic(), h, payload[64:]))
                if h.type == 3 and self.on_chrono:
                    self.on_chrono(h)
            elif opcode == 8:
                raise Closed()
            elif opcode == 9:
                self.pings += 1
                if self.answer_pings:
                    self._frame(10, payload)
        return found

    def run(self, seconds):
        """Keeps reading for a while."""
        end = time.monotonic() + seconds
        while time.monotonic() < end:
            self._pump(end - time.monotonic())

    def wait(self, command, timeout=3.0, start=0):
        """Waits for exactly this command, from log position `start` on."""
        end = time.monotonic() + timeout
        while True:
            if command in self.log[start:]:
                return
            left = end - time.monotonic()
            if left <= 0:
                raise AssertionError("no %r; got %r"
                                     % (command, self.log[start:][-40:]))
            self._pump(left)

    def ask(self, text, expect, timeout=3.0):
        """Sends, then waits for an answer that comes after it."""
        start = len(self.log)
        self.send(text)
        self.wait(expect, timeout, start)

    def silent(self, text, seconds=0.4, about=None):
        """Sends, and returns what comes back that mentions `about`."""
        self.run(0.05)
        start = len(self.log)
        self.send(text)
        self.run(seconds)
        name = about or text.split(":")[0].rstrip(";").lower()
        return [c for c in self.log[start:] if c.split(":")[0] == name]

    def last(self, name):
        found = [c for c in self.log if c.split(":")[0] == name]
        return found[-1] if found else None

    def drop(self):
        """Goes away without a WebSocket goodbye."""
        self.sock.close()
