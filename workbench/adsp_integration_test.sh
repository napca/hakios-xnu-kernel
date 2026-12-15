#!/bin/bash
# Production ADSP/IPC tests on both transports; no phone access.
set -euo pipefail
ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
WORK=$(mktemp -d /tmp/adsp-integration.XXXXXXXX)
trap 'rm -rf "$WORK"' EXIT
cd "$ROOT"
tools/kernel-view.sh "$WORK/kernel"
tools/gen_headers.py --devices workbench/devices --out "$WORK/boards" hakios
FLAGS=(-std=gnu11 -Wall -Wextra -Wno-unknown-pragmas -Wno-unused-parameter -O1 -pthread
    -Iworkbench -Iworkbench/fakekernel -I"$WORK/kernel/bsd/dev" -I"$WORK/kernel/bsd"
    -I"$WORK/boards" -Iarch/arm64/boot workbench/fakekernel/fakekernel.c)
export ASAN_OPTIONS=detect_leaks=0
for mode in normal sanitized; do
    SAN=()
    if [ "$mode" = sanitized ]; then
        SAN=(-fsanitize=address,undefined -fno-omit-frame-pointer -fno-sanitize-recover=all)
    fi
    for test in adsp_driver_test adsp_xo_driver_test ipc_test rpmh_clock_test rpmh_test; do
        "${CC:-cc}" "${FLAGS[@]}" "${SAN[@]}" "workbench/$test.c" -o "$WORK/$test"
        scenarios=$("$WORK/$test")
        test -n "$scenarios"
        count=0
        for scenario in $scenarios; do
            if [[ "$scenario" == *firmware_poco && -z "${ADSP_FIRMWARE_DIR:-}" ]]; then
                echo "$scenario: skipped (set ADSP_FIRMWARE_DIR to retained POCO fw/)"
                continue
            fi
            timeout 120 "$WORK/$test" "$scenario"
            count=$((count + 1))
        done
        echo "$test: $count scenarios passed ($mode)"
        if [ "$test" = adsp_driver_test ]; then
            for fault in gating open lookup absent select_send select_refuse active_timeout active_refuse malformed gone inactive_timeout mapping identity; do
                for transport in slim_client apcs_slim_client; do
                    SLIM_FAULT=$fault timeout 120 "$WORK/$test" "$transport"
                done
            done
            echo "SLIMbus: 26 additional lifecycle/failure scenarios passed ($mode)"
        fi
    done
done
