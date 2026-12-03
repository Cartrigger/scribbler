#!/bin/sh
# build-adbd.sh [--mips|--aarch64] [SRC] OUT: the adb daemon for the ARM printers (Hi, K2, K3, ...:
# ARMv7, static, musl), for `scribbler create NAME MODEL adb=OUT`; with --mips, for the Ingenic ones
# (Nebula Pad: Ender-3 V3 KE, CR-10 SE; K1, K1 Max, K1C): MIPS32r5 little endian, hard float,
# FP-XX, NaN-2008, static, musl; with --aarch64, for the 64-bit ARM ones (Sovol SV08: Cortex-A53,
# static, musl). Their kernels refuse a legacy-NaN program, so a MIPS build is
# checked here with readelf where there is one (the flags must name nan2008).
#
# The daemon is nocry-adbd, a small adb daemon without authentication from the nocry
# repository: SRC is its directory there, tools/adbd (default: ../nocry/tools/adbd beside this
# repository). Nothing is written into SRC. The firmware's own adbd will not do: its "adb shell"
# is a login prompt, and it runs away with the processor when there is no USB device port to
# serve.
#
# Where the daemon listens is said by whoever starts it: the printer's service (written by
# `create`) runs it with --tcp 0.0.0.0:5555, on the emulator's private network. This build also
# carries that as its default, used when it is started without arguments, so it works too in
# a printer made before the service said so (one made with the old daemon, whose service passes
# nothing) if it is put there in place of the old one. `OUT --version` shows it
# ("without arguments: --tcp 0.0.0.0:5555"). That means: never run this file on a machine
# whose network you do not trust - whoever reaches port 5555 is root there.
#
# The printer's service also gives it the board's spare UART (--tty /dev/ttySn; nocry-adbd 0.2.0
# or newer: adb with or without a network). `create` looks whether the daemon it is given knows
# --tty, and leaves the UART out of the service of one that does not.
#
# Needs zig (0.13 or newer; 0.17 was used): it is the cross-compiler and brings musl for the
# target, on Linux, macOS and Windows alike. Nothing else is needed - no make, no ARM gcc.
# On Windows run this file in Git Bash, MSYS2 or WSL; or type the zig line by hand in
# PowerShell, in the daemon's folder (tools/adbd of nocry) - there without the default above
# (PowerShell's quoting of it differs between its versions), which the printers made by this
# launcher do not need:
#   zig cc -target arm-linux-musleabihf -mcpu=cortex_a7 -static -O2 -s -std=c11 -o nocry-adbd (Get-ChildItem src\*.c).FullName
# and for the Ingenic printers
#   zig cc -target mipsel-linux-musleabihf -mcpu=mips32r5+nan2008+fpxx -static -O2 -s -std=c11 -o nocry-adbd (Get-ChildItem src\*.c).FullName
# (Untested on macOS and Windows; zig is the same program there.) With an ARM musl gcc
# instead of zig (Linux): make -C SRC O=DIR LDFLAGS=-static CC=arm-linux-musleabihf-gcc
#   DEFAULT_ARGS="--tcp 0.0.0.0:5555"
#
# (Until 2026-12 this script built android-tools 4.2.2's adbd from nocry's rescue tree; see git
# history. Printers made with that daemon keep it until they are made again.)
set -e
here=$(cd "$(dirname "$0")" && pwd)
target=arm-linux-musleabihf
cpu=cortex_a7
what=ARM
if [ "$1" = "--mips" ]; then
    target=mipsel-linux-musleabihf
    cpu=mips32r5+nan2008+fpxx
    what=MIPS
    shift
elif [ "$1" = "--aarch64" ]; then
    target=aarch64-linux-musl
    cpu=cortex_a53
    what=ARM64
    shift
fi
case $# in
1) SRC=$here/../../../nocry/tools/adbd; OUT=$1 ;;
2) SRC=$1; OUT=$2 ;;
*) echo "usage: $0 [--mips|--aarch64] [SRC] OUT    SRC: tools/adbd of the nocry repository (default: ../nocry/tools/adbd beside this one); --mips: for the Ingenic printers; --aarch64: for the SV08" >&2; exit 2 ;;
esac
if [ -f "$SRC/adbd/adb.c" ]; then
    echo "$SRC is android-tools' core directory: this script builds nocry-adbd now, from tools/adbd of the nocry repository" >&2
    exit 2
fi
if [ ! -f "$SRC/src/main.c" ] || [ ! -f "$SRC/src/adbd.h" ]; then
    echo "$SRC: not nocry-adbd's directory (tools/adbd of the nocry repository, with src/main.c)" >&2
    exit 2
fi
command -v zig >/dev/null 2>&1 || { echo "zig is needed (https://ziglang.org/download/): it is the cross-compiler for the printer's $what" >&2; exit 2; }
zig cc -target $target -mcpu=$cpu -static -O2 -s -std=c11 -Wall \
    '-DDEFAULT_ARGS="--tcp 0.0.0.0:5555"' -o "$OUT" "$SRC"/src/*.c
if [ $what = MIPS ]; then
    if command -v readelf >/dev/null 2>&1; then
        flags=$(readelf -h "$OUT" | grep Flags)
        case $flags in
        *nan2008*) echo "$flags" ;;
        *) echo "$OUT: not a NaN-2008 program ($flags): the printers' kernels would refuse it" >&2; rm -f "$OUT"; exit 1 ;;
        esac
        readelf -A "$OUT" | grep -E 'ISA:|FP ABI'
    else
        echo "(no readelf here to check the NaN-2008 flag; zig has set it as asked)"
    fi
fi
ls -l "$OUT"
