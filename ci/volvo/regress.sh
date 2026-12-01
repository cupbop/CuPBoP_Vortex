#!/usr/bin/env bash
set -eo pipefail
v=$1 suite=$2
variant=base
[[ $suite == hopper ]] && variant=wgmma
source "$(dirname "$(realpath "$0")")/setup_env.sh" "$v" "$variant"
set -u
export TMPDIR="$ARTIFACT_ROOT/results/$v/regression"
mkdir -p "$TMPDIR"
cd "$CuPBoP_PATH"
case $suite in
vecadd)
  other=12.9
  [[ $v == 12.9 ]] && other=13.2
  bash ci/cuda_toolkit_test.sh "$TOOLDIR/cuda-$other";;
groups) bash ci/cp_async_groups_test.sh;;
hopper) CUPBOP_HOPPER_LIFTED=1 CUPBOP_HOPPER_NVCC="$NVCC" CUPBOP_SPARSE_NVCC="$NVCC" bash ci/hopper_pipeline_test.sh;;
cluster) bash ci/cluster_cancel_lift_test.sh;;
fresh-copy)
  cell=$(mktemp -d "$TMPDIR/fresh-copy.XXXXXXXX")
  echo "$cell"
  cd "$cell"
  cp "$CuPBoP_PATH/examples/lift_cp_async_group/main.cu" .
  sed 's|include ../lift.mk|include $(CuPBoP_PATH)/examples/lift.mk|' "$CuPBoP_PATH/examples/lift_cp_async_group/Makefile" >Makefile
  set -x
  "$NVCC" -arch=sm_80 -cubin main.cu -o sm80.cubin
  "$CUOBJDUMP" -sass sm80.cubin > sm80.sass
  "$CULIFTER_ENV/bin/python" "$CULIFTER_HOME/main.py" -i sm80.sass sm80.cubin -o raw --lifter nvvm --const-mem-linkage internal
  "$LLVM_PREFIX/bin/opt" -passes=verify -disable-output raw.ll
  xz -kc raw.ll > raw.ll.xz
  make build SCHEDULE=2 LOCALMEM=1 LIFT_IR_FILE="$PWD/raw.ll.xz" >build.log 2>&1
  CUPBOP_PERF_KERNEL_FILE="$PWD/perf.jsonl" ./host.out |tee run.log
  grep -Fx 'PASSED SM80 copy: 128 copied words, 32 arithmetic results' run.log
  python3 -c 'import json; n=json.load(open("perf.jsonl"))["val"]["dxa.transfers"]; print("dxa.transfers =",n); assert n == 1';;
*) exit 2;;
esac
