'use strict';
// nocry-vm manager: the page.  It asks the server (manager/server.py) and draws what it says.

const $ = id => document.getElementById(id);
const el = (tag, attrs = {}, ...kids) => {
  const e = document.createElement(tag);
  for (const [k, v] of Object.entries(attrs)) {
    if (k === 'class') e.className = v; else if (k.startsWith('on')) e[k] = v; else if (v !== false && v != null) e.setAttribute(k, v);
  }
  for (const k of kids) e.append(k);
  return e;
};
async function api(path, body, raw) {
  const opt = body === undefined ? {} : raw ? { method: 'POST', body } :
    { method: 'POST', headers: { 'Content-Type': 'application/json' }, body: JSON.stringify(body) };
  const r = await fetch(path, opt);
  const j = await r.json().catch(() => ({}));
  if (!r.ok) throw new Error(j.error || r.statusText);
  return j;
}
let toastTimer;
function toast(text) { const t = $('toast'); t.textContent = text; t.hidden = false; clearTimeout(toastTimer); toastTimer = setTimeout(() => t.hidden = true, 4500); }

let current = null;         // id of the printer shown
let st = null;              // its last status
let tab = 'printer';
const history = [];         // temperatures, for the little graph

// ---- the list ----
async function loadList() {
  const list = await api('/api/machines');
  const nav = $('list');
  nav.replaceChildren();
  if (!list.length) nav.append(el('div', { class: 'none' }, 'None yet.'));
  for (const m of list) {
    nav.append(el('button', { class: m.id === current ? 'on' : '', onclick: () => select(m.id) },
      el('span', { class: 'dot' + (m.running ? ' run' : '') }), el('b', {}, m.name), el('small', {}, m.model_name + (m.mods.length ? ' + ' + m.mods.length + ' mod' + (m.mods.length > 1 ? 's' : '') : ''))));
  }
  if (!current && list.length) select(location.hash.slice(1) && list.find(m => m.id === location.hash.slice(1)) ? location.hash.slice(1) : list[0].id);
  $('empty').hidden = !!current; $('machine').hidden = !current;
}
function select(id) {
  current = id; st = null; history.length = 0; location.hash = id;
  $('view').removeAttribute('src'); $('m-note').hidden = true;
  loadList(); refresh(true); showTab(tab);
}

// ---- the printer ----
async function refresh(first) {
  if (!current) return;
  let s;
  try { s = await api('/api/machines/' + current); } catch (e) { return; }
  if (s.id !== current) return;
  const was = st && st.running;
  st = s;
  $('m-name').textContent = s.name; $('m-model').textContent = s.model_name;
  $('m-state').textContent = s.running ? 'running' : 'off'; $('m-state').className = 'state' + (s.running ? ' run' : '');
  $('m-start').hidden = s.running; $('m-stop').hidden = !s.running;
  const scr = s.screen || [480, 272], scale = scr[0] > 600 ? 0.62 : 1;
  $('screen').style.width = Math.round(scr[0] * scale) + 'px'; $('screen').style.height = Math.round(scr[1] * scale) + 'px';
  $('screen-off').hidden = s.running; $('view-off').hidden = s.running;
  if (s.running && !$('view').getAttribute('src')) setTimeout(() => { if (st && st.running) $('view').src = 'http://127.0.0.1:' + s.view_port + '/?embed'; }, was === false ? 2500 : 300);
  if (!s.running) $('view').removeAttribute('src');
  $('view-link').href = 'http://127.0.0.1:' + s.view_port + '/';
  if (first || was !== s.running) { loadList(); if (tab !== 'printer') showTab(tab); }
  drawStatus(s.printer);
}
function drawStatus(p) {
  const on = !!p;
  $('s-hotend').innerHTML = on ? p.hotend.toFixed(1) + ' °C' + (p.heating[0] ? ' <span class="heat">heating</span>' : '') : '-';
  $('s-bed').innerHTML = on ? p.bed.toFixed(1) + ' °C' + (p.heating[1] ? ' <span class="heat">heating</span>' : '') : '-';
  $('s-pos').textContent = on ? `X ${p.x.toFixed(1)}  Y ${p.y.toFixed(1)}  Z ${p.z.toFixed(2)}` : '-';
  $('s-e').textContent = on ? p.e.toFixed(1) + ' mm' : '-';
  $('row-probe').hidden = !(on && (p.touch || p.probe !== undefined));
  if (on && p.touch) $('s-probe').textContent = (p.touch.out ? 'pin out' : 'pin in') + (p.touch.pushed ? ', touching' : '');
  if (on && p.probe !== undefined) $('s-probe').textContent = p.probe ? 'closed' : 'open';
  const slow = on && p.slow > 1.005;
  $('s-slow').textContent = on ? (slow ? 'at 1/' + p.slow.toFixed(2) + ' (' + (p.slow_for.trim() || 'another printer') + ')' : 'full speed') : '-';
  $('m-speed').hidden = !slow; if (slow) $('m-speed').textContent = 'time at 1/' + p.slow.toFixed(1) + ': ' + (p.slow_for.trim() || 'slowed');
  $('s-lag').textContent = on ? p.behind_ms.map(v => v.toFixed(1)).join(' / ') + ' ms' : '-';
  const net = st && st.running && (st.settings.network || 'none') !== 'none' && st.net_port;
  $('row-net').hidden = !net; if (net) { $('s-net').href = 'http://127.0.0.1:' + st.net_port + '/'; $('s-net').textContent = '127.0.0.1:' + st.net_port; }
  if (on) { history.push([p.hotend, p.bed]); if (history.length > 240) history.shift(); }
  drawTemps();
  // lights
  const strips = on ? p.leds.filter(l => l.length) : [];
  $('leds').hidden = !strips.length;
  $('led-strips').replaceChildren(...strips.map(bytes => {
    const n = Math.floor(bytes.length / 3), row = el('div', { class: 'strip' });
    for (let i = 0; i < n; i++) row.append(el('i', { style: `background: rgb(${bytes[i * 3 + 1]}, ${bytes[i * 3]}, ${bytes[i * 3 + 2]}); box-shadow: 0 0 8px rgba(${bytes[i * 3 + 1]}, ${bytes[i * 3]}, ${bytes[i * 3 + 2]}, .7)` }));
    return row;
  }));
  // what a person can do to it
  const hands = [];
  if (on) {
    p.filament.forEach((there, i) => hands.push(hand('Filament' + (p.filament.length > 1 ? ' ' + (i + 1) : ''), there ? 'in' : 'out', !there, `filament${i}=${there ? 'out' : 'in'}`, there ? 'Take it out' : 'Put it back')));
    p.fans.forEach((f, i) => hands.push(hand(['Heat break fan', 'Mainboard fan'][i] || 'Fan ' + (i + 1), f.blocked ? 'held' : f.turning ? 'turning' : 'still', f.blocked, `fan${i}=${f.blocked ? 'ok' : 'blocked'}`, f.blocked ? 'Let go' : 'Hold it')));
    [['Nozzle thermistor', 'hotend_sensor'], ['Bed thermistor', 'bed_sensor']].forEach(([label, key], i) => hands.push(hand(label, p.sensors_open[i] ? 'unplugged' : 'plugged in', p.sensors_open[i], `${key}=${p.sensors_open[i] ? 'ok' : 'open'}`, p.sensors_open[i] ? 'Plug in' : 'Unplug')));
    [['Nozzle heater', 'hotend_heater'], ['Bed heater', 'bed_heater']].forEach(([label, key], i) => hands.push(hand(label, p.heaters_dead[i] ? 'broken' : 'working', p.heaters_dead[i], `${key}=${p.heaters_dead[i] ? 'ok' : 'dead'}`, p.heaters_dead[i] ? 'Mend' : 'Break')));
    for (const [id, key] of [['bed-x', 'tilt_x'], ['bed-y', 'tilt_y'], ['bed-b', 'bow']]) {
      if (document.activeElement !== $(id)) $(id).value = p.bed_shape[key];
      $(id + '-v').textContent = (+$(id).value).toFixed(2) + ' mm';
    }
  }
  $('hands').replaceChildren(...(hands.length ? hands : [el('div', { class: 'hint' }, 'Start the printer to get at it.')]));
  for (const id of ['bed-x', 'bed-y', 'bed-b', 'bed-flat']) $(id).disabled = !on;
}
function hand(label, state, bad, words, action) {
  return el('div', { class: 'hand' }, el('span', {}, label, el('small', {}, state)),
    el('button', { class: 'switch' + (bad ? ' bad' : ''), onclick: () => control(words) }, action));
}
async function control(words) {
  try { const r = await api(`/api/machines/${current}/control`, { words }); if (!r.ok) toast(r.error || 'The printer did not take that.'); refresh(); }
  catch (e) { toast(e.message); }
}
function drawTemps() {
  const c = $('temps'), g = c.getContext('2d'), w = c.width, h = c.height;
  g.clearRect(0, 0, w, h);
  g.strokeStyle = '#2a2f37'; g.lineWidth = 1;
  for (const t of [100, 200]) { const y = h - t / 300 * h; g.beginPath(); g.moveTo(0, y); g.lineTo(w, y); g.stroke(); }
  [['#e6b450', 0], ['#4fb8d9', 1]].forEach(([colour, k]) => {
    g.strokeStyle = colour; g.lineWidth = 1.6; g.beginPath();
    history.forEach((v, i) => { const x = i / 239 * w, y = h - Math.min(300, v[k]) / 300 * h; i ? g.lineTo(x, y) : g.moveTo(x, y); });
    g.stroke();
  });
}

// ---- its screen: a picture several times a second, clicks become touches ----
let screenBusy = false;
async function pollScreen() {
  if (current && st && st.running && tab === 'printer' && !document.hidden && !screenBusy) {
    screenBusy = true;
    try {
      const r = await fetch(`/api/machines/${current}/screen?${Date.now()}`);
      if (r.ok) { const url = URL.createObjectURL(await r.blob()), img = $('screen'), old = img.src; img.src = url; if (old.startsWith('blob:')) setTimeout(() => URL.revokeObjectURL(old), 500); }
    } catch (e) { /* off in between */ }
    screenBusy = false;
  }
  setTimeout(pollScreen, 160);
}
function touch(ev, down) {
  if (!st || !st.running) return;
  const r = $('screen').getBoundingClientRect();
  api(`/api/machines/${current}/touch`, { x: (ev.clientX - r.left) / r.width, y: (ev.clientY - r.top) / r.height, down }).catch(() => {});
}
let pressed = false;
$('screen').addEventListener('pointerdown', e => { e.preventDefault(); pressed = true; $('screen').setPointerCapture(e.pointerId); touch(e, true); });
$('screen').addEventListener('pointermove', e => { if (pressed) touch(e, null); });
$('screen').addEventListener('pointerup', e => { if (pressed) { pressed = false; touch(e, false); } });

// ---- tabs ----
function showTab(name) {
  tab = name;
  for (const b of $('tabs').children) b.classList.toggle('on', b.dataset.tab === name);
  for (const t of document.querySelectorAll('.tab')) t.hidden = t.id !== 'tab-' + name;
  if (name === 'hardware') loadHardware();
  if (name === 'logs') loadLogs(true);
  if (name === 'files') loadFiles();
  if (name === 'settings') loadSettings();
}
$('tabs').addEventListener('click', e => { if (e.target.dataset.tab) showTab(e.target.dataset.tab); });

// ---- hardware and mods ----
const pin = p => p ? p.replace(/^0:/, '').replace(/^1:/, 'tool head ').replace(/^2:/, 'bed ') : '';
async function loadHardware() {
  const id = current;
  const [hw, md] = await Promise.all([api(`/api/machines/${id}/hardware`), api(`/api/machines/${id}/mods`)]);
  if (id !== current) return;
  const d = hw.description, rows = [];
  const table = (title, head, body) => body.length ? el('div', {}, el('div', { class: 'group' }, title),
    el('table', {}, el('tr', {}, ...head.map(h => el('th', {}, h))), ...body.map(r => el('tr', {}, ...r.map((c, i) => el('td', { class: i && /^(\d:)?P[A-G]\d|tool head P|bed P/.test(c) ? 'pin' : '' }, c)))))) : '';
  $('hw-from').textContent = md.config_from === 'printer' ? 'Read from the printer\'s own printer.cfg, as it is now.' : 'Read from the firmware\'s printer.cfg; the printer has not been started yet.';
  rows.push(table('Chips', ['Chip', 'Type', 'Firmware', 'Line to the board'], hw.chips.map(c => [c.name, c.chip, c.firmware || '', (d.mcus.find(m => m.name === c.name) || {}).serial || ''])));
  if (d.axes) rows.push(table('Motors' + (d.corexy ? ' (CoreXY: the first two move the head together)' : ''), ['Motor', 'Step', 'Direction', 'Steps per mm', 'Stops at'],
    d.axes.map((a, i) => [['X', 'Y', 'Z', 'Extruder'][i], pin(a.step), pin(a.dir), a.steps_per_mm.toFixed(2), a.stop ? 'switch ' + pin(a.stop) : i < 2 && d.sensorless ? 'the frame (driver feels it)' : i === 2 ? 'the probe' : ''])));
  const probes = [];
  if (d.touch) probes.push(['CR-Touch', pin(d.touch.signal), 'servo probe, control ' + pin(d.touch.control)]);
  if (d.probe && d.probe.pin) probes.push(['Switch probe', pin(d.probe.pin), 'closes ' + d.probe.z + ' mm over the bed']);
  (d.gauges || []).forEach((g, i) => probes.push([g.clock ? 'Load cell ' + (i + 1) : 'Pressure sensor', pin(g.data) || 'analogue input ' + g.adc_channel + (g.adc_mcu ? ' on chip ' + g.adc_mcu : ''), g.clock ? 'HX711' + (d.gauges.length > 1 ? ', under the bed' : ', at the nozzle') : 'piezo, behind the nozzle']));
  if (d.accel) probes.push(['Accelerometer', pin(d.accel.cs), 'ADXL345 on the tool head']);
  rows.push(table('Probes and sensors', ['Part', 'Pin', ''], probes));
  const heat = [];
  if (d.hotend) heat.push(['Nozzle', pin(d.hotend.pin), 'thermistor on input ' + d.hotend.adc_channel]);
  if (d.bed) heat.push(['Bed', pin(d.bed.pin), 'thermistor on input ' + d.bed.adc_channel]);
  if (d.chamber) heat.push(['Chamber', '', 'thermistor on input ' + d.chamber.channel]);
  (d.thermistors || []).forEach(t => heat.push([t.name, '', 'thermistor on input ' + t.channel]));
  rows.push(table('Heat', ['', 'Heater', 'Sensor'], heat));
  const misc = [];
  (d.fans || []).forEach((f, i) => misc.push([['Heat break fan', 'Mainboard fan'][i] || 'Fan', pin(f.tach), 'speed signal; switched by ' + pin(f.drive0)]));
  Object.values(d.held_low || {}).forEach((p, i) => misc.push(['Filament switch ' + (i + 1), pin(p), '']));
  (d.leds || []).forEach(l => misc.push(['Lights "' + l.name + '"', pin(l.pin), l.count + ' WS2812']));
  rows.push(table('Fans, switches, lights', ['Part', 'Pin', ''], misc));
  $('hw').replaceChildren(...rows.filter(Boolean));

  const groups = {};
  for (const m of md.mods) (groups[m.group] = groups[m.group] || []).push(m);
  const out = [];
  for (const [g, list] of Object.entries(groups)) {
    out.push(el('div', { class: 'group' }, g));
    for (const m of list) {
      const btn = !m.available ? el('span', { class: 'badge warn' }, 'not yet') :
        m.installed ? el('button', { class: 'btn small danger', onclick: () => setMod(m, false) }, 'Remove') :
        el('button', { class: 'btn small primary', onclick: () => askMod(m, md.free_pins) }, 'Install');
      out.push(el('div', { class: 'mod' + (m.available ? '' : ' off') },
        el('div', {}, el('b', {}, m.name), m.installed ? el('span', { class: 'badge ok' }, 'installed' + (md.in_config.includes(m.id) ? '' : ', at next start')) : ''), btn,
        el('p', {}, m.summary), m.why_not ? el('p', { class: 'why' }, m.why_not) : '',
        m.installed && Object.keys(m.values).length ? el('p', { class: 'pin' }, Object.entries(m.values).map(([k, v]) => k + ': ' + v).join('   ')) : ''));
    }
  }
  $('mods').replaceChildren(...out);
}
let modAsk = null;
function askMod(m, free) {
  modAsk = m;
  $('mod-title').textContent = m.name; $('mod-text').textContent = m.summary; $('mod-sim').textContent = m.simulated;
  $('mod-params').replaceChildren(...m.params.map(p => {
    let input;
    if (p.kind === 'pin') {
      const pins = p.analogue ? free.filter(x => /P(A[0-7]|B[01]|C[0-5])$/.test(x)) : free;
      input = el('select', { id: 'mp-' + p.key }, ...pins.map(x => el('option', { value: x }, x.includes(':') ? x.replace('nozzle_mcu:', 'tool head ').replace('leveling_mcu:', 'bed ') : 'mainboard ' + x)));
    } else if (p.kind === 'choice') input = el('select', { id: 'mp-' + p.key }, ...p.choices.map(c => el('option', { value: c, selected: c === p.default }, c)));
    else input = el('input', { id: 'mp-' + p.key, type: 'number', min: p.min, max: p.max, value: p.default });
    return el('label', {}, p.label, input);
  }));
  $('dlg-mod').showModal();
}
$('dlg-mod').addEventListener('close', () => {
  if ($('dlg-mod').returnValue !== 'go' || !modAsk) return;
  const values = {};
  for (const p of modAsk.params) values[p.key] = p.kind === 'int' ? +$('mp-' + p.key).value : $('mp-' + p.key).value;
  setMod(modAsk, true, values);
});
async function setMod(m, install, values) {
  try {
    const r = await api(`/api/machines/${current}/mod`, { id: m.id, install, values });
    toast(r.restart ? `${install ? 'Installed' : 'Removed'}: switch the printer off and on for it, as you would to fit a part.` : install ? 'Installed. It is there at the next start.' : 'Removed.');
    loadHardware(); loadList();
  } catch (e) { toast(e.message); }
}

// ---- logs ----
let logTimer;
async function loadLogs(rebuild) {
  clearTimeout(logTimer);
  if (tab !== 'logs' || !current) return;
  if (rebuild) {
    const hw = await api(`/api/machines/${current}/hardware`).catch(() => ({ chips: [] }));
    const keep = $('log-which').value, opts = [['klippy', 'Klipper\'s log'], ['console', 'The board\'s console']];
    for (const c of hw.chips) opts.push(['wire-' + c.name, `Klipper and the ${c.name} chip, decoded`]);
    for (const c of hw.chips) opts.push([c.name, `The ${c.name} chip's emulator`]);
    opts.push(['launch', 'The launcher']);
    $('log-which').replaceChildren(...opts.map(([v, t]) => el('option', { value: v }, t)));
    if (opts.some(o => o[0] === keep)) $('log-which').value = keep;
  }
  try {
    const r = await api(`/api/machines/${current}/log?name=${$('log-which').value}&lines=400`);
    const pre = $('log'), bottom = pre.scrollTop + pre.clientHeight >= pre.scrollHeight - 30;
    pre.textContent = r.text || '(nothing yet)';
    if ($('log-follow').checked && (bottom || rebuild)) pre.scrollTop = pre.scrollHeight;
    $('log-hint').textContent = $('log-which').value === 'klippy' ? 'read from the printer\'s storage; a few seconds behind' : '';
  } catch (e) { $('log').textContent = e.message; }
  if ($('log-follow').checked) logTimer = setTimeout(() => loadLogs(false), 3000);
}
$('log-which').onchange = () => loadLogs(false); $('log-refresh').onclick = () => loadLogs(false); $('log-follow').onchange = () => loadLogs(false);

// ---- files ----
async function loadFiles() {
  const id = current, list = await api(`/api/machines/${id}/files`).catch(() => []);
  if (id !== current) return;
  $('files-lead').textContent = st && st.running ? 'Files can be put on it while it is off (it has no network to send them over yet).' : 'These are in the printer\'s storage and show on its Files page.';
  $('files').replaceChildren(...(list.length ? list.map(f => el('div', { class: 'file' }, el('span', {}, f.name), el('span', { class: 'hint' }, (f.bytes / 1048576).toFixed(1) + ' MB'))) : [el('div', { class: 'hint' }, 'No files, or the printer has not been started yet.')]));
  $('upload-btn').style.opacity = st && st.running ? .5 : 1;
}
$('upload').onchange = async e => {
  const f = e.target.files[0]; if (!f) return;
  try { await api(`/api/machines/${current}/upload?name=${encodeURIComponent(f.name)}`, await f.arrayBuffer(), true); toast(f.name + ' is on the printer.'); loadFiles(); }
  catch (err) { toast(err.message); }
  e.target.value = '';
};

// ---- settings ----
function loadSettings() {
  if (!st) return;
  const s = st.settings || {};
  const names = { none: 'None', wifi: 'Wi-Fi', ethernet: 'Ethernet' };
  $('set-network').replaceChildren(...st.networks.map(n => el('option', { value: n }, names[n])));
  $('set-network-hint').textContent = st.networks.includes('ethernet') && st.networks[0] !== 'ethernet' ?
    'This printer has no Ethernet socket, but its mainboard has the place for one and its firmware the driver: choosing Ethernet fits it.' :
    'The network is the emulator\'s own; the printer\'s web page is put on a port of this computer.';
  $('set-name').value = st.name; $('set-network').value = s.network || 'none';
  $('set-busy').value = s.busy_slow || ''; $('set-probe').value = s.probe_slow || ''; $('set-lag').value = s.lag_slow || '';
}
$('set-save').onclick = async () => {
  await api(`/api/machines/${current}/settings`, { name: $('set-name').value, network: $('set-network').value,
    busy_slow: $('set-busy').value, probe_slow: $('set-probe').value, lag_slow: $('set-lag').value });
  toast('Saved.'); refresh(true);
};
$('delete').onclick = async () => {
  if (!confirm(`Delete "${st.name}" and its storage?`)) return;
  try { await api(`/api/machines/${current}/delete`, {}); current = null; loadList(); } catch (e) { toast(e.message); }
};

// ---- start, stop ----
$('m-start').onclick = async () => {
  $('m-start').disabled = true;
  try { const r = await api(`/api/machines/${current}/start`, {}); $('m-note').hidden = !r.note; $('m-note').textContent = r.note || ''; }
  catch (e) { toast(e.message); }
  $('m-start').disabled = false; setTimeout(() => refresh(true), 1500);
};
$('m-stop').onclick = async () => { try { await api(`/api/machines/${current}/stop`, {}); } catch (e) { toast(e.message); } refresh(true); };
for (const [id, key] of [['bed-x', 'bed_tilt_x'], ['bed-y', 'bed_tilt_y'], ['bed-b', 'bed_bow']]) {
  $(id).oninput = () => $(id + '-v').textContent = (+$(id).value).toFixed(2) + ' mm';
  $(id).onchange = () => control(`${key}=${$(id).value}`);
}
$('bed-flat').onclick = () => control('bed_tilt_x=0 bed_tilt_y=0 bed_bow=0');

// ---- a new printer ----
let pick = null;
async function newPrinter() {
  const [models, images] = await Promise.all([api('/api/models'), api('/api/images')]);
  pick = null;
  $('models').replaceChildren(...models.map(m => {
    const b = el('button', { class: 'model', type: 'button', onclick: () => { pick = m.id; for (const x of $('models').children) x.classList.toggle('on', x === b); if (!$('new-name').value) $('new-name').placeholder = 'My ' + m.name; } },
      el('b', {}, m.name, el('span', { class: 'badge ' + (m.state === 'works' ? 'ok' : 'warn') }, m.state === 'works' ? 'works' : 'not tried yet')),
      el('p', {}, m.about), el('p', {}, m.firmware_at_hand ? 'Firmware at hand.' : m.can_fetch ? 'Firmware will be fetched with nocry.' : 'Needs its firmware package in ~/nocry-work/firmware.'));
    return b;
  }));
  $('new-image').replaceChildren(el('option', { value: '' }, 'New, from the firmware'), ...images.map(i => el('option', { value: i }, 'A copy of ' + i)));
  $('new-log').hidden = true; $('new-go').disabled = false; $('new-name').value = '';
  $('dlg-new').showModal();
}
$('new').onclick = newPrinter;
$('new-go').onclick = async e => {
  e.preventDefault();
  if (!pick) return toast('Choose a model.');
  const name = $('new-name').value.trim() || $('new-name').placeholder;
  $('new-go').disabled = true; $('new-log').hidden = false; $('new-log').textContent = 'starting';
  try {
    let job = await api('/api/machines', { name, model: pick, image: $('new-image').value });
    while (!job.done) { await new Promise(r => setTimeout(r, 700)); job = await api('/api/jobs/' + job.id); $('new-log').textContent = job.log.join('\n'); $('new-log').scrollTop = 1e6; }
    if (job.error) { $('new-go').disabled = false; return; }
    $('dlg-new').close(); current = null; await loadList(); select(job.result.id);
  } catch (err) { $('new-log').textContent = err.message; $('new-go').disabled = false; }
};

loadList(); pollScreen();
setInterval(() => { if (!document.hidden) refresh(); }, 1000);
setInterval(loadList, 5000);
