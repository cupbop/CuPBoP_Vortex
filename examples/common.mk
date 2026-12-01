CUPBOP_BUILD_DIR ?= $(CuPBoP_PATH)/build
KERNEL_TRANSLATOR ?= $(CUPBOP_BUILD_DIR)/compilation/kernelTranslator
# common.mk — Shared CuPBoP build pipeline for Vortex examples
#
# Usage in per-example Makefile:
#   KERNEL_CU = mykernel.cu
#   RUN_ARGS  = -n 1024
#   include ../common.mk
#
# Override from command line:
#   make ARCH=32 SCHEDULE=0 STARTUP_ADDR=0x80000000 LOG=result.txt

.PHONY: all build run clean clean-perf ci ci-run cuda-build cuda-run rebuild-ir

# ─── Required env vars ────────────────────────────────────────────────────────
ifndef VORTEX_PATH
  $(error VORTEX_PATH is not set)
endif
ifndef CuPBoP_PATH
  $(error CuPBoP_PATH is not set)
endif
ifndef LLVM_PREFIX
  $(error LLVM_PREFIX is not set)
endif
ifndef VORTEX_HOME
  $(error VORTEX_HOME is not set)
endif

# ─── Defaults ─────────────────────────────────────────────────────────────────
ARCH           ?= 64
SCHEDULE       ?= 2
LOCALMEM       ?= 1
STARTUP_ADDR   ?= 0x080000000
EXTRA_C_SRCS   ?=
EXTRA_CLANG_FLAGS ?=
HOST_PREFIX ?=   # CI diagnosis only: command prefixed to ./host.out (e.g. ci/run_with_bt.sh for a gdb backtrace on a host crash)
RUN_ARGS       ?=

# Vortex HW config — must match simx build (blackbox.sh --cores/--warps/--threads).
# VX_config.h defaults are 4/4/4; compile-time macro overrides here so that
# kernel/wrapper code (e.g. warp_shfl array sizing) sees the actual HW values.
VORTEX_NUM_CORES   ?= 4
VORTEX_NUM_WARPS   ?= 16
VORTEX_NUM_THREADS ?= 32

KERNEL          = $(basename $(notdir $(KERNEL_CU)))
# Default to the real Toolkit used to build the selected runtime.
CUDA_PATH      ?= $(or $(filter-out stub,$(strip $(file <$(CUPBOP_BUILD_DIR)/cupbop-cuda-root))),$(wildcard /usr/local/cuda),$(CuPBoP_PATH)/cuda-12.1)

export VORTEX_SCHEDULE_FLAG := $(SCHEDULE)
export VORTEX_LOCALMEM_FLAG := $(LOCALMEM)
# the translator's core-mapping geometry (sub-passes = 32 / lanes) needs the hardware NT
export VORTEX_NUM_THREADS
export VORTEX_NUM_WARPS
export VORTEX_NUM_CORES

# ─── Toolchain ────────────────────────────────────────────────────────────────
LLVM_BIN = $(LLVM_PREFIX)/bin

ifeq ($(ARCH),32)
  RISCV_SYSROOT  = $(RISCV_TOOLCHAIN)/riscv32-unknown-elf
  RISCV_FOLDER   = $(RISCV_TOOLCHAIN)
  VX_CFLAGS      = -O3 -std=c++11 --sysroot=$(RISCV_SYSROOT) \
                   --target=riscv32 -march=rv32imf -mabi=ilp32f \
                   -mcmodel=medany -fno-rtti -fno-exceptions -nostartfiles \
                   -fdata-sections -ffunction-sections \
                   -I$(VORTEX_HOME)/kernel/include -I$(VORTEX_PATH)/kernel/../hw
  VX_LDFLAGS     = -Wl,-Bstatic,-T,$(VORTEX_HOME)/kernel/linker/vx_link32.ld,--defsym=XLEN=32,--defsym=STARTUP_ADDR=$(STARTUP_ADDR) \
                   -Wl,--gc-sections $(VORTEX_PATH)/kernel/libvortexrt.a
  CUDA_KERNEL_IMPL = $(CuPBoP_PATH)/runtime/src/vortex/kernel/cudaKernelImpl.o
else
  RISCV_SYSROOT  = $(RISCV_TOOLCHAIN)/riscv64-unknown-elf
  RISCV_FOLDER   = $(RISCV_TOOLCHAIN)
  VX_CFLAGS      = -O3 --sysroot=$(RISCV_SYSROOT) \
                   --gcc-toolchain=$(TOOLDIR)/riscv64-gnu-toolchain \
                   -march=rv64imafd -mabi=lp64d \
                   -mcmodel=medany -fno-rtti -fno-exceptions -nostartfiles -nostdlib \
                   -fdata-sections -ffunction-sections \
                   -I$(VORTEX_HOME)/kernel/include -I$(VORTEX_PATH)/kernel/../hw \
                   -DXLEN_64 -DNDEBUG \
                   -DNUM_CORES=$(VORTEX_NUM_CORES) \
                   -DNUM_WARPS=$(VORTEX_NUM_WARPS) \
                   -DNUM_THREADS=$(VORTEX_NUM_THREADS)
  VX_LDFLAGS     = -Wl,-Bstatic,--gc-sections,-T,$(VORTEX_HOME)/kernel/scripts/link64.ld,--defsym=STARTUP_ADDR=$(STARTUP_ADDR) \
                   $(VORTEX_HOME)/build/kernel/libvortex.a \
                   -L$(TOOLDIR)/libc64/lib -lm -lc \
                   $(TOOLDIR)/libcrt64/lib/baremetal/libclang_rt.builtins-riscv64.a
  CUDA_KERNEL_IMPL = $(CuPBoP_PATH)/runtime/src/vortex/kernel/cudaKernelImpl_64.o
endif

VX_VXFLAGS = -Xclang -target-feature -Xclang +vortex \
             -Xclang -target-feature -Xclang +zicond \
             -mllvm -disable-loop-idiom-all

# ─── Vortex 3.0 mode ─────────────────────────────────────────────────────
# VORTEX_VER=3: VORTEX_HOME is the Vortex 3.0 source root (sw/ layout) and VORTEX_PATH its configured
# build dir. The kernel ELF is built by Vortex's tests/regression/common.mk in a scratch cell
# (examples/v3_cell.mk), the host links against <build>/sw/runtime/libvortex.so and runs with
# VORTEX_DRIVER (default simx). VORTEX_CONFIGS must equal the CONFIGS the SimX driver was built with.
VORTEX_VER ?= 2
ifeq ($(VORTEX_VER),3)
  export VORTEX_DRIVER ?= simx
  ifeq ($(VORTEX_DRIVER),simx)
    ifneq ($(wildcard $(VORTEX_PATH)/.cupbop_simx_configs),)
      VORTEX_CONFIGS ?= $(shell cat "$(VORTEX_PATH)/.cupbop_simx_configs")
    endif
  endif
  VORTEX_CONFIGS ?= -DVX_CFG_NUM_CORES=$(VORTEX_NUM_CORES) -DVX_CFG_NUM_WARPS=$(VORTEX_NUM_WARPS) -DVX_CFG_NUM_THREADS=$(VORTEX_NUM_THREADS)
  export VORTEX_CONFIGS
  # keyed by the example directory, not the kernel file: several examples share main.cu
  VX3_CELL   = $(VORTEX_PATH)/tests/regression/cupbop_$(notdir $(CURDIR))_s$(SCHEDULE)_l$(LOCALMEM)
  VX3_RT_DIR = $(VORTEX_PATH)/sw/runtime
  # Older SimX builds and other drivers use the fixed-count CTA barrier.
  export CUPBOP_SIMX_LIVE_CTA_BARRIER ?= $(strip $(if $(filter simx,$(VORTEX_DRIVER)),\
    $(shell grep -q '^\#define VX_BAR_LIVE_CTA ' "$(VORTEX_PATH)/sw/VX_types.h" 2>/dev/null && echo 1)))
  TARGET_SETTING := .cupbop-translation-target
endif

# ─── Derived ──────────────────────────────────────────────────────────────────
# sm_90a for examples that use wgmma / TMA (sgemm_wgmma); example Makefiles may override
CUDA_GPU_ARCH ?= sm_90
# CUPBOP_LTO=1 (default): llvm-link the device runtime into the kernel before the final -O3 (see v3_cell.mk).
# Inlines the __vx_*/__cupbop_* wrappers; 1.5-14x on tensor paths, matrices 174451/174465 = same 76/80 as LTO=0.
# CUPBOP_LTO=0 keeps the separate-object build (the pre-2026-10-21 cycle numbers).
CUPBOP_LTO ?= 1
DEVICE_BC  ?= $(KERNEL)-cuda-nvptx64-nvidia-cuda-sm_90.bc
DEVICE_BC_SRC ?= $(DEVICE_BC)
HOST_BC    ?= $(KERNEL)-host-x86_64-unknown-linux-gnu.bc
EXTRA_OBJS = $(patsubst %.c,%.o,$(patsubst %.cpp,%.o,$(EXTRA_C_SRCS)))

ifeq ($(VORTEX_VER),3)
LD_LIB_PATH = $(CUPBOP_BUILD_DIR)/runtime/threadPool:$(VX3_RT_DIR):$(CUPBOP_BUILD_DIR)/runtime
HOST_VX_LIBDIRS = -L$(VX3_RT_DIR)
else
LD_LIB_PATH = $(CUPBOP_BUILD_DIR)/runtime/threadPool:$(VORTEX_PATH)/runtime:$(VORTEX_PATH)/runtime/lib:$(CUPBOP_BUILD_DIR)/runtime
HOST_VX_LIBDIRS = -L$(VORTEX_PATH)/runtime/ -L$(VORTEX_PATH)/runtime/lib/
endif

# ─── libvxblas (Vortex sw/blas): programs that call cuBLAS ──────────────────
# A program whose sources mention cublas compiles with libvxblas's cublas_v2.h ahead of the CUDA toolkit's and links
# libvxblas, which runs its kernels on this runtime's device (cupbopVortexContext / cupbopVortexLaunch). VXBLAS_PATH: a
# libvxblas build for the same hardware configuration (libvxblas.so, vxblas.vxbin, include/). CUPBOP_BLAS=0|1 overrides
# the detection. Any other program is built exactly as before.
VXBLAS_PATH ?= $(VORTEX_PATH)/sw/blas
CUPBOP_BLAS ?= $(if $(shell grep -l cublas $(KERNEL_CU) $(EXTRA_C_SRCS) 2>/dev/null),1,0)
ifeq ($(CUPBOP_BLAS),1)
  EXTRA_CLANG_FLAGS += -I$(VXBLAS_PATH)/include
  HOST_BLAS_LIBS = -L$(VXBLAS_PATH) -lvxblas -Wl,-rpath,$(VXBLAS_PATH)
  LD_LIB_PATH := $(LD_LIB_PATH):$(VXBLAS_PATH)
endif

# ─── Top-level targets ────────────────────────────────────────────────────────
all: build run

ci: build ci-run

# Unbuffered stdout so that the runtime's own error message survives an abort (core dump) in the log.
STDBUF := $(shell command -v stdbuf 2>/dev/null)
STDBUF_RUN := $(if $(STDBUF),$(STDBUF) -o0 -e0,)
CI_EXPECTED_EXIT ?= 0
ci-run: private SHELL := /bin/bash
ci-run: private .SHELLFLAGS := -o pipefail -c
ci-run: build
	@echo "--- Running (CI)"
	( status=0; LD_LIBRARY_PATH=$(LD_LIB_PATH):$(LD_LIBRARY_PATH) PERF_CLASS=2 $(STDBUF_RUN) $(HOST_PREFIX) ./host.out $(CI_RUN_ARGS) || status=$$?; \
	  if [ "$$status" -ne "$(CI_EXPECTED_EXIT)" ]; then echo "Unexpected host exit $$status (expected $(CI_EXPECTED_EXIT))" >&2; exit 1; fi ) 2>&1 | tee ci_output.txt
	@echo "--- Execution completed!"

CI_RUN_ARGS ?= $(RUN_ARGS)

build: host.out kernel.vxbin kernel.dump

ifdef LOG
run: build
	@echo "--- Running (output -> $(LOG))"
	LD_LIBRARY_PATH=$(LD_LIB_PATH):$(LD_LIBRARY_PATH) PERF_CLASS=2 ./host.out $(RUN_ARGS) > $(LOG)
	@echo "--- Execution completed!"
else
run: build
	@echo "--- Running"
	LD_LIBRARY_PATH=$(LD_LIB_PATH):$(LD_LIBRARY_PATH) PERF_CLASS=2 ./host.out $(RUN_ARGS)
	@echo "--- Execution completed!"
endif

# ─── CUDA GPU golden reference ───────────────────────────────────────────────
NVCC ?= $(CUDA_PATH)/bin/nvcc

EXTRA_NVCC_FLAGS ?=
cuda-build: $(KERNEL_CU)
	$(NVCC) -O2 -ccbin g++-11 $(EXTRA_NVCC_FLAGS) -o cuda_$(KERNEL).out $(KERNEL_CU) $(EXTRA_C_SRCS) $(if $(filter 1,$(CUPBOP_BLAS)),-lcublas)

cuda-run: cuda-build
	./cuda_$(KERNEL).out $(CI_RUN_ARGS) | tee golden_output.txt
	@echo "--- Golden output saved to golden_output.txt"

# ─── Rebuild from modified kernel.ll ────────────────────────────────────────
# Usage: edit kernel.ll, then run `make rebuild-ir`
# Assembles kernel.ll → kernel.bc, then backend compile → link → run
REBUILD_OPT ?= -O3
rebuild-ir:
	rm -f kernel.bc kernel.o kernel.elf kernel.vxbin kernel.dump
	@echo "--- Assembling kernel.ll -> kernel.bc"
	$(LLVM_BIN)/llvm-as kernel.ll -o kernel.bc
	@echo "--- Compiling kernel.bc -> kernel.o ($(REBUILD_OPT))"
	$(LLVM_BIN)/clang++ $(subst -O3,$(REBUILD_OPT),$(VX_CFLAGS)) $(VX_VXFLAGS) kernel.bc -c -o kernel.o > kernel.log 2>&1
	@echo "--- Linking kernel.elf"
	$(LLVM_BIN)/clang++ $(subst -O3,$(REBUILD_OPT),$(VX_CFLAGS)) $(VX_VXFLAGS) --gcc-toolchain=$(RISCV_FOLDER) \
		kernel_wrapper.o kernel.o $(CUDA_KERNEL_IMPL) -lm $(VX_LDFLAGS) -o kernel.elf
	@echo "--- Kernel compilation completed!"
	OBJCOPY=$(LLVM_BIN)/llvm-objcopy $(VORTEX_HOME)/kernel/scripts/vxbin.py kernel.elf kernel.vxbin
	$(LLVM_BIN)/llvm-objdump -D kernel.elf > kernel.dump
	@echo "--- Running"
	LD_LIBRARY_PATH=$(LD_LIB_PATH):$(LD_LIBRARY_PATH) PERF_CLASS=2 ./host.out $(RUN_ARGS)
	@echo "--- Execution completed!"

clean:
	rm -f *.out *.o *.dump *.log *.ll *.bc *.elf *.vxbin *.bin
	rm -f .cupbop-translation-target .cupbop-live-cta-barrier
	rm -rf .cupbop-cuda-headers .cupbop-cuda-selection
	rm -f *.cui *.cubin *.fatbin *.s
	rm -f lookup.txt lookup_global_symbols.txt
	rm -f kernel_wrapper.cpp ci_output.txt ci_status_*.txt cupbop_cluster_dims.txt cupbop_async_kernels.txt cupbop_cp_async_dxa.txt cupbop_raw_multicast.txt cupbop_kabi.txt cupbop_dyn_stack.txt cupbop_byval_args.txt cupbop_lmem_stack.txt cupbop_launch_fix.txt
	rm -f $(EXTRA_OBJS)

clean-perf:
	rm -f Perf_counter_*.txt

# ─── Step 1: CUDA source -> bitcode ──────────────────────────────────────────
ifeq ($(VORTEX_VER),3)
# Two clang invocations: device bitcode and host bitcode. Unlike the combined -save-temps
# compile below, this never runs NVPTX code generation, so a Vortex LLVM built without the
# NVPTX backend (tools-v3.0.1, clang 20) can serve as the CUDA frontend.
# -nocudalib: do not link/inline libdevice. The 2.x flow left __nv_* math as external calls that
# kernelTranslator maps to libm (and cudaKernelImpl.cpp defines the rest); inlined libdevice bodies
# go through NVVM intrinsics the translator does not model (blackscholes produced NaN).
# With -nocudalib this clang no longer reports the SDK version, which would select the pre-CUDA-9
# cudaConfigureCall launch API; -target-sdk-version keeps __cudaPushCallConfiguration.
# DEVICE_BC_SRC: the examples/lift.mk examples have their device bitcode from a lifted IR file and use this one at most for the source kernels of the program.
CUDA_SELECTION := .cupbop-cuda-selection
CUDA_OVERLAY := .cupbop-cuda-headers/overlay.json
.PHONY: check-cuda-installation
.cupbop-cuda-selection: check-cuda-installation
	@root=$$(realpath -e "$(CUDA_PATH)") && test "$$root" = "$$(cat "$(CUPBOP_BUILD_DIR)/cupbop-cuda-root")" || { echo 'CUDA_PATH differs from the configured runtime Toolkit' >&2; exit 1; }
	@selection='$(realpath $(CUDA_PATH)) $(realpath $(LLVM_BIN)/clang++) $(realpath $(CUPBOP_BUILD_DIR))'; if [ "$$selection" != "$$(cat $@ 2>/dev/null)" ]; then echo "$$selection" > $@; fi
$(CUDA_OVERLAY): $(CuPBoP_PATH)/compilation/cuda_header_overlay.py .cupbop-cuda-selection $(wildcard $(CUDA_PATH)/include/cuda/std/barrier $(CUDA_PATH)/include/cuda.h $(CUDA_PATH)/include/cooperative_groups.h)
	python3 $< "$(CUDA_PATH)" "$@" "$(LLVM_BIN)/clang++"
$(DEVICE_BC_SRC): $(KERNEL_CU) $(CuPBoP_PATH)/runtime/include/cupbop_cluster_dims.h $(CUDA_OVERLAY)
	@echo "--- Generate device bitcode (clang --cuda-device-only)"
	$(LLVM_BIN)/clang++ -O0 -g @.cupbop-cuda-headers/frontend.rsp -ivfsoverlay $(CUDA_OVERLAY) $(EXTRA_CLANG_FLAGS) -D_CG_CLUSTER_INTRINSICS_AVAILABLE -include $(CuPBoP_PATH)/runtime/include/cupbop_cluster_dims.h -DVORTEX_SCHE=$(SCHEDULE) \
		-x cuda --cuda-path=$(CUDA_PATH) --cuda-gpu-arch=$(CUDA_GPU_ARCH) --cuda-device-only -nocudalib \
		-emit-llvm -c ./$(KERNEL_CU) -o $@
$(HOST_BC): $(KERNEL_CU) $(CuPBoP_PATH)/runtime/include/cupbop_cluster_dims.h $(CUDA_OVERLAY)
	@echo "--- Generate host bitcode (clang --cuda-host-only)"
	$(LLVM_BIN)/clang++ -O0 -g @.cupbop-cuda-headers/frontend.rsp -ivfsoverlay $(CUDA_OVERLAY) $(EXTRA_CLANG_FLAGS) -D_CG_CLUSTER_INTRINSICS_AVAILABLE -include $(CuPBoP_PATH)/runtime/include/cupbop_cluster_dims.h -DVORTEX_SCHE=$(SCHEDULE) \
		-x cuda --cuda-path=$(CUDA_PATH) --cuda-host-only --sysroot=/ --target=x86_64-linux-gnu \
		-emit-llvm -c ./$(KERNEL_CU) -o $@
else
$(DEVICE_BC): $(KERNEL_CU)
	@echo "--- Generate bitcode files for host and device"
	$(LLVM_BIN)/clang++ -O0 -g -std=c++11 $(EXTRA_CLANG_FLAGS) -D_CG_CLUSTER_INTRINSICS_AVAILABLE -include $(CuPBoP_PATH)/runtime/include/cupbop_cluster_dims.h -DVORTEX_SCHE=$(SCHEDULE) \
		./$(KERNEL_CU) --sysroot=/ --target=x86_64-linux-gnu \
		--cuda-path=$(CUDA_PATH) -L$(CUDA_PATH)/lib64 --cuda-gpu-arch=$(CUDA_GPU_ARCH) \
		-lcudart_static -ldl -lrt -pthread -save-temps -v 2>&1 || true

$(HOST_BC): $(DEVICE_BC)
	@true

# ─── Step 2: kernelTranslator -> kernel.bc + kernel_wrapper.cpp ──────────────
endif

ifneq ($(TARGET_SETTING),)
.PHONY: check-translation-target
$(TARGET_SETTING): check-translation-target
	@setting='$(if $(filter simx:1,$(VORTEX_DRIVER):$(strip $(CUPBOP_SIMX_LIVE_CTA_BARRIER))),1,0)'" $$VORTEX_CONFIGS $${CUPBOP_MMA_LOWERING:-auto}"; \
	setting="$$setting cp_async=$${CUPBOP_CP_ASYNC_COALESCED_DXA:-auto} sgemm_dxa=$${CUPBOP_CP_ASYNC_DXA:-0} sched=$(SCHEDULE) lmem=$(LOCALMEM) nt=$(VORTEX_NUM_THREADS) lanes=$${CUPBOP_VIRT_LANES:-auto}"; \
	if [ "$$setting" != "$$(cat $@ 2>/dev/null)" ]; then printf '%s\n' "$$setting" > $@; fi
endif

# Both the translator and the Vortex build emit multiple files in one run.
# Running either recipe twice under make -j races on the same bitcode or cell.
ifneq ($(filter grouped-target,$(.FEATURES)),)
MULTI_OUTPUT_RULE := &:
else
MULTI_OUTPUT_RULE := :
.NOTPARALLEL:
endif
kernel.bc kernel_wrapper.cpp kernel_meta.log $(MULTI_OUTPUT_RULE) $(DEVICE_BC) $(KERNEL_TRANSLATOR) $(TARGET_SETTING) $(CUDA_SELECTION)
	@echo "--- Translate kernel bitcode"
	$(KERNEL_TRANSLATOR) $< kernel.bc
	$(LLVM_BIN)/llvm-dis kernel.bc

# ─── Step 3: hostTranslator -> host.bc -> host.o ─────────────────────────────
# hostTranslator reads kernel_meta.log (generated by kernelTranslator)
host.bc: $(HOST_BC) kernel_meta.log $(CUPBOP_BUILD_DIR)/compilation/hostTranslator
	@echo "--- Translate host bitcode"
	$(CUPBOP_BUILD_DIR)/compilation/hostTranslator $< $@
	$(LLVM_BIN)/llvm-dis $@

host.o: host.bc
	$(LLVM_BIN)/llc --relocation-model=pic --filetype=obj $< -o $@

# ─── Step 4: Extra C sources ─────────────────────────────────────────────────
%.o: %.c
	gcc -g -O0 $< -c -o $@

%.o: %.cpp
	g++ -g -O0 $< -c -o $@

# ─── Step 5: kernel.o ────────────────────────────────────────────────────────
ifeq ($(VORTEX_VER),3)
# Vortex 3.0: delegate the kernel ELF to Vortex's own regression makefile (see examples/v3_cell.mk).
kernel.elf kernel.vxbin kernel.dump $(MULTI_OUTPUT_RULE) kernel.bc kernel_wrapper.cpp $(CuPBoP_PATH)/runtime/src/vortex/kernel/cudaKernelImpl.cpp $(wildcard $(CuPBoP_PATH)/runtime/src/vortex/kernel/cudaKernelImpl_*.inc) $(addprefix $(CuPBoP_PATH)/runtime/include/,cupbop_launch_context.h cupbop_reduce.h cupbop_tcgen05_desc.h) $(VORTEX_PATH)/sw/VX_types.h $(wildcard $(VORTEX_HOME)/sw/kernel/include/vx_simx_clc.h)
	@echo "--- Building kernel ELF with Vortex 3.0 tests/regression/common.mk in $(VX3_CELL)"
	rm -rf $(VX3_CELL) && mkdir -p $(VX3_CELL)
	printf 'int main(){return 0;}\n' > dummy_host.cpp
	cp $(CuPBoP_PATH)/examples/v3_cell.mk $(VX3_CELL)/Makefile
	rm -f .stack_fallback/dyn_all
	$(MAKE) -C $(VX3_CELL) kernel.vxbin kernel.dump CONFIGS="$(VORTEX_CONFIGS)" VORTEX_HOME=$(VORTEX_HOME) \
		CUPBOP_WORK=$(CURDIR) CuPBoP_PATH=$(CuPBoP_PATH) CUPBOP_LTO=$(CUPBOP_LTO) \
		VORTEX_NUM_CORES=$(VORTEX_NUM_CORES) VORTEX_NUM_WARPS=$(VORTEX_NUM_WARPS) VORTEX_NUM_THREADS=$(VORTEX_NUM_THREADS) \
	|| MAKE="$(MAKE)" bash $(CuPBoP_PATH)/examples/stack_fallback.sh --build-failed \
		$(KERNEL_TRANSLATOR) $(DEVICE_BC) $(VX3_CELL) CONFIGS="$(VORTEX_CONFIGS)" \
		VORTEX_HOME=$(VORTEX_HOME) CUPBOP_WORK=$(CURDIR) CuPBoP_PATH=$(CuPBoP_PATH) CUPBOP_LTO=$(CUPBOP_LTO) \
		VORTEX_NUM_CORES=$(VORTEX_NUM_CORES) VORTEX_NUM_WARPS=$(VORTEX_NUM_WARPS) VORTEX_NUM_THREADS=$(VORTEX_NUM_THREADS)
	cp $(VX3_CELL)/kernel.elf $(VX3_CELL)/kernel.vxbin $(VX3_CELL)/kernel.dump .
	@# post-build stack steps (see the script): a kernel whose frame (including FLAT barrier context) does not fit the
	@# 8 KB hardware stack is rebuilt with the dynamic trip count (core mapping with fixed trips) or run on a software
	@# stack; every schedule, the sp skew modulus is lowered to fit the frame (CUPBOP_SP_SKEW) and the kernel ABI calls
	@# are checked (CUPBOP_KABI, examples/abi_check.py; UNSAFE fails the build). No-op when nothing applies.
	@MAKE="$(MAKE)" bash $(CuPBoP_PATH)/examples/stack_fallback.sh $(KERNEL_TRANSLATOR) \
		$(DEVICE_BC) $(VX3_CELL) CONFIGS="$(VORTEX_CONFIGS)" VORTEX_HOME=$(VORTEX_HOME) \
		CUPBOP_WORK=$(CURDIR) CuPBoP_PATH=$(CuPBoP_PATH) CUPBOP_LTO=$(CUPBOP_LTO) \
		VORTEX_NUM_CORES=$(VORTEX_NUM_CORES) VORTEX_NUM_WARPS=$(VORTEX_NUM_WARPS) VORTEX_NUM_THREADS=$(VORTEX_NUM_THREADS)
	@echo "--- Kernel compilation completed!"
lookup_global_symbols.txt: kernel.elf
	nm -C --defined-only -g $< > $@
else
kernel.o: kernel.bc
	@echo "--- Compiling kernel.bc"
	$(LLVM_BIN)/clang++ $(VX_CFLAGS) $(VX_VXFLAGS) $< -c -o $@ > kernel.log 2>&1

# ─── Step 6: kernel_wrapper.o ────────────────────────────────────────────────
kernel_wrapper.o: kernel_wrapper.cpp
	@echo "--- Compiling kernel_wrapper.cpp"
	$(LLVM_BIN)/clang++ $(VX_CFLAGS) $(VX_VXFLAGS) --gcc-toolchain=$(RISCV_FOLDER) $< -c -o $@
	$(LLVM_BIN)/llvm-objdump -D $@ > kernel_wrapper.dump

# ─── Step 7: kernel.elf ──────────────────────────────────────────────────────
kernel.elf: kernel_wrapper.o kernel.o $(CUDA_KERNEL_IMPL)
	@echo "--- Linking kernel.elf"
	$(LLVM_BIN)/clang++ $(VX_CFLAGS) $(VX_VXFLAGS) --gcc-toolchain=$(RISCV_FOLDER) \
		$^ -lm $(VX_LDFLAGS) -o $@
	@echo "--- Kernel compilation completed!"

# ─── Step 8: symbols, vxbin, dump ────────────────────────────────────────────
lookup_global_symbols.txt: kernel.elf
	nm -C --defined-only -g $< > $@

kernel.vxbin: kernel.elf
	OBJCOPY=$(LLVM_BIN)/llvm-objcopy $(VORTEX_HOME)/kernel/scripts/vxbin.py $< $@

kernel.dump: kernel.elf
	$(LLVM_BIN)/llvm-objdump -D $< > $@
endif

# ─── Step 9: host.out ────────────────────────────────────────────────────────
host.out: host.o $(EXTRA_OBJS) kernel.vxbin lookup_global_symbols.txt $(CUPBOP_BUILD_DIR)/runtime/libvortexRuntime.so $(CUPBOP_BUILD_DIR)/runtime/threadPool/libThreadPool.so
	@echo "--- Linking host.out"
	g++ -g -O0 -Wall \
		-L$(CUPBOP_BUILD_DIR)/runtime -L$(CUPBOP_BUILD_DIR)/runtime/threadPool \
		$(HOST_VX_LIBDIRS) -I$(VORTEX_PATH)/kernel/include \
		-o $@ -fPIE -pie \
		host.o $(EXTRA_OBJS) $(HOST_BLAS_LIBS) \
		-lc -lvortexRuntime -lvortex -lThreadPool -lpthread
	@echo "--- Host compilation completed!"
