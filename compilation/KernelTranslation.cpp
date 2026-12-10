#include "flag.h"
#include "generate_wrapper.h"
#include "handle_sync.h"
#include "init.h"
#include "async_copy.h"
#include "cg_sync.h"
#include "async_direct.h"
#include "async_ptx.h"
#include "insert_sync.h"
#include "insert_warp_loop.h"
#include "performance.h"
#include "tool.h"
#include "warp_func.h"
#include "lifted_ir.h"
#include "triton_ir.h"
#include "lift_opt.h"
#include "launch_fix.h"
#include "smem_reserve.h"
#include "simt_opt.h"
#include "cta_loop.h"
#include "llvm/IR/Module.h"
#include <assert.h>
#include <fstream>
#include <iostream>
#include "llvm/Analysis/CGSCCPassManager.h"
#include "llvm/Analysis/LoopAnalysisManager.h"
#include "llvm/Transforms/Utils/PromoteMemToReg.h"
#include "llvm/Analysis/CycleAnalysis.h"
#include "llvm/Transforms/Utils/FixIrreducible.h"
#include "llvm/Transforms/Utils/LoopSimplify.h"
#include "llvm/Transforms/Utils/LowerSwitch.h"
#include "llvm/IR/Dominators.h"
#include "llvm/Passes/PassBuilder.h"
#include "llvm/Transforms/IPO/AlwaysInliner.h"
#include "llvm/Transforms/IPO/GlobalDCE.h"
#include "llvm/Transforms/Scalar/SROA.h"
#include "llvm/Transforms/InstCombine/InstCombine.h"
#include "llvm/Transforms/Scalar/SimplifyCFG.h"
#include "llvm/IR/DebugInfoMetadata.h"
#include "llvm/IR/PassManager.h"
#include "llvm/IR/LegacyPassManager.h"
#include "llvm/InitializePasses.h"
#include "llvm/PassInfo.h"
#include "llvm/PassRegistry.h"
#include "llvm/Support/raw_ostream.h"
#include <stdlib.h>

using namespace llvm;
using namespace cupbop;

std::string PATH = "kernel_meta.log";

static bool debug_mode() {
  static bool enabled = (std::getenv("CUPBOP_DEBUG") != nullptr);
  return enabled;
}

static void dumpFile(llvm::Module *program, std::string name) {
  if (!debug_mode()) return;
  std::error_code EC;
  raw_fd_ostream OutFile(name, EC);
  program->print(OutFile, nullptr);
}

#define DBG_LOG(msg) do { if (debug_mode()) std::cout << msg << std::flush; } while(0)

// At -O0 Clang leaves the libcudacxx barrier/pipeline implementation out of
// line. Inline the SDK helpers before assigning hardware barrier IDs, so the
// initializer retains the identity and byte offset of its CTA shared object.
static void inlineCudaAsyncHeaders(Module &module) {
  auto sdk = [](StringRef name) {
    return name.starts_with("_ZN4cuda") || name.starts_with("_ZNK4cuda") ||
           name.starts_with("_ZN6nvcuda") || (name.starts_with("_ZL") && name.contains("__pipeline_"));
  };
  bool needed = llvm::any_of(module, [&](Function &f) {
    return f.hasFnAttribute(Attribute::OptimizeNone) && sdk(f.getName()) &&
           (f.getName().contains("memcpy_async") || f.getName().contains("pipeline") ||
            f.getName().contains("barrier"));
  });
  if (!needed) return;
  SmallPtrSet<Function *, 32> affected;
  SmallVector<Function *> work;
  for (Function &f : module) {
    if (f.isDeclaration() || !sdk(f.getName())) continue;
    f.removeFnAttr(Attribute::NoInline);
    f.addFnAttr(Attribute::AlwaysInline);
    work.push_back(&f);
  }
  while (!work.empty()) {
    auto *f = work.pop_back_val();
    if (!affected.insert(f).second) continue;
    f->removeFnAttr(Attribute::OptimizeNone);
    for (User *user : f->users())
      if (auto *call = dyn_cast<CallBase>(user))
        work.push_back(call->getFunction());
  }
  PassBuilder pb;
  LoopAnalysisManager loops;
  FunctionAnalysisManager functions;
  CGSCCAnalysisManager scc;
  ModuleAnalysisManager modules;
  pb.registerModuleAnalyses(modules);
  pb.registerCGSCCAnalyses(scc);
  pb.registerFunctionAnalyses(functions);
  pb.registerLoopAnalyses(loops);
  pb.crossRegisterProxies(loops, functions, scc, modules);
  ModulePassManager passes;
  passes.addPass(AlwaysInlinerPass());
  FunctionPassManager simplify;
  simplify.addPass(SROAPass(SROAOptions::ModifyCFG));
  simplify.addPass(InstCombinePass(InstCombineOptions().setVerifyFixpoint(false)));
  simplify.addPass(SimplifyCFGPass());
  passes.addPass(createModuleToFunctionPassAdaptor(std::move(simplify)));
  passes.addPass(GlobalDCEPass());
  passes.run(module, modules);
}

int main(int argc, char **argv) {
  // Direct invocations can select a configured SimX build without exporting its flags.
  const char *driver = std::getenv("VORTEX_DRIVER");
  const char *build = std::getenv("VORTEX_PATH");
  if (!std::getenv("VORTEX_CONFIGS") && build && (!driver || StringRef(driver) == "simx")) {
    std::ifstream stamp(std::string(build) + "/.cupbop_simx_configs");
    std::string flags;
    if (std::getline(stamp, flags)) setenv("VORTEX_CONFIGS", flags.c_str(), 0);
  }
  if (argc == 2 && StringRef(argv[1]) == "--supports-tf32-mma")
    return vortexSupportsTf32Mma() ? 0 : 1;
  if (argc != 3) {
    errs() << "usage: kernelTranslator <input.bc> <output.bc> | --supports-tf32-mma\n";
    return 2;
  }
  llvm::Module *program = LoadModuleFromFilr(argv[1]);
  check_lifted_column_tmem(program);
  lower_lifted_shared_window(program);
  // stock Triton IR: PTX asm and newer NVVM intrinsics -> what every later pass reads (triton_ir.cpp), then lo-mma on schedule 2
  if (triton_cupbop_enabled()) {
    normalize_ptx_kernel_cc(program);
    lower_triton_input(program);
    program = run_triton_lo_mma(program);
  }
  // CUPBOP_LIFT_OPT: the lift optimisation sees the module as it was read; launch rewrites go to cupbop_launch_fix.txt
  program = run_lift_opt(program);
  lower_grid_workspace_registers(program);
  launch_fix_collect(program);

  std::ofstream fout;
  fout.open(PATH);

  // LLVM 20 clang: kernels carry the ptx_kernel calling convention (no "kernel" annotation)
  DBG_LOG("normalize_ptx_kernel_cc\n");
  normalize_ptx_kernel_cc(program);
  {
    // A module without any kernel entry (no nvvm.annotations "kernel" / ptx_kernel function) used to translate
    // into an ELF with an empty kernel table that only fails at launch. CuLifter's CPU-lifter output (kernel
    // `void K()` reading a thread_local const_mem image, ir/platform_porting/raw) is such a module.
    int nkern = 0;
    for (auto &F : *program)
      if (!F.isDeclaration() && isKernelFunction(program, &F)) ++nkern;
    if (nkern == 0) {
      fprintf(stderr, "kernelTranslator: error: %s has no kernel entry (no nvvm.annotations \"kernel\" or ptx_kernel "
                      "function); CuLifter CPU-lifter IR must be converted to NVVM form first\n", argv[1]);
      return 1;
    }
  }

  // Hopper/Ampere async PTX (mbarrier, TMA, bulk copy, elect, cluster registers; async_ptx.h): first, so that
  // lower_named_barriers and lower_cp_async only see what is left, and every later pass sees plain calls
  DBG_LOG("lower_async_ptx\n");
  inlineCudaAsyncHeaders(*program);
  // CUPBOP_TMA_DIRECT (default 0): an elected TMA pipeline in its direct DXA form (async_direct.h); what it does not
  // rewrite reaches lower_async_ptx unchanged
  lower_tma_direct(program);
  lower_async_ptx(program);
  // wide by-value parameters (CuLifter parameter structs) -> pointer to their consecutive launch slots
  pass_wide_kernel_args_by_slot(program);
  prepare_byval_args(program);  // by-value struct parameters -> their launch slots (CUPBOP_BYVAL_ARGS=0: off)
  // CuLifter's per-thread copy of the parameters (param_local): loads read the parameters (C plan; before every
  // schedule-specific pass, so the core mapping does not replicate the buffer per logical-warp slot)
  const bool lift_scalarize = lift_scalarize_wanted(program);   // asked while param_local, a mark of a lifted module, is there
  const bool lift_frame = lift_frame_wanted(program);           // CUPBOP_LIFT_FRAME, asked here for the same reason
  forward_param_buffer_copies(program);
  // __syncthreads_and / _or / _count (CuLifter: BAR.RED) -> barrier + shared-memory reduction
  lower_barrier_reductions(program);
  // ldmatrix / stmatrix inline asm (CuLifter LDSM / STSM) -> shuffle-based runtime helpers
  lower_ldmatrix_asm(program);
  lower_nvvm_rounding(program);
  shrink_lifter_local_mem(program);
  lower_redux_sync(program);
  lower_lanemask(program);
  cta_empty_exit(program); // CUPBOP_CTA_EMPTY (default off)
  dumpFile(program, "00_after_async_ptx.ll");

  DBG_LOG("lower_named_barriers\n");
  lower_named_barriers(program);
  // Vortex barrier numbers for the mbarriers, after the named barriers took theirs
  finalize_mbarrier_ids(program);
  DBG_LOG("drop_cta_membar_at_barriers\n");
  drop_cta_membar_at_barriers(program);

  // cp.async family (before init_block: replace_asm_call would drop the PTX asm).
  // The normal pass preserves CUDA completion groups for eligible DXA tiles and uses LSU copies elsewhere.
  // CUPBOP_CP_ASYNC_DXA=1: the old automatic cp.async -> DXA conversion first (an SGEMM-only prototype that
  // produces wrong code for other kernels: fixed coordinates, square tensors, per-thread smem destinations).
  if (const char *e = std::getenv("CUPBOP_CP_ASYNC_DXA"); e && std::atoi(e) != 0) {
    fprintf(stderr, "\n*** WARNING: CUPBOP_CP_ASYNC_DXA=1: automatic cp.async -> DXA conversion is an SGEMM-only "
                    "prototype.\n*** It assumes fixed tile coordinates (0 / blockIdx*TILE), square tensors and the "
                    "SGEMM argument order,\n*** and silently produces WRONG results for other kernels (e.g. "
                    "transpose). Use __vx_dxa_issue_* + descriptors instead.\n\n");
    DBG_LOG("replace_cp_async_dxa\n");
    replace_cp_async_with_dxa(program);
  }
  DBG_LOG("lower_cp_async\n");
  lower_cp_async(program);
  // DXA: !vx.dxa.desc metadata -> dxa_descriptors.txt; tag the DXA waits for the core-mapping pass
  emit_dxa_desc_sidecar(program);
  mark_dxa_waits(program);


  // Warp loops (core mapping, schedule 1) need reducible control flow. insert_sync places the
  // loop-boundary barriers with LoopInfo, which does not see an irreducible cycle, and the parallel
  // region before a barrier that such a cycle enters twice gets two entries and is left without a warp
  // loop: its code then runs once per hardware thread instead of once per logical thread. Lifted
  // software-pipelined SASS has these (cuBLAS ampere_sgemm_*: the main loop is entered both at its
  // head and in the middle), and under the core mapping with more than one logical warp per physical
  // warp every logical warp read warp 0's shared-memory addresses (batched_gemm s1, P < warps/CTA).
  // Make such functions reducible (node splitting through a guard block) and give the new loops
  // preheaders; reducible functions are left untouched.
  int irr_schedule = 2;
  if (char *env = std::getenv("VORTEX_SCHEDULE_FLAG")) irr_schedule = std::stoi(std::string(env));
  if (irr_schedule == 1 && !std::getenv("CUPBOP_S1_NO_FIXIRR")) {   // core mapping only; schedule 0 keeps its CI baseline
    // before init_block, so that the guard PHIs FixIrreducible creates are demoted with all the others
    PassBuilder IPB;
    LoopAnalysisManager ILAM; FunctionAnalysisManager FAM; CGSCCAnalysisManager ICGAM; ModuleAnalysisManager IMAM;
    IPB.registerModuleAnalyses(IMAM); IPB.registerFunctionAnalyses(FAM); IPB.registerLoopAnalyses(ILAM);
    IPB.registerCGSCCAnalyses(ICGAM); IPB.crossRegisterProxies(ILAM, FAM, ICGAM, IMAM);
    for (Function &F : *program) {
      if (F.isDeclaration()) continue;
      bool irreducible = false;
      std::vector<const CycleInfo::CycleT *> work;
      for (const auto *C : FAM.getResult<CycleAnalysis>(F).toplevel_cycles()) work.push_back(C);
      while (!work.empty() && !irreducible) {
        const auto *C = work.back(); work.pop_back();
        if (!C->isReducible()) irreducible = true;
        for (const auto *Child : C->children()) work.push_back(Child);
      }
      if (!irreducible) continue;
      bool has_switch = false;
      for (BasicBlock &BB : F) has_switch |= isa<SwitchInst>(BB.getTerminator());
      if (has_switch) FAM.invalidate(F, LowerSwitchPass().run(F, FAM));
      FAM.invalidate(F, FixIrreduciblePass().run(F, FAM));
      FAM.invalidate(F, LoopSimplifyPass().run(F, FAM));
      if (getVirtGeom().subpasses > 1 && isKernelFunction(program, &F))
        record_uniform_loop_selectors(F, FAM);
      fprintf(stderr, "[fixirr] %s: irreducible control flow made reducible (FixIrreducible%s + LoopSimplify)\n",
              F.getName().str().c_str(), has_switch ? " after LowerSwitch" : "");
    }
    VerifyModule(program);
  }

  // CUPBOP_SMEM_RESERVE_DROP (default 0): the lowest shared-memory byte each kernel can touch, for mem_share2local
  // (smem_reserve.cpp; nothing runs when the switch is off)
  analyze_smem_reserve(program);

  expand_hopper_fp64_mma(program);

  DBG_LOG("init_block\n");
  init_block(program, fout);
  dumpFile(program, "0_after_init_block.ll");

  // Create pass infrastructure
  PassBuilder PB;
  ModuleAnalysisManager MAM;
  FunctionAnalysisManager FAM;
  LoopAnalysisManager LAM;
  CGSCCAnalysisManager CGAM;

  PB.registerModuleAnalyses(MAM);
  PB.registerFunctionAnalyses(FAM);
  PB.registerLoopAnalyses(LAM);
  PB.registerCGSCCAnalyses(CGAM);
  PB.crossRegisterProxies(LAM, FAM, CGAM, MAM);

  ModulePassManager MPM;
  MapOpt warp_mapping = MAPPING_1TO1;
  if (char *env = std::getenv("VORTEX_SCHEDULE_FLAG")) {
    int schedule = std::stoi(std::string(env));
    if (schedule == 0) warp_mapping = MAPPING_FLAT;
    if (schedule == 1) warp_mapping = MAPPING_CORE;   // virt: lanes are hardware, warp ops stay native
  }
  MPM.addPass(ReplaceWarpLevelPrimitive(warp_mapping));
  MPM.run(*program, MAM);


  VerifyModule(program);
  insert_sync(program);
  dumpFile(program, "1_after_insert_sync.ll");

  VerifyModule(program);

  // Lower atomicrmw fadd (float atomic add) to CAS loop.
  // RISC-V has no float atomic add instruction.
  DBG_LOG("lower_atomicrmw_fadd\n");
  lower_atomicrmw_fadd(program);

  // Same uniform-void warp-reduce fastpath for i64 atomicrmw add — RV64
  // has native amoadd.d but cross-warp/cross-core contention on a single
  // global counter still serializes; collapsing 32 atomics to 1 per warp
  // is a big win for kernels like marchingCubes generatingTriangles.
  DBG_LOG("lower_atomicrmw_add_i64\n");
  lower_atomicrmw_add_i64(program);

  DBG_LOG("lower_cmpxchg_for_flat\n");
  lower_cmpxchg_for_flat(program);

  DBG_LOG("split_block_by_sync\n");
  split_block_by_sync(program);
  dumpFile(program, "2_after_split_sync.ll");

  // Pure FLAT shuffle regions are already bounded by a lane write/read sync.
  // At a conditional CTA exchange the nested warp-loop pass also needs the
  // branch-only predecessors created by the second split. Select per kernel
  // so an unrelated shuffle in the same module cannot affect its regions.
  if (warp_mapping == MAPPING_FLAT) {
    SmallPtrSet<Function *, 8> flatShuffleKernels;
    if (auto *exchange = program->getNamedGlobal("warp_shfl"))
      for (User *U : exchange->users())
        if (auto *I = dyn_cast<Instruction>(U))
          flatShuffleKernels.insert(I->getFunction());
    for (Function &F : *program) {
      if (!isKernelFunction(program, &F)) continue;
      if (!flatShuffleKernels.contains(&F) || F.hasFnAttribute("cupbop.flat-cta-exchange"))
        split_block_by_sync(&F);
      F.removeFnAttr("cupbop.flat-cta-exchange");
    }
  } else {
    split_block_by_sync(program);
  }

  DBG_LOG("insert_warp_loop\n");
  insert_warp_loop(program);
  dumpFile(program, "3_after_warp_loop.ll");

  VerifyModule(program);

  // core mapping: a DXA issue once per CTA, a DXA wait once per hardware warp (before the warp-loop
  // pass counter is localized by replace_built_in_function)
  DBG_LOG("virt_dxa_cta_once\n");
  virt_dxa_cta_once(program);

  DBG_LOG("replace_built_in_function\n");
  replace_built_in_function(program);
  if (char *env = std::getenv("VORTEX_SCHEDULE_FLAG")) {
    if (std::stoi(std::string(env)) == 1) mark_virt_lane_divergence(program); // virt: hardware lanes
  }
  dumpFile(program, "4_after_replace_builtin.ll");

  DBG_LOG("replace_wmma_intrinsics\n");
  replace_wmma_intrinsics(program);
  replace_nvvm_wmma_intrinsics(program);
  replace_nvvm_mma_intrinsics(program); // CuLifter-lifted HMMA (mma.sync intrinsics)
  dumpFile(program, "5_after_wmma.ll");

  VerifyModule(program);
  fout.flush(); // ensure kernel_meta.log is written before generate_wrapper reads it
  DBG_LOG("generate_wrapper\n");
  generate_wrapper(program);
  dumpFile(program, "6_after_generate_wrapper.ll");
  cta_loop_transform(program); // CUPBOP_CTA_LOOP (default off): one hardware CTA runs several CUDA blocks
  dumpFile(program, "6b_after_cta_loop.ll");

  simt_measure_blockdim(program); // CUPBOP_MEASURE_BLOCKDIM: measurement only
  simt_trip_version(program); // CUPBOP_TRIP_VERSION (default 0)
  DBG_LOG("performance_optimization\n");
  performance_optimization(program);
  dumpFile(program, "7_after_perf_opt.ll");
  simt_div_restore(program); // CUPBOP_DIV_RESTORE (default 0)
  simt_sqrt_restore(program); // CUPBOP_SQRT_RESTORE (default 0)
  simt_addr_carry(program); // CUPBOP_ADDR_CARRY (default 0)
  simt_trip_hoist(program); // CUPBOP_TRIP_HOIST (default 0)

  DBG_LOG("hoist_block_constant_loads\n");
  hoist_block_constant_loads(program);

  if (char *env = std::getenv("VORTEX_SCHEDULE_FLAG")) {
    if (std::stoi(std::string(env)) == 1) virt_ctx_to_scratch(program); // core mapping: context arrays -> scratch
  }
  {
    // large static allocas (a lifter's unbounded local_mem window) -> __frame_pool, 1:1 and core mapping
    int fs = 2;
    if (char *env = std::getenv("VORTEX_SCHEDULE_FLAG")) fs = std::stoi(std::string(env));
    if (fs == 1 || fs == 2) frame_alloca_to_scratch(program);
  }

  fast_entry_csr_runtime_calls(program); // CUPBOP_FAST_ENTRY: __vx_warps_per_group() -> CTA-size CSR (tool.cpp)

  VerifyModule(program);

  // Run LoopSimplify to ensure all loops have preheaders.
  // Multi-entry PRs can create warp loops with side entries that
  // bypass the preheader, causing VortexBranchDivergence to crash.
  {
    llvm::legacy::PassManager Passes;
    const PassInfo *PI = PassRegistry::getPassRegistry()->getPassInfo(StringRef("loop-simplify"));
    if (PI) Passes.add(PI->createPass());
    Passes.run(*program);
  }

  fold_bitreverse_i1(program); // after the -O3 of performance_optimization, which creates them
  scalarize_i1_vector_bitcasts(program); // after that -O3 too (lifted_ir.cpp)
  if (lift_scalarize) scalarize_lifted_vectors(program); // CUPBOP_LIFT_SCALARIZE (default 0): the vector loads that -O3 left in a lifted module (lifted_ir.cpp)
  fuse_wmma_k16_pairs(program); // CUPBOP_WMMA_FUSE: two CUDA wmma k16 steps -> one k32 TCU op (tool.cpp)
  fuse_mx_scale_copies(program);
  merge_adjacent_barriers(program); // CUPBOP_BAR_MERGE: back-to-back CTA barriers (tool.cpp)
  inline_vx_barrier_calls(program); // CUPBOP_BAR_INLINE: vx_barrier calls -> the instruction (tool.cpp)
  protect_dxa_operand_registers(program); // x30 / x31 hold nothing across a TMA copy (uniform_branch.cpp)
  sign_extend_kernel_args(program); // CUPBOP_ARG_SIGNEXT (uniform_branch.cpp)
  mark_uniform_branches(program); // CUPBOP_UNIFORM_BR: uniform branches get llvm.riscv.vx.uniform (uniform_branch.cpp)
  annotate_kernel_abi(program); // CUPBOP_KABI (default on): kernel calling convention, cupbop_kabi.txt
  fast_entry_finalize_wrapper(program); // CUPBOP_FAST_ENTRY: kernel_main stores only what the module reads
  cta_loop_finalize_wrapper(); // CUPBOP_CTA_LOOP: kernel_main takes the wrapper with the loop
  describe_dyn_stack(program); // CUPBOP_SP_SKEW: launch-time bounds of run-time sized stack arrays, cupbop_dyn_stack.txt
  if (lift_frame) shrink_lifted_frame(program); // CUPBOP_LIFT_FRAME (default 0): last, nothing re-optimises behind it (lifted_ir.cpp)
  launch_fix_collect(program); // before the module is written: kernel.bc does not carry the marks
  DumpModule(program, argv[2]);
  launch_fix_write();

  fout.close();

  return 0;
}
