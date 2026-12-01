#!/usr/bin/env bash
# Check effective CMake flags in the translator and thread-pool subprojects.
set -euo pipefail
src=$(cd "$(dirname "$0")/.." && pwd)
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
for mode in Release Debug default; do
    flags=()
    if [[ "$mode" != default ]]; then flags+=("-DCMAKE_BUILD_TYPE=$mode"); fi
    cmake -S "$src" -B "$work/$mode" -G Ninja \
        -DLLVM_CONFIG_PATH="${LLVM_CONFIG_PATH:?}" "${flags[@]}" \
        -DCMAKE_CXX_FLAGS_RELEASE=-DCUPBOP_TEST_RELEASE \
        -DCMAKE_CXX_FLAGS_DEBUG=-DCUPBOP_TEST_DEBUG >/dev/null
    python3 - "$work/$mode/compile_commands.json" "$mode" <<'PY'
from pathlib import Path
import json, shlex, sys
commands = json.loads(Path(sys.argv[1]).read_bytes())
flag = "-DCUPBOP_TEST_RELEASE" if sys.argv[2] == "Release" else "-DCUPBOP_TEST_DEBUG"
for suffix in ("compilation/KernelTranslation.cpp", "compilation/KernelTranslation/src/smem_reserve.cpp",
               "compilation/HostTranslation.cpp", "compilation/HostTranslation/src/vortex/GenerateHostStub.cpp",
               "runtime/threadPool/src/api.cpp"):
    row, = [c for c in commands if c["file"].endswith("/" + suffix)]
    if flag not in shlex.split(row["command"]):
        raise SystemExit(f"{sys.argv[2]} build lost {flag} for {suffix}")
PY
done
echo 'CMake Release, Debug and default subproject flags passed'
