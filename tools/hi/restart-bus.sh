#!/bin/bash
# restart-bus.sh: stop the Hi, start the RS-485 far end afresh (a new rs485.log)
cd /tmp/nocry-hi
echo quit | socat -t2 - unix-connect:mon.sock >/dev/null 2>&1
for p in $(pgrep -f 'bus48[5]\.py'); do kill $p; done
sleep 1; [ -f rs485.log ] && mv rs485.log rs485-prev.log
(python3 /tmp/nocry-hi/bus485.py > bus485.out 2>&1 &)
sleep 2; ls rs485.sock
