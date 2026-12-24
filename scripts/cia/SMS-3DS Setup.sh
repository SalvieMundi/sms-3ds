#!/bin/bash
# Linux: run (or double-click and choose Run) to put the game on your 3DS's SD card (a card reader or FTP),
# from your disc image.
cd "$(dirname "$0")/app"
if ! python3 -c 'import tkinter' >/dev/null 2>&1; then
	echo "Python 3 with tkinter is needed (Debian/Ubuntu: sudo apt install python3-tk)."
	read -r -p "Press Return to close this window."
else
	python3 -I sms3ds_setup.py "$@"
fi
