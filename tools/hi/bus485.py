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

MOTORS = (0x81, 0x82)

STORE = '/tmp/scribbler-hi/drives.json'          # what each drive keeps: {address: {parameter: hex}}
try:
    import json
    kept = json.load(open(STORE))
except Exception:
    kept = {}

# The boards' boot loaders, which the printer's /usr/bin/mcu_util_485 speaks to when it starts
# (~/scribbler-work/src/hi-rs485-bootloader.md, from that program): "who is there" to a class of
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

# The closed-loop motors' own program, which Klipper speaks to (addresses 0x81 x, 0x82 y).
# From ~/scribbler-work/src/hi-motor-protocol.md (Creality's motor_control_wrapper, decompiled): an
# answer has the same address and command and carries the answer only - never the question
# again: Klipper takes the first frame with that address and command for the answer, and an
# echo was read as faults (0c 0b back = "encoder jump, encoder read error, over-current").
#   06 02 NN        read parameter NN: its value, 2 or 4 bytes by its kind
#   06 01 NN value  write: the value now kept      06 03  save: 01
#   0c 0b           faults and warnings, 4 bytes each: none      0c 05  clear them
#   11 DD           what the "stall" line says (1 end of travel, 2 protection): taken, said back
#   0e 02           its address      0f DD  versions      05 04  enable state      08 DD  a value
# The parameters and their kinds are the file motor-params.json (from that description; the
# values a drive starts with are those the printer's configuration wants, so nothing is written).
import struct
PARAMS = json.load(open(os.path.join(os.path.dirname(os.path.abspath(__file__)), 'motor-params.json')))
FORMAT = {'uint16_t': '<H', 'int16_t': '<h', 'float': '<f', 'uint32_t': '>I', 'int32_t': '>I'}
stall_mode = {}

def param_bytes(addr, number):
    mine = kept.setdefault('%02x' % addr, {})
    if '%02x' % number in mine:
        return bytes.fromhex(mine['%02x' % number])
    d = PARAMS.get('%02x' % number)
    if not d:
        return bytes(2)
    v = d['x' if addr == 0x81 else 'y']
    if v is None:
        v = d['default'] or 0
    f = FORMAT[d['type']]
    return struct.pack(f, v if f == '<f' else int(v) & (0xffffffff if f == '>I' else 0xffff) if f != '<h' else int(v))

def answer(addr, flag, cmd, data):
    """what a drive at this address says to a command; None: nothing"""
    if addr not in MOTORS or not data:
        return None
    reply = b'\x00'
    if cmd == 0x06:
        if data[0] == 2 and len(data) >= 2:
            reply = param_bytes(addr, data[1])
        elif data[0] == 1 and len(data) >= 3:
            kept.setdefault('%02x' % addr, {})['%02x' % data[1]] = data[2:].hex()
            reply = data[2:]
        elif data[0] == 3:
            json.dump(kept, open(STORE, 'w'), indent=1, sort_keys=True)
            reply = b'\x01'
    elif cmd == 0x0c:
        reply = bytes(8) if data[0] == 0x0b else b'\x00'
    elif cmd == 0x11:
        stall_mode[addr] = data[0]
        reply = data[:1]
    elif cmd == 0x0e:
        reply = bytes([addr])
    elif cmd == 0x0f:
        reply = bytes([1, 0, 0, 0, 1, 0, 1, 0, 2, 6, 1, 0])
    elif cmd == 0x05 and data[0] == 4:
        reply = bytes([0, 1, 1])
    elif cmd == 0x08:
        reply = bytes(4)
    return frame(addr, 0, cmd, reply)

p = '/tmp/scribbler-hi/rs485.sock'
if os.path.exists(p):
    os.unlink(p)
srv = socket.socket(socket.AF_UNIX); srv.bind(p); srv.listen(1)
log = open('/tmp/scribbler-hi/rs485.log', 'a', buffering=1)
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
