#!/bin/bash
HERE=$(cd "$(dirname "$0")" && pwd)
# isrun.sh [max seconds]: K1 from cold, run the input-shaping self-check, wait for its end or an error
unset SLOW SCRIBBLER_STATS; $HERE/k1go.sh
t=$HERE/tapk.sh; $t 400 20 x 3; $t 40 335 x 4; $t 430 381 x 4; $t 145 125 x 2; $t 675 423 x 3
T=$SECONDS
until [ $((SECONDS-T)) -ge ${1:-840} ]; do
  sleep 30
  r=$(python3 $HERE/klog.py 6000 'shutdown: |Internal error|Recommended shaper_type' | grep -v "Command request" | tail -1)
  case "$r" in *shutdown*|*Internal*|*shaper_type_y*|*"Recommended shaper_type_y"*) break;; esac
done
echo "after $((SECONDS-T)) s"; od -An -i /tmp/scribbler-k1/clock
python3 $HERE/klog.py 6000 'Testing freq|shutdown: |overflow|Internal|shaper|Shaper|axis|ERROR' | grep -v "Command request\|get_probed" | awk '!/Testing freq/ || /Testing frequency (5|133) Hz/' | tail -14 | cut -c1-210
$t 400 20 isend 3
