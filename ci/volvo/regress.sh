#!/usr/bin/env bash
set -eo pipefail
v=$1 suite=$2
variant=base
[[ $suite == hopper ]] && variant=wgmma
[[ $suite == column ]] && variant=column
[[ $suite == hopper-high || $suite == sm90 ]] && variant=h100
source "$(dirname "$(realpath "$0")")/setup_env.sh" "$v" "$variant"
set -u
export TMPDIR="$ARTIFACT_ROOT/results/$v/regression"
mkdir -p "$TMPDIR"
cd "$CuPBoP_PATH"
case $suite in
column)
  cd "$CULIFTER_HOME"
  CULIFTER_TEST_SIMX=1 python -m pytest -v -ra test/test_blackwell_cluster_recovery.py;;
sm90)
  dst=$(mktemp -d "$TMPDIR/sm90.XXXXXXXX")
  echo "$dst"
  git clone --quiet --local "$CULIFTER_HOME" "$dst/source"
  cd "$dst/source"
  export PYTHONPATH="$PWD${PYTHONPATH:+:$PYTHONPATH}" CULIFTER_SIMX_RESULTS="$dst/runs"
  workers=()
  if python -c 'import xdist' 2>/dev/null; then workers=(-n "${SM90_JOBS:-4}"); fi
  python "$ARTIFACT_ROOT/culibSelector/portCompass/vortex_config/profile.py" --run h100 "$ARTIFACT_ROOT/build/profiles" \
    python -m pytest "${workers[@]}" -v -ra test/test_sm90_nvvm.py;;
hopper-high)
  export CUPBOP_HOPPER_LIFTED=1 CUPBOP_HOPPER_GSB_ONLY=1 CUPBOP_HOPPER_REQUIRE_HIGH=1 CUPBOP_HOPPER_NVCC="$NVCC"
  python "$ARTIFACT_ROOT/culibSelector/portCompass/vortex_config/profile.py" --run h100 "$ARTIFACT_ROOT/build/profiles" \
    bash ci/hopper_pipeline_test.sh;;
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
