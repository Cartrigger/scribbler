#!/usr/bin/env python3
"""Shares one board console between several programs.

The emulator offers the serial console on a Unix socket that takes one client.  This hub is that
client and offers two sockets of its own:

  watch socket   read-only: every byte the board prints, and every line sent to it (shown as
                 ">>> text" in colour).  What a watcher types is dropped.  Any number of watchers.
  input socket   what is written here goes to the board.

Everything a watcher sees is also appended to a transcript file.

usage: serial-hub.py <emulator's socket> <watch socket> <input socket> <transcript file>
watch: socat - unix-connect:<watch socket>        send: echo ls | socat - unix-connect:<input socket>
"""
import os, selectors, socket, sys, time

qemu_path, watch_path, input_path, log_path = sys.argv[1:5]

def listen(path):
    if os.path.exists(path):
        os.unlink(path)
    s = socket.socket(socket.AF_UNIX)
    s.bind(path); s.listen(8); s.setblocking(False)
    return s

for _ in range(100):                      # the emulator may still be starting
    try:
        q = socket.socket(socket.AF_UNIX); q.connect(qemu_path); break
    except OSError:
        time.sleep(0.1)
else:
    sys.exit('cannot connect to ' + qemu_path)
watch_l, input_l = listen(watch_path), listen(input_path)
log = open(log_path, 'ab', buffering=0)
watchers, senders = set(), set()
sel = selectors.DefaultSelector()
for s in (q, watch_l, input_l):
    sel.register(s, selectors.EVENT_READ)

def show(data):
    log.write(data)
    for w in list(watchers):
        try:
            w.sendall(data)
        except OSError:
            drop(w)

def drop(s):
    watchers.discard(s); senders.discard(s)
    try:
        sel.unregister(s)
    except (KeyError, ValueError):
        pass
    s.close()

while True:
    for key, _ in sel.select():
        s = key.fileobj
        if s is watch_l or s is input_l:
            c, _ = s.accept()
            (watchers if s is watch_l else senders).add(c)
            sel.register(c, selectors.EVENT_READ)
            continue
        try:
            data = s.recv(65536)
        except OSError:
            data = b''
        if s is q:
            if not data:
                show(b'\r\n[serial-hub: the emulator closed the console]\r\n'); sys.exit(0)
            show(data)
        elif not data:
            drop(s)
        elif s in senders:
            q.sendall(data)
            show(b'\r\n\x1b[1;33m>>> ' + data.rstrip(b'\r\n').replace(b'\n', b'\r\n>>> ') + b'\x1b[0m\r\n')
        # bytes from a watcher: dropped
