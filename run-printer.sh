#!/usr/bin/env bash
# Starts an emulated Ender-3 V3 KE: the Nebula Pad and the printer's mainboard, joined by
# their serial line (the pad's UART1, the mainboard's USART1).
#
# usage: run-printer.sh <eMMC image> <mainboard firmware> [extra options for the pad's emulator]
#   The mainboard firmware is in the printer's image: /usr/share/klipper/fw/F005/mcu0_*.bin
#   (unpack the image's root file system, or take it from a firmware package with nocry unpack).
#   RUN=dir      where the sockets and logs go (default: a new directory under /tmp; socket
#                paths must stay short, so not a deep one)
#   ROTATE=90    how the pad's picture is turned (default 90: the KE's screen stands upright)
#   SCALE=2      the window's size, as for run.sh
#   SERIAL=...   the pad's console, as for run.sh (default: the file console.log in RUN)
#   DESC=file    the printer as described in that file (tools/printer-desc.py) instead of the KE
#   VIEW=1       also serve a picture of the printer at work on http://127.0.0.1:8125/
#                (VIEW=<port> for another port; tools/printer-view.py)
# In RUN: console.log, tap.log (what passed between pad and mainboard: tools/klipper-proto.py
# decode), pad-mon.sock / pad-qmp.sock and mcu-mon.sock / mcu-qmp.sock (the emulators' monitors),
# motion.sock (where the printer's axes are, for tools/printer-view.py).
set -euo pipefail
IMG=$(realpath "${1:?usage: run-printer.sh <eMMC image> <mainboard firmware> [qemu options]}")
FW=$(realpath "${2:?the mainboard firmware (mcu0_*.bin)}"); shift 2
HERE=$(cd "$(dirname "$0")" && pwd)
WORK=${NOCRY_VM_WORK:-$HOME/nocry-work/vm}
RUN=${RUN:-$(mktemp -d /tmp/nocry-vm.XXXXXX)}
mkdir -p "$RUN"; cd "$RUN"
rm -f mcu.sock pad.sock motion.sock
trap 'kill $(jobs -p) 2>/dev/null' EXIT

# the mainboard: its clock is the count of instructions, held to real time
"$WORK/build/qemu-system-arm" -M "$([ -n "${DESC:-}" ] && echo "printer-boards,desc=$(realpath "$DESC")" || echo ke-mainboard)" -kernel "$FW" -display none \
    -icount shift=3,sleep=on,align=on \
    -serial unix:mcu.sock,server=on,wait=off \
    -serial unix:motion.sock,server=on,wait=off \
    -monitor unix:mcu-mon.sock,server,nowait -qmp unix:mcu-qmp.sock,server,nowait 2>mcu.err &
python3 "$HERE/tools/serial-tap.py" pad.sock mcu.sock tap.log &
while [ ! -S pad.sock ] || [ ! -S mcu.sock ]; do sleep 0.1; done
if [ -n "${VIEW:-}" ]; then
    # the bed from above with the plastic the simulated printer lays down, in a browser
    python3 "$HERE/tools/printer-view.py" motion.sock "$([ "$VIEW" = 1 ] && echo 8125 || echo "$VIEW")" &
fi

echo "run directory: $RUN"
SERIAL=${SERIAL:-file:console.log} "$HERE/run.sh" "nebula,rotate=${ROTATE:-90}" "$IMG" \
    -serial null -serial unix:pad.sock \
    -monitor unix:pad-mon.sock,server,nowait -qmp unix:pad-qmp.sock,server,nowait "$@"
