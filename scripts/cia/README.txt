Super Mario Sunshine for New 3DS - alpha
========================================

An unofficial native port: the game's decompiled code, running on the 3DS. It plays your own
disc image. No game data, art or music comes with it.

What you need
-------------
- A New 3DS, New 3DS XL or New 2DS XL with custom firmware (Luma3DS). The Old 3DS is too slow.
- Your own Super Mario Sunshine disc image: USA (GMSE01), a plain 1.4 GB .iso.
- For sound, the DSP firmware dump SD:/3ds/dspfirm.cdc. If you have never made it, run DSP1 once.

Setting up the SD card
----------------------
The easy way is the setup kit (SMS-3DS-Setup.zip). Open it with "SMS-3DS Setup.bat" on Windows,
"SMS-3DS Setup.command" on macOS or "SMS-3DS Setup.sh" on Linux; it needs Python 3.8 or newer
(https://www.python.org/downloads/; on Linux also python3-tk). The first time, macOS refuses the
.command as from an unidentified developer: right-click it, choose Open, then Open.

It asks for your disc image once, then for your SD card (in a card reader, or the 3DS itself over
Wi-Fi with an FTP app running on it), and puts on it whatever is missing: the disc image, the
texture pack, the bottom screen's maps, the settings and the game, as a 3DSX for the Homebrew
Launcher or a CIA for the HOME Menu (your choice; install the CIA with FBI). The CIA's icon, banner
and banner sound are made from your disc, so please don't share it. Everything else in the kit is
in its app/ folder, which you never need to open.

By hand, with only the .3dsx:
1. Put your disc image at SD:/sms/GMSE01.iso.
2. Copy 3ds/sms3ds/sms3ds.3dsx to SD:/3ds/sms3ds/sms3ds.3dsx and start it from the Homebrew
   Launcher.
3. Optionally copy sms/settings.txt to SD:/sms/settings.txt (the game's own defaults; without it
   the game writes the same file itself).

At its first start the game makes what the setup app would otherwise have made: the texture pack
(SD:/sms/etc1/etc1.pak, about a minute) and the bottom screen's maps (SD:/sms/maps/maps.pak, about
5 minutes). A screen explains each; they are made once, and later starts go straight to the game.

Playing
-------
- The buttons are the GameCube controller's: the Circle Pad is the stick, the C-Stick moves the
  camera, L and R are the triggers, ZL is Z.
- R is a hard press, as the GameCube's R pushed all the way: Mario stops to aim FLUDD. ZR is a
  soft press: FLUDD sprays while Mario moves. SELECT makes R a soft press too, and SELECT again
  switches it back; the bottom screen shows which, and settings.txt's r_press sets the one R
  starts with. With zr_press = opposite, ZR is whichever press R isn't.
- If Mario drifts without you touching the Circle Pad, raise settings.txt's stick_deadzone.
- START + SELECT quits.
- Saves go to SD:/sms/card-a/, and the log of the last run to SD:/sms/log.txt.
- settings.txt is read at start; each setting there has a comment saying what it does.

AI disclosure
-------------
This port was made with heavy AI assistance, and tested rigorously. Nearly all of its code,
scripts, patches and documentation were written by Claude, Anthropic's model, working through
Claude Code. ikevik started the port and led it to v0.1.2-beta; SalvieMundi leads it since. Each
decided what to build and what to trade away, and tested the work throughout, in the Azahar
emulator and on a real New 3DS: play-testing through the whole game on the console, profiling runs,
before-and-after builds of each change, and a checker for the renderer's materials against the
GameCube's own arithmetic. The game's own code is the decompilation and PC port credited below.
Expect mistakes all the same; please report problems at
https://github.com/SalvieMundi/sms-3ds/issues.

Credits
-------
Built from, or with code from:
- doldecomp/sms (https://github.com/doldecomp/sms): the Super Mario Sunshine decompilation.
- chasem-dev/sms-english (https://github.com/chasem-dev/sms-english): its fork that the game code
  is built from.
- chasem-dev/sms-pc-port (https://github.com/chasem-dev/sms-pc-port): the native PC port this one
  is built on.
- chasem-dev/sms-switch (https://github.com/chasem-dev/sms-switch): shim headers and the layout of
  a console port.
- chasem-dev/sms-launcher (https://github.com/chasem-dev/sms-launcher): the bring-your-own-disc
  model.
- devkitPro's devkitARM, libctru and citro3d (https://devkitpro.org).
- The CIA builder: makerom (3DSGuy's Project_CTR, https://github.com/3DSGuy/Project_CTR) and
  bannertool (Steveice10's, in diasurgical's fork: https://github.com/diasurgical/bannertool).

Learned from:
- 2gifts/melee-3ds (https://github.com/2gifts/melee-3ds): the CIA builder that makes the HOME
  Menu art from the player's own disc.
- MiniBandit/MKW-3DS (https://github.com/MiniBandit/MKW-3DS): renderer ideas for citro3d.
- Dolphin (https://github.com/dolphin-emu/dolphin): how the GameCube's GPU behaves.
- Azahar (https://github.com/azahar-emu/azahar): the emulator every change is tested in first.

This port's own code is under the MIT licence (LICENSES/sms3ds.txt); the code it includes from
other projects keeps theirs, also in LICENSES.
