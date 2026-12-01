# Source in bash: source /path/to/artifact/setup_env.sh [12.9|13.2] [base|wgmma|column|h100]
export ARTIFACT_ROOT="$(cd "$(dirname "$(realpath "${BASH_SOURCE[0]}")")/../../.." && pwd -P)"
export CuPBoP_PATH="$ARTIFACT_ROOT/CuPBoP_Vortex"
export VORTEX_HOME="$ARTIFACT_ROOT/vortex-RT-knobs"
export TOOLDIR="$ARTIFACT_ROOT/tools" LLVM_VORTEX="$ARTIFACT_ROOT/tools/llvm-vortex"
export CULIFTER_HOME="$ARTIFACT_ROOT/CuLifter" CULIFTER_ENV="$ARTIFACT_ROOT/tools/culifter"
if [[ -n ${1:-} ]]; then
  export CUDA_PATH="$TOOLDIR/cuda-$1"
else
  export CUDA_PATH="${CUDA_PATH:-$TOOLDIR/cuda-13.2}"
fi
case $(awk '$1 == "#define" && $2 == "CUDA_VERSION" {print $3}' "$CUDA_PATH/include/cuda.h") in
  12090) volvo_sdk=12.9;;
  13020) volvo_sdk=13.2;;
  *) echo "Expected CUDA 12.9 or 13.2 in $CUDA_PATH" >&2; return 2;;
esac
if [[ -n ${1:-} && $1 != "$volvo_sdk" ]]; then
  echo "Requested CUDA $1 but $CUDA_PATH contains $volvo_sdk headers" >&2
  return 2
fi
export VORTEX_NUM_CORES=2 VORTEX_NUM_WARPS=16 VORTEX_NUM_THREADS=32
export VORTEX_CONFIGS="-DVX_CFG_NUM_CORES=2 -DVX_CFG_NUM_WARPS=16 -DVX_CFG_NUM_THREADS=32 -DVX_CFG_L2_ENABLE -DVX_CFG_EXT_A_ENABLE -DVX_CFG_EXT_ZACAS_ENABLE -DVX_CFG_EXT_TCU_ENABLE -DVX_CFG_EXT_DXA_ENABLE"
export VORTEX_PATH="$ARTIFACT_ROOT/build/vortex64"
case ${2:-base} in
  base) ;;
  wgmma) VORTEX_PATH+="-wgmma"; VORTEX_CONFIGS+=" -DVX_CFG_TCU_WGMMA_ENABLE -DVX_CFG_TCU_SPARSE_ENABLE";;
  column)
    VORTEX_PATH+="-column"
    VORTEX_CONFIGS+=" -DVX_CFG_ISSUE_WIDTH=4 -DVX_CFG_NUM_TCU_BLOCKS=4 -DVX_CFG_TCU_WGMMA_ENABLE -DVX_CFG_TCU_TMEM_ENABLE -DVX_CFG_TCU_TMEM_COLUMN_ENABLE"
    ;;
  h100)
    VORTEX_PATH="$ARTIFACT_ROOT/build/profiles/h100"
    if [[ ! -s $VORTEX_PATH/profile.json ]]; then
      echo "Build the PortCompass h100 profile with ci/volvo/build-volvo.sh $volvo_sdk h100" >&2
      return 2
    fi
    VORTEX_CONFIGS=$(python3 "$VORTEX_HOME/ci/gen_config.py" --config="$VORTEX_HOME/VX_config.toml" \
      --profile="$VORTEX_PATH/profile.json" --xlen=64 --merge-configs) || return 2
    read -r VORTEX_NUM_CORES VORTEX_NUM_WARPS VORTEX_NUM_THREADS < <(
      python3 - "$VORTEX_PATH/sw/VX_config.h" <<'PYCFG'
import re, sys
from pathlib import Path
header = Path(sys.argv[1]).read_text()
print(*(re.search(r"^#define VX_CFG_NUM_" + key + r" (\d+)$", header, re.M)[1]
        for key in ("CORES", "WARPS", "THREADS")))
PYCFG
    )
    ;;
  *) echo "Expected base, wgmma, column or h100" >&2; return 2;;
esac
export VORTEX_PATH_TCU="$VORTEX_PATH" VORTEX_CONFIGS_TCU="$VORTEX_CONFIGS"
export CUPBOP_BUILD_DIR="$ARTIFACT_ROOT/build/cupbop-$volvo_sdk-${2:-base}"
export KERNEL_TRANSLATOR="$CUPBOP_BUILD_DIR/compilation/kernelTranslator" LLVM_PATH="$LLVM_VORTEX"
export VORTEX_DRIVER=simx CUPBOP_SIMX_JOBS=24
export NVCC="$CUDA_PATH/bin/nvcc" PTXAS="$CUDA_PATH/bin/ptxas" CUOBJDUMP="$CUDA_PATH/bin/cuobjdump" NVDISASM="$CUDA_PATH/bin/nvdisasm" NVDISASM_PATH="$CUDA_PATH/bin"
export PATH="$CUDA_PATH/bin:$CULIFTER_ENV/bin:$TOOLDIR/host-bin:$TOOLDIR/ninja-python/bin:$HOME/vortex_tutorial_2026/sysdeps/bin:$PATH"
source "$CuPBoP_PATH/ci/rg-ci-setup-v3.sh"
export LIBRARY_PATH="$HOME/vortex_tutorial_2026/sysdeps/lib${LIBRARY_PATH:+:$LIBRARY_PATH}"
export LD_LIBRARY_PATH="$LD_LIBRARY_PATH:$HOME/vortex_tutorial_2026/sysdeps/lib"
export VORTEX_SCHEDULE_FLAG=2 VORTEX_LOCALMEM_FLAG=1
export CULIFTER_NVVM_RUNNER="${CULIFTER_NVVM_RUNNER-$CuPBoP_PATH/ci/culifter_simx/run.sh}"
