#!/usr/bin/env python3
"""Klipper's host<->microcontroller protocol, for testing the emulated mainboard without a pad.

  klipper-proto.py identify SOCKET            ask the MCU for its data dictionary, print a summary
  klipper-proto.py talk SOCKET 'cmd a=1' ...  identify, then send commands and print what comes back
  klipper-proto.py decode DICT.json < DUMP    decode a capture made by serial-tap.py

A message block is: length, sequence (0x10 | n), the messages, CRC-16/CCITT (high, low), 0x7e.
Each message is its id and its arguments as variable-length integers.
"""
import json, re, socket, sys, time, zlib

def crc16(data):
    crc = 0xffff
    for b in data:
        b ^= crc & 0xff
        b ^= (b & 0x0f) << 4
        crc = ((b << 8) | (crc >> 8)) ^ (b >> 4) ^ (b << 3)
        crc &= 0xffff
    return crc

def enc_int(v):
    out = []
    if v >= 0xc000000 or v < -0x4000000: out.append((v >> 28) & 0x7f | 0x80)
    if v >= 0x180000 or v < -0x80000: out.append((v >> 21) & 0x7f | 0x80)
    if v >= 0x3000 or v < -0x1000: out.append((v >> 14) & 0x7f | 0x80)
    if v >= 0x60 or v < -0x20: out.append((v >> 7) & 0x7f | 0x80)
    out.append(v & 0x7f)
    return bytes(out)

def dec_int(data, pos):
    c = data[pos]; pos += 1
    v = c & 0x7f
    if (c & 0x60) == 0x60:
        v |= -0x20
    while c & 0x80:
        c = data[pos]; pos += 1
        v = (v << 7) | (c & 0x7f)
    return v, pos

def block(seq, payload):
    head = bytes([len(payload) + 5, 0x10 | (seq & 0x0f)]) + payload
    crc = crc16(head)
    return head + bytes([crc >> 8, crc & 0xff, 0x7e])

class Dictionary:
    """Message formats by id, from the MCU's data dictionary."""
    BOOT = {0: 'identify_response offset=%u data=%.*s', 1: 'identify offset=%u count=%c'}

    def __init__(self, d=None):
        self.by_id, self.by_name, self.enums = {}, {}, {}
        fmts = dict(self.BOOT)
        if d:
            for group in ('commands', 'responses', 'output'):
                for fmt, mid in d.get(group, {}).items():
                    fmts[mid] = fmt
            for name, values in d.get('enumerations', {}).items():
                table = {}
                for k, v in values.items():
                    if isinstance(v, list):         # a range: first name, first value, count
                        m = re.match(r'(.*?)(\d+)$', k)
                        for i in range(v[1]):
                            table[m.group(1) + str(int(m.group(2)) + i)] = v[0] + i
                    else:
                        table[k] = v
                self.enums[name] = table
        self.enum_names = {k: {v: n for n, v in t.items()} for k, t in self.enums.items() if k != 'pin'}
        for mid, fmt in fmts.items():
            parts = fmt.split()
            # (a word without "=" among the parameters - Kalico's Creator 5 builds have such messages - is not one)
            args = [p.split('=', 1) for p in parts[1:] if '=' in p] if '=' in fmt else []
            self.by_id[mid] = (parts[0], args, fmt)
            self.by_name[parts[0]] = (mid, args)

    def encode(self, text):
        parts = text.split()
        mid, args = self.by_name[parts[0]]
        given = dict(p.split('=', 1) for p in parts[1:])
        out = enc_int(mid)
        for name, typ in args:
            v = given[name]
            if typ in ('%*s', '%.*s'):
                raw = bytes.fromhex(v)
                out += bytes([len(raw)]) + raw
            else:
                table = self.enums.get(name) or (self.enums.get('pin') if name.endswith('pin') else None)
                out += enc_int(table[v] if table and v in table else int(v, 0))
        return out

    def decode(self, data):
        """All messages of one block's payload, as text."""
        try:
            return self._decode(data)
        except IndexError:
            return ['?undecodable %s' % data.hex()]

    def _decode(self, data):
        out, pos = [], 0
        while pos < len(data):
            mid, pos = dec_int(data, pos)
            if mid not in self.by_id:
                out.append('?id=%d %s' % (mid, data[pos:].hex()))
                break
            name, args, fmt = self.by_id[mid]
            if '=' not in fmt and '%' in fmt:       # an "output" message: printf arguments only
                vals = []
                for typ in re.findall(r'%\.?\*?[a-z]+', fmt):
                    v, pos = dec_int(data, pos)
                    vals.append(str(v))
                out.append('output: ' + fmt + ' <- ' + ' '.join(vals))
                continue
            fields = []
            for aname, typ in args:
                if typ in ('%*s', '%.*s'):
                    n = data[pos]; pos += 1
                    fields.append('%s=%s' % (aname, data[pos:pos + n].hex())); pos += n
                else:
                    v, pos = dec_int(data, pos)
                    if typ in ('%u',):
                        v &= 0xffffffff
                    names = self.enum_names.get(aname)
                    fields.append('%s=%s' % (aname, names[v]) if names and v in names else '%s=%d' % (aname, v))
            out.append(' '.join([name] + fields))
        return out

def split_blocks(buf):
    """Take whole blocks off the front of buf (a bytearray): yields (seq, payload)."""
    while True:
        while buf and not (5 <= buf[0] <= 64):
            del buf[0]
        if len(buf) < 5 or len(buf) < buf[0]:
            return
        n = buf[0]
        blk = bytes(buf[:n])
        if blk[-1] != 0x7e or crc16(blk[:-3]) != (blk[-3] << 8 | blk[-2]):
            del buf[0]
            continue
        del buf[:n]
        yield blk[1], blk[2:-3]

class Mcu:
    def __init__(self, path):
        self.s = socket.socket(socket.AF_UNIX); self.s.connect(path); self.s.settimeout(0.05)
        self.buf, self.seq, self.dict, self.acked = bytearray(), 0, Dictionary(), 0
        self.s.sendall(block(0, b''))      # an empty block: the answer names the sequence number expected
        self.poll(0.3)
        self.seq = self.acked

    def poll(self, wait=0.2):
        """Messages received within 'wait' seconds, decoded."""
        end, out = time.time() + wait, []
        while time.time() < end:
            try:
                data = self.s.recv(4096)
            except socket.timeout:
                continue
            if not data:
                break
            self.buf += data
            for seq, payload in split_blocks(self.buf):
                self.acked = seq & 0x0f
                out += self.dict.decode(payload)
        return out

    def send(self, text, wait=0.2):
        for attempt in range(5):
            self.s.sendall(block(self.seq, self.dict.encode(text)))
            got = self.poll(wait)
            if self.acked == (self.seq + 1) & 0x0f:
                self.seq += 1
                return got
            self.seq = self.acked           # the MCU says which block it expects
        raise SystemExit('no acknowledgement for: ' + text)

    def identify(self):
        blob = b''
        while True:
            got = [m for m in self.send('identify offset=%d count=40' % len(blob)) if m.startswith('identify_response')]
            if not got:
                raise SystemExit('no answer to identify')
            fields = dict(f.split('=') for f in got[-1].split()[1:])
            if int(fields['offset']) != len(blob):
                continue
            chunk = bytes.fromhex(fields['data'])
            if not chunk:
                break
            blob += chunk
        d = json.loads(zlib.decompress(blob))
        self.dict = Dictionary(d)
        return d

def main():
    if sys.argv[1] == 'decode':
        d = Dictionary(json.load(open(sys.argv[2])))
        bufs = {'>': bytearray(), '<': bytearray()}
        for line in sys.stdin:
            t, way, hexs = line.split()
            bufs[way] += bytes.fromhex(hexs)
            for seq, payload in split_blocks(bufs[way]):
                for m in d.decode(payload) or ['(ack)'] if way == '<' or payload else []:
                    print(t, 'pad>' if way == '>' else 'mcu>', m)
        return
    m = Mcu(sys.argv[2])
    d = m.identify()
    print('version', d['version'], '| MCU', d['config'].get('MCU'), '| commands', len(d['commands']),
          'responses', len(d['responses']))
    if sys.argv[1] == 'talk':
        for cmd in sys.argv[3:]:
            print('>', cmd)
            for line in m.send(cmd, 0.3):
                print('<', line)

if __name__ == '__main__':
    main()
