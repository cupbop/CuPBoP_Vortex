#!/usr/bin/env bash
# Exhaust one kernel's optional range proof and keep its sibling's smaller CTA bound.
set -euo pipefail
translator=${KERNEL_TRANSLATOR:?set KERNEL_TRANSLATOR to the built kernelTranslator}
llvm_bin=$("${LLVM_CONFIG_PATH:?set LLVM_CONFIG_PATH to the matching llvm-config}" --bindir)
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
cd "$work"
cat > proof.ll <<'IR'
target triple = "nvptx64-nvidia-cuda"
@hard_window = internal addrspace(3) global [8192 x i8] undef, align 64
@easy_window = internal addrspace(3) global [8192 x i8] undef, align 64
declare i32 @llvm.nvvm.read.ptx.sreg.tid.x()
define void @bounded() {
  %tid = call i32 @llvm.nvvm.read.ptx.sreg.tid.x()
  %a = mul i32 %tid, 31
  %b = xor i32 %a, %tid
  %c = mul i32 %b, 17
  %d = xor i32 %a, %c
  %e = and i32 %d, 127
  %ptr = getelementptr i8, ptr addrspace(3) @hard_window, i32 %e
  store volatile i8 1, ptr addrspace(3) %ptr
  ret void
}
define void @simple() {
  store volatile i8 1, ptr addrspace(3) @easy_window
  ret void
}
!nvvm.annotations = !{!0, !1}
!0 = !{ptr @bounded, !"kernel", i32 1}
!1 = !{ptr @simple, !"kernel", i32 1}
IR
"$llvm_bin/llvm-as" proof.ll -o proof.bc
export CUPBOP_SMEM_RESERVE_DROP=1 CUPBOP_SMEM_SHRINK=1
for mode in default exhausted; do
  mkdir "$mode"
  (
    cd "$mode"
    if [[ $mode == exhausted ]]; then export CUPBOP_SMEM_PROOF_STEPS=2; else unset CUPBOP_SMEM_PROOF_STEPS; fi
    "$translator" ../proof.bc kernel.bc >translate.log 2>&1
    "$llvm_bin/opt" -passes=verify -disable-output kernel.bc
    grep -qx 'simple 32 1 1 64' kernel_lmem_hi.log
    if [[ $mode == exhausted ]]; then
      grep -q 'bounded: evaluation budget exhausted for unrestricted block; skipping optional shapes' translate.log
      if grep -q '^bounded ' kernel_lmem_hi.log; then exit 1; fi
      awk '$1=="bounded" && $2==8192 { found=1 } END {exit !found}' kernel_lmem.log
    else
      grep -qx 'bounded 32 1 1 128' kernel_lmem_hi.log
    fi
  )
done
echo 'full static fallback and independent kernel shape bounds passed'
