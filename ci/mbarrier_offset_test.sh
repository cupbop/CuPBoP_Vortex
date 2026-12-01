#!/usr/bin/env bash
# Barrier records in a large shared allocation can occupy a small set of slots.
set -euo pipefail
: "${KERNEL_TRANSLATOR:?}" "${LLVM_PREFIX:?}"
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
cd "$work"
cat > probe.ll <<'IR'
target triple = "nvptx64-nvidia-cuda"
@arena = external addrspace(3) global [32768 x i8], align 8
declare void @__cupbop_mbar_init(ptr, i32, i32)
define ptx_kernel void @probe(i32 %rank, i1 %first) {
  %high = shl i32 %rank, 24
  %address = or i32 %high, 8192
  %chosen = select i1 %first, i32 %address, i32 1024
  %offset = and i32 %chosen, 16777215
  %ptr = getelementptr [32768 x i8], ptr addrspace(3) @arena, i32 0, i32 %offset
  %gen = addrspacecast ptr addrspace(3) %ptr to ptr
  call void @__cupbop_mbar_init(ptr %gen, i32 1, i32 -1)
  %same = addrspacecast ptr addrspace(3) getelementptr (i8, ptr addrspace(3) @arena, i64 1024) to ptr
  call void @__cupbop_mbar_init(ptr %same, i32 1, i32 -1)
  ret void
}
IR
"$LLVM_PREFIX/bin/llvm-as" probe.ll -o probe.bc
"$KERNEL_TRANSLATOR" probe.bc out.bc >probe.log 2>&1 || { cat probe.log; exit 1; }
"$LLVM_PREFIX/bin/opt" -passes=verify -disable-output out.bc
python3 - <<'PY'
import re
from pathlib import Path
slots = re.findall(r'arena\+(\d+)->(\d+)', Path('probe.log').read_text())
assert {n for n, _ in slots} == {'1024', '8192'}, slots
assert len(slots) == len({i for _, i in slots}) == 2, slots
PY
# Without the rank mask, the index can cover the arena and must retain the
# capacity check. An eight-slot CTA cannot allocate one barrier per word.
sed 's/i32 0, i32 %offset/i32 0, i32 %rank/' probe.ll >dynamic.ll
"$LLVM_PREFIX/bin/llvm-as" dynamic.ll -o dynamic.bc
if "$KERNEL_TRANSLATOR" dynamic.bc out.bc >dynamic.log 2>&1; then exit 1; fi
grep -F 'too many mbarriers' dynamic.log
echo 'Selected offsets share IDs with constant aliases. Unbounded array rejected.'
