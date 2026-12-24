#!/bin/bash
# macOS: double-click to put the game on your 3DS's SD card (a card reader or FTP), from your disc image.
cd "$(dirname "$0")/app"
if ! command -v python3 >/dev/null 2>&1; then
	echo "Python 3 is needed: https://www.python.org/downloads/"
	read -r -p "Press Return to close this window."
else
	python3 -I sms3ds_setup.py "$@"
fi
