#!/bin/bash
HERE=$(cd "$(dirname "$0")" && pwd)
# mgo.sh RUNDIR IMAGE CFG FWDIR [secs]: (re)start a printer with run-machine.sh, headless, and wait for it to boot
D=$1; mkdir -p $D
for f in $D/*-qmp.sock; do [ -S "$f" ] && printf '{"execute":"qmp_capabilities"}\n{"execute":"quit"}\n' | socat -t1 - unix-connect:$f >/dev/null 2>&1; done
ps -C python3 -o pid=,args= | awk -v d="$D" '/serial-ta[p].py/ {print $1}' >/dev/null
sleep 3
cd ~/my-projects/scribbler
(RUN=$D setsid nohup ./run-machine.sh "$2" "$3" "$4" -display none -nic none $MGO_EXTRA > $D/launch.log 2>&1 < /dev/null &)
T=$SECONDS; until [ $((SECONDS-T)) -ge ${5:-130} ]; do sleep 5; done
head -6 $D/launch.log
