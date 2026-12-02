#!/bin/bash
HERE=$(cd "$(dirname "$0")" && pwd)
# crwalk.sh: CR-10 SE from cold, walk the first-start pages to the self-check page whatever it remembered
F=~/scribbler-work/f003rootfs/root/usr/share/klipper
$HERE/mgo.sh /tmp/scribbler-cr ~/scribbler-work/vm/images/cr10se.img $F/config/F003/printer.cfg $F/fw/F003 140 > /dev/null
t=$HERE/tc.sh; h(){ md5sum /tmp/scribbler-cr/s.ppm | cut -c1-32; }
$t 136 442 x 5; a=$(h)                 # language: Next
$t 206 442 x 5; b=$(h)                 # privacy: Next works only with the box ticked
[ "$a" != "$b" ] || { $t 25 390 x 2; $t 206 442 x 5; }
$t 238 22 x 5; $t 24 68 x 2; $t 206 442 x 5; $t 238 22 page 5
