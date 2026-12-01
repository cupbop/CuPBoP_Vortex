#!/usr/bin/env bash
# Verify Hopper FP64 MMA input/output fragment mappings on a configured SimX.
set -euo pipefail
: "${CuPBoP_PATH:?}" "${CUPBOP_BUILD_DIR:?}" "${LLVM_PREFIX:?}"
work=$(mktemp -d "${TMPDIR:-/tmp}/cupbop-hopper-f64.XXXXXXXX")
echo "Hopper FP64 MMA artifacts: $work"
for variant in nvvm-4 nvvm-8 nvvm-16 sm90a-4 sm90a-8 sm90a-16; do
    k=${variant#*-}
    dir="$work/$variant"
    mkdir "$dir"
    (
        cd "$dir"
        cp "$CuPBoP_PATH/ci/hopper_f64_mma.cu" f64mma.cu
        printf 'KERNEL_CU = f64mma.cu\ninclude %s/examples/lift.mk\n' "$CuPBoP_PATH" > Makefile
        if [[ $variant == sm90a-* ]]; then
            : "${CUDA_PATH:?}" "${CULIFTER_HOME:?}" "${CULIFTER_ENV:?}"
            "$CUDA_PATH/bin/nvcc" --allow-unsupported-compiler -O3 -arch=sm_90a "-DHOPPER_MMA_K=$k" -cubin f64mma.cu -o original.cubin
            "$CUDA_PATH/bin/cuobjdump" -sass original.cubin > original.sass
            grep -E "DMMA[.](168${k}|16x8x${k})[[:space:]]" original.sass >/dev/null
            "$CULIFTER_ENV/bin/python" "$CULIFTER_HOME/main.py" -i original.sass original.cubin -o raw --lifter nvvm > lift.log 2>&1
            if grep -Ei 'unsupported instruction|unresolved placeholder' lift.log; then exit 1; fi
            grep -E "call .*@\"?llvm[.]nvvm[.]mma[.]m16n8k${k}[.]row[.]col[.]f64" raw.ll >/dev/null
        else
            python3 "$CuPBoP_PATH/ci/hopper_f64_mma_ir.py" "$k" > raw.ll
        fi
        "$LLVM_PREFIX/bin/llvm-as" raw.ll -o raw.bc
        "$LLVM_PREFIX/bin/opt" -passes=verify -disable-output raw.bc
        xz -k raw.ll
        make build SCHEDULE=2 LOCALMEM=1 LIFT_IR_FILE="$dir/raw.ll.xz" VX3_CELL="$VORTEX_PATH/tests/regression/$(basename "$work")-$variant" > build.log 2>&1
        make ci-run SCHEDULE=2 LOCALMEM=1 CI_RUN_ARGS="$k" > run.log 2>&1
        grep -F "PASSED! K=$k D=128/128 guard=32/32" run.log
    )
done
