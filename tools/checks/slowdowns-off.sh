#!/bin/bash
HERE=$(cd "$(dirname "$0")" && pwd)
# slowdowns-off.sh [OUTPUT DIRECTORY]: are the slow-downs still needed on this computer?  The K1's
# input-shaping sweep three times with BUSY_SLOW=1, then the CR-10 SE's whole self-check twice with
# PROBE_SLOW=1 and BUSY_SLOW=1.  About an hour; nothing else should run meanwhile.  One line of
# verdict per run in results.txt: a sweep passed if it ends in "Recommended shaper_type", a
# self-check if no "shutdown", "Internal error" or "key" error code appears.
# Needs the images and unpacked firmware the scripts beside it name (k1-work.img, cr10se.img).
O=${1:-/tmp/scribbler-slowdowns}; mkdir -p $O; : > $O/results.txt
quit(){ for f in $1/*-qmp.sock; do [ -S "$f" ] && printf '{"execute":"qmp_capabilities"}\n{"execute":"quit"}\n' | socat -t2 - unix-connect:$f >/dev/null 2>&1; done; sleep 6; }
unset QEMU SCRIBBLER_TLB_INDEX SCRIBBLER_TLB_CHECK SLOW LAG_SLOW
for i in 1 2 3; do
  export BUSY_SLOW=1; unset PROBE_SLOW
  $HERE/isrun.sh 480 > $O/k1-$i.out 2>&1
  r=$(python3 $HERE/klog.py 9000 'shutdown: |Internal error|Recommended shaper_type' | grep -v "Command request" | tail -2 | cut -c1-120 | tr '\n' ';')
  echo "K1 sweep $i (BUSY_SLOW=1) load $(cut -d' ' -f1-3 /proc/loadavg): $(head -1 $O/k1-$i.out | cut -c1-30) | $r" >> $O/results.txt
  quit /tmp/scribbler-k1
done
for i in 1 2; do
  export BUSY_SLOW=1 PROBE_SLOW=1
  $HERE/crwalk.sh > $O/cr-$i-walk.out 2>&1
  $HERE/crcheck.sh 1100 > $O/cr-$i.out 2>&1
  cp /tmp/scribbler-cr/c1.png $O/cr-$i-end.png 2>/dev/null
  r=$(python3 $HERE/klogc.py 40000 'shutdown: |Internal error|"code": ?"key|Unable to|Recommended shaper_type|probe at' | grep -v "Command request" | tail -3 | cut -c1-110 | tr '\n' ';')
  echo "CR-10 SE self-check $i (PROBE_SLOW=1 BUSY_SLOW=1) load $(cut -d' ' -f1-3 /proc/loadavg): $(grep -a '^after' $O/cr-$i.out | cut -c1-120) | $r" >> $O/results.txt
  quit /tmp/scribbler-cr
done
echo finished >> $O/results.txt
