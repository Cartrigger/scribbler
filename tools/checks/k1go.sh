#!/bin/bash
HERE=$(cd "$(dirname "$0")" && pwd)
# k1go.sh: restart the K1 headless through run-machine.sh (first-start pages already done), wait for the home screen
K=~/scribbler-work/k1rootfs/root/usr/share/klipper
$HERE/mgo.sh /tmp/scribbler-k1 ~/scribbler-work/vm/images/k1-work.img $K/config/K1_CR4CU220812S12/printer.cfg $K/fw/K1 $((130*${SLOW:-1})) | tail -1
