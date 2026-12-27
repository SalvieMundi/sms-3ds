#!/bin/bash
# The setup app's tools, from source, into build/tools/dist/<os>/: makerom (3DSGuy's Project_CTR),
# bannertool (diasurgical's fork; Steveice10's original is gone), texprep (this repository's
# tools/texprep: the texture pack, the same as the game's first-start pass makes) and mapprep
# (tools/mapprep: the bottom screen's maps, byte for byte as the game's first-start pass).
#   macOS host: dist/macos/, universal (arm64 and x86_64, macOS 11 and later), all four.
#   Linux host: dist/windows/ (all four, cross-compiled with mingw-w64: Debian's g++-mingw-w64-x86-64-posix),
#     dist/linux/ (texprep and mapprep, static, for most distributions: the Linux kit's CIA is made in
#     Python from the template, so it needs no makerom or bannertool), and host/ (this machine's makerom
#     and bannertool, which package.sh uses to make that template; not shipped).
# The release workflow (.github/workflows/release.yml) runs it on both; by hand:
#   scripts/cia/build_tools.sh
set -euo pipefail
cd "$(dirname "$0")/../.."
T=build/tools
mkdir -p "$T"
[ -d "$T/Project_CTR" ] || git clone -q https://github.com/3DSGuy/Project_CTR.git "$T/Project_CTR"
[ -d "$T/bannertool" ] || git clone -q --depth 1 https://github.com/diasurgical/bannertool.git "$T/bannertool"
git -C "$T/Project_CTR" checkout -q d52c2b0
B="$T/bannertool"
O=$(mktemp -d)
trap 'rm -rf "$O"' EXIT
J=$( (nproc || sysctl -n hw.ncpu) 2>/dev/null || echo 4)

# makerom: its makefile builds in place, so one copy per target. user_settings.c includes makerom's
# version.h, whose VER_MINOR (19, makerom's own version) hides the title version's index (1): -minor
# wrote past titleVersion[] and the minor number was lost (0.1.1 became 0.0.1).
makerom_copy() {
	rm -rf "$T/makerom-$1"
	cp -R "$T/Project_CTR/makerom" "$T/makerom-$1"
	sed -i.orig 's/titleVersion\[VER_MINOR\]/titleVersion[1]/g' "$T/makerom-$1/src/user_settings.c"
	(cd "$T/makerom-$1" && make clean >/dev/null 2>&1 && make clean_deps >/dev/null 2>&1) || true
}
BT_DEFS="-DVERSION_MAJOR=1 -DVERSION_MINOR=2 -DVERSION_MICRO=0"
BT_SRCS="$B/source/*.cpp $B/source/3ds/*.cpp $B/source/pc/wav.cpp"
TP="tools/texprep/main.cpp platform/3ds/texprep/texprep.cpp platform/3ds/texprep/texconv.cpp platform/3ds/gx/gx3ds_texdecode.cpp platform/3ds/pack/disc.cpp platform/3ds/pack/pak.cpp"
MP="tools/mapprep/main.cpp platform/3ds/mapprep/mapprep.cpp platform/3ds/gx/gx3ds_texdecode.cpp platform/3ds/pack/disc.cpp"
GXI="-I ext/sms-pc-port/platform/gx/src"
# mapprep's table of map objects, made from the decompilation as the game's build makes it.
c++ -O1 -std=c++17 -o "$O/objtable_gen" tools/mapprep/objtable_gen.cpp
"$O/objtable_gen" decomp/src/MoveBG/MapObjInit.cpp "$O/mapobj_table.inc"

if [ "$(uname -s)" = Darwin ]; then
	D="$T/dist/macos"
	mkdir -p "$D"
	for a in x86_64 arm64; do
		makerom_copy "$a"
		(cd "$T/makerom-$a" && MACOSX_DEPLOYMENT_TARGET=11.0 make PROJECT_PLATFORM_ARCH=$a deps &&
			MACOSX_DEPLOYMENT_TARGET=11.0 make PROJECT_PLATFORM_ARCH=$a -j"$J")
	done
	lipo -create "$T/makerom-arm64/bin/makerom" "$T/makerom-x86_64/bin/makerom" -output "$D/makerom"
	for a in arm64 x86_64; do
		F="-arch $a -mmacosx-version-min=11.0 -O2"
		cc $F -w -c "$B/source/pc/stb_image.c" -o "$O/stb_image_$a.o"
		cc $F -w -c "$B/source/pc/stb_vorbis.c" -o "$O/stb_vorbis_$a.o"
		c++ $F -w -std=gnu++11 -I"$B/source" $BT_DEFS $BT_SRCS "$O/stb_image_$a.o" "$O/stb_vorbis_$a.o" -o "$O/bannertool_$a"
		cc $F -c platform/3ds/pica/etc1_enc.c -o "$O/etc1_enc_$a.o"
		c++ $F -std=c++17 $GXI $TP "$O/etc1_enc_$a.o" -o "$O/texprep_$a"
		c++ $F -std=c++17 -pthread -I "$O" $GXI $MP "$O/etc1_enc_$a.o" -o "$O/mapprep_$a"
	done
	for t in bannertool texprep mapprep; do
		lipo -create "$O/${t}_arm64" "$O/${t}_x86_64" -output "$D/$t"
	done
	strip "$D/makerom" "$D/bannertool" "$D/texprep" "$D/mapprep"
	# strip leaves the arm64 slice unsigned, and macOS will not run an unsigned arm64 binary.
	codesign -s - -f "$D/makerom" "$D/bannertool" "$D/texprep" "$D/mapprep"
else
	W="$T/dist/windows" L="$T/dist/linux" H="$T/host"
	mkdir -p "$W" "$L" "$H"
	# Windows (mingw-w64): makerom's makefile calls plain ar, so mingw's is put first on the PATH.
	MINGW_AR=$(mktemp -d)
	ln -sf "$(command -v x86_64-w64-mingw32-ar)" "$MINGW_AR/ar"
	makerom_copy win
	(cd "$T/makerom-win" && PATH="$MINGW_AR:$PATH" make PROJECT_PLATFORM=WIN32 deps &&
		PATH="$MINGW_AR:$PATH" make PROJECT_PLATFORM=WIN32 -j"$J")
	rm -rf "$MINGW_AR"
	cp "$T/makerom-win/bin/makerom.exe" "$W/"
	x86_64-w64-mingw32-strip "$W/makerom.exe"
	x86_64-w64-mingw32-gcc -O2 -w -c "$B/source/pc/stb_image.c" -o "$O/stb_image_win.o"
	x86_64-w64-mingw32-gcc -O2 -w -c "$B/source/pc/stb_vorbis.c" -o "$O/stb_vorbis_win.o"
	x86_64-w64-mingw32-g++ -O2 -std=gnu++11 -w -I"$B/source" $BT_DEFS $BT_SRCS "$O/stb_image_win.o" \
		"$O/stb_vorbis_win.o" -static -s -o "$W/bannertool.exe"
	x86_64-w64-mingw32-gcc -O2 -c platform/3ds/pica/etc1_enc.c -o "$O/etc1_enc_win.o"
	x86_64-w64-mingw32-g++ -O2 -std=c++17 $GXI $TP "$O/etc1_enc_win.o" -static -s -o "$W/texprep.exe"
	x86_64-w64-mingw32-g++ -O2 -std=c++17 -pthread -I "$O" $GXI $MP "$O/etc1_enc_win.o" -static -s -o "$W/mapprep.exe"
	# Linux players' tools, static.
	gcc -O2 -c platform/3ds/pica/etc1_enc.c -o "$O/etc1_enc.o"
	g++ -O2 -std=c++17 $GXI $TP "$O/etc1_enc.o" -pthread -static -s -o "$L/texprep"
	g++ -O2 -std=c++17 -I "$O" $GXI $MP "$O/etc1_enc.o" -pthread -static -s -o "$L/mapprep"
	# This machine's makerom and bannertool, for package.sh's template CIA.
	makerom_copy host
	(cd "$T/makerom-host" && make deps && make -j"$J")
	cp "$T/makerom-host/bin/makerom" "$H/"
	gcc -O2 -w -c "$B/source/pc/stb_image.c" -o "$O/stb_image.o"
	gcc -O2 -w -c "$B/source/pc/stb_vorbis.c" -o "$O/stb_vorbis.o"
	g++ -O2 -std=gnu++11 -w -I"$B/source" $BT_DEFS $BT_SRCS "$O/stb_image.o" "$O/stb_vorbis.o" -o "$H/bannertool"
fi

mkdir -p "$T/dist/LICENSES"
cp "$T/Project_CTR/makerom/LICENSE" "$T/dist/LICENSES/makerom.txt"
cp "$B/LICENSE.txt" "$T/dist/LICENSES/bannertool.txt"
ls -la "$T/dist"/* "$T/host" 2>/dev/null || true
