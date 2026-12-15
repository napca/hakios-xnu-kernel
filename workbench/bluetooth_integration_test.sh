#!/bin/bash
# Focused production Bluetooth transport/protocol tests, no phone access.
set -euo pipefail
ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
WORK=$(mktemp -d /tmp/bluetooth-integration.XXXXXXXX)
trap 'rm -rf "$WORK"' EXIT
cd "$ROOT"
tools/kernel-view.sh "$WORK/kernel"
tools/gen_headers.py --devices workbench/devices --out "$WORK/boards" hakios
mkdir -p "$WORK/identity"
python3 arch/arm64/boot/mkidentity.py --placeholder > "$WORK/identity/identity.h"
FLAGS=(-std=gnu11 -Wall -Wextra -Wno-unknown-pragmas -Wno-unused-parameter -O1 -pthread
    -Iworkbench -Iworkbench/fakekernel -I"$WORK/kernel/bsd/dev" -I"$WORK/kernel/bsd"
    -I"$WORK/boards" -I"$WORK/identity" -Iarch/arm64/boot workbench/fakekernel/fakekernel.c)
export ASAN_OPTIONS=detect_leaks=0
failed=0
for mode in normal sanitized; do
    SAN=()
    if [ "$mode" = sanitized ]; then
        SAN=(-fsanitize=address,undefined -fno-omit-frame-pointer -fno-sanitize-recover=all)
    fi
    for test in bt_uart_test bt_qca_test bt_hci_test bt_queue_test bt_host_test; do
        "${CC:-cc}" "${FLAGS[@]}" "${SAN[@]}" "workbench/$test.c" -o "$WORK/$test"
        scenarios=$("$WORK/$test")
        test -n "$scenarios"
        count=0
        for scenario in $scenarios; do
            timeout 120 "$WORK/$test" "$scenario" || failed=1
            count=$((count + 1))
        done
        echo "$test: $count scenarios executed ($mode)"
    done
done
exit "$failed"
