#!/usr/bin/env python3
"""Plays a recorded conversation between a printer's Klipper and one of its chips into the
simulated chip (qemu/hw/arm/klipper_sim.c.inc) and compares what it answers with what the
recorded chip answered.  What "equivalent" means, and what of the printer is played from the
recording, is said at the top of qemu/hw/arm/klipper_sim_replay.c.inc.

  simchip-replay.py TAP DICT [-v]   TAP: a run's tap-<chip>.log (the printer's run folder, or what
                                    `scribbler logs` collected).  DICT: the chip's Klipper
                                    dictionary as JSON, or the firmware file it is in.
  simchip-replay.py --all FOLDER    every tap-NAME.log of the folder that has NAME-dict.json or
                                    NAME.bin beside it

Exit status 0: equivalent; 1: differences (printed); 2: could not be done.
Needs a C compiler (cc); nothing of the firmware is run - a firmware file is only searched for
its dictionary.  Recordings and dictionaries hold the firmware's own words: keep them out of
the repository.
"""
import json, os, subprocess, sys, tempfile, zlib

HERE = os.path.dirname(os.path.abspath(__file__))
ENGINE = os.path.join(HERE, '..', 'qemu', 'hw', 'arm', 'klipper_sim.c.inc')


def dictionary(path, into):
    """The dictionary's JSON text of `path` (JSON itself, or a firmware image), as a file."""
    data = open(path, 'rb').read()
    try:
        json.loads(data)
        return path
    except ValueError:
        pass
    at = data.find(b'\x78')
    while at >= 0:
        try:
            text = zlib.decompressobj().decompress(data[at:])
            if text.startswith(b'{') and b'"commands"' in text and b'"responses"' in text:
                json.loads(text)
                out = os.path.join(into, os.path.basename(path) + '.dict.json')
                open(out, 'wb').write(text)
                return out
        except (zlib.error, ValueError):
            pass
        at = data.find(b'\x78', at + 1)
    sys.exit('%s: neither a dictionary nor a firmware with one in it' % path)


def build(into):
    exe = os.path.join(into, 'replay.exe' if os.name == 'nt' else 'replay')
    r = subprocess.run([os.environ.get('CC', 'cc'), '-O1', '-DKLIPPER_SIM_REPLAY', '-x', 'c', '-o', exe, ENGINE, '-lm'])
    if r.returncode:
        sys.exit(2)
    return exe


def main():
    args = [a for a in sys.argv[1:] if a != '-v']
    verbose = ['-v'] if '-v' in sys.argv[1:] else []
    if len(args) != 2:
        print(__doc__)
        return 2
    with tempfile.TemporaryDirectory() as tmp:
        exe = build(tmp)
        if args[0] != '--all':
            return subprocess.run([exe, dictionary(args[1], tmp), args[0]] + verbose).returncode
        worst, done = 0, 0
        for name in sorted(os.listdir(args[1])):
            if not (name.startswith('tap-') and name.endswith('.log')):
                continue
            chip = name[4:-4]
            beside = [os.path.join(args[1], chip + e) for e in ('-dict.json', '.bin')]
            have = [p for p in beside if os.path.isfile(p)]
            if not have:
                print('%s: no %s-dict.json or %s.bin beside it: skipped' % (name, chip, chip))
                continue
            print('== %s' % name, flush=True)
            worst = max(worst, subprocess.run([exe, dictionary(have[0], tmp), os.path.join(args[1], name)] + verbose).returncode)
            done += 1
        if not done:
            print('no recordings in %s' % args[1])
        return worst


if __name__ == '__main__':
    sys.exit(main())
