#!/usr/bin/env bash
# Replay all three integer modes of the existing CUDA example from a fresh SM90a cubin.
set -euo pipefail
: "${CUDA_PATH:?}" "${CULIFTER_HOME:?}" "${CULIFTER_ENV:?}" "${LLVM_PREFIX:?}" "${CuPBoP_PATH:?}" "${VORTEX_PATH:?}"
source_dir=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
work=$(mktemp -d "${TMPDIR:-/tmp}/cupbop-native-igmma.XXXXXXXX")
echo "Hopper integer WGMMA artifacts at $work"
cd "$work"
cp "$source_dir/examples/tcu_dt_wgmma_int8/tcu_dt_wgmma_int8.cu" control.cu
"$CUDA_PATH/bin/nvcc" --allow-unsupported-compiler -O3 -arch=sm_90a -cubin control.cu -o original.cubin
"$CUDA_PATH/bin/cuobjdump" -sass original.cubin > original.sass
for mode in 'S8[.]S8' 'U8[.]U8' 'S8[.]S8[.]SAT'; do
    grep -Eq "IGMMA[.]64x64x32[.]${mode}[[:space:]]" original.sass
done
"$CULIFTER_ENV/bin/python" "$CULIFTER_HOME/main.py" -i original.sass original.cubin -o raw --lifter nvvm > lift.log 2>&1
if grep -Eiq 'sass_unsupported|unresolved[_ ]placeholder|unsupported instruction' raw.ll lift.log; then
    cat lift.log >&2
    exit 1
fi
"$LLVM_PREFIX/bin/llvm-as" raw.ll -o raw.bc
"$LLVM_PREFIX/bin/opt" -passes=verify -disable-output raw.bc
xz -k raw.ll
printf 'KERNEL_CU = control.cu\ninclude %s/examples/lift.mk\n' "$CuPBoP_PATH" > Makefile
make build SCHEDULE=2 LOCALMEM=1 LIFT_IR_FILE="$work/raw.ll.xz" \
    VX3_CELL="$VORTEX_PATH/tests/regression/$(basename "$work")" > build.log 2>&1
make ci-run SCHEDULE=2 LOCALMEM=1 CI_RUN_ARGS='-n 64' > run.log 2>&1
for mode in 0 1 2; do
    grep -F "mode $mode: ok (0 errors" run.log
done
grep -Fx 'PASSED!: 12288/12288' run.log
