#!/bin/bash
HERE=$(cd "$(dirname "$0")" && pwd)
# tc.sh <x> <y> <name> [seconds]: tap the CR-10 SE's screen (272x480), wait, screenshot to /tmp/scribbler-cr/<name>.png
$HERE/tap.sh /tmp/scribbler-cr $1 $2 $3 ${4:-3}
