#!/usr/bin/env bash
# Run once per selected Toolkit and configured CuPBoP build. Optional argument:
# the other Toolkit installation, for the negative cached-build check.
set -euo pipefail
: "${CUDA_PATH:?}" "${CuPBoP_PATH:?}" "${LLVM_PREFIX:?}" "${CUPBOP_BUILD_DIR:?}"
root=$(realpath -e "$CUDA_PATH")
test "$(cat "$CUPBOP_BUILD_DIR/cupbop-cuda-root")" = "$root"
for tool in nvcc ptxas cuobjdump nvdisasm; do
  test "$(realpath -e "$(command -v "$tool")")" = "$(realpath -e "$root/bin/$tool")"
  "$root/bin/$tool" --version
done
python3 - "$root" "$CUPBOP_BUILD_DIR" <<'PY'
import json, re, subprocess, sys
from pathlib import Path
root, build = map(Path, sys.argv[1:])
version = int(re.search(r"^#define\s+CUDA_VERSION\s+(\d+)", (root/"include/cuda.h").read_text(), re.M)[1])
release = f"{version//1000}.{version%1000//10}"
for name in ("nvcc", "ptxas", "cuobjdump", "nvdisasm"):
    tool = (root / "bin" / name).resolve(strict=True)
    assert root in tool.parents, tool
    assert f"release {release}," in subprocess.check_output([tool, "--version"], text=True)
assert root in (root / "include/cuda_runtime.h").resolve(strict=True).parents
entries = json.loads((build/"compile_commands.json").read_text())
for component in ("runtime/src/vortex/host/", "runtime/threadPool/src/"):
    commands = [e["command"] for e in entries if component in e["file"]]
    assert commands and all(str(root/"include") in c and "cuda_stub" not in c for c in commands)
PY

if [[ -f $CUPBOP_BUILD_DIR/build.ninja ]]; then
  deps=$(ninja -C "$CUPBOP_BUILD_DIR" -t deps)
  for header in cuda_runtime.h driver_types.h; do
    grep -Fx "    $root/include/$header" <<<"$deps" >/dev/null
  done
  if grep -F '/cuda_stub/' <<<"$deps"; then exit 1; fi
fi

work=$(mktemp -d "${TMPDIR:-/tmp}/cupbop-toolkit.XXXXXXXX")
echo "Toolkit regression directory: $work"
mkdir -p "$work/examples"
ln -s "$CuPBoP_PATH/examples/common.mk" "$work/examples/"
cp -r "$CuPBoP_PATH/examples/vecadd" "$work/examples/"
cd "$work/examples/vecadd"
make clean
if [[ $# == 1 ]]; then
  test "$(realpath -e "$1")" != "$root"
  if make .cupbop-cuda-selection CUDA_PATH="$1" > mismatch.log 2>&1; then
    echo "Example accepted a runtime built against a different Toolkit" >&2
    exit 1
  fi
  grep -F 'CUDA_PATH differs' mismatch.log
  cmake -S "$CuPBoP_PATH" -B "$work/cache" -DLLVM_CONFIG_PATH="$LLVM_PREFIX/bin/llvm-config" > configure.log
  if CUDA_PATH="$1" cmake -S "$CuPBoP_PATH" -B "$work/cache" > cache-mismatch.log 2>&1; then
    echo "CMake reused a build directory for two CUDA ABIs" >&2
    exit 1
  fi
  grep -F 'CUDA_PATH changed' cache-mismatch.log
fi
# Exercise CCCL's include layout, the pipeline intrinsics, cooperative groups,
# and both Clang passes through the normal example rules.
cp "$CuPBoP_PATH/ci/cuda_toolkit_headers.cu" .
make KERNEL_CU=cuda_toolkit_headers.cu cuda_toolkit_headers-cuda-nvptx64-nvidia-cuda-sm_90.bc cuda_toolkit_headers-host-x86_64-unknown-linux-gnu.bc
for bc in cuda_toolkit_headers-*.bc; do
  "$LLVM_PREFIX/bin/opt" -passes=verify -disable-output "$bc"
done
make ci SCHEDULE=2 LOCALMEM=1 VX3_CELL="$VORTEX_PATH/tests/regression/vecadd-$(basename "$work")"
"$LLVM_PREFIX/bin/llvm-dis" vectorAdd-host-x86_64-unknown-linux-gnu.bc -o host-input.ll
grep -Eq 'call .*@__cudaPushCallConfiguration\(' host-input.ll
grep -Eq 'call .*@cudaLaunchKernel\(' host-input.ll
ldd host.out >libraries.log
for lib in libvortexRuntime.so libThreadPool.so; do
  actual=$(awk -v lib="$lib" '$1 == lib {print $3}' libraries.log)
  [[ $(realpath -e "$actual") == "$(realpath "$CUPBOP_BUILD_DIR")"/runtime/* ]]
done
CI_EXAMPLE_DIR="$PWD" bash "$CuPBoP_PATH/ci/check_correctness.sh" vecadd 2 1 |tee verdict.log
grep -Fx 'RESULT=PASS' verdict.log
