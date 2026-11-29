# bus485.py: the far end of the Hi's RS-485 line (UART5).  Writes down what passes (rs485.log) and
# answers for the motor drives as far as their protocol is known.
# A frame: f7, address, length (of what follows), a flag, the command, data, CRC-8 (polynomial 7) from the length on.
import socket, os, time, sys

def crc8(data):
    c = 0
    for b in data:
        c ^= b
        for _ in range(8):
            c = ((c << 1) ^ 7) & 0xff if c & 0x80 else (c << 1) & 0xff
    return c

def frame(addr, flag, cmd, data=b''):
    body = bytes([len(data) + 3, flag, cmd]) + data
    return bytes([0xf7, addr]) + body + bytes([crc8(body)])

MOTORS = (0x81, 0x82, 0x83)

def answer(addr, flag, cmd, data):
    """what a drive at this address says to a command; None: nothing"""
    if addr not in MOTORS:
        return None
    return frame(addr, 0, cmd, data)            # a first guess: the command back, flag 0

p = '/tmp/nocry-hi/rs485.sock'
if os.path.exists(p):
    os.unlink(p)
srv = socket.socket(socket.AF_UNIX); srv.bind(p); srv.listen(1)
log = open('/tmp/nocry-hi/rs485.log', 'a', buffering=1)
while True:
    c, _ = srv.accept(); t0 = time.time(); log.write('--- connected\n'); buf = b''
    while True:
        d = c.recv(4096)
        if not d:
            break
        buf += d
        while buf:
            if buf[0] != 0xf7:
                buf = buf[1:]; continue
            if len(buf) < 3 or len(buf) < 3 + buf[2]:
                break
            f, buf = buf[:3 + buf[2]], buf[3 + buf[2]:]
            ok = crc8(f[2:-1]) == f[-1]
            log.write('%8.3f > %s%s\n' % (time.time() - t0, f.hex(), '' if ok else '  (bad crc)'))
            r = answer(f[1], f[3], f[4], f[5:-1]) if ok and len(f) >= 6 else None
            if r:
                c.sendall(r); log.write('%8.3f < %s\n' % (time.time() - t0, r.hex()))
