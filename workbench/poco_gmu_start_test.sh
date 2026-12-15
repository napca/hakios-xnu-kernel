#!/usr/bin/env bash
set -eu
cd "$(dirname "$0")/.."
work=$(mktemp -d /tmp/poco-gmu.XXXXXXXX)
trap 'rm -rf "$work"' EXIT
tools/kernel-view.sh "$work/kernel"
tools/gen_headers.py --devices workbench/devices --out "$work/boards" hakios
for mode in normal strict; do
    opts=()
    if [[ $mode == strict ]]; then opts=(-fsanitize=address,undefined -fno-sanitize-recover=all); fi
    "${CC:-clang}" -std=gnu11 -O1 -pthread "${opts[@]}" -Iworkbench -Iworkbench/fakekernel \
        -I"$work/kernel/bsd/dev" -I"$work/kernel/bsd" -I"$work/boards" -Iarch/arm64/boot \
        workbench/fakekernel/fakekernel.c workbench/poco_gmu_start_test.c -o "$work/test"
    for reject in 0 1 3 4 5 6 7; do "$work/test" "$reject"; done
    echo "GX startup: 7 passed ($mode)"
done
