#!/bin/bash
# headless.sh [win.sh's arguments]: the Hi as win.sh starts it, but with no window - for a test
# that should not put anything on the desktop.  The screen is read with QMP's screendump
# (qmp.sock), as the window's would be.
sed 's/-display gtk[^ ]*/-display none/' "$(dirname "$0")/win.sh" | bash -s -- "$@"
