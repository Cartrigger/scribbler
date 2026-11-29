#!/usr/bin/env python3
"""Describes a printer for the board simulator, from the printer's own Klipper configuration.

  printer-desc.py PRINTER.CFG [--fw DIRECTORY] > printer.json
  qemu-system-arm -M printer-boards,desc=printer.json[,chip=N,world=FILE] -kernel FIRMWARE ...

PRINTER.CFG is the printer.cfg of a Creality firmware image (/usr/share/klipper/config/<board>/);
the files it includes are read from the same directory.  From it come the chips, which pin
steps which motor and how far a step goes, the stepper drivers and their serial lines, end
switches or sensorless homing, heaters and thermistors, the probe (CR-Touch, strain gauges),
fans with a speed signal, filament switches, the accelerometer.

--fw DIRECTORY: the image's /usr/share/klipper/fw/<model>/.  What kind of chip each
microcontroller is is not in printer.cfg; it is read from the firmware (mcu0_*, noz0_*,
bed0_*: the newest of each), which also gets named in the output.  Without it: GD32F303.

Not in any file, so guessed here (and marked "guess" on stderr): how warm the heaters get how
fast, how stiff the bed is, where under the bed the gauges are, which fan a speed signal
belongs to, where the frame stops a sensorless axis (a little beyond its end positions).
"""
import glob, json, os, re, sys, zlib

def read_cfg(path, seen=None):
    """Klipper's format: [section], key: value or key = value, # and ; comments, indented continuation."""
    seen = seen or set()
    sections, cur, key = {}, None, None
    if path in seen or not os.path.exists(path):
        return sections
    seen.add(path)
    for raw in open(path, encoding='utf-8', errors='replace'):
        line = re.split(r'\s*[#;]', raw.rstrip('\n'), maxsplit=1)[0].rstrip()
        if not line.strip():
            continue
        m = re.match(r'\[(.+?)\]', line)
        if m and not raw[0].isspace():
            name = ' '.join(m.group(1).split())
            if name.startswith('include '):
                for f in sorted(glob.glob(os.path.join(os.path.dirname(path), name[8:].strip()))):
                    for k, v in read_cfg(f, seen).items():
                        sections.setdefault(k, {}).update(v)
                cur = None
            else:
                cur = sections.setdefault(name, {})
            key = None
        elif cur is not None and raw[0].isspace() and key:
            cur[key] += '\n' + line.strip()
        elif cur is not None:
            m = re.match(r'([^:=]+?)\s*[:=]\s*(.*)', line)
            if m:
                key = m.group(1).strip()
                cur[key] = m.group(2).strip()
    return sections

class Printer:
    def __init__(self, cfg):
        self.cfg = cfg
        # the microcontrollers in the order of the file; "rpi" is a program on the SoC itself
        self.mcus = [s[4:].strip() or 'mcu' for s in cfg if (s == 'mcu' or s.startswith('mcu ')) and s != 'mcu rpi']
        self.guesses = []

    def pin(self, text):
        """'!nozzle_mcu: PB7' -> '1:PB7'; None for no pin or one that is not a chip's"""
        if not text:
            return None
        t = text.strip().lstrip('!^~').strip()
        mcu = 'mcu'
        if ':' in t:
            mcu, t = [p.strip() for p in t.split(':', 1)]
        if mcu not in self.mcus or not re.fullmatch(r'P[A-G]\d+', t):
            return None
        return '%d:%s' % (self.mcus.index(mcu), t)

    def inverted(self, text):
        return bool(text) and '!' in text.split(':')[0] + text.split(':')[-1][:2]

    def adc(self, text):
        """a thermistor's pin -> (chip, channel): PA0-7 are 0-7, PB0-1 8-9, PC0-5 10-15"""
        p = self.pin(text)
        if not p:
            return None
        mcu, name = p.split(':')
        port, n = name[1], int(name[2:])
        return int(mcu), {'A': 0, 'B': 8, 'C': 10}[port] + n

def newest(directory, prefix):
    files = sorted(glob.glob(os.path.join(directory, prefix + '*.bin')))
    # among several boards' builds (noz0_*_G30, noz0_*_S06) the GigaDevice ones are named G..
    gd = [f for f in files if re.search(r'_G\d+-', os.path.basename(f))]
    return (gd or files or [None])[-1]

def firmware_mcu(path):
    """the chip a Klipper firmware was built for, from the dictionary it carries"""
    b = open(path, 'rb').read()
    for i in range(len(b) - 2):
        if b[i] == 0x78 and b[i + 1] in (0x01, 0x9c, 0xda):
            try:
                return json.loads(zlib.decompressobj().decompress(b[i:]))['config'].get('MCU', '')
            except Exception:
                pass
    return ''

def describe(path, fw=None):
    cfg = read_cfg(path)
    p = Printer(cfg)
    kin = cfg.get('printer', {}).get('kinematics', 'cartesian')
    d = {'name': 'Creality printer, from %s' % os.path.join(os.path.basename(os.path.dirname(os.path.abspath(path))), os.path.basename(path)),
         'kinematics': kin, 'corexy': kin == 'corexy'}
    if kin not in ('cartesian', 'corexy'):
        sys.exit('kinematics "%s": the simulator moves cartesian and corexy machines only' % kin)

    prefixes = {'mcu': 'mcu0_', 'nozzle_mcu': 'noz0_', 'leveling_mcu': 'bed0_'}
    d['mcus'] = []
    for name in p.mcus:
        m = {'name': {'mcu': 'mcu', 'nozzle_mcu': 'nozzle', 'leveling_mcu': 'bed'}.get(name, name), 'family': 'gd32f303',
             'serial': cfg['mcu' if name == 'mcu' else 'mcu ' + name].get('serial')}
        f = fw and newest(fw, prefixes.get(name, name))
        if f:
            m['firmware'] = os.path.basename(f)
            chip = firmware_mcu(f)
            m['family'] = 'gd32e230' if chip.startswith('gd32e23') else 'gd32f303'
            if not chip.startswith(('gd32e23', 'gd32f30')):
                sys.exit('%s is for a "%s": the simulator has GD32F303 and GD32E230 chips only' % (m['firmware'], chip))
        elif fw:
            sys.exit('no firmware for [mcu %s] in %s' % (name, fw))
        d['mcus'].append(m)

    # the axes: X, Y, Z, extruder
    d['axes'], d['drivers'], d['travel'] = [], [], [[0, 0], [0, 0]]
    sensorless = False
    for i, name in enumerate(('stepper_x', 'stepper_y', 'stepper_z', 'extruder')):
        s = cfg.get(name, {})
        gear = 1.0
        for g in s.get('gear_ratio', '').split(','):
            if ':' in g:
                gear *= float(g.split(':')[0]) / float(g.split(':')[1])
        a = {'step': p.pin(s.get('step_pin')), 'dir': p.pin(s.get('dir_pin')), 'stop': None,
             'dir_low_is_up': p.inverted(s.get('dir_pin')),
             'steps_per_mm': float(s.get('full_steps_per_rotation', 200)) * float(s.get('microsteps', 16)) * gear / float(s.get('rotation_distance', 40)),
             'driver': -1, 'stop_at': 0}
        end = s.get('endstop_pin', '')
        virtual = 'virtual_endstop' in end
        if not virtual and p.pin(end):
            a['stop'], a['stop_at'] = p.pin(end), float(s.get('position_endstop', 0))
        if i < 2 and virtual and end.startswith('tmc'):
            # the carriage runs against the frame: a little beyond the position it homes to, and beyond the other end
            sensorless = True
            lo, hi, home = float(s.get('position_min', 0)), float(s.get('position_max', 220)), float(s.get('position_endstop', 0))
            d['travel'][i] = [round(home - 0.2, 3), round(hi + 0.5, 3)] if abs(home - lo) < abs(home - hi) else [round(lo - 0.5, 3), round(home + 0.2, 3)]
            p.guesses.append('where the frame stops %s: %s' % (name, d['travel'][i]))
        for kind, version in (('tmc2209', 0x21), ('tmc2208', 0x20), ('tmc2225', 0x20), ('tmc2226', 0x21)):
            t = cfg.get('%s %s' % (kind, name))
            if t and p.pin(t.get('uart_pin')):
                rx = p.pin(t['uart_pin'])
                a['driver'] = len(d['drivers'])
                d['drivers'].append({'tx': p.pin(t.get('tx_pin')) or rx, 'rx': rx, 'diag': p.pin(t.get('diag_pin')), 'version': version})
        d['axes'].append(a)
    d['sensorless'] = sensorless
    sx, sy = cfg.get('stepper_x', {}), cfg.get('stepper_y', {})
    mesh = cfg.get('bed_mesh', {})
    try:
        lo = [float(v) for v in mesh['mesh_min'].split(',')]
        hi = [float(v) for v in mesh['mesh_max'].split(',')]
        bed = [lo[0] + hi[0], lo[1] + hi[1]]
    except (KeyError, ValueError):
        bed = [float(sx.get('position_max', 220)), float(sy.get('position_max', 220))]
    d['bed_size'] = bed
    d['start'] = [bed[0] / 2, bed[1] / 2, 20]

    # heaters; what they are made of is a guess (the KE's: 60 W in the hotend, 300 W under the bed)
    for key, section in (('hotend', 'extruder'), ('bed', 'heater_bed')):
        s = cfg.get(section, {})
        adc = p.adc(s.get('sensor_pin'))
        if p.pin(s.get('heater_pin')) and adc:
            d[key] = {'pin': p.pin(s['heater_pin']), 'adc_mcu': adc[0], 'adc_channel': adc[1]}
    p.guesses.append('heaters: 60 W hotend, 300 W bed')
    d['thermistors'] = []
    for name, s in cfg.items():
        if not name.startswith('temperature_sensor') or not p.adc(s.get('sensor_pin')):
            continue
        if 'chamber' in name and 'chamber' not in d:
            d['chamber'] = dict(zip(('mcu', 'channel'), p.adc(s['sensor_pin'])))
        else:                   # any other thermistor: it feels the room
            d['thermistors'].append(dict(zip(('mcu', 'channel'), p.adc(s['sensor_pin'])), name=name.split(None, 1)[-1]))

    # probes
    t = cfg.get('bltouch')
    if t and p.pin(t.get('control_pin')) and p.pin(t.get('sensor_pin')):
        d['touch'] = {'control': p.pin(t['control_pin']), 'signal': p.pin(t['sensor_pin'])}
    d['gauges'] = []
    for name in ('prtouch_v2', 'prtouch'):
        t = cfg.get(name)
        if not t:
            continue
        n = int(t.get('pres_cnt', 1))
        analogue = False
        inset = 15
        corners = [(inset, inset), (bed[0] - inset, inset), (inset, bed[1] - inset), (bed[0] - inset, bed[1] - inset)]
        for i in range(n):
            ck, da = p.pin(t.get('pres%d_clk_pins' % i)), p.pin(t.get('pres%d_sdo_pins' % i))
            adc = p.adc(t.get('pres%d_adc_pins' % i))
            x, y = corners[i] if n == 4 else (0, 0)
            if ck and da:
                d['gauges'].append({'clock': ck, 'data': da, 'x': x, 'y': y})
            elif adc:           # the gauge's amplifier on an analogue input instead of an HX711
                d['gauges'].append({'adc_mcu': adc[0], 'adc_channel': adc[1], 'x': x, 'y': y})
                analogue = True
        d['gauge_per_mm'] = 150000
        if len(d['gauges']) > 1:
            p.guesses.append('%d gauges under the bed, at its corners in the order given; how stiff the bed is' % len(d['gauges']))
        if analogue:
            # 12 bits instead of 24: full scale after a fifth of a millimetre
            d['gauge_per_mm'] = 20000
            p.guesses.append('the sensor on an analogue input: 0 at rest, rising 20000 of 4095 per mm pressed')
        a, b = p.pin(t.get('step_swap_pin')), p.pin(t.get('pres_swap_pin'))
        if a and b and a != b:
            d['wire'] = {'0': a, '1': b}
        break

    # a probe that is a switch (an inductive sensor, a microswitch on a dock): [probe] pin
    t = cfg.get('probe')
    if t and p.pin(t.get('pin')):
        d['probe'] = {'pin': p.pin(t['pin']), 'invert': p.inverted(t['pin']), 'z': 2.0}
        p.guesses.append('the switch probe closes with the nozzle 2 mm over the bed')

    # strips of lights
    d['leds'] = []
    for name, sec in cfg.items():
        if name.split()[0] == 'neopixel' and p.pin(sec.get('pin')):
            d['leds'].append({'name': name.split(None, 1)[1] if ' ' in name else 'neopixel', 'pin': p.pin(sec['pin']),
                              'count': int(sec.get('chain_count', 1)), 'order': sec.get('color_order', 'GRB').split(',')[0].strip()})

    # switches that say "filament is there" by pulling their pin low
    low = [p.pin(s.get('switch_pin')) for name, s in cfg.items()
           if name.startswith('filament_switch_sensor') and p.inverted(s.get('switch_pin')) and p.pin(s.get('switch_pin'))]
    d['held_low'] = {str(i): v for i, v in enumerate(low[:4])}

    # fans whose speed the firmware checks: the speed signals are given, which fan each belongs to is not
    def pins_of(text):
        text = (text or '').strip()
        if text.startswith('multi_pin:'):
            text = cfg.get('multi_pin ' + text.split(':', 1)[1].strip(), {}).get('pins', '')
        return [q for q in (p.pin(re.sub(r':\s+', ':', part)) for part in re.split(r',\s*', text)) if q]
    drives = [q for name, s in cfg.items() if name.startswith('heater_fan') for q in pins_of(s.get('pin'))]
    tachs = [(k, v) for s in cfg.values() for k, v in s.items() if re.fullmatch(r'fan\d_pin', k) and p.pin(v)]
    d['fans'] = []
    for i, (k, v) in enumerate(sorted(tachs)[:2]):
        drive = drives[i] if i < len(drives) else drives[0] if drives else None
        d['fans'].append({'drive0': drive, 'drive1': None, 'tach': p.pin(v)})
        p.guesses.append('speed signal %s belongs to the fan switched by %s' % (p.pin(v), drive))

    # accelerometer on a chip's pins (one on the SoC's own SPI is not the simulator's)
    for name, s in cfg.items():
        if name.split()[0] == 'adxl345' and p.pin(s.get('cs_pin')):
            # axes_map says which of the chip's axes is the printer's x, y, z; the simulator wants it the other way round
            amap = [0, 0, 0]
            for printer_axis, m in enumerate(v.strip() for v in s.get('axes_map', 'x,y,z').split(',')):
                amap['xyz'.index(m.lstrip('-'))] = -(printer_axis + 1) if m.startswith('-') else printer_axis + 1
            d['accel'] = {'cs': p.pin(s['cs_pin']), 'clk': p.pin(s.get('spi_software_sclk_pin')),
                          'mosi': p.pin(s.get('spi_software_mosi_pin')), 'miso': p.pin(s.get('spi_software_miso_pin')), 'map': amap}
            if not all(d['accel'][k] for k in ('clk', 'mosi', 'miso')):
                del d['accel']      # on a hardware SPI bus: not simulated
            break
    return d, p.guesses

def main():
    args = sys.argv[1:]
    fw = None
    if '--fw' in args:
        i = args.index('--fw')
        fw = args[i + 1]
        del args[i:i + 2]
    if len(args) != 1:
        sys.exit(__doc__)
    d, guesses = describe(args[0], fw)
    for g in guesses:
        print('guess:', g, file=sys.stderr)
    json.dump(d, sys.stdout, indent=1)
    print()

if __name__ == '__main__':
    main()
