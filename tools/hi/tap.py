# tap.py X Y [NAME]: touch the Hi's screen at X, Y (0..1 across the window), then save the screen as NAME.png
import socket, json, sys, time, subprocess
s = socket.socket(socket.AF_UNIX); s.connect('/tmp/scribbler-hi/qmp.sock'); f = s.makefile('rw'); f.readline()
def q(execute, **a):
    f.write(json.dumps({'execute': execute, 'arguments': a} if a else {'execute': execute}) + '\n'); f.flush()
    while True:
        r = json.loads(f.readline())
        if 'return' in r or 'error' in r: return r
q('qmp_capabilities')
if len(sys.argv) > 2 and sys.argv[1] != '-':
    x, y = float(sys.argv[1]), float(sys.argv[2])
    q('input-send-event', events=[{'type': 'abs', 'data': {'axis': 'x', 'value': int(x * 32767)}}, {'type': 'abs', 'data': {'axis': 'y', 'value': int(y * 32767)}}])
    q('input-send-event', events=[{'type': 'btn', 'data': {'button': 'left', 'down': True}}]); time.sleep(0.2)
    q('input-send-event', events=[{'type': 'btn', 'data': {'button': 'left', 'down': False}}]); time.sleep(1.5)
name = sys.argv[3] if len(sys.argv) > 3 else 'tap'
print(q('screendump', filename='/tmp/scribbler-hi/%s.png' % name, format='png'))
