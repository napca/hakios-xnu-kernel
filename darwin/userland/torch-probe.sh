#!/bin/bash
# Build the flashlight helper separately; --probe never requests LED output.
set -eu
HERE=$(cd "$(dirname "$0")" && pwd)
: "${OBJ:?Set OBJ to a fresh staging directory (never ios27/obj)}"
source "$HERE/env.sh"
mkdir -p "$OBJ"
[ ! -e "$OBJ/torch_test" ] || { echo 'Output exists; use fresh staging' >&2; exit 1; }
$DYN -Wall -Wextra -Werror -framework CoreFoundation -framework IOKit -lobjc \
    -o "$OBJ/torch_test" "$HERE/torch_test.c"
pac_strip "$OBJ/torch_test"
"$LDID" -Cadhoc -S "$OBJ/torch_test"
