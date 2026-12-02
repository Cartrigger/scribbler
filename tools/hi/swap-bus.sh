#!/bin/bash
# swap-bus.sh: start the RS-485 far end afresh under a running Hi (its line reconnects by itself)
cd /tmp/scribbler-hi
for p in $(pgrep -f 'bus48[5]\.py'); do kill $p; done
sleep 1; [ -f rs485.log ] && mv rs485.log rs485-prev.log
(python3 /tmp/scribbler-hi/bus485.py > bus485.out 2>&1 &)
sleep 2; ls rs485.sock; cat bus485.out | tail -2
