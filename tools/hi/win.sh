#!/bin/bash
# win.sh [--resume NAME] [qemu options]: the Hi in a window on the desktop, with its controller chips.  The printer's serial
# console is the socket con.sock (sh.py talks to it; everything it says is also in uart0.log);
# monitor and QMP are mon.sock and qmp.sock.  --resume takes up a state saved with save.sh.
cd /tmp/scribbler-hi
if pgrep -f 'M creality-h[i]' >/dev/null; then echo 'a Hi is already running on this image: stop it first' >&2; exit 1; fi
rm -f mon.sock qmp.sock con.sock shell.sock
# The controller chips belong to this printer: started with it if they are not running, and
# stopped when it ends, however it ends (the window closed, a signal) - left to themselves they
# went on running for hours after the printer was gone.
pgrep -f 'world=hi-worl[d]' >/dev/null || /tmp/scribbler-hi/chips.sh >/dev/null
ended() {
  pkill -f 'printer-boards,desc=printer.json,chip=[0-9],world=hi-world'
  for p in $(pgrep -f 'serial-hu[b].py con.sock'); do kill $p; done
}
trap ended EXIT
# The motor boards on the RS-485 line are in the emulator now.  Only if tools/hi/bus485.py is
# running (its socket rs485.sock is there) does it answer in their place, for experiments.
trap 'kill $HI 2>/dev/null' TERM INT HUP
# the same slowed time as the chips' emulators (SLOW=2: everything at half speed, for a host that cannot keep up)
export SCRIBBLER_SLOW=${SLOW:-1} SCRIBBLER_CLOCK_FILE=/tmp/scribbler-hi/chips/clock
IN=()
if [ "${1:-}" = --resume ]; then
  cp --reflink=auto --sparse=always "$2.img" ${IMG:-hi.img} || exit 1
  IN=(-incoming "exec:cat /tmp/scribbler-hi/$2.state"); shift 2
fi
# the serial console shared: a window that shows it (console-view.sh on watch.sock), and input.sock to type into it
for p in $(pgrep -f 'serial-hu[b].py con.sock'); do kill $p; done
( for i in $(seq 100); do [ -S con.sock ] && break; sleep 0.1; done
  exec python3 ~/my-projects/scribbler/tools/serial-hub.py con.sock watch.sock input.sock console-transcript.log ) >/dev/null 2>&1 &
pgrep -f 'console-vie[w].sh' >/dev/null || (konsole --title "Creality Hi console" -e /tmp/scribbler-hi/console-view.sh >/dev/null 2>&1 &)
[ ${#IN[@]} -gt 0 ] && (sleep 4; echo cont | socat -t2 - unix-connect:mon.sock >/dev/null 2>&1) &
$HI_WRAP ~/scribbler-work/vm/build/qemu-system-arm -M creality-hi,debug-uart=on -bios ~/scribbler-work/firmware/hi/swu/uboot \
  -name "scribbler: Creality Hi" -display gtk,zoom-to-fit=off,scale=2 \
  -chardev socket,id=con,path=con.sock,server=on,wait=off,logfile=uart0.log,logappend=off -serial chardev:con \
  -serial unix:shell.sock,server=on,wait=off \
  $([ -S chips/mcu.sock ] && echo "-chardev socket,id=cm,path=chips/mcu.sock,reconnect-ms=500 -serial chardev:cm -chardev socket,id=cn,path=chips/nozzle.sock,reconnect-ms=500 -serial chardev:cn -chardev socket,id=cb,path=chips/bed.sock,reconnect-ms=500 -serial chardev:cb") \
  $([ -S chips/mcu.sock ] && [ -S rs485.sock ] && echo "-chardev socket,id=cr,path=rs485.sock,reconnect-ms=500 -serial chardev:cr") \
  -monitor unix:mon.sock,server,nowait -qmp unix:qmp.sock,server,nowait \
  -nic user,model=t113-wifi,net=10.0.3.0/24,dhcpstart=10.0.3.15 -netdev user,id=n0,hostfwd=tcp:127.0.0.1:8425-:7125,hostfwd=tcp:127.0.0.1:8480-:80,hostfwd=tcp:127.0.0.1:8499-:9999,hostfwd=tcp:127.0.0.1:5555-:5555 \
  $([ ${#IN[@]} -eq 0 ] && echo "-device usb-net,netdev=n0,id=net0") \
  -drive file=/tmp/scribbler-hi/${IMG:-hi.img},format=raw,if=sd $HI_DEBUG "${IN[@]}" "$@" &
HI=$!
wait $HI
