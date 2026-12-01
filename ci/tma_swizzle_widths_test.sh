#!/usr/bin/env bash
# Exercise OOB fill, a nonzero swizzle phase and all 16-byte-atom widths on SimX.
set -euo pipefail
root=$(cd "$(dirname "$0")/.." && pwd -P)
out=${1:-$(mktemp -d)}
mkdir -p "$out/examples"
out=$(realpath "$out")
ln -sfn "$root/examples/common.mk" "$out/examples/common.mk"
ln -sfn "$root/examples/async_common.h" "$out/examples/async_common.h"
for width in 32 64 128; do
    ex="$out/examples/tma-$width"
    mkdir -p "$ex"
    cp "$root/examples/async_tma2d/"{Makefile,async_tma2d.cu} "$ex/"
    (
        cd "$ex"
        make ci SCHEDULE=2 LOCALMEM=1 CuPBoP_PATH="$root" EXTRA_CLANG_FLAGS="-DBX=$((width/4))" \
          CI_RUN_ARGS="-b 1 -t 2 -w 48 -s $width" > "$out/$width.log" 2>&1
        grep -Fxq 'PASSED!' ci_output.txt
    )
    echo "TMA $width bytes passed exact out-of-bounds and data checks"
done
