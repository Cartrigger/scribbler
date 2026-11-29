#!/bin/bash
# ameasure.sh LABEL: through adb - 200,000 each of a clock read, an addition, a system call; then two clock readers at once
A="adb -s 127.0.0.1:5555 shell"
P=/usr/share/klippy-env/bin/python
C='import time,os
def t(f,n=200000):
    s=time.monotonic()
    for i in range(n): f()
    return round(time.monotonic()-s,2)
x=0
def add():
    global x; x+=1
print("clock",t(time.monotonic),"add",t(add),"syscall",t(os.getppid))'
C2='import time
s=time.monotonic()
for i in range(200000): time.monotonic()
print(round(time.monotonic()-s,2))'
echo "== $1"
$A "$P -c '$C'"
$A "$P -c '$C2' > /tmp/c1 & $P -c '$C2' > /tmp/c2; wait; echo two at once: \$(cat /tmp/c1 /tmp/c2)"
