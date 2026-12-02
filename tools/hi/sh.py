# sh.py 'COMMAND' [SECONDS]: run a command in the shell on the Hi's second UART and print what it says
import socket, sys, time, re
s = socket.socket(socket.AF_UNIX); s.connect('/tmp/scribbler-hi/shell.sock'); s.settimeout(0.5)
n = int(time.time() * 1000) % 50000 + 1000
mark = 'DONE%d' % (n * 2)                       # the shell works the number out, so its echo of the line does not match
s.sendall(('%s 2>&1; echo DONE$((%d*2))\n' % (sys.argv[1], n)).encode())
buf, end = b'', time.time() + (float(sys.argv[2]) if len(sys.argv) > 2 else 20)
while time.time() < end and mark.encode() not in buf:
    try:
        d = s.recv(65536)
        if not d: break
        buf += d
    except socket.timeout:
        pass
out = buf.decode('utf-8', 'replace').replace('\r', '')
body = out.split(mark)[0] if mark in out else out + '\n(no end mark: still running, or no shell there)'
print('\n'.join(body.split('\n')[1:]).strip())    # without the echoed command line
