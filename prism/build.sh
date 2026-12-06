#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-only
# Build A314RTG.driver, the PrismRTG board driver for the A314's Pi.
#
#     sh prism/build.sh [path-to-PrismRTG-checkout]      (inside WSL)
#
# The driver is built by PrismRTG's own tools/mkdriver.sh against that
# checkout's headers and module glue (default: ../PrismRTG next to this
# repository). Output: prism/out/A314RTG.driver -> LIBS:Prism/ on the Amiga.
set -e
HERE=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
PRISM=${1:-$HERE/../../PrismRTG}
[ -f "$PRISM/tools/mkdriver.sh" ] || {
    echo "PrismRTG checkout not found at $PRISM - pass its path" >&2; exit 1; }
cd "$PRISM"
OUT="$HERE/out" DRIVER_CFLAGS="-Wextra ${DRIVER_CFLAGS:-}" \
    sh tools/mkdriver.sh A314RTG "$HERE/drv_a314rtg.c"
ls -l "$HERE/out/A314RTG.driver"
