#!/usr/bin/env python3
"""Checks of a chip emulator alone, over its serial socket, without the printer's Linux board.

  chip-check.py SOCKET basics [DICT.json]   identify (and compare the dictionary with DICT.json),
                                            the clock against this computer's for 5 s, get_config,
                                            reset, an empty configuration, get_config again
  chip-check.py SOCKET run FILE [SECONDS]   identify, then the commands of FILE, one a line
                                            (Klipper's own words: "config_analog_in oid=0 pin=PC2";
                                            "reset" also begins anew as the host does after it;
                                            "sleep 0.5" waits; "clock+0.1" as a value is the chip's
                                            clock in so many seconds; "#" starts a comment), then
                                            print what the chip says for SECONDS (2)

It speaks Klipper's protocol through klipper-proto.py (beside this file).  Started against
`qemu-system-arm -M printer-boards,desc=...,chip=N -serial unix:SOCKET,server=on,wait=off ...`.

A chip whose line to the printer is its USB port (an STM32F103, as on the Sovol SV08) has the
USB cable on that socket instead of a serial line: it is found out by itself, the chip's device
is enumerated as a computer would (usb_chip_host.py, beside this file), `basics` prints what it
says it is, and Klipper's protocol then goes over its two bulk endpoints.

A chip that is held by FlashForge's boot stage (the Creator 5's N32 boards, n32g4xx.c) says
"Ready" until it is woken: it is woken first, as the printer's system does ("A", answered
0x06), and `basics` says so.
"""
import importlib.util, json, os, re, socket, sys, time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import usb_chip_host

_spec = importlib.util.spec_from_file_location('klipper_proto', os.path.join(os.path.dirname(os.path.abspath(__file__)), 'klipper-proto.py'))
kp = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(kp)

class Mcu(kp.Mcu):
    """klipper-proto's, but an answer is taken as soon as it is there."""
    def __init__(self, path):
        s = socket.socket(socket.AF_UNIX); s.connect(path)
        self.s = usb_chip_host.wrap(s)
        self.usb = self.s if isinstance(self.s, usb_chip_host.UsbHost) else None
        self.s.settimeout(0.05)
        self.buf, self.seq, self.dict, self.acked = bytearray(), 0, kp.Dictionary(), 0
        self.woken = False if self.usb else self.wake()
        self.hello()

    def wake(self, wait=1.5):
        """FlashForge's boot stage, if it holds the chip: "A" when it has said "Ready"; True if it answered 0x06."""
        seen, end = b'', time.time() + wait
        while time.time() < end:
            try:
                seen += self.s.recv(4096)
            except socket.timeout:
                continue
            if b'Ready' in seen:
                break
        if b'Ready' not in seen:
            return False
        self.s.sendall(b'A')
        end = time.time() + 1.0
        while time.time() < end:
            try:
                if b'\x06' in self.s.recv(4096):
                    time.sleep(0.2)             # the application starts
                    return True
            except socket.timeout:
                continue
        raise SystemExit('the boot stage said "Ready" but did not answer "A"')

    def hello(self):
        """An empty block: the answer names the sequence number expected."""
        self.s.sendall(kp.block(0, b''))
        if self.usb:
            # Klipper's USB driver for this chip holds its first packet back until it has a second
            # (its bulk endpoint is double buffered, and "two packets are always sent when
            # starting"): asked twice, as Klipper's host does when no answer comes
            self.s.sendall(kp.block(0, b''))
        self.poll(0.3)
        self.seq = self.acked

    def poll(self, wait=0.2, until_ack=None):
        end, out = time.time() + wait, []
        while time.time() < end:
            try:
                data = self.s.recv(4096)
            except socket.timeout:
                continue
            if not data:
                break
            self.buf += data
            for seq, payload in kp.split_blocks(self.buf):
                self.acked = seq & 0x0f
                out += self.dict.decode(payload)
            if until_ack is not None and self.acked == until_ack:
                # the answer's messages come in the block that acknowledges, or right behind it
                self.s.settimeout(0.01)
                try:
                    more = self.s.recv(4096)
                    self.buf += more
                    for seq, payload in kp.split_blocks(self.buf):
                        self.acked = seq & 0x0f
                        out += self.dict.decode(payload)
                except socket.timeout:
                    pass
                self.s.settimeout(0.05)
                break
        return out

    def send(self, text, wait=0.5):
        for attempt in range(8):
            want = (self.seq + 1) & 0x0f
            self.s.sendall(kp.block(self.seq, self.dict.encode(text)))
            got = self.poll(wait, want)
            if self.acked == want:
                self.seq += 1
                return got
            self.seq = self.acked
        raise SystemExit('no acknowledgement for: ' + text)

    def fields(self, text, answer):
        """Send; the fields of the first message named `answer` that comes back."""
        for attempt in range(3):
            for line in self.send(text):
                if line.split()[0] == answer:
                    return dict(f.split('=', 1) for f in line.split()[1:])
            for line in self.poll(0.3):
                if line.split()[0] == answer:
                    return dict(f.split('=', 1) for f in line.split()[1:])
        raise SystemExit('no "%s" for: %s' % (answer, text))

    def restart(self):
        """Klipper's "reset": the chip starts over; then begin again as the host does, with an empty block."""
        self.s.sendall(kp.block(self.seq, self.dict.encode('reset')))
        if self.usb:
            # the chip's USB port goes away with it and comes back: found and set up anew, as a computer does
            self.usb._pump(1.0)
            self.usb.rx.clear()
            self.usb.enumerate()
            self.buf.clear()
            self.s.settimeout(0.05)
            self.hello()
            return
        time.sleep(1.0)
        self.buf.clear()
        try:
            while self.s.recv(4096):
                pass
        except socket.timeout:
            pass
        woken = self.wake()
        if woken:
            print('boot stage: said "Ready" after the reset, woken')
        self.s.sendall(kp.block(0, b''))
        self.poll(0.3)
        self.seq = self.acked

    def uptime(self):
        f = self.fields('get_uptime', 'uptime')
        return (int(f['high']) << 32) + int(f['clock'])

def connect(path, tries=50):
    for i in range(tries):
        try:
            return Mcu(path)
        except (FileNotFoundError, ConnectionRefusedError):
            time.sleep(0.1)
    raise SystemExit('nothing listens on ' + path)

def basics(path, dict_file):
    ok = True
    m = connect(path)
    if m.usb:
        u = m.usb
        print('USB: device %s:%s release %s, USB %s, class %d, endpoint 0 of %d bytes' % (u.device['vendor'], u.device['product'], u.device['release'],
                                                                                 u.device['usb'], u.device['class'], u.device['max_packet_0']))
        print('USB: manufacturer "%s", product "%s", serial number "%s"' % (u.strings['manufacturer'], u.strings['product'], u.strings['serial']))
        for i in u.interfaces:
            print('USB: interface %d class %d/%d/%d: %s' % (i['number'], i['class'], i['subclass'], i['protocol'],
                                                         ', '.join('%s %s %d' % (e['address'], e['type'], e['max_packet']) for e in i['endpoints'])))
        # the serial number is the chip's unique id in hex: 96 bits on an STM32, the flash's 64 on an RP2040
        ok &= u.device['vendor'] == '1d50' and u.device['product'] == '614e' and len(u.strings['serial']) in (16, 24)
    d = m.identify()
    print('identify: version %s, MCU %s, %d commands, %d responses' % (d['version'], d['config'].get('MCU'), len(d['commands']), len(d['responses'])))
    if dict_file:
        same = d == json.load(open(dict_file))
        ok &= same
        print('dictionary %s %s' % ('equals' if same else 'DIFFERS from', dict_file))
    hz = float(d['config']['CLOCK_FREQ'])
    t0 = time.time(); a = m.uptime()
    time.sleep(5)
    t1 = time.time(); b = m.uptime()
    rate = (b - a) / hz / (t1 - t0)
    ok &= abs(rate - 1) < 0.02            # a loaded host: the emulators slow time together rather than fall behind
    print('clock: %.3f s of the chip\'s time in %.3f s: %.4f of CLOCK_FREQ %d' % ((b - a) / hz, t1 - t0, rate, hz))
    c = m.fields('get_clock', 'clock')
    print('get_clock: %s (uptime\'s low word: %d)' % (c['clock'], m.uptime() & 0xffffffff))
    print('get_config:', m.fields('get_config', 'config'))
    m.restart()
    after = m.uptime()
    ok &= after < 3 * hz
    print('after "reset": uptime %.3f s%s' % (after / hz, '' if after < 3 * hz else ' - it did NOT start over'))
    print('get_config:', m.fields('get_config', 'config'))
    m.send('allocate_oids count=0')
    m.send('finalize_config crc=0')
    f = m.fields('get_config', 'config')
    ok &= f.get('is_config') == '1' and f.get('is_shutdown') == '0'
    print('after an empty configuration:', f)
    time.sleep(1)
    f = m.fields('get_config', 'config')
    ok &= f.get('is_shutdown') == '0'
    print('a second later:', f, '| uptime %.3f s' % (m.uptime() / hz))
    print('PASS' if ok else 'FAIL')
    return 0 if ok else 1

def run(path, file, seconds):
    m = connect(path)
    d = m.identify()
    hz = float(d['config']['CLOCK_FREQ'])
    print('identify: MCU %s, CLOCK_FREQ %d' % (d['config'].get('MCU'), hz))
    for raw in open(file):
        line = raw.split('#')[0].strip()
        if not line:
            continue
        if line == 'reset':
            print('> reset')
            m.restart()
            continue
        if line.startswith('sleep '):
            for l in m.poll(float(line.split()[1])):
                print('<', l)
            continue
        if 'clock+' in line:
            now = m.uptime()
            line = re.sub(r'clock\+([0-9.]+)', lambda x: str(int(now + float(x.group(1)) * hz) & 0xffffffff), line)
        print('>', line)
        for l in m.send(line):
            print('<', l)
    for l in m.poll(seconds):
        print('<', l)
    return 0

def main():
    if len(sys.argv) >= 3 and sys.argv[2] == 'basics':
        return basics(sys.argv[1], sys.argv[3] if len(sys.argv) > 3 else None)
    if len(sys.argv) >= 4 and sys.argv[2] == 'run':
        return run(sys.argv[1], sys.argv[3], float(sys.argv[4]) if len(sys.argv) > 4 else 2.0)
    print(__doc__)
    return 2

if __name__ == '__main__':
    sys.exit(main())
