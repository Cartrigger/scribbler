#!/usr/bin/env bash
# Builds the emulator: QEMU (a fixed release) plus the X2000E machine of this repository.
#
# usage: build.sh            build (first run: fetch QEMU, configure)
#        build.sh --clean    throw the QEMU tree and the build away first
# Work directory: $NOCRY_VM_WORK (default ~/nocry-work/vm).  Result: <work>/build/qemu-system-mipsel
# Needs: git, a C compiler, meson, ninja, glib2, pixman, GTK 3 (and SDL2 if wanted).
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
WORK=${NOCRY_VM_WORK:-$HOME/nocry-work/vm}
QEMU_TAG=v11.1.3
QEMU_URL=https://gitlab.com/qemu-project/qemu.git

[ "${1:-}" = --clean ] && rm -rf "$WORK/qemu" "$WORK/build"
mkdir -p "$WORK"
if [ ! -d "$WORK/qemu" ]; then
    git clone --depth 1 -b "$QEMU_TAG" "$QEMU_URL" "$WORK/qemu"
fi
cd "$WORK/qemu"
# our changes to QEMU's own files: applied once, onto the untouched release
if ! grep -q CONFIG_X2000 hw/mips/meson.build; then
    for p in "$HERE"/patches/*.patch; do git apply "$p"; done
fi
# our own files: linked, so that edits in this repository are what gets built
for f in "$HERE"/qemu/hw/mips/*; do ln -sf "$f" hw/mips/; done

mkdir -p "$WORK/build"; cd "$WORK/build"
if [ ! -f build.ninja ]; then
    "$WORK/qemu/configure" --target-list=mipsel-softmmu --enable-gtk --disable-docs \
        --disable-werror --disable-guest-agent --disable-tools
fi
ninja qemu-system-mipsel
echo "built: $WORK/build/qemu-system-mipsel"
