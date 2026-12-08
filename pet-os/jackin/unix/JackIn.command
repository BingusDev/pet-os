#!/bin/bash
# SPDX-License-Identifier: MIT
# JACK IN for macOS: open this from the PET-OS drive. Launches the desktop GUI
# when python3 + tkinter is available; pass --cli to use the terminal client.
cd "$(dirname "$0")" || exit 1
if [ "${1:-}" = "--cli" ]; then
    shift
    bash ./jackin-client.sh "$@"
    status=$?
elif [ -f ./jackin-gui.py ] && command -v python3 >/dev/null 2>&1 \
     && python3 -c "import tkinter" >/dev/null 2>&1; then
    python3 ./jackin-gui.py "$@"
    status=$?
else
    bash ./jackin-client.sh "$@"
    status=$?
fi
echo
read -r -p "Press Return to close this window. " _ </dev/tty 2>/dev/null || true
exit "$status"
