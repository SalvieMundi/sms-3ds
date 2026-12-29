#!/bin/bash
# Builds the modelprep PC tool into build/modelprep/modelprep. Run from the repository's root (through
# dkp), after scripts/prepare_pcport.sh and scripts/apply_patches.sh: it compiles the decomp's J3D
# material code (build/decomp-patched) for the PC with the PC port's own flags and byte-order layer,
# and the renderer's shared TEV core (platform/3ds/gx/gx3ds_tevxlat.cpp) and vertex decoder.
set -e
D=build/decomp-patched
P=ext/sms-pc-port/src
GX=build/pcport-3ds/platform/gx/src
O=build/modelprep/obj
mkdir -p "$O"
[ -d "$D/libs/JSystem" ] || { echo "modelprep: run scripts/apply_patches.sh first"; exit 1; }
[ -d "$GX" ] || { echo "modelprep: run scripts/prepare_pcport.sh first"; exit 1; }

INC="-I$P/port_include -I$P -I$D/include -I$D/libs/dolphin/include -I$D/libs/JSystem/include -I$D/libs/PowerPC_EABI_Support/include"
DEFS="-DGEKKO -DTARGET_PC -DVERSION_GMSE01 -DBUILD_VERSION=2 -DNDEBUG=1 -DSMS3DS_MODELPREP"
COM="-w -fno-strict-aliasing -fwrapv -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=0 -fno-stack-protector -ffp-contract=off -include $P/port_compat.h"
CXX03="-std=gnu++03 -fno-gnu-keywords -fpermissive -fno-threadsafe-statics"

# J3D's material factory and what its display-list writing needs; the GX display-list (GD) writers.
J3D="J3D/J3DGraphLoader/J3DMaterialFactory J3D/J3DGraphBase/J3DMaterial J3D/J3DGraphBase/J3DTevs J3D/J3DGraphBase/J3DPacket
     J3D/J3DGraphBase/J3DTransform J3D/J3DGraphBase/J3DSys JRenderer JMath"
for f in $J3D; do g++ -c -O1 $INC $DEFS $COM $CXX03 "$D/libs/JSystem/src/$f.cpp" -o "$O/$(basename $f).o" & done
for f in GDBase GDGeometry GDLight GDPixel GDTev GDTransform; do
	gcc -c -O1 $INC $DEFS $COM -std=gnu99 -fcommon "$D/libs/dolphin/src/gd/$f.c" -o "$O/$f.o" &
done
g++ -c -O1 $INC $DEFS $COM $CXX03 ext/sms-pc-port/platform/mtx/mtx.cpp -o "$O/mtx.o" &
gcc -c -O1 $INC $DEFS $COM -std=gnu99 -fcommon ext/sms-pc-port/platform/misc/msl_math.c -o "$O/msl_math.o" &
# The tool's own J3D side: the material driver, the GX calls J3D's other code names (never reached),
# and the allocation J3D expects.
g++ -c -O1 $INC $DEFS $COM $CXX03 tools/modelprep/host/j3d_material.cpp -o "$O/j3d_material.o" &
g++ -c -O1 $INC $DEFS $COM $CXX03 tools/modelprep/host/j3d_stubs.cpp -o "$O/j3d_stubs.o" &
gcc -c -O1 -std=gnu99 tools/modelprep/host/gx_stubs.c -o "$O/gx_stubs.o" &
g++ -c -O2 -std=c++17 tools/modelprep/host/new_align.cpp -o "$O/new_align.o" &
g++ -c -O2 -w -std=c++17 -I ext/sms-pc-port/platform/endian ext/sms-pc-port/platform/endian/endian_j3d.cpp -o "$O/endian_j3d.o" &
wait

g++ -O2 -std=c++17 -I "$GX" -I platform/3ds/gx -I platform/3ds/pica -I platform/3ds/include -I platform/3ds \
	tools/modelprep/main.cpp platform/3ds/modelprep/modelprep.cpp platform/3ds/vertprep/vertprep.cpp \
	"$GX/gx_vertdec.cpp" platform/3ds/pack/disc.cpp platform/3ds/pack/pak.cpp \
	platform/3ds/gx/gx3ds_tevxlat.cpp platform/3ds/gx/gx3ds_tevsym.cpp "$O"/*.o -lm -o build/modelprep/modelprep
echo "modelprep: built build/modelprep/modelprep"
