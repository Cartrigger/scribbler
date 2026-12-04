#!/usr/bin/env bash
# build.sh [OUT]: builds the timing benchmark's guest (guest.c) with zig - OUT, default
# bench-guest.bin beside this file.  `scribbler timing --emulators --guest OUT` runs it.
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
OUT=${1:-$HERE/bench-guest.bin}
T=$(mktemp -d)
trap 'rm -rf "$T"' EXIT
zig cc -target thumb-freestanding-eabi -mcpu=cortex_m3 -Os -ffreestanding -nostdlib -fno-stack-protector \
    -Wall -Wextra -Wno-initializer-overrides -Wl,-T,"$HERE/guest.ld" -Wl,--gc-sections -Wl,-e,reset -o "$T/guest.elf" "$HERE/guest.c"
zig objcopy -O binary "$T/guest.elf" "$OUT"
ls -l "$OUT"
