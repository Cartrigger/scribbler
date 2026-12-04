#!/usr/bin/env bash
# Builds the program of the attachable Klipper toolhead board (`scribbler attach ID klipper-toolhead`):
# upstream Klipper at a fixed commit for an STM32F103 with an 8 MHz crystal, no boot loader, CAN on
# PB8/PB9 at the bus's bit rate. Klipper is GPL-3.0; it is fetched and built here, not kept in this
# repository.
#
# usage: build-klipper-can.sh [BITRATE]      (500000 when not given; 1000000 for a bus at 1 Mbit/s)
# Needs: git, make, python3, an arm-none-eabi-gcc on PATH (or CROSS_PREFIX=/path/to/arm-none-eabi-).
# Result: $SCRIBBLER_WORK/cache/klipper-can/klipper-can-f103-BITRATE.bin (and .dict, .config)
set -euo pipefail
RATE=${1:-500000}
KLIPPER_URL=https://github.com/Klipper3d/klipper.git
# v0.13.0 (2025-04-11): the printers' own Klipper hosts are older than its 2026 changes
# (Creality's on the K1 CFS-C line could not send query_analog_in to a v0.14 board)
KLIPPER_COMMIT=61c0c8d2ef40340781835dd53fb04cc7a454e37a
WORK=${SCRIBBLER_WORK:-$HOME/scribbler-work/vm}
OUT=$WORK/cache/klipper-can
SRC=$OUT/klipper-src
case "$RATE" in *[!0-9]*|"") echo "BITRATE: a number of bit/s (500000, 1000000)" >&2; exit 2;; esac
CROSS_PREFIX=${CROSS_PREFIX:-arm-none-eabi-}
command -v "${CROSS_PREFIX}gcc" >/dev/null || { echo "no ${CROSS_PREFIX}gcc: install an ARM cross compiler (arm-none-eabi-gcc, -newlib) or give CROSS_PREFIX" >&2; exit 1; }

mkdir -p "$OUT"
if [ ! -d "$SRC/.git" ]; then
    git clone -q "$KLIPPER_URL" "$SRC"
fi
git -C "$SRC" fetch -q origin "$KLIPPER_COMMIT" 2>/dev/null || true
git -C "$SRC" -c advice.detachedHead=false checkout -q "$KLIPPER_COMMIT"
cat > "$SRC/.config" <<EOF
CONFIG_LOW_LEVEL_OPTIONS=y
CONFIG_MACH_STM32=y
CONFIG_MACH_STM32F103=y
CONFIG_STM32_FLASH_START_0000=y
CONFIG_STM32_CLOCK_REF_8M=y
CONFIG_STM32_MMENU_CANBUS_PB8_PB9=y
CONFIG_CANBUS_FREQUENCY=$RATE
EOF
make -C "$SRC" CROSS_PREFIX="$CROSS_PREFIX" olddefconfig >/dev/null
grep -q "^CONFIG_CANBUS_FREQUENCY=$RATE\$" "$SRC/.config" || { echo "Klipper's configuration did not take CAN at $RATE" >&2; exit 1; }
make -C "$SRC" CROSS_PREFIX="$CROSS_PREFIX" clean >/dev/null
make -C "$SRC" CROSS_PREFIX="$CROSS_PREFIX" -j"$(nproc 2>/dev/null || echo 2)" >/dev/null
cp "$SRC/out/klipper.bin" "$OUT/klipper-can-f103-$RATE.bin"
cp "$SRC/out/klipper.dict" "$OUT/klipper-can-f103-$RATE.dict"
cp "$SRC/.config" "$OUT/klipper-can-f103-$RATE.config"
echo "built: $OUT/klipper-can-f103-$RATE.bin (Klipper $(git -C "$SRC" describe --tags --always))"
