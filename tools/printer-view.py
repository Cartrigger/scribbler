#!/usr/bin/env python3
"""Shows what the simulated printer does, in 3D: the machine moving, the plastic it lays down.

  printer-view.py MOTION_SOCKET [PORT [MACHINE [BED_MM HEIGHT_MM]]]    then open http://127.0.0.1:PORT/  (default 8125)

MACHINE is how the printer is built: "ke" (the default; Ender-3 V3 KE: the bed moves in Y, the
head in X and Z on a gantry) or "k1" (K1: a box, the head moves in X and Y under its top, the
bed goes down as the part grows).

MOTION_SOCKET is the mainboard emulator's second serial port (run-machine.sh: motion.sock in
the run directory).  It reports where the axes are as counted from the firmware's step pulses,
so this is what the motors were told, not what the G-code asked for.

Plastic is laid where the nozzle moves while the extruder is ahead of the furthest it has
been: filament pulled back and pushed forward again lays nothing.  Each straight stretch is
one strand; its height is the layer's, its width follows from how much filament went into
it - too much or too little shows as fat or thin strands.  A new layer is one printed after
the nozzle was lifted (Z moving with X and Y still, or steeply during a move that lays
nothing): its height alone does not tell, because the bed mesh moves Z along with X and Y
within a layer.

The page needs a browser with WebGL 2 and nothing from the network.
"""
import json, math, socket, sys, threading, time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

class Printer:
    def __init__(self):
        self.cond = threading.Condition()
        self.segs = []          # finished strands: [x0, y0, x1, y1, z, lift, filament mm]
        self.run = None         # the strand being laid, same shape
        self.epoch = 0          # goes up when the picture starts anew
        self.pos = None         # [ms, x, y, z, e, hotend, bed]
        self.e_max = None
        self.used = 0.0         # filament laid, mm
        self.lift = 0.0         # how far Z has gone up, net, while X and Y stood still
        self.connected = False

    def clear(self):
        with self.cond:
            self.segs, self.run = [], None
            self.epoch += 1
            self.used = 0.0
            self.e_max = self.pos[4] if self.pos else None
            self.cond.notify_all()

    def end_run(self):
        if self.run:
            self.segs.append(self.run)
            self.run = None

    def sample(self, p):
        with self.cond:
            last, self.pos = self.pos, p
            if last is None or self.e_max is None or p[0] < last[0]:
                if last is not None and p[0] < last[0]:     # the emulator started again
                    self.segs, self.run = [], None
                    self.epoch += 1
                    self.used = 0.0
                self.e_max = p[4]
                self.cond.notify_all()
                return
            dx, dy = p[1] - last[1], p[2] - last[2]
            moved = abs(dx) + abs(dy) > 1e-3
            de = p[4] - self.e_max
            # a lift: Z going with X and Y still, or far steeper than a bed mesh would move it
            # on a move that lays nothing (slicers also change layer while travelling)
            dz = p[3] - last[3]
            if not moved or (de <= 1e-4 and abs(dz) > 0.02 * math.hypot(dx, dy)):
                self.lift += dz
            if de > 1e-4:
                self.e_max = p[4]
            if de > 1e-4 and moved:
                self.used += de
                r = self.run
                if r is not None:
                    # still the same straight stretch?  the new point must lie on its line, ahead
                    ux, uy = r[2] - r[0], r[3] - r[1]
                    n = math.hypot(ux, uy)
                    off = abs(ux * (p[2] - r[1]) - uy * (p[1] - r[0])) / n
                    ahead = ux * dx + uy * dy > 0
                    joined = abs(last[1] - r[2]) + abs(last[2] - r[3]) < 1e-3
                    if not (joined and ahead and off < 0.03 and abs(p[3] - r[4]) < 0.01 and abs(self.lift - r[5]) < 0.01):
                        self.end_run()
                        r = None
                if r is None:
                    self.run = [last[1], last[2], p[1], p[2], p[3], round(self.lift, 3), de]
                else:
                    r[2], r[3], r[6] = p[1], p[2], r[6] + de
            elif moved or de < -1e-4:
                self.end_run()                  # a move without plastic, or a retraction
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
<title>scribbler: printer</title>
<style>
  :root { color-scheme: dark; }
  html, body { height: 100%; }
  body { margin: 0; background: #14161a; color: #d8dce3; font: 14px/1.4 system-ui, sans-serif; overflow: hidden; }
  #gl { position: fixed; inset: 0; width: 100%; height: 100%; display: block; cursor: grab; touch-action: none; }
  #gl:active { cursor: grabbing; }
  aside { position: fixed; top: 12px; right: 12px; width: 232px; padding: 12px 14px; background: rgba(24,27,32,0.88);
          border: 1px solid #2c313a; border-radius: 8px; backdrop-filter: blur(4px); }
  h1 { font-size: 15px; font-weight: 600; margin: 0 0 8px; }
  table { border-collapse: collapse; width: 100%; font-variant-numeric: tabular-nums; }
  td { padding: 2px 0; } td:first-child { color: #8b93a1; } td:last-child { text-align: right; }
  .row { display: flex; flex-wrap: wrap; gap: 6px; margin-top: 10px; }
  button { background: #2a2f38; color: inherit; border: 1px solid #3a404b; border-radius: 4px; padding: 4px 9px; cursor: pointer; font: inherit; }
  button:hover { background: #343a45; } button.on { border-color: #7fd4ff; color: #bfe9ff; }
  label { display: block; margin-top: 10px; color: #8b93a1; } input[type=range] { width: 100%; margin: 2px 0 0; }
  #link { margin-top: 10px; color: #8b93a1; } #link.off { color: #e0a060; }
  #hint { position: fixed; left: 14px; bottom: 10px; color: #6b7380; font-size: 12px; }
  /* inside another page (?embed): only the picture and the buttons for it */
  .embed aside { top: auto; bottom: 8px; right: 8px; width: auto; max-width: calc(100% - 16px); padding: 6px 8px; display: flex; flex-wrap: wrap; justify-content: flex-end; gap: 6px; }
  .embed aside h1, .embed aside table, .embed aside label, .embed #link, .embed #hint, .embed #clear { display: none; }
  .embed .row { margin-top: 0; flex-wrap: nowrap; } .embed button { font-size: 12px; padding: 3px 7px; white-space: nowrap; }
  #nogl { position: fixed; inset: 0; display: none; align-items: center; justify-content: center; padding: 24px; text-align: center; }
</style></head><body>
<canvas id="gl"></canvas>
<div id="nogl">This view needs WebGL 2, which this browser does not offer.</div>
<aside>
  <h1>Simulated printer</h1>
  <table>
    <tr><td>X</td><td id="x">-</td></tr><tr><td>Y</td><td id="y">-</td></tr><tr><td>Z</td><td id="z">-</td></tr>
    <tr><td>Extruder</td><td id="e">-</td></tr>
    <tr><td>Nozzle</td><td id="th">-</td></tr><tr><td>Bed</td><td id="tb">-</td></tr>
    <tr><td>Layer</td><td id="ln">-</td></tr>
    <tr><td>Strands</td><td id="ns">0</td></tr>
    <tr><td>Filament laid</td><td id="used">0 mm</td></tr>
  </table>
  <div class="row"><button id="v-iso">Corner</button><button id="v-front">Front</button><button id="v-top">Top</button><button id="v-part">The part</button></div>
  <div class="row"><button id="machine" class="on" title="Show the machine with its moving bed, or only the bed with the part standing still">Machine</button>
    <button id="byheight" title="Colour the plastic by height instead of by layer">Colour by height</button></div>
  <label>Show layers up to <span id="cutv">all</span><input id="cut" type="range" min="0" max="0" value="0"></label>
  <div class="row"><button id="clear" title="Forget the plastic laid so far">Clear the bed</button></div>
  <div id="link">connecting</div>
</aside>
<div id="hint">drag: turn &nbsp; shift-drag or right button: move &nbsp; wheel: nearer, farther</div>
<script>
'use strict';
if (location.search.includes('embed')) document.body.classList.add('embed');
const KIND = 'ke';                               // how the machine is built (set by the server)
const SIZE = [220, 250];                         // the bed's side and the height of the build (set by the server)
const BOX = KIND === 'k1', TOP = SIZE[1];           // a box: the nozzle stays at this height, the bed comes up to it
const BED = SIZE[0], YF = BED / 2;                      // bed size; where the nozzle's line is on the machine
const canvas = document.getElementById('gl');
const gl = canvas.getContext('webgl2', { antialias: true });
if (!gl) document.getElementById('nogl').style.display = 'flex';

// ---- a little matrix arithmetic (column-major 4x4) ----
const mul = (a, b) => { const o = new Float32Array(16);
  for (let c = 0; c < 4; c++) for (let r = 0; r < 4; r++) o[c*4+r] = a[r]*b[c*4] + a[4+r]*b[c*4+1] + a[8+r]*b[c*4+2] + a[12+r]*b[c*4+3];
  return o; };
const persp = (fov, asp, n, f) => { const t = 1 / Math.tan(fov / 2), o = new Float32Array(16);
  o[0] = t / asp; o[5] = t; o[10] = (f + n) / (n - f); o[11] = -1; o[14] = 2 * f * n / (n - f); return o; };
const sub = (a, b) => [a[0]-b[0], a[1]-b[1], a[2]-b[2]], cross = (a, b) => [a[1]*b[2]-a[2]*b[1], a[2]*b[0]-a[0]*b[2], a[0]*b[1]-a[1]*b[0]];
const norm = a => { const l = Math.hypot(...a) || 1; return [a[0]/l, a[1]/l, a[2]/l]; }, dot = (a, b) => a[0]*b[0]+a[1]*b[1]+a[2]*b[2];
const look = (eye, at, up) => { const f = norm(sub(at, eye)), s = norm(cross(f, up)), u = cross(s, f);
  return new Float32Array([s[0], u[0], -f[0], 0, s[1], u[1], -f[1], 0, s[2], u[2], -f[2], 0, -dot(s, eye), -dot(u, eye), dot(f, eye), 1]); };

// ---- everything is drawn as boxes: from a to b, so wide, so high, hanging below the line a-b ----
const VS = `#version 300 es
layout(location=0) in vec3 corner;      // of a unit cube: x along (0..1), y across (-.5...5), z down (0..-1)
layout(location=1) in vec3 normal;
layout(location=2) in vec3 a;
layout(location=3) in vec3 b;
layout(location=4) in vec2 wh;
layout(location=5) in vec4 colour;      // a = layer number, or -1 for the machine
uniform mat4 view; uniform vec3 shift; uniform float cut, now, byheight, zmax;
out vec3 vn; out vec4 vc; out vec3 vp;
vec3 hue(float h) { return clamp(abs(fract(h + vec3(0., 2./3., 1./3.)) * 6. - 3.) - 1., 0., 1.); }
void main() {
  vec3 d = b - a; float len = length(d);
  vec3 along = len > 1e-6 ? d / len : vec3(1., 0., 0.);
  vec3 up = abs(along.z) > 0.99 ? vec3(0., 1., 0.) : vec3(0., 0., 1.);
  vec3 side = normalize(cross(up, along)); up = cross(along, side);
  float grow = colour.a >= 0. ? wh.x * 0.5 : 0.;            // strands overlap at their ends
  vec3 p = a + along * (corner.x * (len + 2. * grow) - grow) + side * corner.y * wh.x + up * corner.z * wh.y + shift;
  vn = along * normal.x + side * normal.y + up * normal.z; vp = p;
  vec3 c = colour.rgb;
  if (colour.a >= 0.) {
    if (byheight > 0.5) c = mix(vec3(.2), hue(0.66 - 0.66 * clamp((a.z) / max(zmax, 0.4), 0., 1.)), 0.85);
    else if (colour.a == now) c = vec3(1.0, 0.72, 0.36);                              // the layer being printed
    else c = mix(c, c * 0.82, mod(colour.a, 2.));                                     // layers told apart
  }
  vc = vec4(c, 1.);
  gl_Position = (colour.a >= 0. && colour.a > cut) ? vec4(2., 2., 2., 1.) : view * vec4(p, 1.);
}`;
const FS = `#version 300 es
precision mediump float;
in vec3 vn; in vec4 vc; in vec3 vp; out vec4 o; uniform vec3 eye;
void main() {
  vec3 n = normalize(vn), l1 = normalize(vec3(0.35, -0.5, 0.8)), l2 = normalize(vec3(-0.6, 0.4, 0.3));
  float d = 0.36 + 0.52 * max(dot(n, l1), 0.) + 0.2 * max(dot(n, l2), 0.);
  float s = pow(max(dot(reflect(-l1, n), normalize(eye - vp)), 0.), 24.) * 0.18;
  o = vec4(vc.rgb * d + s, 1.);
}`;
let prog, uni = {}, cube, plastic, machine, tailBuf;
const STRIDE = 12;                              // floats for one box: a, b, wh, colour
class Boxes {                                   // a growing buffer of boxes on the graphics card
  constructor(cap) { this.n = 0; this.cap = cap; this.data = new Float32Array(cap * STRIDE);
    this.buf = gl.createBuffer(); this.vao = gl.createVertexArray(); this.sent = 0;
    gl.bindVertexArray(this.vao); gl.bindBuffer(gl.ARRAY_BUFFER, cube);
    gl.enableVertexAttribArray(0); gl.vertexAttribPointer(0, 3, gl.FLOAT, false, 24, 0);
    gl.enableVertexAttribArray(1); gl.vertexAttribPointer(1, 3, gl.FLOAT, false, 24, 12);
    gl.bindBuffer(gl.ARRAY_BUFFER, this.buf); gl.bufferData(gl.ARRAY_BUFFER, this.data.byteLength, gl.DYNAMIC_DRAW);
    [[2, 3, 0], [3, 3, 12], [4, 2, 24], [5, 4, 32]].forEach(([i, n, off]) => { gl.enableVertexAttribArray(i);
      gl.vertexAttribPointer(i, n, gl.FLOAT, false, STRIDE * 4, off); gl.vertexAttribDivisor(i, 1); });
    gl.bindVertexArray(null); }
  clear() { this.n = 0; this.sent = 0; }
  add(a, b, w, h, col, layer) {
    if (this.n === this.cap) { const d = new Float32Array(this.cap * 2 * STRIDE); d.set(this.data); this.data = d; this.cap *= 2;
      gl.bindBuffer(gl.ARRAY_BUFFER, this.buf); gl.bufferData(gl.ARRAY_BUFFER, d.byteLength, gl.DYNAMIC_DRAW); this.sent = 0; }
    this.data.set([a[0], a[1], a[2], b[0], b[1], b[2], w, h, col[0], col[1], col[2], layer], this.n++ * STRIDE); }
  draw() {
    if (!this.n) return;
    gl.bindBuffer(gl.ARRAY_BUFFER, this.buf);
    if (this.sent < this.n) { gl.bufferSubData(gl.ARRAY_BUFFER, this.sent * STRIDE * 4, this.data, this.sent * STRIDE, (this.n - this.sent) * STRIDE); this.sent = this.n; }
    gl.bindVertexArray(this.vao); gl.drawArraysInstanced(gl.TRIANGLES, 0, 36, this.n); }
}
function setup() {
  const sh = (t, s) => { const o = gl.createShader(t); gl.shaderSource(o, s); gl.compileShader(o);
    if (!gl.getShaderParameter(o, gl.COMPILE_STATUS)) throw new Error(gl.getShaderInfoLog(o)); return o; };
  prog = gl.createProgram(); gl.attachShader(prog, sh(gl.VERTEX_SHADER, VS)); gl.attachShader(prog, sh(gl.FRAGMENT_SHADER, FS)); gl.linkProgram(prog);
  if (!gl.getProgramParameter(prog, gl.LINK_STATUS)) throw new Error(gl.getProgramInfoLog(prog));
  for (const u of ['view', 'shift', 'cut', 'now', 'byheight', 'zmax', 'eye']) uni[u] = gl.getUniformLocation(prog, u);
  // the unit cube, six faces of two triangles, each corner with its face's normal
  const F = [[[1,0,0],[0,1,0],[0,0,1]], [[-1,0,0],[0,-1,0],[0,0,1]], [[0,1,0],[-1,0,0],[0,0,1]], [[0,-1,0],[1,0,0],[0,0,1]], [[0,0,1],[1,0,0],[0,1,0]], [[0,0,-1],[0,1,0],[1,0,0]]];
  const v = [];
  for (const [n, s, t] of F) for (const [i, j] of [[-1,-1],[1,-1],[1,1],[-1,-1],[1,1],[-1,1]]) {
    const p = [0, 1, 2].map(k => (n[k] + s[k] * i + t[k] * j) / 2);          // -0.5..0.5
    v.push(p[0] + 0.5, p[1], p[2] - 0.5, n[0], n[1], n[2]); }
  cube = gl.createBuffer(); gl.bindBuffer(gl.ARRAY_BUFFER, cube); gl.bufferData(gl.ARRAY_BUFFER, new Float32Array(v), gl.STATIC_DRAW);
  plastic = new Boxes(4096); tailBuf = new Boxes(4); machine = new Boxes(128);
  gl.enable(gl.DEPTH_TEST);
}

// ---- the picture's state ----
let pos = null, epoch = -1, layers = [], curLift = null, tail = null, used = 0, connected = false, nseg = 0, zmax = 0.4;
let showMachine = true, byHeight = false, cutAt = 1e9;
const FILAMENT_AREA = Math.PI * 0.875 * 0.875, PLASTIC = [0.36, 0.55, 0.86];
function layerOf(s, peek) {                     // the layer a strand belongs to; a new one when the nozzle was lifted
  if (curLift === null || Math.abs(s[5] - curLift) > 0.08) {
    if (peek) return layers.length;             // the strand being laid starts a layer that is not counted yet
    const below = layers.length ? layers[layers.length - 1] : null;
    let h = below ? s[4] - below.z : s[4];
    if (!(h > 0.04 && h < 0.8)) h = below ? below.h : 0.2;
    layers.push({ z: s[4], h }); curLift = s[5];
    const c = document.getElementById('cut'), all = +c.value >= +c.max;
    c.max = layers.length; if (all) c.value = c.max;
  }
  return layers.length - 1;
}
function addStrand(buf, s, peek) {
  const L = layerOf(s, peek), lay = layers[Math.min(L, layers.length - 1)], h = lay ? lay.h : 0.2, len = Math.hypot(s[2] - s[0], s[3] - s[1]);
  const w = Math.min(1.6, Math.max(0.15, s[6] * FILAMENT_AREA / (Math.max(len, 0.05) * h)));
  buf.add([s[0], s[1], s[4]], [s[2], s[3], s[4]], w, h, PLASTIC, L);
  zmax = Math.max(zmax, s[4]);
}
function reset() { plastic.clear(); tailBuf.clear(); layers = []; curLift = null; tail = null; nseg = 0; zmax = 0.4;
  const c = document.getElementById('cut'); c.max = 0; c.value = 0; }

function buildMachine() {                       // rebuilt for every picture: it is few boxes
  const m = machine; m.clear();
  const P = pos || [0, 110, 110, 20, 0, 0, 0], x = P[1], y = P[2], z = P[3];
  // where the bed is and where the nozzle: the KE's bed moves in Y under a head that moves in X and Z,
  // the K1's bed moves in Z under a head that moves in X and Y
  const off = !showMachine ? [0, 0, 0] : BOX ? [0, 0, TOP - z] : [0, YF - y, 0];
  const nx = x, ny = showMachine && !BOX ? YF : y, nz = showMachine && BOX ? TOP : z;
  const bedY = off[1], bz = off[2];
  const box = (a, b, w, h, c) => m.add(a, b, w, h, c, -1);
  const steel = [0.26, 0.28, 0.32], dark = [0.13, 0.14, 0.16], alu = [0.55, 0.57, 0.61];
  // the bed: plate, and lines every 20 mm
  box([0, bedY + BED / 2, bz - 0.06], [BED, bedY + BED / 2, bz - 0.06], BED, 3, [0.17, 0.19, 0.22]);
  for (let v = 0; v <= BED; v += 20) {
    box([v, bedY, bz], [v, bedY + BED, bz], 0.5, 0.05, [0.27, 0.30, 0.35]);
    box([0, bedY + v, bz], [BED, bedY + v, bz], 0.5, 0.05, [0.27, 0.30, 0.35]); }
  box([0, bedY - 3, bz + 0.2], [14, bedY - 3, bz + 0.2], 2, 0.3, [0.85, 0.3, 0.3]);     // X, at the origin
  box([-3, bedY, bz + 0.2], [-3, bedY + 14, bz + 0.2], 2, 0.3, [0.3, 0.75, 0.4]);       // Y
  if (showMachine && BOX) {
    const lo = -45, hi = BED + 45, floor = -70, roof = TOP + 120, rail = TOP + 62;
    box([lo - 10, BED / 2, floor], [hi + 10, BED / 2, floor], hi - lo + 20, 12, dark);          // the floor
    for (const px of [lo, hi]) for (const py of [lo, hi]) box([px, py, roof], [px, py, floor], 20, 20, steel);   // the four posts
    for (const p of [lo, hi]) {                                                                 // the frame on top
      box([lo, p, roof], [hi, p, roof], 20, 20, steel); box([p, lo, roof], [p, hi, roof], 20, 20, steel); }
    for (const px of [lo + 18, hi - 18]) {
      box([px, lo + 10, rail], [px, hi - 10, rail], 14, 14, alu);                               // the two rails the bridge runs on
      box([px, BED / 2, TOP], [px, BED / 2, floor], 8, 8, alu); }                               // the screws that carry the bed
    box([BED / 2, hi - 14, TOP], [BED / 2, hi - 14, floor], 8, 8, alu);
    box([lo + 12, BED / 2, bz - 14], [hi - 12, BED / 2, bz - 14], 40, 14, dark);                // the arms under the bed
    box([BED / 2, BED / 2, bz - 14], [BED / 2, hi - 10, bz - 14], 40, 14, dark);
    box([lo + 18, ny + 22, rail], [hi - 18, ny + 22, rail], 16, 22, alu);                       // the bridge, moving in Y
  } else if (showMachine) {
    box([BED / 2, YF - 190, -12], [BED / 2, YF + 190, -12], 60, 20, dark);    // the base the bed runs on
    box([-45, YF + 30, -12], [BED + 45, YF + 30, -12], 40, 20, dark);
    for (const ux of [-32, BED + 32]) box([ux, YF + 30, 300], [ux, YF + 30, -12], 20, 40, steel);   // the two uprights
    box([-42, YF + 30, 300], [BED + 42, YF + 30, 300], 20, 20, steel);        // the bar on top
    box([-42, YF + 22, z + 62], [BED + 42, YF + 22, z + 62], 16, 22, alu);    // the X gantry, riding up and down
  }
  // the head: block, heater, nozzle
  box([nx - 21, ny + 4, nz + 70], [nx + 21, ny + 4, nz + 70], 40, 52, [0.20, 0.22, 0.26]);
  box([nx - 7, ny, nz + 18], [nx + 7, ny, nz + 18], 12, 12, [0.62, 0.45, 0.25]);
  box([nx, ny, nz + 6], [nx, ny, nz], 1.2, 1.2, [0.85, 0.68, 0.3]);
  box([nx, ny, nz + 6.5], [nx, ny, nz + 6], 5, 5, [0.85, 0.68, 0.3]);
  return off;
}

// ---- the camera: turns about a point ----
const C = BED / 2, K = BED / 220;                // the middle of the bed; how much bigger than the printers this was drawn for
const views = BOX ? { iso: [-0.62, 0.36, 980 * K, [C, C, 130 * K]], front: [0, 0.10, 800 * K, [C, C, 140 * K]], top: [0, 1.5607, 620 * K, [C, C, TOP]] }
                  : { iso: [-0.62, 0.42, 760 * K, [C, C, 70 * K]], front: [0, 0.12, 560 * K, [C, C, 90 * K]], top: [0, 1.5607, 470 * K, [C, C, 0]] };
const cam = { at: views.iso[3].slice(), dist: views.iso[2], az: views.iso[0], el: views.iso[1] };
function setView(v) { [cam.az, cam.el, cam.dist] = v; cam.at = v[3].slice(); }
function eyePos() { const c = Math.cos(cam.el); return [cam.at[0] + cam.dist * c * Math.sin(cam.az), cam.at[1] - cam.dist * c * Math.cos(cam.az), cam.at[2] + cam.dist * Math.sin(cam.el)]; }
let drag = null;
canvas.addEventListener('pointerdown', e => { drag = { x: e.clientX, y: e.clientY, pan: e.shiftKey || e.button !== 0 }; canvas.setPointerCapture(e.pointerId); });
canvas.addEventListener('pointerup', () => drag = null);
canvas.addEventListener('contextmenu', e => e.preventDefault());
canvas.addEventListener('pointermove', e => { if (!drag) return;
  const dx = e.clientX - drag.x, dy = e.clientY - drag.y; drag.x = e.clientX; drag.y = e.clientY;
  if (drag.pan) { const eye = eyePos(), f = norm(sub(cam.at, eye)), s = norm(cross(f, [0, 0, 1])), u = cross(s, f), k = cam.dist / 900;
    cam.at = cam.at.map((v, i) => v - s[i] * dx * k + u[i] * dy * k); }
  else { cam.az -= dx * 0.006; cam.el = Math.min(1.5607, Math.max(-0.2, cam.el + dy * 0.006)); } });
canvas.addEventListener('wheel', e => { e.preventDefault(); cam.dist = Math.min(2500, Math.max(15, cam.dist * Math.exp(e.deltaY * 0.0012))); }, { passive: false });

function frame() {
  const w = Math.round(canvas.clientWidth * devicePixelRatio), h = Math.round(canvas.clientHeight * devicePixelRatio);
  if (canvas.width !== w || canvas.height !== h) { canvas.width = w; canvas.height = h; }
  gl.viewport(0, 0, w, h); gl.clearColor(0.078, 0.086, 0.102, 1); gl.clear(gl.COLOR_BUFFER_BIT | gl.DEPTH_BUFFER_BIT);
  const eye = eyePos();
  const view = mul(persp(0.6, w / h, Math.max(1, cam.dist / 50), cam.dist * 6 + 2000), look(eye, cam.at, [0, 0, 1]));
  gl.useProgram(prog); gl.uniformMatrix4fv(uni.view, false, view); gl.uniform3fv(uni.eye, eye);
  gl.uniform1f(uni.byheight, byHeight ? 1 : 0); gl.uniform1f(uni.zmax, zmax);
  tailBuf.clear(); if (tail) addStrand(tailBuf, tail, true);
  gl.uniform1f(uni.now, tail && tailBuf.data[11] >= layers.length ? tailBuf.data[11] : layers.length - 1); gl.uniform1f(uni.cut, cutAt);
  const off = buildMachine();
  gl.uniform3f(uni.shift, 0, 0, 0); machine.draw();
  gl.uniform3f(uni.shift, off[0], off[1], off[2]); plastic.draw(); tailBuf.draw();
  requestAnimationFrame(frame);
}

// ---- what the page shows in words ----
const set = (id, v) => document.getElementById(id).textContent = v;
function status() {
  if (pos) { set('x', pos[1].toFixed(2) + ' mm'); set('y', pos[2].toFixed(2) + ' mm'); set('z', pos[3].toFixed(3) + ' mm');
    set('e', pos[4].toFixed(2) + ' mm'); set('th', pos[5].toFixed(1) + ' °C'); set('tb', pos[6].toFixed(1) + ' °C'); }
  const L = layers.length;
  set('ln', L ? L + ' (' + layers[L - 1].h.toFixed(2) + ' mm, top ' + layers[L - 1].z.toFixed(2) + ')' : '-');
  set('ns', nseg + (tail ? 1 : 0)); set('used', used.toFixed(1) + ' mm');
  const l = document.getElementById('link');
  l.textContent = connected ? 'following the mainboard' : 'waiting for the mainboard emulator'; l.className = connected ? '' : 'off';
}
const cut = document.getElementById('cut');
cut.oninput = () => { const all = +cut.value >= +cut.max; cutAt = all ? 1e9 : +cut.value - 1; set('cutv', all ? 'all' : cut.value); };
document.getElementById('v-iso').onclick = () => setView(views.iso);
document.getElementById('v-front').onclick = () => setView(views.front);
document.getElementById('v-top').onclick = () => setView(views.top);
document.getElementById('v-part').onclick = () => {             // look at what has been printed
  if (!plastic.n) return;
  // where the bulk of the strands is: a purge line at the bed's edge must not count
  const xs = [], ys = [];
  for (let i = 0; i < plastic.n; i++) { const d = plastic.data, o = i * STRIDE; xs.push((d[o] + d[o + 3]) / 2); ys.push((d[o + 1] + d[o + 4]) / 2); }
  xs.sort((a, b) => a - b); ys.sort((a, b) => a - b);
  const q = (v, f) => v[Math.min(v.length - 1, Math.floor(v.length * f))], trim = plastic.n > 80 ? 0.025 : 0;
  const lo = [q(xs, trim), q(ys, trim)], hi = [q(xs, 1 - trim), q(ys, 1 - trim)];
  const off = !showMachine || !pos ? [0, 0, 0] : BOX ? [0, 0, TOP - pos[3]] : [0, YF - pos[2], 0], size = Math.max(hi[0] - lo[0], hi[1] - lo[1], zmax, 10);
  cam.at = [(lo[0] + hi[0]) / 2, (lo[1] + hi[1]) / 2 + off[1], zmax / 2 + off[2]]; cam.dist = size * 3.4; cam.az = -0.7; cam.el = 0.42; };
document.getElementById('machine').onclick = e => { showMachine = !showMachine; e.target.classList.toggle('on', showMachine); };
document.getElementById('byheight').onclick = e => { byHeight = !byHeight; e.target.classList.toggle('on', byHeight); };
document.getElementById('clear').onclick = () => fetch('clear', { method: 'POST' });

if (gl) {
  setup(); requestAnimationFrame(frame);
  const es = new EventSource('events');
  es.onmessage = ev => { const m = JSON.parse(ev.data);
    if (m.epoch !== epoch) { reset(); epoch = m.epoch; }
    for (const s of m.segs) { addStrand(plastic, s); nseg++; }
    tail = m.tail; if (m.pos) pos = m.pos; used = m.used; connected = m.connected; status(); };
  es.onerror = () => { const l = document.getElementById('link'); l.textContent = 'the viewer program is not answering'; l.className = 'off'; };
}
</script></body></html>
"""

def handler(pr, kind, size=(220, 250)):
    class H(BaseHTTPRequestHandler):
        protocol_version = 'HTTP/1.1'

        def log_message(self, *a):
            pass

        def do_GET(self):
            if self.path.split('?')[0] in ('/', '/index.html'):
                body = PAGE.replace("const KIND = 'ke';", "const KIND = '%s';" % kind).replace(
                    'const SIZE = [220, 250];', 'const SIZE = [%g, %g];' % size).encode()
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
                            # the strand being laid only once all finished ones are out
                            tail = pr.run if sent == len(pr.segs) else None
                            msg = {'epoch': epoch, 'segs': segs, 'tail': tail, 'pos': pr.pos, 'used': pr.used,
                                   'connected': pr.connected}
                        self.wfile.write(b'data: ' + json.dumps(msg, separators=(',', ':')).encode() + b'\n\n')
                        self.wfile.flush()
                        time.sleep(0.04)        # 25 pictures' worth of news a second are enough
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
    kind = sys.argv[3] if len(sys.argv) > 3 else 'ke'
    if kind not in ('ke', 'k1'):
        sys.exit('MACHINE is "ke" or "k1"')
    size = (float(sys.argv[4]), float(sys.argv[5])) if len(sys.argv) > 5 else (220, 250)
    srv = ThreadingHTTPServer(('127.0.0.1', port), handler(pr, kind, size))
    srv.daemon_threads = True
    print('printer view: http://127.0.0.1:%d/' % port, flush=True)
    srv.serve_forever()

if __name__ == '__main__':
    main()
