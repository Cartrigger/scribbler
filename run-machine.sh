#!/usr/bin/env bash
# Starts an emulated printer of any described kind: the SoC's board and the printer's
# microcontrollers, each in an emulator of its own, joined by their serial lines.
#
# usage: run-machine.sh <eMMC image> <printer.cfg | description.json> <firmware directory> [extra options for the SoC's emulator]
#   printer.cfg          the printer's own Klipper configuration, from its image:
#                        /usr/share/klipper/config/<board>/printer.cfg (tools/printer-desc.py reads it)
#   firmware directory   the image's /usr/share/klipper/fw/<model>/ (mcu0_*.bin, noz0_*.bin, bed0_*.bin)
#   ETHERNET=1    the board has its Ethernet socket (K1 Max): the network is there, not on Wi-Fi
#   PAD=nebula|k1  the SoC's board (screen, touch, console).  Default: k1 for a CoreXY printer,
#                  nebula (the Nebula Pad, as on the Ender-3 V3 KE and CR-10 SE) otherwise.
#   ROTATE=90      how the picture is turned (default: 90 for nebula, the board's own for k1)
#   VIEW=1         also serve a picture of the printer at work on http://127.0.0.1:8125/ (VIEW=<port>)
#   BUSY_SLOW=2   for a slower computer: how much slower time passes while an accelerometer
#                 measures, where Klipper on the emulated SoC cannot keep up with that otherwise
#   PROBE_SLOW=3  the same while a CR-Touch probes from another chip than the Z motor's.
#                 Both are off (1) unless given
#   LAG_SLOW=20    at most this much slower when a chip's emulator falls behind the others on a
#                  busy host (slowed by what it needs, so that Klipper sees no chip's clock
#                  bend).  1: never
#   SLOW=2         everything slower, always
#   RUN=dir      where the sockets and logs go (default: a new directory under /tmp; socket
#                paths must stay short)
#   SCALE, SERIAL, DISK_CACHE, TB_SIZE as for run.sh.
# In RUN: printer.json (the description in use), console.log, for each chip <name>.err,
# <name>-mon.sock, <name>-qmp.sock (qom-get /machine state: the simulated printer) and
# tap-<name>.log (what passed between SoC and chip: tools/klipper-proto.py decode),
# pad-mon.sock / pad-qmp.sock, motion.sock.
set -euo pipefail
IMG=$(realpath "${1:?usage: run-machine.sh <eMMC image> <printer.cfg | description.json> <firmware directory> [qemu options]}")
WHAT=$(realpath "${2:?the printer: its printer.cfg, or a description made by tools/printer-desc.py}")
FW=$(realpath "${3:?the directory with the firmware of the microcontrollers}"); shift 3
HERE=$(cd "$(dirname "$0")" && pwd)
WORK=${SCRIBBLER_WORK:-${NOCRY_VM_WORK:-$(w=$HOME/scribbler-work/vm; [ -d "$w" ] || [ ! -d "$HOME/nocry-work/vm" ] || w=$HOME/nocry-work/vm; echo "$w")}}
RUN=${RUN:-$(mktemp -d /tmp/scribbler.XXXXXX)}
mkdir -p "$RUN"; cd "$RUN"
trap 'kill $(jobs -p) 2>/dev/null' EXIT

case "$WHAT" in
    *.json) cp "$WHAT" printer.json ;;
    *)      python3 "$HERE/tools/printer-desc.py" "$WHAT" --fw "$FW" > printer.json ;;
esac
# from the description: for each chip "<number> <name> <firmware file> <the SoC's UART>", then "kind <corexy|cartesian>"
PLAN=$(python3 - "$FW" <<'EOF'
import glob, json, os, re, sys
d = json.load(open('printer.json'))
prefix = {'mcu': 'mcu0_', 'nozzle': 'noz0_', 'bed': 'bed0_'}
for n, m in enumerate(d['mcus']):
    fw = m.get('firmware')
    if not fw:                  # a description without firmware names: the newest GigaDevice build of each
        files = sorted(glob.glob(os.path.join(sys.argv[1], prefix.get(m['name'], m['name']) + '*.bin')))
        fw = os.path.basename(([f for f in files if re.search(r'_G\d+-', f)] or files or [''])[-1])
    uart = re.fullmatch(r'/dev/ttyS(\d+)', m.get('serial') or '')
    if not fw or not uart:
        sys.exit('chip "%s": %s' % (m['name'], 'no firmware in ' + sys.argv[1] if not fw else 'not on one of the SoC\'s UARTs (%s)' % m.get('serial')))
    print(n, m['name'], fw, uart.group(1))
print('kind', 'corexy' if d.get('corexy') else 'cartesian')
print('size', (d.get('bed_size') or [220])[0], max(250, round((d.get('travel') or [[0, 0], [0, 0], [0, 250]])[2][1])) if len(d.get('travel') or []) > 2 else 250)
EOF
)
KIND=$(awk '$1 == "kind" { print $2 }' <<<"$PLAN")
SIZE=$(awk '$1 == "size" { print $2, $3 }' <<<"$PLAN")
CHIPS=$(grep -v '^kind\|^size' <<<"$PLAN")
PAD=${PAD:-$([ "$KIND" = corexy ] && echo k1 || echo nebula)}

rm -f world clock motion.sock tap-*.log
export SCRIBBLER_SLOW="${SLOW:-1}" SCRIBBLER_BUSY_SLOW="${BUSY_SLOW:-1}" SCRIBBLER_PROBE_SLOW="${PROBE_SLOW:-1}" SCRIBBLER_LAG_SLOW="${LAG_SLOW:-20}" SCRIBBLER_CLOCK_FILE="$PWD/clock"
# One emulator for each chip, all on the same simulated printer (the file "world").  A chip's
# clock is its count of instructions, held to real time.  The first chip's emulator also
# reports the motion.
while read -r n name fw uart; do
    rm -f "$name.sock" "pad-$name.sock"
    "$WORK/build/qemu-system-arm" -display none -icount shift=3,sleep=on,align=on \
        -M "printer-boards,desc=$PWD/printer.json,chip=$n,world=world" -kernel "$FW/$fw" \
        -serial "unix:$name.sock,server=on,wait=off" $([ "$n" = 0 ] && echo "-serial unix:motion.sock,server=on,wait=off") \
        -monitor "unix:$name-mon.sock,server,nowait" -qmp "unix:$name-qmp.sock,server,nowait" 2>"$name.err" &
    [ "$n" != 0 ] || while [ ! -s world ]; do sleep 0.1; done
    python3 "$HERE/tools/serial-tap.py" "pad-$name.sock" "$name.sock" "tap-$name.log" &
done <<<"$CHIPS"
while read -r n name fw uart; do
    while [ ! -S "pad-$name.sock" ] || [ ! -S "$name.sock" ]; do sleep 0.1; done
done <<<"$CHIPS"
if [ -n "${VIEW:-}" ]; then
    python3 "$HERE/tools/printer-view.py" motion.sock "$([ "$VIEW" = 1 ] && echo 8125 || echo "$VIEW")" \
        "$([ "$KIND" = corexy ] && echo k1 || echo ke)" $SIZE &
fi

# The SoC's serial ports as its emulator takes them: the console first, then the other UARTs in order.
CONSOLE=$([ "$PAD" = k1 ] && echo 2 || echo 4)
SERIALS=()
for u in 0 1 2 3 4 5 6 7 8 9; do
    [ "$u" != "$CONSOLE" ] || continue
    name=$(awk -v u="$u" '$4 == u { print $2 }' <<<"$CHIPS")
    SERIALS+=(-serial "$([ -n "$name" ] && echo "unix:pad-$name.sock" || echo null)")
done
BOARD=$PAD
[ "$PAD" != nebula ] || BOARD="nebula,rotate=${ROTATE:-90}"
[ "$PAD" = nebula ] || [ -z "${ROTATE:-}" ] || BOARD="$PAD,rotate=$ROTATE"

echo "run directory: $RUN"
echo "$CHIPS" | awk '{ printf "chip %s (%s): %s on UART%s\n", $1, $2, $3, $4 }'
[ -z "${ETHERNET:-}" ] || BOARD="$BOARD,ethernet=on"
SERIAL=${SERIAL:-file:console.log} "$HERE/run.sh" "$BOARD" "$IMG" "${SERIALS[@]}" \
    -monitor unix:pad-mon.sock,server,nowait -qmp unix:pad-qmp.sock,server,nowait "$@"
