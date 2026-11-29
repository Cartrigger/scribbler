#!/usr/bin/env bash
# Starts an emulated K1: its mainboard (the SoC) and its three microcontrollers - mainboard,
# tool head, bed - joined by their serial lines (the SoC's UART7, UART1 and UART9).
#
# usage: run-k1.sh <eMMC image> <directory with the K1's MCU firmware> [extra options for the SoC's emulator]
#   The firmware directory is /usr/share/klipper/fw/K1 of the printer's image (mcu0_*, noz0_*, bed0_*).
#   RUN, SCALE, SERIAL as for run-printer.sh.  In RUN: console.log, tap-mcu.log, tap-nozzle.log,
#   tap-bed.log (tools/klipper-proto.py decode), pad-mon.sock / pad-qmp.sock, mcu-mon.sock.
# State: the microcontrollers run Creality's firmware as bare chips; no printer is simulated
# around them yet, so Klipper finds them and then misses its stepper drivers and sensors.
set -euo pipefail
IMG=$(realpath "${1:?usage: run-k1.sh <eMMC image> <firmware directory> [qemu options]}")
FW=$(realpath "${2:?the directory with mcu0_*.bin, noz0_*.bin and bed0_*.bin}"); shift 2
HERE=$(cd "$(dirname "$0")" && pwd)
WORK=${NOCRY_VM_WORK:-$HOME/nocry-work/vm}
RUN=${RUN:-$(mktemp -d /tmp/nocry-k1.XXXXXX)}
mkdir -p "$RUN"; cd "$RUN"
newest() { ls "$FW"/$1 | sort | tail -1; }      # the firmware for the newest board revision
rm -f mcu.sock nozzle.sock bed.sock pad-mcu.sock pad-nozzle.sock pad-bed.sock tap-*.log
trap 'kill $(jobs -p) 2>/dev/null' EXIT

"$WORK/build/qemu-system-arm" -display none -icount "shift=${ICOUNT_SHIFT:-2},sleep=on,align=on" \
    -M "k1-boards,mcu-fw=$(newest 'mcu0_*_G32-*.bin'),nozzle-fw=$(newest 'noz0_*_G30-*.bin'),bed-fw=$(newest 'bed0_*_G21-*.bin')" \
    -serial unix:mcu.sock,server=on,wait=off -serial unix:nozzle.sock,server=on,wait=off \
    -serial unix:bed.sock,server=on,wait=off \
    -monitor unix:mcu-mon.sock,server,nowait -qmp unix:mcu-qmp.sock,server,nowait 2>mcu.err &
for m in mcu nozzle bed; do
    python3 "$HERE/tools/serial-tap.py" pad-$m.sock $m.sock tap-$m.log &
done
while [ ! -S pad-mcu.sock ] || [ ! -S pad-nozzle.sock ] || [ ! -S pad-bed.sock ] || [ ! -S bed.sock ]; do sleep 0.1; done

echo "run directory: $RUN"
# the SoC's UARTs in order, the console (UART2) first: 0, 1 (tool head), 3..6, 7 (mainboard), 8, 9 (bed)
SERIAL=${SERIAL:-file:console.log} "$HERE/run.sh" k1 "$IMG" \
    -serial null -serial unix:pad-nozzle.sock -serial null -serial null -serial null -serial null \
    -serial unix:pad-mcu.sock -serial null -serial unix:pad-bed.sock \
    -monitor unix:pad-mon.sock,server,nowait -qmp unix:pad-qmp.sock,server,nowait "$@"
