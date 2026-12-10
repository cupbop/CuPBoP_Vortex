#ifndef __CUPBOP_LIFTED_IR__
#define __CUPBOP_LIFTED_IR__

#include "llvm/IR/Module.h"

// Lowerings for constructs that CuLifter-lifted library kernels (cuBLAS / cuDNN / CUTLASS NVVM IR) contain and
// CUDA-source kernels rarely do. See lifted_ir.cpp.

// Resolve generic addresses constructed from Hopper shared-window registers.
void lower_lifted_shared_window(llvm::Module *M);

// llvm.nvvm.barrier0.and / .or / .popc (__syncthreads_and / _or / _count, SASS BAR.RED) -> plain CTA barriers around
// a reduction in a shared-memory word, so that every schedule's barrier handling applies.
void lower_barrier_reductions(llvm::Module *M);

// ldmatrix / stmatrix .m8n8.b16 inline asm (CuLifter LDSM / STSM, integer shared-window address) -> runtime
// helpers over hardware shuffles
void lower_ldmatrix_asm(llvm::Module *M);

// llvm.nvvm.{round,trunc,ceil,floor}.{f,d} -> branch-free IR
void lower_nvvm_rounding(llvm::Module *M);

// CuLifter's 32 KB `local_mem` alloca -> its accessed extent (constant offsets after integer folding)
void shrink_lifter_local_mem(llvm::Module *M);

// CuLifter's per-thread parameter buffer (param_local / vx_params, a copy of the kernel parameters at the entry): loads
// at constant offsets read the parameters instead, the buffer goes when no load of it is left (C plan, 2026-10-29)
void forward_param_buffer_copies(llvm::Module *M);

// CUPBOP_LIFT_SCALARIZE (default 0): the vector loads -O3 leaves in a lifted module (LDG.128 lifted as load <4 x i32>,
// read in 16-bit halves) -> scalar loads (LLVM's scalarizer). lift_scalarize_wanted: the switch is on and the module is
// lifted; ask it before forward_param_buffer_copies, run scalarize_lifted_vectors after performance_optimization.
bool lift_scalarize_wanted(llvm::Module *M);
void scalarize_lifted_vectors(llvm::Module *M);
// CUPBOP_LIFT_FRAME (default 0): late rewrites that shrink the stack frame of a lifted GEMM kernel (recompute epilogue-only
// values behind the K loop, pack accumulator halves before their phi, own block for the loop-skip edge). lift_frame_wanted:
// the switch is on and the module is lifted; ask it before forward_param_buffer_copies, run shrink_lifted_frame last.
bool lift_frame_wanted(llvm::Module *M);
void shrink_lifted_frame(llvm::Module *M);

// llvm.nvvm.redux.sync.* -> shuffle-based runtime helper
void lower_redux_sync(llvm::Module *M);

// llvm.bitreverse.i1(x) -> x (the RISC-V back end cannot legalize it)
void fold_bitreverse_i1(llvm::Module *M);

// bitcast between a vector of i1 and an integer (or any other type) -> element by element through an integer of the
// same width (the RISC-V back end cannot select it)
void scalarize_i1_vector_bitcasts(llvm::Module *M);

// llvm.nvvm.read.ptx.sreg.lanemask.* -> masks of %laneid
void lower_lanemask(llvm::Module *M);

#endif
