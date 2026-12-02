#!/bin/bash
# chips.sh: the Hi's two controller chips, each in an emulator of its own, on one simulated machine.
# Their serial lines are chips/mcu.sock and chips/nozzle.sock (the Hi's UART2 and UART3 connect there).
cd /tmp/scribbler-hi/chips || exit 1
FW=/tmp/scribbler-hi/chips/fw     # the firmware's, and for the bed board (none is shipped) the tool head's as a stand-in
pkill -f "printer-boards,desc=printer.json,chip=[0-9],world=hi-world" 2>/dev/null; sleep 1
rm -f hi-world hi-world.* *.sock
# The clock file is shared with the running printer, which keeps the file it opened: a new file
# here and the two no longer slow down together (the printer stayed at the last factor - 0.6 of
# real time - and Klipper saw 120 MHz chips at 197 MHz: "Timer too close", "Stepper too far in
# past").  So the same file, set back to full speed in place.
printf '\144\0\0\0' | dd of=clock conv=notrunc status=none
export SCRIBBLER_SLOW=${SLOW:-1} SCRIBBLER_BUSY_SLOW=1 SCRIBBLER_PROBE_SLOW=1 SCRIBBLER_LAG_SLOW=20 SCRIBBLER_CLOCK_FILE=$PWD/clock
n=0
for c in "mcu mcu0_110_G32-mcu0_020_000.bin" "nozzle noz0_110_G30-noz0_019_000.bin" "bed bed0_110_G30-bed0_000_000-standin.bin"; do
  set -- $c
  ~/scribbler-work/vm/build/qemu-system-arm -display none -icount shift=3,sleep=on,align=on \
    -M "printer-boards,desc=printer.json,chip=$n,world=hi-world,bootloader=on" -kernel "$FW/$2" \
    -serial "unix:$1.sock,server=on,wait=off" $([ $n = 0 ] && echo "-serial unix:motion.sock,server=on,wait=off") \
    -monitor "unix:$1-mon.sock,server,nowait" -qmp "unix:$1-qmp.sock,server,nowait" 2> "$1.err" < /dev/null > /dev/null &
  [ $n = 0 ] && while [ ! -s hi-world ]; do sleep 0.1; done
  n=$((n+1))
done
sleep 1; ls *.sock | tr '\n' ' '; echo
