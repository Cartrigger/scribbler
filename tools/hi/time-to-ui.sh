#!/bin/bash
# time-to-ui.sh: on the Hi that was just started, how long until its shell answers and until the interface is drawn
cd /tmp/scribbler-hi; T=$SECONDS
until python3 sh.py 'echo UP' 6 2>/dev/null | grep -q "^UP"; do sleep 2; done
echo "shell after $((SECONDS-T)) s"
until [ "$(python3 tap.py - - probe >/dev/null 2>&1; python3 -c "
from PIL import Image; im=Image.open('/tmp/scribbler-hi/probe.png').convert('RGB'); print(len(set(im.resize((40,30)).tobytes()[i:i+3] for i in range(0,3600,3))))" 2>/dev/null || echo 0)" -gt 20 ]; do sleep 3; done
echo "interface drawn after $((SECONDS-T)) s of this computer's time; the printer's uptime: $(python3 sh.py 'cut -d" " -f1 /proc/uptime' 20 | tail -1) s"
python3 sh.py 'cat /proc/loadavg' 20 | tail -1
