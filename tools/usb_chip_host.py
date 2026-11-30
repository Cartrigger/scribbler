"""The board's end of the USB cable to a chip emulator (qemu/hw/arm/usb_chip_link.h), for tools
that speak to a chip alone: a small USB host that enumerates the chip's device as a computer
would and then carries bytes over its CDC-ACM data endpoints.

  cable = usb_chip_host.wrap(sock)     # sock: a connected socket to the chip emulator's first "serial"

gives `sock` back if nothing announces a USB port there within a second (a chip on a UART says
nothing by itself), else a UsbHost: an object with a socket's sendall / recv / settimeout, and
`device` (the device descriptor's fields), `strings`, `interfaces`, `log` (what was done).
"""
import socket, struct, time

NAK, VALID, STALL = 0, 1, 2

class UsbError(Exception):
    pass

class UsbHost:
    def __init__(self, sock, first=b''):
        self.s, self.inbuf = sock, bytearray(first)
        self.timeout = 0.05
        self.alive, self.gen = False, 0
        self.ep = {}                    # number -> [known, rx, tx, data]
        self.sent = {}
        self.rx = bytearray()           # bytes that came in on the bulk IN endpoint
        self.bulk_in = self.bulk_out = None
        self.mps0 = 8
        self.device, self.strings, self.interfaces, self.log = {}, {}, [], []

    # ---- the cable ----
    def _msg(self, kind, ep=0, body=b''):
        if kind != b'R':
            self.sent[ep] = (self.sent.get(ep, 0) + 1) & 0xffff
            self.ep[ep] = [False, NAK, NAK, b'']
        self.s.sendall(kind + bytes([ep]) + struct.pack('<H', len(body)) + body)

    def _pump(self, wait):
        """Take what has come within `wait` seconds (at least one look)."""
        end = time.time() + wait
        while True:
            self.s.settimeout(max(0.0005, min(0.02, end - time.time())))
            try:
                data = self.s.recv(4096)
                if not data:
                    raise UsbError('the chip\'s emulator closed the cable')
                self.inbuf += data
            except socket.timeout:
                pass
            while len(self.inbuf) >= 4:
                n = self.inbuf[2] | self.inbuf[3] << 8
                if len(self.inbuf) < 4 + n:
                    break
                kind, ep, body = bytes(self.inbuf[0:1]), self.inbuf[1], bytes(self.inbuf[4:4 + n])
                del self.inbuf[:4 + n]
                if kind == b'A':
                    self.alive = True
                elif kind == b'D':
                    self.alive = False
                elif kind == b'E' and n >= 5 and body[0] == self.gen and (body[1] | body[2] << 8) == self.sent.get(ep, 0):
                    self.ep[ep] = [True, body[3], body[4], body[5:]]
            self._bulk()
            if time.time() >= end:
                return

    def _bulk(self):
        e = self.ep.get(self.bulk_in)
        if e and e[0] and e[2] == VALID:
            self.rx += e[3]
            self._msg(b'I', self.bulk_in)

    def _wait(self, ep, what, seconds=2.0):
        """Until endpoint `ep` says what an OUT (what=1) or an IN (2) gets, and it is not NAK."""
        end = time.time() + seconds
        while True:
            e = self.ep.get(ep)
            if e and e[0] and e[what] != NAK:
                return e
            if time.time() > end:
                raise UsbError('endpoint %d: no answer (%s)' % (ep, 'OUT' if what == 1 else 'IN'))
            self._pump(0.002)

    # ---- control transfers ----
    def control(self, rtype, request, value, index, length=0, data=b''):
        self._msg(b'S', 0, struct.pack('<BBHHH', rtype, request, value, index, length if rtype & 0x80 else len(data)))
        out = bytearray()
        if rtype & 0x80 and length:
            while True:
                e = self._wait(0, 2)
                if e[2] == STALL:
                    raise UsbError('request %02x %02x: stalled' % (rtype, request))
                pkt = e[3]
                if not out and request == 6 and value >> 8 == 1 and len(pkt) >= 8:
                    self.mps0 = pkt[7]
                out += pkt
                self._msg(b'I', 0)
                if len(pkt) < self.mps0 or len(out) >= length:
                    break
            if self._wait(0, 1)[1] == STALL:
                raise UsbError('request %02x %02x: status stalled' % (rtype, request))
            self._msg(b'O', 0)
        else:
            for at in range(0, len(data), self.mps0):
                if self._wait(0, 1)[1] == STALL:
                    raise UsbError('request %02x %02x: data stalled' % (rtype, request))
                self._msg(b'O', 0, data[at:at + self.mps0])
            if self._wait(0, 2)[2] == STALL:
                raise UsbError('request %02x %02x: stalled' % (rtype, request))
            self._msg(b'I', 0)
        self._pump(0.002)
        return bytes(out[:length])

    def string(self, n):
        if not n:
            return ''
        d = self.control(0x80, 6, 0x0300 | n, 0x0409, 255)
        return d[2:d[0]].decode('utf-16-le', 'replace')

    def reset(self):
        self.gen = (self.gen + 1) & 0xff
        self.ep, self.sent = {}, {}
        self._msg(b'R', 0, bytes([self.gen]))
        self._pump(0.05)                # a host waits before its first request

    def enumerate(self):
        end = time.time() + 5
        while not self.alive:
            if time.time() > end:
                raise UsbError('the chip never said its USB port is alive')
            self._pump(0.05)
        self.reset()
        d = self.control(0x80, 6, 0x0100, 0, 18)
        if len(d) < 18:
            raise UsbError('device descriptor: %d bytes' % len(d))
        (_, _, usb, cls, sub, proto, mps, vid, pid, rel, imf, ipr, iser, ncfg) = struct.unpack('<BBHBBBBHHHBBBB', d)
        self.device = {'usb': '%x.%02x' % (usb >> 8, usb & 0xff), 'class': cls, 'max_packet_0': mps, 'vendor': '%04x' % vid,
                       'product': '%04x' % pid, 'release': '%04x' % rel, 'configurations': ncfg}
        self.control(0x00, 5, 1, 0)     # SET_ADDRESS
        self._pump(0.01)
        self.strings = {'manufacturer': self.string(imf), 'product': self.string(ipr), 'serial': self.string(iser)}
        c = self.control(0x80, 6, 0x0200, 0, 9)
        c = self.control(0x80, 6, 0x0200, 0, struct.unpack('<H', c[2:4])[0])
        at, iface = 0, None
        while at + 2 <= len(c) and c[at]:
            ln, kind = c[at], c[at + 1]
            if kind == 4:
                iface = {'number': c[at + 2], 'class': c[at + 5], 'subclass': c[at + 6], 'protocol': c[at + 7], 'endpoints': []}
                self.interfaces.append(iface)
            elif kind == 5 and iface is not None:
                addr, attr, size = c[at + 2], c[at + 3], c[at + 4] | c[at + 5] << 8
                iface['endpoints'].append({'address': '%02x' % addr, 'type': ('control', 'iso', 'bulk', 'interrupt')[attr & 3], 'max_packet': size})
                if attr & 3 == 2:
                    if addr & 0x80:
                        self.bulk_in = addr & 15
                    else:
                        self.bulk_out = addr & 15
            at += ln
        if self.bulk_in is None or self.bulk_out is None:
            raise UsbError('no pair of bulk endpoints: not a CDC-ACM device')
        self.control(0x00, 9, c[5], 0)  # SET_CONFIGURATION
        # as the kernel's cdc-acm does on open: line coding (250000 8N1), DTR and RTS
        self.control(0x21, 0x20, 0, 0, data=struct.pack('<IBBB', 250000, 0, 0, 8))
        self.control(0x21, 0x22, 3, 0)
        self._pump(0.01)

    # ---- as a socket ----
    def settimeout(self, t):
        self.timeout = t

    def sendall(self, data):
        for at in range(0, len(data), 64):
            if self._wait(self.bulk_out, 1)[1] == STALL:
                raise UsbError('bulk OUT stalled')
            self._msg(b'O', self.bulk_out, bytes(data[at:at + 64]))
        self._pump(0)

    def recv(self, n):
        end = time.time() + (self.timeout or 0)
        while not self.rx:
            if time.time() >= end:
                raise socket.timeout()
            self._pump(0.001)
        out = bytes(self.rx[:n])
        del self.rx[:n]
        return out

def wrap(sock):
    sock.settimeout(1.0)
    try:
        first = sock.recv(4096)
    except socket.timeout:
        return sock
    if first[:1] not in (b'A', b'D') or first[1:4] != b'\0\0\0':
        return sock                     # (not expected: a chip on a UART speaks only when spoken to)
    h = UsbHost(sock, first)
    h.enumerate()
    return h
