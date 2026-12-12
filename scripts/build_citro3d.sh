#!/usr/bin/env bash
# Build citro3d from the pinned submodule (ext/citro3d, v1.7.1, the version devkitPro ships) with
# patches/citro3d/*.patch applied, into build/citro3d/lib/libcitro3d.a; the Makefile links that
# one, not the system's. The submodule itself is never modified. Run it through dkp.
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
SRC="$ROOT/ext/citro3d"
DST="$ROOT/build/citro3d"
[ -f "$SRC/Makefile" ] || { echo "citro3d missing at $SRC (git submodule update --init ext/citro3d)"; exit 1; }
rm -rf "$DST"; mkdir -p "$DST"
( cd "$SRC" && tar cf - Makefile include source ) | ( cd "$DST" && tar xf - )
n=0
for p in "$ROOT"/patches/citro3d/*.patch; do
  [ -f "$p" ] || continue
  ( cd "$DST" && patch -p1 --no-backup-if-mismatch < "$p" >/dev/null ) \
    && { echo "applied $(basename "$p")"; n=$((n+1)); } \
    || { echo "FAILED  $(basename "$p")"; exit 1; }
done
make -C "$DST" lib/libcitro3d.a -j"$(nproc)" >/dev/null
echo "citro3d ready: $DST/lib/libcitro3d.a ($n patches)"
