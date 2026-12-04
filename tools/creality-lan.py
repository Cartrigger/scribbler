#!/usr/bin/env python3
"""Talks to a Creality printer the way Creality Print does on the local network.

  creality-lan.py HOST status                  what the printer reports (one line; -v: everything)
  creality-lan.py HOST watch [SECONDS]         print what changes, as it changes
  creality-lan.py HOST files                   the G-code files on the printer
  creality-lan.py HOST upload FILE [NAME]      put a G-code file on the printer
  creality-lan.py HOST print NAME              start printing a file that is on the printer
  creality-lan.py HOST send FILE               upload and print
  creality-lan.py HOST pause | resume | stop
  creality-lan.py HOST delete NAME
  creality-lan.py HOST gcode 'G28 X Y'         run a G-code command
  creality-lan.py HOST nozzle 200 | bed 60     set a temperature (0: off)
  creality-lan.py HOST get KEY                 ask for something by its key (reqHistory, spaceInfo, ...)
  creality-lan.py HOST set KEY JSON-VALUE      any other setting, e.g.  set lightSw 1

HOST is the printer's address (or address:port of its WebSocket, default 9999).  The protocol
is written down in docs/creality-lan-protocol.md.  Needs nothing but Python.
"""
import base64, json, os, socket, struct, sys, time, uuid

# where uploads land on the printer: the K1 family, the KE, the Nebula pad / Creality OS (the Hi, the K2s) / the K3
GCODES_K1, GCODES_OS, GCODES_K3 = '/usr/data/printer_data/gcodes/', '/mnt/UDISK/printer_data/gcodes/', '/mnt/SDCARD/cxsw/printer_data/gcodes/'

class WebSocket:
    """As much of RFC 6455 as the printer needs: text frames, ping, close."""
    def __init__(self, host, port, timeout=10):
        self.s = socket.create_connection((host, port), timeout)
        key = base64.b64encode(os.urandom(16)).decode()
        self.s.sendall(('GET / HTTP/1.1\r\nHost: %s:%d\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n'
                        'Sec-WebSocket-Key: %s\r\nSec-WebSocket-Version: 13\r\n\r\n' % (host, port, key)).encode())
        self.buf = b''
        head = self._until(b'\r\n\r\n')
        if b' 101 ' not in head.split(b'\r\n')[0]:
            raise OSError('no WebSocket there: ' + head.split(b'\r\n')[0].decode('latin1'))

    def _until(self, mark):
        while mark not in self.buf:
            d = self.s.recv(65536)
            if not d:
                raise OSError('the printer closed the connection')
            self.buf += d
        i = self.buf.index(mark) + len(mark)
        out, self.buf = self.buf[:i], self.buf[i:]
        return out

    def _take(self, n):
        while len(self.buf) < n:
            d = self.s.recv(65536)
            if not d:
                raise OSError('the printer closed the connection')
            self.buf += d
        out, self.buf = self.buf[:n], self.buf[n:]
        return out

    def _frame(self, op, data):
        mask = os.urandom(4)
        n = len(data)
        head = bytes([0x80 | op]) + (bytes([0x80 | n]) if n < 126 else
                                     bytes([0x80 | 126]) + struct.pack('>H', n) if n < 65536 else
                                     bytes([0x80 | 127]) + struct.pack('>Q', n))
        self.s.sendall(head + mask + bytes(b ^ mask[i & 3] for i, b in enumerate(data)))

    def send(self, text):
        self._frame(1, text.encode())

    def recv(self, timeout):
        """One text message, or None when nothing came in time."""
        end = time.time() + timeout
        parts = []
        while True:
            left = end - time.time()
            if left <= 0 and not self.buf:
                return None
            self.s.settimeout(max(left, 0.05))
            try:
                b0, b1 = self._take(2)
                n = b1 & 127
                if n == 126:
                    n = struct.unpack('>H', self._take(2))[0]
                elif n == 127:
                    n = struct.unpack('>Q', self._take(8))[0]
                self.s.settimeout(10)
                data = self._take(n)
            except socket.timeout:
                return None
            op = b0 & 15
            if op == 9:
                self._frame(10, data)
            elif op == 8:
                raise OSError('the printer closed the connection')
            elif op in (0, 1, 2):
                parts.append(data)
                if b0 & 0x80:
                    return b''.join(parts).decode('utf8', 'replace')

class Printer:
    def __init__(self, target):
        host, _, port = target.partition(':')
        self.host, self.ws = host, WebSocket(host, int(port or 9999))
        self.state = {}

    def listen(self, seconds, on_change=None):
        """Takes in what the printer sends for a while; returns the messages that are not status."""
        other, end = [], time.time() + seconds
        while time.time() < end:
            m = self.ws.recv(end - time.time())
            if m is None:
                break
            if m == 'ok':
                continue
            try:
                j = json.loads(m)
            except ValueError:
                other.append(m)
                continue
            # an answer to a question carries a key of its own (retGcodeFileInfo, the history's);
            # all else is status, also keys the first message did not have
            if not isinstance(j, dict) or any(k.startswith('ret') or k == 'historyList' for k in j):
                other.append(j)
                continue
            for k, v in j.items():
                if self.state.get(k) != v:
                    if on_change:
                        on_change(k, self.state.get(k), v)
                    self.state[k] = v
        return other

    def call(self, method, params, wait=1.5):
        self.ws.send(json.dumps({'method': method, 'params': params}))
        return self.listen(wait)

    def upload(self, path, name=None):
        name = name or os.path.basename(path)
        data = open(path, 'rb').read()
        bound = uuid.uuid4().hex
        body = (('--%s\r\nContent-Disposition: form-data; name="file"; filename="%s"\r\n'
                 'Content-Type: application/octet-stream\r\n\r\n' % (bound, name)).encode() + data +
                ('\r\n--%s--\r\n' % bound).encode())
        s = socket.create_connection((self.host, 80), 15)
        s.sendall(('POST /upload/%s HTTP/1.1\r\nHost: %s\r\nContent-Type: multipart/form-data; boundary=%s\r\n'
                   'Content-Length: %d\r\nConnection: close\r\n\r\n' % (name.replace(' ', '%20'), self.host, bound, len(body))).encode() + body)
        s.settimeout(60)
        reply = b''
        while True:                             # the printer keeps the connection open: read what it announced
            head, sep, rest = reply.partition(b'\r\n\r\n')
            if sep:
                n = [int(h.split(b':')[1]) for h in head.split(b'\r\n') if h.lower().startswith(b'content-length:')]
                if n and len(rest) >= n[0]:
                    break
            d = s.recv(65536)
            if not d:
                break
            reply += d
        s.close()
        status = reply.split(b'\r\n')[0].decode('latin1')
        if ' 200' not in status:
            raise OSError('upload refused: ' + status + ' ' + reply.split(b'\r\n\r\n')[-1].decode('latin1')[:200])
        return name

# what the numbers mean, as Creality Print shows them
STATES = {0: 'idle', 1: 'printing', 2: 'finished', 3: 'failed', 4: 'stopped', 5: 'paused'}

def summary(st):
    f = lambda k: float(st.get(k) or 0)
    return ('%s  file "%s"  %d%%  layer %s/%s  nozzle %.1f/%s  bed %.1f/%s  pos %s  job %ds left %ds  err %s' %
            (STATES.get(st.get('state'), st.get('state')), st.get('printFileName', ''), st.get('printProgress', 0),
             st.get('layer'), st.get('TotalLayer'), f('nozzleTemp'), st.get('targetNozzleTemp'), f('bedTemp0'),
             st.get('targetBedTemp0'), st.get('curPosition'), st.get('printJobTime', 0), st.get('printLeftTime', 0),
             (st.get('err') or {}).get('errcode')))

def main():
    a = sys.argv[1:]
    verbose = '-v' in a
    a = [x for x in a if x != '-v']
    if len(a) < 2:
        sys.exit(__doc__)
    p = Printer(a[0])
    cmd, arg = a[1], a[2:]
    end = time.time() + 8                       # the printer says everything once when one connects:
    while 'state' not in p.state and time.time() < end:
        p.listen(0.3)                           # Creality OS in a second message, after {"connectionCount": N}
    GCODES = GCODES_K3 if p.state.get('model') == 'F039' else GCODES_OS if 'connectionCount' in p.state else GCODES_K1
    show = lambda rs: [print(json.dumps(r, indent=1) if not isinstance(r, str) else r) for r in rs]
    if cmd == 'status':
        print(json.dumps(p.state, indent=1, sort_keys=True) if verbose else summary(p.state))
    elif cmd == 'watch':
        quiet = {'nozzleTemp', 'bedTemp0', 'curPosition', 'realTimeSpeed', 'realTimeFlow', 'printJobTime',
                 'printLeftTime', 'usedMaterialLength', 'dProgress'}
        t0 = time.time()
        def changed(k, old, new):
            if verbose or k not in quiet:
                print('%7.1f  %s: %s -> %s' % (time.time() - t0, k, json.dumps(old), json.dumps(new)), flush=True)
        end = t0 + float(arg[0]) if arg else None
        last = 0
        while end is None or time.time() < end:
            show(p.listen(1, changed))
            if time.time() - last >= 10:
                print('%7.1f  %s' % (time.time() - t0, summary(p.state)), flush=True)
                last = time.time()
    elif cmd == 'files':
        for r in p.call('get', {'reqGcodeFile': 1}, 3):
            info = r.get('retGcodeFileInfo', r) if isinstance(r, dict) else r
            if isinstance(r, dict) and isinstance(r.get('retGcodeFileInfo2'), list):
                # Creality OS: a list of objects
                for f in r['retGcodeFileInfo2']:
                    print('%-40s %9s bytes  %s' % (f.get('name'), f.get('file_size'), time.strftime('%Y-%m-%d %H:%M', time.localtime(int(f.get('create_time') or 0)))))
            elif isinstance(info, dict) and 'fileInfo' in info:
                # "directory:name:bytes:?:time (Unix):?:thumbnail;" for each file
                for f in filter(None, info['fileInfo'].split(';')):
                    d = f.split(':')
                    print('%-40s %9s bytes  %s' % (d[1], d[2], time.strftime('%Y-%m-%d %H:%M', time.localtime(int(d[4])))))
            else:
                print(json.dumps(info, indent=1))
    elif cmd == 'upload':
        print('on the printer as', GCODES + p.upload(*arg[:2]))
    elif cmd in ('print', 'send'):
        name = p.upload(arg[0]) if cmd == 'send' else arg[0]
        show(p.call('set', {'opGcodeFile': 'printprt:' + (name if name.startswith('/') else GCODES + name), 'enableSelfTest': 0}, 4))
        print(summary(p.state))
    elif cmd == 'delete':
        show(p.call('set', {'opGcodeFile': 'deleteprt:' + (arg[0] if arg[0].startswith('/') else GCODES + arg[0])}))
    elif cmd in ('pause', 'resume'):
        show(p.call('set', {'pause': 1 if cmd == 'pause' else 0}))
    elif cmd == 'stop':
        show(p.call('set', {'stop': 1}))
    elif cmd == 'gcode':
        show(p.call('set', {'gcodeCmd': arg[0]}, 3))
    elif cmd == 'nozzle':
        show(p.call('set', {'nozzleTempControl': int(arg[0])}))
    elif cmd == 'bed':
        show(p.call('set', {'bedTempControl': {'num': 0, 'val': int(arg[0])}}))
    elif cmd == 'get':
        show(p.call('get', {arg[0]: json.loads(arg[1]) if len(arg) > 1 else 1}, 3))
    elif cmd == 'set':
        show(p.call('set', {arg[0]: json.loads(arg[1])}, 3))
        print(summary(p.state))
    else:
        sys.exit(__doc__)

if __name__ == '__main__':
    main()
