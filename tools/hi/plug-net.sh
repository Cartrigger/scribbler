#!/bin/bash
# plug-net.sh [out]: plug the USB network adapter into the running Hi, or pull it out (before save.sh: it cannot be saved)
cd /tmp/scribbler-hi
if [ "${1:-}" = out ]; then echo "device_del net0"; else echo "device_add usb-net,netdev=n0,id=net0"; fi | socat -t2 - unix-connect:mon.sock | tr -d '\r' | grep -v "^QEMU\|^(qemu)" | head -3
