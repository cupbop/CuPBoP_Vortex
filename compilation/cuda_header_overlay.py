"""Prepare the Vortex Clang view of the selected libcudacxx, leaving the SDK intact."""
import json
import re
import subprocess
from pathlib import Path
import sys


def frontend_flags(cuda, clang, version, destination, roots):
    # -nocudalib suppresses the driver's SDK flag. Ask the same driver which
    # launch ABI it recognizes for this installation (Clang 20 tops out at
    # 12.8). Passing an unknown version explicitly selects cudaConfigureCall.
    probe = subprocess.run([clang, "-###", "-x", "cuda", f"--cuda-path={cuda}",
                            "--cuda-gpu-arch=sm_90", "--cuda-device-only",
                            "-emit-llvm", "-c", "/dev/null"], capture_output=True,
                           text=True, check=True)
    abi = re.search(r'"(-target-sdk-version=[0-9.]+)"', probe.stderr)
    if not abi:
        raise ValueError(f"Clang could not identify the CUDA installation at {cuda}: {probe.stderr}")
    flags = ["-Xclang", abi[1], "-std=c++17" if version >= 12090 else "-std=c++11"]
    if (cuda / "include/cccl").is_dir():
        flags += ["-isystem", f'"{cuda}/include/cccl"']
    destination.with_name("frontend.rsp").write_text("\n".join(flags) + "\n")

    if version >= 13000:
        resource = subprocess.check_output([clang, "-print-resource-dir"], text=True).strip()
        wrapper = Path(resource) / "include/__clang_cuda_runtime_wrapper.h"
        original = wrapper.read_text()
        # CUDA 13 removed the legacy texture header. The object-based texture
        # functions still come from the selected SDK's texture_indirect_functions.h.
        text = original.replace('#include "texture_fetch_functions.h"',
                                '#if __has_include("texture_fetch_functions.h")\n'
                                '#include "texture_fetch_functions.h"\n#endif')
        if version >= 13020 and "_NV_RSQRT_SPECIFIER" not in text:
            # Clang bypasses NVIDIA's math_functions.h but uses its .hpp.
            text = text.replace('#include "cuda.h"', '''#include "cuda.h"
#ifdef __GLIBC_PREREQ
#if __GLIBC_PREREQ(2, 42)
#define _NV_RSQRT_SPECIFIER noexcept(true)
#endif
#endif
#ifndef _NV_RSQRT_SPECIFIER
#define _NV_RSQRT_SPECIFIER
#endif''')
        if text != original:
            content = destination.with_name(wrapper.name)
            content.write_text(text)
            for name in sorted({wrapper.absolute(), wrapper.resolve()}):
                roots.append({"type": "file", "name": str(name), "use-external-name": False,
                              "external-contents": str(content.resolve())})


def prepare(cuda, destination, clang=None):
    header = cuda.absolute() / "include/cuda/std/barrier"
    roots = []
    version_header = cuda / "include/cuda.h"
    version = int(re.search(r"^#define\s+CUDA_VERSION\s+(\d+)", version_header.read_text(),
                            re.MULTILINE)[1])
    if clang:
        frontend_flags(cuda, clang, version, destination, roots)
    if header.exists() and version == 12010:
        original = header.read_text()
        text = original
        # CUDA 12.1 block barriers have a non-trivial dtor solely to issue
        # mbarrier.inval. CuPBoP models inval as a no-op. Clang requires a
        # trivial destructor on statically allocated __shared__ objects.
        first = "    _LIBCUDACXX_INLINE_VISIBILITY\n    ~barrier() {"
        start = text.find(first)
        if start >= 0:
            end = text.index("\n    }", start) + len("\n    }")
            body = text[start:end]
            if "mbarrier.inval.shared.b64" in body and "NV_DISPATCH_TARGET" in body:
                text = text[:start] + "    ~barrier() = default;" + text[end:]
        # Missing comma between input operands in the SM90 timed wait.
        text = text.replace('"l"(__token)\n                            "r"(__wait_nsec)',
                            '"l"(__token),\n                            "r"(__wait_nsec)')
        # The SM80 parity poll uses %p as a PTX-local predicate name, which
        # Clang treats as an extended-asm operand escape. Use a plain name.
        text = re.sub(r"(?<!%)%p\b", "p", text)
        if text != original:
            content = destination.with_name("barrier")
            content.write_text(text)
            for name in sorted({header, header.resolve()}):
                roots.append({"type": "file", "name": str(name),
                              "use-external-name": False, "external-contents": str(content.resolve())})
    # Bind the SDK's inlined synchronization to the Vortex launch context.
    groups = cuda.absolute() / "include/cooperative_groups.h"
    if groups.is_file():
        text = groups.read_text()
        workspace = "grid_group gg(details::get_grid_workspace());"
        sync = "details::grid::sync(&_data.grid.gridWs->barrier);"
        if workspace in text and sync in text:
            text = ('extern "C" __device__ void __cupbop_grid_sync();\n' +
                    text.replace(sync, "__cupbop_grid_sync();"))
            content = destination.with_name("cooperative_groups.h")
            content.write_text(text)
            for name in sorted({groups, groups.resolve()}):
                roots.append({"type": "file", "name": str(name), "use-external-name": False,
                              "external-contents": str(content.resolve())})
    destination.write_text(json.dumps({"version": 0, "roots": roots}))


if __name__ == "__main__":
    destination = Path(sys.argv[2])
    destination.parent.mkdir(parents=True, exist_ok=True)
    prepare(Path(sys.argv[1]), destination, *sys.argv[3:])
