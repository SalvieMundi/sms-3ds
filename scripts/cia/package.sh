#!/bin/bash
# A release's downloads, in build/release/<version>/:
#   sms3ds.3dsx                       the plain 3DS app: copied to the SD card with the player's disc image,
#                                     it makes its texture pack and maps itself at its first start
#   SMS-3DS-Setup-<version>-Windows.zip, -macOS.zip, -Linux.zip
#                                     the setup app for that system. The zip's top folder holds only what
#                                     the player opens (its launcher, README.txt, LICENSES); the rest is in
#                                     app/: the setup app and its helpers (build_cia.py and the rest), the
#                                     stripped ELF, the .3dsx, the template CIA (the game with placeholder
#                                     art: the player's own is put in by Python, so Windows' Smart App
#                                     Control has nothing to block) and that system's tools.
#   scripts/cia/package.sh 0.2.0-alpha
# Needs the game, platform and GX libraries built (scripts/build_*_lib.sh) and the tools in
# build/tools/dist/<os> (scripts/cia/build_tools.sh: macOS's on a Mac, the rest on Linux), plus this
# machine's makerom and bannertool for the template (build/tools/host on Linux, dist/macos on a Mac).
# A system whose tools are missing gets no kit (REQUIRE_ALL=1, as the release workflow sets: an error,
# except for the kits named in OPTIONAL_KITS, such as macOS when GitHub had no Mac free).
# The .3dsx is linked again here with the default icon: the release carries no art (meta/icon.png is
# for local builds only). REUSE_BUILD=1 packages the .3dsx and ELF already here instead.
set -euo pipefail
cd "$(dirname "$0")/../.."
VER=${1:?usage: scripts/cia/package.sh <version, as 0.2.0-alpha>}
D=build/tools/dist

if [ -z "${REUSE_BUILD:-}" ]; then
	rm -f build3ds/main.o sms3ds.smdh
	make MODE=game ICON= -j8
fi

R="build/release/$VER"
rm -rf "$R"
mkdir -p "$R"
cp sms3ds.3dsx "$R/"
# the game's own defaults (kDefaultSettings), made fresh so the kits' never drift from them
python3 -I scripts/cia/default_settings.py scripts/cia/settings.txt

# What every kit shares, once: app/ without tools.
S="$R/shared"
mkdir -p "$S/app" "$S/LICENSES"
cp scripts/cia/README.txt "$S/"
cp scripts/cia/sms3ds_setup.py scripts/cia/build_cia.py scripts/cia/ciaart.py scripts/cia/gcdisc.py \
	scripts/cia/sms3ds.rsf scripts/cia/settings.txt sms3ds.3dsx "$S/app/"
"$DEVKITARM/bin/arm-none-eabi-strip" -o "$S/app/sms3ds.elf" sms3ds.elf
echo "$VER" > "$S/app/version.txt"
# The template CIA, made with this machine's makerom and bannertool (found on the PATH).
case "$(uname -s)" in Darwin) HOST="$PWD/$D/macos" ;; *) HOST="$PWD/build/tools/host" ;; esac
PATH="$HOST:$PATH" python3 -I scripts/cia/build_cia.py --elf sms3ds.elf --3dsx sms3ds.3dsx --tools "$R/no-tools" \
	--version "$VER" --make-template "$S/app/sms3ds-template.cia"
rm -rf "$S/app/template-art"
# The game's binary carries sms-pc-port's and sms-switch's code (the same MIT licence and holder).
cp ext/sms-pc-port/LICENSE "$S/LICENSES/sms-pc-port-and-sms-switch.txt"
cp LICENSE "$S/LICENSES/sms3ds.txt"  # the port's own (MIT)

# One kit per system: its launcher and its tools (makerom and bannertool only where the CIA may need
# them: the template makes the CIA without them everywhere, they are the fallback on Windows and macOS).
kit() {  # kit <Name in the zip's name> <tools folder> <launcher> <tool>...
	local name=$1 os=$2 launcher=$3
	shift 3
	local t
	for t in "$@"; do
		[ -e "$D/$os/$t" ] && continue
		if [ -n "${REQUIRE_ALL:-}" ] && [[ " ${OPTIONAL_KITS:-} " != *" $name "* ]]; then
			echo "$D/$os/$t is missing: run scripts/cia/build_tools.sh" >&2
			exit 1
		fi
		echo "no $name kit: $D/$os/$t is missing (scripts/cia/build_tools.sh)" >&2
		return 0
	done
	local K="$R/$name/SMS-3DS-Setup"
	mkdir -p "$K/app/tools/$os"
	cp -R "$S/." "$K/"
	cp "scripts/cia/$launcher" "$K/"
	for t in "$@"; do cp "$D/$os/$t" "$K/app/tools/$os/"; done
	case " $* " in *" makerom"*) cp "$D/LICENSES/"* "$K/LICENSES/" ;; esac
	# zip -X: no extra Mac attributes; the executables and launchers keep their mode bits.
	(cd "$R/$name" && zip -X -r -q "../SMS-3DS-Setup-$VER-$name.zip" SMS-3DS-Setup -x '*.DS_Store')
	rm -rf "${R:?}/$name"
}
kit Windows windows "SMS-3DS Setup.bat" makerom.exe bannertool.exe texprep.exe mapprep.exe
kit macOS macos "SMS-3DS Setup.command" makerom bannertool texprep mapprep
kit Linux linux "SMS-3DS Setup.sh" texprep mapprep
rm -rf "$S" "$R/no-tools"
ls -la "$R"
