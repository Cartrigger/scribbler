#!/bin/bash
# await-adb.sh: wait until adb reaches the Hi that was just started
adb disconnect >/dev/null 2>&1; n=0
until timeout 6 adb connect 127.0.0.1:5555 2>&1 | grep -q connected && timeout 8 adb -s 127.0.0.1:5555 shell 'echo ADB-OK' 2>/dev/null | grep -q ADB-OK; do
    adb disconnect >/dev/null 2>&1; n=$((n+1)); [ $n -gt ${1:-40} ] && { echo "no adb"; exit 1; }; sleep 3
done
echo "adb after $SECONDS s; uptime $(adb -s 127.0.0.1:5555 shell 'cut -d" " -f1 /proc/uptime')"
