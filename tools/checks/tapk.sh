#!/bin/bash
HERE=$(cd "$(dirname "$0")" && pwd)
# tapk.sh <x> <y> <name> [seconds]: tap the K1's screen (800x480), wait, screenshot to /tmp/scribbler-k1/<name>.png
cd /tmp/scribbler-k1 && python3 ~/my-projects/scribbler/tools/click.py pad-qmp.sock $1 $2 800 480
python3 -c "import time; time.sleep(${4:-3})"
printf 'screendump /tmp/scribbler-k1/s.ppm\n' | socat -t3 - unix-connect:pad-mon.sock >/dev/null; magick s.ppm $3.png
