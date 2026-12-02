#!/bin/bash
# what the Hi's serial console says, in this window; it comes back by itself when the printer is started again
echo "Creality Hi - serial console (read-only view; text sent by tools shows as >>>)"
while true; do socat - unix-connect:/tmp/scribbler-hi/watch.sock 2>/dev/null; sleep 1; done
