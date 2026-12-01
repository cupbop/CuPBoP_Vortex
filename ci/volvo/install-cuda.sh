#!/usr/bin/env bash
# Install the NVIDIA compiler, disassembler, Clang CUDA headers and libdevice.
set -euo pipefail
root=$(cd "$(dirname "$(realpath "$0")")/../../.." && pwd -P)
patch=${1:?supply the NVIDIA Toolkit patch version}
[[ $patch =~ ^[0-9]+\.[0-9]+\.[0-9]+$ ]] || exit 2
dest="$root/tools/cuda-${patch%.*}"
base=https://developer.download.nvidia.com/compute/cuda/redist
cache="$root/build/downloads/$patch"
mkdir -p "$cache" "$dest"
cd "$cache"
curl -fsSL --retry 3 "$base/redistrib_$patch.json" -o manifest.json
python3 - "$patch" >components <<'PY'
import json
import sys

with open("manifest.json") as manifest:
    packages = json.load(manifest)
assert packages["release_label"] == sys.argv[1]
components = ["cuda_nvcc", "cuda_cudart", "cuda_cccl", "cuda_cuobjdump", "cuda_nvdisasm", "libcurand"]
# Starting with CUDA 13, NVCC's back end and CRT ship in separate archives.
if int(sys.argv[1].split(".")[0]) >= 13:
    components += ["cuda_crt", "libnvvm", "cuda_tileiras"]
for name in components:
    package = packages[name]["linux-x86_64"]
    print(name, package["sha256"], package["relative_path"])
PY
while read -r name hash path; do
  file=${path##*/}
  if ! echo "$hash  $file" | sha256sum -c --status; then
    curl -fL --retry 3 "$base/$path" -o "$file"
    echo "$hash  $file" | sha256sum -c
  fi
  tar -xf "$file" -C "$dest" --strip-components=1
done <components
[[ -e "$dest/lib64" ]] || ln -s lib "$dest/lib64"
cp manifest.json "$dest/redistrib.json"
