#!/usr/bin/env python3
"""nocry-vm manager: emulated printers in a browser - make them, start them, watch them, change them.

  manager/server.py [--port 8200] [--no-browser]

A printer here is a directory under $NOCRY_VM_WORK/machines (default ~/nocry-work/vm/machines):
its eMMC image, the Klipper configuration and microcontroller firmware taken from its
firmware, and what is installed on it (manager/mods.py).  Starting one runs run-machine.sh
without a window; the page shows the printer's screen and takes clicks for touches, shows the
simulated machine (tools/printer-view.py) and lets one do to the printer what one could do
to a real one: take the filament out, hold a fan, unplug a thermistor, bend the bed.

Nothing here needs more than Python's own library and the tools the project already uses
(nocry, unsquashfs, debugfs).  It listens on 127.0.0.1 only.
"""
import glob, importlib.util, json, os, re, shutil, signal, socket, struct, subprocess, sys, threading, time, zlib
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import urlparse, parse_qs

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(HERE)
WORK = os.environ.get('NOCRY_VM_WORK', os.path.expanduser('~/nocry-work/vm'))
MACHINES = os.path.join(WORK, 'machines')
CACHE = os.path.join(WORK, 'cache')
FIRMWARE_DIRS = [os.path.expanduser('~/nocry-work/firmware'), os.path.expanduser('~/.local/share/nocry/firmware')]
IMAGE_BYTES = 7819231232
sys.path.insert(0, HERE)
import mods as modlib

def load_tool(name):
    spec = importlib.util.spec_from_file_location(name.replace('-', '_'), os.path.join(REPO, 'tools', name + '.py'))
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module

printer_desc = load_tool('printer-desc')
MODELS = json.load(open(os.path.join(HERE, 'models.json')))

def model(model_id):
    for m in MODELS:
        if m['id'] == model_id:
            return m
    return None

# ---- small things -------------------------------------------------------------------------

def run(cmd, **kw):
    return subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, **kw)

def slug(name):
    s = re.sub(r'[^a-z0-9]+', '-', name.lower()).strip('-') or 'printer'
    n, out = 1, s
    while os.path.exists(os.path.join(MACHINES, out)):
        n += 1
        out = '%s-%d' % (s, n)
    return out

def partition(image, name):
    """byte offset of a GPT partition of the image, by name"""
    with open(image, 'rb') as f:
        f.seek(512)
        h = f.read(92)
        if h[:8] != b'EFI PART':
            return None
        lba, count, size = struct.unpack_from('<QII', h, 72)
        f.seek(lba * 512)
        for _ in range(count):
            e = f.read(size)
            first = struct.unpack_from('<Q', e, 32)[0]
            if first and e[56:128].decode('utf-16le').rstrip('\0') == name:
                return first * 512
    return None

def debugfs(image, offset, command, write=False):
    r = subprocess.run(['debugfs'] + (['-w'] if write else ['-c']) + ['-R', command, '%s?offset=%d' % (image, offset)],
                       stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    return r.stdout

def firmware_dictionary(path):
    """the dictionary a Klipper firmware carries: its commands and its configuration"""
    b = open(path, 'rb').read()
    for i in range(len(b) - 2):
        if b[i] == 0x78 and b[i + 1] in (0x01, 0x9c, 0xda):
            try:
                return json.loads(zlib.decompressobj().decompress(b[i:]))
            except Exception:
                pass
    return None

class Qmp:
    """one question to an emulator's QMP socket"""
    def __init__(self, path, timeout=3):
        self.s = socket.socket(socket.AF_UNIX)
        self.s.settimeout(timeout)
        self.s.connect(path)
        self.f = self.s.makefile('rw')
        self.f.readline()
        self.cmd('qmp_capabilities')

    def cmd(self, execute, /, **arguments):
        msg = {'execute': execute}
        if arguments:
            msg['arguments'] = arguments
        self.f.write(json.dumps(msg) + '\n')
        self.f.flush()
        while True:
            line = self.f.readline()
            if not line:
                raise OSError('the emulator hung up')
            r = json.loads(line)
            if 'return' in r or 'error' in r:
                return r

    def close(self):
        try:
            self.s.close()
        except OSError:
            pass

def qmp(sock, execute, /, **arguments):
    q = Qmp(sock)
    try:
        return q.cmd(execute, **arguments)
    finally:
        q.close()

# ---- jobs: things that take a while (making a printer) --------------------------------------

JOBS = {}

class Job:
    def __init__(self, title):
        self.id = '%x' % int(time.time() * 1000)
        self.title, self.log, self.done, self.error, self.result = title, [], False, None, None
        JOBS[self.id] = self

    def say(self, text):
        self.log.append(text)

    def sh(self, cmd, **kw):
        self.say('$ ' + ' '.join(os.path.basename(c) if i == 0 else c for i, c in enumerate(cmd)))
        kw.setdefault('cwd', MACHINES)          # nocry keeps a log of the identities it makes where it is run
        r = run(cmd, **kw)
        tail = [l for l in r.stdout.replace('\r', '\n').split('\n') if l.strip()][-4:]
        for line in tail:
            self.say('  ' + line[:200])
        if r.returncode:
            raise RuntimeError('%s failed' % os.path.basename(cmd[0]))
        return r.stdout

    def json(self):
        return {'id': self.id, 'title': self.title, 'log': self.log[-60:], 'done': self.done, 'error': self.error,
                'result': self.result}

def start_job(title, fn, *args):
    job = Job(title)

    def work():
        try:
            job.result = fn(job, *args)
        except Exception as e:
            job.error = str(e)
            job.say('failed: %s' % e)
        job.done = True
    threading.Thread(target=work, daemon=True).start()
    return job

# ---- firmware -------------------------------------------------------------------------------

def find_firmware(patterns):
    for d in FIRMWARE_DIRS:
        for pat in patterns:
            hits = sorted(glob.glob(os.path.join(d, pat)))
            if hits:
                return hits[-1]
    return None

def firmware_for(m, job=None):
    """(os firmware, boot firmware or None) for a model; fetched with nocry when not at hand"""
    fw = m['firmware']
    path = find_firmware(fw.get('files', []))
    if not path and fw.get('fetch'):
        if job:
            job.say('fetching the firmware with nocry (%s)' % fw['fetch'])
        r = run(['nocry', 'fetch', fw['fetch'], 'latest'])
        last = [l for l in r.stdout.split('\n') if l.strip()][-1:] or ['']
        if r.returncode or not os.path.exists(last[0].strip()):
            raise RuntimeError('nocry fetch %s: %s' % (fw['fetch'], last[0][:200]))
        path = last[0].strip()
    if not path:
        raise RuntimeError('no firmware for the %s: put one of %s into %s' % (m['name'], fw.get('files'), FIRMWARE_DIRS[0]))
    boot = None
    if not path.endswith('.ingenic'):       # an update file has no boot loader in it
        boot = find_firmware(fw.get('boot', []))
        if not boot:
            raise RuntimeError('the %s\'s firmware is an update file without a boot loader; a .ingenic package of '
                               'the same board family is needed for that (%s)' % (m['name'], fw.get('boot')))
    return path, boot

def unpacked(fw_path, job):
    """the firmware's Klipper files (configurations and chip firmware), unpacked once"""
    out = os.path.join(CACHE, os.path.basename(fw_path))
    root = os.path.join(out, 'root')
    if not os.path.isdir(os.path.join(root, 'usr/share/klipper/config')):
        os.makedirs(out, exist_ok=True)
        job.sh(['nocry', 'unpack', fw_path, out])
        shutil.rmtree(root, ignore_errors=True)
        job.sh(['unsquashfs', '-q', '-n', '-d', root, os.path.join(out, 'rootfs.squashfs'),
                'usr/share/klipper/config', 'usr/share/klipper/fw'])
        for junk in ('rootfs.squashfs', 'kernel.bin', 'rtos.bin'):
            if os.path.exists(os.path.join(out, junk)):
                os.unlink(os.path.join(out, junk))
    return root

# ---- machines -------------------------------------------------------------------------------

class Machine:
    def __init__(self, mid):
        self.id = mid
        self.dir = os.path.join(MACHINES, mid)
        self.run_dir = os.path.join(self.dir, 'run')
        self.image = os.path.join(self.dir, 'disk.img')
        self.meta = json.load(open(os.path.join(self.dir, 'machine.json')))
        self.model = model(self.meta['model']) or {'name': self.meta['model'], 'pad': 'nebula'}
        self.lock = threading.Lock()
        self.screen = (0, b'')

    def save(self):
        tmp = os.path.join(self.dir, 'machine.json.new')
        json.dump(self.meta, open(tmp, 'w'), indent=1)
        os.replace(tmp, os.path.join(self.dir, 'machine.json'))

    # -- what it is made of

    def chips(self):
        try:
            return json.load(open(os.path.join(self.dir, 'printer.json')))['mcus']
        except (OSError, ValueError, KeyError):
            return []

    def sock(self, name):
        return os.path.join(self.run_dir, name)

    def first_chip(self):
        chips = self.chips()
        return chips[0]['name'] if chips else 'mcu'

    def running(self):
        p = self.sock('pad-qmp.sock')
        if not os.path.exists(p):
            return False
        try:
            Qmp(p, 1).close()
            return True
        except OSError:
            return False

    # -- its configuration: the firmware's, or what the printer has made of it since

    def data_offset(self):
        return partition(self.image, 'userdata')

    def read_config(self):
        """printer.cfg and the files next to it, as the printer will read them: {'name': text}; and where from"""
        files, where = {}, 'firmware'
        off = self.data_offset()
        if off:
            listing = debugfs(self.image, off, 'ls -p /printer_data/config').decode('latin1')
            names = [l.split('/')[5] for l in listing.split('\n') if l.count('/') >= 6]
            if 'printer.cfg' in names:
                where = 'printer'
                for n in names:
                    if n.endswith('.cfg') and not re.match(r'printer-\d', n):
                        files[n] = debugfs(self.image, off, 'cat /printer_data/config/%s' % n).decode('utf-8', 'replace')
        base = os.path.join(self.dir, 'cfg')
        for f in sorted(os.listdir(base)) if os.path.isdir(base) else []:
            if f.endswith('.cfg') and f not in files:
                files[f] = open(os.path.join(base, f), encoding='utf-8', errors='replace').read()
        return files, where

    def write_config(self, name, text):
        """put a configuration file into the printer's own storage (it must be off)"""
        off = self.data_offset()
        tmp = os.path.join(self.dir, 'cfg-write.tmp')
        open(tmp, 'w', encoding='utf-8').write(text)
        debugfs(self.image, off, 'rm /printer_data/config/%s' % name, write=True)
        debugfs(self.image, off, 'write %s /printer_data/config/%s' % (tmp, name), write=True)
        os.unlink(tmp)

    def add_klippy_files(self, files):
        """Klipper modules a mod needs and the firmware lacks, into the printer's overlay over its system"""
        off = partition(self.image, 'rootfs_data')
        if not off or not files:
            return
        there = debugfs(self.image, off, 'ls -p /upper/usr/share/klipper/klippy/extras').decode('latin1')
        made = False
        for name, url in files.items():
            if '/%s/' % name in there:
                continue
            src = os.path.join(CACHE, 'klipper', name)
            if not os.path.exists(src):
                os.makedirs(os.path.dirname(src), exist_ok=True)
                r = run(['curl', '-sfL', '-o', src + '.part', url])
                if r.returncode:
                    raise RuntimeError('could not fetch Klipper\'s %s from %s' % (name, url))
                os.replace(src + '.part', src)
            if not made:
                path = '/upper'
                for part in 'usr/share/klipper/klippy/extras'.split('/'):
                    path += '/' + part
                    debugfs(self.image, off, 'mkdir %s' % path, write=True)
                made = True
            debugfs(self.image, off, 'write %s /upper/usr/share/klipper/klippy/extras/%s' % (src, name), write=True)

    def chip_table(self):
        """for mods: each chip with the pins its firmware keeps for itself and what its firmware can do"""
        out = []
        fwdir = os.path.join(self.dir, 'fw')
        for c in self.chips():
            d = firmware_dictionary(os.path.join(fwdir, c['firmware'])) if c.get('firmware') else None
            cfg = d['config'] if d else {}
            reserved = [p for k, v in cfg.items() if k.startswith('RESERVE_PINS') or k == 'INITIAL_PINS' for p in v.split(',')]
            out.append({'name': c['name'], 'cfg_name': {'nozzle': 'nozzle_mcu', 'bed': 'leveling_mcu'}.get(c['name'], c['name']),
                        'reserved': reserved, 'chip': cfg.get('MCU', c.get('family', '')),
                        'commands': sorted(d['commands']) if d else [], 'firmware': c.get('firmware')})
        return out

    def prepare(self):
        """before a start: the configuration with its mods, into the printer if it changed; the description"""
        files, where = self.read_config()
        text = files.get('printer.cfg', '')
        want = self.meta.get('mods', {})
        new = text
        for mid in modlib.installed(text):
            if mid not in want:
                new = modlib.strip_mod(new, mid)
        for mid, params in want.items():
            m = modlib.by_id(mid)
            if m and m.available:
                new = m.apply(new, params)
                if where == 'printer':
                    self.add_klippy_files(m.klippy_files)
        note = None
        if new != text:
            if where == 'printer':
                self.write_config('printer.cfg', new)
            else:
                note = 'This printer has not been started yet, so it has no configuration of its own to put the ' \
                       'mods into: start it once, stop it, and start it again.'
                new = text
        files['printer.cfg'] = new
        cdir = os.path.join(self.dir, 'cfg-now')
        shutil.rmtree(cdir, ignore_errors=True)
        os.makedirs(cdir)
        for n, t in files.items():
            open(os.path.join(cdir, n), 'w', encoding='utf-8').write(t)
        d, guesses = printer_desc.describe(os.path.join(cdir, 'printer.cfg'), os.path.join(self.dir, 'fw'))
        json.dump(d, open(os.path.join(self.dir, 'printer.json'), 'w'), indent=1)
        return note

    # -- running it

    def start(self):
        with self.lock:
            if self.running():
                return {'ok': True}
            note = self.prepare()
            shutil.rmtree(self.run_dir, ignore_errors=True)
            os.makedirs(self.run_dir)
            env = dict(os.environ, RUN=self.run_dir, VIEW=str(self.meta['view_port']), PAD=self.model.get('pad', 'nebula'))
            for k in ('BUSY_SLOW', 'PROBE_SLOW', 'LAG_SLOW', 'SLOW'):
                if self.meta.get('settings', {}).get(k.lower()):
                    env[k] = str(self.meta['settings'][k.lower()])
            net = self.meta.get('settings', {}).get('network', 'none')
            args = ['-display', 'none']
            if net == 'none':
                args += ['-nic', 'none']
            else:                       # the emulator's own little network; the printer's servers on ports of this host
                if not self.meta.get('net_port'):
                    self.meta['net_port'] = free_port('net_port', 8401, 4)
                p = self.meta['net_port']
                args += ['-nic', 'user,' + ','.join('hostfwd=tcp:127.0.0.1:%d-:%d' % (p + i, g)
                                                    for i, g in enumerate(GUEST_PORTS))]
            if net == 'ethernet':
                env['ETHERNET'] = '1'
            log = open(os.path.join(self.dir, 'launch.log'), 'w')
            subprocess.Popen([os.path.join(REPO, 'run-machine.sh'), self.image, os.path.join(self.dir, 'printer.json'),
                              os.path.join(self.dir, 'fw')] + args, env=env, stdout=log, stderr=log,
                             stdin=subprocess.DEVNULL, start_new_session=True, cwd=REPO)
            self.meta['started'] = time.time()
            self.save()
            return {'ok': True, 'note': note}

    def stop(self):
        with self.lock:
            for path in glob.glob(os.path.join(self.run_dir, '*-qmp.sock')):
                try:
                    qmp(path, 'quit')
                except (OSError, ValueError):
                    pass
            for _ in range(30):
                if not self.running():
                    break
                time.sleep(0.1)
            return {'ok': True}

    def status(self):
        s = {'id': self.id, 'name': self.meta['name'], 'model': self.meta['model'], 'model_name': self.model['name'],
             'running': self.running(), 'view_port': self.meta['view_port'], 'mods': self.meta.get('mods', {}),
             'settings': self.meta.get('settings', {}), 'started': self.meta.get('started'),
             'screen': self.model.get('screen'), 'kinematics': self.model.get('kinematics'),
             'networks': self.model.get('networks', ['none', 'wifi']), 'net_port': self.meta.get('net_port')}
        if s['running']:
            try:
                r = qmp(self.sock('%s-qmp.sock' % self.first_chip()), 'qom-get', path='/machine', property='status')
                s['printer'] = json.loads(r['return'])
            except (OSError, ValueError, KeyError):
                s['printer'] = None
        return s

    def control(self, words):
        return qmp(self.sock('%s-qmp.sock' % self.first_chip()), 'qom-set', path='/machine', property='control', value=words)

    def screenshot(self):
        now = time.time()
        if now - self.screen[0] < 0.12:
            return self.screen[1]
        path = self.sock('screen.png')
        with self.lock:
            r = qmp(self.sock('pad-qmp.sock'), 'screendump', filename=path, format='png')
            if 'error' in r:
                return b''
            data = open(path, 'rb').read()
        self.screen = (now, data)
        return data

    def touch(self, x, y, down):
        """x, y from 0 to 1 across the picture"""
        ev = [{'type': 'abs', 'data': {'axis': 'x', 'value': int(max(0, min(1, x)) * 32767)}},
              {'type': 'abs', 'data': {'axis': 'y', 'value': int(max(0, min(1, y)) * 32767)}}]
        q = Qmp(self.sock('pad-qmp.sock'))
        try:
            q.cmd('input-send-event', events=ev)
            if down is not None:
                q.cmd('input-send-event', events=[{'type': 'btn', 'data': {'button': 'left', 'down': bool(down)}}])
        finally:
            q.close()

    # -- looking in

    def log(self, which, lines=200):
        chips = [c['name'] for c in self.chips()]
        if which == 'console':
            path = self.sock('console.log')
        elif which == 'launch':
            path = os.path.join(self.dir, 'launch.log')
        elif which in chips:
            path = self.sock('%s.err' % which)
        elif which == 'klippy':
            off = self.data_offset()
            data = debugfs(self.image, off, 'cat /printer_data/logs/klippy.log') if off else b''
            text = data[-400000:].decode('utf-8', 'replace')
            keep = [l for l in text.split('\n') if not l.startswith(('Stats ', 'Receive: ', 'Sent ')) and 'Stats ' not in l[:90]]
            return '\n'.join(keep[-lines:])
        elif which.startswith('wire-') and which[5:] in chips:
            return self.wire(which[5:], lines)
        else:
            return ''
        try:
            with open(path, 'rb') as f:
                f.seek(0, 2)
                f.seek(max(0, f.tell() - 200000))
                return '\n'.join(f.read().decode('utf-8', 'replace').replace('\r', '').split('\n')[-lines:])
        except OSError:
            return ''

    def wire(self, chip, lines):
        """the last messages between Klipper and a chip, decoded"""
        proto = load_tool('klipper-proto')
        fw = next((c.get('firmware') for c in self.chips() if c['name'] == chip), None)
        d = firmware_dictionary(os.path.join(self.dir, 'fw', fw)) if fw else None
        if not d:
            return 'no dictionary for this chip\'s firmware'
        dic = proto.Dictionary(d)
        try:
            with open(self.sock('tap-%s.log' % chip), 'rb') as f:
                f.seek(0, 2)
                f.seek(max(0, f.tell() - 60000))
                raw = f.read().decode('ascii', 'replace').split('\n')[1:]
        except OSError:
            return ''
        bufs, out = {'>': bytearray(), '<': bytearray()}, []
        for line in raw:
            p = line.split()
            if len(p) != 3:
                continue
            try:
                bufs[p[1]] += bytes.fromhex(p[2])
            except ValueError:
                continue
            for seq, payload in proto.split_blocks(bufs[p[1]]):
                for m in dic.decode(payload) or []:
                    out.append('%10.3f  %s  %s' % (float(p[0]), 'Klipper ->' if p[1] == '>' else '<- chip   ', m))
        return '\n'.join(out[-lines:])

    def files(self):
        off = self.data_offset()
        if not off:
            return []
        out = []
        for l in debugfs(self.image, off, 'ls -p /printer_data/gcodes').decode('utf-8', 'replace').split('\n'):
            p = l.split('/')
            if len(p) >= 7 and p[5].lower().endswith(('.gcode', '.g')):
                out.append({'name': p[5], 'bytes': int(p[6] or 0)})
        return out

    def summary(self):
        s = {'id': self.id, 'name': self.meta['name'], 'model': self.meta['model'], 'model_name': self.model['name'],
             'running': self.running(), 'mods': list(self.meta.get('mods', {}))}
        return s

_machines = {}

def machine(mid):
    if not re.fullmatch(r'[a-z0-9-]+', mid or '') or not os.path.exists(os.path.join(MACHINES, mid, 'machine.json')):
        return None
    if mid not in _machines:
        _machines[mid] = Machine(mid)
    return _machines[mid]

def machines():
    out = []
    for d in sorted(glob.glob(os.path.join(MACHINES, '*', 'machine.json'))):
        m = machine(os.path.basename(os.path.dirname(d)))
        if m:
            out.append(m)
    return out

GUEST_PORTS = (80, 9999, 4408, 7125)       # its web page, Creality's LAN protocol, and Fluidd and Moonraker where installed

def free_port(key, first, step=1):
    used = {m.meta.get(key) for m in machines()}
    port = first
    while port in used:
        port += step
    return port

def free_view_port():
    return free_port('view_port', 8301)

def create(job, name, model_id, source):
    """make a printer: an image (new from the firmware, or a copy of an existing image), configuration, firmware"""
    m = model(model_id)
    if not m:
        raise RuntimeError('unknown model')
    mid = slug(name)
    d = os.path.join(MACHINES, mid)
    os.makedirs(d)
    try:
        os_fw, boot = firmware_for(m, job)
        job.say('firmware: %s' % os.path.basename(os_fw))
        image = os.path.join(d, 'disk.img')
        if source and os.path.exists(source):
            job.say('copying %s' % os.path.basename(source))
            job.sh(['cp', '--reflink=auto', '--sparse=always', source, image])
        else:
            with open(image, 'wb') as f:
                f.truncate(IMAGE_BYTES)
            job.say('writing the firmware to a new eMMC image, as the factory does (a minute or two)')
            job.sh(['nocry', 'restore', '--target', image, '--os', os_fw] + (['--boot', boot] if boot else []) +
                   m.get('restore', []) + ['--yes'])
        root = unpacked(os_fw, job)
        cfg = os.path.join(root, 'usr/share/klipper/config', m['config'])
        fw = os.path.join(root, 'usr/share/klipper/fw', m['fwdir'])
        if not os.path.isdir(cfg) or not os.path.isdir(fw):
            raise RuntimeError('this firmware has no configuration "%s" or chip firmware "%s"' % (m['config'], m['fwdir']))
        shutil.copytree(cfg, os.path.join(d, 'cfg'))
        shutil.copytree(fw, os.path.join(d, 'fw'))
        meta = {'name': name, 'model': model_id, 'created': time.time(), 'firmware': os.path.basename(os_fw),
                'view_port': free_view_port(), 'mods': {}, 'settings': {'network': m.get('network', 'none')}}
        json.dump(meta, open(os.path.join(d, 'machine.json'), 'w'), indent=1)
        mach = machine(mid)
        mach.prepare()
        job.say('ready')
        return {'id': mid}
    except Exception:
        shutil.rmtree(d, ignore_errors=True)
        raise

# ---- the web side ---------------------------------------------------------------------------

STATIC = {'/': ('index.html', 'text/html; charset=utf-8'), '/app.js': ('app.js', 'text/javascript; charset=utf-8'),
          '/app.css': ('app.css', 'text/css; charset=utf-8')}

class Handler(BaseHTTPRequestHandler):
    protocol_version = 'HTTP/1.1'

    def log_message(self, *a):
        pass

    def send(self, body, ctype='application/json', code=200):
        if not isinstance(body, bytes):
            body = (json.dumps(body) if ctype == 'application/json' else body).encode()
        self.send_response(code)
        self.send_header('Content-Type', ctype)
        self.send_header('Content-Length', str(len(body)))
        self.send_header('Cache-Control', 'no-store')
        self.end_headers()
        self.wfile.write(body)

    def fail(self, text, code=400):
        self.send({'error': text}, code=code)

    def body(self):
        n = int(self.headers.get('Content-Length') or 0)
        raw = self.rfile.read(n) if n else b''
        return raw

    def do_GET(self):
        u = urlparse(self.path)
        q = {k: v[0] for k, v in parse_qs(u.query).items()}
        try:
            if u.path in STATIC:
                name, ctype = STATIC[u.path]
                return self.send(open(os.path.join(HERE, 'ui', name), 'rb').read(), ctype)
            if u.path == '/api/models':
                out = []
                for m in MODELS:
                    have = bool(find_firmware(m['firmware'].get('files', [])))
                    out.append(dict(m, firmware_at_hand=have, can_fetch=bool(m['firmware'].get('fetch'))))
                return self.send(out)
            if u.path == '/api/machines':
                return self.send([m.summary() for m in machines()])
            if u.path == '/api/images':
                return self.send(sorted(os.path.basename(p) for p in glob.glob(os.path.join(WORK, 'images', '*.img'))))
            m = re.fullmatch(r'/api/jobs/(\w+)', u.path)
            if m:
                return self.send(JOBS[m.group(1)].json()) if m.group(1) in JOBS else self.fail('no such job', 404)
            m = re.fullmatch(r'/api/machines/([a-z0-9-]+)(/\w+)?', u.path)
            if m:
                mach = machine(m.group(1))
                if not mach:
                    return self.fail('no such printer', 404)
                what = (m.group(2) or '')[1:]
                if what == '':
                    return self.send(mach.status())
                if what == 'screen':
                    data = mach.screenshot() if mach.running() else b''
                    return self.send(data, 'image/png') if data else self.fail('not running', 404)
                if what == 'log':
                    return self.send({'text': mach.log(q.get('name', 'console'), int(q.get('lines', 200)))})
                if what == 'hardware':
                    try:
                        desc = json.load(open(os.path.join(mach.dir, 'printer.json')))
                    except (OSError, ValueError):
                        desc = {}
                    return self.send({'description': desc, 'chips': mach.chip_table()})
                if what == 'mods':
                    files, where = mach.read_config()
                    chips = mach.chip_table()
                    text = files.get('printer.cfg', '')
                    free = modlib.free_pins(text, chips)
                    commands = set(c for chip in chips for c in chip['commands'])
                    out = []
                    for md in modlib.MODS:
                        missing = [n for n in md.needs if not any(c.startswith(n) for c in commands)]
                        out.append({'id': md.id, 'name': md.name, 'group': md.group, 'summary': md.summary,
                                    'simulated': md.simulated, 'available': md.available and not missing,
                                    'why_not': md.why_not or ('The chips\' firmware lacks: ' + ', '.join(missing) if missing else ''),
                                    'params': list(md.params), 'installed': md.id in mach.meta.get('mods', {}),
                                    'values': mach.meta.get('mods', {}).get(md.id, {})})
                    return self.send({'mods': out, 'free_pins': free, 'config_from': where,
                                      'in_config': modlib.installed(text)})
                if what == 'config':
                    files, where = mach.read_config()
                    return self.send({'files': files, 'from': where})
                if what == 'files':
                    return self.send(mach.files())
            self.fail('not found', 404)
        except (BrokenPipeError, ConnectionResetError):
            pass
        except Exception as e:
            try:
                self.fail('%s: %s' % (type(e).__name__, e), 500)
            except OSError:
                pass

    def do_POST(self):
        u = urlparse(self.path)
        raw = self.body()
        try:
            data = json.loads(raw) if raw and self.headers.get('Content-Type', '').startswith('application/json') else {}
            if u.path == '/api/machines':
                name = (data.get('name') or '').strip()
                if not name or not model(data.get('model')):
                    return self.fail('a name and a model are needed')
                source = data.get('image')
                source = os.path.join(WORK, 'images', os.path.basename(source)) if source else None
                return self.send(start_job('Making "%s"' % name, create, name, data['model'], source).json())
            m = re.fullmatch(r'/api/machines/([a-z0-9-]+)/(\w+)', u.path)
            if not m or not machine(m.group(1)):
                return self.fail('no such printer', 404)
            mach, what = machine(m.group(1)), m.group(2)
            if what == 'start':
                return self.send(mach.start())
            if what == 'stop':
                return self.send(mach.stop())
            if what == 'touch':
                mach.touch(float(data['x']), float(data['y']), data.get('down'))
                return self.send({'ok': True})
            if what == 'control':
                r = mach.control(str(data.get('words', '')))
                return self.send({'ok': 'error' not in r, 'error': r.get('error', {}).get('desc')})
            if what == 'mod':
                md = modlib.by_id(data.get('id'))
                if not md or not md.available:
                    return self.fail('no such mod')
                mods_now = mach.meta.setdefault('mods', {})
                if data.get('install'):
                    mods_now[md.id] = data.get('values') or {}
                else:
                    mods_now.pop(md.id, None)
                mach.save()
                return self.send({'ok': True, 'restart': mach.running()})
            if what == 'settings':
                mach.meta.setdefault('settings', {}).update(data)
                if 'name' in data:
                    mach.meta['name'] = str(data.pop('name'))[:60] or mach.meta['name']
                    mach.meta['settings'].pop('name', None)
                mach.save()
                return self.send({'ok': True})
            if what == 'delete':
                if mach.running():
                    return self.fail('stop it first')
                shutil.rmtree(mach.dir)
                _machines.pop(mach.id, None)
                return self.send({'ok': True})
            if what == 'upload':
                if mach.running():
                    return self.fail('The printer has no network yet: files can be put on it only while it is off.')
                name = re.sub(r'[^A-Za-z0-9._ -]', '_', os.path.basename(parse_qs(u.query).get('name', ['file.gcode'])[0]))
                tmp = os.path.join(mach.dir, 'upload.tmp')
                open(tmp, 'wb').write(raw)
                off = mach.data_offset()
                debugfs(mach.image, off, 'rm /printer_data/gcodes/%s' % name, write=True)
                debugfs(mach.image, off, 'write %s /printer_data/gcodes/%s' % (tmp, name), write=True)
                os.unlink(tmp)
                return self.send({'ok': True, 'name': name})
            self.fail('not found', 404)
        except (BrokenPipeError, ConnectionResetError):
            pass
        except Exception as e:
            try:
                self.fail('%s: %s' % (type(e).__name__, e), 500)
            except OSError:
                pass

def main():
    port = 8200
    if '--port' in sys.argv:
        port = int(sys.argv[sys.argv.index('--port') + 1])
    os.makedirs(MACHINES, exist_ok=True)
    os.makedirs(CACHE, exist_ok=True)
    srv = ThreadingHTTPServer(('127.0.0.1', port), Handler)
    srv.daemon_threads = True
    url = 'http://127.0.0.1:%d/' % port
    print('nocry-vm manager: %s   (printers in %s)' % (url, MACHINES), flush=True)
    if '--no-browser' not in sys.argv:
        subprocess.Popen(['xdg-open', url], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, start_new_session=True)
    try:
        srv.serve_forever()
    except KeyboardInterrupt:
        pass

if __name__ == '__main__':
    main()
