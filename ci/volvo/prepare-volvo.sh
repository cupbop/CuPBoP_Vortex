#!/usr/bin/env bash
# Provision prerequisites in the artifact tree on Volvo, using its host tools.
set -eo pipefail
here=$(dirname "$(realpath "$0")")
cd "$here/../../.."
root=$(pwd -P)
mkdir -p tools/host-bin build/vx-download
if [[ ! -d vortex-RT-knobs && -d vortex/.git ]]; then ln -s vortex vortex-RT-knobs; fi
git -C vortex-RT-knobs submodule update --init --recursive
if [[ ! -x tools/ninja-python/bin/ninja ]]; then
  python3 -m venv tools/ninja-python
  tools/ninja-python/bin/python -m pip install ninja==1.13.2
fi
if [[ ! -x tools/host-bin/rg ]]; then
  if command -v rg >/dev/null; then
    cp "$(command -v rg)" tools/host-bin/rg
  else
    "$HOME/miniconda3/bin/conda" create -y -p "$root/tools/ripgrep" -c conda-forge ripgrep
    ln -s ../ripgrep/bin/rg tools/host-bin/rg
  fi
fi
if [[ ! -x tools/culifter/bin/python ]]; then
  "$HOME/miniconda3/bin/conda" env create -p "$root/tools/culifter" -f CuLifter/environment.yml
fi
for patch in 12.9.1 13.2.1; do
  cuda="$root/tools/cuda-${patch%.*}"
  if [[ -f "$cuda/redistrib.json" && -r "$cuda/include/cuda.h" && -r "$cuda/nvvm/libdevice/libdevice.10.bc" ]] &&
     python3 -c 'import json, sys; sys.exit(json.load(open(sys.argv[1]))["release_label"] != sys.argv[2])' "$cuda/redistrib.json" "$patch" &&
     [[ -x "$cuda/bin/nvcc" && -x "$cuda/bin/ptxas" && -x "$cuda/bin/nvdisasm" && -x "$cuda/bin/cuobjdump" ]]; then
    continue
  fi
  "$here/install-cuda.sh" "$patch"
done
source "$here/setup_env.sh" 13.2
set -u
cd "$root/build/vx-download"
"$(realpath "$VORTEX_HOME/configure")" --xlen=64 --tooldir="$TOOLDIR"
components=()
[[ -x "$RISCV_TOOLCHAIN_PATH/bin/riscv64-unknown-elf-gcc" ]] || components+=(--riscv64)
[[ -d "$TOOLDIR/libc64" ]] || components+=(--libc64)
[[ -d "$TOOLDIR/libcrt64" ]] || components+=(--libcrt64)
if ((${#components[@]})); then
  OSVERSION=ubuntu/focal bash ci/toolchain_install.sh "${components[@]}"
fi
