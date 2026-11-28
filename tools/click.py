import json, socket, sys, time
# usage: click.py <qmp socket> <x> <y> <window width> <window height>   (pixels in the window)
s = socket.socket(socket.AF_UNIX); s.connect(sys.argv[1]); f = s.makefile('rw')
f.readline(); f.write('{"execute":"qmp_capabilities"}\n'); f.flush(); f.readline()
def send(events):
    f.write(json.dumps({"execute": "input-send-event", "arguments": {"events": events}}) + '\n'); f.flush(); f.readline()
x, y, w, h = map(int, sys.argv[2:6])
send([{"type": "abs", "data": {"axis": "x", "value": x * 32768 // w}}, {"type": "abs", "data": {"axis": "y", "value": y * 32768 // h}}])
send([{"type": "btn", "data": {"button": "left", "down": True}}]); time.sleep(0.3)
send([{"type": "btn", "data": {"button": "left", "down": False}}])
