#!/usr/bin/env python3
"""Draws what the simulated printer does: the bed from above, the nozzle, the plastic laid down.

  printer-view.py MOTION_SOCKET [PORT]        then open http://127.0.0.1:PORT/  (default 8125)

MOTION_SOCKET is the mainboard emulator's second serial port (run-printer.sh: motion.sock in
the run directory).  It reports where the axes are as counted from the firmware's step pulses,
so this is what the motors were told, not what the G-code asked for.

Plastic is drawn where the nozzle moves while the extruder is ahead of the furthest it has
been: filament pulled back and pushed forward again draws nothing.  The layer being printed
is bright, the ones under it dim.  A new layer is one printed after the nozzle was lifted
with X and Y still: its height alone does not tell, because the bed mesh moves Z along
with X and Y within a layer (by as much as the mesh says the bed is uneven).
"""
import json, socket, sys, threading, time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

BED = 220.0                     # the KE's bed, mm

class Printer:
    def __init__(self):
        self.cond = threading.Condition()
        self.segs = []          # plastic: [x0, y0, x1, y1, z, lift]
        self.lift = 0.0         # how far Z has gone up, net, while X and Y stood still
        self.epoch = 0          # goes up when the picture starts anew
        self.pos = None         # [ms, x, y, z, e, hotend, bed]
        self.e_max = None
        self.used = 0.0         # filament drawn, mm
        self.connected = False

    def clear(self):
        with self.cond:
            self.segs = []
            self.epoch += 1
            self.used = 0.0
            self.e_max = self.pos[4] if self.pos else None
            self.cond.notify_all()

    def sample(self, p):
        with self.cond:
            last = self.pos
            self.pos = p
            if last is None or self.e_max is None or p[0] < last[0]:
                if last is not None and p[0] < last[0]:     # the emulator started again
                    self.segs = []
                    self.epoch += 1
                    self.used = 0.0
                self.e_max = p[4]
            moved = last is not None and abs(p[1] - last[1]) + abs(p[2] - last[2]) > 1e-3
            if last is not None and not moved and p[0] >= last[0]:
                self.lift += p[3] - last[3]
            if last is None or self.e_max is None or p[0] < last[0]:
                pass
            elif p[4] > self.e_max + 1e-4:
                if moved:
                    self.segs.append([last[1], last[2], p[1], p[2], p[3], round(self.lift, 3)])
                    self.used += p[4] - self.e_max
                self.e_max = p[4]
            self.cond.notify_all()

def read_motion(path, pr):
    while True:
        try:
            s = socket.socket(socket.AF_UNIX)
            s.connect(path)
        except OSError:
            time.sleep(0.5)
            continue
        pr.connected = True
        buf = b''
        while True:
            try:
                d = s.recv(65536)
            except OSError:
                d = b''
            if not d:
                break
            buf += d
            *lines, buf = buf.split(b'\n')
            for line in lines:
                try:
                    p = [float(v) for v in line.split()]
                except ValueError:
                    continue
                if len(p) == 7:
                    pr.sample(p)
        pr.connected = False
        s.close()

PAGE = r"""<!doctype html>
<html lang="en"><head><meta charset="utf-8"><meta name="viewport" content="width=device-width, initial-scale=1">
<title>nocry-vm: printer</title>
<style>
  :root { color-scheme: dark; }
  body { margin: 0; background: #14161a; color: #d8dce3; font: 14px/1.4 system-ui, sans-serif; }
  main { display: flex; flex-wrap: wrap; gap: 16px; padding: 16px; align-items: flex-start; }
  #view { position: relative; width: min(92vmin, 760px); aspect-ratio: 1; background: #1d2026; border-radius: 6px; }
  #view canvas { position: absolute; inset: 0; width: 100%; height: 100%; }
  aside { min-width: 220px; }
  h1 { font-size: 15px; font-weight: 600; margin: 0 0 10px; }
  table { border-collapse: collapse; font-variant-numeric: tabular-nums; }
  td { padding: 2px 0; } td:first-child { color: #8b93a1; padding-right: 14px; } td:last-child { text-align: right; }
  #side { display: block; margin-top: 14px; width: 220px; height: 120px; background: #1d2026; border-radius: 6px; }
  button { margin-top: 14px; background: #2a2f38; color: inherit; border: 1px solid #3a404b; border-radius: 4px; padding: 5px 12px; cursor: pointer; }
  button:hover { background: #343a45; }
  #link { margin-top: 10px; color: #8b93a1; } #link.off { color: #e0a060; }
  .key { margin-top: 12px; color: #8b93a1; } .key i { display: inline-block; width: 18px; height: 3px; vertical-align: middle; margin-right: 6px; }
</style></head><body><main>
<div id="view"><canvas id="grid"></canvas><canvas id="below"></canvas><canvas id="layer"></canvas><canvas id="head"></canvas></div>
<aside>
  <h1>Simulated printer</h1>
  <table>
    <tr><td>X</td><td id="x">-</td></tr><tr><td>Y</td><td id="y">-</td></tr><tr><td>Z</td><td id="z">-</td></tr>
    <tr><td>Extruder</td><td id="e">-</td></tr>
    <tr><td>Nozzle</td><td id="th">-</td></tr><tr><td>Bed</td><td id="tb">-</td></tr>
    <tr><td>Layer at</td><td id="lz">-</td></tr><tr><td>Layers</td><td id="ln">0</td></tr>
    <tr><td>Filament laid</td><td id="used">0 mm</td></tr>
  </table>
  <canvas id="side" width="440" height="240" title="From the front: the layers, and the nozzle's height"></canvas>
  <div class="key"><div><i style="background:#ffb454"></i>layer being printed</div><div><i style="background:#5c6f8f"></i>layers under it</div></div>
  <button id="clear" title="Forget the plastic drawn so far">Clear the bed</button>
  <div id="link">connecting</div>
</aside></main>
<script>
const BED = 220, PAD = 18, SPAN = BED + 2 * PAD, PX = 1520;
const cv = id => { const c = document.getElementById(id); c.width = c.height = PX; return c.getContext('2d'); };
const grid = cv('grid'), below = cv('below'), layer = cv('layer'), head = cv('head');
const side = document.getElementById('side').getContext('2d');
const k = PX / SPAN, X = x => (x + PAD) * k, Y = y => PX - (y + PAD) * k;
let curZ = null, nozzleZ = null, layers = [], pos = null, epoch = -1;

function drawGrid() {
  grid.clearRect(0, 0, PX, PX);
  grid.fillStyle = '#23272e'; grid.fillRect(X(0), Y(BED), BED * k, BED * k);
  grid.strokeStyle = '#2e333c'; grid.lineWidth = 1; grid.beginPath();
  for (let v = 0; v <= BED; v += 20) { grid.moveTo(X(v), Y(0)); grid.lineTo(X(v), Y(BED)); grid.moveTo(X(0), Y(v)); grid.lineTo(X(BED), Y(v)); }
  grid.stroke();
  grid.fillStyle = '#6b7380'; grid.font = '22px system-ui'; grid.fillText('0', X(0) - 4, Y(0) + 26); grid.fillText('220 mm', X(BED) - 70, Y(0) + 26);
}
function reset() {
  below.clearRect(0, 0, PX, PX); layer.clearRect(0, 0, PX, PX); curZ = nozzleZ = null; layers = [];
}
function plastic(s) {
  const z = s[5];       // the nozzle's lifts with X and Y still, added up: the same all over a layer
  if (curZ === null || Math.abs(z - curZ) > 0.08) {
    if (curZ !== null && z > curZ) {            // a new layer on top: what was bright goes dim
      below.globalCompositeOperation = 'destination-in';        // older layers fade a little more
      below.fillStyle = 'rgba(0,0,0,0.8)'; below.fillRect(0, 0, PX, PX);
      below.globalCompositeOperation = 'source-over';
      below.filter = 'saturate(0.35) brightness(0.62) hue-rotate(175deg)'; below.drawImage(layer.canvas, 0, 0); below.filter = 'none';
      layer.clearRect(0, 0, PX, PX);
    }
    curZ = z;
    layers.push(s[4]); nozzleZ = s[4];
  }
  layer.strokeStyle = '#ffb454'; layer.lineWidth = Math.max(1.5, 0.45 * k); layer.lineCap = 'round';
  layer.beginPath(); layer.moveTo(X(s[0]), Y(s[1])); layer.lineTo(X(s[2]), Y(s[3])); layer.stroke();
}
function drawHead() {
  head.clearRect(0, 0, PX, PX);
  if (!pos) return;
  const x = X(pos[1]), y = Y(pos[2]);
  head.strokeStyle = '#7fd4ff'; head.lineWidth = 2;
  head.beginPath(); head.moveTo(x - 26, y); head.lineTo(x + 26, y); head.moveTo(x, y - 26); head.lineTo(x, y + 26); head.stroke();
  head.beginPath(); head.arc(x, y, 9, 0, 7); head.stroke();
  // from the front
  const W = 440, H = 240, zmax = Math.max(20, pos[3] * 1.2, (layers[layers.length - 1] || 0) * 1.3);
  const sx = v => 20 + (v / BED) * (W - 40), sz = v => H - 24 - (v / zmax) * (H - 44);
  side.clearRect(0, 0, W, H);
  side.strokeStyle = '#3a404b'; side.lineWidth = 2; side.beginPath(); side.moveTo(sx(0), sz(0)); side.lineTo(sx(BED), sz(0)); side.stroke();
  side.strokeStyle = '#5c6f8f'; side.lineWidth = 1;
  for (const z of layers) { side.beginPath(); side.moveTo(sx(40), sz(z)); side.lineTo(sx(BED - 40), sz(z)); side.stroke(); }
  side.fillStyle = '#7fd4ff'; side.beginPath(); side.moveTo(sx(pos[1]), sz(pos[3])); side.lineTo(sx(pos[1]) - 9, sz(pos[3]) - 18); side.lineTo(sx(pos[1]) + 9, sz(pos[3]) - 18); side.fill();
  side.fillStyle = '#6b7380'; side.font = '18px system-ui'; side.fillText('front, Z to ' + zmax.toFixed(0) + ' mm', 20, 20);
}
const set = (id, v) => document.getElementById(id).textContent = v;
function status(m) {
  if (pos) {
    set('x', pos[1].toFixed(2) + ' mm'); set('y', pos[2].toFixed(2) + ' mm'); set('z', pos[3].toFixed(3) + ' mm');
    set('e', pos[4].toFixed(2) + ' mm'); set('th', pos[5].toFixed(1) + ' °C'); set('tb', pos[6].toFixed(1) + ' °C');
  }
  set('lz', nozzleZ === null ? '-' : nozzleZ.toFixed(2) + ' mm'); set('ln', layers.length); set('used', m.used.toFixed(1) + ' mm');
  const l = document.getElementById('link');
  l.textContent = m.connected ? 'following the mainboard' : 'waiting for the mainboard emulator'; l.className = m.connected ? '' : 'off';
}
drawGrid();
const es = new EventSource('events');
es.onmessage = ev => {
  const m = JSON.parse(ev.data);
  if (m.epoch !== epoch) { reset(); epoch = m.epoch; }
  for (const s of m.segs) plastic(s);
  if (m.pos) pos = m.pos;
  drawHead(); status(m);
};
es.onerror = () => { const l = document.getElementById('link'); l.textContent = 'the viewer program is not answering'; l.className = 'off'; };
document.getElementById('clear').onclick = () => fetch('clear', { method: 'POST' });
</script></body></html>
"""

def handler(pr):
    class H(BaseHTTPRequestHandler):
        protocol_version = 'HTTP/1.1'

        def log_message(self, *a):
            pass

        def do_GET(self):
            if self.path in ('/', '/index.html'):
                body = PAGE.encode()
                self.send_response(200)
                self.send_header('Content-Type', 'text/html; charset=utf-8')
                self.send_header('Content-Length', str(len(body)))
                self.end_headers()
                self.wfile.write(body)
            elif self.path == '/events':
                self.send_response(200)
                self.send_header('Content-Type', 'text/event-stream')
                self.send_header('Cache-Control', 'no-store')
                self.send_header('Connection', 'close')
                self.end_headers()
                sent, epoch = 0, None
                try:
                    while True:
                        with pr.cond:
                            pr.cond.wait(1.0)
                            if epoch != pr.epoch:
                                sent, epoch = 0, pr.epoch
                            segs = pr.segs[sent:sent + 20000]
                            sent += len(segs)
                            msg = {'epoch': epoch, 'segs': segs, 'pos': pr.pos, 'used': pr.used,
                                   'connected': pr.connected}
                        self.wfile.write(b'data: ' + json.dumps(msg, separators=(',', ':')).encode() + b'\n\n')
                        self.wfile.flush()
                        time.sleep(0.04)        # 25 pictures a second are enough
                except OSError:
                    pass
            else:
                self.send_error(404)

        def do_POST(self):
            if self.path == '/clear':
                pr.clear()
                self.send_response(204)
                self.send_header('Content-Length', '0')
                self.end_headers()
            else:
                self.send_error(404)
    return H

def main():
    if len(sys.argv) < 2:
        sys.exit(__doc__)
    port = int(sys.argv[2]) if len(sys.argv) > 2 else 8125
    pr = Printer()
    threading.Thread(target=read_motion, args=(sys.argv[1], pr), daemon=True).start()
    srv = ThreadingHTTPServer(('127.0.0.1', port), handler(pr))
    srv.daemon_threads = True
    print('printer view: http://127.0.0.1:%d/' % port, flush=True)
    srv.serve_forever()

if __name__ == '__main__':
    main()
