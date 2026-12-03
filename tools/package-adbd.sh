#!/bin/sh
# package-adbd.sh COMMIT OUT [SRC]: the adb daemons a release package carries, one for each of the
# printers' processors - OUT/nocry-adbd-arm, -mipsel, -aarch64 (what `create ... adb=on` and the
# window's "Developer access" put on a new printer) - built by tools/hi/build-adbd.sh with zig
# from the nocry repository (github.com/destinal/nocry, tools/adbd) at COMMIT (its full hash),
# with OUT/nocry-adbd.txt (which commit, which zig, the files' checksums; `scribbler where
# --tools` shows it) and the licences (nocry-adbd's and, linked into it, musl's).
# SRC: a clone of nocry that has COMMIT, instead of fetching one (nothing is written there).
#
# They are programs for the printers (static, musl), the same whichever computer builds them:
# the release workflow builds them once and puts them into the Linux, Windows and macOS packages
# (tools/ beside the programs; in the macOS bundle Contents/Resources/tools).
# For one's own work folder: tools/package-adbd.sh COMMIT ~/scribbler-work/vm/tools
set -e
here=$(cd "$(dirname "$0")" && pwd)
[ $# -ge 2 ] || { echo "usage: $0 COMMIT OUT [SRC]" >&2; exit 2; }
commit=$1; out=$2; src=$3
command -v zig >/dev/null 2>&1 || { echo "zig is needed (https://ziglang.org/download/)" >&2; exit 2; }
mkdir -p "$out"
out=$(cd "$out" && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
# the daemon's sources as they are at that commit
if [ -n "$src" ]; then
    git -C "$src" archive "$commit" tools/adbd | tar -x -C "$tmp"
    full=$(git -C "$src" rev-parse "$commit^{commit}")
else
    git init -q "$tmp/nocry"
    git -C "$tmp/nocry" fetch -q --depth 1 https://github.com/destinal/nocry "$commit"
    full=$(git -C "$tmp/nocry" rev-parse FETCH_HEAD)
    git -C "$tmp/nocry" archive FETCH_HEAD tools/adbd | tar -x -C "$tmp"
fi
case $full in
"$commit"*) ;;
*) echo "asked for nocry $commit, got $full" >&2; exit 1 ;;
esac
s=$tmp/tools/adbd
"$here/hi/build-adbd.sh" "$s" "$out/nocry-adbd-arm"
"$here/hi/build-adbd.sh" --mips "$s" "$out/nocry-adbd-mipsel"
"$here/hi/build-adbd.sh" --aarch64 "$s" "$out/nocry-adbd-aarch64"
# what `create` looks for in a daemon (machine.rs): adb over a serial line, kept open by its service
for f in arm mipsel aarch64; do
    grep -q -a -e '--tty DEV' "$out/nocry-adbd-$f" || { echo "nocry-adbd-$f: no --tty (nocry-adbd before 0.2.0?)" >&2; exit 1; }
    grep -q -a 'parent may hold the line open' "$out/nocry-adbd-$f" || { echo "nocry-adbd-$f: does not take a line its parent holds (nocry before 9ecca0f?)" >&2; exit 1; }
done
version=$(sed -n 's/^#define ADBD_VERSION *"\(.*\)".*/\1/p' "$s"/src/*.h | head -1)
cp "$s/LICENSE" "$out/nocry-adbd-LICENSE.txt"
musl="its COPYRIGHT file is at https://git.musl-libc.org/cgit/musl/tree/COPYRIGHT"
lib=$(zig env 2>/dev/null | sed -n 's/.*lib_dir[^"]*"\([^"]*\)".*/\1/p' | head -1)
if [ -n "$lib" ] && [ -f "$lib/libc/musl/COPYRIGHT" ]; then
    cp "$lib/libc/musl/COPYRIGHT" "$out/musl-COPYRIGHT.txt"
    musl="musl-COPYRIGHT.txt"
fi
sum() {
    if command -v sha256sum >/dev/null 2>&1; then sha256sum "$@"; else shasum -a 256 "$@"; fi
}
{
    echo "nocry-adbd${version:+ $version}: the nocry project's adb daemon (no password or key), https://github.com/destinal/nocry tools/adbd"
    echo "nocry commit: $full"
    echo "built with zig $(zig version) by scribbler's tools/package-adbd.sh: static, musl; arm (Cortex-A7), mipsel (MIPS32r5, NaN-2008), aarch64 (Cortex-A53)"
    echo "licence: MIT (nocry-adbd-LICENSE.txt); musl libc, linked into each: MIT ($musl)"
    echo "sha256:"
    (cd "$out" && sum nocry-adbd-arm nocry-adbd-mipsel nocry-adbd-aarch64) | sed 's/^/  /'
} > "$out/nocry-adbd.txt"
cat "$out/nocry-adbd.txt"
