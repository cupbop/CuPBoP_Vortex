#!/usr/bin/env bash
# Run after installing LLVM, Vortex toolchain components and the CuLifter env.
set -eo pipefail
if [[ ${2:-base} == h100 && ${3:-all} != cupbop ]]; then
  root=$(cd "$(dirname "$(realpath "$0")")/../../.." && pwd -P)
  (source "$HOME/vortex_tutorial_2026/sysdeps_env.sh"
   export VORTEX_SRC="$(realpath "$root/vortex-RT-knobs")" BUILD_ROOT="$root/build/profiles" TOOLDIR="$root/tools"
   export PATH="$TOOLDIR/llvm-vortex/bin:$PATH"
   JOBS=${JOBS:-20} bash "$root/culibSelector/portCompass/vortex_config/build.sh" h100)
fi
source "$(dirname "$(realpath "$0")")/setup_env.sh" "${1:-13.2}" "${2:-base}"
set -u
cd "$ARTIFACT_ROOT"
if [[ ${3:-all} != cupbop && ${2:-base} != h100 ]]; then
  (source "$HOME/vortex_tutorial_2026/sysdeps_env.sh"; make -C "$VORTEX_HOME/third_party" -j12 softfloat ramulator)
  cupbop_v3_ensure_simx "$VORTEX_PATH" "$VORTEX_CONFIGS"
fi
xcfg=$(python3 "$VORTEX_HOME/ci/gen_config.py" --config="$VORTEX_HOME/VX_config.toml" --cflags="$VORTEX_CONFIGS -DVX_CFG_XLEN=64")
cmake -G Ninja -S "$CuPBoP_PATH" -B "$CUPBOP_BUILD_DIR" -DLLVM_CONFIG_PATH="$LLVM_CONFIG_PATH" -DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_FLAGS="$xcfg"
cmake --build "$CUPBOP_BUILD_DIR" --parallel "${JOBS:-20}" --target hostTranslator kernelTranslator ThreadPool vortexRuntime
