#!/bin/bash
# Focused upstream/Fajita-overlap primitives, production sources on host only.
set -euo pipefail
ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
WORK=$(mktemp -d /tmp/shared-hardware.XXXXXXXX)
trap 'rm -rf "$WORK"' EXIT
cd "$ROOT"
tools/kernel-view.sh "$WORK/kernel"
tools/gen_headers.py --devices workbench/devices --out "$WORK/boards" hakios
FLAGS=(-std=gnu11 -Wall -Wextra -Wno-unknown-pragmas -Wno-unused-parameter -O1 -pthread
    -Iworkbench -Iworkbench/fakekernel -I"$WORK/kernel/bsd/dev" -I"$WORK/kernel/bsd"
    -I"$WORK/boards" -Iarch/arm64/boot workbench/fakekernel/fakekernel.c)
export ASAN_OPTIONS=detect_leaks=0
for mode in normal strict; do
    SAN=()
    if [ "$mode" = strict ]; then
        SAN=(-fsanitize=address,undefined -fno-omit-frame-pointer -fno-sanitize-recover=all)
    fi
    for test in geni_se_test geni_i2c_test geni_uart_test qcom_cc_test qcom_pll_test qcom_vreg_test qcom_icc_test audio_device_test adreno_driver_test; do
        "${CC:-cc}" "${FLAGS[@]}" "${SAN[@]}" "workbench/$test.c" -o "$WORK/$test"
        scenarios=$("$WORK/$test")
        test -n "$scenarios"
        count=0
        for scenario in $scenarios; do
            timeout 120 "$WORK/$test" "$scenario"
            count=$((count + 1))
        done
        echo "$test: $count scenarios passed ($mode)"
    done
done
