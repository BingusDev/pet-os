#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# JACK IN for Linux: run from the PET-OS drive, e.g. bash /media/$USER/PET-OS/JackIn.sh
# Launches the desktop GUI when python3 + tkinter and a display are available;
# pass --cli to force the terminal client.
cd "$(dirname "$0")" || exit 1
if [ "${1:-}" = "--cli" ]; then
    shift
    exec bash ./jackin-client.sh "$@"
fi
if [ -f ./jackin-gui.py ] && { [ -n "${DISPLAY:-}" ] || [ -n "${WAYLAND_DISPLAY:-}" ]; } \
   && command -v python3 >/dev/null 2>&1 \
   && python3 -c "import tkinter" >/dev/null 2>&1; then
    exec python3 ./jackin-gui.py "$@"
fi
exec bash ./jackin-client.sh "$@"
