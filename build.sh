#!/usr/bin/env bash
# Builds the emulators: QEMU (a fixed release) plus the machines of this repository - the X2000E
# boards (qemu-system-mipsel), the Allwinner T113 boards and the controller chips
# (qemu-system-arm), the 64-bit Allwinner H616 board of the Sovol SV08 (qemu-system-aarch64) and
# the T113's own RISC-V core, Klipper's main controller on the SPARKX i8's own board
# (qemu-system-riscv64).
#
# usage: build.sh            build (first run: fetch QEMU, configure)
#        build.sh --clean    throw the QEMU tree and the build away first
# Work directory: $SCRIBBLER_WORK (default ~/scribbler-work/vm).  Result: <work>/build/qemu-system-{mipsel,arm,aarch64,riscv64}
# Needs: git, a C compiler, meson, ninja, glib2, pixman, libslirp (the printers' network), libusb-1.0
# (this computer's own USB devices for a printer, `scribbler usb ID pc`: QEMU takes it when it is
# installed; without it the emulators have no usb-host and that command says so), GTK 3
# for run.sh's window (and SDL2 if wanted).  SCRIBBLER_CONFIGURE replaces "--enable-gtk" among
# the options for QEMU's configure: the manager needs no window of QEMU's ("--disable-gtk").
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
WORK=${SCRIBBLER_WORK:-$HOME/scribbler-work/vm}
QEMU_TAG=v11.1.3
QEMU_URL=https://gitlab.com/qemu-project/qemu.git

[ "${1:-}" = --clean ] && rm -rf "$WORK/qemu" "$WORK/build"
mkdir -p "$WORK"
if [ ! -d "$WORK/qemu" ]; then
    git clone --depth 1 -b "$QEMU_TAG" "$QEMU_URL" "$WORK/qemu"
fi
cd "$WORK/qemu"
# our changes to QEMU's own files: applied once, onto the untouched release
if grep -q CONFIG_X2000 hw/mips/meson.build && ! grep -q CONFIG_KE_MAINBOARD hw/arm/meson.build; then
    echo "The QEMU tree in $WORK/qemu has an older version of this repository's patch." >&2
    echo "Run build.sh --clean (it fetches QEMU again), or undo the old patch there by hand." >&2
    exit 1
fi
if ! grep -q CONFIG_KE_MAINBOARD hw/arm/meson.build; then
    for p in "$HERE"/patches/*.patch; do git apply "$p"; done
fi
# a tree patched before the X2600 machine came: its file joins the X2000 family's line of the patch
if ! grep -q "'x2600.c'" hw/mips/meson.build; then
    sed "s/files('x2000.c', /files('x2000.c', 'x2600.c', /" hw/mips/meson.build > hw/mips/meson.build.new
    mv hw/mips/meson.build.new hw/mips/meson.build
fi
# our own files: linked, so that edits in this repository are what gets built
"$HERE/tools/link-qemu-tree.sh" "$WORK/qemu" "$HERE"

mkdir -p "$WORK/build"; cd "$WORK/build"
if [ ! -f build.ninja ] || ! grep -q riscv64-softmmu config.status; then
    "$WORK/qemu/configure" --target-list=mipsel-softmmu,arm-softmmu,aarch64-softmmu,riscv64-softmmu --disable-docs \
        --disable-werror --disable-guest-agent --disable-tools ${SCRIBBLER_CONFIGURE:---enable-gtk}
fi
EXE=$([ "${OS:-}" = Windows_NT ] && echo .exe || true)
ninja "qemu-system-mipsel$EXE" "qemu-system-arm$EXE" "qemu-system-aarch64$EXE" "qemu-system-riscv64$EXE"
# QEMU's keyboard maps (the printers' VNC screens need en-us) and device trees: not dependencies of
# the emulators, so a fresh build directory would otherwise have none
# (none without libxkbcommon: then QEMU's ready-made ones in qemu/pc-bios/keymaps are used; a bare
# "ninja" would build everything)
DATA=$(ninja -t targets all | grep -E '^pc-bios/(keymaps|dtb)/[^ /:]*:' | cut -d: -f1 || true)
[ -z "$DATA" ] || ninja $DATA
echo "built: $WORK/build/qemu-system-mipsel, qemu-system-arm, qemu-system-aarch64 and qemu-system-riscv64"
