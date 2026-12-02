#!/usr/bin/env bash
# Starts an emulated board in a window.
#
# usage: run.sh <nebula|k1>[,rotate=90] <eMMC image> [extra qemu options]
#   rotate=90 (or 180, 270) turns the picture clockwise in the window, for a screen mounted on its side.
#   SCALE=2 shows every pixel of the 480x272 screen twice as wide and high (any factor, also 1.5).
#   TB_SIZE=N    megabytes for QEMU's cache of translated code (default 1024, at most 2048).
#   DISK_CACHE=unsafe   never wait for the host to sync the image (faster; a host crash can lose writes).
#   The serial console goes to the terminal unless SERIAL is set (e.g. SERIAL=file:/tmp/console.log).
#   QEMU=path chooses the emulator binary (default: the build in $SCRIBBLER_WORK or ~/scribbler-work/vm).
set -euo pipefail
BOARD=${1:?usage: run.sh <nebula|k1> <eMMC image> [qemu options]}; IMG=${2:?eMMC image}; shift 2
WORK=${SCRIBBLER_WORK:-${NOCRY_VM_WORK:-$(w=$HOME/scribbler-work/vm; [ -d "$w" ] || [ ! -d "$HOME/nocry-work/vm" ] || w=$HOME/nocry-work/vm; echo "$w")}}
QEMU=${QEMU:-$WORK/build/qemu-system-mipsel}
exec "$QEMU" -M "$BOARD" -accel "tcg,tb-size=${TB_SIZE:-1024}" -name "scribbler: ${BOARD%%,*} ($(basename "$IMG"))" \
    -drive "file=$IMG,format=raw,if=sd,cache=${DISK_CACHE:-writeback}" \
    -display "gtk,zoom-to-fit=off,scale=${SCALE:-1}" -serial "${SERIAL:-mon:stdio}" "$@"
