#!/usr/bin/env bash
# Starts an emulated K1: its mainboard (the SoC) and its three microcontrollers - mainboard,
# tool head, bed - joined by their serial lines (the SoC's UART7, UART1 and UART9).
#
# usage: run-k1.sh <eMMC image> <directory with the K1's MCU firmware> [extra options for the SoC's emulator]
#   The firmware directory is /usr/share/klipper/fw/K1 of the printer's image (mcu0_*, noz0_*, bed0_*).
#   ACCEL_SLOW=2 how much slower time passes while the accelerometer measures (input shaping):
#                there Klipper on the emulated pad cannot keep up otherwise.  1: not at all.
#   SLOW=2       everything at half speed, always (any factor from 1).
#   RUN, SCALE, SERIAL, VIEW as for run-printer.sh.  In RUN: console.log, tap-mcu.log,
#   tap-nozzle.log, tap-bed.log (tools/klipper-proto.py decode), pad-mon.sock / pad-qmp.sock,
#   mcu-qmp.sock (qom-get /machine state: the simulated printer), motion.sock.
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

rm -f clock
export NOCRY_SLOW="${SLOW:-1}" NOCRY_ACCEL_SLOW="${ACCEL_SLOW:-2}" NOCRY_CLOCK_FILE="$PWD/clock"
# One emulator for each chip, all on the same simulated printer (the file "world").  The first
# also reports the motion (motion.sock, for tools/printer-view.py).
rm -f world motion.sock
chip() {    # chip <number> <name> <firmware> [more options]
    local n=$1 name=$2 fw=$3; shift 3
    "$WORK/build/qemu-system-arm" -display none -icount shift=3,sleep=on,align=on \
        -M "k1-boards,chip=$n,world=world" -kernel "$fw" \
        -serial unix:$name.sock,server=on,wait=off "$@" \
        -monitor unix:$name-mon.sock,server,nowait -qmp unix:$name-qmp.sock,server,nowait 2>$name.err &
}
chip 0 mcu "$(newest 'mcu0_*_G32-*.bin')" -serial unix:motion.sock,server=on,wait=off
while [ ! -s world ]; do sleep 0.1; done
chip 1 nozzle "$(newest 'noz0_*_G30-*.bin')"
chip 2 bed "$(newest 'bed0_*_G21-*.bin')"
if [ -n "${VIEW:-}" ]; then
    python3 "$HERE/tools/printer-view.py" motion.sock "$([ "$VIEW" = 1 ] && echo 8125 || echo "$VIEW")" k1 &
fi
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
