#!/bin/bash
# measure.sh LABEL: on the running (quiet) Hi - when its shell first answers, then how busy it is at
# rest and how long three small jobs take: reading the clock, plain arithmetic, a system call.
cd /tmp/scribbler-hi
until python3 sh.py 'echo UP' 6 2>/dev/null | grep -q "^UP"; do sleep 2; done
echo "== $1: shell answered at uptime $(python3 sh.py 'cut -d" " -f1 /proc/uptime' 10 | tail -1) s"
sleep 25
python3 sh.py 'head -1 /proc/stat > /tmp/s1; sleep 10; head -1 /proc/stat > /tmp/s2; cat /tmp/s1 /tmp/s2 | awk "NR==1{u=\$2;s=\$4;i=\$5} NR==2{t=(\$2-u)+(\$4-s)+(\$5-i); printf \"at rest: user %d%% kernel %d%% idle %d%%\\n\", 100*(\$2-u)/t, 100*(\$4-s)/t, 100*(\$5-i)/t}"; ps | wc -l' 40 | tail -2
python3 sh.py '/usr/share/klippy-env/bin/python -c "
import time, os
def run(name, f, n):
    t = time.monotonic()
    for i in range(n): f()
    print(name, round(time.monotonic() - t, 2), \"s\")
run(\"clock x200000\", time.monotonic, 200000)
x = [0]
def add(): x[0] += 1
run(\"arithmetic x200000\", add, 200000)
run(\"syscall x200000\", os.getppid, 200000)
"' 300 | tail -3
