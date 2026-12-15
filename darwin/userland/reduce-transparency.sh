#!/bin/bash
# Build only the opt-in Reduce Transparency bridge, without replacing baseline objects.
set -eu
HERE=$(cd "$(dirname "$0")" && pwd)
: "${OBJ:?Set OBJ to a fresh staging directory (never ios27/obj)}"
source "$HERE/env.sh"
mkdir -p "$OBJ"
[ ! -e "$OBJ/libhakios-reduce-transparency.dylib" ] || { echo 'Output exists; use fresh staging' >&2; exit 1; }
PROBE_FLAGS=()
[ "${RT_MATERIAL_PROBE:-0}" != 1 ] || PROBE_FLAGS=(-DHAKIOS_RT_MATERIAL_PROBE=1)
$DYN -Wall -Wextra -Werror -fobjc-arc -fblocks -dynamiclib \
    "${PROBE_FLAGS[@]}" \
    -install_name /hakios/lib/libhakios-reduce-transparency.dylib \
    -framework Foundation -framework IOKit -o "$OBJ/libhakios-reduce-transparency.dylib" \
    "$HERE/inject_reduce_transparency.m"
pac_strip "$OBJ/libhakios-reduce-transparency.dylib"
"$LDID" -Cadhoc -S "$OBJ/libhakios-reduce-transparency.dylib"
