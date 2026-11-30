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

STORE = '/tmp/nocry-hi/drives.json'          # what each drive keeps: {address: {parameter: hex}}
try:
    import json
    kept = json.load(open(STORE))
except Exception:
    kept = {}

# The boards' boot loaders, which the printer's /usr/bin/mcu_util_485 speaks to when it starts
# (~/nocry-work/src/hi-rs485-bootloader.md, from that program): "who is there" to a class of
# boards (motors fd, belts fc, RFID fb, filament box fe) is answered with kind, mode and a
# 12-byte serial; each is then given an address, asked its version and told to start its
# program.  Here: the two motors the tool looks for and the RFID board - the boards the
# printer's firmware carries programs for (fw/F018/motor, /rfid).  Which of the three motor
# programs a Hi's motors take is a guess; the version said is the file's, so nothing is written.
# No belt board, no filament box: those waits (2 s and 6 s) a printer without them has too.
BOOT = [  # class, kind, serial, version
    (0xfd, 2, b'MOTA' + bytes(7) + b'\x01', b'mot2_023_C30-mot2_002_071'),
    (0xfd, 2, b'MOTB' + bytes(7) + b'\x02', b'mot2_023_C30-mot2_002_071'),
    (0xfb, 4, b'RFID' + bytes(7) + b'\x03', b'rfd0_010_G21-rfd0_000_010'),
]
boot_addr = {}                               # address given -> index into BOOT

def boot(addr, cmd, data):
    """the boot loaders' answers: a list of frames (sent apart: the tool keeps one at a time)"""
    if cmd == 0xa1:
        boot_addr.clear()
        return [frame(addr, 0, 0xa1, bytes([k, 1]) + u) for c, k, u, v in BOOT if c == addr]
    if cmd == 0xa0 and len(data) >= 13:
        for i, (c, k, u, v) in enumerate(BOOT):
            if c == addr and u == data[1:13]:
                boot_addr[data[0]] = i
                return [frame(data[0], 0, 0xa0, bytes([k, 1]) + u)]
        return []
    if cmd == 0xf0 and addr in boot_addr and data:
        c, k, u, v = BOOT[boot_addr[addr]]
        if data[0] == 0:
            return [frame(addr, 0, 0xf0, v)]
        if data[0] == 3:
            return [frame(addr, 0, 0xf0, b'\x04')]
        if data[0] == 2:
            del boot_addr[addr]              # its program runs: from now on it answers as a drive (below)
            return [frame(addr, 0, 0xf0, b'\x75')]
        return [frame(addr, 0, 0xf0, b'\x21')]     # a new program: not taken
    return None

def answer(addr, flag, cmd, data):
    """what a drive at this address says to a command; None: nothing"""
    if addr not in MOTORS:
        return None
    if cmd == 0x06 and len(data) >= 2:      # a parameter: 01 number value = keep it, 02 number = what is it
        mine = kept.setdefault('%02x' % addr, {})
        if data[0] == 1:
            mine['%02x' % data[1]] = data[2:].hex()
            json.dump(kept, open(STORE, 'w'), indent=1, sort_keys=True)
        elif data[0] == 2:
            value = mine.get('%02x' % data[1])
            if value is None:
                # not known yet: answered as the file "unknown" says, to find out what Klipper takes
                # ("" nothing, "0000" two bytes, "00000000" four ...)
                try:
                    value = open('/tmp/nocry-hi/unknown').read().strip()
                except OSError:
                    value = ''
            return frame(addr, 0, cmd, data[:2] + bytes.fromhex(value))
    return frame(addr, 0, cmd, data)        # everything else: the command back, flag 0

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
            if not ok or len(f) < 6:
                continue
            rs = boot(f[1], f[4], f[5:-1])
            if rs is None:
                r = answer(f[1], f[3], f[4], f[5:-1])
                rs = [r] if r else []
            for i, r in enumerate(rs):
                if i:
                    time.sleep(0.06)
                c.sendall(r); log.write('%8.3f < %s\n' % (time.time() - t0, r.hex()))
