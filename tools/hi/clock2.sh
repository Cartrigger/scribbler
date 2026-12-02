#!/bin/bash
# clock2.sh: two processes reading the clock at the same time on the Hi, 200,000 reads each: the seconds each took
cd /tmp/scribbler-hi
python3 sh.py 'P=/usr/share/klippy-env/bin/python; C="import time
t=time.monotonic()
for i in range(200000): time.monotonic()
print(round(time.monotonic()-t,2))"; $P -c "$C" > /tmp/c1 & $P -c "$C" > /tmp/c2; wait; cat /tmp/c1 /tmp/c2 | tr "\n" " "' 200 | tail -1
