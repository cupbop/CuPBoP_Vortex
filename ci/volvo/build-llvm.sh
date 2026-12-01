#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$(realpath "$0")")/../../.."
root=$(pwd -P)
src="$root/tools/llvm-src"
if [[ ! -d "$src/.git" ]]; then
  git init "$src"
  git -C "$src" remote add origin https://github.com/vortexgpgpu/llvm.git
  git -C "$src" fetch --depth=1 origin f44a6bb2af4c62847585305bbdc760fbe0e3645f
  git -C "$src" checkout --detach FETCH_HEAD
fi
[[ $(git -C "$src" rev-parse HEAD) == f44a6bb2af4c* ]]
export PATH="$root/tools/ninja-python/bin:$HOME/vortex_tutorial_2026/sysdeps/bin:$PATH"
bootstrap="$HOME/vortex_tutorial_2026/Volt/llvm/build/bin"
export PATH="$bootstrap:$PATH"
cmake -G Ninja -S "$src/llvm" -B build/llvm -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_C_COMPILER="$bootstrap/clang" -DCMAKE_CXX_COMPILER="$bootstrap/clang++" \
  -DLLVM_USE_LINKER=lld '-DLLVM_ENABLE_PROJECTS=clang;lld' '-DLLVM_TARGETS_TO_BUILD=RISCV;X86' \
  -DLLVM_BUILD_LLVM_DYLIB=ON -DLLVM_LINK_LLVM_DYLIB=ON -DLLVM_INCLUDE_TESTS=OFF \
  -DLLVM_INCLUDE_EXAMPLES=OFF -DLLVM_INCLUDE_BENCHMARKS=OFF -DLLVM_PARALLEL_LINK_JOBS=3 \
  -DCMAKE_INSTALL_PREFIX="$root/tools/llvm-vortex"
cmake --build build/llvm -j "${JOBS:-64}" --target install
