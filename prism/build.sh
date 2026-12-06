#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-only
# Build A314RTG.driver, the PrismRTG board driver for the A314's Pi.
#
#     sh prism/build.sh [path-to-PrismRTG-checkout]      (inside WSL)
#
# Built like PrismRTG's tools/mkdriver.sh does it, against that checkout's
# headers and module glue (default: ../PrismRTG next to this repository),
# except that the $VER string carries A314RTG's version, not PrismRTG's:
# the glue is copied to prism/out/ with that one line changed - nothing in
# the PrismRTG checkout is touched. Output: prism/out/A314RTG.driver.
set -e
VERSION="0.4 alpha"
VERDATE="06.12.2026"
HERE=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
PRISM=${1:-$HERE/../../PrismRTG}
[ -f "$PRISM/src/driver_module.c" ] || {
    echo "PrismRTG checkout not found at $PRISM - pass its path" >&2; exit 1; }
export PATH=/opt/amiga/bin:$PATH
OUT="$HERE/out"
mkdir -p "$OUT"
sed "s|PRISM_RELEASE \" (\" PRISM_RELDATE \")\"|\"$VERSION ($VERDATE)\"|" \
    "$PRISM/src/driver_module.c" > "$OUT/driver_module.c"
grep -q "$VERSION ($VERDATE)" "$OUT/driver_module.c" || {
    echo "could not set the version in driver_module.c - has its \$VER line changed?" >&2; exit 1; }
m68k-amigaos-gcc -O2 -fno-tree-loop-distribute-patterns -m68020-60 -noixemul -Wall -Wextra \
    -Wno-pointer-sign -fomit-frame-pointer -I"$PRISM/src" -I"$PRISM/src/p96sdk" \
    -ffunction-sections -fdata-sections -Wl,--gc-sections -s \
    -DPRISM_DRIVER_MODULE -DDRIVER_NAME="\"A314RTG\"" \
    -o "$OUT/A314RTG.driver" "$OUT/driver_module.c" "$HERE/drv_a314rtg.c" "$PRISM/src/boardops.c"
ls -l "$OUT/A314RTG.driver"
strings "$OUT/A314RTG.driver" | grep '\$VER'
