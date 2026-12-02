#!/usr/bin/env python3
"""Makes a description of the boards on a printer's RS-485 line, as the emulator reads it
(qemu/hw/arm/t113_rs485.c, the machine's rs485-boards=FILE; the launcher keeps such files in
host/core/src/rs485-*.txt and hands them out by host/core/src/boards.json).

  tools/rs485-boards.py k2 PARAMS.json > host/core/src/rs485-k2.txt
  tools/rs485-boards.py k2-belts PARAMS.json > host/core/src/rs485-k2-belts.txt
  tools/rs485-boards.py k2-extruder PARAMS.json > host/core/src/rs485-k2-extruder.txt

PARAMS.json is a study's table of the motor drives' parameters (as tools/hi/motor-params.json:
number -> name, type, default, and the value the printer's configuration wants for each drive,
"x", "y", "e"; ~/scribbler-work/src/k2-rs485.md made ~/scribbler-work/src/k2-motor-params.json).  A
drive answers a read with the wanted value where there is one, else its default, else 0, as
the bytes on the line: two for the 16-bit kinds (low byte first), four for a float (low byte
first) and for the 32-bit integers (high byte first).
"""
import json, struct, sys

FORMAT = {'uint16_t': '<H', 'int16_t': '<h', 'float': '<f', 'uint32_t': '>I', 'int32_t': '>I'}

# For each printer: the boot loaders (class, kind, serial, version said - that of the file the
# firmware ships, so nothing is flashed), the drives (address, whose values), the belt modules
# (address; the gauge reads 100000 at 140 N and 120000 at 160 N, and 100000 now: a belt at the
# 140 N the printer wants).  Serials are made up: the printer only wants them to differ.
PRINTERS = {
    # K2 and K2 Pro (board CR0CN200400C10): X and Y drives and the RFID board.  Their
    # configuration has two [belt_mdl] sections, but that is the K2 Plus's firmware line: the
    # belt-tension modules are very probably fitted to the Plus only (the owner's knowledge of
    # the hardware), so they are a part of their own ("k2-belts").
    'k2': {
        'boot': [('fd', 2, 'MOTA', 1, 'mot2_023_C30-mot2_002_081'), ('fd', 2, 'MOTB', 2, 'mot2_023_C30-mot2_002_081'),
                 ('fb', 4, 'RFID', 3, 'rfd0_010_G21-rfd0_000_010')],
        'drives': [(0x81, 'x'), (0x82, 'y')],
        'belts': [],
    },
    # ... with the two belt-tension modules
    'k2-belts': {
        'boot': [('fd', 2, 'MOTA', 1, 'mot2_023_C30-mot2_002_081'), ('fd', 2, 'MOTB', 2, 'mot2_023_C30-mot2_002_081'),
                 ('fc', 3, 'BLTA', 4, 'bet0_023_C03-bet0_000_001'), ('fc', 3, 'BLTB', 5, 'bet0_023_C03-bet0_000_001'),
                 ('fb', 4, 'RFID', 3, 'rfd0_010_G21-rfd0_000_010')],
        'drives': [(0x81, 'x'), (0x82, 'y')],
        'belts': [0x21, 0x22],
    },
    # the K2's extruder drive, behind the tool head's chip (its boot loader is not played)
    'k2-extruder': {'boot': [], 'drives': [(0x81, 'e')], 'belts': []},
}

def value(d, axis):
    v = d.get(axis)
    if v is None:
        v = d['default'] or 0
    f = FORMAT[d['type']]
    if f == '<f':
        return struct.pack(f, v)
    if f == '<h':
        return struct.pack(f, int(v))
    return struct.pack(f, int(v) & (0xffffffff if f == '>I' else 0xffff))

def main():
    if len(sys.argv) != 3 or sys.argv[1] not in PRINTERS:
        sys.exit(__doc__)
    printer = PRINTERS[sys.argv[1]]
    params = json.load(open(sys.argv[2]))
    out = sys.stdout
    out.write('# The boards on the RS-485 line: %s.  Made by tools/rs485-boards.py: do not edit, run it again.\n' % sys.argv[1])
    for cls, kind, name, number, version in printer['boot']:
        serial = name.encode() + bytes(7) + bytes([number])
        out.write('boot %s %02x %s %s\n' % (cls, kind, serial.hex(), version))
    for addr in printer['belts']:
        out.write('belt %02x 100000 120000 100000\n' % addr)
    for addr, axis in printer['drives']:
        out.write('drive %02x\n' % addr)
        for key in sorted(params, key=lambda k: int(k, 16)):
            d = params[key]
            out.write('param %02x %02x %s\n' % (addr, int(key, 16), value(d, axis).hex()))

if __name__ == '__main__':
    main()
