#!/usr/bin/env bash
# CULIFTER_NVVM_RUNNER entry point: a verified lifted module and its golden host.
set -euo pipefail
ir=$(realpath -e "$1") host=$(realpath -e "$2")
here=$(dirname "$(realpath "$0")")
parent=${CULIFTER_SIMX_RESULTS:-${TMPDIR:-/tmp}}
mkdir -p "$parent"
dir=$(mktemp -d "$parent/$(basename "${ir%.ll}").XXXXXXXX")
echo "$dir"
cd "$dir"
exec > >(tee replay.log) 2>&1
set -x
"$LLVM_PREFIX/bin/llvm-as" "$ir" -o lifted.bc
"$LLVM_PREFIX/bin/opt" -passes=verify -disable-output lifted.bc
"$CULIFTER_ENV/bin/python" - "$ir" >fixture-args.txt <<'PY'
from llvmlite import binding
import sys
with open(sys.argv[1]) as f:
    mod = binding.parse_assembly(f.read())
layout = binding.create_target_data(mod.data_layout or "e-p:64:64-i64:64")
for fn in mod.functions:
    if fn.name.startswith("sass_unsupported_"):
        sys.exit(f"unsupported SASS operation in lifted module: {fn.name}")
    if not fn.is_declaration:
        sizes = [layout.get_abi_size(arg.type) for arg in fn.arguments]
        print(fn.name, len(sizes), *sizes)
PY
cat >Makefile <<'MK'
KERNEL_CU = fixture.cu
DEVICE_BC = lifted.bc
DEVICE_BC_SRC = unused.bc
include $(CuPBoP_PATH)/examples/common.mk
MK
make SCHEDULE=2 LOCALMEM=1 kernel.vxbin lookup_global_symbols.txt >build.log 2>&1 || { tail -20 build.log; exit 1; }
g++ -std=c++17 -O1 -x c++ -I"$here" -I"$CUDA_PATH/include" -I"$CUDA_PATH/include/cccl" -I"$CULIFTER_HOME/test/common" \
    "$host" -L"$CUPBOP_BUILD_DIR/runtime" -lvortexRuntime -L"$VORTEX_PATH/sw/runtime" -lvortex -L"$CUPBOP_BUILD_DIR/runtime/threadPool" -lThreadPool -pthread -o host.out
readelf -h kernel.elf >elf-header.log
grep -q 'Class:.*ELF64' elf-header.log
grep -q 'Machine:.*RISC-V' elf-header.log
ldd host.out >libraries.log
for lib in libvortexRuntime.so libThreadPool.so; do
    resolved=$(awk -v lib="$lib" '$1 == lib {print $3}' libraries.log)
    [[ $(realpath -e "$resolved") == "$CUPBOP_BUILD_DIR"/runtime/* ]]
done
CUPBOP_PERF_KERNEL_FILE="$dir/perf.jsonl" ./host.out kernel.vxbin | tee result.log
grep -E '^TEST PASSED($| \(.*\)$)' result.log
test -s perf.jsonl
