"""Hardware mods: what a person adds to a stock printer.

A printer is its firmware's printer as long as nothing is installed here.  A mod is two things
at once, as on a real machine: a part wired to a free pin, and the lines in printer.cfg that
tell Klipper about it.  The simulator builds its printer from printer.cfg (tools/printer-desc.py),
so the part appears on the simulated board because the configuration names it.

Each mod's lines go into printer.cfg between two marker comments, ahead of Klipper's
SAVE_CONFIG block, and can be taken out again; lines of the stock configuration that a mod
replaces are kept as comments with the mod's name and come back when it is removed.
"""
import re

SAVE_MARK = '#*# <---------------------- SAVE_CONFIG ---------------------->'

def _begin(mod_id):
    return '# >>> nocry-vm mod: %s' % mod_id

def _end(mod_id):
    return '# <<< nocry-vm mod: %s' % mod_id

def strip_mod(text, mod_id):
    """printer.cfg without the mod: its block gone, the lines it commented out back"""
    out, skip = [], False
    tag = '#nocry-vm:%s:' % mod_id
    for line in text.split('\n'):
        if line.strip() == _begin(mod_id):
            skip = True
        elif line.strip() == _end(mod_id):
            skip = False
        elif not skip:
            out.append(line[len(tag):] if line.startswith(tag) else line)
    return '\n'.join(out)

def add_block(text, mod_id, body):
    block = '%s\n%s\n%s\n' % (_begin(mod_id), body.strip('\n'), _end(mod_id))
    at = text.find(SAVE_MARK)
    if at < 0:
        return text.rstrip('\n') + '\n\n' + block
    return text[:at].rstrip('\n') + '\n\n' + block + '\n' + text[at:]

def disable_section(text, mod_id, section):
    """comment a whole section out, marked so that strip_mod() brings it back"""
    out, inside = [], False
    tag = '#nocry-vm:%s:' % mod_id
    for line in text.split('\n'):
        m = re.match(r'\[(.+?)\]', line)
        if m:
            inside = ' '.join(m.group(1).split()) == section
        if line.startswith(SAVE_MARK):
            inside = False
        out.append(tag + line if inside and line.strip() else line)
    return '\n'.join(out)

def installed(text):
    return re.findall(r'^# >>> nocry-vm mod: (\S+)', text, re.M)

def used_pins(cfg_text):
    """pins the configuration names, as (mcu, 'PA1')"""
    pins = set()
    for line in cfg_text.split('\n'):
        line = line.split('#')[0]
        if ':' not in line and '=' not in line:
            continue
        value = re.split(r'[:=]', line, 1)[1]
        for part in re.split(r'[,\s]+', value.replace(': ', ':')):
            m = re.fullmatch(r'[!^~]*(?:(\w+):)?[!^~]*(P[A-G]\d{1,2})', part.strip())
            if m:
                pins.add((m.group(1) or 'mcu', m.group(2)))
    return pins

def free_pins(cfg_text, chips):
    """chips: [{'name': 'mcu', 'cfg_name': 'mcu', 'reserved': ['PA2', ...], 'ports': 'ABC'}] -> ['mcu:PA1', ...]"""
    used = used_pins(cfg_text)
    out = []
    for chip in chips:
        for port in chip.get('ports', 'ABC'):
            for n in range(16):
                pin = 'P%s%d' % (port, n)
                if pin in chip.get('reserved', ()) or pin in ('PA13', 'PA14') or (chip['cfg_name'], pin) in used:
                    continue
                out.append(pin if chip['cfg_name'] == 'mcu' else '%s:%s' % (chip['cfg_name'], pin))
    return out

class Mod:
    id = name = summary = ''
    group = 'Lights'
    needs = ()                  # commands the chip's firmware must have
    params = ()                 # ({'key', 'label', 'kind': 'pin'|'int'|'choice', 'default', ...}, ...)
    available = True
    why_not = ''
    simulated = ''              # what appears on the simulated printer
    klippy_files = {}           # Klipper modules the part needs that the maker's firmware leaves out: name -> where from

    def config(self, p):        # the lines for printer.cfg
        raise NotImplementedError

    def apply(self, text, p):
        return add_block(strip_mod(text, self.id), self.id, self.config(p))

class Neopixel(Mod):
    id = 'neopixel'
    name = 'NeoPixel light strip'
    group = 'Lights'
    summary = ('A strip of WS2812 lights on a free pin, as people fit for case or nozzle lighting. Creality\'s '
               'Klipper has the neopixel module but not the "led" module it needs, so that is added to the printer '
               'as well (from Klipper 0.11), as one has to on a real one.')
    klippy_files = {'led.py': 'https://raw.githubusercontent.com/Klipper3d/klipper/v0.11.0/klippy/extras/led.py'}
    needs = ('neopixel_update',)
    simulated = 'The strip is decoded from the pin\'s signal and shown with its colours in the manager.'
    params = ({'key': 'pin', 'label': 'Data pin', 'kind': 'pin'},
              {'key': 'count', 'label': 'Lights', 'kind': 'int', 'default': 8, 'min': 1, 'max': 60},
              {'key': 'colour', 'label': 'Colour at start', 'kind': 'choice', 'default': 'warm white',
               'choices': ['warm white', 'white', 'red', 'green', 'blue', 'off']})

    def config(self, p):
        r, g, b = {'warm white': (1.0, 0.72, 0.38), 'white': (1, 1, 1), 'red': (1, 0, 0), 'green': (0, 1, 0),
                   'blue': (0, 0, 1), 'off': (0, 0, 0)}[p.get('colour', 'warm white')]
        return ('[neopixel case_light]\npin: %s\nchain_count: %d\ncolor_order: GRB\n'
                'initial_RED: %.2f\ninitial_GREEN: %.2f\ninitial_BLUE: %.2f\n' % (p['pin'], int(p.get('count', 8)), r, g, b))

class Runout(Mod):
    id = 'runout'
    name = 'Second filament runout switch'
    group = 'Sensors'
    summary = 'A switch at the spool that pauses the print when the filament ends.'
    needs = ('buttons_add',)
    simulated = 'A switch in the manager: take the filament out and put it back while printing.'
    params = ({'key': 'pin', 'label': 'Switch pin', 'kind': 'pin'},)

    def config(self, p):
        chip, _, name = p['pin'].rpartition(':')
        pin = ('!%s:%s' % (chip, name)) if chip else '!' + name     # low while the filament holds it
        return '[filament_switch_sensor spool_runout]\nswitch_pin: %s\npause_on_runout: True\n' % pin

class TempSensor(Mod):
    id = 'temp-sensor'
    name = 'Extra thermistor'
    group = 'Sensors'
    summary = 'A 100 k thermistor on a free analogue pin, for an enclosure or a motor.'
    needs = ('config_analog_in',)
    simulated = 'Reads the room\'s temperature, a little warmed by the bed.'
    params = ({'key': 'pin', 'label': 'Analogue pin', 'kind': 'pin', 'analogue': True},)

    def config(self, p):
        return ('[temperature_sensor enclosure]\nsensor_type: EPCOS 100K B57560G104F\nsensor_pin: %s\n'
                'min_temp: 0\nmax_temp: 100\n' % p['pin'])

class NotYet(Mod):
    available = False

    def __init__(self, mod_id, name, group, summary, why):
        self.id, self.name, self.group, self.summary, self.why_not = mod_id, name, group, summary, why

MODS = [
    Neopixel(), Runout(), TempSensor(),
    NotYet('crtouch', 'CR-Touch / BLTouch probe', 'Probes',
           'A servo probe on the tool head in place of the built-in one.',
           'The simulator has the probe (the Ender-3 V3 KE and CR-10 SE use it), but fitting one to a printer that '
           'was not built for it also means rewriting Creality\'s homing and levelling macros, which call their own '
           'probe by name. Not automated yet.'),
    NotYet('switch-probe', 'Inductive or microswitch probe', 'Probes',
           'A probe that is a plain switch ([probe] in Klipper).',
           'The simulator has it; on these firmwares Creality\'s own probe module takes the name "probe", so theirs '
           'has to be removed and their macros rewritten first. Not automated yet.'),
    NotYet('cartographer', 'Cartographer / Beacon / eddy-current scanner', 'Probes',
           'A scanning probe with its own microcontroller on USB or CAN.',
           'Needs a USB or CAN device that speaks the probe\'s firmware protocol; the emulated board has neither '
           'bus yet, and the stock chip firmware has no LDC1612 support for the simple eddy sensors.'),
    NotYet('camera', 'USB camera', 'Other', 'For time-lapse and remote viewing.',
           'The emulated board has no USB yet.'),
]

def by_id(mod_id):
    for m in MODS:
        if m.id == mod_id:
            return m
    return None
