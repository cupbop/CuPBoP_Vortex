#!/usr/bin/env bash
# Each replay starts from CUDA source in a fresh directory.
set -euo pipefail
ver=${1:?Toolkit} sm=${2:?SM}
case "$sm" in sm_80|sm_90|sm_90a|sm_100|sm_100a|sm_120|sm_120a) ;; *) exit 2;; esac
source "$(dirname "$(realpath "$0")")/setup_env.sh" "$ver" base
parent="$ARTIFACT_ROOT/results/$ver/$sm"
mkdir -p "$parent"
cell=$(mktemp -d "$parent/run-XXXXXXXX")
echo "$cell"
cd "$cell"
exec > >(tee cell.log) 2>&1
trap 'echo "FAILED line $LINENO ($BASH_COMMAND)"' ERR
set -x
for tool in "$NVCC" "$PTXAS" "$CUOBJDUMP" "$NVDISASM"; do realpath "$tool"; "$tool" --version; done
"$NVCC" --list-gpu-code
"$NVCC" -arch="$sm" -cubin "$CuPBoP_PATH/examples/lift_saxpy/saxpy.cu" -o saxpy.cubin
"$CUOBJDUMP" -sass saxpy.cubin > saxpy.sass
grep -F 'saxpy_kernel' saxpy.sass >/dev/null
"$CULIFTER_ENV/bin/python" "$CULIFTER_HOME/main.py" -i saxpy.sass saxpy.cubin -o saxpy --lifter nvvm --const-mem-linkage internal >lift.log 2>&1
grep -E '^define .*saxpy_kernel' saxpy.ll
if grep -iE 'unsupported instruction|unresolved placeholder|placeholder' lift.log saxpy.ll; then exit 1; fi
if grep '^declare ' saxpy.ll | grep -Ev '@"?llvm\.(nvvm\.read\.ptx\.sreg\.(n?tid|ctaid)\.x|fma\.f32)"?\('; then
  echo "Unexpected external function in lifted SAXPY" >&2
  exit 1
fi
"$LLVM_PREFIX/bin/llvm-as" saxpy.ll -o verified.bc
"$LLVM_PREFIX/bin/opt" -passes=verify -disable-output verified.bc
xz -c saxpy.ll > saxpy.ll.xz
ln -s "$CuPBoP_PATH/examples/lift_saxpy/saxpy.cu" saxpy.cu
sed 's|include ../lift.mk|include $(CuPBoP_PATH)/examples/lift.mk|' "$CuPBoP_PATH/examples/lift_saxpy/Makefile" > Makefile
make build SCHEDULE=2 LOCALMEM=1 LIFT_MERGE=0 LIFT_IR_FILE="$PWD/saxpy.ll.xz" >build.log 2>&1
grep -F -- "Device bitcode from lifted IR $PWD/saxpy.ll.xz" build.log
grep -F -- "$KERNEL_TRANSLATOR " build.log >/dev/null
grep -F -- "$CUPBOP_BUILD_DIR/compilation/hostTranslator " build.log >/dev/null
cmp lift_in.ll saxpy.ll
readelf -h kernel.elf >elf-header.log
grep -E 'Class:.*ELF64' elf-header.log
grep -E 'Machine:.*RISC-V' elf-header.log
ldd host.out |tee libraries.log
for lib in libvortexRuntime.so libThreadPool.so; do
  actual=$(awk -v lib="$lib" '$1 == lib {print $3}' libraries.log)
  [[ $(realpath -e "$actual") == "$CUPBOP_BUILD_DIR"/runtime/* ]]
done
./host.out -n 4097 |tee simx.log
echo "host exit 0"
grep -Fx "Workload size=4097" simx.log
grep -Fx PASSED! simx.log
