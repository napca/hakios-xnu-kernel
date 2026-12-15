#!/bin/bash
# Focused production battery/start-list tests, with private generated headers.
set -euo pipefail
ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
WORK=$(mktemp -d /tmp/battery-integration.XXXXXXXX)
trap 'rm -rf "$WORK"' EXIT
cd "$ROOT"
tools/kernel-view.sh "$WORK/kernel"
tools/gen_headers.py --devices workbench/devices --out "$WORK/boards" hakios
mkdir -p "$WORK/identity"
python3 arch/arm64/boot/mkidentity.py --placeholder > "$WORK/identity/identity.h"
FLAGS=(-std=gnu11 -Wall -Wextra -Wno-unknown-pragmas -Wno-unused-parameter -O1 -pthread
    -fsanitize=address,undefined -fno-omit-frame-pointer -fno-sanitize-recover=undefined
    -Iworkbench -Iworkbench/fakekernel -I"$WORK/kernel/bsd/dev" -I"$WORK/kernel/bsd"
    -I"$WORK/boards" -I"$WORK/identity" -Iarch/arm64/boot workbench/fakekernel/fakekernel.c)
export ASAN_OPTIONS=detect_leaks=0
failed=0
for test in battery_driver_test drivers_list_test drivers_kconfig_test; do
    "${CC:-cc}" "${FLAGS[@]}" "workbench/$test.c" -o "$WORK/$test"
    scenarios=$("$WORK/$test")
    test -n "$scenarios"
    count=0
    for scenario in $scenarios; do
        timeout 120 "$WORK/$test" "$scenario" || failed=1
        count=$((count + 1))
    done
    echo "$test: $count scenarios executed (ASan/UBSan)"
done
exit "$failed"
