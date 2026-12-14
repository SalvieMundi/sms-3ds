@echo off
rem Windows: double-click to put the game on your 3DS's SD card (a card reader or FTP), from your disc image.
cd /d "%~dp0"
where pyw >nul 2>nul
if not errorlevel 1 (
    start "" pyw -3 -I sms3ds_setup.py
    exit /b
)
where pythonw >nul 2>nul
if not errorlevel 1 (
    start "" pythonw -I sms3ds_setup.py
    exit /b
)
echo Python 3 is needed: https://www.python.org/downloads/
echo (when installing it, tick "Add python.exe to PATH")
pause
