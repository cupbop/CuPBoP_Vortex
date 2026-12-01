"""Verify dense single-CTA column scratch bounds through kernelTranslator."""

from pathlib import Path
import os
import subprocess
import sys
import tempfile


MMA = 'call void asm sideeffect "{ .reg .pred p; setp.ne.u32 p, 0, 0; tcgen05.mma.cta_group::1.kind::i8 [$0], $1, $2, 0x084004a0, p; }", "r,l,l,~{memory}"(i32 %d, i64 %a, i64 %b)'


def module(guard, y=1, z=1, extra=""):
    metadata = [f'!{{ptr @tile, !"maxntid{key}", i32 {value}}}'
                for key, value in (("y", y), ("z", z)) if value]
    return f"""
target triple = "nvptx64-nvidia-cuda"
declare i32 @llvm.nvvm.read.ptx.sreg.tid.x()
define ptx_kernel void @tile(i32 %d, i64 %a, i64 %b, i32 %dynamic) {{
entry:
  %tid = call i32 @llvm.nvvm.read.ptx.sreg.tid.x()
  %warp = lshr i32 %tid, 5
  %guard = {guard}
  br i1 %guard, label %issue, label %done
issue:
  {MMA}
  br label %done
done:
  {extra}
  ret void
}}
!nvvm.annotations = !{{{', '.join('!' + str(n) for n in range(len(metadata)))}}}
""" + "\n".join(f"!{n} = {value}" for n, value in enumerate(metadata))


def main():
    translator, llvm = map(Path, sys.argv[1:])
    env = dict(os.environ)
    env["VORTEX_CONFIGS"] += " -DVX_CFG_NUM_WARPS=64 -DVX_CFG_ISSUE_WIDTH=4"
    for name, supplied, slabs in (
        ("warp zero", module("icmp eq i32 %warp, 0"), 1),
        ("warp one", module("icmp eq i32 %warp, 1"), 2),
        ("inverted warp-one edge", module("icmp ne i32 %warp, 1").replace(
            "label %issue, label %done", "label %done, label %issue"), 2),
        ("two possible issuers", module("icmp ult i32 %tid, 64"), 2),
        ("warp two", module("icmp eq i32 %warp, 2"), 3),
        ("unknown issuer", module("icmp eq i32 %warp, %dynamic"), 4),
        ("unconditional second use", module("icmp eq i32 %warp, 1", extra=MMA), 4),
        ("two-dimensional CTA", module("icmp eq i32 %warp, 1", y=8), 4),
        ("unbounded third dimension", module("icmp eq i32 %warp, 1", z=0), 4),
    ):
        with tempfile.TemporaryDirectory() as d:
            directory = Path(d)
            (directory / "input.ll").write_text(supplied)
            for command in ([llvm / "llvm-as", "input.ll", "-o", "input.bc"],
                            [translator, "input.bc", "target.bc"],
                            [llvm / "opt", "-passes=verify", "-disable-output", "target.bc"]):
                subprocess.run(command, cwd=d, env=env, check=True,
                               stdout=subprocess.DEVNULL)
            info = dict(line.split() for line in (directory / "kernel_lmem.log").read_text().splitlines())
            if int(info["tile"]) != 12288 * slabs:
                raise AssertionError(f"{name}: expected {12288 * slabs}, got {info['tile']}")
    print("Passed nine guarded and unguarded dense column scratch cases")


if __name__ == "__main__":
    main()
