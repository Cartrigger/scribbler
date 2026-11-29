#!/bin/bash
# win.sh [--resume NAME] [qemu options]: the Hi in a window on the desktop.  The printer's serial
# console is the socket con.sock (sh.py talks to it; everything it says is also in uart0.log);
# monitor and QMP are mon.sock and qmp.sock.  --resume takes up a state saved with save.sh.
cd /tmp/nocry-hi
if pgrep -f 'M creality-h[i]' >/dev/null; then echo 'a Hi is already running on this image: stop it first' >&2; exit 1; fi
rm -f mon.sock qmp.sock con.sock shell.sock
# the same slowed time as the chips' emulators (SLOW=2: everything at half speed, for a host that cannot keep up)
export NOCRY_SLOW=${SLOW:-1} NOCRY_CLOCK_FILE=/tmp/nocry-hi/chips/clock
IN=()
if [ "${1:-}" = --resume ]; then
  cp --reflink=auto --sparse=always "$2.img" hi.img || exit 1
  IN=(-incoming "exec:cat /tmp/nocry-hi/$2.state"); shift 2
fi
[ ${#IN[@]} -gt 0 ] && (sleep 4; echo cont | socat -t2 - unix-connect:mon.sock >/dev/null 2>&1) &
exec ~/nocry-work/vm/build/qemu-system-arm -M creality-hi,debug-uart=on -bios ~/nocry-work/firmware/hi/swu/uboot \
  -name "nocry-vm: Creality Hi" -display gtk,zoom-to-fit=off,scale=2 \
  -chardev socket,id=con,path=con.sock,server=on,wait=off,logfile=uart0.log,logappend=off -serial chardev:con \
  -serial unix:shell.sock,server=on,wait=off \
  $([ -S chips/mcu.sock ] && echo "-serial unix:chips/mcu.sock -serial unix:chips/nozzle.sock -serial unix:chips/bed.sock -serial unix:rs485.sock") \
  -monitor unix:mon.sock,server,nowait -qmp unix:qmp.sock,server,nowait \
  -nic none \
  -drive file=/tmp/nocry-hi/hi.img,format=raw,if=sd $HI_DEBUG "${IN[@]}" "$@"
