#!/usr/bin/env bash
# Exercise the runtime's static high-water table with and without a dynamic suffix.
set -euo pipefail
: "${CuPBoP_PATH:?}" "${VORTEX_PATH:?}"
work=$(mktemp -d "${TMPDIR:-/tmp}/cupbop-dynamic-shared.XXXXXXXX")
echo "Dynamic shared reservation test outputs in $work"
mkdir -p "$work/examples" "$work/vortex/tests/regression"
ln -s "${CUPBOP_BUILD_DIR:-$CuPBoP_PATH/build}" "$work/build"
ln -s "$CuPBoP_PATH/examples/common.mk" "$work/examples/common.mk"
cp "$VORTEX_PATH/tests/regression/common.mk" "$work/vortex/tests/regression/"
export VORTEX_LOCALMEM_FLAG=1 CUPBOP_SMEM_SHRINK_RT=1
for schedule in 1 2; do
  app="$work/examples/test-$schedule"
  mkdir "$app"
  cd "$app"
  cat > Makefile <<'MAKE'
KERNEL_CU = reserve.cu
include ../common.mk
MAKE
  cat > reserve.cu <<'CUDA'
#include <cuda_runtime.h>
#include <cstdio>
extern "C" __global__ void reserve(unsigned *dst) {
  if (threadIdx.x == 0) dst[blockIdx.x] = blockIdx.x + 1;
}
int main() {
  unsigned *device;
  if (cudaMalloc(&device, 16) != cudaSuccess) return 1;
  for (unsigned pass = 0; pass < 2; ++pass) {
    unsigned bytes = pass * 1024;
    unsigned host[4] = {};
    reserve<<<4, 32, bytes>>>(device);
    if (cudaGetLastError() != cudaSuccess ||
        cudaMemcpy(host, device, sizeof(host), cudaMemcpyDeviceToHost) != cudaSuccess) return 2;
    for (unsigned b = 0; b < 4; ++b) if (host[b] != b + 1) return 3;
  }
  return cudaFree(device) != cudaSuccess;
}
CUDA
  make build SCHEDULE="$schedule" LOCALMEM=1 ROOT_DIR="$VORTEX_PATH" \
    VX3_CELL="$work/vortex/tests/regression/reserve-$schedule" > build.log 2>&1 || { tail -35 build.log; exit 1; }
  # Recreate the sidecar emitted for a flattened static CUDA shared array. Both
  # calls share the exact entry; only the second call adds dynamic memory.
  echo 'reserve 1024' > kernel_lmem.log
  echo 'reserve 32 1 1 256' > kernel_lmem_hi.log
  VORTEX_SCHEDULE_FLAG="$schedule" CUPBOP_PERF_KERNEL_FILE="$app/perf.jsonl" ./host.out > run.log 2>&1 || { tail -25 run.log; exit 1; }
  python3 - "$schedule" <<'PY'
import json
import sys
from pathlib import Path
first, second = [json.loads(line) for line in Path("perf.jsonl").read_text().splitlines()]
assert first["sched"] == second["sched"] == int(sys.argv[1])
assert [(r["dyn_smem"], r["lmem"]) for r in (first, second)] == [(0, 256), (1024, 2048)], (first, second)
print(f"Schedule {sys.argv[1]} used 256 static bytes and preserved the 2,048-byte combined reservation")
PY
done
