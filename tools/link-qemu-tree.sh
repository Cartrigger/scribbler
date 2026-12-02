#!/usr/bin/env bash
# link-qemu-tree.sh [QEMU_TREE] [REPO]: (re)makes the links from a QEMU source tree to this
# repository's own machine files (qemu/hw/{arm,mips,misc,riscv}/*), so that edits in the
# repository are what gets built.  build.sh runs it; run it by hand after moving either folder.
#
#   QEMU_TREE  default: <work>/qemu ($SCRIBBLER_WORK, else ~/scribbler-work/vm)
#   REPO       default: the repository this script is in
#
# The links are relative where the system's ln can make them (GNU ln -r), else absolute.  Links
# of an earlier run that lead nowhere now (a file renamed or removed here, or a folder moved)
# are taken away; nothing else in the tree is touched.
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
REPO=$(cd "${2:-$HERE/..}" && pwd)
if [ -n "${1:-}" ]; then
    TREE=$1
else
    TREE=${SCRIBBLER_WORK:-$HOME/scribbler-work/vm}/qemu
fi
TREE=$(cd "$TREE" && pwd)
[ -f "$TREE/hw/arm/meson.build" ] || { echo "$TREE is not a QEMU source tree" >&2; exit 2; }
[ -d "$REPO/qemu/hw/arm" ] || { echo "$REPO is not this repository" >&2; exit 2; }

relative=no
if ln --help 2>&1 | grep -q -- '--relative'; then relative=yes; fi

made=0; gone=0
for dir in arm mips misc riscv; do
    # links of ours that lead nowhere now
    for l in "$TREE/hw/$dir"/*; do
        if [ -L "$l" ] && [ ! -e "$l" ]; then
            case $(readlink "$l") in
                */qemu/hw/$dir/*) rm -f "$l"; gone=$((gone + 1)) ;;
            esac
        fi
    done
    for f in "$REPO/qemu/hw/$dir"/*; do
        [ -f "$f" ] || continue
        to="$TREE/hw/$dir/$(basename "$f")"
        if [ -e "$to" ] && [ ! -L "$to" ]; then
            echo "left alone (a file of the tree, not a link): $to" >&2
            continue
        fi
        if [ $relative = yes ]; then ln -sfr "$f" "$to"; else ln -sf "$f" "$to"; fi
        made=$((made + 1))
    done
done

echo "linked $made files of $REPO/qemu into $TREE ($([ $relative = yes ] && echo relative || echo absolute) links); $gone stale links removed"
