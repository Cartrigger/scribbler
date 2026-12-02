#!/bin/bash
# save.sh NAME: keep the running Hi's state (memory, devices and disk) as NAME, to take it up again with win.sh --resume NAME
cd /tmp/scribbler-hi
m(){ echo "$1" | socat -t${2:-2} - unix-connect:mon.sock >/dev/null 2>&1; }
m stop; rm -f "$1.state"
m "migrate \"exec:cat > /tmp/scribbler-hi/$1.state\"" 60
for i in $(seq 60); do echo "info migrate" | socat -t2 - unix-connect:mon.sock 2>/dev/null | grep -q "Status: completed" && break; sleep 1; done
cp --reflink=auto --sparse=always hi.img "$1.img"; ls -la "$1.state" | awk '{print "saved:", $5, "bytes"}'
m cont
