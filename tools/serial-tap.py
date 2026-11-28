#!/usr/bin/env python3
"""Sits on the serial line between the pad and the mainboard and writes down what passes.

  serial-tap.py LISTEN_SOCKET MCU_SOCKET LOGFILE

The pad's emulator connects to LISTEN_SOCKET; this connects on to MCU_SOCKET (the mainboard's
emulator).  Each line of LOGFILE: seconds, '>' (pad to mainboard) or '<', the bytes in hex.
Decode it with: klipper-proto.py decode DICT.json < LOGFILE
"""
import os, select, socket, sys, time

def main():
    listen, mcu_path, log_path = sys.argv[1:4]
    if os.path.exists(listen):
        os.unlink(listen)
    srv = socket.socket(socket.AF_UNIX); srv.bind(listen); srv.listen(1)
    log = open(log_path, 'a', buffering=1)
    t0 = time.time()
    open(log_path + '.t0', 'w').write('%.6f\n' % t0)     # when the log's clock started (Unix time)
    while True:
        pad, _ = srv.accept()
        mcu = socket.socket(socket.AF_UNIX)
        while True:
            try:
                mcu.connect(mcu_path); break
            except OSError:
                time.sleep(0.2)
        while True:
            r, _, _ = select.select([pad, mcu], [], [])
            done = False
            for s in r:
                data = s.recv(4096)
                if not data:
                    done = True; break
                (mcu if s is pad else pad).sendall(data)
                log.write('%.6f %s %s\n' % (time.time() - t0, '>' if s is pad else '<', data.hex()))
            if done:
                break
        pad.close(); mcu.close()

if __name__ == '__main__':
    main()
