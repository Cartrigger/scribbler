#!/bin/bash
HERE=$(cd "$(dirname "$0")" && pwd)
# tap.sh <dir> <x> <y> <name>: tap, wait, screenshot to <dir>/<name>.png
cd $1 && python3 ~/my-projects/scribbler/tools/click.py pad-qmp.sock $2 $3 272 480
python3 -c "import time; time.sleep(${5:-2.5})"
printf 'screendump %s/s.ppm\n' $1 | socat -t3 - unix-connect:pad-mon.sock >/dev/null; magick s.ppm $4.png
