#!/bin/bash
# user-speed.sh LABEL: plain computation on the Hi through adb - a shell loop and a Python loop
A="adb -s 127.0.0.1:5555 shell"
echo "== $1"
$A 'time sh -c "i=0; while [ \$i -lt 200000 ]; do i=\$((i+1)); done"' 2>&1 | grep real | sed 's/real/shell loop x200000:/'
$A '/usr/share/klippy-env/bin/python -c "
import time
s=time.monotonic()
x=0
for i in range(3000000): x+=i
print(\"python loop x3000000:\", round(time.monotonic()-s,2), \"s\")"'
