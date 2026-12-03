# Vortex 3.0 kernel-ELF cell for CuPBoP examples (used when VORTEX_VER=3 in examples/common.mk).
# Copied into $(VORTEX_PATH)/tests/regression/<cell>/Makefile so that Vortex's own
# tests/regression/common.mk builds kernel.elf/kernel.vxbin: startup code (vx_start.S two-pass link),
# linker script, libvortex.a, libc/libcrt and the generated VX_CFG_* flags all stay upstream's.
# Variables passed on the make command line: CUPBOP_WORK (example dir holding kernel.bc and
# kernel_wrapper.cpp), CuPBoP_PATH, VORTEX_HOME (Vortex source root), CONFIGS (same as the SimX build),
# VORTEX_NUM_CORES/WARPS/THREADS.
ROOT_DIR := $(realpath ../../..)
include $(ROOT_DIR)/config.mk

PROJECT := cupbop_kernel
SRCS := $(CUPBOP_WORK)/dummy_host.cpp
CUPBOP_RT_SRCS := $(CuPBoP_PATH)/runtime/src/vortex/kernel/cudaKernelImpl.cpp \
                  $(CuPBoP_PATH)/runtime/src/vortex/kernel/nv_libdevice_compat.cpp
CUPBOP_RT_INCLUDES := $(wildcard $(CuPBoP_PATH)/runtime/src/vortex/kernel/cudaKernelImpl_*.inc) \
                      $(CuPBoP_PATH)/runtime/include/cupbop_launch_context.h $(ROOT_DIR)/sw/VX_types.h \
                      $(wildcard $(VORTEX_HOME)/sw/kernel/include/vx_simx_clc.h)
CUPBOP_LTO ?= 0
ifeq ($(CUPBOP_LTO),1)
# Link-time inlining (lowering-recipe knob): the device runtime is compiled to bitcode with the
# same flags, llvm-linked into the translated kernel and the merged module is optimized as one
# unit, so the __vx_* / __cupbop_* wrappers inline into the kernel and the fragment/accumulator
# arrays the translator passes to them by pointer become registers (SROA) instead of stack
# traffic in DRAM. Separate objects otherwise.
VX_SRCS := $(CUPBOP_WORK)/kernel_lto.bc $(CUPBOP_WORK)/kernel_wrapper.cpp
# The libdevice compat definitions are weak (so that cudaKernelImpl.cpp and the translator's own
# definitions take precedence), and LLVM never inlines a weak (interposable) function: every
# __nv_min/__nv_fmaxf/... stayed a real call and made the kernel non-leaf. In the LTO bitcode they are
# rewritten to weak_odr: llvm-link and the final link still prefer a strong definition, the
# definitions stay in the module as before (an --internalize link let GlobalDCE drop them and their
# libm declarations early, which changed libcall simplification: backprop's powf(2, i) became
# exp2f calls), and the optimizer may inline them. Nothing outside this module (kernel_wrapper.cpp,
# libvortex, libc/libm) defines __nv_*, so the ODR promise holds. CUPBOP_NV_COMPAT_NOINLINE=1 keeps
# them weak (the old calls).
CUPBOP_NV_COMPAT_NOINLINE ?= 0
$(CUPBOP_WORK)/kernel_lto.bc: $(CUPBOP_WORK)/kernel.bc $(CUPBOP_RT_SRCS) $(CUPBOP_RT_INCLUDES)
	$(VX_CXX) $(VX_CFLAGS) -emit-llvm -c $(word 1,$(CUPBOP_RT_SRCS)) -o $(CUPBOP_WORK)/cudaKernelImpl.lto.bc
	$(VX_CXX) $(VX_CFLAGS) -emit-llvm -c $(word 2,$(CUPBOP_RT_SRCS)) -o $(CUPBOP_WORK)/nv_libdevice_compat.lto.bc
ifneq ($(CUPBOP_NV_COMPAT_NOINLINE),1)
	$(LLVM_PATH)/bin/llvm-dis $(CUPBOP_WORK)/nv_libdevice_compat.lto.bc -o $(CUPBOP_WORK)/nv_libdevice_compat.lto.ll
	sed -i -E 's/^define weak /define weak_odr /' $(CUPBOP_WORK)/nv_libdevice_compat.lto.ll
	$(LLVM_PATH)/bin/llvm-as $(CUPBOP_WORK)/nv_libdevice_compat.lto.ll -o $(CUPBOP_WORK)/nv_libdevice_compat.lto.bc
endif
	$(LLVM_PATH)/bin/llvm-link $(CUPBOP_WORK)/kernel.bc $(CUPBOP_WORK)/cudaKernelImpl.lto.bc $(CUPBOP_WORK)/nv_libdevice_compat.lto.bc -o $@
else
VX_HDRS += $(CUPBOP_RT_INCLUDES)
VX_SRCS := $(CUPBOP_WORK)/kernel.bc $(CUPBOP_WORK)/kernel_wrapper.cpp $(CUPBOP_RT_SRCS)
endif
# Vortex 3.0 KMU launch path (CUPBOP_LAUNCH2): vx_start.S built with KMU_ENABLE (__vx_cta_entry), kernel_main entry
KERNEL_LIB := vortex2

include ../common.mk

VX_CFLAGS += -I$(CuPBoP_PATH)/runtime/include -I$(CuPBoP_PATH)/runtime/threadPool/include \
             -I$(CuPBoP_PATH)/runtime/include/cuda_stub -I$(CuPBoP_PATH)/compilation/KernelTranslation/include
VX_CFLAGS += -DXLEN_64 -DNUM_CORES=$(VORTEX_NUM_CORES) -DNUM_WARPS=$(VORTEX_NUM_WARPS) -DNUM_THREADS=$(VORTEX_NUM_THREADS)
# CuPBoP's generated wrapper and device runtime are not warning-clean under Vortex's -Wall -Werror.
VX_CFLAGS += -Wno-error -w -mllvm -disable-loop-idiom-all
# The installed Vortex LLVM skips its whole divergence pipeline (StructurizeCFG + split/join + loop
# predication) for functions with more basic blocks than -vortex-divergence-max-bbs, silently: the
# kernel is then compiled with plain branches and divergent lanes follow the leader. Translated
# CuPBoP kernels (warp loops, context arrays, staged warp ops) easily exceed the default; the lifted
# sm_80 GEMM under core mapping sub-passes (177 blocks) got 0 split/join pairs and died with
# misaligned addresses / "IPDOM stack is empty". Raise the limit (compile time, not correctness).
CUPBOP_DIV_MAX_BBS ?= 1000000
VX_CFLAGS += -mllvm -vortex-divergence-max-bbs=$(CUPBOP_DIV_MAX_BBS)
# The same pipeline also skips StructurizeCFG for a *region* with more blocks than -structurizecfg-max-bbs (a much
# smaller default) but still places split/join around its divergent branches; the unstructured region then joins a
# token that was never pushed ("IPDOM stack is empty!"): lifted cuDNN ctc_loss compute_grads_deterministic and the
# CUTLASS 00_basic_gemm SIMT sgemm (2026-10-29; both PASS with the limit raised).
CUPBOP_STRUCT_MAX_BBS ?= 1000000
# vortexgpgpu/llvm vortex_3.x from 2188e6640727 (2026-10-13) has no -structurizecfg-max-bbs: StructurizeCFG there skips exactly
# the functions VortexBranchDivergence0 skips, which -vortex-divergence-max-bbs above already raises. Pass the flag only to an
# LLVM that still has it (an unknown -mllvm option aborts the compile).
ifneq ($(shell $(LLVM_PATH)/bin/llc -help-hidden 2>/dev/null | grep -c -- '-structurizecfg-max-bbs='),0)
VX_CFLAGS += -mllvm -structurizecfg-max-bbs=$(CUPBOP_STRUCT_MAX_BBS)
endif
# Extra kernel-compile flags from the environment (empty by default), e.g. CUPBOP_VX_EXTRA_CFLAGS="-mllvm
# -split-spill-mode=size" works around an LLVM 20 RAGreedy crash (SplitEditor::deleteRematVictims) seen on the
# lifted PyTorch reduce_kernel (global_avgpool).
ifeq ($(CUPBOP_ASYNC_CHECKS),1)
VX_CFLAGS += -DCUPBOP_ASYNC_CHECKS
endif
# lo-dot (src/lift_opt/lodot.cpp) regrouped an FMA-lowered tl.dot of this kernel: bottom-up pre-RA scheduling keeps the groups
# (the default bidirectional scheduler interleaves them again and the accumulators spill). Only kernels with the mark.
ifneq ($(wildcard $(CUPBOP_WORK)/.cupbop-lo-dot),)
VX_CFLAGS += -mllvm -misched-prera-direction=bottomup
endif
VX_CFLAGS += $(CUPBOP_VX_EXTRA_CFLAGS)
