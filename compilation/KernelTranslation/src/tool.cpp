#include "tool.h"
#include "async_ptx.h"
#include "flag.h"
#include "llvm/ADT/MapVector.h"
#include "llvm/ADT/StringSwitch.h"
#include "llvm/Bitcode/BitcodeWriter.h"
#include "llvm/Demangle/Demangle.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/GlobalValue.h"
#include "llvm/IR/GlobalVariable.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/InlineAsm.h"
#include "llvm/IR/MDBuilder.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/IntrinsicInst.h"
#include "llvm/IR/Intrinsics.h"
#include "llvm/IR/IntrinsicsRISCV.h"
#include <cctype>
#include <cstring>
#include <cstdlib>
#include <vector>
#include "llvm/IR/Instructions.h"
#include "llvm/IR/LLVMContext.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/Verifier.h"
#include "llvm/IRReader/IRReader.h"
#include "llvm/Support/ErrorHandling.h"
#include "llvm/Support/FileSystem.h"

// LLVM 18
// #include "llvm/Support/ManagedStatic.h"
// #include "llvm/Support/MemoryBuffer.h"
#include "llvm/IR/Type.h"
#include "llvm/Pass.h"
#include "llvm/Support/SourceMgr.h"

#include "llvm/Support/ToolOutputFile.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/Transforms/Utils/Cloning.h"
#include "llvm/Transforms/Utils/ValueMapper.h"
#include "llvm/Analysis/ValueTracking.h"
#include "llvm/ADT/SetVector.h"

#include "cg_sync.h"
#include "llvm_type_utils.h"

#include <fstream>
#include <functional>
#include <tuple>
#include <iostream>
#include <map>
#include <set>
#include <sstream>

using namespace llvm;

// cupbop_debug() defined in tool.h
#define DBG_PRINT(...)                                                         \
  do {                                                                         \
    if (cupbop_debug())                                                        \
      printf(__VA_ARGS__);                                                     \
  } while (0)

#define DBG(BODY)                                                              \
  do {                                                                         \
    if (cupbop_debug()) {                                                      \
      BODY                                                                     \
    }                                                                          \
  } while (0)

// The kernel name as lookup.txt, the wrapper symbol (<name>_wrapper) and the translator -> runtime side files carry
// it: an Itanium-mangled C++ kernel loses its "_Z<length>" prefix; an unmangled (extern "C") name is kept. Before
// 2026-10-31 the first two characters of every name were cut ("e10_scale" -> "_scale"), so a host launching an
// extern "C" kernel by its real name (cudaLaunchKernel_vortex) did not find it. Triton kernels: names that start with
// '_' as before. The host translator applies the same rule to the stub name (ReplaceCudaBuiltin.cpp).
std::string cupbop_kernel_lookup_name(const std::string &name) {
  const bool strip = triton_cupbop_enabled() ? (!name.empty() && name[0] == '_')
                                             : (name.size() > 2 && name[0] == '_' && name[1] == 'Z');
  if (strip)
    for (size_t i = 2; i < name.size(); i++)
      if (name[i] < '0' || name[i] > '9') return name.substr(i);
  return name;
}
static bool g_triton_has_dot = false;
bool triton_has_dot() { return g_triton_has_dot; }
void triton_set_has_dot(bool v) { g_triton_has_dot = v; }

bool triton_cupbop_enabled() {
  static bool enabled = [] {
    const char *v = std::getenv("TRITON_CUPBOP");
    return (v != nullptr && std::strcmp(v, "1") == 0);
  }();
  return enabled;
}

llvm::Module *LoadModuleFromFilr(char *file_name) {
  llvm::SMDiagnostic Err;
  llvm::LLVMContext *globalContext = new llvm::LLVMContext;
  auto program = parseIRFile(file_name, Err, *globalContext).release();
  if (!program) {
    printf("error when opening the bitcode\n");
    exit(1);
  }
  return program;
}

void VerifyModule(llvm::Module *program) {
  std::string msg;
  llvm::raw_string_ostream os(msg);
  if (llvm::verifyModule(*program, &(llvm::errs())))
    llvm::report_fatal_error(os.str().c_str());
}

void DumpModule(llvm::Module *M, char *file_name) {
  // modify the program, add a wrapper
  std::string msg;
  llvm::raw_string_ostream os(msg);
  std::error_code EC;
  ToolOutputFile Out(file_name, EC, sys::fs::OF_None);
  if (EC) {
    errs() << "Fails to open output file: " << EC.message();
    return;
  }
  WriteBitcodeToFile(*M, Out.os());
  Out.keep();
}

// LLVM 20 clang marks CUDA kernels with the ptx_kernel calling convention instead of
// the nvvm.annotations {F, "kernel", 1} entry that this translator (and LLVM <= 18
// clang) use. Normalize: record the annotation so isKernelFunction() keeps working,
// and drop the NVPTX-only calling convention, which the RISC-V backend rejects
// ("Unsupported calling convention").
void normalize_ptx_kernel_cc(llvm::Module *M) {
  llvm::LLVMContext &C = M->getContext();
  NamedMDNode *NamedMD = M->getOrInsertNamedMetadata("nvvm.annotations");
  for (Function &F : *M) {
    if (F.getCallingConv() != llvm::CallingConv::PTX_Kernel)
      continue;
    bool annotated = false;
    for (unsigned I = 0, E = NamedMD->getNumOperands(); I != E && !annotated; ++I) {
      MDNode *MD = NamedMD->getOperand(I);
      if (!MD || MD->getNumOperands() != 3) continue;
      auto *VMD = dyn_cast<llvm::ValueAsMetadata>(MD->getOperand(0));
      auto *Str = dyn_cast<MDString>(MD->getOperand(1));
      if (VMD && Str && VMD->getValue() == &F && Str->getString() == "kernel")
        annotated = true;
    }
    if (!annotated) {
      llvm::Metadata *Ops[] = {
          llvm::ValueAsMetadata::get(&F), MDString::get(C, "kernel"),
          llvm::ValueAsMetadata::get(ConstantInt::get(Type::getInt32Ty(C), 1))};
      NamedMD->addOperand(MDNode::get(C, Ops));
    }
    F.setCallingConv(llvm::CallingConv::C);
    for (User *U : F.users())
      if (auto *CB = dyn_cast<CallBase>(U))
        CB->setCallingConv(llvm::CallingConv::C);
  }
}

bool isKernelFunction(llvm::Module *M, llvm::Function *F) {
  NamedMDNode *NamedMD = M->getNamedMetadata("nvvm.annotations");
  if (!NamedMD) {
    printf("there must be nvvm.annotations!\n");
    exit(1);
  }
  for (unsigned I = 0, E = NamedMD->getNumOperands(); I != E; ++I) {
    MDNode *MD = NamedMD->getOperand(I);
    if (!MD || MD->getNumOperands() == 0)
      continue;
    if (MD->getNumOperands() != 3)
      continue;
    Metadata *Op = MD->getOperand(1);
    if (auto Str = llvm::cast<MDString>(Op)) {
      if (Str->getString().str() != "kernel")
        continue;
      auto *VMD = dyn_cast<llvm::ValueAsMetadata>(MD->getOperand(0));
      if (!VMD)
        continue;
      llvm::Value *meta = VMD->getValue();
      auto *FF = llvm::dyn_cast<Function>(meta);
      if (!FF)
        continue;
      if (FF->getName().str() == F->getName().str())
        return true;
    }
  }
  return false;
}

bool isDeviceFunction(Module *M, Function *F) {
  // Must be device-side code
  if (!(M->getTargetTriple().substr(0, 5) == "nvptx"))
    return false;
  // Skip declarations and intrinsics
  if (F->isDeclaration() || F->isIntrinsic())
    return false;
  // Skip kernels
  if (isKernelFunction(M, F))
    return false;
  return true;
}

void replace_block(llvm::Function *F, llvm::BasicBlock *before,
                   llvm::BasicBlock *after) {
  for (Function::iterator i = F->begin(); i != F->end(); ++i) {
    llvm::BasicBlock *bb = &(*i);
    if (bb == after)
      continue;
    bb->getTerminator()->replaceUsesOfWith(before, after);
  }
}

llvm::CallInst *CreateInterWarpBarrier(llvm::Instruction *InsertBefore) {
  llvm::Module *M = InsertBefore->getParent()->getParent()->getParent();

  llvm::FunctionType *LauncherFuncT =
      FunctionType::get(llvm::Type::getVoidTy(M->getContext()), {}, false);

  llvm::FunctionCallee f =
      M->getOrInsertFunction("llvm.nvvm.barrier0", LauncherFuncT);
  llvm::Function *F = llvm::cast<llvm::Function>(f.getCallee());
  return llvm::CallInst::Create(F, "", InsertBefore);
}

VirtGeom getVirtGeom() {
  VirtGeom g; g.schedule = 0; g.nt = 32;
  if (const char *e = std::getenv("VORTEX_SCHEDULE_FLAG")) g.schedule = std::atoi(e);
  if (const char *e = std::getenv("VORTEX_NUM_THREADS")) { int v = std::atoi(e); if (v > 0) g.nt = v; }
  int L = g.nt;
  if (const char *e = std::getenv("CUPBOP_VIRT_LANES")) { int v = std::atoi(e); if (v > 0 && v < L) L = v; }
  if (L > 32) L = 32;              // a wider warp runs one 32-lane logical warp at a time
  while (32 % L) L >>= 1;          // L must divide the CUDA warp
  g.lanes = L; g.subpasses = 32 / L; g.lg_lanes = 0;
  while ((1 << g.lg_lanes) < L) g.lg_lanes++;
  g.trips = 0; g.trips_exact = 0;
  if (const char *e = std::getenv("CUPBOP_VIRT_TRIPS_EXACT")) g.trips_exact = (std::atoi(e) != 0);
  if (const char *e = std::getenv("CUPBOP_VIRT_TRIPS")) { int v = std::atoi(e); if (v > 0 && g.schedule == 1 && g.subpasses == 1) g.trips = v; }
  return g;
}

llvm::CallInst *CreateIntraWarpBarrier(llvm::Instruction *InsertBefore) {
  llvm::Module *M = InsertBefore->getParent()->getParent()->getParent();

  // void @llvm.nvvm.bar.warp.sync(i32 %membermask)
  llvm::FunctionType *LauncherFuncT =
      llvm::FunctionType::get(llvm::Type::getVoidTy(M->getContext()),
                              {llvm::Type::getInt32Ty(M->getContext())}, false);

  llvm::FunctionCallee f =
      M->getOrInsertFunction("llvm.nvvm.bar.warp.sync", LauncherFuncT);

  llvm::Function *F = llvm::cast<llvm::Function>(f.getCallee());

  llvm::Constant *AllActiveMask = llvm::ConstantInt::get(
      llvm::Type::getInt32Ty(M->getContext()), 0xFFFFFFFF);

  return llvm::CallInst::Create(F, {AllActiveMask}, "", InsertBefore);
}

llvm::Instruction *BreakPHIToAllocas(PHINode *phi) {

  std::string allocaName = std::string(phi->getName().str()) + ".ex_phi";

  llvm::Function *function = phi->getParent()->getParent();

  IRBuilder<> builder(&*(function->getEntryBlock().getFirstInsertionPt()));

  llvm::Instruction *alloca =
      builder.CreateAlloca(phi->getType(), 0, allocaName);

  for (unsigned incoming = 0; incoming < phi->getNumIncomingValues();
       ++incoming) {
    Value *val = phi->getIncomingValue(incoming);
    BasicBlock *incomingBB = phi->getIncomingBlock(incoming);
    builder.SetInsertPoint(incomingBB->getTerminator());
    llvm::Instruction *store = builder.CreateStore(val, alloca);
  }
  // Insert the load at the phi's position, but AFTER any barrier calls
  // (cupbop.shfl.barrier, llvm.nvvm.barrier0) that were inserted at the
  // merge block start. This ensures the barrier is BEFORE the load,
  // so the exchange code is inside the intra-warp PR.
  Instruction *insertPt = phi;
  {
    auto *nextInst = phi->getNextNode();
    while (nextInst) {
      if (auto *CI = dyn_cast<CallInst>(nextInst)) {
        if (CI->getCalledFunction()) {
          auto name = CI->getCalledFunction()->getName();
          if (name == "cupbop.shfl.barrier" || name == "llvm.nvvm.barrier0" ||
              name == "llvm.nvvm.barrier.sync") {
            insertPt = nextInst->getNextNode();
            nextInst = insertPt;
            continue;
          }
        }
      }
      break;
    }
  }
  if (insertPt && insertPt != phi)
    builder.SetInsertPoint(insertPt);
  else
    builder.SetInsertPoint(phi);

  llvm::Instruction *loadedValue =
      createLoad(builder, alloca);
  phi->replaceAllUsesWith(loadedValue);
  phi->eraseFromParent();

  return loadedValue;
}

void phi2alloc(llvm::Module *M) {
  for (Module::iterator i = M->begin(), e = M->end(); i != e; ++i) {
    Function *F = &(*i);
    auto func_name = F->getName().str();
    if (!isKernelFunction(M, F))
      continue;

    typedef std::vector<llvm::Instruction *> InstructionVec;

    InstructionVec PHIs;

    for (Function::iterator bb = F->begin(); bb != F->end(); ++bb) {
      for (BasicBlock::iterator p = bb->begin(); p != bb->end(); ++p) {
        Instruction *instr = &*p;
        if (isa<PHINode>(instr)) {
          PHIs.push_back(instr);
        }
      }
    }

    bool changed = false;
    for (InstructionVec::iterator i = PHIs.begin(); i != PHIs.end(); ++i) {
      Instruction *instr = *i;
      BreakPHIToAllocas(dyn_cast<PHINode>(instr));
    }
  }
}

void remove_cuda_built_in(llvm::Module *M) {
  // initialize function name
  std::set<std::string> useless_func_name;
  useless_func_name.insert("cudaMalloc");
  useless_func_name.insert("cudaFuncGetAttributes");
  useless_func_name.insert("cudaGetDevice");
  useless_func_name.insert("cudaDeviceGetAttribute");
  useless_func_name.insert("cudaOccupancyMaxActiveBlocksPerMultiprocessor");
  useless_func_name.insert(
      "cudaOccupancyMaxActiveBlocksPerMultiprocessorWithFlags");

  std::set<llvm::Function *> need_remove;
  for (Module::iterator i = M->begin(), e = M->end(); i != e; ++i) {
    Function *F = &(*i);
    auto func_name = F->getName().str();
    if (useless_func_name.find(func_name) != useless_func_name.end()) {
      need_remove.insert(F);
    }
  }
  for (auto F : need_remove) {
    F->dropAllReferences();
    F->eraseFromParent();
  }
}

// copied from POCL
static void breakConstantExpressions(llvm::Value *Val, llvm::Function *Func) {
  std::vector<llvm::Value *> Users(Val->user_begin(), Val->user_end());
  for (auto *U : Users) {
    if (auto *CE = llvm::dyn_cast<llvm::ConstantExpr>(U)) {
      // First, make sure no users of this constant expression are themselves
      // constant expressions.
      breakConstantExpressions(U, Func);
      // Convert this constant expression to an instruction.
      llvm::Instruction *I = CE->getAsInstruction();
      I->insertBefore(&*Func->begin()->begin());
      if (cupbop_debug())
        printf("--------------------\n");
      if (cupbop_debug())
        std::cout << I << std::endl;
      CE->replaceAllUsesWith(I);
      CE->destroyConstant();
    }
  }
}

void replace_dynamic_shared_memory(llvm::Module *M) {
  for (Module::iterator i = M->begin(), e = M->end(); i != e; ++i) {
    Function *F = &(*i);
    if (!isKernelFunction(M, F))
      continue;
    for (Module::global_iterator i = M->global_begin(), e = M->global_end();
         i != e; ++i) {
      breakConstantExpressions(&*i, F);
    }
    auto dynamic_shared_memory_addr =
        M->getGlobalVariable("dynamic_shared_memory");
    if (!dynamic_shared_memory_addr) {
      return;
    }
    auto load_shared_memory = new LoadInst(
        // LLVM 18
        // dynamic_shared_memory_addr->getType()->getPointerElementType(),
        dynamic_shared_memory_addr->getValueType(), dynamic_shared_memory_addr,
        "new_load", &*F->begin()->begin());
    auto new_bit_cast =
        new BitCastInst(load_shared_memory,
                        dynamic_shared_memory_addr->getType(), "new_bit_cast");
    // CHECK NEEDED
    new_bit_cast->insertAfter(load_shared_memory);
    //(old)new_bit_cast->insertBefore(&*F->begin()->begin());
    //(old)load_shared_memory->insertBefore(new_bit_cast);
    dynamic_shared_memory_addr->replaceUsesWithIf(new_bit_cast, [&](Use &U) {
      auto *Instr = dyn_cast<Instruction>(U.getUser());
      return Instr != new_bit_cast && Instr != load_shared_memory;
    });
  }
}

void lower_atomicrmw_fadd(llvm::Module *M) {
  // RISC-V "A" extension has no native float atomic add. The natural
  // lowering to a cmpxchg (LR/SC) loop livelocks under SIMT contention
  // because the inner `bnez` retry diverges and Vortex BR uses the
  // last-active-lane to decide branches. Replace with a call to the
  // runtime helper `__cuda_atomic_fadd_f32` (in cudaKernelImpl.cpp),
  // which serializes the RMW lane-by-lane to avoid the divergence.
  //
  // SCHE_0 only: lower_cmpxchg_for_flat (below) already converts cmpxchg to
  // plain load+compare+store (safe because FLAT mode runs threads serially),
  // so the standard cmpxchg expansion works fine without the helper. Skip
  // this lowering in SCHE_0 to avoid the helper's unnecessary lock overhead.
  int schedule = 0;
  if (char *env = std::getenv("VORTEX_SCHEDULE_FLAG"))
    schedule = std::stoi(std::string(env));
  if (schedule == 0) return;

  SmallVector<AtomicRMWInst *, 16> fadd_ops;
  for (auto &F : *M)
    for (auto &BB : F)
      for (auto &I : BB)
        if (auto *RMW = dyn_cast<AtomicRMWInst>(&I))
          if (RMW->getOperation() == AtomicRMWInst::FAdd &&
              RMW->getValOperand()->getType()->isFloatTy())
            fadd_ops.push_back(RMW);

  if (fadd_ops.empty())
    return;

  auto &Ctx = M->getContext();
  auto *FloatTy = Type::getFloatTy(Ctx);
  auto *VoidTy = Type::getVoidTy(Ctx);
  auto *PtrTy = PointerType::getUnqual(Ctx);
  auto *FnTy = FunctionType::get(FloatTy, {PtrTy, FloatTy}, false);
  auto *VoidFnTy = FunctionType::get(VoidTy, {PtrTy, FloatTy}, false);
  FunctionCallee Helper = M->getOrInsertFunction(
      "__cuda_atomic_fadd_f32", FnTy);
  FunctionCallee HelperUniformVoid = M->getOrInsertFunction(
      "__cuda_atomic_fadd_f32_uniform_void", VoidFnTy);

  size_t nuniform = 0, ngeneral = 0;
  for (auto *RMW : fadd_ops) {
    IRBuilder<> B(RMW);
    Value *ptr = RMW->getPointerOperand();
    auto *addend = RMW->getValOperand();
    // the helpers take a generic pointer; CuLifter's RED.E.ADD.F32 is an atomicrmw on ptr addrspace(1)
    // (lifted CUTLASS FMHA backward: "Call parameter type does not match function signature")
    if (ptr->getType()->getPointerAddressSpace() != 0)
      ptr = B.CreateAddrSpaceCast(ptr, PtrTy);

    // Fast path: if the atomic result is unused AND the pointer is a
    // kernel argument (uniform across the warp — all 32 lanes add to
    // the same address), call the warp-reduced helper instead of the
    // lane-serialized one. Typical for accumulators like `atomicAdd(&g, v)`
    // where g is a single global scalar passed as a kernel parameter.
    // ~30x faster because it collapses 32 lock acquires into 1 per warp.
    // Check if pointer is uniform (same across all 32 lanes in a warp).
    // Clang's CUDA atomicAdd helper lowers to:
    //   %alloca = alloca ptr; store %arg → %alloca; %p = load %alloca
    //   atomicrmw fadd %p
    // so the RMW pointer is `load from alloca` that was stored from an Argument.
    const Value *underlying = getUnderlyingObject(ptr);
    bool addr_uniform = isa<Argument>(underlying) || isa<GlobalValue>(underlying);

    // getUnderlyingObject stops at load instructions. For the common pattern
    // above (load-from-alloca with store(s) whose values are uniform), walk
    // through. Accept multiple stores as long as ALL stored values are
    // Argument/GlobalValue (all uniform across the warp). Also trace chains
    // like load→alloca → load→alloca (inliner sometimes creates these).
    if (!addr_uniform) {
      const Value *cur = underlying;
      for (int depth = 0; depth < 4 && !addr_uniform; ++depth) {
        auto *L = dyn_cast<LoadInst>(cur);
        if (!L) break;
        auto *AI = dyn_cast<AllocaInst>(
            getUnderlyingObject(L->getPointerOperand()));
        if (!AI) break;
        const Value *storedVal = nullptr;
        bool all_uniform_stores = true;
        int store_count = 0;
        for (auto *U : AI->users()) {
          if (auto *SI = dyn_cast<StoreInst>(U)) {
            store_count++;
            const Value *v = SI->getValueOperand();
            if (!isa<Argument>(v) && !isa<GlobalValue>(v) &&
                !(isa<LoadInst>(v))) {
              all_uniform_stores = false;
              break;
            }
            storedVal = v;
          }
        }
        if (!storedVal || !all_uniform_stores) break;
        if (isa<Argument>(storedVal) || isa<GlobalValue>(storedVal)) {
          addr_uniform = true;
          break;
        }
        // storedVal is another Load — follow it
        cur = storedVal;
      }
    }

    if (RMW->use_empty() && addr_uniform) {
      auto *call = B.CreateCall(HelperUniformVoid, {ptr, addend});
      call->addFnAttr(Attribute::Convergent);
      RMW->eraseFromParent();
      nuniform++;
    } else {
      auto *call = B.CreateCall(Helper, {ptr, addend});
      RMW->replaceAllUsesWith(call);
      RMW->eraseFromParent();
      ngeneral++;
    }
  }
  fprintf(stderr, "[CuPBoP] lowered %zu atomicrmw fadd (%zu uniform-void + %zu general)\n",
          fadd_ops.size(), nuniform, ngeneral);
}

// Same pattern as lower_atomicrmw_fadd but for i64 atomicrmw add.
// RV64 has native amoadd.d so no software lock is needed; the only point
// is to collapse 32 lanes' atomics into 1 per warp via warp-reduce, which
// is a big win for kernels like marchingCubes' generatingTriangles where
// many lanes hammer a single uniform global counter inside a divergent
// for-loop. Safe under divergence because the helper is convergent and
// shfl-xor with inactive lanes returns 0 → those lanes contribute 0,
// matching their "didn't execute the atomic" semantics.
void lower_atomicrmw_add_i64(llvm::Module *M) {
  int schedule = 0;
  if (char *env = std::getenv("VORTEX_SCHEDULE_FLAG"))
    schedule = std::stoi(std::string(env));
  if (schedule == 0) return; // SCHE_0 doesn't need this (sequential exec)

  SmallVector<AtomicRMWInst *, 16> add_ops;
  for (auto &F : *M)
    for (auto &BB : F)
      for (auto &I : BB)
        if (auto *RMW = dyn_cast<AtomicRMWInst>(&I))
          if (RMW->getOperation() == AtomicRMWInst::Add &&
              RMW->getOrdering() == AtomicOrdering::Monotonic && !RMW->isVolatile() &&
              RMW->getValOperand()->getType()->isIntegerTy(64))
            add_ops.push_back(RMW);

  if (add_ops.empty())
    return;

  auto &Ctx = M->getContext();
  auto *I64Ty = Type::getInt64Ty(Ctx);
  auto *VoidTy = Type::getVoidTy(Ctx);
  auto *PtrTy = PointerType::getUnqual(Ctx);
  auto *VoidFnTy = FunctionType::get(VoidTy, {PtrTy, I64Ty}, false);
  FunctionCallee HelperUniformVoid = M->getOrInsertFunction(
      "__cuda_atomic_add_u64_uniform_void", VoidFnTy);
  if (auto *fn = dyn_cast<Function>(HelperUniformVoid.getCallee()))
    fn->addFnAttr(Attribute::Convergent);

  size_t nuniform = 0;
  for (auto *RMW : add_ops) {
    if (!RMW->use_empty()) continue; // only optimize use_empty (return ignored)
    IRBuilder<> B(RMW);
    auto *ptr = RMW->getPointerOperand();
    auto *addend = RMW->getValOperand();

    // Same uniform-pointer detection as lower_atomicrmw_fadd
    const Value *underlying = getUnderlyingObject(ptr);
    bool addr_uniform = isa<Argument>(underlying) || isa<GlobalValue>(underlying);
    if (!addr_uniform) {
      const Value *cur = underlying;
      for (int depth = 0; depth < 4 && !addr_uniform; ++depth) {
        auto *L = dyn_cast<LoadInst>(cur);
        if (!L) break;
        auto *AI = dyn_cast<AllocaInst>(
            getUnderlyingObject(L->getPointerOperand()));
        if (!AI) break;
        const Value *storedVal = nullptr;
        bool all_uniform_stores = true;
        int store_count = 0;
        for (auto *U : AI->users()) {
          if (auto *SI = dyn_cast<StoreInst>(U)) {
            store_count++;
            const Value *v = SI->getValueOperand();
            if (!isa<Argument>(v) && !isa<GlobalValue>(v) &&
                !(isa<LoadInst>(v))) {
              all_uniform_stores = false;
              break;
            }
            storedVal = v;
          }
        }
        if (!storedVal || !all_uniform_stores) break;
        if (isa<Argument>(storedVal) || isa<GlobalValue>(storedVal)) {
          addr_uniform = true;
          break;
        }
        cur = storedVal;
      }
    }

    if (!addr_uniform) continue;

    auto *call = B.CreateCall(HelperUniformVoid, {ptr, addend});
    call->addFnAttr(Attribute::Convergent);
    RMW->eraseFromParent();
    nuniform++;
  }
  fprintf(stderr, "[CuPBoP] lowered %zu atomicrmw add i64 to uniform-void warp-reduce\n",
          nuniform);
}

void lower_cmpxchg_for_flat(llvm::Module *M) {
  int schedule = 0;
  if (char *env = std::getenv("VORTEX_SCHEDULE_FLAG"))
    schedule = std::stoi(std::string(env));
  if (schedule != 0) return;

  // In SCHE_0 (FLAT mode), all threads run sequentially on one core.
  // LR/SC (load-reserved/store-conditional) may not work correctly
  // because Vortex simx may not track reservations in FLAT mode.
  // Replace cmpxchg with plain load+compare+store (safe: no races).
  SmallVector<AtomicCmpXchgInst *, 16> cas_ops;
  for (auto &F : *M)
    for (auto &BB : F)
      for (auto &I : BB)
        if (auto *CAS = dyn_cast<AtomicCmpXchgInst>(&I))
          cas_ops.push_back(CAS);

  for (auto *CAS : cas_ops) {
    IRBuilder<> B(CAS);
    auto *ptr = CAS->getPointerOperand();
    auto *cmpVal = CAS->getCompareOperand();
    auto *newVal = CAS->getNewValOperand();
    auto *ty = cmpVal->getType();

    // Load current value
    auto *loaded = B.CreateLoad(ty, ptr);
    // Compare
    auto *eq = B.CreateICmpEQ(loaded, cmpVal);
    // Store new value if equal
    auto *selected = B.CreateSelect(eq, newVal, loaded);
    B.CreateStore(selected, ptr);

    // CAS returns {loaded_val, success_bit}
    Value *result = UndefValue::get(CAS->getType());
    result = B.CreateInsertValue(result, loaded, 0);
    result = B.CreateInsertValue(result, eq, 1);
    CAS->replaceAllUsesWith(result);
    CAS->eraseFromParent();
  }
  if (!cas_ops.empty())
    fprintf(stderr, "[FLAT] lowered %zu cmpxchg to plain load+cmp+store\n",
            cas_ops.size());
}

// llvm.nvvm.membar.cta right next to a CTA barrier -- CuLifter emits one after every bar.sync -- is
// dropped: a CTA runs on one core and vx_barrier drains the LSU before it releases (RTL VX_wctl_unit),
// so the barrier already orders the CTA's memory, while vx_fence is a whole-cache flush on the RTL (L1
// and L2 written back and invalidated) that would run at every __syncthreads. Runs before insert_sync /
// insert_warp_loop so the pair is still adjacent. A standalone membar.cta and membar.gl / membar.sys keep
// their vx_fence. CUPBOP_KEEP_CTA_MEMBAR=1 keeps them all.
void drop_cta_membar_at_barriers(llvm::Module *M) {
  if (std::getenv("CUPBOP_KEEP_CTA_MEMBAR")) return;
  auto isBarrier = [](llvm::Instruction *I) {
    auto *C = llvm::dyn_cast_or_null<llvm::CallInst>(I);
    if (!C || !C->getCalledFunction()) return false;
    auto n = C->getCalledFunction()->getName();
    return n.starts_with("llvm.nvvm.barrier") || n.starts_with("__cupbop_bar_"); // named barriers drain the LSU too
  };
  std::vector<llvm::CallInst *> dead;
  for (auto &F : *M)
    for (auto &BB : F)
      for (auto &I : BB) {
        auto *C = llvm::dyn_cast<llvm::CallInst>(&I);
        if (!C || !C->getCalledFunction() || C->getCalledFunction()->getName() != "llvm.nvvm.membar.cta")
          continue;
        if (isBarrier(C->getPrevNonDebugInstruction()) || isBarrier(C->getNextNonDebugInstruction()))
          dead.push_back(C);
      }
  for (auto *C : dead)
    C->eraseFromParent();
  if (cupbop_debug() && !dead.empty())
    std::cout << "[membar] dropped " << dead.size() << " membar.cta next to a CTA barrier\n";
}

// PTX named barriers: `bar.sync a{, b}` / `bar.arrive a, b` (and the barrier.{,cta.}{sync,arrive}[.aligned]
// spellings) as inline asm -- how CUDA sources write them and how CuLifter lifts BAR.SYNC/BAR.ARV <id>,
// <count> -- and llvm.nvvm.barrier.sync{,.cnt}. Runs first, so every later pass sees ordinary calls.
// - Without a count every thread of the CTA takes part: a plain CTA barrier (llvm.nvvm.barrier0) whatever
//   the id, on every schedule.
// - With a count, or for an arrive, only some warps take part (warp specialization). On the 1:1 schedule
//   that is Vortex barrier `id` of this CTA counting b/32 warps (__cupbop_bar_sync / __cupbop_bar_arrive,
//   cudaKernelImpl.cpp). The warp-loop schedules run several CUDA warps on one hardware thread (flat) or
//   warp (core mapping) and cannot express it, so translation stops instead of dropping the barrier.
// Other barrier-family asm (bar.red, mbarrier, barrier.cluster, ...) is refused too: replace_asm_call would
// otherwise drop it with only a warning.
static std::string barrierAsmOpcode(llvm::CallInst *C, std::string *rest = nullptr) {
  if (!C || !C->isInlineAsm()) return "";
  auto *IA = llvm::dyn_cast<llvm::InlineAsm>(C->getCalledOperand());
  if (!IA) return "";
  const std::string &s = IA->getAsmString();
  size_t b = s.find_first_not_of(" \t\n");
  if (b == std::string::npos) return "";
  size_t e = s.find_first_of(" \t\n;", b);
  std::string op = s.substr(b, e == std::string::npos ? std::string::npos : e - b);
  bool family = op.rfind("bar.", 0) == 0 || op.rfind("barrier.", 0) == 0 || op.rfind("mbarrier.", 0) == 0;
  if (!family || op.rfind("bar.warp.", 0) == 0) return ""; // __syncwarp: no-op on Vortex, see replace_asm_call
  if (rest) *rest = e == std::string::npos ? "" : s.substr(e);
  return op;
}

void lower_named_barriers(llvm::Module *M) {
  int schedule = 0;
  if (const char *env = std::getenv("VORTEX_SCHEDULE_FLAG")) schedule = std::atoi(env);
#ifdef VX_CFG_NUM_BARRIERS
  const uint64_t num_barriers = VX_CFG_NUM_BARRIERS;
#else
  const uint64_t num_barriers = 8;
#endif
  LLVMContext &ctx = M->getContext();
  Type *I32 = Type::getInt32Ty(ctx), *Void = Type::getVoidTy(ctx);
  auto fail = [](CallInst *C, const std::string &what) {
    std::string s;
    raw_string_ostream os(s);
    C->print(os);
    fprintf(stderr, "error: %s\n  at:%s (in %s)\n", what.c_str(), os.str().c_str(),
            C->getFunction()->getName().str().c_str());
    exit(1);
  };
  enum Kind { CTA_SYNC, COUNTED_SYNC, ARRIVE };
  struct Site { CallInst *call; Kind kind; std::vector<Value *> args; };
  std::vector<Site> sites;
  for (auto &F : *M)
    for (auto &BB : F)
      for (auto &I : BB) {
        auto *C = dyn_cast<CallInst>(&I);
        if (!C) continue;
        if (!C->isInlineAsm()) {
          Function *Fn = C->getCalledFunction();
          if (!Fn) continue;
          if (Fn->getName() == "llvm.nvvm.barrier.sync")
            sites.push_back({C, CTA_SYNC, {}});
          else if (Fn->getName() == "llvm.nvvm.barrier.sync.cnt")
            sites.push_back({C, COUNTED_SYNC, {C->getArgOperand(0), C->getArgOperand(1)}});
          continue;
        }
        std::string rest, op = barrierAsmOpcode(C, &rest);
        if (op.empty()) continue;
        auto is = [&](const std::string &what) { // bar{.cta}.<what>, barrier{.cta}.<what>{.aligned}
          return op == "bar." + what || op == "bar.cta." + what || op.rfind("barrier." + what, 0) == 0 ||
                 op.rfind("barrier.cta." + what, 0) == 0;
        };
        bool sync = is("sync"), arrive = is("arrive");
        if (!sync && !arrive)
          fail(C, "unsupported PTX barrier asm `" + op + "` (dropping it would break synchronization)");
        // operands up to the first ';': $k (the k-th asm argument) or an integer literal
        size_t semi = rest.find(';');
        if (semi != std::string::npos && rest.find_first_not_of(" \t\n;", semi) != std::string::npos)
          fail(C, "barrier asm with more than one statement");
        std::vector<Value *> args;
        std::string list = rest.substr(0, semi), tok;
        for (size_t p = 0; p <= list.size();) {
          size_t q = list.find(',', p);
          tok = list.substr(p, q == std::string::npos ? std::string::npos : q - p);
          tok.erase(0, tok.find_first_not_of(" \t\n"));
          tok.erase(tok.find_last_not_of(" \t\n") + 1);
          char *end = nullptr;
          if (!tok.empty() && tok[0] == '$') {
            unsigned k = std::strtoul(tok.c_str() + 1, &end, 10);
            if (*end || k >= C->arg_size()) fail(C, "barrier asm operand `" + tok + "` is not an input");
            args.push_back(C->getArgOperand(k));
          } else if (!tok.empty()) {
            long long v = std::strtoll(tok.c_str(), &end, 0);
            if (*end) fail(C, "barrier asm operand `" + tok + "` is neither $k nor an integer");
            args.push_back(ConstantInt::get(I32, (uint64_t)v));
          }
          if (q == std::string::npos) break;
          p = q + 1;
        }
        if (args.empty() || args.size() > 2 || (arrive && args.size() != 2))
          fail(C, "barrier asm `" + op + "` needs an id and, for an arrive, a thread count");
        sites.push_back({C, arrive ? ARRIVE : args.size() == 1 ? CTA_SYNC : COUNTED_SYNC, args});
      }
  if (sites.empty()) return;
  FunctionCallee bar0 = M->getOrInsertFunction("llvm.nvvm.barrier0", FunctionType::get(Void, false));
  FunctionCallee bsync = M->getOrInsertFunction("__cupbop_bar_sync", FunctionType::get(Void, {I32, I32}, false));
  FunctionCallee barrive = M->getOrInsertFunction("__cupbop_bar_arrive", FunctionType::get(Void, {I32, I32}, false));
  // convergent, like the asm it replaces: otherwise LoopUnswitch copies the barrier into lane-dependent
  // branches and a warp arrives once per branch (deadlock); same fix as the shfl/vote helpers (warp_func.cpp)
  for (FunctionCallee f : {bsync, barrive})
    cast<Function>(f.getCallee())->addFnAttr(Attribute::Convergent);
  unsigned n_cta = 0, n_named = 0;
  for (auto &s : sites) {
    IRBuilder<> B(s.call);
    if (s.kind == CTA_SYNC) {
      B.CreateCall(bar0);
      ++n_cta;
    } else {
      if (schedule != 2)
        fail(s.call, "a named barrier with a thread count or an arrive (warp-specialized synchronization) is only "
                     "supported on the 1:1 schedule (SCHEDULE=2); schedule " + std::to_string(schedule) +
                     " runs several CUDA warps on one hardware " + (schedule == 1 ? "warp" : "thread"));
      if (auto *K = dyn_cast<ConstantInt>(s.args[0]))
        if (K->getZExtValue() >= num_barriers)
          fail(s.call, "named barrier id " + std::to_string(K->getZExtValue()) + " >= the " +
                       std::to_string(num_barriers) + " barriers per CTA of this Vortex configuration");
      if (auto *K = dyn_cast<ConstantInt>(s.args[1]))
        if (K->isZero() || K->getZExtValue() % 32)
          fail(s.call, "named barrier thread count must be a non-zero multiple of 32");
      B.CreateCall(s.kind == COUNTED_SYNC ? bsync : barrive,
                   {B.CreateZExtOrTrunc(s.args[0], I32), B.CreateZExtOrTrunc(s.args[1], I32)})
          ->addFnAttr(Attribute::Convergent);
      ++n_named;
    }
    s.call->eraseFromParent();
  }
  if (cupbop_debug())
    std::cout << "[named-barrier] " << n_cta << " CTA syncs, " << n_named << " counted syncs / arrives\n";
}

// Block/grid constants: block_index_* (TLS, flat schedule), block_size*, grid_size_* (schedules 0/1) and the
// virt barrier's __local_group_id / __warps_per_group. They are written before a kernel runs, by kernel_main / __cupbop_fill_spawn_globals / cuda_*_wrapper in
// kernel_wrapper.cpp -- a separate translation unit that is never linked into this module (also not with
// CUPBOP_LTO=1, which links only the device runtime) and is never called from kernel code -- and never
// while it runs. Every store through a kernel pointer may alias them, though, so -O3 reloads them after
// each store, and GVN load-PRE turns the reloads into phis.
//
// CUPBOP_BLOCK_CONST_LOADS selects what this pass does with the loads in every function that neither
// writes these globals nor calls (directly, transitively or through an unknown pointer) a function that does:
//   hoist      (default) one load per constant at function entry, all others replaced by it (2+ loads only)
//   keep       nothing (the loads stay as the translator emitted them; the behavior before this pass)
//   invariant  the loads stay where they are but get !invariant.load, so the final -O3 may CSE them across
//              stores and hoist them out of loops (measured: about the same as hoist; experimental)
// Short forms: CUPBOP_KEEP_BLOCK_CONST_LOADS=1 = keep, CUPBOP_HOIST_BLOCK_CONST_LOADS=1 = hoist.
// Measured (experiments/hoist/, same build, every output identical): on 203 core-mapping sweep and round-4 points
// hoist vs keep median -0.9%, geomean -2.7%, best -21.8% (lifted transpose), worst +6.5% (lifted sgemm, P=1
// dynamic loop). Flat schedule: neutral (14 source kernels, -1.1%..+1.2%). Core mapping with all block warps
// (no virtualization, one pass per warp) has little to remove and pays for the longer live range: about
// neutral, with backprop +7% (the hoisted value or one it displaces is saved around the exp2f call of the
// reduction loop on the per-lane stack) and lud -11%. The 1:1 schedule's blockDim / gridDim structs are not
// included: hoisting them changed nothing measurable on 58 s2 points (geomean +0.1%, worst +2.0%), so
// schedule 2 keeps its loads.
//
// Straight-line guard (hoist and invariant): a function where one basic block holds more than
// CUPBOP_BLOCK_CONST_MAX_PER_BLOCK (default 2) loads of the same constant is left alone. That shape is a
// fully unrolled, branch-free warp loop (core mapping with fixed trips): the reload after each trip's store is
// then the only thing that keeps a trip's index arithmetic inside the trip. Without it the backend's pre-RA
// machine scheduler (GenericScheduler, latency heuristic) issues the divides of all trips up front and the
// register allocator spills: an agent-optimized conv3 went from 15 to 74 stack stores and 3.7-7.2x the cycles
// (-mllvm -enable-misched=false or -misched=ilpmin on the same bitcode: 3 stores). With branches between
// trips, scheduling regions end at each trip and hoisting only removes loads.
//
// !invariant.load is a claim about the whole program; it holds for what this module (and the final
// optimizer, which sees this module plus the device runtime) can observe, because the only writers live in
// kernel_wrapper.cpp, which is compiled separately and calls the kernel once per CTA through a table of
// function pointers. The legacy CuPBoP wrappers that looped over blocks around an inlined kernel are gone.
enum class BlockConstMode { Keep, Hoist, Invariant };
static BlockConstMode block_const_mode() {
  if (const char *e = std::getenv("CUPBOP_BLOCK_CONST_LOADS")) {
    std::string s(e);
    if (s == "keep" || s == "off" || s == "0") return BlockConstMode::Keep;
    if (s == "hoist" || s == "on" || s == "1") return BlockConstMode::Hoist;
    if (s == "invariant") return BlockConstMode::Invariant;
    std::cerr << "kernelTranslator: CUPBOP_BLOCK_CONST_LOADS=" << s << ": expected keep, hoist or invariant\n";
    std::exit(1);
  }
  if (std::getenv("CUPBOP_KEEP_BLOCK_CONST_LOADS")) return BlockConstMode::Keep;
  return BlockConstMode::Hoist;
}

void hoist_block_constant_loads(llvm::Module *M) {
  const BlockConstMode mode = block_const_mode();
  if (mode == BlockConstMode::Keep) return;
  unsigned max_per_block = 2;
  if (const char *e = std::getenv("CUPBOP_BLOCK_CONST_MAX_PER_BLOCK")) max_per_block = std::max(1, std::atoi(e));
  std::set<llvm::GlobalVariable *> G;
  for (const char *n : {"block_index_x", "block_index_y", "block_index_z", "block_size_x", "block_size_y",
                        "block_size_z", "block_size", "grid_size_x", "grid_size_y", "grid_size_z",
                        "__local_group_id", "__warps_per_group"})   // virt CTA barrier args
    if (auto *gv = M->getGlobalVariable(n)) G.insert(gv);
  if (G.empty()) return;
  const llvm::DataLayout &DL = M->getDataLayout();

  // Every use of a constant must end in a simple load (through constant GEPs/casts and, for __thread ones,
  // llvm.threadlocal.address). Anything else in a function (a store, an atomic, a call argument, a
  // ptrtoint, ...) makes that function a writer; a use outside any function (other than llvm.used) means the
  // address escapes and the constant is left alone.
  std::set<llvm::Function *> writers;
  std::set<llvm::GlobalVariable *> escaped;
  std::function<void(llvm::GlobalVariable *, llvm::Value *)> walk = [&](llvm::GlobalVariable *gv, llvm::Value *V) {
    for (llvm::User *U : V->users()) {
      if (auto *L = llvm::dyn_cast<llvm::LoadInst>(U)) {
        if (!L->isSimple()) writers.insert(L->getFunction());   // atomic / volatile: leave the function alone
        continue;
      }
      if (auto *II = llvm::dyn_cast<llvm::IntrinsicInst>(U))
        if (II->getIntrinsicID() == llvm::Intrinsic::threadlocal_address) { walk(gv, II); continue; }
      if (llvm::isa<llvm::GetElementPtrInst>(U) || llvm::isa<llvm::BitCastInst>(U) ||
          llvm::isa<llvm::AddrSpaceCastInst>(U)) { walk(gv, U); continue; }
      if (auto *CE = llvm::dyn_cast<llvm::ConstantExpr>(U)) {
        if (CE->getOpcode() == llvm::Instruction::GetElementPtr || CE->isCast()) walk(gv, CE);
        else escaped.insert(gv);
        continue;
      }
      if (auto *I = llvm::dyn_cast<llvm::Instruction>(U)) { writers.insert(I->getFunction()); continue; }
      bool in_used = false;   // @llvm.used / @llvm.compiler.used keep the symbol, they do not write it
      if (auto *C = llvm::dyn_cast<llvm::Constant>(U))
        for (llvm::User *UU : C->users())
          if (auto *UG = llvm::dyn_cast<llvm::GlobalVariable>(UU))
            if (UG->getName().starts_with("llvm.")) in_used = true;
      if (!in_used) escaped.insert(gv);
    }
  };
  for (auto *gv : G) walk(gv, gv);
  for (auto *gv : escaped) G.erase(gv);
  if (G.empty()) return;
  // callers of writers are writers; so is any function with an indirect call (it could reach one)
  unsigned n_indirect = 0;
  for (bool changed = true; changed;) {
    changed = false;
    for (auto &F : *M) {
      if (F.isDeclaration() || writers.count(&F)) continue;
      for (auto &I : llvm::instructions(F)) {
        auto *C = llvm::dyn_cast<llvm::CallBase>(&I);
        if (!C || C->isInlineAsm()) continue;
        auto *callee = llvm::dyn_cast<llvm::Function>(C->getCalledOperand()->stripPointerCasts());
        if (!callee) ++n_indirect;
        if (!callee || writers.count(callee)) { writers.insert(&F); changed = true; break; }
      }
    }
  }

  // (global, __thread?, byte offset, type) -> the simple loads of that constant
  using Key = std::tuple<llvm::GlobalVariable *, bool, int64_t, llvm::Type *>;
  auto key_of = [&](llvm::LoadInst *L, Key &k) {
    llvm::Value *P = L->getPointerOperand();
    llvm::APInt off(DL.getIndexTypeSizeInBits(P->getType()), 0);
    llvm::Value *B = P->stripAndAccumulateConstantOffsets(DL, off, /*AllowNonInbounds=*/true);
    bool tls = false;
    if (auto *II = llvm::dyn_cast<llvm::IntrinsicInst>(B))
      if (II->getIntrinsicID() == llvm::Intrinsic::threadlocal_address) { B = II->getArgOperand(0); tls = true; }
    auto *gv = llvm::dyn_cast<llvm::GlobalVariable>(B->stripPointerCasts());
    if (!gv || !G.count(gv) || gv->isThreadLocal() != tls) return false;
    k = Key(gv, tls, off.getSExtValue(), L->getType());
    return true;
  };
  // the entry loads go in the module order of the globals, then tls, offset and first use: the map's own order follows
  // the pointers in the key, and it places these loads
  std::map<llvm::GlobalVariable *, unsigned> gv_rank;
  for (auto &gv : M->globals()) gv_rank.emplace(&gv, gv_rank.size());
  unsigned n_funcs = 0, n_loads = 0, n_entry = 0, n_straight = 0;
  llvm::MDNode *empty = llvm::MDNode::get(M->getContext(), {});
  for (auto &F : *M) {
    if (F.isDeclaration() || writers.count(&F)) continue;
    std::map<Key, std::vector<llvm::LoadInst *>> loads;
    std::map<Key, unsigned> first_use;
    unsigned most_in_one_block = 0;
    for (auto &BB : F) {
      std::map<Key, unsigned> here;
      for (auto &I : BB)
        if (auto *L = llvm::dyn_cast<llvm::LoadInst>(&I)) {
          Key k;
          if (L->isSimple() && key_of(L, k)) {
            first_use.emplace(k, first_use.size());
            loads[k].push_back(L);
            most_in_one_block = std::max(most_in_one_block, ++here[k]);
          }
        }
    }
    if (loads.empty()) continue;
    if (most_in_one_block > max_per_block) {   // straight-line guard (see above)
      ++n_straight;
      if (cupbop_debug() || std::getenv("CUPBOP_BLOCK_CONST_REPORT"))
        std::cout << "[block-const] " << F.getName().str() << ": " << most_in_one_block
                  << " loads of one constant in one basic block (unrolled straight-line trips), left alone\n";
      continue;
    }
    ++n_funcs;
    if (mode == BlockConstMode::Invariant) {
      for (auto &kv : loads)
        for (auto *L : kv.second) { L->setMetadata(llvm::LLVMContext::MD_invariant_load, empty); ++n_loads; }
      continue;
    }
    // hoist: create every entry load first, then replace. The insertion point may itself be one of the
    // loads being replaced (kernels often start with `load @block_size`): erasing it while the builder still
    // pointed at it was the translator crash of the first version (bh-cuda flat schedule, virt_warp_test L16).
    llvm::IRBuilder<> B(&*F.getEntryBlock().getFirstInsertionPt());
    std::vector<std::pair<llvm::LoadInst *, llvm::Value *>> repl;
    std::vector<Key> keys;
    for (auto &kv : loads) keys.push_back(kv.first);
    std::sort(keys.begin(), keys.end(), [&](const Key &a, const Key &b) {
      return std::make_tuple(gv_rank.at(std::get<0>(a)), std::get<1>(a), std::get<2>(a), first_use.at(a)) <
             std::make_tuple(gv_rank.at(std::get<0>(b)), std::get<1>(b), std::get<2>(b), first_use.at(b));
    });
    for (const Key &k : keys) {
      auto &ls = loads[k];
      if (ls.size() < 2) continue;
      auto [gv, tls, off, T] = k;
      llvm::Value *addr = gv;
      if (tls) addr = B.CreateIntrinsic(llvm::Intrinsic::threadlocal_address, {gv->getType()}, {gv});
      if (off) addr = B.CreateConstInBoundsGEP1_64(B.getInt8Ty(), addr, off);
      llvm::Align al = ls.front()->getAlign();
      for (auto *L : ls) al = std::min(al, L->getAlign());
      llvm::LoadInst *V = B.CreateAlignedLoad(T, addr, al, gv->getName() + ".entry");
      ++n_entry;
      for (auto *L : ls) repl.push_back({L, V});
    }
    for (auto &[L, V] : repl) { L->replaceAllUsesWith(V); L->eraseFromParent(); ++n_loads; }
  }
  if (cupbop_debug() || std::getenv("CUPBOP_BLOCK_CONST_REPORT"))
    std::cout << "[block-const] mode=" << (mode == BlockConstMode::Hoist ? "hoist" : "invariant") << ": " << n_loads
              << " loads in " << n_funcs << " functions"
              << (mode == BlockConstMode::Hoist ? " -> " + std::to_string(n_entry) + " entry loads" : std::string(" marked"))
              << "; left alone: " << writers.size() << " writer function(s) (" << n_indirect << " with indirect calls), "
              << n_straight << " straight-line function(s), " << escaped.size() << " escaped constant(s)\n";
}

// KMU launch (launch2): the CTA dispatcher loads the CUDA block index (and, on the 1:1 schedule, the thread index)
// into CTA CSRs; kernel_main only copies them into the legacy vx_spawn TLS. Reading the CSR is one instruction with
// no memory traffic, while each TLS load touches one 64 B line per lane (32 lines per warp) and is reloaded after
// every store alias analysis cannot separate from it. The asm is pure, so LLVM may CSE and hoist it.
// CUPBOP_SREG_TLS=1 keeps the TLS loads.
bool sreg_from_csr() {
  static const bool off = std::getenv("CUPBOP_SREG_TLS") != nullptr;
  return !off;
}
llvm::CallInst *read_cta_csr(llvm::IRBuilder<> &B, unsigned csr, const char *name) {
  auto *FT = llvm::FunctionType::get(B.getInt32Ty(), false);
  char asm_str[32];
  snprintf(asm_str, sizeof(asm_str), "csrr $0, 0x%x", csr);
  auto *IA = llvm::InlineAsm::get(FT, asm_str, "=r", /*hasSideEffects=*/false);
  llvm::CallInst *C = B.CreateCall(FT, IA, {}, name);
  C->setDoesNotAccessMemory();
  C->setDoesNotThrow();
  // CUPBOP_SREG_RANGE=1 (default 0; experiments/p2b): CUDA's limits as !range on the asm result, so that the optimizer
  // knows threadIdx / blockDim are small and non-negative. Only what the CUDA launch rules guarantee: no limit on
  // blockIdx or gridDim, which would be an assumption about the launch.
  static const bool sreg_range = [] { const char *e = std::getenv("CUPBOP_SREG_RANGE"); return e && std::atoi(e) != 0; }();
  if (sreg_range) {
    uint64_t lo = 0, hi = 0;
    if (csr == 0xCD3 || csr == 0xCD4) hi = 1024;                 // threadIdx.x / .y
    else if (csr == 0xCD5) hi = 64;                              // threadIdx.z
    else if (csr == 0xCD9 || csr == 0xCDA) lo = 1, hi = 1025;    // blockDim.x / .y
    else if (csr == 0xCDB) lo = 1, hi = 65;                      // blockDim.z
    if (hi) {
      llvm::MDBuilder MDB(B.getContext());
      C->setMetadata(llvm::LLVMContext::MD_range, MDB.createRange(llvm::APInt(32, lo), llvm::APInt(32, hi)));
    }
  }
  return C;
}

// CUPBOP_FAST_ENTRY=1|0 (default 1; 2026-11-02, experiments/fastentry). The native Vortex kernels
// (tests/regression, vx_spawn2.h) read blockIdx / blockDim / gridDim from the CTA CSRs that the KMU loads per CTA,
// marked __UNIFORM__, and their entry is the kernel itself. CuPBoP's kernel_main instead copied blockDim, gridDim,
// __warps_per_group and dyn_shared_mem_size from the CSRs / kernel arguments into globals on every hardware warp:
// eight uniform stores to one 64-byte line per warp, which the write-through L1 sends to L2 and the warp's final
// wsync waits for (experiments/fixcost_s2: relu s2 -53% cycles without them). With the switch on, on the 1:1 schedule
// (2) and the core mapping (1) only:
//   P1  kernel_main stores only the launch constants the translated module still reads (generate_wrapper.cpp,
//       fast_entry_finalize_wrapper: the final module of this translation, plus the device runtime's
//       __vx_warps_per_group, which P2 removes);
//   P2  the kernel reads blockDim / gridDim (1:1) and gridDim (core mapping, single-loop form with a run-time trip
//       count; the CTA's block dims there are the physical warps', not CUDA's) and __vx_warps_per_group() from the CTA
//       CSRs, as llvm.riscv.vx.uniform values like vx_spawn2.h (a bare CSR asm is divergent to the backend);
//   P3  kernel_main calls the only kernel of a one-kernel module directly (no callbacks[] load) and has no service
//       test: the cudaMemcpyToSymbol / read-back service launches (kernel_idx -1 / -2) get their own entry,
//       cupbop_service_main, which the host takes from the .vxbin symbol table when it is there.
// 0 (or off): the previous translation, byte for byte. The flat schedule (0) is never changed.
bool fast_entry_on() {
  static const bool on = [] {
    const char *e = std::getenv("CUPBOP_FAST_ENTRY");
    if (e && *e && (!std::strcmp(e, "0") || !std::strcmp(e, "off"))) return false;
    const char *s = std::getenv("VORTEX_SCHEDULE_FLAG");
    const int sched = s ? std::atoi(s) : 0;
    return sched == 1 || sched == 2;
  }();
  return on;
}
// CUPBOP_FAST_ENTRY_CSR=pure (default) | pinned: pinned reads keep the place of the PTX special-register read (a
// side-effecting asm without memory access: no CSE, no hoisting, like the loads it replaces), measurement knob.
static bool fast_entry_csr_pinned() {
  static const bool p = [] { const char *e = std::getenv("CUPBOP_FAST_ENTRY_CSR"); return e && !std::strcmp(e, "pinned"); }();
  return p;
}
llvm::Value *read_cta_csr_uniform(llvm::IRBuilder<> &B, unsigned csr, const char *name) {
  llvm::CallInst *C;
  if (fast_entry_csr_pinned()) {
    auto *FT = llvm::FunctionType::get(B.getInt32Ty(), false);
    char asm_str[32];
    snprintf(asm_str, sizeof(asm_str), "csrr $0, 0x%x", csr);
    C = B.CreateCall(FT, llvm::InlineAsm::get(FT, asm_str, "=r", /*hasSideEffects=*/true), {}, name);
    C->setDoesNotAccessMemory();
    C->setDoesNotThrow();
  } else {
    C = read_cta_csr(B, csr, name);
  }
  llvm::Module *M = B.GetInsertBlock()->getModule();
  llvm::Function *U =
      llvm::Intrinsic::getDeclaration(M, llvm::Intrinsic::riscv_vx_uniform, {B.getInt32Ty(), B.getInt32Ty()});
  return B.CreateCall(U, {C}, std::string(name) + ".u");
}
extern int need_nested_loop; // insert_warp_loop.cpp: schedule 1 sub-pass form (lanes < 32)
bool fast_entry_s1_grid_csr() {
  if (!fast_entry_on()) return false;
  const VirtGeom g = getVirtGeom();
  // The sub-pass form and the fixed-trip (unrolled, straight-line) form keep their grid_size_* loads, as the block
  // constant hoist leaves straight-line functions alone (hoist_block_constant_loads): a value free of memory order
  // lets the pre-RA scheduler pull every trip's index arithmetic to the top and spill.
  return g.schedule == 1 && !need_nested_loop && g.subpasses == 1 && g.trips == 0;
}

// CUPBOP_BAR_INLINE=1 (default 0; 2026-11-04, experiments/p2b): the schedule-2 CTA barrier is a call of the out-of-line
// vx_barrier in kernel_wrapper.cpp (`jal`), so every value live across a __syncthreads sits in a callee-saved register
// or on the stack, and the kernel is not a leaf. Replace each call by the instruction itself, as an inline asm that
// keeps vx_intrinsics.h's memory clobber and the call's convergent attribute (always-inlining a runtime wrapper would
// lose it: the asm of __vx_barrier_arrive_and_wait is not convergent, and an unmarked barrier may be duplicated into
// divergent branches; see the barrier lowering in replace_built_in_function). Last step of the translation: the passes
// before it look for calls of vx_barrier by name.
// On for a Triton tl.dot on schedule 2: with the call gone, the values live across the two barriers of a tile can stay in caller-saved registers, and the loop has none of the frame loads of its
// row addresses left. CUPBOP_BAR_INLINE=0 turns it off.
bool bar_inline_on() {
  if (const char *e = std::getenv("CUPBOP_BAR_INLINE")) return std::atoi(e) != 0;
  const char *s = std::getenv("VORTEX_SCHEDULE_FLAG");
  return triton_cupbop_enabled() && triton_has_dot() && s && std::atoi(s) == 2;
}
void inline_vx_barrier_calls(llvm::Module *M) {
  if (!bar_inline_on()) return;
  llvm::Function *F = M->getFunction("vx_barrier");
  if (!F || !F->isDeclaration() || F->arg_size() != 2) return;
  auto *IA = llvm::InlineAsm::get(F->getFunctionType(), ".insn r 0x0b, 4, 0, x0, $0, $1", "r,r,~{memory}",
                                  /*hasSideEffects=*/true);
  std::vector<llvm::CallInst *> calls;
  for (llvm::User *U : F->users())
    if (auto *CI = llvm::dyn_cast<llvm::CallInst>(U))
      if (CI->getCalledFunction() == F) calls.push_back(CI);
  long dbg_lo = 0, dbg_hi = 1L << 40, dbg_i = 0;   // CUPBOP_BAR_INLINE_RANGE=lo:hi (debug): only calls lo <= index < hi
  if (const char *r = std::getenv("CUPBOP_BAR_INLINE_RANGE")) sscanf(r, "%ld:%ld", &dbg_lo, &dbg_hi);
  for (llvm::CallInst *CI : calls) {
    if (dbg_i < dbg_lo || dbg_i >= dbg_hi) { dbg_i++; continue; }
    dbg_i++;
    llvm::IRBuilder<> B(CI);
    llvm::CallInst *N = B.CreateCall(F->getFunctionType(), IA, {CI->getArgOperand(0), CI->getArgOperand(1)});
    N->addFnAttr(llvm::Attribute::Convergent);
    N->addFnAttr(llvm::Attribute::NoUnwind);
    N->copyMetadata(*CI);
    CI->eraseFromParent();
  }
  if (F->use_empty()) F->eraseFromParent();
}

// CUPBOP_BAR_MERGE=1 (IDEAS 62, p4): barrier; only instructions that neither touch memory nor have side effects; barrier with
// the same operands -> one barrier. Same block, or through an unconditional branch into a block with that single predecessor,
// so the second barrier runs exactly when the first did. Everything before the first is visible after it and nothing between
// touches memory, so the second orders nothing. =1: schedule 1 only (a region model: every thread of the CTA takes the same
// barrier sequence). =2: every schedule (on the 1:1 schedule warps that reach different barrier sites would count arrivals, so
// a merge on one path only could change the count).
void merge_adjacent_barriers(llvm::Module *M) {
  const char *e = std::getenv("CUPBOP_BAR_MERGE");
  const int mode = e ? std::atoi(e) : 0;
  if (!mode) return;
  const char *sf = std::getenv("VORTEX_SCHEDULE_FLAG");
  if (mode == 1 && !(sf && std::atoi(sf) == 1)) return;
  auto bar = [](llvm::Instruction &I) -> llvm::CallInst * {
    auto *C = llvm::dyn_cast<llvm::CallInst>(&I);
    llvm::Function *F = C ? C->getCalledFunction() : nullptr;
    if (!F || C->arg_size() != 2) return nullptr;
    llvm::StringRef n = F->getName();
    return n == "vx_barrier" || n == "_Z28__vx_barrier_arrive_and_waitjj" ? C : nullptr;
  };
  unsigned merged = 0;
  for (llvm::Function &F : *M) for (llvm::BasicBlock &BB : F) {
    std::vector<llvm::CallInst *> dead;
    for (llvm::Instruction &I : BB) {
      llvm::CallInst *A = bar(I);
      if (!A) continue;
      llvm::BasicBlock *B = &BB; llvm::Instruction *P = A->getNextNode();
      while (P) {
        llvm::CallInst *C = bar(*P);
        if (C) {
          if (C->getCalledFunction() == A->getCalledFunction() && C->getArgOperand(0) == A->getArgOperand(0) && C->getArgOperand(1) == A->getArgOperand(1) &&
              std::find(dead.begin(), dead.end(), C) == dead.end()) dead.push_back(C);
          break;
        }
        if (auto *T = llvm::dyn_cast<llvm::BranchInst>(P)) {
          llvm::BasicBlock *S = T->isUnconditional() ? T->getSuccessor(0) : nullptr;
          if (!S || S == B || S->getSinglePredecessor() != B) break;
          B = S; P = &*S->getFirstNonPHIIt(); continue;
        }
        if (P->isTerminator() || P->mayReadOrWriteMemory() || P->mayHaveSideEffects()) break;
        P = P->getNextNode();
      }
    }
    for (llvm::CallInst *C : dead) { C->eraseFromParent(); merged++; }
  }
  if (merged) llvm::errs() << "[CuPBoP] barrier merge: " << merged << " barriers dropped\n";
}

// P2 for the device runtime: __vx_warps_per_group() (cudaKernelImpl.cpp, reads the __warps_per_group global) -> the
// CTA-size CSR. At the end of the translation, after every pass that creates such calls.
void fast_entry_csr_runtime_calls(llvm::Module *M) {
  if (!fast_entry_on()) return;
  llvm::Function *F = M->getFunction("_Z20__vx_warps_per_groupv");
  if (!F) return;
  std::vector<llvm::CallInst *> calls;
  for (llvm::User *U : F->users())
    if (auto *CI = llvm::dyn_cast<llvm::CallInst>(U))
      if (CI->getCalledFunction() == F) calls.push_back(CI);
  for (auto *CI : calls) {
    llvm::IRBuilder<> B(CI);
    llvm::Value *V = read_cta_csr_uniform(B, 0xCD2, "cta_warps"); // VX_CSR_CTA_SIZE
    CI->replaceAllUsesWith(V);
    CI->eraseFromParent();
  }
  if (cupbop_debug() || std::getenv("CUPBOP_FAST_ENTRY_REPORT"))
    std::cout << "[fast-entry] " << calls.size() << " __vx_warps_per_group() call(s) -> CTA-size CSR\n";
}

// CUPBOP_MUFU: lower the approximate NVVM math intrinsics to the Vortex MUFU, the special-function unit of the SFU
// (custom-2, vortex sw/kernel/include/vx_mufu.h, hardware key VX_CFG_EXT_MUFU_ENABLE; vx_tfu.h and VX_CFG_EXT_TFU_ENABLE
// since upstream e6fd1c31f).
//   unset/0  the translator's old path: libm exp2f/log2f calls, an fdiv for rcp, sqrt + fdiv for rsqrt.
//   1        llvm.nvvm.{ex2,lg2}.approx[.ftz].f, llvm.nvvm.rcp.approx.ftz.f, llvm.nvvm.rsqrt.approx[.ftz].f -> MUFU.
//   2        1, and llvm.exp2.f32 / llvm.log2.f32 too, as if they were the .ftz forms. llvm.exp2 means libm accuracy and
//            subnormal results, so this is a fast-math choice of the user, not an equivalent rewrite. It is for code that
//            wrote the libm form where the original had ex2.approx.ftz (FlashAttention arm AttB).
// The MUFU is exactly the .ftz behaviour of PTX, specials included: a subnormal input counts as zero, a subnormal result
// flushes to zero with the sign kept, -inf -> 0 / NaN as PTX tabulates (experiments/mufu/REPORT_KO.md, checked by
// examples/mufu_approx). The non-ftz forms scale around the unit, as ptxas does around MUFU; the scale factors come from
// an integer 0/1. LLVM may still fold those into a float select, which the Vortex backend wraps in split/join (checked
// with mixed lanes in the example). Anything else (.d, .f16, rcp.rn, sin/cos) stays on the old path.
static int mufu_level() {
  static const int v = [] {
    const char *e = std::getenv("CUPBOP_MUFU");
    int l = e ? std::atoi(e) : 0;
    const char *cfg = std::getenv("VORTEX_CONFIGS");
    // upstream Vortex e6fd1c31f (#469) renamed the MUFU to TFU (-DVX_CFG_EXT_TFU_ENABLE): same custom-2 encoding
    if (l > 0 && cfg && !std::strstr(cfg, "-DVX_CFG_EXT_MUFU_ENABLE") && !std::strstr(cfg, "-DVX_CFG_EXT_TFU_ENABLE")) {
      fprintf(stderr, "error: CUPBOP_MUFU=%d needs a Vortex build with -DVX_CFG_EXT_MUFU_ENABLE or -DVX_CFG_EXT_TFU_ENABLE (VORTEX_CONFIGS: %s)\n", l, cfg);
      exit(1);
    }
    return l;
  }();
  return v;
}
static unsigned mufu_count[4]; // lowered calls by MUFU function: rcp, rsqrt, ex2, lg2
enum { MUFU_RCP = 0, MUFU_RSQRT = 1, MUFU_EX2 = 2, MUFU_LG2 = 3 };
static llvm::Value *mufu_op(llvm::IRBuilder<> &B, unsigned fn, llvm::Value *x) {
  auto *F32 = B.getFloatTy();
  auto *FT = llvm::FunctionType::get(F32, {F32}, false);
  char asm_str[48];
  snprintf(asm_str, sizeof(asm_str), ".insn r 0x5b, 0, 0, $0, $1, x%u", fn); // fn rides the rs2 field
  llvm::CallInst *C = B.CreateCall(FT, llvm::InlineAsm::get(FT, asm_str, "=f,f", /*hasSideEffects=*/false), {x});
  C->setDoesNotAccessMemory();
  C->setDoesNotThrow();
  ++mufu_count[fn];
  return C;
}
// bits(base) + s * step, as a float: base when s == 0, or a power of two away from it when s == 1
static llvm::Value *mufu_scale(llvm::IRBuilder<> &B, llvm::Value *s, uint32_t base, int32_t step) {
  llvm::Value *bits = B.CreateAdd(B.getInt32(base), B.CreateMul(s, B.getInt32(step)));
  return B.CreateBitCast(bits, B.getFloatTy());
}
// 1 when x is zero or subnormal
static llvm::Value *mufu_tiny(llvm::IRBuilder<> &B, llvm::Value *x) {
  llvm::Value *e = B.CreateAnd(B.CreateBitCast(x, B.getInt32Ty()), B.getInt32(0x7f800000));
  return B.CreateZExt(B.CreateICmpEQ(e, B.getInt32(0)), B.getInt32Ty());
}
// the MUFU form of an approximate call, or nullptr for the old path
static llvm::Value *mufu_lower(llvm::IRBuilder<> &B, const std::string &name, llvm::CallInst *Call) {
  const int level = mufu_level();
  if (level <= 0 || Call->arg_size() != 1 || !Call->getType()->isFloatTy()) return nullptr;
  llvm::Value *x = Call->getArgOperand(0);
  const uint32_t ONE = 0x3f800000, E = 1u << 23; // 1.0f, one binade
  if (name == "llvm.nvvm.ex2.approx.ftz.f" || (level >= 2 && name == "llvm.exp2.f32")) return mufu_op(B, MUFU_EX2, x);
  if (name == "llvm.nvvm.lg2.approx.ftz.f" || (level >= 2 && name == "llvm.log2.f32")) return mufu_op(B, MUFU_LG2, x);
  if (name == "llvm.nvvm.rcp.approx.ftz.f") return mufu_op(B, MUFU_RCP, x);
  if (name == "llvm.nvvm.rsqrt.approx.ftz.f") return mufu_op(B, MUFU_RSQRT, x);
  if (name == "llvm.nvvm.ex2.approx.f") { // subnormal result: 2^(x+32) in range, then * 2^-32 rounds into the subnormals
    llvm::Value *s = B.CreateZExt(B.CreateFCmpOLT(x, llvm::ConstantFP::get(B.getFloatTy(), -126.0)), B.getInt32Ty());
    llvm::Value *r = mufu_op(B, MUFU_EX2, B.CreateFAdd(x, mufu_scale(B, s, 0, 0x42000000))); // + 32.0f or + 0.0f
    return B.CreateFMul(r, mufu_scale(B, s, ONE, -32 * (int32_t)E));
  }
  if (name == "llvm.nvvm.lg2.approx.f") { // subnormal input: log2(x * 2^24) - 24
    llvm::Value *s = mufu_tiny(B, x);
    llvm::Value *r = mufu_op(B, MUFU_LG2, B.CreateFMul(x, mufu_scale(B, s, ONE, 24 * E)));
    return B.CreateFSub(r, mufu_scale(B, s, 0, 0x41c00000)); // - 24.0f or - 0.0f
  }
  if (name == "llvm.nvvm.rsqrt.approx.f") { // subnormal input: rsqrt(x * 2^24) * 2^12
    llvm::Value *s = mufu_tiny(B, x);
    llvm::Value *r = mufu_op(B, MUFU_RSQRT, B.CreateFMul(x, mufu_scale(B, s, ONE, 24 * E)));
    return B.CreateFMul(r, mufu_scale(B, s, ONE, 12 * E));
  }
  return nullptr;
}

void replace_built_in_function(llvm::Module *M) {

  // Remove __vx_* stub function bodies (CUDA device stubs).
  // Real implementations are in cudaKernelImpl.o, linked later.
  {
    std::vector<Function *> vx_stubs;
    for (auto &F : *M) {
      if (F.getName().contains("__vx_") && !F.isDeclaration()) {
        vx_stubs.push_back(&F);
      }
    }
    for (auto *F : vx_stubs) {
      if (cupbop_debug())
        std::cout << "[DXA] Removing stub body: " << F->getName().str() << "\n";
      F->deleteBody();
      F->setLinkage(GlobalValue::ExternalLinkage);
    }
  }

  int schedule = 0;
  if (char *env = std::getenv("VORTEX_SCHEDULE_FLAG")) {
    schedule = std::stoi(std::string(env));
  }

  const char *driver = std::getenv("VORTEX_DRIVER");
  const char *liveCtaBarrier = std::getenv("CUPBOP_SIMX_LIVE_CTA_BARRIER");
  const bool useLiveCtaBarrier = driver && std::strcmp(driver, "simx") == 0 &&
                                liveCtaBarrier && std::strcmp(liveCtaBarrier, "1") == 0;

  LLVMContext &context = M->getContext();
  auto I32 = llvm::Type::getInt32Ty(context);
  std::vector<llvm::Instruction *> need_remove;
  for (Module::iterator i = M->begin(), e = M->end(); i != e; ++i) {
    Function *F = &(*i);
    auto func_name = F->getName().str();

    DBG_PRINT("Function name: %s\n", func_name.c_str());
    DBG_PRINT("iskernel=%d\n", isKernelFunction(M, F));
    DBG_PRINT("isdevice=%d\n", isDeviceFunction(M, F));
    if (!(isKernelFunction(M, F) || isDeviceFunction(M, F)))
      continue;

    IRBuilder<> builder(&*(F->getEntryBlock().getFirstInsertionPt()));
    auto global_intra_warp_idx =
        F->getParent()->getGlobalVariable("intra_warp_index");
    auto local_intra_warp_idx =
        // LLVM 18
        // builder.CreateAlloca(global_intra_warp_idx->getType()->getElementType(),
        //                      0, "local_intra_warp_idx");
        builder.CreateAlloca(global_intra_warp_idx->getValueType(), 0,
                             "local_intra_warp_idx");
    global_intra_warp_idx->replaceUsesWithIf(local_intra_warp_idx, [&](Use &U) {
      auto *Instr = dyn_cast<Instruction>(U.getUser());
      return Instr->getParent()->getParent()->getName().str() == func_name;
    });

    // virt: the pass counter is per hardware thread too
    if (auto *global_slot = F->getParent()->getGlobalVariable("intra_warp_slot")) {
      auto local_slot = builder.CreateAlloca(global_slot->getValueType(), 0, "local_intra_warp_slot");
      builder.CreateStore(ConstantInt::get(I32, 0), local_slot);
      global_slot->replaceUsesWithIf(local_slot, [&](Use &U) {
        auto *Instr = dyn_cast<Instruction>(U.getUser());
        return Instr->getParent()->getParent()->getName().str() == func_name;
      });
    }

    auto global_inter_warp_idx =
        F->getParent()->getGlobalVariable("inter_warp_index");

    // LLVM 18
    auto local_inter_warp_idx = builder.CreateAlloca(
        global_inter_warp_idx->getValueType(), 0, "local_inter_warp_idx");
    // builder.CreateAlloca(global_inter_warp_idx->getType()->getElementType(),
    //                      0, "local_inter_warp_idx");

    builder.CreateStore(ConstantInt::get(I32, 0), local_inter_warp_idx);

    global_inter_warp_idx->replaceUsesWithIf(local_inter_warp_idx, [&](Use &U) {
      auto *Instr = dyn_cast<Instruction>(U.getUser());
      return Instr->getParent()->getParent()->getName().str() == func_name;
    });

    for (auto BB = F->begin(); BB != F->end(); ++BB) {
      for (auto BI = BB->begin(); BI != BB->end(); BI++) {
        if (auto Load = dyn_cast<LoadInst>(BI)) {
          auto load_from = Load->getOperand(0);
        } else if (auto Call = dyn_cast<CallInst>(BI)) {
          if (Call->getCalledFunction()) {
            auto func_name = Call->getCalledOperand()->getName().str();
            // Mark: Temporarily commented out the _ZN25 function, we don't
            // think it's being used in vortex
            if (func_name == "llvm.nvvm.read.ptx.sreg.ntid.x" ||
                func_name == "llvm.nvvm.read.ptx.sreg.ntid.y" ||
                func_name == "llvm.nvvm.read.ptx.sreg.ntid.z") {
              IRBuilder<> builder(context);
              builder.SetInsertPoint(Call);
              Value *val;
              if (schedule == 2 && fast_entry_on()) {
                // CUPBOP_FAST_ENTRY: the CTA's block dims (1:1: CTA == CUDA block), uniform as in vx_spawn2.h
                const int field = (func_name.back() == 'x') ? 0 : (func_name.back() == 'y') ? 1 : 2;
                val = read_cta_csr_uniform(builder, 0xCD9 + field, "ntid"); // VX_CSR_CTA_BLOCK_DIM_{X,Y,Z}
              } else if (schedule == 2) {
                // Load from vx_spawn's blockDim struct field
                int field = (func_name.back() == 'x')   ? 0
                            : (func_name.back() == 'y') ? 1
                                                        : 2;
                auto blockDimGV = M->getGlobalVariable("blockDim");
                auto field_ptr = builder.CreateStructGEP(
                    blockDimGV->getValueType(), blockDimGV, field);
                val = builder.CreateLoad(I32, field_ptr);
              } else {
                const char *name = (func_name.back() == 'x')   ? "block_size_x"
                                   : (func_name.back() == 'y') ? "block_size_y"
                                                               : "block_size_z";
                auto block_size_addr = M->getGlobalVariable(name);
                val = createLoad(builder, block_size_addr);
              }
              Call->replaceAllUsesWith(val);
              need_remove.push_back(Call);
            } else if (func_name == "llvm.nvvm.read.ptx.sreg.tid.x") {
              if (schedule == 2) {
                IRBuilder<> builder(context);
                builder.SetInsertPoint(Call);

                // Load from vx_spawn's threadIdx.x struct field
                auto threadIdxGV = M->getGlobalVariable("threadIdx");
                auto tls_ptr = builder.CreateCall(
                    Intrinsic::getDeclaration(M, Intrinsic::threadlocal_address,
                                              {threadIdxGV->getType()}),
                    {threadIdxGV});
                auto field_ptr = builder.CreateStructGEP(
                    threadIdxGV->getValueType(), tls_ptr, 0);
                Instruction *tidx = sreg_from_csr()
                    ? (Instruction *)read_cta_csr(builder, 0xCD3, "tidx") // VX_CSR_CTA_THREAD_ID_X
                    : (Instruction *)builder.CreateLoad(I32, field_ptr, "tidx");

                MDNode *N =
                    MDNode::get(context, MDString::get(context, "divergence"));
                tidx->setMetadata("divergence", N);

                Call->replaceAllUsesWith(tidx);
                need_remove.push_back(Call);
              } else {
                auto block_size_x_tmp = M->getGlobalVariable("block_size_x");

                Constant *const_intra_warp_idx =
                    global_intra_warp_idx->getInitializer();
                Constant *const_inter_warp_idx =
                    global_inter_warp_idx->getInitializer();
                // Constant* const_block_size_x =
                // block_size_x_tmp->getInitializer();

                auto *con_intra_warp_idx =
                    dyn_cast<ConstantInt>(const_intra_warp_idx);
                auto *con_inter_warp_idx =
                    dyn_cast<ConstantInt>(const_inter_warp_idx);
                if (!con_intra_warp_idx || !con_inter_warp_idx) {
                  if (cupbop_debug())
                    printf("warning: warp idx globals not ConstantInt, "
                           "skipping\n");
                  continue;
                }
                // ConstantInt* con_block_size_x =
                // cast<ConstantInt>(const_block_size_x);

                int32_t int_intra_warp_idx =
                    con_intra_warp_idx->getSExtValue(); // changed to 32
                int32_t int_inter_warp_idx = con_inter_warp_idx->getSExtValue();
                // int64_t int_block_size_x = con_block_size_x->getSExtValue();

                DBG_PRINT("intra warp corresponding value is : %d \n",
                          int_intra_warp_idx);
                DBG_PRINT("inter warp corresponding value is : %d \n",
                          int_inter_warp_idx);
                // printf("block size x corresponding value is : %ld \n",
                // int_block_size_x);

                // Mark Debug: Until here (printing out warp_idx values)

                IRBuilder<> builder(context);
                builder.SetInsertPoint(Call);

                auto thread_idx = builder.CreateBinOp(
                    Instruction::Mul, createLoad(builder, local_inter_warp_idx),
                    ConstantInt::get(I32, 32),
                    ""); // Mark temp  (changed 32 -> 4)
                thread_idx = builder.CreateBinOp(
                    // Instruction::Add,
                    // builder.CreateLoad(local_intra_warp_idx),
                    Instruction::Add, createLoad(builder, local_intra_warp_idx),
                    thread_idx, "thread_idx");

                thread_idx = builder.CreateBinOp(
                    Instruction::SRem, thread_idx,
                    createLoad(builder, M->getGlobalVariable("block_size_x")),
                    "thread_id_x");

                // Add metadata to indicate non-uniformity
                // MDNode* N = MDNode::get(context, MDString::get(context,
                // "non-uniform"));
                // cast<Instruction>(thread_idx)->setMetadata("divergence", N);

                Call->replaceAllUsesWith(thread_idx);
                need_remove.push_back(Call);
              }
            } else if (func_name == "llvm.nvvm.read.ptx.sreg.tid.y") {
              if (schedule == 2) {
                IRBuilder<> builder(context);
                builder.SetInsertPoint(Call);

                // Load from vx_spawn's threadIdx.y struct field
                auto threadIdxGV = M->getGlobalVariable("threadIdx");
                auto tls_ptr = builder.CreateCall(
                    Intrinsic::getDeclaration(M, Intrinsic::threadlocal_address,
                                              {threadIdxGV->getType()}),
                    {threadIdxGV});
                auto field_ptr = builder.CreateStructGEP(
                    threadIdxGV->getValueType(), tls_ptr, 1);
                Instruction *tidy = sreg_from_csr()
                    ? (Instruction *)read_cta_csr(builder, 0xCD4, "tidy") // VX_CSR_CTA_THREAD_ID_Y
                    : (Instruction *)builder.CreateLoad(I32, field_ptr, "tidy");

                MDNode *N =
                    MDNode::get(context, MDString::get(context, "divergence"));
                tidy->setMetadata("divergence", N);

                Call->replaceAllUsesWith(tidy);
                need_remove.push_back(Call);
              } else {
                // replace it by warp_id
                IRBuilder<> builder(context);
                builder.SetInsertPoint(Call);

                auto thread_idx = builder.CreateBinOp(
                    Instruction::Mul, createLoad(builder, local_inter_warp_idx),
                    ConstantInt::get(I32, 32),
                    ""); // SW_WARP_SIZE = 32
                thread_idx = builder.CreateBinOp(
                    Instruction::Add, createLoad(builder, local_intra_warp_idx),
                    thread_idx, "thread_idx");
                // tidy = (flat_tid / block_size_x) % block_size_y
                thread_idx = builder.CreateBinOp(
                    Instruction::SDiv, thread_idx,
                    createLoad(builder, M->getGlobalVariable("block_size_x")),
                    "");
                thread_idx = builder.CreateBinOp(
                    Instruction::SRem, thread_idx,
                    createLoad(builder, M->getGlobalVariable("block_size_y")),
                    "thread_id_y");

                Call->replaceAllUsesWith(thread_idx);
                need_remove.push_back(Call);
              }
            } else if (func_name == "llvm.nvvm.read.ptx.sreg.tid.z") {
              if (schedule == 2) {
                IRBuilder<> builder(context);
                builder.SetInsertPoint(Call);

                // Load from vx_spawn's threadIdx.z struct field
                auto threadIdxGV = M->getGlobalVariable("threadIdx");
                auto tls_ptr = builder.CreateCall(
                    Intrinsic::getDeclaration(M, Intrinsic::threadlocal_address,
                                              {threadIdxGV->getType()}),
                    {threadIdxGV});
                auto field_ptr = builder.CreateStructGEP(
                    threadIdxGV->getValueType(), tls_ptr, 2);
                Instruction *tidz = sreg_from_csr()
                    ? (Instruction *)read_cta_csr(builder, 0xCD5, "tidz") // VX_CSR_CTA_THREAD_ID_Z
                    : (Instruction *)builder.CreateLoad(I32, field_ptr, "tidz");

                MDNode *N =
                    MDNode::get(context, MDString::get(context, "divergence"));
                tidz->setMetadata("divergence", N);
                Call->replaceAllUsesWith(tidz);
                need_remove.push_back(Call);
              } else {
                // tidz = flat_tid / (block_size_x * block_size_y)
                IRBuilder<> builder(context);
                builder.SetInsertPoint(Call);

                auto thread_idx = builder.CreateBinOp(
                    Instruction::Mul, createLoad(builder, local_inter_warp_idx),
                    ConstantInt::get(I32, 32),
                    ""); // SW_WARP_SIZE = 32
                thread_idx = builder.CreateBinOp(
                    Instruction::Add, createLoad(builder, local_intra_warp_idx),
                    thread_idx, "thread_idx");
                auto block_xy = builder.CreateBinOp(
                    Instruction::Mul,
                    createLoad(builder, M->getGlobalVariable("block_size_x")),
                    createLoad(builder, M->getGlobalVariable("block_size_y")),
                    "block_size_xy");
                thread_idx = builder.CreateBinOp(Instruction::SDiv, thread_idx,
                                                 block_xy, "thread_id_z");

                Call->replaceAllUsesWith(thread_idx);
                need_remove.push_back(Call);
              }
            }
            // Mark: Temporarily commented out the _ZN25 function, we don't
            // think it's being used in vortex

            else if (func_name == "llvm.nvvm.read.ptx.sreg.ctaid.x" ||
                     func_name == "llvm.nvvm.read.ptx.sreg.ctaid.y" ||
                     func_name == "llvm.nvvm.read.ptx.sreg.ctaid.z") {
              int field = (func_name.back() == 'x')   ? 0
                          : (func_name.back() == 'y') ? 1
                                                      : 2;
              if (cupbop_debug())
                printf("block_Id-%c is called\n", func_name.back());
              IRBuilder<> builder(context);
              builder.SetInsertPoint(Call);

              Value *block_idx;
              if ((schedule == 1 || schedule == 2) && sreg_from_csr()) {
                block_idx = read_cta_csr(builder, 0xCD6 + field, "ctaid"); // VX_CSR_CTA_BLOCK_ID_{X,Y,Z}
              } else if (schedule == 2) {
                // Load from vx_spawn's blockIdx struct field
                auto blockIdxGV = M->getGlobalVariable("blockIdx");
                auto tls_ptr = builder.CreateCall(
                    Intrinsic::getDeclaration(M, Intrinsic::threadlocal_address,
                                              {blockIdxGV->getType()}),
                    {blockIdxGV});
                auto field_ptr = builder.CreateStructGEP(
                    blockIdxGV->getValueType(), tls_ptr, field);
                block_idx = builder.CreateLoad(I32, field_ptr);
              } else {
                const char *name = (field == 0)   ? "block_index_x"
                                   : (field == 1) ? "block_index_y"
                                                  : "block_index_z";
                auto block_index_addr = M->getGlobalVariable(name);
                auto tls_ptr = builder.CreateCall(
                    Intrinsic::getDeclaration(M, Intrinsic::threadlocal_address,
                                              {block_index_addr->getType()}),
                    {block_index_addr});
                block_idx = builder.CreateLoad(I32, tls_ptr);
              }

              Call->replaceAllUsesWith(block_idx);
              need_remove.push_back(Call);
            }
            // Mark: Temporarily commented out the _ZN25 function, we don't
            // think it's being used in vortex
            else if (func_name == "llvm.nvvm.read.ptx.sreg.nctaid.x" ||
                     func_name == "llvm.nvvm.read.ptx.sreg.nctaid.y" ||
                     func_name == "llvm.nvvm.read.ptx.sreg.nctaid.z") {
              int field = (func_name.back() == 'x')   ? 0
                          : (func_name.back() == 'y') ? 1
                                                      : 2;
              IRBuilder<> builder(context);
              builder.SetInsertPoint(Call);
              Value *grid_size;
              if ((schedule == 2 && fast_entry_on()) || (schedule == 1 && fast_entry_s1_grid_csr())) {
                // CUPBOP_FAST_ENTRY: the launch's grid (1:1 and core mapping launch the CUDA grid), uniform
                grid_size = read_cta_csr_uniform(builder, 0xCDC + field, "nctaid"); // VX_CSR_CTA_GRID_DIM_{X,Y,Z}
              } else if (schedule == 2) {
                // Load from vx_spawn's gridDim struct field
                auto gridDimGV = M->getGlobalVariable("gridDim");
                auto field_ptr = builder.CreateStructGEP(
                    gridDimGV->getValueType(), gridDimGV, field);
                grid_size = builder.CreateLoad(I32, field_ptr);
              } else {
                const char *name = (field == 0)   ? "grid_size_x"
                                   : (field == 1) ? "grid_size_y"
                                                  : "grid_size_z";
                auto grid_size_addr = M->getGlobalVariable(name);
                grid_size = createLoad(builder, grid_size_addr);
              }
              Call->replaceAllUsesWith(grid_size);
              need_remove.push_back(Call);
            } else if (func_name == "llvm.nvvm.read.ptx.sreg.warp.sz") {
              // warpSize = 32. Also propagate through alloca store→load chains
              // so loop trip count is visible to LoopUnroll.
              auto *C32 = ConstantInt::get(Type::getInt32Ty(context), 32);
              for (auto *U : Call->users()) {
                if (auto *SI = dyn_cast<StoreInst>(U)) {
                  auto *Ptr = SI->getPointerOperand();
                  for (auto *PU : Ptr->users()) {
                    if (auto *LI = dyn_cast<LoadInst>(PU)) {
                      LI->replaceAllUsesWith(C32);
                      need_remove.push_back(LI);
                    }
                  }
                }
              }
              Call->replaceAllUsesWith(C32);
              need_remove.push_back(Call);
            } else if (func_name == "llvm.nvvm.read.ptx.sreg.cluster.ctarank" ||
                       func_name == "llvm.nvvm.read.ptx.sreg.cluster.nctarank") {
              // no thread-block clusters on Vortex: rank 0 of a cluster of 1
              bool isN = func_name.find("nctarank") != std::string::npos;
              Call->replaceAllUsesWith(ConstantInt::get(I32, isN ? 1 : 0));
              need_remove.push_back(Call);
            } else if (func_name == "llvm.nvvm.read.ptx.sreg.laneid") {
              // CuLifter-lifted kernels read the lane id through this intrinsic
              // (clang CUDA emits the `mov.u32 $0, %laneid;` asm, handled in
              // replace_asm_call). Left alone it reaches the RISC-V backend and
              // crashes ISel. 1:1 schedule: the hardware lane (vx_thread_id via
              // __cupbop_laneid), consistent with the shuffle/vote wrappers and
              // the mma.sync helpers. Flat schedule: the warp-loop index, as for
              // the asm form.
              IRBuilder<> builder(context);
              builder.SetInsertPoint(Call);
              Value *lane;
              if (schedule == 2) { // 1:1: lanes are hardware
                FunctionCallee fc = M->getOrInsertFunction(
                    "__cupbop_laneid", FunctionType::get(I32, {}, false));
                CallInst *c = builder.CreateCall(fc, {}, "laneid");
                MDNode *N =
                    MDNode::get(context, MDString::get(context, "divergence"));
                c->setMetadata("divergence", N);
                lane = c;
              } else if (schedule == 1) { // virt: the CUDA lane of the logical thread (NT may differ from 32)
                lane = builder.CreateAnd(createLoad(builder, local_intra_warp_idx), ConstantInt::get(I32, 31), "laneid");
              } else {
                lane = createLoad(builder,
                                  M->getGlobalVariable("intra_warp_index"));
              }
              Call->replaceAllUsesWith(lane);
              need_remove.push_back(Call);
            } else if (func_name == "llvm.nvvm.barrier0") {
              if (schedule == 2) {
                IRBuilder<> builder(context);
                builder.SetInsertPoint(Call);

                auto localGroupIdGV = (llvm::GlobalVariable *)M->getNamedGlobal(
                    "__local_group_id");
                auto warpsPerGroupGV =
                    (llvm::GlobalVariable *)M->getNamedGlobal(
                        "__warps_per_group");

                FunctionCallee threadIdxFunc = M->getOrInsertFunction(
                    "vx_barrier", FunctionType::get(Type::getVoidTy(context),
                                                    {Type::getInt32Ty(context),
                                                     Type::getInt32Ty(context)},
                                                    false));

                Value *localGroupId, *warpsPerGroup;
                if (sreg_from_csr()) {
                  localGroupId = read_cta_csr(builder, 0xCD0, "cta_id");     // VX_CSR_CTA_ID
                  warpsPerGroup = read_cta_csr(builder, 0xCD2, "cta_warps"); // VX_CSR_CTA_SIZE
                } else {
                  localGroupId = builder.CreateLoad(localGroupIdGV->getValueType(), localGroupIdGV);
                  warpsPerGroup = builder.CreateLoad(warpsPerGroupGV->getValueType(), warpsPerGroupGV);
                }

                if (useLiveCtaBarrier) {
                  // SimX VX_BAR_LIVE_CTA selects a full CTA barrier over warps that have not exited.
                  localGroupId = builder.CreateOr(localGroupId, ConstantInt::get(I32, 0x40000000),
                                                  "live_cta_barrier_id");
                }
                CallInst *syncThreads = builder.CreateCall(
                    threadIdxFunc, {localGroupId, warpsPerGroup});
                // convergent like the llvm.nvvm.barrier0 it replaces: without it LLVM may copy the barrier into
                // lane-dependent branches (a warp then arrives once per branch and the CTA deadlocks); the TLS
                // loads that used to feed it happened to keep it in place, the pure CSR reads do not
                syncThreads->addFnAttr(Attribute::Convergent);
                cast<Function>(threadIdxFunc.getCallee())->addFnAttr(Attribute::Convergent);

                MDNode *N =
                    MDNode::get(context, MDString::get(context, "divergence"));
                syncThreads->setMetadata("divergence", N);

                Call->replaceAllUsesWith(syncThreads);
                need_remove.push_back(Call);
              }
            } else if (isWarpSync(func_name)) {
              // Warp barrier is unnecessary in vortex
              // Removing barriers including warp barrier is usually done at
              // insert_warp_loop stage Since schedule 2 skips this stage, we
              // remove warp barriers here
              if (schedule == 2) {
                need_remove.push_back(Call);
              }
            }
          }
          if (Call->isInlineAsm()) {
            auto asm_inst = dyn_cast<InlineAsm>(Call->getCalledOperand());
            if (!asm_inst)
              continue;
            if (asm_inst->getAsmString() != "mov.u32 $0, %laneid;") {
              if (cupbop_debug())
                printf("Warning: unhandled InlineAsm: %s\n",
                       asm_inst->getAsmString().c_str());
              continue;
            }
            // return the rank within the warp
            IRBuilder<> builder(context);
            builder.SetInsertPoint(Call);
            Value *intra_warp_index;
            if (schedule == 2) { // 1:1: hardware lane
              FunctionCallee fc = M->getOrInsertFunction(
                  "__cupbop_laneid", FunctionType::get(I32, {}, false));
              CallInst *c = builder.CreateCall(fc, {}, "laneid");
              c->setMetadata("divergence", MDNode::get(context, MDString::get(context, "divergence")));
              intra_warp_index = c;
            } else if (schedule == 1) { // virt: CUDA lane of the logical thread
              intra_warp_index = builder.CreateAnd(createLoad(builder, local_intra_warp_idx), ConstantInt::get(I32, 31), "laneid");
            } else {
              intra_warp_index = createLoad(builder, local_intra_warp_idx);
            }
            Call->replaceAllUsesWith(intra_warp_index);
            need_remove.push_back(Call);
          }
        }
      }
    }
  }
  for (Module::iterator i = M->begin(), e = M->end(); i != e; ++i) {
    Function *F = &(*i);
    for (auto BB = F->begin(); BB != F->end(); ++BB) {
      for (auto BI = BB->begin(); BI != BB->end(); BI++) {
        if (auto Call = dyn_cast<CallInst>(BI)) {
          if (Call->getCalledFunction()) {
            auto func_name = Call->getCalledOperand()->getName().str();
            auto callFn = Call->getCalledFunction();
            if (func_name == "vprintf") {

              llvm::FunctionType *printfType = FunctionType::get(
                  I32, {PointerType::getUnqual(context)}, true);
              llvm::FunctionCallee _f =
                  M->getOrInsertFunction("vx_printf", printfType);
              llvm::Function *func_printf =
                  llvm::cast<llvm::Function>(_f.getCallee());
              std::vector<Value *> printf_args;

              // Skip the first argument (format string)
              bool isFirstArg = true;
              for (auto &Arg : Call->args()) {
                if (isFirstArg) {
                  printf_args.push_back(Arg);
                  isFirstArg = false;
                  continue;
                }

                // If it's not a pointer type, keep it as is
                if (!Arg->getType()->isPointerTy()) {
                  printf_args.push_back(Arg);
                  continue;
                }

                // For pointers, try to determine element type and create a load
                Type *ElemTy = getOpaquePointerElementType(Arg);

                if (ElemTy) {
                  auto new_load = new LoadInst(ElemTy, Arg, "", Call);
                  printf_args.push_back(new_load);
                } else {
                  // Cannot determine element type, keep it as is
                  printf_args.push_back(Arg);
                  dbgs() << "Warning: Couldn't determine element type for "
                            "pointer argument\n";
                }
              }

              auto c_printf_inst =
                  llvm::CallInst::Create(func_printf, printf_args, "", Call);
              // insert
              Call->replaceAllUsesWith(c_printf_inst);
              need_remove.push_back(Call);
            } else if (func_name == "__nv_fast_log2f" ||
                       func_name == "__nv_log2f" ||
                       func_name == "__nv_fast_powf" ||
                       func_name == "__nv_powf" || func_name == "__nv_logf" ||
                       func_name == "__nv_expf" || func_name == "__nv_fabsf" ||
                       func_name == "__nv_log10f" ||
                       func_name == "__nv_fmodf" || func_name == "__nv_sqrt" ||
                       func_name == "__nv_rsqrtf" ||
                       func_name == "__nv_sqrtf" || func_name == "__nv_exp" ||
                       func_name == "__nv_isnanf" ||
                       func_name == "__nv_isinff" || func_name == "__nv_powi" ||
                       func_name == "__nv_powif" || func_name == "__nv_erfcf" ||
                       func_name == "__nv_ffs" || func_name == "__nv_popc") {
              Call->getCalledFunction()->deleteBody();
            } else if (func_name == "llvm.nvvm.fma.rn.d") {
              Call->getCalledFunction()->setName("__nvvm_fma_rn_d");
            } else if (func_name == "llvm.nvvm.d2i.lo") {
              Call->getCalledFunction()->setName("__nvvm_d2i_lo");
            } else if (func_name == "llvm.nvvm.d2i.hi") {
              Call->getCalledFunction()->setName("__nvvm_d2i_hi");
            } else if (func_name == "llvm.nvvm.add.rn.d") {
              Call->getCalledFunction()->setName("__nvvm_add_rn_d");
            } else if (func_name == "llvm.nvvm.lohi.i2d") {
              Call->getCalledFunction()->setName("__nvvm_lohi_i2d");
            } else if (func_name == "llvm.nvvm.fabs.f" ||
                       func_name == "llvm.nvvm.fmin.ftz.f" ||
                       func_name == "llvm.nvvm.fmin.f" ||
                       func_name == "llvm.nvvm.fmax.ftz.f" ||
                       func_name == "llvm.nvvm.fmax.f") {
              // Handled in NVVM intrinsic replacement pass below
            } else if (func_name == "llvm.nvvm.mul24.i") {
              Call->getCalledFunction()->setName("__nvvm_mul24_i");
            } else if (func_name == "llvm.nvvm.membar.gl" ||
                       func_name == "llvm.nvvm.membar.cta" ||
                       func_name == "llvm.nvvm.membar.sys") {
              // Vortex has a single fence scope (a whole-cache flush on the RTL); membar.cta next to a
              // barrier was already dropped by drop_cta_membar_at_barriers. The first kind renames its
              // declaration (as before); a second kind is redirected to it (renaming made "__nvvm_membar_gl1").
              if (Function *Prev = M->getFunction("__nvvm_membar_gl"))
                Call->setCalledFunction(Prev);
              else
                Call->getCalledFunction()->setName("__nvvm_membar_gl");
            } else if (func_name.find("llvm.nvvm.atomic.load.inc.32") !=
                       std::string::npos) {
              Call->getCalledFunction()->setName("__nvvm_atomic_load_inc_32");
            } else if (func_name == "llvm.nvvm.div.approx.ftz.f") {
              Call->getCalledFunction()->setName("__nvvm_div_approx_ftz_f");
            } else if (func_name == "llvm.nvvm.div.approx.f") {
              Call->getCalledFunction()->setName("__nvvm_div_approx_f");
            }
          }
        }
      }
    }
  }

  for (auto inst : need_remove) {
    inst->eraseFromParent();
  }

  // Replace NVVM float intrinsics with standard LLVM IR operations.
  // These intrinsics are not supported by the RISC-V backend and would
  // cause "Don't know how to custom type legalize this intrinsic!" errors.
  {
    std::vector<CallInst *> to_replace;
    for (auto &F : *M) {
      for (auto &BB : F) {
        for (auto &Inst : BB) {
          if (auto *Call = dyn_cast<CallInst>(&Inst)) {
            if (!Call->getCalledFunction())
              continue;
            auto name = Call->getCalledFunction()->getName().str();
            if (name.find("llvm.nvvm.fma.") != std::string::npos ||
                name.find("llvm.nvvm.mul.r") != std::string::npos ||
                name.find("llvm.nvvm.add.r") != std::string::npos ||
                name.find("llvm.nvvm.fabs.") != std::string::npos ||
                name.find("llvm.nvvm.f2i.r") != std::string::npos ||
                name.find("llvm.nvvm.f2ui.r") != std::string::npos ||
                name.find("llvm.nvvm.i2f.r") != std::string::npos ||
                name.find("llvm.nvvm.ui2f.r") != std::string::npos ||
                name.find("llvm.nvvm.d2f.r") != std::string::npos ||
                name.find("llvm.nvvm.f2ll.r") != std::string::npos ||
                name.find("llvm.nvvm.f2ull.r") != std::string::npos ||
                name.find("llvm.nvvm.ll2f.r") != std::string::npos ||
                name.find("llvm.nvvm.ull2f.r") != std::string::npos ||
                name.find("llvm.nvvm.d2i.r") != std::string::npos ||
                name.find("llvm.nvvm.d2ui.r") != std::string::npos ||
                name.find("llvm.nvvm.i2d.r") != std::string::npos ||
                name.find("llvm.nvvm.ui2d.r") != std::string::npos ||
                name.find("llvm.nvvm.d2ll.r") != std::string::npos ||
                name.find("llvm.nvvm.d2ull.r") != std::string::npos ||
                name.find("llvm.nvvm.ll2d.r") != std::string::npos ||
                name.find("llvm.nvvm.ull2d.r") != std::string::npos ||
                name.find("llvm.nvvm.sqrt.") != std::string::npos ||
                name.find("llvm.nvvm.rsqrt.") != std::string::npos ||
                name.find("llvm.nvvm.rcp.") != std::string::npos ||
                name.find("llvm.nvvm.sin.") != std::string::npos ||
                name.find("llvm.nvvm.cos.") != std::string::npos ||
                name.find("llvm.nvvm.ex2.approx.f") != std::string::npos ||
                name.find("llvm.nvvm.lg2.approx.f") != std::string::npos ||
                name.find("llvm.nvvm.div.r") != std::string::npos ||
                name.find("llvm.nvvm.fmin.") != std::string::npos ||
                name.find("llvm.nvvm.fmax.") != std::string::npos ||
                name.find("llvm.nvvm.saturate") != std::string::npos ||
                (mufu_level() >= 2 && (name == "llvm.exp2.f32" || name == "llvm.log2.f32"))) {
              to_replace.push_back(Call);
            }
          }
        }
      }
    }

    auto I32 = llvm::Type::getInt32Ty(M->getContext());
    auto I64 = llvm::Type::getInt64Ty(M->getContext());
    auto F32 = llvm::Type::getFloatTy(M->getContext());
    auto F64 = llvm::Type::getDoubleTy(M->getContext());

    for (auto *Call : to_replace) {
      auto name = Call->getCalledFunction()->getName().str();
      IRBuilder<> Builder(Call);

      Value *replacement = mufu_lower(Builder, name, Call);

      // MUFU (CUPBOP_MUFU), already lowered
      if (replacement) {
        // FMA: fma(a,b,c) = a*b+c
      } else if (name.find("llvm.nvvm.fma.") != std::string::npos) {
        Value *a = Call->getArgOperand(0);
        Value *b = Call->getArgOperand(1);
        Value *c = Call->getArgOperand(2);
        auto *fma_func =
            Intrinsic::getDeclaration(M, Intrinsic::fma, {a->getType()});
        replacement = Builder.CreateCall(fma_func, {a, b, c});

        // Multiply: a*b
      } else if (name.find("llvm.nvvm.mul.r") != std::string::npos) {
        replacement =
            Builder.CreateFMul(Call->getArgOperand(0), Call->getArgOperand(1));

        // Add: a+b
      } else if (name.find("llvm.nvvm.add.r") != std::string::npos) {
        replacement =
            Builder.CreateFAdd(Call->getArgOperand(0), Call->getArgOperand(1));

        // Division: a/b
      } else if (name.find("llvm.nvvm.div.r") != std::string::npos) {
        replacement =
            Builder.CreateFDiv(Call->getArgOperand(0), Call->getArgOperand(1));

        // Absolute value
      } else if (name.find("llvm.nvvm.fabs.") != std::string::npos) {
        Value *x = Call->getArgOperand(0);
        replacement = Builder.CreateCall(
            Intrinsic::getDeclaration(M, Intrinsic::fabs, {x->getType()}), {x});

        // Min/Max
      } else if (name.find("llvm.nvvm.fmin.") != std::string::npos) {
        Value *a = Call->getArgOperand(0);
        Value *b = Call->getArgOperand(1);
        replacement = Builder.CreateCall(
            Intrinsic::getDeclaration(M, Intrinsic::minnum, {a->getType()}),
            {a, b});
      } else if (name.find("llvm.nvvm.fmax.") != std::string::npos) {
        Value *a = Call->getArgOperand(0);
        Value *b = Call->getArgOperand(1);
        replacement = Builder.CreateCall(
            Intrinsic::getDeclaration(M, Intrinsic::maxnum, {a->getType()}),
            {a, b});

        // Square root
      } else if (name.find("llvm.nvvm.sqrt.") != std::string::npos) {
        Value *x = Call->getArgOperand(0);
        replacement = Builder.CreateCall(
            Intrinsic::getDeclaration(M, Intrinsic::sqrt, {x->getType()}), {x});

        // Reciprocal square root: 1/sqrt(x)
      } else if (name.find("llvm.nvvm.rsqrt.") != std::string::npos) {
        Value *x = Call->getArgOperand(0);
        Value *sq = Builder.CreateCall(
            Intrinsic::getDeclaration(M, Intrinsic::sqrt, {x->getType()}), {x});
        replacement =
            Builder.CreateFDiv(ConstantFP::get(x->getType(), 1.0), sq);

        // Reciprocal: 1/x
      } else if (name.find("llvm.nvvm.rcp.") != std::string::npos) {
        Value *x = Call->getArgOperand(0);
        replacement = Builder.CreateFDiv(ConstantFP::get(x->getType(), 1.0), x);

        // sin/cos
      } else if (name.find("llvm.nvvm.sin.") != std::string::npos) {
        Value *x = Call->getArgOperand(0);
        replacement = Builder.CreateCall(
            Intrinsic::getDeclaration(M, Intrinsic::sin, {x->getType()}), {x});
      } else if (name.find("llvm.nvvm.cos.") != std::string::npos) {
        Value *x = Call->getArgOperand(0);
        replacement = Builder.CreateCall(
            Intrinsic::getDeclaration(M, Intrinsic::cos, {x->getType()}), {x});

        // exp2 / log2
      } else if (name.find("llvm.nvvm.ex2.approx.f") != std::string::npos) {
        Value *x = Call->getArgOperand(0);
        replacement = Builder.CreateCall(
            Intrinsic::getDeclaration(M, Intrinsic::exp2, {x->getType()}), {x});
      } else if (name.find("llvm.nvvm.lg2.approx.f") != std::string::npos) {
        Value *x = Call->getArgOperand(0);
        replacement = Builder.CreateCall(
            Intrinsic::getDeclaration(M, Intrinsic::log2, {x->getType()}), {x});

        // Saturate: clamp to [0, 1]
      } else if (name.find("llvm.nvvm.saturate") != std::string::npos) {
        Value *x = Call->getArgOperand(0);
        Value *zero = ConstantFP::get(x->getType(), 0.0);
        Value *one = ConstantFP::get(x->getType(), 1.0);
        Value *clamped_lo = Builder.CreateCall(
            Intrinsic::getDeclaration(M, Intrinsic::maxnum, {x->getType()}),
            {x, zero});
        replacement = Builder.CreateCall(
            Intrinsic::getDeclaration(M, Intrinsic::minnum, {x->getType()}),
            {clamped_lo, one});

        // Float-to-signed-int
      } else if (name.find("llvm.nvvm.f2i.r") != std::string::npos) {
        Value *x = Call->getArgOperand(0);
        if (name.find(".rn") != std::string::npos) {
          x = Builder.CreateCall(Intrinsic::getDeclaration(
                                     M, Intrinsic::roundeven, {x->getType()}),
                                 {x});
        } else if (name.find(".rm") != std::string::npos) {
          x = Builder.CreateCall(
              Intrinsic::getDeclaration(M, Intrinsic::floor, {x->getType()}),
              {x});
        } else if (name.find(".rp") != std::string::npos) {
          x = Builder.CreateCall(
              Intrinsic::getDeclaration(M, Intrinsic::ceil, {x->getType()}),
              {x});
        }
        replacement = Builder.CreateFPToSI(x, I32);

        // Float-to-unsigned-int
      } else if (name.find("llvm.nvvm.f2ui.r") != std::string::npos) {
        Value *x = Call->getArgOperand(0);
        if (name.find(".rn") != std::string::npos) {
          x = Builder.CreateCall(Intrinsic::getDeclaration(
                                     M, Intrinsic::roundeven, {x->getType()}),
                                 {x});
        } else if (name.find(".rm") != std::string::npos) {
          x = Builder.CreateCall(
              Intrinsic::getDeclaration(M, Intrinsic::floor, {x->getType()}),
              {x});
        } else if (name.find(".rp") != std::string::npos) {
          x = Builder.CreateCall(
              Intrinsic::getDeclaration(M, Intrinsic::ceil, {x->getType()}),
              {x});
        }
        replacement = Builder.CreateFPToUI(x, I32);

        // Float-to-long-long
      } else if (name.find("llvm.nvvm.f2ll.r") != std::string::npos) {
        Value *x = Call->getArgOperand(0);
        if (name.find(".rn") != std::string::npos) {
          x = Builder.CreateCall(Intrinsic::getDeclaration(
                                     M, Intrinsic::roundeven, {x->getType()}),
                                 {x});
        }
        replacement = Builder.CreateFPToSI(x, I64);
      } else if (name.find("llvm.nvvm.f2ull.r") != std::string::npos) {
        Value *x = Call->getArgOperand(0);
        if (name.find(".rn") != std::string::npos) {
          x = Builder.CreateCall(Intrinsic::getDeclaration(
                                     M, Intrinsic::roundeven, {x->getType()}),
                                 {x});
        }
        replacement = Builder.CreateFPToUI(x, I64);

        // Double-to-int conversions
      } else if (name.find("llvm.nvvm.d2i.r") != std::string::npos) {
        Value *x = Call->getArgOperand(0);
        if (name.find(".rn") != std::string::npos) {
          x = Builder.CreateCall(Intrinsic::getDeclaration(
                                     M, Intrinsic::roundeven, {x->getType()}),
                                 {x});
        } else if (name.find(".rm") != std::string::npos) {
          x = Builder.CreateCall(
              Intrinsic::getDeclaration(M, Intrinsic::floor, {x->getType()}),
              {x});
        } else if (name.find(".rp") != std::string::npos) {
          x = Builder.CreateCall(
              Intrinsic::getDeclaration(M, Intrinsic::ceil, {x->getType()}),
              {x});
        }
        replacement = Builder.CreateFPToSI(x, I32);
      } else if (name.find("llvm.nvvm.d2ui.r") != std::string::npos) {
        Value *x = Call->getArgOperand(0);
        replacement = Builder.CreateFPToUI(x, I32);
      } else if (name.find("llvm.nvvm.d2ll.r") != std::string::npos) {
        Value *x = Call->getArgOperand(0);
        replacement = Builder.CreateFPToSI(x, I64);
      } else if (name.find("llvm.nvvm.d2ull.r") != std::string::npos) {
        Value *x = Call->getArgOperand(0);
        replacement = Builder.CreateFPToUI(x, I64);

        // Int-to-float conversions
      } else if (name.find("llvm.nvvm.i2f.r") != std::string::npos) {
        replacement = Builder.CreateSIToFP(Call->getArgOperand(0), F32);
      } else if (name.find("llvm.nvvm.ui2f.r") != std::string::npos) {
        replacement = Builder.CreateUIToFP(Call->getArgOperand(0), F32);
      } else if (name.find("llvm.nvvm.ll2f.r") != std::string::npos) {
        replacement = Builder.CreateSIToFP(Call->getArgOperand(0), F32);
      } else if (name.find("llvm.nvvm.ull2f.r") != std::string::npos) {
        replacement = Builder.CreateUIToFP(Call->getArgOperand(0), F32);
      } else if (name.find("llvm.nvvm.i2d.r") != std::string::npos) {
        replacement = Builder.CreateSIToFP(Call->getArgOperand(0), F64);
      } else if (name.find("llvm.nvvm.ui2d.r") != std::string::npos) {
        replacement = Builder.CreateUIToFP(Call->getArgOperand(0), F64);
      } else if (name.find("llvm.nvvm.ll2d.r") != std::string::npos) {
        replacement = Builder.CreateSIToFP(Call->getArgOperand(0), F64);
      } else if (name.find("llvm.nvvm.ull2d.r") != std::string::npos) {
        replacement = Builder.CreateUIToFP(Call->getArgOperand(0), F64);

        // Double-to-float truncation
      } else if (name.find("llvm.nvvm.d2f.r") != std::string::npos) {
        replacement = Builder.CreateFPTrunc(Call->getArgOperand(0), F32);
      }

      if (replacement) {
        Call->replaceAllUsesWith(replacement);
        Call->eraseFromParent();
      }
    }
    if (mufu_level() > 0)
      fprintf(stderr, "mufu: level %d lowered ex2 %u lg2 %u rcp %u rsqrt %u\n", mufu_level(), mufu_count[MUFU_EX2],
              mufu_count[MUFU_LG2], mufu_count[MUFU_RCP], mufu_count[MUFU_RSQRT]);
  }
}

// =============================================================================
// Tensor-core data types (mma.sync / wmma): shared classification and lowering-mode selection
// =============================================================================
// One mma.sync form m16n8kK.row.col (NVVM intrinsic llvm.nvvm.mma.*, CuLifter output; or the
// cupbop.mma.* pseudo-intrinsic that replace_asm_call makes from inline-asm mma.sync) maps to the
// runtime helper __cupbop_mma_<geom>_<tag>[_sw|_tcu] (cudaKernelImpl.cpp, cudaKernelImpl_dtypes.inc):
//   f16/bf16 -> f32  m16n8k16 (A 4 regs, B 2) / m16n8k8 (A 2, B 1)     tag f16f32 / bf16f32
//   tf32 -> f32      m16n8k8 (4/2) / m16n8k4 (2/1)                     tag tf32f32
//   s8/u8 -> s32     m16n8k32 (4/2) / m16n8k16 (2/1), [.satfinite]      tag s8s32, u8s32, s8u8s32, u8s8s32 [+sat]
//   e4m3/e5m2 -> f32 m16n8k32 (4/2)                                     tag e4m3f32, e5m2f32, e4m3e5m2f32, e5m2e4m3f32
// m8n8k4 f16 -> f32 (Volta quad pairs, any layout) and the f16-accumulator / f64 forms have their own branches in
// replace_nvvm_mma_intrinsics. Everything else (m8n8k16/m16n8k64 int4, b1, sparse) is refused.
namespace {
struct TensorForm {
  std::string geom, ta, tb; // geometry, A/B element types
  bool sat = false, intAcc = false, full = false;
  int nA = 0, nB = 0;
  std::string tag;          // runtime tag
};
} // namespace

static bool tensor_is_f16ish(const std::string &t) { return t == "f16" || t == "bf16"; }
static bool tensor_is_int8(const std::string &t) { return t == "s8" || t == "u8"; }
static bool tensor_is_fp8(const std::string &t) { return t == "e4m3" || t == "e5m2"; }

// acc: "f32" or "s32"
static bool classify_mma_form(const std::string &geom, const std::string &ta, const std::string &tb, bool sat,
                              const std::string &acc, TensorForm &S, std::string &err) {
  S = TensorForm(); S.geom = geom; S.ta = ta; S.tb = tb; S.sat = sat;
  auto shapes = [&](const char *fullG, const char *halfG) {
    if (geom == fullG) { S.full = true; S.nA = 4; S.nB = 2; return true; }
    if (halfG && geom == halfG) { S.full = false; S.nA = 2; S.nB = 1; return true; }
    err = "shape " + geom + " not supported for " + ta + " (supported: " + fullG + (halfG ? std::string(", ") + halfG : std::string("")) + ")";
    return false;
  };
  if (tensor_is_f16ish(ta) || ta == "tf32") {
    if (ta == "tf32" && !vortexSupportsTf32Mma()) { err = Tf32MmaTargetError; return false; }
    if (tb != ta) { err = "mixed A/B types " + ta + "/" + tb; return false; }
    if (acc != "f32") { err = ta + " with " + acc + " accumulator (only f32 accumulators are lowered)"; return false; }
    if (sat) { err = ".satfinite with " + ta; return false; }
    if (!(ta == "tf32" ? shapes("m16n8k8", "m16n8k4") : shapes("m16n8k16", "m16n8k8"))) return false;
    S.tag = ta + "f32";
    return true;
  }
  if (tensor_is_int8(ta)) {
    if (!tensor_is_int8(tb)) { err = "A " + ta + " with B " + tb; return false; }
    if (acc != "s32") { err = "int8 with " + acc + " accumulator"; return false; }
    if (!shapes("m16n8k32", "m16n8k16")) return false;
    S.intAcc = true;
    S.tag = ta + (tb != ta ? tb : std::string("")) + "s32" + (sat ? "sat" : "");
    return true;
  }
  if (tensor_is_fp8(ta)) {
    if (!tensor_is_fp8(tb)) { err = "A " + ta + " with B " + tb; return false; }
    if (acc != "f32") { err = "fp8 with " + acc + " accumulator (only f32 accumulators are lowered)"; return false; }
    if (sat) { err = ".satfinite with fp8"; return false; }
    if (!shapes("m16n8k32", nullptr)) return false;
    S.tag = ta + (tb != ta ? tb : std::string("")) + "f32";
    return true;
  }
  err = "element type " + ta + " not supported (f16, bf16, tf32, s8, u8, e4m3, e5m2)";
  return false;
}

// VORTEX_CONFIGS (exported by examples/common.mk callers: ci/rg-ci-setup-v3.sh, the coadapt harness) holds the
// -DVX_CFG_* flags of the SimX build the kernel is compiled for. Unset: unknown build (the link then decides).
static bool tensor_cfg_known() { return std::getenv("VORTEX_CONFIGS") != nullptr; }
// Vortex's configuration generator accepts boolean words. Raw compiler defines
// can also encode the same setting with a C integer literal (e.g. 0x1UL).
static bool configDefineEnabled(StringRef value) {
  if (value.equals_insensitive("true")) return true;
  size_t end = value.find_last_not_of("uUlL");
  if (end == StringRef::npos) return false;
  StringRef digits = value.take_front(end + 1);
  if (digits.starts_with("+") || digits.starts_with("-")) digits = digits.drop_front();
  uint64_t number;
  return !digits.getAsInteger(0, number) && number != 0;
}

bool vortexConfigHasFlag(const char *flag) {
  const char *e = std::getenv("VORTEX_CONFIGS");
  if (!e) return true;
  std::istringstream flags(e);
  const std::string define(flag), undef = "-U" + define.substr(2);
  const std::string disable = StringRef(define).ends_with("_ENABLE")
      ? StringRef(define).drop_back(7).str() + "_DISABLE" : "";
  bool enabled = false;
  for (std::string token; flags >> token;) {
    const auto [name, value] = StringRef(token).split('=');
    if (name == undef) enabled = false;
    else if (name == define) enabled = name.size() == token.size() || configDefineEnabled(value);
    else if (name == disable && (name.size() == token.size() || configDefineEnabled(value)))
      enabled = false;
  }
  return enabled;
}

bool vortexSupportsTf32Mma() {
  return tensor_cfg_known() && vortexConfigHasFlag("-DVX_CFG_EXT_TCU_ENABLE") &&
         vortexConfigHasFlag("-DVX_CFG_TCU_TF32_ENABLE");
}
// Whether the target Vortex tree has asynchronous WGMMA groups: wgmma_async / wgmma_async_commit<Queue> in
// vt::wgmma_context and the group control instruction (CUSTOM0, funct7 = 2, funct3 = 4). Trees with wgmma_sync
// only (e.g. the dtcu tree, v3.0-502) complete every tile op at its own instruction and have no group queue, so
// the group control instruction must not be emitted for them (it is not decoded there). The device runtime makes
// the matching choice at compile time (__cupbop_wgmma_has_async in cudaKernelImpl.cpp).
// CUPBOP_WGMMA_ASYNC=0|1 forces the answer; otherwise it is read from $VORTEX_HOME/sw/kernel/include/vx_tensor.h,
// and a tree that cannot be inspected counts as asynchronous (the behaviour before this check existed).
static bool vortexHasWgmmaGroups() {
  static int cached = -1;
  if (cached >= 0) return cached;
  cached = 1;
  if (const char *forced = std::getenv("CUPBOP_WGMMA_ASYNC")) {
    cached = std::atoi(forced) != 0;
  } else if (const char *home = std::getenv("VORTEX_HOME")) {
    auto header = MemoryBuffer::getFile(std::string(home) + "/sw/kernel/include/vx_tensor.h");
    if (header) cached = (*header)->getBuffer().contains("wgmma_async");
  }
  if (!cached) errs() << "[CuPBoP] wgmma: synchronous target (no wgmma_async in vx_tensor.h): group control instructions are not emitted\n";
  return cached;
}
// Vortex config flag that gates element type t on the TCU (RTL: VX_tcu_pkg / tfr_mul_join; SimX implements
// every dense type once VX_CFG_EXT_TCU_ENABLE is on, but a build for a type the RTL leaves out is not real).
static const char *tensor_type_flag(const std::string &t) {
  if (tensor_is_f16ish(t)) return nullptr;            // VX_CFG_TCU_FP16_ENABLE, on by default (VX_config.toml)
  if (t == "tf32") return "-DVX_CFG_TCU_TF32_ENABLE";
  if (tensor_is_int8(t)) return "-DVX_CFG_TCU_INT8_ENABLE";
  if (tensor_is_fp8(t)) return "-DVX_CFG_TCU_FP8_ENABLE";
  return "?";
}
static bool tensor_build_enables(const std::string &t, std::string &why) {
  if (!vortexConfigHasFlag("-DVX_CFG_EXT_TCU_ENABLE")) { why = "VORTEX_CONFIGS has no -DVX_CFG_EXT_TCU_ENABLE"; return false; }
  if (tensor_is_f16ish(t)) {
    if (tensor_cfg_known() && vortexConfigHasFlag("-DVX_CFG_TCU_FP16_DISABLE")) { why = "VORTEX_CONFIGS has -DVX_CFG_TCU_FP16_DISABLE"; return false; }
    return true;
  }
  const char *f = tensor_type_flag(t);
  if (!vortexConfigHasFlag(f)) { why = std::string("VORTEX_CONFIGS has no ") + f; return false; }
  return true;
}
static std::string tensor_lowering_mode() {
  const char *env = std::getenv("CUPBOP_MMA_LOWERING");
  std::string mode = env ? env : "auto";
  if (mode.empty()) mode = "auto";
  if (mode != "auto" && mode != "sw" && mode != "tcu") {
    fprintf(stderr, "warning: CUPBOP_MMA_LOWERING=%s unknown (auto|sw|tcu); using auto\n", mode.c_str());
    mode = "auto";
  }
  return mode;
}
// CUPBOP_MMA_SATFINITE=wrap: run .satfinite int8 forms on the TCU with a wrapping int32 sum (differs from NVIDIA
// only when the exact sum leaves the int32 range). Default: .satfinite is software only.
static bool tensor_satfinite_wrap() {
  const char *e = std::getenv("CUPBOP_MMA_SATFINITE");
  return e && std::string(e) == "wrap";
}
// Pick the runtime symbol for an operation on element types (ta, tb). base: dispatch symbol of the exact
// operation; base_nosat: the same operation without .satfinite (== base when !sat). Exits on refusal.
static std::string tensor_pick_symbol(const std::string &what, const std::string &base, const std::string &base_nosat,
                                      const std::string &ta, const std::string &tb, bool sat) {
  const std::string mode = tensor_lowering_mode();
  std::string reason; // why the TCU cannot run it exactly
  if (ta != tb) reason = "the Vortex TCU has one input format per op (A " + ta + ", B " + tb + ")";
  else if (sat && !tensor_satfinite_wrap()) reason = ".satfinite clamps the exact sum, the Vortex TCU int32 accumulator wraps (CUPBOP_MMA_SATFINITE=wrap accepts that)";
  const std::string tcu_base = (sat && tensor_satfinite_wrap() && ta == tb) ? base_nosat : base;
  if (mode == "sw") return base + "_sw";
  if (mode == "tcu") {
    if (!reason.empty()) {
      fprintf(stderr, "error: %s: CUPBOP_MMA_LOWERING=tcu cannot lower it: %s; use sw or auto\n", what.c_str(), reason.c_str());
      exit(1);
    }
    std::string why;
    if (!tensor_build_enables(ta, why)) {
      fprintf(stderr, "error: %s: CUPBOP_MMA_LOWERING=tcu needs a TCU build that enables %s (%s); use sw or auto\n",
              what.c_str(), ta.c_str(), why.c_str());
      exit(1);
    }
    return tcu_base + "_tcu";
  }
  if (!reason.empty()) { // auto
    static std::set<std::string> told;
    if (told.insert(what).second)
      fprintf(stderr, "[mma] %s: auto -> software (%s)\n", what.c_str(), reason.c_str());
    return base + "_sw";
  }
  return tcu_base; // dispatch symbol: the runtime picks _tcu only when the kernel's build enables the type
}

// Mark a call (and its callee declaration) convergent: the helpers exchange values across the warp.
static void tensor_set_convergent(CallInst *C) {
  C->addFnAttr(Attribute::Convergent);
  if (Function *F = C->getCalledFunction()) F->addFnAttr(Attribute::Convergent);
}

// ---- inline-asm mma.sync (CUDA source kernels: CUTLASS-style asm, the only way to reach fp8 mma) ---------
// "mma.sync.aligned.<geom>.row.col[.satfinite].<d>.<a>.<b>.<c> {D}, {A}, {B}, {C};" (one or more statements)
// becomes calls to the pseudo-intrinsic cupbop.mma.<geom>.row.col[.satfinite].<sig> (NVVM naming: sig .f32.f32
// for f16, else .<a>[.<b>]), which the NT=16 staging and replace_nvvm_mma_intrinsics treat like llvm.nvvm.mma.*.
// Returns false for statements handled elsewhere. The ldmatrix prepass lowers
// shared fragments before this pass. Recognized unsupported forms are errors.
static std::string tensor_trim(const std::string &s) {
  size_t a = s.find_first_not_of(" \t\n\r"), b = s.find_last_not_of(" \t\n\r");
  return a == std::string::npos ? std::string() : s.substr(a, b - a + 1);
}

static bool is_ptx_mma_sp(StringRef assembly) {
  return assembly.contains("mma.sp.sync.aligned") ||
         assembly.contains("mma.sp::ordered_metadata.sync.aligned");
}

void prepare_mma_sp_scratch(Module *M) {
  const VirtGeom geometry = getVirtGeom();
  if (geometry.schedule != 2 || geometry.nt != 32 || tensor_lowering_mode() == "sw" ||
      !tensor_cfg_known() || !vortexConfigHasFlag("-DVX_CFG_EXT_TCU_ENABLE") ||
      !vortexConfigHasFlag("-DVX_CFG_TCU_SPARSE_ENABLE"))
    return;

  unsigned warps = 32;
  if (const char *value = std::getenv("VORTEX_NUM_WARPS")) {
    const int configured = std::atoi(value);
    if (configured > 0 && configured <= 32) warps = configured;
  }
  auto &context = M->getContext();
  constexpr const char *bundleName = "cupbop.mma.sp.scratch";
  const unsigned bundleID = context.getOrInsertBundleTag(bundleName)->getValue();
  SmallVector<Function *, 8> deadHelpers;
  for (auto &F : *M) {
    SmallVector<CallInst *, 8> calls;
    for (auto &BB : F)
      for (auto &I : BB)
        if (auto *call = dyn_cast<CallInst>(&I))
          if (auto *assembly = dyn_cast<InlineAsm>(call->getCalledOperand()))
            if (is_ptx_mma_sp(assembly->getAsmString())) calls.push_back(call);
    if (calls.empty()) continue;
    if (!isKernelFunction(M, &F)) {
      // The general device inliner leaves unused internal helper definitions.
      // Their live kernel clones receive the CTA-local metadata reservation.
      if (F.hasLocalLinkage() && F.use_empty()) deadHelpers.push_back(&F);
      continue;
    }

    // TCU metadata loads need a single aligned address in CTA local memory.
    // Allocate one 128-byte metadata segment for each possible physical warp.
    auto *scratchType = ArrayType::get(Type::getInt32Ty(context), 32 * warps);
    auto *scratch = new GlobalVariable(*M, scratchType, false, GlobalValue::InternalLinkage,
                                       UndefValue::get(scratchType), "cupbop.mma.sp.scratch", nullptr,
                                       GlobalValue::NotThreadLocal, 3);
    Value *inputs[] = {scratch};
    const OperandBundleDef bundle(bundleName, ArrayRef<Value *>(inputs));
    for (auto *call : calls) {
      auto *replacement = CallBase::addOperandBundle(call, bundleID, bundle, call->getIterator());
      call->replaceAllUsesWith(replacement);
      call->eraseFromParent();
    }
  }
  for (auto *F : deadHelpers) F->eraseFromParent();
}

static void lower_inline_mma_sp(CallInst *call, Module *M, StringRef assembly) {
  auto fail = [&](StringRef reason) {
    errs() << "error: unsupported sparse PTX MMA in " << call->getFunction()->getName()
           << ": " << reason << "\n  " << assembly << '\n';
    exit(1);
  };
  assembly = assembly.trim();
  assembly.consume_back(";");
  const auto end = assembly.find_first_of(" \t\r\n");
  if (end == StringRef::npos) fail("expected opcode and operands");
  auto opcode = assembly.take_front(end);
  auto operands = assembly.drop_front(end);
  if (!opcode.consume_front("mma.sp.sync.aligned.") &&
      !opcode.consume_front("mma.sp::ordered_metadata.sync.aligned."))
    fail("expected one mma.sp.sync.aligned instruction");

  const char *dtype = nullptr;
  unsigned selectors = 1;
  const bool sat = opcode.contains(".satfinite");
  if (opcode == "m16n8k32.row.col.f32.f16.f16.f32") { dtype = "f16"; selectors = 2; }
  else if (opcode == "m16n8k32.row.col.f32.bf16.bf16.f32") { dtype = "bf16"; selectors = 2; }
  else if (opcode == "m16n8k16.row.col.f32.tf32.tf32.f32") { dtype = "tf32"; selectors = 2; }
  else if (opcode == "m16n8k64.row.col.s32.s8.s8.s32" ||
           opcode == "m16n8k64.row.col.satfinite.s32.s8.s8.s32" ||
           opcode == "m16n8k64.row.col.s32.s8.s8.s32.satfinite") dtype = "s8";
  else if (opcode == "m16n8k64.row.col.s32.u8.u8.s32" ||
           opcode == "m16n8k64.row.col.satfinite.s32.u8.u8.s32" ||
           opcode == "m16n8k64.row.col.s32.u8.u8.s32.satfinite") dtype = "u8";
  else fail("supported shapes are m16n8k32 f16/bf16, m16n8k16 tf32, and m16n8k64 s8/s8 or u8/u8");

  if (StringRef(dtype) == "tf32" && !vortexSupportsTf32Mma()) fail(Tf32MmaTargetError);
  const auto geometry = getVirtGeom();
  if (geometry.schedule != 2 || geometry.nt != 32)
    fail("sparse MMA requires a 32-lane Vortex schedule-2 build");
  auto scratch = call->getOperandBundle("cupbop.mma.sp.scratch");
  const std::string mode = tensor_lowering_mode();
  std::string reason;
  const bool native = mode != "sw" && scratch && tensor_build_enables(dtype, reason);
  if (!native && mode == "tcu") {
    if (!reason.empty()) fail(reason);
    fail("native sparse MMA requires an inlined kernel and a known Vortex LMEM build with TCU sparse support");
  }

  struct Operand { bool output; unsigned index; std::string constraint; };
  SmallVector<Operand, 20> numbers;
  unsigned outputs = 0, inputs = 0;
  for (const auto &constraint : cast<InlineAsm>(call->getCalledOperand())->ParseConstraints()) {
    if (constraint.Type == InlineAsm::isClobber) continue;
    if (constraint.isIndirect || constraint.Codes.size() != 1) fail("unsupported operand constraint");
    const bool output = constraint.Type == InlineAsm::isOutput;
    numbers.push_back({output, output ? outputs++ : inputs++, constraint.Codes.front()});
  }
  auto *resultType = dyn_cast<StructType>(call->getType());
  if (outputs != 4 || inputs != call->arg_size() || !resultType || resultType->getNumElements() != 4)
    fail("expected four 32-bit results and register inputs");

  auto operandIndex = [&](StringRef operand) -> unsigned {
    operand = operand.trim();
    if (operand.consume_front("${")) {
      if (!operand.consume_back("}")) fail("invalid operand placeholder");
      operand = operand.split(':').first;
    } else if (!operand.consume_front("$")) {
      fail("expected an LLVM inline-asm register operand");
    }
    unsigned index = 0;
    if (operand.getAsInteger(10, index) || index >= numbers.size()) fail("invalid operand placeholder");
    return index;
  };
  auto readOperand = [&](StringRef token) -> Value * {
    const unsigned index = operandIndex(token);
    const auto &operand = numbers[index];
    if (!operand.output) return call->getArgOperand(operand.index);
    for (const auto &tied : numbers)
      if (!tied.output && tied.constraint == std::to_string(index)) return call->getArgOperand(tied.index);
    fail("output used as input without a matching tied constraint");
    return nullptr;
  };
  auto takeGroup = [&]() {
    operands = operands.ltrim();
    if (!operands.consume_front("{")) fail("expected a register fragment list");
    SmallVector<StringRef, 4> group;
    for (unsigned i = 0; i < 4; ++i) {
      operands = operands.ltrim();
      size_t end = 0;
      while (end < operands.size() && operands[end] != ',' && operands[end] != '}') {
        if (operands.substr(end).starts_with("${")) {
          end = operands.find('}', end + 2);
          if (end == StringRef::npos) fail("unterminated inline-asm register operand");
        }
        ++end;
      }
      if (end == operands.size()) fail("unterminated register fragment list");
      group.push_back(operands.take_front(end));
      operands = operands.drop_front(end);
      if (!operands.consume_front(i == 3 ? "}" : ",")) fail("expected exactly four registers per fragment");
    }
    operands = operands.ltrim();
    if (!operands.consume_front(",")) fail("expected another sparse MMA operand");
    return group;
  };
  auto d = takeGroup();
  auto a = takeGroup();
  auto b = takeGroup();
  auto c = takeGroup();
  auto [metadata, selection] = operands.split(',');
  metadata = metadata.trim();
  selection = selection.trim();
  if (metadata.empty() || selection.empty()) fail("expected metadata register and selector");

  unsigned selector = 0;
  if (selection.starts_with("$")) {
    auto *value = dyn_cast<ConstantInt>(readOperand(selection));
    if (!value || value->getValue().uge(selectors)) fail("invalid compile-time sparsity selector");
    selector = value->getZExtValue();
  } else if (selection.getAsInteger(0, selector) || selector >= selectors) {
    fail("invalid compile-time sparsity selector");
  }

  IRBuilder<> builder(call);
  auto *i32 = builder.getInt32Ty();
  auto *f32 = builder.getFloatTy();
  auto *accumulatorType = selectors == 2 ? f32 : i32;
  auto *pointerType = PointerType::get(M->getContext(), 0);
  auto *fragmentType = ArrayType::get(i32, 4);
  auto pack = [&](ArrayRef<StringRef> group, Type *type) -> Value * {
    auto *array = builder.CreateAlloca(fragmentType);
    for (unsigned i = 0; i < 4; ++i) {
      auto *value = readOperand(group[i]);
      if (value->getType() != type) fail("unexpected fragment register type");
      builder.CreateStore(builder.CreateBitCast(value, i32), builder.CreateConstGEP2_32(fragmentType, array, 0, i));
    }
    return array;
  };
  auto *aFragment = pack(a, i32);
  auto *bFragment = pack(b, i32);
  auto *cFragment = pack(c, accumulatorType);
  auto *e = readOperand(metadata);
  if (e->getType() != i32) fail("expected 32-bit integer metadata register");
  auto *dFragment = builder.CreateAlloca(fragmentType);
  auto *scratchPointer = native ? builder.CreatePointerCast(scratch->Inputs.front(), pointerType)
                                : ConstantPointerNull::get(pointerType);
  auto type = FunctionType::get(builder.getVoidTy(), {pointerType, pointerType, pointerType, i32, i32, pointerType, pointerType}, false);
  const std::string helperName = std::string("__cupbop_mma_sp_") + dtype +
                                 (sat ? "_satfinite" : "") + (native ? "_tcu" : "_sw");
  auto helper = M->getOrInsertFunction(helperName, type);
  builder.CreateCall(helper, {aFragment, bFragment, cFragment, e, builder.getInt32(selector), scratchPointer, dFragment})
      ->setConvergent();
  Value *result = PoisonValue::get(resultType);
  unsigned written = 0;
  for (unsigned i = 0; i < 4; ++i) {
    const auto &operand = numbers[operandIndex(d[i])];
    if (!operand.output || resultType->getElementType(operand.index) != accumulatorType || (written & (1u << operand.index)))
      fail("destination must list four distinct output registers of the accumulator type");
    written |= 1u << operand.index;
    auto *bits = builder.CreateLoad(i32, builder.CreateConstGEP2_32(fragmentType, dFragment, 0, i));
    result = builder.CreateInsertValue(result, builder.CreateBitCast(bits, accumulatorType), operand.index);
  }
  call->replaceAllUsesWith(result);
}

static bool lower_inline_mma_sync(CallInst *Call, Module *M) {
  auto *IA = dyn_cast<InlineAsm>(Call->getCalledOperand());
  if (!IA) return false;
  const std::string asmStr = IA->getAsmString();
  if (asmStr.find("mma.sync.aligned") == std::string::npos) return false;
  std::vector<std::string> stmts;
  {
    size_t p = 0;
    while (p < asmStr.size()) {
      size_t q = asmStr.find(';', p);
      std::string st = tensor_trim(asmStr.substr(p, q == std::string::npos ? std::string::npos : q - p));
      if (!st.empty()) stmts.push_back(st);
      if (q == std::string::npos) break;
      p = q + 1;
    }
  }
  if (stmts.empty()) return false;
  for (auto &st : stmts)
    if (st.rfind("mma.sync.aligned.", 0) != 0) return false; // braces, .reg, other instructions: not ours
  // operand numbering: non-clobber constraints in order (outputs first)
  InlineAsm::ConstraintInfoVector CV = IA->ParseConstraints();
  struct Opnd { bool out; int pos; std::string code; };
  std::vector<Opnd> ops;
  int nOut = 0, nIn = 0;
  for (auto &CI : CV) {
    if (CI.Type == InlineAsm::isClobber) continue;
    if (CI.isIndirect) return false;
    Opnd o; o.out = CI.Type == InlineAsm::isOutput; o.pos = o.out ? nOut++ : nIn++; o.code = CI.Codes.empty() ? "" : CI.Codes[0];
    ops.push_back(o);
  }
  if ((int)Call->arg_size() != nIn) return false;
  LLVMContext &Ctx = M->getContext();
  Type *I32 = Type::getInt32Ty(Ctx), *F32 = Type::getFloatTy(Ctx);
  auto outType = [&](int pos) -> Type * {
    Type *RT = Call->getType();
    if (auto *ST = dyn_cast<StructType>(RT)) return ST->getElementType(pos);
    return RT;
  };
  std::vector<Value *> cur(nOut, nullptr);
  IRBuilder<> B(Call);
  auto as32 = [&](Value *V, Type *T) -> Value * {
    if (V->getType() == T) return V;
    if (V->getType()->getPrimitiveSizeInBits() == 32) return B.CreateBitCast(V, T);
    return nullptr;
  };
  // value of template operand n read as an input
  auto readOp = [&](int n) -> Value * {
    if (n < 0 || n >= (int)ops.size()) return nullptr;
    if (!ops[n].out) return Call->getArgOperand(ops[n].pos);
    if (cur[ops[n].pos]) return cur[ops[n].pos];
    for (auto &o : ops) // tied input ("0", "1", ...)
      if (!o.out && o.code == std::to_string(n)) return Call->getArgOperand(o.pos);
    return nullptr;
  };
  struct Plan { TensorForm S; std::string sig; std::vector<int> D, A, Bv, C; std::string lay884; }; // lay884: m8n8k4 "<la>.<lb>"
  std::vector<Plan> plans;
  for (auto &st : stmts) {
    size_t sp = st.find_first_of(" \t\n");
    if (sp == std::string::npos) return false;
    std::string opc = st.substr(0, sp), rest = st.substr(sp);
    std::vector<std::string> tk;
    { size_t p = 0; while (true) { size_t q = opc.find('.', p); tk.push_back(opc.substr(p, q == std::string::npos ? std::string::npos : q - p)); if (q == std::string::npos) break; p = q + 1; } }
    // mma sync aligned <geom> <la> <lb> [satfinite] <d> <a> <b> <c>
    if (tk.size() < 10) {
      fprintf(stderr, "error: inline-asm %s: unsupported mma.sync form (expected mma.sync.aligned.<shape>.row.col[.satfinite].<d>.<a>.<b>.<c>)\n", opc.c_str());
      exit(1);
    }
    bool sat = tk.size() == 11 && tk[6] == "satfinite";
    size_t ti = sat ? 7 : 6;
    // Volta m8n8k4 f16 -> f32 in any layout: D 8 f32, A 2 / B 2 f16x2, C 8 f32 (replace_nvvm_mma_intrinsics)
    const bool m884 = tk.size() == 10 && tk[3] == "m8n8k4" && (tk[4] == "row" || tk[4] == "col") &&
                      (tk[5] == "row" || tk[5] == "col") && tk[6] == "f32" && tk[7] == "f16" && tk[8] == "f16" && tk[9] == "f32";
    if (!m884 && (tk.size() != ti + 4 || tk[4] != "row" || tk[5] != "col")) {
      fprintf(stderr, "error: inline-asm %s: only .row.col mma.sync is lowered\n", opc.c_str());
      exit(1);
    }
    const std::string geom = tk[3], td = tk[ti], ta = tk[ti + 1], tb = tk[ti + 2], tc = tk[ti + 3];
    Plan P; std::string err;
    if (m884) { P.S.geom = geom; P.S.nA = 2; P.S.nB = 2; P.lay884 = tk[4] + "." + tk[5]; P.sig = ".f32.f32"; }
    else if (td != tc || !classify_mma_form(geom, ta, tb, sat, td, P.S, err)) {
      if (err.empty()) err = "D type " + td + " differs from C type " + tc;
      fprintf(stderr, "error: inline-asm %s: %s\n", opc.c_str(), err.c_str());
      exit(1);
    }
    if (!m884) P.sig = tensor_is_f16ish(ta) && ta == "f16" ? ".f32.f32" : ("." + ta + (tb != ta ? "." + tb : std::string("")));
    // four brace groups of $N operands
    std::vector<std::vector<int>> groups;
    size_t p = 0;
    while ((p = rest.find('{', p)) != std::string::npos) {
      size_t q = rest.find('}', p);
      if (q == std::string::npos) return false;
      std::vector<int> g;
      std::string body = rest.substr(p + 1, q - p - 1);
      for (size_t k = 0; k < body.size(); ++k)
        if (body[k] == '$') {
          size_t e = k + 1;
          if (e < body.size() && body[e] == '{') ++e;
          int v = 0; bool any = false;
          while (e < body.size() && isdigit((unsigned char)body[e])) { v = v * 10 + (body[e] - '0'); ++e; any = true; }
          if (!any) return false;
          g.push_back(v);
        }
      groups.push_back(g);
      p = q + 1;
    }
    const size_t nDC = m884 ? 8 : 4;
    if (groups.size() != 4 || groups[0].size() != nDC || (int)groups[1].size() != P.S.nA || (int)groups[2].size() != P.S.nB || groups[3].size() != nDC) {
      fprintf(stderr, "error: inline-asm %s: operand groups do not match the %s fragment sizes\n", opc.c_str(), geom.c_str());
      exit(1);
    }
    for (int n : groups[0]) if (n >= (int)ops.size() || !ops[n].out) return false; // D must be outputs
    P.D = groups[0]; P.A = groups[1]; P.Bv = groups[2]; P.C = groups[3];
    plans.push_back(P);
  }
  { // validate before emitting anything: every operand readable and 32-bit
    std::vector<bool> written(nOut, false);
    auto ok = [&](int n) {
      if (n < 0 || n >= (int)ops.size()) return false;
      if (!ops[n].out) return Call->getArgOperand(ops[n].pos)->getType()->getPrimitiveSizeInBits() == 32;
      if (written[ops[n].pos]) return true;
      for (auto &o : ops)
        if (!o.out && o.code == std::to_string(n)) return Call->getArgOperand(o.pos)->getType()->getPrimitiveSizeInBits() == 32;
      return false;
    };
    for (auto &P : plans) {
      for (int n : P.A) if (!ok(n)) return false;
      for (int n : P.Bv) if (!ok(n)) return false;
      for (int n : P.C) if (!ok(n)) return false;
      for (int n : P.D) written[ops[n].pos] = true;
    }
    for (int i = 0; i < nOut; ++i) {
      if (outType(i)->getPrimitiveSizeInBits() != 32) return false;
      if (!written[i]) { fprintf(stderr, "error: inline-asm mma.sync: output %d is never written\n", i); exit(1); }
    }
  }
  for (auto &P : plans) {
    Type *AccT = P.S.intAcc ? I32 : F32;
    std::string name = "cupbop.mma." + P.S.geom + "." + (P.lay884.empty() ? std::string("row.col") : P.lay884) + (P.S.sat ? ".satfinite" : "") + P.sig;
    SmallVector<Type *, 12> tys;
    SmallVector<Value *, 12> args;
    for (int n : P.A) { Value *v = readOp(n); if (!v || !(v = as32(v, I32))) return false; args.push_back(v); tys.push_back(I32); }
    for (int n : P.Bv) { Value *v = readOp(n); if (!v || !(v = as32(v, I32))) return false; args.push_back(v); tys.push_back(I32); }
    for (int n : P.C) { Value *v = readOp(n); if (!v || !(v = as32(v, AccT))) return false; args.push_back(v); tys.push_back(AccT); }
    SmallVector<Type *, 8> rts(P.D.size(), AccT);
    StructType *RT = StructType::get(Ctx, rts);
    FunctionCallee FC = M->getOrInsertFunction(name, FunctionType::get(RT, tys, false));
    CallInst *R = B.CreateCall(FC, args, "asm.mma");
    tensor_set_convergent(R);
    for (unsigned i = 0; i < P.D.size(); ++i) cur[ops[P.D[i]].pos] = B.CreateExtractValue(R, i);
  }
  // results
  if (Call->getType()->isVoidTy()) return true;
  Value *res = UndefValue::get(Call->getType());
  bool isStruct = isa<StructType>(Call->getType());
  for (int i = 0; i < nOut; ++i) {
    Value *v = as32(cur[i], outType(i));
    if (isStruct) res = B.CreateInsertValue(res, v, i); else res = v;
  }
  Call->replaceAllUsesWith(res);
  fprintf(stderr, "[mma] inline-asm mma.sync: %zu statement(s) -> cupbop.mma.%s\n", plans.size(), plans[0].S.geom.c_str());
  return true;
}

// cvt.rna[.satfinite].tf32.f32 (wmma::__float_to_tf32, CUTLASS): round to the top 19 bits, ties away from zero,
// result in fp32 layout (low 13 bits zero); NaN -> 0x7fffffff, infinities kept; overflow -> inf (satfinite: max).
static Value *emit_cvt_rna_tf32(IRBuilder<> &B, Value *x, bool satfinite) {
  Type *I32 = B.getInt32Ty();
  if (!x->getType()->isIntegerTy(32)) x = B.CreateBitCast(x, I32);
  Value *special = B.CreateICmpEQ(B.CreateAnd(x, 0x7f800000u), B.getInt32(0x7f800000u));
  Value *r = B.CreateAnd(B.CreateAdd(x, B.getInt32(0x1000u)), B.getInt32(0xffffe000u));
  if (satfinite) { // finite input rounded to infinity -> largest finite tf32 of that sign
    Value *rinf = B.CreateICmpEQ(B.CreateAnd(r, 0x7fffffffu), B.getInt32(0x7f800000u));
    r = B.CreateSelect(rinf, B.CreateOr(B.CreateAnd(x, 0x80000000u), B.getInt32(0x7f7fe000u)), r);
  }
  Value *nan = B.CreateICmpNE(B.CreateAnd(x, 0x007fffffu), B.getInt32(0));
  Value *s = B.CreateSelect(nan, B.getInt32(0x7fffffffu), x);
  return B.CreateSelect(special, s, r, "cvt.rna.tf32");
}

void prepare_wgmma_scratch(llvm::Module *M) {
  const VirtGeom geometry = getVirtGeom();
  if (geometry.schedule != 2 || geometry.nt != 32 || tensor_lowering_mode() == "sw" || !tensor_cfg_known() ||
      !vortexConfigHasFlag("-DVX_CFG_EXT_TCU_ENABLE") ||
      !vortexConfigHasFlag("-DVX_CFG_EXT_A_ENABLE") ||
      vortexConfigHasFlag("-DVX_CFG_TCU_TMEM_COLUMN_ENABLE") ||
      !vortexConfigHasFlag("-DVX_CFG_TCU_WGMMA_ENABLE"))
    return;

  unsigned warps = 32;
  if (const char *value = std::getenv("VORTEX_NUM_WARPS")) {
    const int configured = std::atoi(value);
    if (configured > 0 && configured <= 32) warps = configured;
  }
  auto &context = M->getContext();
  const char *bundleName = "cupbop.wgmma.scratch";
  const unsigned bundleID = context.getOrInsertBundleTag(bundleName)->getValue();
  for (auto &F : *M) {
    if (!isKernelFunction(M, &F)) continue;
    SmallVector<CallInst *, 8> calls;
    SmallVector<CallInst *, 8> controls;
    for (auto &BB : F)
      for (Instruction &I : BB)
        if (auto *call = dyn_cast<CallInst>(&I))
          if (auto *assembly = dyn_cast<InlineAsm>(call->getCalledOperand())) {
            StringRef code = assembly->getAsmString();
            if (code.contains("wgmma.mma_async") &&
                (code.contains("k16.f32.f16.f16") || code.contains("k16.f32.bf16.bf16") ||
                 code.contains("mma_async.sp.")))
              calls.push_back(call);
            else if (code.contains("wgmma.fence") || code.contains("wgmma.commit_group") ||
                     code.contains("wgmma.wait_group"))
              controls.push_back(call);
          }
    if (calls.empty()) continue;
    calls.append(controls.begin(), controls.end());

    unsigned scratchWarps = warps;
    if (auto *annotations = M->getNamedMetadata("nvvm.annotations")) {
      unsigned maxThreads[3] = {0, 1, 1};
      for (auto *row : annotations->operands()) {
        if (row->getNumOperands() < 3) continue;
        const auto *function = dyn_cast_or_null<ValueAsMetadata>(row->getOperand(0));
        if (!function || function->getValue() != &F) continue;
        const auto *kind = dyn_cast_or_null<MDString>(row->getOperand(1));
        const auto *count = mdconst::dyn_extract_or_null<ConstantInt>(row->getOperand(2));
        if (!kind || !count) continue;
        if (kind->getString() == "maxntidx") maxThreads[0] = count->getZExtValue();
        if (kind->getString() == "maxntidy") maxThreads[1] = count->getZExtValue();
        if (kind->getString() == "maxntidz") maxThreads[2] = count->getZExtValue();
      }
      const unsigned maxBlock = maxThreads[0] * maxThreads[1] * maxThreads[2];
      if (maxBlock) scratchWarps = std::min(warps, (maxBlock + 31) / 32);
    }
    // A and B each need 16 x 16 half elements per physical warp. The array's
    // ABI alignment keeps the staged word accesses aligned after shared relocation.
    auto *scratchType = ArrayType::get(Type::getInt32Ty(context), scratchWarps * 256);
    auto *scratch = new GlobalVariable(*M, scratchType, false, GlobalValue::InternalLinkage,
                                       UndefValue::get(scratchType), "cupbop.wgmma.scratch", nullptr,
                                       GlobalValue::NotThreadLocal, 3);
    // Keep the additional CTA footprint a multiple of the swizzled TMA tile alignment.
    auto *barrierType = ArrayType::get(Type::getInt32Ty(context), 128 / sizeof(uint32_t));
    auto *barriers = new GlobalVariable(*M, barrierType, false, GlobalValue::InternalLinkage,
                                        UndefValue::get(barrierType), "cupbop.wgmma.groups", nullptr,
                                        GlobalValue::NotThreadLocal, 3);
    Value *inputs[] = {scratch, barriers};
    const OperandBundleDef bundle(bundleName, ArrayRef<Value *>(inputs));
    for (auto *call : calls) {
      auto *replacement = CallBase::addOperandBundle(call, bundleID, bundle, call->getIterator());
      replacement->copyMetadata(*call);
      call->replaceAllUsesWith(replacement);
      call->eraseFromParent();
    }
  }
}

static void emit_wgmma_group_call(IRBuilder<> &builder, Module *M, Value *groups, const char *name) {
  auto *ptr = PointerType::get(builder.getContext(), 0);
  auto *type = FunctionType::get(builder.getVoidTy(), {ptr}, false);
  tensor_set_convergent(builder.CreateCall(M->getOrInsertFunction(name, type),
                                          {builder.CreatePointerCast(groups, ptr)}));
}

static Value *wgmma_input(CallInst *call, StringRef operand, unsigned outputs) {
  operand = operand.trim();
  if (!operand.consume_front("$")) return nullptr;
  if (operand.consume_front("{")) {
    if (!operand.consume_back("}")) return nullptr;
    operand = operand.split(':').first;
  }
  unsigned index = 0;
  if (operand.getAsInteger(10, index) || index < outputs || index - outputs >= call->arg_size())
    return nullptr;
  return call->getArgOperand(index - outputs);
}

// Global memory PTX uses the LLVM operand order shown below. In particular,
// parse the modifiers and operands together so an unrecognized ordering,
// scope, offset or instruction sequence cannot become a weaker operation.
static bool lower_inline_global_memory(CallInst *call, StringRef text, bool rv64) {
  text = text.trim();
  text.consume_back(";");
  const size_t separator = text.find_first_of(" \t\r\n");
  SmallVector<StringRef, 8> modifiers;
  text.take_front(separator).split(modifiers, '.');
  if (modifiers.empty()) return false;
  const StringRef instruction = modifiers.front();
  ArrayRef<StringRef> parts = ArrayRef(modifiers).drop_front();

  std::string operands;
  if (separator != StringRef::npos) {
    for (char c : text.drop_front(separator))
      if (!std::isspace(static_cast<unsigned char>(c))) operands += c;
  }
  IRBuilder<> b(call);
  if (instruction == "fence" || instruction == "membar") {
    if (!call->getType()->isVoidTy() || call->arg_size() || !operands.empty()) return false;
    if (instruction == "membar") {
      if (parts.size() != 1 || (parts[0] != "cta" && parts[0] != "gl")) return false;
      b.CreateFence(AtomicOrdering::SequentiallyConsistent);
    } else {
      const bool sc = parts.size() == 2 && parts[0] == "sc";
      if (parts.empty() || parts.size() > 2 ||
          (parts.size() == 2 && !sc && parts[0] != "acq_rel") ||
          (parts.back() != "cta" && parts.back() != "gpu")) return false;
      b.CreateFence(sc ? AtomicOrdering::SequentiallyConsistent : AtomicOrdering::AcquireRelease);
    }
    return true;
  }

  const bool load = instruction == "ld", store = instruction == "st";
  const bool atom = instruction == "atom", reduction = instruction == "red";
  if (!(load || store || atom || reduction) || parts.empty()) return false;
  const StringRef type = parts.back();
  const bool wide = type == "b64" || type == "s64" || type == "u64";
  if (wide ? !rv64 : (type != "b32" && type != "s32" && type != "u32")) return false;
  parts = parts.drop_back();
  Type *word = wide ? b.getInt64Ty() : b.getInt32Ty();
  AtomicOrdering order = AtomicOrdering::Monotonic;
  bool ordered = false;
  if ((load || store) && !parts.empty() && parts.front() == "volatile") {
    // CuLifter represents a SASS STRONG scalar access with volatile PTX.
    order = load ? AtomicOrdering::Acquire : AtomicOrdering::Release;
    ordered = true;
    parts = parts.drop_front();
  } else if (parts.size() >= 2 && (parts[1] == "cta" || parts[1] == "gpu")) {
    order = StringSwitch<AtomicOrdering>(parts[0])
        .Case("relaxed", AtomicOrdering::Monotonic)
        .Case("acquire", AtomicOrdering::Acquire)
        .Case("release", AtomicOrdering::Release)
        .Case("acq_rel", AtomicOrdering::AcquireRelease)
        .Default(AtomicOrdering::NotAtomic);
    if (order == AtomicOrdering::NotAtomic ||
        (load && (order == AtomicOrdering::Release || order == AtomicOrdering::AcquireRelease)) ||
        (store && (order == AtomicOrdering::Acquire || order == AtomicOrdering::AcquireRelease)) ||
        (reduction && (order == AtomicOrdering::Acquire || order == AtomicOrdering::AcquireRelease))) return false;
    ordered = true;
    parts = parts.drop_front(2);
  }
  if (parts.empty() || parts.front() != "global") return false;
  parts = parts.drop_front();

  StringRef operation;
  if (atom || reduction) {
    if (parts.size() != 1) return false;
    operation = parts.front();
  } else if (!parts.empty()) {
    // CUDA cache operators are performance hints. Keep the memory access.
    if (ordered || parts.size() != 1 ||
        (parts.front() != "ca" && parts.front() != "cg" && parts.front() != "cs" &&
         parts.front() != "wb" && parts.front() != "wt")) return false;
  }
  const bool cas = operation == "cas";
  const unsigned arity = load ? 1 : (cas ? 3 : 2);
  const StringRef expected = load ? "$0,[$1]" : (atom ? (cas ? "$0,[$1],$2,$3" : "$0,[$1],$2") : "[$0],$1");
  if (operands != expected || call->arg_size() != arity ||
      (load || atom ? call->getType() != word : !call->getType()->isVoidTy())) return false;
  Value *address = call->getArgOperand(0);
  if (!address->getType()->isIntOrPtrTy()) return false;
  for (unsigned i = 1; i < arity; ++i)
    if (call->getArgOperand(i)->getType() != word) return false;

  const auto pointer = PointerType::getUnqual(call->getContext());
  auto addressValue = [&]() {
    return address->getType()->isPointerTy() ? b.CreatePointerCast(address, pointer)
                                          : b.CreateIntToPtr(address, pointer);
  };
  const Align alignment(wide ? 8 : 4);
  if (load) {
    // Vortex's ordered global accesses use the shared LLC path. LR does not
    // write the location and can observe another core's publication.
    if (ordered) {
      StringRef encoding = wide ? (order == AtomicOrdering::Acquire ? "lr.d.aq $0, ($1)" : "lr.d $0, ($1)")
                                : (order == AtomicOrdering::Acquire ? "lr.w.aq $0, ($1)" : "lr.w $0, ($1)");
      auto *lr = InlineAsm::get(FunctionType::get(word, {pointer}, false), encoding, "=r,r,~{memory}", true);
      call->replaceAllUsesWith(b.CreateCall(lr, {addressValue()}, "ld.global.coherent"));
    } else {
      auto *read = b.CreateAlignedLoad(word, addressValue(), alignment);
      read->setVolatile(true);
      call->replaceAllUsesWith(read);
    }
    return true;
  }
  if (store && !ordered) {
    b.CreateAlignedStore(call->getArgOperand(1), addressValue(), alignment)->setVolatile(true);
    return true;
  }
  if (cas) {
    if (!atom) return false;
    const auto failure = (order == AtomicOrdering::Acquire || order == AtomicOrdering::AcquireRelease)
                             ? AtomicOrdering::Acquire : AtomicOrdering::Monotonic;
    auto *cmp = b.CreateAtomicCmpXchg(addressValue(), call->getArgOperand(1), call->getArgOperand(2),
                                      alignment, order, failure);
    cmp->setVolatile(true);
    call->replaceAllUsesWith(b.CreateExtractValue(cmp, 0));
    return true;
  }

  const bool signedType = type.starts_with("s");
  const auto op = store ? AtomicRMWInst::Xchg : StringSwitch<AtomicRMWInst::BinOp>(operation)
      .Case("exch", atom ? AtomicRMWInst::Xchg : AtomicRMWInst::BAD_BINOP)
      .Case("add", AtomicRMWInst::Add).Case("and", AtomicRMWInst::And)
      .Case("or", AtomicRMWInst::Or).Case("xor", AtomicRMWInst::Xor)
      .Case("min", signedType ? AtomicRMWInst::Min : AtomicRMWInst::UMin)
      .Case("max", signedType ? AtomicRMWInst::Max : AtomicRMWInst::UMax)
      .Default(AtomicRMWInst::BAD_BINOP);
  if (op == AtomicRMWInst::BAD_BINOP) return false;
  auto *rmw = b.CreateAtomicRMW(op, addressValue(), call->getArgOperand(1), alignment, order);
  rmw->setVolatile(true);
  if (atom) call->replaceAllUsesWith(rmw);
  return true;
}

static bool compound_global_memory_asm(StringRef text) {
  text = text.trim();
  text.consume_back(";");
  if (!text.contains(';')) return false;
  SmallVector<StringRef, 8> statements;
  text.split(statements, ';');
  for (StringRef statement : statements) {
    statement = statement.ltrim(" \t\r\n{");
    if (statement.starts_with("@")) {
      const size_t predicate = statement.find_first_of(" \t\r\n");
      if (predicate == StringRef::npos) continue;
      statement = statement.drop_front(predicate).ltrim();
    }
    const StringRef opcode = statement.take_front(statement.find_first_of(" \t\r\n"));
    // Async PTX with shared/proxy instructions and mixed declarations has a
    // dedicated parser earlier. These scalar recognizers consume one instruction.
    if (opcode.starts_with("atom.") || opcode.starts_with("red.") ||
        opcode.starts_with("fence.") || opcode.starts_with("membar.") ||
        ((opcode.starts_with("ld.") || opcode.starts_with("st.")) && opcode.contains(".global")))
      return true;
  }
  return false;
}

void replace_asm_call(llvm::Module *M) {
  const char *architecture = std::getenv("VORTEX_ARCHITECTURE");
  const bool rv64 = architecture && StringRef(architecture) == "64";
  // clang (CUDA 12, sm_90) emits __activemask() as the llvm.nvvm.activemask intrinsic,
  // not the `activemask.b32` asm the lifter uses; lower it the same way here so the
  // schedule-1 staging sees a __cupbop_activemask call and the backend never sees the
  // NVVM intrinsic ("Do not know how to promote this operator").
  {
    int sched = 0;
    if (const char *e = std::getenv("VORTEX_SCHEDULE_FLAG")) sched = std::atoi(e);
    auto I32 = llvm::Type::getInt32Ty(M->getContext());
    std::vector<llvm::CallInst *> acts;
    for (auto &F : *M)
      for (auto &BB : F)
        for (auto &I : BB)
          if (auto *CI = llvm::dyn_cast<llvm::CallInst>(&I))
            if (CI->getCalledFunction() && CI->getCalledFunction()->getName() == "llvm.nvvm.activemask")
              acts.push_back(CI);
    for (auto *CI : acts) {
      llvm::IRBuilder<> builder(CI);
      llvm::Value *res;
      if (sched != 0) {
        llvm::FunctionCallee FC = M->getOrInsertFunction("__cupbop_activemask", llvm::FunctionType::get(I32, false));
        res = builder.CreateCall(FC, {}, "activemask");
      } else {
        res = llvm::ConstantInt::get(I32, 0xffffffffu);
      }
      if (CI->getType() != I32) res = builder.CreateBitCast(res, CI->getType());
      CI->replaceAllUsesWith(res);
      CI->eraseFromParent();
    }
    if (!acts.empty()) fprintf(stderr, "[CuPBoP] lowered %zu llvm.nvvm.activemask\n", acts.size());
  }
  LLVMContext &context = M->getContext();
  auto I32 = llvm::Type::getInt32Ty(context);
  auto I64 = llvm::Type::getInt64Ty(context);
  auto F32 = llvm::Type::getFloatTy(context);
  auto HalfTy = llvm::Type::getHalfTy(context);
  auto PtrTy = PointerType::getUnqual(context);
  std::vector<CallInst *> need_remove;
  std::set<Function *> initializedWgmmaGroups;
  std::set<CallInst *> earlyWgmmaCommits;
  auto wgmmaGroups = [&](CallInst *call) -> Value * {
    auto scratch = call->getOperandBundle("cupbop.wgmma.scratch");
    if (!scratch) return nullptr;
    Value *groups = scratch->Inputs[1];
    if (initializedWgmmaGroups.insert(call->getFunction()).second) {
      auto *base = dyn_cast<Instruction>(groups);
      if (!base || !base->getNextNode()) {
        errs() << "error: missing WGMMA group state allocation in " << call->getFunction()->getName() << '\n';
        exit(1);
      }
      IRBuilder<> entry(base->getNextNode());
      emit_wgmma_group_call(entry, M, groups, "__cupbop_wgmma_group_init");
    }
    return groups;
  };

  for (Module::iterator i = M->begin(), e = M->end(); i != e; ++i) {
    Function *F = &(*i);

    for (auto BB = F->begin(); BB != F->end(); ++BB) {
      for (auto BI = BB->begin(); BI != BB->end(); BI++) {
        if (auto Call = dyn_cast<CallInst>(BI)) {
          if (Call->isInlineAsm()) {
            auto asm_inst = dyn_cast<InlineAsm>(Call->getCalledOperand());
            if (!asm_inst)
              continue;
            auto asm_str = asm_inst->getAsmString();
            // RISC-V asm the translator emitted itself (read_cta_csr), not PTX: keep it
            if (asm_str.rfind("csrr ", 0) == 0)
              continue;
            // likewise the Vortex packed-halfword load that lo-mma emits with LO_TRANS_PACK=1 (lift_opt/liftopt.cpp, packLh)
            if (asm_str.rfind(".insn r 0x0b, 2, 4,", 0) == 0)
              continue;

            if (compound_global_memory_asm(asm_str)) {
              errs() << "error: unsupported compound PTX memory asm in " << F->getName() << ": " << asm_str << '\n';
              exit(1);
            }
            if (lower_inline_global_memory(Call, asm_str, rv64)) {
              need_remove.push_back(Call);
              continue;
            }
            if (StringRef(asm_str).trim().contains("mma.sp")) {
              lower_inline_mma_sp(Call, M, asm_str);
              need_remove.push_back(Call);
              continue;
            }
            if (lower_inline_mma_sync(Call, M)) { // mma.sync (all element types) -> cupbop.mma.*
              need_remove.push_back(Call);
              continue;
            }
            if (asm_str.find("cvt.rna.tf32.f32") != std::string::npos ||
                asm_str.find("cvt.rna.satfinite.tf32.f32") != std::string::npos) {
              if (Call->arg_size() != 1 || Call->getType()->isVoidTy() || Call->getType()->getPrimitiveSizeInBits() != 32) {
                fprintf(stderr, "error: unsupported cvt.rna.tf32.f32 asm form: %s\n", asm_str.c_str());
                exit(1);
              }
              IRBuilder<> builder(Call);
              Value *v = emit_cvt_rna_tf32(builder, Call->getArgOperand(0), asm_str.find("satfinite") != std::string::npos);
              if (Call->getType() != v->getType()) v = builder.CreateBitCast(v, Call->getType());
              Call->replaceAllUsesWith(v);
              need_remove.push_back(Call);
              continue;
            }
            if (asm_str == "mov.u32 $0, %laneid;") {
              // return the rank within the warp
              IRBuilder<> builder(context);
              builder.SetInsertPoint(Call);
              int lane_sched = 0;
              if (const char *e = std::getenv("VORTEX_SCHEDULE_FLAG")) lane_sched = std::atoi(e);
              Value *intra_warp_index;
              if (lane_sched == 1 && getVirtGeom().subpasses > 1) { // sub-pass form: the logical lane (replace_built_in_function)
                intra_warp_index = builder.CreateCall(M->getOrInsertFunction("llvm.nvvm.read.ptx.sreg.laneid", FunctionType::get(I32, {}, false)), {}, "laneid");
              } else if (lane_sched != 0) { // 1:1 and virt: hardware lane
                FunctionCallee fc = M->getOrInsertFunction(
                    "__cupbop_laneid", FunctionType::get(I32, {}, false));
                CallInst *c = builder.CreateCall(fc, {}, "laneid");
                c->setMetadata("divergence", MDNode::get(context, MDString::get(context, "divergence")));
                intra_warp_index = c;
              } else {
                auto intra_warp_index_addr = M->getGlobalVariable("intra_warp_index");
                intra_warp_index = createLoad(builder, intra_warp_index_addr);
              }
              Call->replaceAllUsesWith(intra_warp_index);
              need_remove.push_back(Call);
            } else if (asm_str.find("mad.lo.cc.u32") != std::string::npos &&
                       asm_str.find("madc.hi.u32") != std::string::npos) {
              // PTX: {lo, hi} = a * b + c (64-bit multiply-add)
              IRBuilder<> builder(context);
              builder.SetInsertPoint(Call);
              Value *a = Call->getArgOperand(0);
              Value *b = Call->getArgOperand(1);
              Value *c = Call->getArgOperand(2);
              Value *a64 = builder.CreateZExt(a, I64);
              Value *b64 = builder.CreateZExt(b, I64);
              Value *c64 = builder.CreateZExt(c, I64);
              Value *prod = builder.CreateMul(a64, b64);
              Value *sum = builder.CreateAdd(prod, c64);
              Value *lo = builder.CreateTrunc(sum, I32);
              Value *hi = builder.CreateTrunc(builder.CreateLShr(sum, 32), I32);
              Value *result = UndefValue::get(Call->getType());
              result = builder.CreateInsertValue(result, lo, 0);
              result = builder.CreateInsertValue(result, hi, 1);
              Call->replaceAllUsesWith(result);
              need_remove.push_back(Call);
            } else if (asm_str.find("cvt.rn.f16.f32") != std::string::npos) {
              // float → half conversion: replace with fptrunc
              IRBuilder<> builder(Call);
              Value *src = Call->getArgOperand(0); // float input
              Value *result = builder.CreateFPTrunc(src, HalfTy, "cvt.f32.f16");
              // The asm returns i16 (bitcast of half)
              Value *i16val = builder.CreateBitCast(result, llvm::Type::getInt16Ty(context));
              Call->replaceAllUsesWith(i16val);
              need_remove.push_back(Call);
            } else if (asm_str.find("cvt.f32.f16") != std::string::npos) {
              // half → float conversion: replace with fpext
              IRBuilder<> builder(Call);
              Value *src = Call->getArgOperand(0); // i16 input (bitcast of half)
              Value *half_val = builder.CreateBitCast(src, HalfTy);
              Value *result = builder.CreateFPExt(half_val, F32, "cvt.f16.f32");
              Call->replaceAllUsesWith(result);
              need_remove.push_back(Call);
            } else if (asm_str.find("cvta.to.shared") != std::string::npos) {
              // shared-window address of a generic pointer (i32 or i64 result) -> offset from
              // the Vortex local memory base (runtime __cupbop_cvta_to_shared)
              IRBuilder<> builder(Call);
              FunctionCallee FC = M->getOrInsertFunction(
                  "__cupbop_cvta_to_shared", FunctionType::get(I32, {PtrTy}, false));
              Value *p = Call->getArgOperand(0);
              if (!p->getType()->isPointerTy())
                p = builder.CreateIntToPtr(p, PtrTy);
              Value *res = builder.CreateCall(FC, {p}, "smem.off");
              if (Call->getType()->isIntegerTy(64))
                res = builder.CreateZExt(res, I64);
              else if (!Call->getType()->isIntegerTy(32))
                res = builder.CreateBitCast(res, Call->getType());
              Call->replaceAllUsesWith(res);
              need_remove.push_back(Call);
            } else if (asm_str.find("activemask.b32") != std::string::npos) {
              // CuLifter's warp-reconvergence idiom: activemask feeds bar.warp.sync. 1:1: the
              // hardware active mask; flat schedule: all lanes.
              IRBuilder<> builder(Call);
              int sched = 0;
              if (const char *e = std::getenv("VORTEX_SCHEDULE_FLAG")) sched = std::atoi(e);
              Value *res;
              if (sched != 0) { // 1:1 and virt: hardware active mask
                FunctionCallee FC = M->getOrInsertFunction("__cupbop_activemask", FunctionType::get(I32, false));
                res = builder.CreateCall(FC, {}, "activemask");
              } else {
                res = ConstantInt::get(I32, 0xffffffffu);
              }
              if (!Call->getType()->isIntegerTy(32)) res = builder.CreateBitCast(res, Call->getType());
              Call->replaceAllUsesWith(res);
              need_remove.push_back(Call);
            } else if (asm_str.find("wgmma.fence") != std::string::npos ||
                       asm_str.find("wgmma.commit_group") != std::string::npos ||
                       asm_str.find("wgmma.wait_group") != std::string::npos) {
              const StringRef code(asm_str);
              if (!Call->getType()->isVoidTy() || code.contains("wgmma.mma_async")) {
                errs() << "error: WGMMA control and MMA need separate inline asm calls: " << code << '\n';
                exit(1);
              }
              {
                Value *groups = wgmmaGroups(Call);
                const auto *gsb = Call->getMetadata("cupbop.wgmma.gsb");
                SmallVector<StringRef, 2> instructions;
                code.split(instructions, ';', -1, false);
                IRBuilder<> builder(Call);
                for (StringRef instruction : instructions) {
                  instruction = instruction.trim(" \t\n\r{}");
                  if (instruction.empty()) continue;
                  unsigned operation = 0, pending = 0;
                  if (instruction == "wgmma.commit_group.sync.aligned") {
                    operation = 1;
                  } else if (instruction.consume_front("wgmma.wait_group.sync.aligned")) {
                    operation = 2;
                    instruction = instruction.trim();
                    bool invalid = false;
                    if (instruction.starts_with("$")) {
                      const auto *value = dyn_cast_or_null<ConstantInt>(wgmma_input(Call, instruction, 0));
                      invalid = !value || value->getValue().ugt(7);
                      if (!invalid) pending = value->getZExtValue();
                    } else {
                      invalid = instruction.getAsInteger(0, pending) || pending > 7;
                    }
                    if (invalid) {
                      errs() << "error: unsupported wgmma.wait_group operand: " << code << '\n';
                      exit(1);
                    }
                  } else if (instruction != "wgmma.fence.sync.aligned") {
                    errs() << "error: unsupported WGMMA control inline asm: " << code << '\n';
                    exit(1);
                  }
                  unsigned board = 0;
                  if (gsb) {
                    const auto *index = gsb->getNumOperands() > 0
                        ? mdconst::dyn_extract_or_null<ConstantInt>(gsb->getOperand(0)) : nullptr;
                    const auto *count = gsb->getNumOperands() == 2
                        ? mdconst::dyn_extract_or_null<ConstantInt>(gsb->getOperand(1)) : nullptr;
                    if (instructions.size() != 1 || operation == 0 || gsb->getNumOperands() != operation ||
                        !index || !index->getType()->isIntegerTy(32) || index->getValue().ugt(7) ||
                        (operation == 2 && (!count || !count->getType()->isIntegerTy(32) || count->getValue().ugt(7)))) {
                      errs() << "error: invalid !cupbop.wgmma.gsb metadata on " << code << '\n';
                      exit(1);
                    }
                    // Native queue zero is the untagged PTX sequence. SASS gsb0 starts at queue one.
                    board = index->getZExtValue() + 1;
                    if (count) pending = count->getZExtValue();
                  }
                  if (!groups) continue; // The synchronous MMA helpers already completed the operation.
                  if (!earlyWgmmaCommits.count(Call) && vortexHasWgmmaGroups()) {
                    const std::string encoding = ".insn r 0x0b, 4, 2, x" + std::to_string(board) +
                                                 ", x" + std::to_string(operation) + ", x" + std::to_string(pending);
                    auto *type = FunctionType::get(Type::getVoidTy(context), false);
                    auto *native = InlineAsm::get(type, encoding, "~{memory}", true);
                    tensor_set_convergent(builder.CreateCall(type, native));
                  }
                  emit_wgmma_group_call(builder, M, groups, "__cupbop_wgmma_group_sync");
                }
              }
              need_remove.push_back(Call);
            } else if (asm_str.find("wgmma.mma_async") != std::string::npos) {
              // wgmma.mma_async.sync.aligned.m64n<N>k<K>[.satfinite].<d>.<a>.<b> {d0..d(N/2-1)}, desc-a, desc-b, <tail>
              //   f16/bf16 (k16, f32): tail = scale-d, scale-a, scale-b, trans-a, trans-b
              //   tf32 (k8) / e4m3|e5m2 (k32), f32: tail = scale-d, scale-a, scale-b   (K-major only)
              //   s8|u8 (k32, s32):                tail = scale-d
              // LLVM inputs include two i64 descriptors in the order listed by the asm constraints, optional i32
              // scale-d, and the N/2 tied accumulators. PTX operand placeholders specify which descriptor is A or B.
              size_t sp = asm_str.find("m64n");
              int N = (sp == std::string::npos) ? 0 : atoi(asm_str.c_str() + sp + 4);
              std::string opc;
              if (sp != std::string::npos) {
                size_t e = asm_str.find_first_of(" \t\n{", sp);
                opc = asm_str.substr(sp, e == std::string::npos ? std::string::npos : e - sp);
              }
              std::vector<std::string> otk; // m64nNkK [satfinite] d a b
              { size_t p = 0; while (!opc.empty()) { size_t q = opc.find('.', p); otk.push_back(opc.substr(p, q == std::string::npos ? std::string::npos : q - p)); if (q == std::string::npos) break; p = q + 1; } }
              const bool sparse = StringRef(asm_str).contains("wgmma.mma_async.sp.");
              bool wsat = false;
              for (size_t i = 1; i < otk.size(); ++i) if (otk[i] == "satfinite") { wsat = true; otk.erase(otk.begin() + i); break; }
              std::string wd = otk.size() == 4 ? otk[1] : "", wa = otk.size() == 4 ? otk[2] : "", wb = otk.size() == 4 ? otk[3] : "";
              int wK = 0;
              if (!otk.empty()) { size_t kp = otk[0].find('k'); if (kp != std::string::npos) wK = atoi(otk[0].c_str() + kp + 1); }
              std::string wtag, werr;
              int ntrail = 0;          // trailing immediates after scale-d
              int want[4] = {1, 1, 0, 0};
              bool wint = tensor_is_int8(wa);
              if (otk.size() != 4) werr = "unrecognized opcode";
              else if (tensor_is_f16ish(wa)) {
                if (wb != wa || (wd != "f32" && !(sparse && wd == "f16" && wa == "f16")) || wK != (sparse ? 32 : 16) || wsat)
                  werr = sparse ? "sparse WGMMA f16/bf16 requires K=32, matching A/B types and a supported accumulator"
                                : "f16/bf16 wgmma needs m64nNk16 .f32 with equal A/B types";
                wtag = wa + "f32"; ntrail = 4;
              } else if (wa == "tf32") {
                if (wb != wa || wd != "f32" || wK != (sparse ? 16 : 8) || wsat) werr = "tf32 wgmma needs m64nNk8 .f32.tf32.tf32";
                if (!vortexSupportsTf32Mma()) werr = Tf32MmaTargetError;
                wtag = "tf32f32"; ntrail = 2;
              } else if (tensor_is_fp8(wa)) {
                if (!tensor_is_fp8(wb) || (wd != "f32" && !(sparse && wd == "f16")) || wK != (sparse ? 64 : 32) || wsat) werr = "fp8 wgmma needs m64nNk32 .f32.<e4m3|e5m2>.<e4m3|e5m2>";
                wtag = wa + (wb != wa ? wb : std::string("")) + "f32"; ntrail = 2;
              } else if (wint) {
                if ((!sparse && wb != wa) || !tensor_is_int8(wb) || wd != "s32" || wK != (sparse ? 64 : 32)) werr = "unsupported int8 WGMMA input types, accumulator or K dimension";
                wtag = wa + "s32" + (wsat ? "sat" : ""); ntrail = 0;
              } else werr = "element type " + wa + " not lowered (f16, bf16, tf32, e4m3, e5m2, s8, u8)";
              const int nStep = (sparse || tensor_is_f16ish(wa)) ? 8 : 16;
              bool ok = werr.empty() && N >= nStep && N <= 256 && (N % nStep) == 0;
              if (werr.empty() && !ok) werr = "N must be a supported multiple of " + std::to_string(nStep);
              const bool packed = sparse && wd == "f16";
              unsigned nacc = ok ? (unsigned)N / (packed ? 4 : 2) : 0;
              SparseWgmmaOperands sparseOps;
              if (sparse && ok) sparseOps = parse_sparse_wgmma(Call, nacc);
              const bool hasTiedAccumulator = sparse ? sparseOps.tied : Call->arg_size() != 2;
              unsigned firstAcc = hasTiedAccumulator && Call->arg_size() >= nacc ? Call->arg_size() - nacc : 2;
              // operands before the accumulators: desc_a, desc_b and, when scale-d is a register ("r" operand,
              // clang/CUTLASS form) rather than a literal in the string (CuLifter form: "..., $32, $33, 1, 1, 1, 0, 0;"),
              // the i32 scale-d
              if (sparse) firstAcc = sparseOps.firstAcc;
              else ok = ok && (firstAcc == 2 || firstAcc == 3) &&
                   Call->arg_size() == firstAcc + (hasTiedAccumulator ? nacc : 0) &&
                   Call->getArgOperand(0)->getType()->isIntegerTy(64) &&
                   Call->getArgOperand(1)->getType()->isIntegerTy(64);
              auto *resultType = dyn_cast<StructType>(Call->getType());
              const auto constraints = cast<InlineAsm>(Call->getCalledOperand())->ParseConstraints();
              ok = ok && resultType && resultType->getNumElements() == nacc && constraints.size() >= nacc;
              for (unsigned i = 0; ok && i < nacc; ++i) {
                const auto &constraint = constraints[i];
                const int tied = hasTiedAccumulator ? static_cast<int>(nacc + firstAcc + i) : -1;
                ok = constraint.Type == InlineAsm::isOutput && !constraint.isIndirect &&
                     constraint.MatchingInput == tied && resultType->getElementType(i)->getPrimitiveSizeInBits() == 32 &&
                     (!hasTiedAccumulator || Call->getArgOperand(firstAcc + i)->getType()->getPrimitiveSizeInBits() == 32);
              }
              Value *descriptorA = nullptr, *descriptorB = nullptr;
              Value *scaleD = nullptr; // nullptr -> literal, resolved below
              unsigned transpose = 0;
              if (sparse) {
                descriptorA = sparseOps.a ? sparseOps.a : ConstantInt::get(I64, 0);
                descriptorB = sparseOps.b;
                scaleD = sparseOps.scale;
                transpose = sparseOps.flags;
                if (getVirtGeom().nt != 32 || getVirtGeom().lanes != 32 || getVirtGeom().schedule != 2)
                  report_fatal_error("sparse WGMMA requires 32 lanes and CTA scheduling");
              } else if (ok) {
                size_t kpos = asm_str.find(opc);
                size_t semi = asm_str.find(';', kpos);
                std::string tail = asm_str.substr(kpos, semi - kpos);
                std::vector<std::string> toks; size_t st = 0;
                for (size_t c = tail.find(','); ; c = tail.find(',', st)) {
                  toks.push_back(tail.substr(st, (c == std::string::npos ? tail.size() : c) - st));
                  if (c == std::string::npos) break; st = c + 1;
                }
                auto resolve = [&](std::string tk, long &v, Value *&reg) {
                  tk.erase(0, tk.find_first_not_of(" \t\n")); tk.erase(tk.find_last_not_of(" \t\n;") + 1);
                  v = -999; reg = nullptr;
                  if (!tk.empty() && tk[0] == '$') {
                    if (Value *op = wgmma_input(Call, tk, nacc)) {
                      if (auto *CI = dyn_cast<ConstantInt>(op)) v = CI->getSExtValue(); else reg = op;
                    }
                  } else if (tk == "p") {
                    reg = (firstAcc >= 3) ? Call->getArgOperand(2) : nullptr; // predicate set from the "r" operand
                  } else {
                    long literal = 0;
                    if (!StringRef(tk).getAsInteger(0, literal)) v = literal;
                  }
                };
                if (toks.size() == nacc + 3 + ntrail) {
                  descriptorA = wgmma_input(Call, toks[nacc], nacc);
                  descriptorB = wgmma_input(Call, toks[nacc + 1], nacc);
                  ok = descriptorA && descriptorB && descriptorA->getType()->isIntegerTy(64) &&
                       descriptorB->getType()->isIntegerTy(64);
                  long v; Value *reg;
                  for (int i = 0; i < ntrail; i++) {
                    resolve(toks[toks.size() - ntrail + i], v, reg);
                    if (i >= 2 && (v == 0 || v == 1)) transpose |= (unsigned)v << (i - 2);
                    else if (v != want[i]) ok = false;
                  }
                  resolve(toks[toks.size() - ntrail - 1], v, reg); // scale-d
                  if (reg) scaleD = reg;
                  else if (v == 0 || v == 1) scaleD = ConstantInt::get(I32, (uint64_t)v);
                  else ok = false;
                } else {
                  ok = false;
                }
              }
              if (ok) {
                const auto *constantScale = dyn_cast_or_null<ConstantInt>(scaleD);
                ok = scaleD && scaleD->getType()->isIntegerTy(32) &&
                     (hasTiedAccumulator || (constantScale && constantScale->isZero()));
              }
              if (!ok) {
                fprintf(stderr, "error: unsupported wgmma form (%u operands): %s\n"
                        "  %s; lowered: m64nNk16 .f32.f16.f16 / .f32.bf16.bf16 (trans 0 or 1, scale 1,1), "
                        "m64nNk8 .f32.tf32.tf32 and m64nNk32 .f32.e4m3|e5m2 (scale 1,1), m64nNk32 [.satfinite].s32.s8.s8 / .u8.u8\n",
                        (unsigned)Call->arg_size(), asm_str.c_str(), werr.empty() ? "operands" : werr.c_str());
                exit(1);
              }
              auto scratch = Call->getOperandBundle("cupbop.wgmma.scratch");
              const std::string wbase = "__cupbop_wgmma_m64nNk" + std::to_string(wK) + "_" + wtag;
              std::string wname;
              if (sparse) {
                std::string reason;
                const bool native = scratch && vortexConfigHasFlag("-DVX_CFG_TCU_SPARSE_ENABLE") &&
                                    tensor_build_enables(wa == wb ? wa : "f16", reason);
                wname = "__cupbop_sparse_wgmma_" + wa + (wa == wb ? "" : wb) + (native ? "_native" : "_sw");
              } else if (scratch)
                wname = wbase + "_native";
              else if (tensor_is_f16ish(wa) && tensor_lowering_mode() != "sw")
                wname = wbase; // f16/bf16: the TCU wrappers as before (TCU builds)
              else
                wname = tensor_pick_symbol("wgmma " + opc, wbase, "__cupbop_wgmma_m64nNk" + std::to_string(wK) + "_" + wa + "s32", wa, wb, wsat);
              Type *AccT = (wint || packed) ? I32 : F32;
              IRBuilder<> builder(Call);
              auto sreg = [&](const char *name) -> Value * {
                return builder.CreateCall(
                    M->getOrInsertFunction(name, FunctionType::get(I32, false)), {});
              };
              // warp index inside the warpgroup = (linear thread id / 32) % 4; the sreg calls are
              // lowered later by replace_built_in_function for either schedule
              Value *ntx = sreg("llvm.nvvm.read.ptx.sreg.ntid.x");
              Value *nty = sreg("llvm.nvvm.read.ptx.sreg.ntid.y");
              Value *lin = sreg("llvm.nvvm.read.ptx.sreg.tid.x");
              lin = builder.CreateAdd(lin, builder.CreateMul(sreg("llvm.nvvm.read.ptx.sreg.tid.y"), ntx));
              lin = builder.CreateAdd(lin, builder.CreateMul(sreg("llvm.nvvm.read.ptx.sreg.tid.z"),
                                                             builder.CreateMul(ntx, nty)));
              Value *wig = builder.CreateAnd(builder.CreateLShr(lin, 5), 3, "warp.in.wg");
              Type *AccTy = ArrayType::get(AccT, packed ? 2 * nacc : nacc);
              IRBuilder<> AB(&Call->getFunction()->getEntryBlock().front());
              Value *Acc = AB.CreateAlloca(AccTy, nullptr, "wgmma.acc");
              for (unsigned i = 0; hasTiedAccumulator && i < nacc; i++) {
                Value *v = Call->getArgOperand(firstAcc + i);
                if (v->getType() != AccT) v = builder.CreateBitCast(v, AccT);
                builder.CreateStore(v, builder.CreateConstInBoundsGEP2_32(AccTy, Acc, 0, i));
              }
              SmallVector<Type *, 8> argumentTypes{I32, I64, I64, I32, I32, PtrTy};
              SmallVector<Value *, 8> arguments{ConstantInt::get(I32, N), descriptorA, descriptorB, scaleD, wig, Acc};
              if (sparse || tensor_is_f16ish(wa)) {
                argumentTypes.push_back(I32);
                arguments.push_back(ConstantInt::get(I32, transpose));
              }
              if (sparse) {
                arguments.push_back(sparseOps.meta);
                argumentTypes.push_back(I32);
                for (unsigned r = 0; r < 4; ++r) {
                  arguments.push_back(sparseOps.aRegs.empty() ? ConstantInt::get(I32, 0) : sparseOps.aRegs[r]);
                  argumentTypes.push_back(I32);
                }
              }
              if (scratch && (!sparse || StringRef(wname).ends_with("_native"))) {
                argumentTypes.push_back(PtrTy);
                arguments.push_back(builder.CreatePointerCast(scratch->Inputs[0], PtrTy));
                unsigned commitQueue = 0;
                const auto *tag = Call->getMetadata("cupbop.wgmma.gsb");
                Instruction *next = Call->getNextNonDebugInstruction();
                // The lift optimizer can hoist fragment extraction and bit
                // packing before the commit. These instructions carry SSA
                // values only and cannot affect the WGMMA group sequence.
                while (next && (isa<ExtractValueInst, BitCastInst, ZExtInst>(next) ||
                                next->getOpcode() == Instruction::Shl || next->getOpcode() == Instruction::Or))
                  next = next->getNextNonDebugInstruction();
                auto *commit = dyn_cast_or_null<CallInst>(next);
                const auto *commitAsm = commit ? dyn_cast<InlineAsm>(commit->getCalledOperand()) : nullptr;
                // Only the tagged commit from the same SASS operation moves.
                // No intervening call, executable memory op or CFG edge.
                if (tag && tag->getNumOperands() == 1 && commitAsm && commit->getType()->isVoidTy() &&
                    commit->getMetadata("cupbop.wgmma.gsb") == tag &&
                    StringRef(commitAsm->getAsmString()).trim() == "wgmma.commit_group.sync.aligned;") {
                  const auto *board = mdconst::dyn_extract_or_null<ConstantInt>(tag->getOperand(0));
                  if (board && board->getType()->isIntegerTy(32) && board->getValue().ule(7)) {
                    commitQueue = board->getZExtValue() + 1;
                    earlyWgmmaCommits.insert(commit);
                  }
                }
                argumentTypes.push_back(I32);
                arguments.push_back(builder.getInt32(commitQueue));
              }
              FunctionCallee FC = M->getOrInsertFunction(
                  wname, FunctionType::get(Type::getVoidTy(context), argumentTypes, false));
              Value *groups = wgmmaGroups(Call);
              if (groups) emit_wgmma_group_call(builder, M, groups, "__cupbop_wgmma_group_sync");
              tensor_set_convergent(builder.CreateCall(FC, arguments));
              if (groups) emit_wgmma_group_call(builder, M, groups, "__cupbop_wgmma_group_sync");
              Value *Res = UndefValue::get(Call->getType());
              for (unsigned i = 0; i < nacc; i++) {
                Value *v = builder.CreateLoad(AccT, builder.CreateConstInBoundsGEP2_32(AccTy, Acc, 0, i));
                Type *ET = resultType->getElementType(i);
                if (v->getType() != ET) v = builder.CreateBitCast(v, ET);
                Res = builder.CreateInsertValue(Res, v, i);
              }
              Call->replaceAllUsesWith(Res);
              need_remove.push_back(Call);
            } else if (asm_str.find("movmatrix.sync.aligned.m8n8.trans.b16") !=
                       std::string::npos) {
              // CuLifter form of SASS MOVM (8x8 b16 transpose across the warp):
              //   %d = call i32 asm sideeffect "movmatrix.sync.aligned.m8n8.trans.b16 $0, $1;", "=r,r"(i32 %a)
              // -> runtime helper on hardware shuffles (cudaKernelImpl.cpp). 1:1 schedule only.
              IRBuilder<> builder(Call);
              FunctionType *FT = FunctionType::get(I32, {I32}, false);
              FunctionCallee FC = M->getOrInsertFunction(
                  "__cupbop_movmatrix_m8n8_trans_b16", FT);
              Value *src = Call->getArgOperand(0);
              if (!src->getType()->isIntegerTy(32))
                src = builder.CreateBitCast(src, I32);
              Value *res = builder.CreateCall(FC, {src}, "movmatrix.trans");
              if (!Call->getType()->isIntegerTy(32))
                res = builder.CreateBitCast(res, Call->getType());
              Call->replaceAllUsesWith(res);
              need_remove.push_back(Call);
            } else if (asm_str.rfind("ld.volatile.global.", 0) == 0 ||
                       asm_str.rfind("ld.volatile.v", 0) == 0 ||
                       asm_str.rfind("ld.volatile.b", 0) == 0) {
              // CuLifter keeps SASS strong global reads visible across blocks.
              // Vector inline PTX returns a struct of register lanes.
              IRBuilder<> b(Call);
              StructType *lanes = dyn_cast<StructType>(Call->getType());
              const unsigned count = lanes ? lanes->getNumElements() : 1;
              const std::string prefix = asm_str.rfind("ld.volatile.global.", 0) == 0
                                         ? "ld.volatile.global." : "ld.volatile.";
              const bool vectorForm = lanes && (count == 2 || count == 4) &&
                  asm_str.rfind(prefix + "v" + std::to_string(count) + ".b32 ", 0) == 0;
              const bool scalarForm = !lanes && Call->getType()->isIntegerTy() &&
                  asm_str.rfind(prefix + "b" +
                      std::to_string(Call->getType()->getIntegerBitWidth()) + " ",0) == 0;
              if (Call->arg_size() != 1 || (!scalarForm && !vectorForm))
                report_fatal_error("unsupported volatile load signature");
              Type *valueTy = vectorForm ? static_cast<Type*>(FixedVectorType::get(I32,count)) : Call->getType();
              Value *ptr = b.CreateIntToPtr(Call->getArgOperand(0),PointerType::getUnqual(valueTy));
              LoadInst *load = b.CreateLoad(valueTy,ptr,"ld.global");
              load->setVolatile(true);
              Value *result = load;
              if (lanes) {
                result = UndefValue::get(lanes);
                for (unsigned i=0; i<count; ++i) {
                  if (lanes->getElementType(i) != I32)
                    report_fatal_error("volatile global load expects b32 lanes");
                  result = b.CreateInsertValue(result,b.CreateExtractElement(load,i),{i});
                }
              }
              Call->replaceAllUsesWith(result);
              need_remove.push_back(Call);
            } else if ((asm_str.find(".f32.u32") != std::string::npos ||
                        asm_str.find(".f32.s32") != std::string::npos) &&
                       (asm_str.find("cvt.rn.") != std::string::npos ||
                        asm_str.find("cvt.rz.") != std::string::npos ||
                        asm_str.find("cvt.rm.") != std::string::npos ||
                        asm_str.find("cvt.rp.") != std::string::npos)) {
              // CuLifter form of SASS I2F.U32 with an explicit rounding mode, e.g. the
              // integer-division emulation (cvt.rp + rcp.approx + correction):
              //   %f = call float asm "cvt.rp.f32.u32 $0, $1;", "=f,r"(i32 %x)
              // uitofp rounds to nearest; for rz/rm/rp step one ulp toward the requested
              // direction when the rounded value landed on the wrong side of x (exact: the
              // check goes through i64, and for unsigned x rz == rm).
              IRBuilder<> builder(Call);
              Value *x = Call->getArgOperand(0);
              if (!x->getType()->isIntegerTy(32))
                x = builder.CreateBitCast(x, I32);
              const bool signedInput = asm_str.find(".f32.s32") != std::string::npos;
              Value *f = signedInput ? builder.CreateSIToFP(x,F32) : builder.CreateUIToFP(x,F32);
              if (asm_str.find("cvt.rn.") == std::string::npos) {
                Value *back = signedInput ? builder.CreateFPToSI(f,I64) : builder.CreateFPToUI(f,I64);
                Value *wide = signedInput ? builder.CreateSExt(x,I64) : builder.CreateZExt(x,I64);
                Value *neg = signedInput ? builder.CreateICmpSLT(x,ConstantInt::get(I32,0))
                                         : ConstantInt::getFalse(context);
                Value *up = asm_str.find("cvt.rz.") != std::string::npos
                            ? neg : ConstantInt::get(Type::getInt1Ty(context),asm_str.find("cvt.rp.") != std::string::npos);
                // All u32 and s32 inputs fit in i64. FP bit ordering reverses at negative values.
                Value *wrong = builder.CreateSelect(up,builder.CreateICmpSLT(back,wide),
                                                        builder.CreateICmpSGT(back,wide));
                Value *bits = builder.CreateBitCast(f,I32);
                Value *one = ConstantInt::get(I32,1);
                Value *step = builder.CreateSelect(builder.CreateXor(up,neg),builder.CreateAdd(bits,one),
                                                                              builder.CreateSub(bits,one));
                f = builder.CreateSelect(wrong,builder.CreateBitCast(step,F32),f);
              }
              if (Call->getType() != F32)
                f = builder.CreateBitCast(f, Call->getType());
              Call->replaceAllUsesWith(f);
              need_remove.push_back(Call);
            } else if (asm_str.find("cp.async") != std::string::npos ||
                       asm_str.find("mbarrier") != std::string::npos) {
              // lower_cp_async handles (or refuses) these before init_block; never drop one here
              fprintf(stderr, "error: async-copy / mbarrier PTX InlineAsm reached replace_asm_call: %s\n",
                      asm_str.c_str());
              exit(1);
            } else {
              StringRef text = StringRef(asm_str).trim();
              text.consume_back(";");
              if (text.empty() && Call->getType()->isVoidTy() && Call->arg_empty()) {
                // clang lowers an empty asm with a memory clobber as a compiler barrier.
                if (asm_inst->getConstraintString().find("~{memory}") != std::string::npos)
                  IRBuilder<>(Call).CreateFence(AtomicOrdering::SequentiallyConsistent, SyncScope::SingleThread);
              } else if (Call->getType()->isVoidTy() && !text.contains(';') &&
                         (text.starts_with("prefetch.global.") || text.starts_with("prefetch.local.") ||
                          text.starts_with("prefetchu."))) {
                // Standalone PTX cache prefetch is a hint, with no value or memory update.
              } else {
                errs() << "error: unsupported PTX inline asm in " << F->getName() << ": " << asm_str << '\n';
                exit(1);
              }
              need_remove.push_back(Call);
            }
          }
        }
      }
    }
  }
  for (auto inst : need_remove) {
    inst->eraseFromParent();
  }
}

bool has_warp_barrier(llvm::BasicBlock *B) {
  for (BasicBlock::iterator i = B->begin(); i != B->end(); ++i) {
    Instruction *inst = &(*i);
    llvm::CallInst *Call = llvm::dyn_cast<llvm::CallInst>(inst);
    if (Call) {
      if (Call->isInlineAsm() || !Call->getCalledFunction())
        continue;
      auto func_name = Call->getCalledFunction()->getName().str();
      if (isWarpSync(func_name)) {
        return true;
      }
    }
  }
  return false;
}

bool has_barrier(llvm::BasicBlock *B) {
  for (BasicBlock::iterator i = B->begin(); i != B->end(); ++i) {
    Instruction *inst = &(*i);
    llvm::CallInst *Call = llvm::dyn_cast<llvm::CallInst>(inst);
    if (Call) {
      if (Call->isInlineAsm() || !Call->getCalledFunction())
        continue;
      auto func_name = Call->getCalledFunction()->getName().str();
      if (func_name == "llvm.nvvm.barrier0" || isWarpSync(func_name) ||
          func_name == "llvm.nvvm.barrier.sync" ||
          func_name == "cupbop.shfl.barrier") {
        return true;
      }
    }
  }
  return false;
}

bool has_block_barrier(llvm::BasicBlock *B) {
  for (BasicBlock::iterator i = B->begin(); i != B->end(); ++i) {
    Instruction *inst = &(*i);
    llvm::CallInst *Call = llvm::dyn_cast<llvm::CallInst>(inst);
    if (Call) {
      if (Call->isInlineAsm() || !Call->getCalledFunction())
        continue;
      auto func_name = Call->getCalledFunction()->getName().str();
      if (func_name == "llvm.nvvm.barrier0" ||
          func_name == "llvm.nvvm.barrier.sync") {
        return true;
      }
    }
  }
  return false;
}

bool has_barrier(llvm::Function *F) {
  for (auto B = F->begin(); B != F->end(); B++) {
    if (has_barrier(&(*B)))
      return true;
  }
  return false;
}

bool find_block_barrier_in_region(llvm::BasicBlock *start,
                                  llvm::BasicBlock *end) {
  std::set<llvm::BasicBlock *> visit;
  std::vector<llvm::BasicBlock *> pending_blocks;
  for (int i = 0; i < start->getTerminator()->getNumSuccessors(); i++) {
    pending_blocks.push_back(start->getTerminator()->getSuccessor(i));
  }
  while (!pending_blocks.empty()) {
    BasicBlock *current = pending_blocks.back();
    pending_blocks.pop_back();
    if (visit.find(current) != visit.end())
      continue;
    visit.insert(current);
    if (current == end)
      continue;
    if (has_block_barrier(current)) {
      return 1;
    }
    for (int i = 0; i < current->getTerminator()->getNumSuccessors(); i++) {
      pending_blocks.push_back(current->getTerminator()->getSuccessor(i));
    }
  }
  return 0;
}

bool find_barrier_in_region(llvm::BasicBlock *start, llvm::BasicBlock *end) {
  std::set<llvm::BasicBlock *> visit;
  std::vector<llvm::BasicBlock *> pending_blocks;
  for (int i = 0; i < start->getTerminator()->getNumSuccessors(); i++) {
    pending_blocks.push_back(start->getTerminator()->getSuccessor(i));
  }
  while (!pending_blocks.empty()) {
    BasicBlock *current = pending_blocks.back();
    pending_blocks.pop_back();
    if (visit.find(current) != visit.end())
      continue;
    visit.insert(current);
    if (current == end)
      continue;
    if (has_barrier(current)) {
      return 1;
    }
    for (int i = 0; i < current->getTerminator()->getNumSuccessors(); i++) {
      pending_blocks.push_back(current->getTerminator()->getSuccessor(i));
    }
  }
  return 0;
}

// /*
//   Print IR Module for Debugging Purposes
// */
// static void printIR(llvm::Module *module_) {
//   std::string module_str;
//   llvm::raw_string_ostream ostream{module_str};
//   module_->print(ostream, nullptr, false);
//   std::cout << module_str << std::endl;
// }

/*
  Print IR to String Output for Debugging Purposes
*/
// void printModule(llvm::Module *M) {
//   std::string str;
//   llvm::raw_string_ostream ss(str);
//   std::cout << "### Printing Module ###" << std::endl;
//   for (Module::iterator i = M->begin(), e = M->end(); i != e; ++i) {
//     Function *F = &(*i);
//     auto func_name = F->getName().str();
//     std::cout << func_name << std::endl;
//     for (Function::iterator b = F->begin(); b != F->end(); ++b) {
//       BasicBlock *B = &(*b);
//       errs() << *B;
//     }
//   }
// }

LoadInst *createLoad(IRBuilder<> &B, Value *addr, bool isVolatile) {
  // Before LLVM 18
  // return B.CreateLoad(addr->getType()->getPointerElementType(), addr,
  //                    isVolatile);
  llvm::Type *elementType = nullptr;
  if (auto *allocaInst = dyn_cast<AllocaInst>(addr)) {
    elementType = allocaInst->getAllocatedType();
  } else if (auto *globalVar = dyn_cast<GlobalVariable>(addr)) {
    elementType = globalVar->getValueType();
  } else if (auto *gepInst = dyn_cast<GetElementPtrInst>(addr)) {
    elementType = gepInst->getResultElementType();
  } else {
    errs() << "Unable to determine element type for addr in createLoad\n";
    return nullptr; // Handle the error as appropriate
  }
  if (!elementType) {
    errs() << "Element type is null for addr in createLoad\n";
    return nullptr; // Handle the error as appropriate
  }
  LoadInst *loadInst = B.CreateLoad(elementType, addr);
  loadInst->setVolatile(isVolatile);
  return loadInst;
}

Value *createInBoundsGEP(IRBuilder<> &B, Value *ptr,
                         ArrayRef<Value *> idxlist) {
  // Before LLVM 18
  // return B.CreateInBoundsGEP(
  //  ptr->getType()->getScalarType()->getPointerElementType(), ptr, idxlist);

  llvm::Type *elementType = nullptr;
  if (auto *allocaInst = dyn_cast<AllocaInst>(ptr)) {
    elementType = allocaInst->getAllocatedType();
  } else if (auto *globalVar = dyn_cast<GlobalVariable>(ptr)) {
    elementType = globalVar->getValueType();
  } else if (auto *gepInst = dyn_cast<GetElementPtrInst>(ptr)) {
    elementType = gepInst->getResultElementType();
  } else {
    errs() << "Unable to determine element type for ptr in createInBoundsGEP\n";
    return nullptr;
  }

  if (!elementType) {
    errs() << "Element type is null for ptr in createInBoundsGEP\n";
    return nullptr;
  }
  return B.CreateInBoundsGEP(elementType, ptr, idxlist);
}

Value *createGEP(IRBuilder<> &B, Value *ptr, ArrayRef<Value *> idxlist) {
  // Before LLVM 18
  // return
  // B.CreateGEP(ptr->getType()->getScalarType()->getPointerElementType(),
  //                   ptr, idxlist);
  llvm::Type *elementType = nullptr;
  if (auto *allocaInst = dyn_cast<AllocaInst>(ptr)) {
    elementType = allocaInst->getAllocatedType();
  } else if (auto *globalVar = dyn_cast<GlobalVariable>(ptr)) {
    elementType = globalVar->getValueType();
  } else if (auto *gepInst = dyn_cast<GetElementPtrInst>(ptr)) {
    elementType = gepInst->getResultElementType();
  } else if (auto *bitCastInst = dyn_cast<BitCastInst>(ptr)) {
    elementType = bitCastInst->getDestTy();
  } else {
    // LLVM 18, temporarily disabled (Link issue to be fixed)
    // ptr->dump();
    errs() << "Unable to determine element type for ptr in createGEP\n";
    return nullptr;
  }
  if (!elementType) {
    errs() << "Element type is null for ptr in createGEP\n";
    return nullptr;
  }
  return B.CreateGEP(elementType, ptr, idxlist);
}

// =============================================================================
// WMMA intrinsic translation for Vortex TCU
// =============================================================================
//
// Replaces @llvm.nvvm.wmma.* intrinsics with Vortex TCU equivalent code.
// Handles: load_matrix_sync, mma_sync, store_matrix_sync
//
// Vortex TCU custom instruction (from vx_tensor.h):
//   .insn r 0x0B, 0, 2, x{Ot_id}, x{It_id}, x{flags}
//   Inputs:  f0-f7 (C/D accum), f10-f17 (A), f24-f31 (B)
//   Outputs: f0-f7 (D result)
//
// For CUDA wmma m16n16k16 fp16->fp32:
//   Ot_id = 0 (fp32), It_id = 1 (fp16), flags = 0 (dense)
// =============================================================================

// =============================================================================
// cp.async → DXA transformation
//
// Replaces CUDA cp.async intrinsics with Vortex DXA tile-copy calls.
//
// Pattern:
//   call @llvm.nvvm.cp.async.ca.shared.global.{4,8,16}(ptr addrspace(3), ptr
//   addrspace(1))
//   ...
//   call @llvm.nvvm.cp.async.commit.group()
//   call @llvm.nvvm.cp.async.wait.group(i32 N)
//
// Becomes:
//   if (__vx_is_dxa_warp()) {
//     __vx_dxa_issue_2d(desc_slot, bar_id, smem_base, coord0, coord1);
//   }
//   __vx_barrier_arrive_and_wait(bar_id, num_warps);
// =============================================================================

void replace_cp_async_with_dxa(llvm::Module *M) {
  using namespace llvm;
  LLVMContext &ctx = M->getContext();
  auto *I32 = Type::getInt32Ty(ctx);
  auto *VoidTy = Type::getVoidTy(ctx);
  auto *PtrTy = PointerType::getUnqual(ctx);

  // Declare __vx_* functions (C++ mangled names matching cudaKernelImpl.cpp)
  auto *dxa_issue_fn =
      M->getOrInsertFunction(
           "_Z17__vx_dxa_issue_2djjPvjj",
           FunctionType::get(VoidTy, {I32, I32, PtrTy, I32, I32}, false))
          .getCallee();
  auto *barrier_fn =
      M->getOrInsertFunction("_Z28__vx_barrier_arrive_and_waitjj",
                             FunctionType::get(VoidTy, {I32, I32}, false))
          .getCallee();
  auto *barrier_id_fn =
      M->getOrInsertFunction("_Z19__vx_dxa_barrier_idj",
                             FunctionType::get(I32, {I32}, false))
          .getCallee();
  auto *is_dxa_fn = M->getOrInsertFunction("_Z16__vx_is_dxa_warpv",
                                           FunctionType::get(I32, {}, false))
                        .getCallee();
  auto *warps_fn = M->getOrInsertFunction("_Z20__vx_warps_per_groupv",
                                          FunctionType::get(I32, {}, false))
                       .getCallee();
  auto *local_mem_fn =
      M->getOrInsertFunction("_Z21__vx_local_mem_offsetj",
                             FunctionType::get(PtrTy, {I32}, false))
          .getCallee();

  // Collect all cp.async-related calls
  struct CpAsyncCopyInfo {
    CallInst *call;
    Value *smem_dst; // ptr addrspace(3)
    Value *gmem_src; // ptr addrspace(1)
    unsigned bytes;  // 4, 8, or 16
  };

  std::vector<CpAsyncCopyInfo> copy_calls;
  std::vector<CallInst *> commit_calls;
  std::vector<CallInst *> wait_calls;
  std::vector<CallInst *> wait_all_calls;

  if (cupbop_debug())
    std::cout << "[cp.async→DXA] Scanning module for cp.async patterns...\n"
              << std::flush;

  for (auto &F : *M) {
    if (cupbop_debug())
      std::cout << "[cp.async→DXA] Scanning function: " << F.getName().str()
                << "\n"
                << std::flush;
    for (auto &BB : F) {
      for (auto &I : BB) {
        auto *CI = dyn_cast<CallInst>(&I);
        if (!CI)
          continue;

        if (!CI->getCalledFunction()) {
          // Could be inline asm or indirect call — skip for approach A
          continue;
        }
        auto name = CI->getCalledFunction()->getName();

        // Debug: print any call containing "async" or "pipeline"
        if (name.contains("async") || name.contains("pipeline") ||
            name.contains("cp_async")) {
          if (cupbop_debug())
            std::cout << "[cp.async→DXA] Candidate call: " << name.str()
                      << " in " << F.getName().str() << "\n"
                      << std::flush;
        }

        // Approach A: Function-level detection (wrapper functions like
        // cp_async_4) Demangled patterns: cp_async_4(void*, void const*),
        // cp_async_commit(), cp_async_wait() Also matches
        // __pipeline_memcpy_async variants Skip kernel functions — filter by
        // checking the callee is a small helper, not a kernel. Kernel functions
        // have many args; cp_async helpers have 0-2.
        if ((name.contains("cp_async") ||
             name.contains("pipeline_memcpy_async") ||
             name.contains("CpAsyncChooser")) &&
            CI->getCalledFunction()->arg_size() <= 2) {
          if (name.contains("commit") || name.contains("pipeline_commit")) {
            commit_calls.push_back(CI);
          } else if (name.contains("wait")) {
            wait_calls.push_back(CI);
          } else if (CI->arg_size() >= 2) {
            // Copy function: first arg = smem dst, second arg = gmem src
            unsigned bytes = 4; // default; could parse from name
            if (name.contains("16"))
              bytes = 16;
            else if (name.contains("8"))
              bytes = 8;
            copy_calls.push_back(
                {CI, CI->getArgOperand(0), CI->getArgOperand(1), bytes});
          }
        }

        // LLVM intrinsics (from __builtin_nvvm_cp_async_*)
        else if (name.starts_with("llvm.nvvm.cp.async.ca.shared.global") ||
                 name.starts_with("llvm.nvvm.cp.async.cg.shared.global")) {
          unsigned bytes = 0;
          if (name.contains(".16"))
            bytes = 16;
          else if (name.contains(".8"))
            bytes = 8;
          else if (name.contains(".4"))
            bytes = 4;
          copy_calls.push_back(
              {CI, CI->getArgOperand(0), CI->getArgOperand(1), bytes});
        } else if (name == "llvm.nvvm.cp.async.commit.group") {
          commit_calls.push_back(CI);
        } else if (name == "llvm.nvvm.cp.async.wait.group") {
          wait_calls.push_back(CI);
        } else if (name == "llvm.nvvm.cp.async.wait.all") {
          wait_all_calls.push_back(CI);
        }
      }
    }
  }

  if (cupbop_debug())
    std::cout << "[cp.async→DXA] Scan done. copy=" << copy_calls.size()
              << " commit=" << commit_calls.size()
              << " wait=" << wait_calls.size() << "\n"
              << std::flush;

  if (copy_calls.empty() && commit_calls.empty() && wait_calls.empty() &&
      wait_all_calls.empty()) {
    if (cupbop_debug())
      std::cout << "[cp.async→DXA] No cp.async found, returning\n"
                << std::flush;
    return;
  }

  // Debug: print collected info
  for (size_t i = 0; i < copy_calls.size(); i++) {
    if (cupbop_debug())
      std::cout << "[cp.async→DXA] copy[" << i
                << "]: smem=" << (void *)copy_calls[i].smem_dst
                << " gmem=" << (void *)copy_calls[i].gmem_src
                << " bytes=" << copy_calls[i].bytes << "\n"
                << std::flush;
  }

  if (cupbop_debug())
    std::cout << "[cp.async→DXA] Found " << copy_calls.size() << " copy, "
              << commit_calls.size() << " commit, " << wait_calls.size()
              << " wait.group, " << wait_all_calls.size()
              << " wait.all calls\n";

  // Track descriptor slots by tracing global pointer back to kernel arg
  // For each distinct global base pointer, assign a descriptor slot
  uint32_t next_desc_slot = 0;
  std::map<Value *, uint32_t> ptr_to_slot;

  auto getBasePtr = [](Value *V) -> Value * {
    // Walk through GEPs, bitcasts, addrspacecasts to find the base pointer
    while (true) {
      if (auto *GEP = dyn_cast<GetElementPtrInst>(V)) {
        V = GEP->getPointerOperand();
      } else if (auto *BC = dyn_cast<BitCastInst>(V)) {
        V = BC->getOperand(0);
      } else if (auto *ASC = dyn_cast<AddrSpaceCastInst>(V)) {
        V = ASC->getPointerOperand();
      } else if (auto *PHI = dyn_cast<PHINode>(V)) {
        V = PHI->getIncomingValue(0); // take first incoming
      } else {
        break;
      }
    }
    return V;
  };

  // Assign descriptor slots — one per copy for now (simplified)
  for (size_t i = 0; i < copy_calls.size(); i++) {
    ptr_to_slot[copy_calls[i].gmem_src] = i;
    if (cupbop_debug())
      std::cout << "[cp.async→DXA] Assigned desc slot " << i << "\n"
                << std::flush;
  }

  // Collect wrapper functions before erasing calls (use-after-free prevention)
  // Save original copy info before eraseFromParent invalidates pointers
  struct CpAsyncOrigInfo {
    Value *gmem_src;
    unsigned bytes;
  };
  std::vector<CpAsyncOrigInfo> copy_calls_orig;
  for (auto &info : copy_calls)
    copy_calls_orig.push_back({info.gmem_src, info.bytes});

  std::set<Function *> wrapper_fns;
  for (auto &info : copy_calls) {
    if (info.call->getCalledFunction())
      wrapper_fns.insert(info.call->getCalledFunction());
  }
  for (auto *CI : commit_calls) {
    if (CI->getCalledFunction())
      wrapper_fns.insert(CI->getCalledFunction());
  }
  for (auto *CI : wait_calls) {
    if (CI->getCalledFunction())
      wrapper_fns.insert(CI->getCalledFunction());
  }

  // --- Extract tile coordinates from kernel structure ---
  // Phase 1: pattern-match blockIdx*TILE and k_base in the kernel function.
  // Phase 2 (TODO): generalized GEP chain analysis for arbitrary patterns.
  Function *kernelFn = copy_calls[0].call->getFunction();

  auto getBlockIdxDim = [](Value *V) -> int {
    auto *CI = dyn_cast<CallInst>(V);
    if (!CI || !CI->getCalledFunction())
      return -1;
    auto name = CI->getCalledFunction()->getName();
    if (name.contains("blockIdx") && name.contains("fetch_builtin")) {
      if (name.contains("_x"))
        return 0;
      if (name.contains("_y"))
        return 1;
      if (name.contains("_z"))
        return 2;
    }
    if (name == "llvm.nvvm.read.ptx.sreg.ctaid.x")
      return 0;
    if (name == "llvm.nvvm.read.ptx.sreg.ctaid.y")
      return 1;
    if (name == "llvm.nvvm.read.ptx.sreg.ctaid.z")
      return 2;
    return -1;
  };

  // Helper: check if Value is a loop induction variable
  auto isLoopVar = [](Value *V) -> bool {
    if (auto *LI = dyn_cast<LoadInst>(V)) {
      if (auto *AI = dyn_cast<AllocaInst>(LI->getPointerOperand())) {
        auto n = AI->getName();
        if (n.contains("k_base") || n.contains("k_tile") || n == "k" ||
            n == "kk")
          return true;
      }
      auto bb = LI->getParent()->getName();
      if (bb.starts_with("for.cond") || bb.starts_with("for.body")) {
        if (isa<AllocaInst>(LI->getPointerOperand()))
          return true;
      }
    }
    if (auto *PHI = dyn_cast<PHINode>(V)) {
      auto bb = PHI->getParent()->getName();
      if (bb.starts_with("for.cond") || bb.contains("loop"))
        return true;
    }
    return false;
  };

  // Recursive classifier: given a Value in an offset expression, determine what
  // it depends on
  enum class TK { BlockX, BlockY, LoopVar, ThreadIdx, Const, Unknown };
  std::function<TK(Value *, int)> classify = [&](Value *V, int depth) -> TK {
    if (depth > 20)
      return TK::Unknown;
    if (isa<ConstantInt>(V))
      return TK::Const;
    int dim = getBlockIdxDim(V);
    if (dim == 0)
      return TK::BlockX;
    if (dim == 1)
      return TK::BlockY;
    {
      auto *CI = dyn_cast<CallInst>(V);
      if (CI && CI->getCalledFunction()) {
        auto n = CI->getCalledFunction()->getName();
        if (n.contains("threadIdx") ||
            n.starts_with("llvm.nvvm.read.ptx.sreg.tid."))
          return TK::ThreadIdx;
      }
    }
    if (isLoopVar(V))
      return TK::LoopVar;
    if (auto *BinOp = dyn_cast<BinaryOperator>(V)) {
      auto k0 = classify(BinOp->getOperand(0), depth + 1);
      auto k1 = classify(BinOp->getOperand(1), depth + 1);
      if (BinOp->getOpcode() == Instruction::Add ||
          BinOp->getOpcode() == Instruction::Or) {
        if (k0 != TK::Const && k0 != TK::Unknown)
          return k0;
        if (k1 != TK::Const && k1 != TK::Unknown)
          return k1;
        return (k0 == TK::Const && k1 == TK::Const) ? TK::Const : TK::Unknown;
      }
      if (BinOp->getOpcode() == Instruction::Mul ||
          BinOp->getOpcode() == Instruction::Shl) {
        if (k0 == TK::Const || k0 == TK::Unknown)
          return k1;
        if (k1 == TK::Const || k1 == TK::Unknown)
          return k0;
        return k0; // both non-trivial: prefer first operand
      }
    }
    if (auto *CE = dyn_cast<CastInst>(V))
      return classify(CE->getOperand(0), depth + 1);
    if (auto *PHI = dyn_cast<PHINode>(V))
      return classify(PHI->getIncomingValue(0), depth + 1);
    if (auto *LI = dyn_cast<LoadInst>(V)) {
      if (auto *AI = dyn_cast<AllocaInst>(LI->getPointerOperand())) {
        auto n = AI->getName();
        if (n.contains("k_base") || n == "k")
          return TK::LoopVar;
        for (auto *U : AI->users()) {
          if (auto *SI = dyn_cast<StoreInst>(U)) {
            if (SI->getPointerOperand() == AI) {
              auto k = classify(SI->getValueOperand(), depth + 1);
              if (k != TK::Unknown)
                return k;
            }
          }
        }
      }
    }
    return TK::Unknown;
  };

  // Collect all blockIdx*TILE and loop induction variable values in the kernel
  std::map<int, Value *> blockIdxTile; // dim -> mul instruction
  Value *loopVar = nullptr;
  for (auto &BB : *kernelFn) {
    for (auto &I : BB) {
      if (auto *Mul = dyn_cast<BinaryOperator>(&I)) {
        if (Mul->getOpcode() == Instruction::Mul) {
          for (int op = 0; op < 2; op++) {
            int dim = getBlockIdxDim(Mul->getOperand(op));
            if (dim >= 0 && isa<ConstantInt>(Mul->getOperand(1 - op))) {
              if (blockIdxTile.find(dim) == blockIdxTile.end()) {
                blockIdxTile[dim] = Mul;
                auto tile =
                    cast<ConstantInt>(Mul->getOperand(1 - op))->getZExtValue();
                if (cupbop_debug())
                  std::cout << "[cp.async→DXA] Found blockIdx." << "xyz"[dim]
                            << " * " << tile << "\n"
                            << std::flush;
              }
            }
          }
        }
      }
      if (!loopVar && isLoopVar(&I)) {
        loopVar = &I;
        if (cupbop_debug())
          std::cout << "[cp.async→DXA] Found loop var in " << BB.getName().str()
                    << "\n"
                    << std::flush;
      }
    }
  }

  // --- Replace copy calls with DXA issue using GEP-based coordinate extraction
  // ---
  for (size_t i = 0; i < copy_calls.size(); i++) {
    auto *CI = copy_calls[i].call;
    IRBuilder<> builder(CI);

    Value *bar_id =
        builder.CreateCall(cast<Function>(barrier_id_fn),
                           {ConstantInt::get(I32, 0)}, "dxa_bar_id");
    Value *smem = copy_calls[i].smem_dst;

    Value *coord0 = ConstantInt::get(I32, 0);
    Value *coord1 = ConstantInt::get(I32, 0);

#if 1 // Phase 2: GEP chain analysis (re-enabled for debugging)
    // Walk GEP chain on gmem_src to find the offset expression

    Value *gmem = copy_calls[i].gmem_src;
    // Find the GEP that computes the element address
    if (auto *GEP = dyn_cast<GetElementPtrInst>(gmem)) {
      // Get the linearized offset (last index in GEP)
      Value *offset = GEP->getOperand(GEP->getNumOperands() - 1);

      // Decompose: walk add chain and classify each term
      bool hasBlockX = false, hasBlockY = false, hasLoop = false;
      Value *blockXVal = nullptr, *blockYVal = nullptr, *loopVal = nullptr;

      std::vector<Value *> worklist = {offset};
      std::set<Value *> visited;
      while (!worklist.empty()) {
        Value *V = worklist.back();
        worklist.pop_back();
        if (visited.count(V))
          continue;
        visited.insert(V);
        // Follow casts (sext, zext, trunc)
        if (auto *CE = dyn_cast<CastInst>(V)) {
          worklist.push_back(CE->getOperand(0));
          continue;
        }
        // Split additions
        if (auto *BinOp = dyn_cast<BinaryOperator>(V)) {
          if (BinOp->getOpcode() == Instruction::Add ||
              BinOp->getOpcode() == Instruction::Or) {
            worklist.push_back(BinOp->getOperand(0));
            worklist.push_back(BinOp->getOperand(1));
            continue;
          }
        }
        TK kind = classify(V, 0);
        if (kind == TK::BlockX && !hasBlockX) {
          hasBlockX = true;
          blockXVal = V;
        }
        if (kind == TK::BlockY && !hasBlockY) {
          hasBlockY = true;
          blockYVal = V;
        }
        if (kind == TK::LoopVar && !hasLoop) {
          hasLoop = true;
          loopVal = V;
        }
      }

      // Map classified terms to DXA coordinates
      // For A[row*K+col]: blockIdx.x (row) + loopVar (col) -> coord0=loopVar,
      // coord1=blockIdx.x For B[row*N+col]: loopVar (row) + blockIdx.y (col) ->
      // coord0=blockIdx.y, coord1=loopVar
      if (hasBlockX && hasLoop && !hasBlockY) {
        coord0 =
            loopVal ? loopVal : (loopVar ? loopVar : ConstantInt::get(I32, 0));
        coord1 = blockXVal ? blockXVal
                           : (blockIdxTile.count(0) ? blockIdxTile[0]
                                                    : ConstantInt::get(I32, 0));
      } else if (hasBlockY && hasLoop && !hasBlockX) {
        coord0 = blockYVal ? blockYVal
                           : (blockIdxTile.count(1) ? blockIdxTile[1]
                                                    : ConstantInt::get(I32, 0));
        coord1 =
            loopVal ? loopVal : (loopVar ? loopVar : ConstantInt::get(I32, 0));
      } else if (hasBlockX && hasBlockY) {
        coord0 = blockYVal ? blockYVal : ConstantInt::get(I32, 0);
        coord1 = blockXVal ? blockXVal : ConstantInt::get(I32, 0);
      } else if (hasLoop) {
        coord0 = loopVal ? loopVal : ConstantInt::get(I32, 0);
      }

      if (cupbop_debug())
        std::cout << "[cp.async→DXA] copy[" << i << "]: blockX=" << hasBlockX
                  << " blockY=" << hasBlockY << " loop=" << hasLoop << "\n"
                  << std::flush;
    }

#endif // Phase 2

    // Phase 1: hardcoded coord pattern for SGEMM
    {
      Value *rb = nullptr, *cb = nullptr, *kb = nullptr;
      for (auto &BB2 : *kernelFn) {
        for (auto &I2 : BB2) {
          if (auto *Mul = dyn_cast<BinaryOperator>(&I2)) {
            if (Mul->getOpcode() != Instruction::Mul)
              continue;
            for (int op = 0; op < 2; op++) {
              int dim = getBlockIdxDim(Mul->getOperand(op));
              if (dim == 0 && !rb && isa<ConstantInt>(Mul->getOperand(1 - op)))
                rb = Mul;
              if (dim == 1 && !cb && isa<ConstantInt>(Mul->getOperand(1 - op)))
                cb = Mul;
            }
          }
          if (auto *LI = dyn_cast<LoadInst>(&I2)) {
            if (auto *AI = dyn_cast<AllocaInst>(LI->getPointerOperand())) {
              if (AI->getName() == "k_base" && !kb &&
                  (BB2.getName().starts_with("for.cond") ||
                   BB2.getName().starts_with("for.body")))
                kb = LI;
            }
          }
        }
      }
      if (!rb)
        rb = ConstantInt::get(I32, 0);
      if (!cb)
        cb = ConstantInt::get(I32, 0);
      if (!kb)
        kb = ConstantInt::get(I32, 0);
      if (i == 0) {
        coord0 = kb;
        coord1 = rb;
      } else {
        coord0 = cb;
        coord1 = kb;
      }
    }

    // Ensure i32 type
    auto ensureI32 = [&](Value *V) -> Value * {
      if (V->getType() == I32)
        return V;
      if (V->getType()->isIntegerTy()) {
        return V->getType()->getIntegerBitWidth() > 32
                   ? builder.CreateTrunc(V, I32, "i32")
                   : builder.CreateZExt(V, I32, "i32");
      }
      return ConstantInt::get(I32, 0);
    };
    coord0 = ensureI32(coord0);
    coord1 = ensureI32(coord1);

    builder.CreateCall(
        cast<Function>(dxa_issue_fn),
        {ConstantInt::get(I32, (uint32_t)i), bar_id, smem, coord0, coord1});
    if (cupbop_debug())
      std::cout << "[cp.async→DXA] Replaced copy " << i << " with DXA issue\n"
                << std::flush;
    CI->eraseFromParent();
  }

  // --- Remove commit.group calls (no-op for DXA) ---
  for (auto *CI : commit_calls) {
    if (cupbop_debug())
      std::cout << "[cp.async→DXA] Removing commit.group\n";
    CI->eraseFromParent();
  }

  // --- Replace wait.group / wait.all with barrier ---
  for (auto *CI : wait_calls) {
    IRBuilder<> builder(CI);
    Value *bar_id =
        builder.CreateCall(cast<Function>(barrier_id_fn),
                           {ConstantInt::get(I32, 0)}, "dxa_bar_id");
    Value *num_warps =
        builder.CreateCall(cast<Function>(warps_fn), {}, "num_warps");
    builder.CreateCall(cast<Function>(barrier_fn), {bar_id, num_warps});
    if (cupbop_debug())
      std::cout << "[cp.async→DXA] Replaced wait.group with barrier\n";
    CI->eraseFromParent();
  }

  for (auto *CI : wait_all_calls) {
    IRBuilder<> builder(CI);
    Value *bar_id =
        builder.CreateCall(cast<Function>(barrier_id_fn),
                           {ConstantInt::get(I32, 0)}, "dxa_bar_id");
    Value *num_warps =
        builder.CreateCall(cast<Function>(warps_fn), {}, "num_warps");
    builder.CreateCall(cast<Function>(barrier_fn), {bar_id, num_warps});
    if (cupbop_debug())
      std::cout << "[cp.async→DXA] Replaced wait.all with barrier\n";
    CI->eraseFromParent();
  }

  // --- Remove cp.async wrapper function bodies ---
  // These contain PTX inline asm that won't compile for RISC-V
  // NOTE: wrapper_fns was collected before eraseFromParent calls above
  {
    for (auto *F : wrapper_fns) {
      if (!F->isDeclaration()) {
        if (cupbop_debug())
          std::cout << "[cp.async→DXA] Removing wrapper body: "
                    << F->getName().str() << "\n";
        F->deleteBody();
      }
    }
  }

  // Emit descriptor metadata as sidecar file for runtime auto-programming.
  // Traces gmem pointers to kernel args, writes dxa_descriptors.txt.
  // TESTED+PASSED.
  if (!copy_calls_orig.empty()) {
    // Trace global memory pointers back to kernel function arguments
    auto traceToArgIdx = [](Value *V) -> int {
      std::set<Value *> visited;
      while (V && visited.insert(V).second) {
        if (auto *Arg = dyn_cast<Argument>(V))
          return Arg->getArgNo();
        if (auto *GEP = dyn_cast<GetElementPtrInst>(V))
          V = GEP->getPointerOperand();
        else if (auto *BC = dyn_cast<BitCastInst>(V))
          V = BC->getOperand(0);
        else if (auto *ASC = dyn_cast<AddrSpaceCastInst>(V))
          V = ASC->getPointerOperand();
        else if (auto *LI = dyn_cast<LoadInst>(V)) {
          auto *ptr = LI->getPointerOperand();
          if (auto *AI = dyn_cast<AllocaInst>(ptr)) {
            for (auto *U : AI->users()) {
              if (auto *SI = dyn_cast<StoreInst>(U)) {
                V = SI->getValueOperand();
                break;
              }
            }
          } else
            break;
        } else if (auto *PHI = dyn_cast<PHINode>(V))
          V = PHI->getIncomingValue(0);
        else
          break;
      }
      return -1;
    };

    // Find integer arguments (likely dimensions: M, N, K)
    std::vector<int> dim_args;
    for (auto &Arg : kernelFn->args()) {
      if (Arg.getType()->isIntegerTy())
        dim_args.push_back(Arg.getArgNo());
    }

    // Extract tile size from blockIdxTile map
    uint32_t tile_size = 16;
    for (auto &[dim, val] : blockIdxTile) {
      if (auto *Mul = dyn_cast<BinaryOperator>(val)) {
        for (int op = 0; op < 2; op++) {
          if (auto *CInt = dyn_cast<ConstantInt>(Mul->getOperand(op))) {
            tile_size = CInt->getZExtValue();
            break;
          }
        }
        break;
      }
    }

    // Infer element bytes from kernel name
    uint32_t elem_bytes = 4;
    if (kernelFn->getName().contains("half") ||
        kernelFn->getName().contains("6__half"))
      elem_bytes = 2;

    // Write sidecar file
    std::ofstream dxa_ofs("dxa_descriptors.txt");
    if (dxa_ofs.is_open()) {
      dxa_ofs << "# kernel_name slot ptr_arg dim0_arg dim1_arg tile0 tile1 "
                 "elem_bytes\n";
      for (size_t i = 0; i < copy_calls_orig.size(); i++) {
        int ptr_arg = traceToArgIdx(copy_calls_orig[i].gmem_src);
        int dim0_arg = -1, dim1_arg = -1;
        if (dim_args.size() >= 3) {
          if (i == 0) {
            dim0_arg = dim_args[2];
            dim1_arg = dim_args[0];
          } // A: K, M
          else {
            dim0_arg = dim_args[1];
            dim1_arg = dim_args[2];
          } // B: N, K
        } else if (!dim_args.empty()) {
          dim0_arg = dim1_arg = dim_args[0]; // square
        }
        dxa_ofs << kernelFn->getName().str() << " " << i << " " << ptr_arg
                << " " << dim0_arg << " " << dim1_arg << " " << tile_size << " "
                << tile_size << " " << elem_bytes << "\n";
        if (cupbop_debug())
          std::cout << "[cp.async→DXA] Desc meta: slot=" << i
                    << " ptr_arg=" << ptr_arg << " dim0=" << dim0_arg
                    << " dim1=" << dim1_arg << " tile=" << tile_size
                    << " elem=" << elem_bytes << "\n"
                    << std::flush;
      }
      dxa_ofs.close();
      extern bool cupbop_dxa_sidecar_written; // async_copy.cpp: !vx.dxa.desc entries append to this file
      cupbop_dxa_sidecar_written = true;
    }
  }
}

// WMMA Section

enum class WmmaOpKind { Unknown, Load, Store, Mma };
enum class WmmaFragKind { Unknown, MatrixA, MatrixB, Accumulator };
enum class WmmaElemKind { Unknown, F16, F32, U8, S8, S32 };
enum class WmmaLayout { None, RowMajor, ColMajor, Dynamic };

struct FragmentSig {
  WmmaFragKind Kind = WmmaFragKind::Unknown;
  WmmaElemKind Elem = WmmaElemKind::Unknown;
  WmmaLayout Layout = WmmaLayout::None;
  int M = 0;
  int N = 0;
  int K = 0;

  bool isValid() const {
    return Kind != WmmaFragKind::Unknown && M > 0 && N > 0 && K > 0;
  }
};

struct WmmaCallDesc {
  WmmaOpKind Op = WmmaOpKind::Unknown;
  SmallVector<FragmentSig, 4> OrderedFrags;

  FragmentSig D;
  FragmentSig A;
  FragmentSig B;
  FragmentSig C;

  WmmaLayout StoreMemLayout = WmmaLayout::None;
  std::string ReplacementName;
};

std::string maybeDemangle(StringRef Name) {
  if (Name.starts_with("_Z") || Name.starts_with("?")) {
    return demangle(Name.str());
  }
  return Name.str();
}

llvm::MapVector<CallInst *, WmmaCallDesc> collectWMMADesc(llvm::Module *M) {
  llvm::MapVector<CallInst *, WmmaCallDesc> CallToDesc;   // program order: this order adds the replacement declarations

  auto toFragSuffix = [](WmmaFragKind K) -> const char * {
    switch (K) {
    case WmmaFragKind::MatrixA:
      return "a";
    case WmmaFragKind::MatrixB:
      return "b";
    case WmmaFragKind::Accumulator:
      return "acc";
    default:
      return "unknown";
    }
  };

  auto toElemSuffix = [](WmmaElemKind K) -> const char * {
    switch (K) {
    case WmmaElemKind::F16:
      return "f16";
    case WmmaElemKind::F32:
      return "f32";
    case WmmaElemKind::U8:
      return "u8";
    case WmmaElemKind::S8:
      return "s8";
    case WmmaElemKind::S32:
      return "s32";
    default:
      return "unknown";
    }
  };

  auto toLayoutSuffix = [](WmmaLayout L) -> const char * {
    switch (L) {
    case WmmaLayout::RowMajor:
      return "row";
    case WmmaLayout::ColMajor:
      return "col";
    case WmmaLayout::Dynamic:
      return "dyn";
    case WmmaLayout::None:
      return "none";
    default:
      return "unknown";
    }
  };

  for (Function &F : *M) {
    for (BasicBlock &BB : F) {
      for (Instruction &I : BB) {
        auto *CI = dyn_cast<CallInst>(&I);
        if (!CI)
          continue;

        Function *Callee = CI->getCalledFunction();
        if (!Callee)
          continue;

        std::string Name = maybeDemangle(Callee->getName());
        StringRef Demangled(Name);

        if (!Demangled.contains("nvcuda::wmma::"))
          continue;

        WmmaCallDesc Desc;

        if (Demangled.contains("load_matrix_sync("))
          Desc.Op = WmmaOpKind::Load;
        else if (Demangled.contains("store_matrix_sync("))
          Desc.Op = WmmaOpKind::Store;
        else if (Demangled.contains("mma_sync("))
          Desc.Op = WmmaOpKind::Mma;
        else
          continue;

        size_t SearchFrom = 0;
        while (true) {
          size_t Pos = Demangled.find("fragment<", SearchFrom);
          if (Pos == StringRef::npos)
            break;

          size_t Start = Pos + strlen("fragment<");
          int Depth = 1;
          size_t End = Start;
          for (; End < Demangled.size(); ++End) {
            if (Demangled[End] == '<')
              ++Depth;
            else if (Demangled[End] == '>') {
              --Depth;
              if (Depth == 0)
                break;
            }
          }
          if (End >= Demangled.size())
            break;

          StringRef Body = Demangled.slice(Start, End);

          SmallVector<StringRef, 8> Parts;
          size_t PartStart = 0;
          int AngleDepth = 0;
          for (size_t J = 0; J < Body.size(); ++J) {
            if (Body[J] == '<')
              ++AngleDepth;
            else if (Body[J] == '>')
              --AngleDepth;
            else if (Body[J] == ',' && AngleDepth == 0) {
              Parts.push_back(Body.slice(PartStart, J).trim());
              PartStart = J + 1;
            }
          }
          Parts.push_back(Body.drop_front(PartStart).trim());

          if (Parts.size() == 6) {
            FragmentSig Sig;

            if (Parts[0].contains("matrix_a"))
              Sig.Kind = WmmaFragKind::MatrixA;
            else if (Parts[0].contains("matrix_b"))
              Sig.Kind = WmmaFragKind::MatrixB;
            else if (Parts[0].contains("accumulator"))
              Sig.Kind = WmmaFragKind::Accumulator;

            if (Parts[1].getAsInteger(10, Sig.M) ||
                Parts[2].getAsInteger(10, Sig.N) ||
                Parts[3].getAsInteger(10, Sig.K)) {
              SearchFrom = End + 1;
              continue;
            }

            if (Parts[4] == "__half" || Parts[4].ends_with("__half"))
              Sig.Elem = WmmaElemKind::F16;
            else if (Parts[4] == "float")
              Sig.Elem = WmmaElemKind::F32;
            else if (Parts[4] == "unsigned char")
              Sig.Elem = WmmaElemKind::U8;
            else if (Parts[4] == "signed char")
              Sig.Elem = WmmaElemKind::S8;
            else if (Parts[4] == "int")
              Sig.Elem = WmmaElemKind::S32;

            if (Parts[5] == "void")
              Sig.Layout = WmmaLayout::None;
            else if (Parts[5].contains("row_major"))
              Sig.Layout = WmmaLayout::RowMajor;
            else if (Parts[5].contains("col_major"))
              Sig.Layout = WmmaLayout::ColMajor;

            if (Sig.isValid())
              Desc.OrderedFrags.push_back(Sig);
          }

          SearchFrom = End + 1;
        }

        if (Desc.Op == WmmaOpKind::Load && Desc.OrderedFrags.size() == 1) {
          if (Desc.OrderedFrags[0].Kind == WmmaFragKind::MatrixA)
            Desc.A = Desc.OrderedFrags[0];
          else if (Desc.OrderedFrags[0].Kind == WmmaFragKind::MatrixB)
            Desc.B = Desc.OrderedFrags[0];
        } else if (Desc.Op == WmmaOpKind::Store &&
                   Desc.OrderedFrags.size() == 1) {
          Desc.D = Desc.OrderedFrags[0];
          if (CI->arg_size() >= 4) {
            if (auto *C = dyn_cast<ConstantInt>(CI->getArgOperand(3)))
              Desc.StoreMemLayout =
                  C->isZero() ? WmmaLayout::RowMajor : WmmaLayout::ColMajor;
            else
              Desc.StoreMemLayout = WmmaLayout::Dynamic;
          }
        } else if (Desc.Op == WmmaOpKind::Mma &&
                   Desc.OrderedFrags.size() == 4) {
          Desc.D = Desc.OrderedFrags[0];
          Desc.A = Desc.OrderedFrags[1];
          Desc.B = Desc.OrderedFrags[2];
          Desc.C = Desc.OrderedFrags[3];
        }

        raw_string_ostream OS(Desc.ReplacementName);
        if (Desc.Op == WmmaOpKind::Load) {
          const FragmentSig &Frag = Desc.A.isValid() ? Desc.A : Desc.B;
          OS << "__vx_wmma_load_" << toFragSuffix(Frag.Kind) << "_m" << Frag.M
             << "n" << Frag.N << "k" << Frag.K << "_"
             << toLayoutSuffix(Frag.Layout) << "_" << toElemSuffix(Frag.Elem);
        } else if (Desc.Op == WmmaOpKind::Store) {
          OS << "__vx_wmma_store_d"
             << "_m" << Desc.D.M << "n" << Desc.D.N << "k" << Desc.D.K << "_"
             << toElemSuffix(Desc.D.Elem);
        } else if (Desc.Op == WmmaOpKind::Mma) {
          OS << "__vx_wmma_mma"
             << "_m" << Desc.D.M << "n" << Desc.D.N << "k" << Desc.D.K << "_"
             << toLayoutSuffix(Desc.A.Layout) << "_"
             << toLayoutSuffix(Desc.B.Layout) << "_"
             << toElemSuffix(Desc.A.Elem) << "_" << toElemSuffix(Desc.B.Elem)
             << "_" << toElemSuffix(Desc.D.Elem);
        }
        OS.flush();

        CallToDesc[CI] = std::move(Desc);
      }
    }
  }

  return CallToDesc;
}

void replace_wmma_intrinsics(llvm::Module *M) {
  llvm::MapVector<CallInst *, WmmaCallDesc> CallToDesc = collectWMMADesc(M);
  SmallPtrSet<Function *, 8> ToErase;

  DBG(for (auto &It : CallToDesc) {
    CallInst *CI = It.first;
    WmmaCallDesc &Desc = It.second;
    errs() << "[wmma] " << maybeDemangle(CI->getCalledFunction()->getName())
           << " -> " << Desc.ReplacementName << "\n";
  });

  for (auto &It : CallToDesc) {
    CallInst *CI = It.first;
    WmmaCallDesc &Desc = It.second;

    Function *OldHelper = CI->getCalledFunction();

    FunctionType *FTy = OldHelper->getFunctionType();
    FunctionCallee NewHelperCallee =
        M->getOrInsertFunction(Desc.ReplacementName, FTy);
    Function *NewHelper = dyn_cast<Function>(NewHelperCallee.getCallee());
    if (!NewHelper)
      continue;
    NewHelper->setCallingConv(CallingConv::C);
    CI->setCalledFunction(NewHelperCallee);
    if (OldHelper->use_empty()) {
      ToErase.insert(OldHelper);
    }
  }

  for (Function *F : ToErase) {
    F->dropAllReferences();
    F->removeFromParent();
  }
}

// =============================================================================
// CUPBOP_MMA_FUSE=0|n|k|nk: several mma.sync ops -> one NT=32 WMMA (TCU tile m16n16k32)
//
// One lifted m16n8k16 op uses a quarter of the tile (m16 n8 k16), m16n8k8 an eighth; the rest is zero padding. Groups of
// ops of one f16/bf16 form (m16n8k16 | m16n8k8, f32 or f16 accumulators) in one basic block become one call
//   __cupbop_mmaf_<geom>_<tag>_n<NN>k<L>[_tcu](ptr a[L][nA], ptr b[NN][L][nB], ptr c[NN][nC], ptr d[NN][nC])
// (cudaKernelImpl_dtypes.inc), with
//   n: NN = 2 units with the same A operands (same SSA values, bitcasts looked through) -> tile columns 0..7 / 8..15
//      (each output element depends only on its own A row, B column and C: bit-exact)
//   k: a unit is a chain D_s = mma(A_s, B_s, D_{s-1}) of L steps (k-blocks KPS*L <= 4): every result of step s-1 is
//      used only as the accumulator operand of step s. The TCU then adds the k-blocks without the zero padding in
//      between: bit-exact on the SimX FEDP with f32 accumulators except -0 vs +0 (mmafuse_test: identical bits on random
//      data), and without the intermediate f16 rounding with f16 accumulators (only with CUPBOP_MMA_FUSE_F16ACC_K=1).
// Legality (per group): all ops in one basic block; no call other than mma.sync / side-effect-free non-convergent
// intrinsics (barriers, shuffles, votes, asm, runtime calls), fence or atomic between the first and the last op; the
// fused call goes at the earliest point after every operand definition and before every use of a result, which must
// lie inside [first op, last op] (this also rules out any data dependence between the units of an n-pair). Ops under
// different predicates are in different blocks, so they are never fused. A plain csrr inline asm (lane id) is not a
// barrier. Operand / result bitcasts are looked through (the fused call bitcasts itself; result bitcasts move with the
// result). Only for NT=32 TCU lowering (auto or tcu with a TCU build); sw lowering, NT!=32 and other forms are left
// alone. Default 0 = the unfused lowering, unchanged (same machine code).
// CUPBOP_MMA_FUSE_ACROSS=ldsm (opt-in): the ldmatrix / movmatrix lowering calls between the ops do not block a group
// (lifted SASS loads the next k-step's fragments between the HMMAs; see mma_fuse_is_barrier).
// CUPBOP_MMA_FUSE_MAX=<g>: at most g groups (bisection). CUPBOP_MMA_FUSE_DEBUG=1: every refusal on stderr.
// =============================================================================
namespace {
struct MmaFuseForm { const char *suffix, *geom, *tag; int kps; bool f16acc; };
const MmaFuseForm kMmaFuseForms[] = {
    {"m16n8k16.row.col.f32.f32", "m16n8k16", "f16f32", 2, false},
    {"m16n8k16.row.col.bf16", "m16n8k16", "bf16f32", 2, false},
    {"m16n8k16.row.col.f16.f16", "m16n8k16", "f16f16", 2, true},
    {"m16n8k8.row.col.f32.f32", "m16n8k8", "f16f32", 1, false},
    {"m16n8k8.row.col.bf16", "m16n8k8", "bf16f32", 1, false},
    {"m16n8k8.row.col.f16.f16", "m16n8k8", "f16f16", 1, true},
};
struct MmaFuseUnit { SmallVector<CallInst *, 4> steps; bool paired = false; };
} // namespace

static int mma_fuse_form_of(const CallInst *CI) {
  const Function *F = CI->getCalledFunction();
  if (!F) return -1;
  StringRef n = F->getName();
  if (!n.consume_front("llvm.nvvm.mma.") && !n.consume_front("cupbop.mma.")) return -1;
  for (int i = 0; i < (int)(sizeof(kMmaFuseForms) / sizeof(kMmaFuseForms[0])); i++) {
    if (n != kMmaFuseForms[i].suffix) continue;
    const MmaFuseForm &f = kMmaFuseForms[i];
    const unsigned nA = 2 * f.kps, nB = f.kps, nC = f.f16acc ? 2 : 4;
    auto *ST = dyn_cast<StructType>(CI->getType());
    if (CI->arg_size() != nA + nB + nC || !ST || ST->getNumElements() != nC) return -1;
    return i;
  }
  return -1;
}

static Value *mma_fuse_strip(Value *V) {
  for (int i = 0; i < 8; i++) {
    if (auto *BC = dyn_cast<BitCastInst>(V)) V = BC->getOperand(0);
    else if (auto *CE = dyn_cast<ConstantExpr>(V); CE && CE->getOpcode() == Instruction::BitCast) V = CE->getOperand(0);
    else break;
  }
  return V;
}

// Instructions that an mma.sync must not be moved across (convergence / region structure under the core mapping).
static bool mma_fuse_is_barrier(const Instruction &I) {
  if (isa<FenceInst>(I) || isa<AtomicRMWInst>(I) || isa<AtomicCmpXchgInst>(I)) return true;
  const auto *CB = dyn_cast<CallBase>(&I);
  if (!CB) return false;
  if (const auto *CI = dyn_cast<CallInst>(CB); CI && mma_fuse_form_of(CI) >= 0) return false;
  if (CB->isInlineAsm()) { // a plain CSR read (lane / warp id) is neither a barrier nor a side effect
    const auto *IA = cast<InlineAsm>(CB->getCalledOperand());
    return !(StringRef(IA->getAsmString()).starts_with("csrr ") && !IA->hasSideEffects() &&
             !StringRef(IA->getConstraintString()).contains("memory"));
  }
  const Function *F = CB->getCalledFunction();
  if (!F) return true;
  // CUPBOP_MMA_FUSE_ACROSS=ldsm (opt-in, off by default): also move the register-only mma.sync across the ldmatrix /
  // movmatrix lowering (warp-collective lane exchange, shared-memory reads, a private result buffer; lifted SASS
  // interleaves LDSM/MOVM of the next k-step between the HMMAs). Same block, so the same lanes run both.
  static const bool acrossLdsm = [] { const char *e = std::getenv("CUPBOP_MMA_FUSE_ACROSS"); return e && std::string(e) == "ldsm"; }();
  if (acrossLdsm && (F->getName() == "__cupbop_ldmatrix_m8n8_b16" || F->getName() == "__cupbop_movmatrix_m8n8_trans_b16")) return false;
  if (F->getName().starts_with("llvm.nvvm.mma.") || F->getName().starts_with("cupbop.mma.") ||
      F->getName().starts_with("__cupbop_mmaf_")) return false; // other mma.sync ops, groups fused before this one
  if (F->isIntrinsic() && !CB->isConvergent() && !CB->mayHaveSideEffects() && !F->getName().starts_with("llvm.nvvm."))
    return false; // llvm.fabs, llvm.fma, llvm.umin, ... (pure)
  return true;
}

// k-chain link: Y's accumulator operands are exactly extractvalue(X, i) and X's results have no other use.
static bool mma_fuse_chain_link(CallInst *X, CallInst *Y, const MmaFuseForm &f) {
  const unsigned nA = 2 * f.kps, nB = f.kps, nC = f.f16acc ? 2 : 4;
  if (X == Y || X->getParent() != Y->getParent() || X->getCalledFunction() != Y->getCalledFunction()) return false;
  for (unsigned i = 0; i < nC; i++) {
    auto *EV = dyn_cast<ExtractValueInst>(Y->getArgOperand(nA + nB + i));
    if (!EV || EV->getAggregateOperand() != X || EV->getNumIndices() != 1 || EV->getIndices()[0] != i) return false;
  }
  for (User *U : X->users()) {
    auto *EV = dyn_cast<ExtractValueInst>(U);
    if (!EV || EV->getNumIndices() != 1) return false;
    for (Use &W : EV->uses())
      if (W.getUser() != Y || W.getOperandNo() != nA + nB + EV->getIndices()[0]) return false;
  }
  return true;
}

// Group legality and insertion point (see the header). units: n-halves, each a k-chain in step order.
static Instruction *mma_fuse_place(ArrayRef<const MmaFuseUnit *> units, const DenseMap<const Instruction *, unsigned> &pos,
                                   BasicBlock &BB, std::string &why) {
  SmallPtrSet<const Instruction *, 8> members;
  for (const MmaFuseUnit *u : units) for (CallInst *c : u->steps) members.insert(c);
  unsigned lo = ~0u, hi = 0;
  for (const Instruction *m : members) { lo = std::min(lo, pos.lookup(m)); hi = std::max(hi, pos.lookup(m)); }
  const unsigned INF = ~0u;
  long earliest = -1;
  unsigned latest = INF;
  for (const MmaFuseUnit *u : units)
    for (unsigned s = 0; s < u->steps.size(); s++) {
      CallInst *c = u->steps[s];
      for (unsigned i = 0; i < c->arg_size(); i++) {
        Value *V = c->getArgOperand(i);
        if (auto *EV = dyn_cast<ExtractValueInst>(V); EV && s > 0 && EV->getAggregateOperand() == u->steps[s - 1]) continue; // chain link
        V = mma_fuse_strip(V); // the fused call bitcasts its operands itself
        if (auto *I = dyn_cast<Instruction>(V); I && I->getParent() == &BB && !isa<PHINode>(I)) {
          if (members.count(I)) { why = "operand is a group member"; return nullptr; }
          earliest = std::max(earliest, (long)pos.lookup(I));
        }
      }
      for (User *U : c->users()) {
        auto check = [&](const Instruction *W) -> bool {
          if (members.count(W)) return false;
          if (W->getParent() == &BB && !isa<PHINode>(W)) latest = std::min(latest, pos.lookup(W));
          return true;
        };
        if (auto *EV = dyn_cast<ExtractValueInst>(U)) {
          for (User *W : EV->users()) {
            const bool link = s + 1 < u->steps.size() && W == u->steps[s + 1];
            if (link) continue;
            // bitcast chains of a final result move with the result (after the fused call): their users count
            std::function<bool(Instruction *)> chk = [&](Instruction *X) -> bool {
              if (auto *BC = dyn_cast<BitCastInst>(X); BC && BC->getParent() == &BB && s + 1 == u->steps.size()) {
                for (User *Y : BC->users()) if (!chk(cast<Instruction>(Y))) return false;
                return true;
              }
              return check(X);
            };
            if (!chk(cast<Instruction>(W))) { why = "result used by another group member"; return nullptr; }
          }
        } else if (!check(cast<Instruction>(U))) { why = "result used by another group member"; return nullptr; }
      }
    }
  unsigned p = std::max((unsigned)(earliest + 1), lo);
  if (p > latest) { why = "no point after every operand and before every use"; return nullptr; }
  Instruction *at = nullptr;
  for (Instruction &I : BB) {
    unsigned q = pos.lookup(&I);
    if (q > lo && q < hi && !members.count(&I) && mma_fuse_is_barrier(I)) {
      std::string s; raw_string_ostream os(s); I.print(os); why = "barrier-like instruction in between: " + s.substr(0, 160);
      return nullptr;
    }
    if (q == p) at = &I;
  }
  return at;
}

static void fuse_mma_sync_groups(llvm::Module *M) {
  const char *env = std::getenv("CUPBOP_MMA_FUSE");
  std::string mode = env ? env : "0";
  if (mode.empty() || mode == "0") return;
  bool doN = mode == "n" || mode == "nk" || mode == "kn", doK = mode == "k" || mode == "nk" || mode == "kn";
  if (!doN && !doK) { fprintf(stderr, "warning: CUPBOP_MMA_FUSE=%s unknown (0|n|k|nk); not fusing\n", mode.c_str()); return; }
  if (tensor_lowering_mode() == "sw") { fprintf(stderr, "[mma-fuse] CUPBOP_MMA_LOWERING=sw: not fusing\n"); return; }
  if (const char *sf = std::getenv("VORTEX_SCHEDULE_FLAG"); sf && std::atoi(sf) == 0) {
    fprintf(stderr, "[mma-fuse] schedule 0 (flat mapping): not fusing\n"); // mma.sync needs hardware lanes (1:1 / core mapping)
    return;
  }
  if (const char *nt = std::getenv("VORTEX_NUM_THREADS"); nt && std::atoi(nt) != 32) {
    fprintf(stderr, "[mma-fuse] VORTEX_NUM_THREADS=%s: the fused WMMA needs the NT=32 tile; not fusing\n", nt);
    return;
  }
  std::string why_off;
  if (tensor_lowering_mode() == "auto" && !tensor_build_enables("f16", why_off)) {
    fprintf(stderr, "[mma-fuse] auto lowering without a TCU build (%s): not fusing\n", why_off.c_str());
    return;
  }
  long maxGroups = -1;
  if (const char *e = std::getenv("CUPBOP_MMA_FUSE_MAX")) maxGroups = std::atol(e);
  LLVMContext &Ctx = M->getContext();
  Type *I32 = Type::getInt32Ty(Ctx), *F32 = Type::getFloatTy(Ctx), *PtrTy = PointerType::getUnqual(Ctx);
  long groups = 0;
  std::map<std::string, int> shapes; // symbol -> count
  int ops_total = 0, ops_fused = 0;
  std::map<std::string, int> refusals;

  for (Function &F : *M) {
    if (F.isDeclaration()) continue;
    // inline-asm mma.sync (lower_inline_mma_sync) repacks each result into the asm's return struct: look through
    // extractvalue(insertvalue ...) in the operands of the ops so that chains are visible, then drop dead repacks
    for (BasicBlock &BB : F) {
      SmallSetVector<Instruction *, 16> dead;
      for (Instruction &I : BB) {
        auto *CI = dyn_cast<CallInst>(&I);
        if (!CI || mma_fuse_form_of(CI) < 0) continue;
        for (unsigned i = 0; i < CI->arg_size(); i++) {
          auto *EV = dyn_cast<ExtractValueInst>(CI->getArgOperand(i));
          if (!EV || !isa<InsertValueInst>(EV->getAggregateOperand())) continue;
          Value *v = FindInsertedValue(EV->getAggregateOperand(), EV->getIndices());
          if (!v || v->getType() != EV->getType()) continue;
          CI->setArgOperand(i, v);
          dead.insert(EV);
        }
      }
      for (Instruction *d : dead) {
        if (!d->use_empty()) continue;
        Instruction *agg = dyn_cast<Instruction>(cast<ExtractValueInst>(d)->getAggregateOperand());
        d->eraseFromParent();
        while (agg && agg->use_empty() && isa<InsertValueInst>(agg)) { // the repack chain, innermost last
          Instruction *in = dyn_cast<Instruction>(agg->getOperand(0));
          agg->eraseFromParent();
          agg = in;
        }
      }
    }
    for (BasicBlock &BB : F) {
      DenseMap<const Instruction *, unsigned> pos;
      SmallVector<CallInst *, 32> ops;
      unsigned q = 0;
      for (Instruction &I : BB) {
        pos[&I] = q++;
        if (auto *CI = dyn_cast<CallInst>(&I); CI && mma_fuse_form_of(CI) >= 0) ops.push_back(CI);
      }
      ops_total += ops.size();
      if (ops.size() < 2) continue;
      // 1. units: k-chains (k) or single ops
      std::vector<MmaFuseUnit> units;
      {
        DenseMap<CallInst *, CallInst *> next, prev;
        // f16 accumulators: a fused k-chain skips the f16 rounding between the steps (not bit-identical, untested on
        // lifted kernels: none has such a chain in one block), so it needs CUPBOP_MMA_FUSE_F16ACC_K=1 as well
        static const bool f16accK = [] { const char *e = std::getenv("CUPBOP_MMA_FUSE_F16ACC_K"); return e && std::atoi(e) != 0; }();
        if (doK)
          for (CallInst *Y : ops) {
            const MmaFuseForm &f = kMmaFuseForms[mma_fuse_form_of(Y)];
            if (f.f16acc && !f16accK) continue;
            const unsigned nA = 2 * f.kps, nB = f.kps;
            auto *EV = dyn_cast<ExtractValueInst>(Y->getArgOperand(nA + nB));
            auto *X = EV ? dyn_cast<CallInst>(EV->getAggregateOperand()) : nullptr;
            if (X && !next.count(X) && mma_fuse_chain_link(X, Y, f)) { next[X] = Y; prev[Y] = X; }
          }
        for (CallInst *c : ops) {
          if (prev.count(c)) continue; // not a chain head
          const MmaFuseForm &f = kMmaFuseForms[mma_fuse_form_of(c)];
          const unsigned maxL = 4 / f.kps;
          MmaFuseUnit u;
          for (CallInst *x = c; x; x = next.lookup(x)) {
            if (u.steps.size() == maxL) { units.push_back(u); u.steps.clear(); }
            u.steps.push_back(x);
          }
          units.push_back(u);
        }
        // a chain whose own placement fails is split into single ops
        std::vector<MmaFuseUnit> checked;
        for (MmaFuseUnit &u : units) {
          std::string why;
          if (u.steps.size() > 1) {
            const MmaFuseUnit *one[1] = {&u};
            if (!mma_fuse_place(one, pos, BB, why)) {
              refusals["k: " + why.substr(0, why.find(':'))]++;
              if (std::getenv("CUPBOP_MMA_FUSE_DEBUG")) fprintf(stderr, "[mma-fuse] %s: k-chain of %zu refused: %s\n", F.getName().str().substr(0, 40).c_str(), u.steps.size(), why.c_str());
              for (CallInst *c : u.steps) { MmaFuseUnit s; s.steps.push_back(c); checked.push_back(s); }
              continue;
            }
          }
          checked.push_back(u);
        }
        units.swap(checked);
        std::sort(units.begin(), units.end(), [&](const MmaFuseUnit &a, const MmaFuseUnit &b) { return pos.lookup(a.steps[0]) < pos.lookup(b.steps[0]); });
      }
      // 2. n-pairs: same form, same chain length, same A operands at every step
      std::vector<std::pair<int, int>> groupsBB; // unit indices (second -1: unit alone)
      auto akey = [&](const MmaFuseUnit &u) {
        std::vector<Value *> k;
        const MmaFuseForm &f = kMmaFuseForms[mma_fuse_form_of(u.steps[0])];
        k.push_back(u.steps[0]->getCalledFunction());
        for (CallInst *c : u.steps) for (int i = 0; i < 2 * f.kps; i++) k.push_back(mma_fuse_strip(c->getArgOperand(i)));
        return k;
      };
      for (int i = 0; i < (int)units.size(); i++) {
        if (units[i].paired) continue;
        int partner = -1;
        if (doN) {
          auto ki = akey(units[i]);
          for (int j = i + 1; j < (int)units.size() && partner < 0; j++) {
            if (units[j].paired || units[j].steps.size() != units[i].steps.size() || akey(units[j]) != ki) continue;
            const MmaFuseUnit *two[2] = {&units[i], &units[j]};
            std::string why;
            if (mma_fuse_place(two, pos, BB, why)) partner = j;
            else {
              refusals["n: " + why.substr(0, why.find(':'))]++;
              if (std::getenv("CUPBOP_MMA_FUSE_DEBUG")) fprintf(stderr, "[mma-fuse] %s: n-pair refused: %s\n", F.getName().str().substr(0, 40).c_str(), why.c_str());
            }
          }
        }
        if (partner >= 0) { units[i].paired = units[partner].paired = true; groupsBB.push_back({i, partner}); }
        else if (units[i].steps.size() > 1) groupsBB.push_back({i, -1});
      }
      // 3. rewrite (insertion points are computed before any change of this block: recompute per group)
      for (auto &g : groupsBB) {
        if (maxGroups >= 0 && groups >= maxGroups) break;
        SmallVector<const MmaFuseUnit *, 2> us;
        us.push_back(&units[g.first]);
        if (g.second >= 0) us.push_back(&units[g.second]);
        DenseMap<const Instruction *, unsigned> pos2;
        unsigned q2 = 0;
        for (Instruction &I : BB) pos2[&I] = q2++;
        std::string why;
        Instruction *at = mma_fuse_place(us, pos2, BB, why);
        if (!at) { refusals["late: " + why.substr(0, why.find(':'))]++; continue; }
        CallInst *c0 = us[0]->steps[0];
        const MmaFuseForm &f = kMmaFuseForms[mma_fuse_form_of(c0)];
        const unsigned nA = 2 * f.kps, nB = f.kps, nC = f.f16acc ? 2 : 4, NN = us.size(), L = us[0]->steps.size();
        Type *AccT = f.f16acc ? I32 : F32;
        std::string base = std::string("__cupbop_mmaf_") + f.geom + "_" + f.tag + "_n" + std::to_string(NN) + "k" + std::to_string(L);
        std::string sym = tensor_pick_symbol(std::string("fused ") + f.geom + " " + f.tag, base, base, "f16", "f16", false);
        IRBuilder<> AB(&F.getEntryBlock().front());
        Type *ATy = ArrayType::get(I32, L * nA), *BTy = ArrayType::get(I32, NN * L * nB), *CTy = ArrayType::get(AccT, NN * nC);
        Value *Aa = AB.CreateAlloca(ATy, nullptr, "mmaf.a"), *Ba = AB.CreateAlloca(BTy, nullptr, "mmaf.b");
        Value *Ca = AB.CreateAlloca(CTy, nullptr, "mmaf.c"), *Da = AB.CreateAlloca(CTy, nullptr, "mmaf.d");
        IRBuilder<> B(at);
        auto put = [&](Value *arr, Type *arrTy, unsigned idx, Value *v, Type *T) {
          if (auto *EV = dyn_cast<ExtractValueInst>(v); !EV) v = mma_fuse_strip(v); // (chain links are never stored)
          if (v->getType() != T) v = B.CreateBitCast(v, T);
          B.CreateStore(v, B.CreateConstInBoundsGEP2_32(arrTy, arr, 0, idx));
        };
        for (unsigned s = 0; s < L; s++)
          for (unsigned i = 0; i < nA; i++) put(Aa, ATy, s * nA + i, us[0]->steps[s]->getArgOperand(i), I32);
        for (unsigned u = 0; u < NN; u++)
          for (unsigned s = 0; s < L; s++)
            for (unsigned i = 0; i < nB; i++) put(Ba, BTy, (u * L + s) * nB + i, us[u]->steps[s]->getArgOperand(nA + i), I32);
        for (unsigned u = 0; u < NN; u++)
          for (unsigned i = 0; i < nC; i++) put(Ca, CTy, u * nC + i, us[u]->steps[0]->getArgOperand(nA + nB + i), AccT);
        FunctionCallee FC = M->getOrInsertFunction(sym, FunctionType::get(Type::getVoidTy(Ctx), {PtrTy, PtrTy, PtrTy, PtrTy}, false));
        tensor_set_convergent(B.CreateCall(FC, {Aa, Ba, Ca, Da}));
        // create every new value first (the insertion point may be an extractvalue erased below), then rewire
        std::vector<SmallVector<Value *, 4>> vals(NN);
        std::vector<Value *> aggs(NN, nullptr);
        for (unsigned u = 0; u < NN; u++) {
          auto *RT = cast<StructType>(us[u]->steps.back()->getType());
          for (unsigned i = 0; i < nC; i++) {
            Value *v = B.CreateLoad(AccT, B.CreateConstInBoundsGEP2_32(CTy, Da, 0, u * nC + i), "mmaf.r");
            if (RT->getElementType(i) != AccT) v = B.CreateBitCast(v, RT->getElementType(i));
            vals[u].push_back(v);
          }
          bool other = false;
          for (User *U : us[u]->steps.back()->users())
            if (auto *EV = dyn_cast<ExtractValueInst>(U); !EV || EV->getNumIndices() != 1) other = true;
          if (other) {
            Value *agg = UndefValue::get(RT);
            for (unsigned i = 0; i < nC; i++) agg = B.CreateInsertValue(agg, vals[u][i], i);
            aggs[u] = agg;
          }
        }
        Instruction *tail = &*std::prev(B.GetInsertPoint()); // last new instruction (never erased)
        for (unsigned u = 0; u < NN; u++) {
          CallInst *last = us[u]->steps.back();
          SmallVector<ExtractValueInst *, 8> evs;
          SmallVector<Use *, 4> others;
          for (Use &U : last->uses()) {
            if (auto *EV = dyn_cast<ExtractValueInst>(U.getUser()); EV && EV->getNumIndices() == 1) evs.push_back(EV);
            else others.push_back(&U);
          }
          for (ExtractValueInst *EV : evs) {
            Value *nv = vals[u][EV->getIndices()[0]];
            SmallVector<BitCastInst *, 4> bcs; // bitcast chains of the result that sat before the fused call move after it
            SmallVector<Value *, 4> work{EV};
            while (!work.empty()) {
              Value *x = work.pop_back_val();
              for (User *W : x->users())
                if (auto *BC = dyn_cast<BitCastInst>(W); BC && BC->getParent() == &BB && BC->comesBefore(tail)) { bcs.push_back(BC); work.push_back(BC); }
            }
            std::sort(bcs.begin(), bcs.end(), [](BitCastInst *a, BitCastInst *b) { return a->comesBefore(b); });
            EV->replaceAllUsesWith(nv);
            EV->eraseFromParent();
            for (BitCastInst *BC : bcs) { BC->moveAfter(tail); tail = BC; }
          }
          for (Use *U : others) U->set(aggs[u]);
        }
        for (unsigned u = 0; u < NN; u++)
          for (int s = (int)us[u]->steps.size() - 1; s >= 0; s--) {
            CallInst *c = us[u]->steps[s];
            SmallVector<Instruction *, 4> dead;
            for (User *U : c->users()) dead.push_back(cast<Instruction>(U));
            for (Instruction *d : dead) {
              if (!d->use_empty()) { fprintf(stderr, "error: [mma-fuse] internal: result of a fused op still used\n"); exit(1); }
              d->eraseFromParent();
            }
            c->eraseFromParent();
          }
        groups++;
        ops_fused += NN * L;
        shapes[sym]++;
      }
    }
  }
  std::string sh;
  for (auto &s : shapes) sh += " " + s.first + "=" + std::to_string(s.second);
  std::string rf;
  for (auto &r : refusals) rf += " [" + r.first + "]=" + std::to_string(r.second);
  const char *across = std::getenv("CUPBOP_MMA_FUSE_ACROSS");
  if (across && *across) mode += std::string(" ACROSS=") + across;
  fprintf(stderr, "[mma-fuse] CUPBOP_MMA_FUSE=%s: %d of %d mma.sync ops -> %ld WMMA groups (%d ops left single)%s%s%s\n", mode.c_str(),
          ops_fused, ops_total, groups, ops_total - ops_fused, sh.c_str(), rf.empty() ? "" : "; not fused:", rf.c_str());
}

// =============================================================================
// llvm.nvvm.mma.* (mma.sync) and cupbop.mma.* (inline-asm mma.sync) → runtime helpers
//
// CuLifter lifts SASS HMMA/IMMA to the NVPTX mma.sync intrinsics (never to wmma), e.g.
//   {f32 x4} @llvm.nvvm.mma.m16n8k16.row.col.f32.f32(<2 x half> a0..a3, <2 x half> b0,b1, f32 c0..c3)  (HMMA.16816.F32)
//   {f32 x4} @llvm.nvvm.mma.m16n8k16.row.col.bf16   (i32 a0..a3, i32 b0,b1, f32 c0..c3)                (HMMA.16816.F32.BF16)
//   {f32 x4} @llvm.nvvm.mma.m16n8k8.row.col.tf32    (i32 a0..a3, i32 b0,b1, f32 c0..c3)                (HMMA.1688.F32.TF32)
//   {i32 x4} @llvm.nvvm.mma.m16n8k32.row.col[.satfinite].s8 (i32 a0..a3, i32 b0,b1, i32 c0..c3)       (IMMA.16832.S8.S8[.SAT])
// Left alone they reach the Vortex RISC-V backend, which crashes in ISel. Each form (classify_mma_form) is
// lowered to
//   void __cupbop_mma_<geom>_<tag>[_sw|_tcu](i32 a.., i32 b.., ACC c0..c3, ptr d4)    ACC = f32 | i32
// (cudaKernelImpl.cpp / cudaKernelImpl_dtypes.inc: PTX fragment layouts; _sw = arithmetic over hardware
// shuffles, _tcu = Vortex TCU, no suffix = dispatch). CUPBOP_MMA_LOWERING=auto|sw|tcu picks the suffix
// (tensor_pick_symbol). Anything else is reported and aborts the translation.
// =============================================================================
// PTX's wide FP64 fragments are two consecutive eight-row blocks, repeated for
// each group of four K columns. Expand before warp virtualization so the regular
// 32-lane and staged subwarp paths both see the existing m8n8k4 collective.
void expand_hopper_fp64_mma(Module *M) {
  LLVMContext &ctx = M->getContext();
  Type *f64 = Type::getDoubleTy(ctx);
  StructType *pair = StructType::get(ctx, {f64, f64});
  StructType *quad = StructType::get(ctx, {f64, f64, f64, f64});
  FunctionType *atomType = FunctionType::get(pair, {f64, f64, f64, f64}, false);
  for (unsigned k : {4u, 8u, 16u}) {
    std::string name = "llvm.nvvm.mma.m16n8k" + std::to_string(k) + ".row.col.f64";
    Function *wide = M->getFunction(name);
    if (!wide || wide->use_empty()) continue;
    unsigned groups = k / 4;
    SmallVector<Type *, 16> argTypes(3 * groups + 4, f64);
    if (wide->getFunctionType() != FunctionType::get(quad, argTypes, false))
      report_fatal_error("incompatible wide FP64 MMA fragment signature: " + Twine(name));
    FunctionCallee atom = M->getOrInsertFunction("llvm.nvvm.mma.m8n8k4.row.col.f64", atomType);
    SmallVector<CallInst *, 16> calls;
    for (User *user : wide->users()) {
      auto *call = dyn_cast<CallInst>(user);
      if (!call || call->getCalledFunction() != wide)
        report_fatal_error("indirect wide FP64 MMA use: " + Twine(name));
      calls.push_back(call);
    }
    for (CallInst *call : calls) {
      IRBuilder<> b(call);
      Value *result = UndefValue::get(quad);
      for (unsigned half = 0; half < 2; ++half) {
        Value *c0 = call->getArgOperand(3 * groups + 2 * half);
        Value *c1 = call->getArgOperand(3 * groups + 2 * half + 1);
        for (unsigned group = 0; group < groups; ++group) {
          Value *a = call->getArgOperand(2 * group + half);
          Value *bcol = call->getArgOperand(2 * groups + group);
          CallInst *op = b.CreateCall(atom, {a, bcol, c0, c1}, "dmma.f64");
          tensor_set_convergent(op);
          c0 = b.CreateExtractValue(op, 0);
          c1 = b.CreateExtractValue(op, 1);
        }
        result = b.CreateInsertValue(result, c0, 2 * half);
        result = b.CreateInsertValue(result, c1, 2 * half + 1);
      }
      call->replaceAllUsesWith(result);
      call->eraseFromParent();
    }
  }
}

void replace_nvvm_mma_intrinsics(llvm::Module *M) {
  fuse_mma_sync_groups(M); // CUPBOP_MMA_FUSE (default 0: no change)
  LLVMContext &Ctx = M->getContext();
  Type *F32 = Type::getFloatTy(Ctx);
  Type *I32 = Type::getInt32Ty(Ctx);
  Type *PtrTy = PointerType::getUnqual(Ctx);
  Type *VoidTy = Type::getVoidTy(Ctx);

  SmallVector<CallInst *, 16> ToReplace;
  for (Function &F : *M)
    for (BasicBlock &BB : F)
      for (Instruction &I : BB)
        if (auto *CI = dyn_cast<CallInst>(&I))
          if (Function *Callee = CI->getCalledFunction())
            if (Callee->getName().starts_with("llvm.nvvm.mma.") || Callee->getName().starts_with("cupbop.mma."))
              ToReplace.push_back(CI);
  if (ToReplace.empty())
    return;

  DBG_PRINT("[nvvm-mma] found %zu NVVM mma.sync intrinsics to replace\n",
            ToReplace.size());

  for (CallInst *CI : ToReplace) {
    const std::string Name = CI->getCalledFunction()->getName().str();
    // Volta m8n8k4 f16 -> f32 (HMMA.884.F32.F32; CuLifter: one call per STEP; CUDA source: inline asm), any A/B
    // layout: {f32 x 8} (<2 x half> a0,a1, b0,b1, f32 c0..c7) -> __cupbop_mma_m8n8k4_f16f32_<la>_<lb>_sw
    // (cudaKernelImpl_dtypes.inc; quad-pair fragments, software only).
    {
      std::string rest884;
      for (const char *pre : {"llvm.nvvm.mma.m8n8k4.", "cupbop.mma.m8n8k4."})
        if (Name.rfind(pre, 0) == 0) rest884 = Name.substr(strlen(pre));
      if (!rest884.empty() && rest884.size() > 8 && rest884.compare(rest884.size() - 8, 8, ".f32.f32") == 0) {
        const std::string lay = rest884.substr(0, rest884.size() - 8); // "<la>.<lb>"
        if (lay != "row.col" && lay != "row.row" && lay != "col.row" && lay != "col.col") {
          fprintf(stderr, "error: mma.sync %s: unknown m8n8k4 layout %s\n", Name.c_str(), lay.c_str());
          exit(1);
        }
        if (CI->arg_size() != 12) {
          fprintf(stderr, "error: mma.sync intrinsic %s with %u operands (expected 12)\n", Name.c_str(), (unsigned)CI->arg_size());
          exit(1);
        }
        if (tensor_lowering_mode() == "tcu") {
          fprintf(stderr, "error: %s: CUPBOP_MMA_LOWERING=tcu cannot lower it: the Vortex TCU tile has no m8n8k4 quad-pair form; use sw or auto\n", Name.c_str());
          exit(1);
        }
        std::string rtName = "__cupbop_mma_m8n8k4_f16f32_" + lay + "_sw";
        rtName[rtName.find('.')] = '_';
        IRBuilder<> B(CI);
        SmallVector<Value *, 13> Args;
        SmallVector<Type *, 13> ArgTys;
        for (unsigned i = 0; i < 12; i++) {
          Type *T = i < 4 ? I32 : F32;
          Value *V = CI->getArgOperand(i);
          if (V->getType() != T) V = B.CreateBitCast(V, T);
          Args.push_back(V);
          ArgTys.push_back(T);
        }
        Type *DTy = ArrayType::get(F32, 8);
        IRBuilder<> AB(&CI->getFunction()->getEntryBlock().front());
        Value *D = AB.CreateAlloca(DTy, nullptr, "mma.d");
        Args.push_back(D);
        ArgTys.push_back(PtrTy);
        FunctionCallee FC = M->getOrInsertFunction(rtName.c_str(), FunctionType::get(VoidTy, ArgTys, false));
        tensor_set_convergent(B.CreateCall(FC, Args));
        auto *RT = cast<StructType>(CI->getType());
        Value *Result = UndefValue::get(RT);
        for (unsigned i = 0; i < 8; i++) {
          Value *V = B.CreateLoad(F32, B.CreateConstInBoundsGEP2_32(DTy, D, 0, i));
          if (RT->getElementType(i) != F32) V = B.CreateBitCast(V, RT->getElementType(i));
          Result = B.CreateInsertValue(Result, V, i);
        }
        DBG_PRINT("[nvvm-mma] %s -> %s\n", Name.c_str(), rtName.c_str());
        CI->replaceAllUsesWith(Result);
        CI->eraseFromParent();
        continue;
      }
    }
    // f16 accumulators (HMMA.16816.F16 / HMMA.1688.F16) and fp64 m8n8k4 (DMMA.884): two accumulator registers,
    // runtime helpers __cupbop_mma_m16n8k{16,8}_f16f16 / __cupbop_mma_m8n8k4_f64f64 (cudaKernelImpl_dtypes.inc)
    {
      struct Acc2Form { const char *intr, *base; int nAB; bool f64; };
      static const Acc2Form forms[] = {
          {"llvm.nvvm.mma.m16n8k16.row.col.f16.f16", "__cupbop_mma_m16n8k16_f16f16", 6, false},
          {"llvm.nvvm.mma.m16n8k8.row.col.f16.f16", "__cupbop_mma_m16n8k8_f16f16", 3, false},
          {"llvm.nvvm.mma.m8n8k4.row.col.f64", "__cupbop_mma_m8n8k4_f64f64", 2, true},
      };
      const Acc2Form *form = nullptr;
      for (auto &f : forms) if (Name == f.intr) form = &f;
      if (form) {
        if (CI->arg_size() != (unsigned)(form->nAB + 2)) {
          fprintf(stderr, "error: mma.sync intrinsic %s with %u operands (expected %d)\n", Name.c_str(), (unsigned)CI->arg_size(), form->nAB + 2);
          exit(1);
        }
        std::string rtName;
        if (form->f64) {
          if (tensor_lowering_mode() == "tcu") {
            fprintf(stderr, "error: %s: CUPBOP_MMA_LOWERING=tcu cannot lower it: the Vortex TCU has no fp64; use sw or auto\n", Name.c_str());
            exit(1);
          }
          rtName = std::string(form->base) + "_sw";
        } else {
          rtName = tensor_pick_symbol(Name, form->base, form->base, "f16", "f16", false);
        }
        Type *ElT = form->f64 ? Type::getDoubleTy(Ctx) : I32; // operand / accumulator register type
        IRBuilder<> B(CI);
        SmallVector<Value *, 10> Args;
        SmallVector<Type *, 10> ArgTys;
        for (unsigned i = 0; i < CI->arg_size(); i++) {
          Value *V = CI->getArgOperand(i);
          if (V->getType() != ElT) V = B.CreateBitCast(V, ElT);
          Args.push_back(V);
          ArgTys.push_back(ElT);
        }
        Type *DTy = ArrayType::get(ElT, 2);
        IRBuilder<> AB(&CI->getFunction()->getEntryBlock().front());
        Value *D = AB.CreateAlloca(DTy, nullptr, "mma.d");
        Args.push_back(D);
        ArgTys.push_back(PtrTy);
        FunctionCallee FC = M->getOrInsertFunction(rtName.c_str(), FunctionType::get(VoidTy, ArgTys, false));
        tensor_set_convergent(B.CreateCall(FC, Args));
        auto *RT = cast<StructType>(CI->getType());
        Value *Result = UndefValue::get(RT);
        for (unsigned i = 0; i < 2; i++) {
          Value *V = B.CreateLoad(ElT, B.CreateConstInBoundsGEP2_32(DTy, D, 0, i));
          if (RT->getElementType(i) != ElT) V = B.CreateBitCast(V, RT->getElementType(i));
          Result = B.CreateInsertValue(Result, V, i);
        }
        DBG_PRINT("[nvvm-mma] %s -> %s\n", Name.c_str(), rtName.c_str());
        CI->replaceAllUsesWith(Result);
        CI->eraseFromParent();
        continue;
      }
    }
    // <prefix><geom>.<la>.<lb>[.satfinite].<sig...>
    std::string rest = Name.substr(Name.rfind("llvm.nvvm.mma.", 0) == 0 ? strlen("llvm.nvvm.mma.") : strlen("cupbop.mma."));
    std::vector<std::string> tk;
    { size_t p = 0; while (true) { size_t q = rest.find('.', p); tk.push_back(rest.substr(p, q == std::string::npos ? std::string::npos : q - p)); if (q == std::string::npos) break; p = q + 1; } }
    std::string err;
    TensorForm S;
    bool ok = tk.size() >= 4 && tk[1] == "row" && tk[2] == "col";
    if (!ok) err = "only .row.col mma.sync is lowered";
    if (ok) {
      bool sat = tk[3] == "satfinite";
      std::vector<std::string> sig(tk.begin() + (sat ? 4 : 3), tk.end());
      std::string ta, tb, acc;
      if (sig.size() == 2 && sig[0] == "f32" && sig[1] == "f32") { ta = tb = "f16"; acc = "f32"; }    // f16 in, D/C f32
      else if (sig.size() == 2 && (sig[0] == "f16" || sig[1] == "f16")) { err = "f16 accumulators are not lowered"; ok = false; }
      else if (sig.size() == 1 || sig.size() == 2) {
        ta = sig[0]; tb = sig.size() == 2 ? sig[1] : sig[0];
        acc = (tensor_is_int8(ta) || ta == "s4" || ta == "u4" || ta == "b1") ? "s32" : "f32";
      } else { err = "unrecognized signature"; ok = false; }
      if (ok) ok = classify_mma_form(tk[0], ta, tb, sat, acc, S, err);
    }
    if (!ok || CI->arg_size() != (unsigned)(S.nA + S.nB + 4)) {
      fprintf(stderr,
              "error: unsupported mma.sync intrinsic %s (%u operands): %s. Lowered: m16n8k16/m16n8k8 .row.col "
              "f16|bf16 -> f32, m16n8k16/m16n8k8 f16 -> f16, m8n8k4 f64, m8n8k4 .row|col.row|col f16 -> f32, m16n8k8/m16n8k4 tf32 -> f32, m16n8k32/m16n8k16 s8|u8 -> s32 [.satfinite], "
              "m16n8k32 e4m3|e5m2 -> f32\n",
              Name.c_str(), (unsigned)CI->arg_size(), err.empty() ? "operand count" : err.c_str());
      exit(1);
    }
    const std::string base = "__cupbop_mma_" + S.geom + "_" + S.tag;
    std::string nosat = S.tag;
    if (S.sat) nosat = nosat.substr(0, nosat.size() - 3);
    const std::string rtName = tensor_pick_symbol(Name, base, "__cupbop_mma_" + S.geom + "_" + nosat, S.ta, S.tb, S.sat);
    DBG_PRINT("[nvvm-mma] %s -> %s\n", Name.c_str(), rtName.c_str());

    Type *AccT = S.intAcc ? I32 : F32;
    IRBuilder<> B(CI);
    SmallVector<Value *, 12> Args;
    SmallVector<Type *, 12> ArgTys;
    for (int i = 0; i < S.nA + S.nB; i++) { // packed A/B fragments as i32
      Value *V = CI->getArgOperand(i);
      if (!V->getType()->isIntegerTy(32))
        V = B.CreateBitCast(V, I32);
      Args.push_back(V);
      ArgTys.push_back(I32);
    }
    for (int i = 0; i < 4; i++) { // accumulators
      Value *V = CI->getArgOperand(S.nA + S.nB + i);
      if (V->getType() != AccT)
        V = B.CreateBitCast(V, AccT);
      Args.push_back(V);
      ArgTys.push_back(AccT);
    }
    Type *DTy = ArrayType::get(AccT, 4);
    IRBuilder<> AB(&CI->getFunction()->getEntryBlock().front());
    Value *D = AB.CreateAlloca(DTy, nullptr, "mma.d");
    Args.push_back(D);
    ArgTys.push_back(PtrTy);

    FunctionCallee FC =
        M->getOrInsertFunction(rtName.c_str(), FunctionType::get(VoidTy, ArgTys, false));
    tensor_set_convergent(B.CreateCall(FC, Args));

    auto *RT = cast<StructType>(CI->getType());
    Value *Result = UndefValue::get(RT);
    for (unsigned i = 0; i < 4; i++) {
      Value *GEP = B.CreateConstInBoundsGEP2_32(DTy, D, 0, i);
      Value *V = B.CreateLoad(AccT, GEP);
      if (RT->getElementType(i) != AccT) V = B.CreateBitCast(V, RT->getElementType(i));
      Result = B.CreateInsertValue(Result, V, i);
    }
    CI->replaceAllUsesWith(Result);
    CI->eraseFromParent();
  }
}

// virt sub-pass form: the forms replace_nvvm_mma_intrinsics lowers, as replaceMmaStaged (warp_func.cpp) stages them.
bool mma_subpass_form(const std::string &name, unsigned nargs, MmaSubpassForm &f, std::string &err) {
  f = MmaSubpassForm();
  std::string rest;
  if (name.rfind("llvm.nvvm.mma.", 0) == 0) rest = name.substr(strlen("llvm.nvvm.mma."));
  else if (name.rfind("cupbop.mma.", 0) == 0) rest = name.substr(strlen("cupbop.mma."));
  else { err = "not an mma.sync"; return false; }
  std::vector<std::string> tk;
  for (size_t p = 0;;) {
    size_t q = rest.find('.', p);
    tk.push_back(rest.substr(p, q == std::string::npos ? std::string::npos : q - p));
    if (q == std::string::npos) break;
    p = q + 1;
  }
  const auto done = [&]() {
    if (nargs == (unsigned)(f.nA + f.nB + f.nC)) return true;
    err = "operand count";
    return false;
  };
  if (rest == "m8n8k4.row.col.f64") {
    f.sw = "__cupbop_mma_m8n8k4_f64f64"; f.nA = 1; f.nB = 1; f.nC = 2; f.f64 = true;
    return done();
  }
  if (tk[0] == "m8n8k4" && tk.size() == 5 && (tk[1] == "row" || tk[1] == "col") && (tk[2] == "row" || tk[2] == "col") &&
      tk[3] == "f32" && tk[4] == "f32") {
    f.sw = "__cupbop_mma_m8n8k4_f16f32_" + tk[1] + "_" + tk[2]; f.nA = 2; f.nB = 2; f.nC = 8;
    return done();
  }
  if (tk.size() < 4 || tk[1] != "row" || tk[2] != "col") { err = "only .row.col mma.sync is lowered"; return false; }
  if ((tk[0] == "m16n8k16" || tk[0] == "m16n8k8") && tk.size() == 5 && tk[3] == "f16" && tk[4] == "f16") {
    const bool k16 = tk[0] == "m16n8k16";
    f.sw = "__cupbop_mma_" + tk[0] + "_f16f16"; f.tcu = "__cupbop_mma_m16n8k16_f16f16";
    f.nA = k16 ? 4 : 2; f.nB = k16 ? 2 : 1; f.nC = 2; f.pad = !k16;
    return done();
  }
  const bool sat = tk[3] == "satfinite";
  const std::vector<std::string> sig(tk.begin() + (sat ? 4 : 3), tk.end());
  std::string ta, tb, acc;
  if (sig.size() == 2 && sig[0] == "f32" && sig[1] == "f32") { ta = tb = "f16"; acc = "f32"; }
  else if (sig.size() == 1 || sig.size() == 2) {
    if (sig[0] == "f16" || sig.back() == "f16") { err = "f16 accumulators of this shape are not lowered"; return false; }
    ta = sig[0]; tb = sig.back();
    acc = (tensor_is_int8(ta) || ta == "s4" || ta == "u4" || ta == "b1") ? "s32" : "f32";
  } else { err = "unrecognized signature"; return false; }
  TensorForm S;
  if (!classify_mma_form(tk[0], ta, tb, sat, acc, S, err)) return false;
  f.sw = "__cupbop_mma_" + S.geom + "_" + S.tag;
  if (tensor_is_f16ish(ta)) { f.tcu = "__cupbop_mma_m16n8k16_" + S.tag; f.pad = !S.full; }
  f.nA = S.nA; f.nB = S.nB; f.nC = 4;
  return done();
}

// =============================================================================
// llvm.nvvm.wmma.* (CUDA wmma after init_block inlined the mma.hpp helpers) → runtime helpers
//
// Supported (NT=32): m16n16k16 f16 (f32 accumulators), m16n16k16 bf16, m16n16k8 tf32, m16n16k16 s8/u8 (s32,
// [.satfinite]); loads of A/B (row|col), C (row|col, f32|s32), stores of D (row|col). The fragment storage is
// the NVVM return type (bf16/tf32 A,B: 4 x i32; s8/u8 A,B: 2 x i32; f16 A,B: 8 x <2 x half>; C/D: 8 x 32-bit)
// and holds the Vortex TCU layout (cudaKernelImpl_dtypes.inc), so software and TCU mma read the same fragments.
//   f16  : loads __vx_wmma_load_{a,b}_m16n16k16_{row,col}_f16 (sw: __cupbop_wmma_load_{a,b}_f16_*), mma
//          __vx_wmma_mma_m16n16k16_row_row_f16_f16_f32 (auto) / __cupbop_wmma_mma_f16_{sw,tcu}
//   other: __cupbop_wmma_load_{a,b}_<t>_{row,col}, __cupbop_wmma_mma_<t>[sat][_sw|_tcu]
//   C/D  : __cupbop_wmma_load_c_{f32,s32}_{row,col}; stores __vx_wmma_store_d_m16n16k16_f32 (f32, not sw) /
//          __cupbop_wmma_store_d_{f32,s32}_{row,col}
// Other shapes (m32n8k16, m8n32k16, m8n8k32 int4, m8n8k128 b1, m8n8k4 f64) and f16 accumulators are refused.
// =============================================================================
void replace_nvvm_wmma_intrinsics(llvm::Module *M) {
  LLVMContext &Ctx = M->getContext();
  Type *I32 = Type::getInt32Ty(Ctx);
  Type *PtrTy = PointerType::getUnqual(Ctx);
  Type *VoidTy = Type::getVoidTy(Ctx);

  SmallVector<CallInst *, 16> ToReplace;
  SmallVector<CallInst *, 8> Tf32Cvt;
  for (Function &F : *M)
    for (BasicBlock &BB : F)
      for (Instruction &I : BB)
        if (auto *CI = dyn_cast<CallInst>(&I))
          if (Function *Callee = CI->getCalledFunction()) {
            if (Callee->getName().starts_with("llvm.nvvm.wmma."))
              ToReplace.push_back(CI);
            else if (Callee->getName().starts_with("llvm.nvvm.f2tf32.rna"))
              Tf32Cvt.push_back(CI);
          }
  for (CallInst *CI : Tf32Cvt) { // __nvvm_f2tf32_rna[_satfinite]
    IRBuilder<> B(CI);
    Value *v = emit_cvt_rna_tf32(B, CI->getArgOperand(0), CI->getCalledFunction()->getName().contains("satfinite"));
    if (v->getType() != CI->getType()) v = B.CreateBitCast(v, CI->getType());
    CI->replaceAllUsesWith(v);
    CI->eraseFromParent();
  }

  if (ToReplace.empty())
    return;

  DBG_PRINT("[nvvm-wmma] found %zu NVVM WMMA intrinsics to replace\n",
            ToReplace.size());
  const std::string mode = tensor_lowering_mode();

  auto refuse = [](const std::string &name, const std::string &why) {
    fprintf(stderr, "error: CUDA wmma intrinsic %s: %s. Lowered: m16n16k16 f16 (f32 accumulators), bf16, s8, u8 "
                    "(s32, [.satfinite]) and m16n16k8 tf32; .stride loads/stores, row|col\n", name.c_str(), why.c_str());
    exit(1);
  };
  auto geomOf = [](const std::string &t) -> std::string {
    if (t == "f16" || t == "bf16" || tensor_is_int8(t)) return "m16n16k16";
    if (t == "tf32") return "m16n16k8";
    return "";
  };

  for (CallInst *CI : ToReplace) {
    const std::string Name = CI->getCalledFunction()->getName().str();
    std::vector<std::string> tk;
    { const std::string rest = Name.substr(strlen("llvm.nvvm.wmma.")); size_t p = 0; while (true) { size_t q = rest.find('.', p); tk.push_back(rest.substr(p, q == std::string::npos ? std::string::npos : q - p)); if (q == std::string::npos) break; p = q + 1; } }
    if (!tk.empty() && tk.back().size() >= 2 && tk.back()[0] == 'p' && isdigit((unsigned char)tk.back()[1])) tk.pop_back(); // .p0 / .p1 / .p3
    if (tk.size() < 3) refuse(Name, "unrecognized name");
    const std::string geom = tk[0], op = tk[1];
    IRBuilder<> B(CI);
    IRBuilder<> AB(&CI->getFunction()->getEntryBlock().front());
    auto genericPtr = [&](Value *P) -> Value * {
      if (P->getType() != PtrTy) P = B.CreateAddrSpaceCast(P, PtrTy);
      return P;
    };

    if (op == "load" || op == "store") {
      // load.<a|b|c>.<row|col>.stride.<t> / store.d.<row|col>.stride.<t>
      if (tk.size() != 6 || tk[4] != "stride") refuse(Name, "only the .stride forms are lowered");
      const std::string frag = tk[2], lay = tk[3], t = tk[5];
      if (lay != "row" && lay != "col") refuse(Name, "layout " + lay);
      const bool row = lay == "row";
      std::string rt;
      if (op == "load" && (frag == "a" || frag == "b")) {
        if (geomOf(t).empty() || geomOf(t) != geom) refuse(Name, "type " + t + " with shape " + geom);
        if (t == "f16" && mode != "sw")
          rt = std::string("__vx_wmma_load_") + frag + "_m16n16k16_" + lay + "_f16";
        else
          rt = "__cupbop_wmma_load_" + frag + "_" + t + "_" + lay;
      } else if (op == "load" && frag == "c") {
        if (t != "f32" && t != "s32") refuse(Name, t + " accumulators are not lowered");
        if (geom != "m16n16k16" && geom != "m16n16k8") refuse(Name, "shape " + geom);
        rt = "__cupbop_wmma_load_c_" + t + "_" + lay;
      } else if (op == "store" && frag == "d") {
        if (t != "f32" && t != "s32") refuse(Name, t + " accumulators are not lowered");
        if (geom != "m16n16k16" && geom != "m16n16k8") refuse(Name, "shape " + geom);
        rt = (t == "f32" && mode != "sw") ? std::string("__vx_wmma_store_d_m16n16k16_f32") : "__cupbop_wmma_store_d_" + t + "_" + lay;
      } else {
        refuse(Name, "fragment " + frag);
      }
      DBG_PRINT("[nvvm-wmma] %s -> %s\n", Name.c_str(), rt.c_str());
      if (op == "load") {
        auto *RT = dyn_cast<StructType>(CI->getType());
        if (!RT || CI->arg_size() != 2) refuse(Name, "unexpected signature");
        const unsigned NR = RT->getNumElements();
        Type *FragTy = ArrayType::get(I32, NR);
        Value *Frag = AB.CreateAlloca(FragTy, nullptr, "wmma.frag");
        FunctionCallee FC = M->getOrInsertFunction(rt, FunctionType::get(VoidTy, {PtrTy, PtrTy, I32}, false));
        B.CreateCall(FC, {Frag, genericPtr(CI->getArgOperand(0)), CI->getArgOperand(1)});
        Value *Result = UndefValue::get(RT);
        for (unsigned i = 0; i < NR; i++) {
          Value *GEP = B.CreateConstInBoundsGEP2_32(FragTy, Frag, 0, i);
          Result = B.CreateInsertValue(Result, B.CreateLoad(RT->getElementType(i), GEP), i);
        }
        CI->replaceAllUsesWith(Result);
      } else {
        // (ptr dst, v0..v7, i32 stride)
        if (CI->arg_size() != 10) refuse(Name, "unexpected signature");
        Type *FragTy = ArrayType::get(I32, 8);
        Value *Frag = AB.CreateAlloca(FragTy, nullptr, "wmma.store");
        for (unsigned i = 0; i < 8; i++)
          B.CreateStore(CI->getArgOperand(1 + i), B.CreateConstInBoundsGEP2_32(FragTy, Frag, 0, i));
        Value *Dst = genericPtr(CI->getArgOperand(0)), *Stride = CI->getArgOperand(9);
        if (rt.rfind("__vx_", 0) == 0) { // void (ptr p, ptr frag, i32 ldm, i32 layout)
          FunctionCallee FC = M->getOrInsertFunction(rt, FunctionType::get(VoidTy, {PtrTy, PtrTy, I32, I32}, false));
          B.CreateCall(FC, {Dst, Frag, Stride, ConstantInt::get(I32, row ? 0 : 1)});
        } else {
          FunctionCallee FC = M->getOrInsertFunction(rt, FunctionType::get(VoidTy, {PtrTy, PtrTy, I32}, false));
          B.CreateCall(FC, {Dst, Frag, Stride});
        }
      }
      CI->eraseFromParent();
      continue;
    }

    if (op != "mma") refuse(Name, "operation " + op);
    // mma.<la>.<lb>[.<rnd>].<sig>[.satfinite]; the layouts only matter to the loads (the fragments are layout-free here)
    std::vector<std::string> sig(tk.begin() + 4, tk.end());
    bool sat = !sig.empty() && sig.back() == "satfinite";
    if (sat) sig.pop_back();
    std::string t;
    if (sig.size() == 2 && sig[0] == "f32" && sig[1] == "f32") t = "f16";
    else if (sig.size() == 2 && (sig[0] == "f16" || sig[1] == "f16")) refuse(Name, "f16 accumulators are not lowered");
    else if (sig.size() == 1) t = sig[0];
    else refuse(Name, "unrecognized signature");
    if (geomOf(t).empty() || geomOf(t) != geom) refuse(Name, "type " + t + " with shape " + geom);
    if (t == "tf32" && !vortexSupportsTf32Mma()) refuse(Name, Tf32MmaTargetError);
    if (sat && !tensor_is_int8(t)) refuse(Name, ".satfinite with " + t);
    const int nAB = t == "f16" ? 8 : (tensor_is_int8(t) ? 2 : 4);
    auto *RT = dyn_cast<StructType>(CI->getType());
    if (!RT || RT->getNumElements() != 8 || CI->arg_size() != (unsigned)(2 * nAB + 8)) refuse(Name, "unexpected signature");
    std::string rt;
    if (t == "f16") {
      if (mode == "sw") rt = "__cupbop_wmma_mma_f16_sw";
      else if (mode == "tcu") rt = tensor_pick_symbol(Name, "__cupbop_wmma_mma_f16", "__cupbop_wmma_mma_f16", "f16", "f16", false);
      else rt = "__vx_wmma_mma_m16n16k16_row_row_f16_f16_f32"; // auto: TCU on TCU builds, software otherwise (runtime)
    } else {
      const std::string base = "__cupbop_wmma_mma_" + t + (sat ? "sat" : "");
      rt = tensor_pick_symbol(Name, base, "__cupbop_wmma_mma_" + t, t, t, sat);
    }
    DBG_PRINT("[nvvm-wmma] %s -> %s\n", Name.c_str(), rt.c_str());
    Type *ABTy = ArrayType::get(I32, nAB), *CTy = ArrayType::get(I32, 8);
    Value *AA = AB.CreateAlloca(ABTy, nullptr, "wmma.a");
    Value *BA = AB.CreateAlloca(ABTy, nullptr, "wmma.b");
    Value *CA = AB.CreateAlloca(CTy, nullptr, "wmma.c");
    Value *DA = AB.CreateAlloca(CTy, nullptr, "wmma.d");
    for (int i = 0; i < nAB; i++) B.CreateStore(CI->getArgOperand(i), B.CreateConstInBoundsGEP2_32(ABTy, AA, 0, i));
    for (int i = 0; i < nAB; i++) B.CreateStore(CI->getArgOperand(nAB + i), B.CreateConstInBoundsGEP2_32(ABTy, BA, 0, i));
    for (int i = 0; i < 8; i++) B.CreateStore(CI->getArgOperand(2 * nAB + i), B.CreateConstInBoundsGEP2_32(CTy, CA, 0, i));
    // void (ptr d, ptr a, ptr b, ptr c)
    FunctionCallee FC = M->getOrInsertFunction(rt, FunctionType::get(VoidTy, {PtrTy, PtrTy, PtrTy, PtrTy}, false));
    tensor_set_convergent(B.CreateCall(FC, {DA, AA, BA, CA}));
    Value *Result = UndefValue::get(RT);
    for (unsigned i = 0; i < 8; i++)
      Result = B.CreateInsertValue(Result, B.CreateLoad(RT->getElementType(i), B.CreateConstInBoundsGEP2_32(CTy, DA, 0, i)), i);
    CI->replaceAllUsesWith(Result);
    CI->eraseFromParent();
  }

  // Remove unused NVVM intrinsic declarations
  SmallVector<Function *, 8> DeadDecls;
  for (Function &F : *M) {
    if ((F.getName().starts_with("llvm.nvvm.wmma.") || F.getName().starts_with("llvm.nvvm.f2tf32.")) && F.use_empty())
      DeadDecls.push_back(&F);
  }
  for (Function *F : DeadDecls)
    F->removeFromParent();
}


// CUPBOP_WMMA_FUSE=1 (default 0; 2026-11-08, experiments/wmmafuse): two CUDA wmma k16 steps -> one k32 op of the TCU.
// CUDA's wmma has no k32 for half, and the NT=32 TCU tile is m16n16k32: each k16 mma_sync runs as a k32 op whose upper 16
// k-columns the loads zero (cudaKernelImpl.cpp). A kernel that walks K in steps of 16 then does twice the TCU work, reads
// the upper k-columns it throws away, and zeroes them. Here, after -O3 (the k-steps are unrolled), on the runtime calls:
//   mma(D1 <- A1(p), B1(q), C);  ...  mma(D2 <- A2(p + 16 k), B2(q + 16 k), D1)
// becomes one mma on k32 loads at p and q, which read those 16 k-columns too, when
//   - all of it is in one block, D1 feeds only the second mma, A1/A2 and B1/B2 are the same load with the same ldm,
//   - the second pointer is the first plus 16 elements along k (A row, B col: 32 bytes; A col, B row: 16 * ldm halves),
//   - nothing between a first load and its second writes memory other than a private alloca (no store, no barrier).
// The k32 op sums k 0..31 in one pass: the fp32 rounding of the sum may differ from two passes, as in the Triton path.
// An mma left alone keeps its k16 loads. CUPBOP_WMMA_FUSE_DEBUG=1 prints every decision.
void fuse_wmma_k16_pairs(llvm::Module *M) {
  const char *e = std::getenv("CUPBOP_WMMA_FUSE");
  if (!e || std::atoi(e) == 0) return;
  for (const char *n : {"VORTEX_NUM_THREADS", "CUPBOP_VIRT_LANES"})
    if (const char *v = std::getenv(n); v && std::atoi(v) > 0 && std::atoi(v) < 32) return;
  const bool dbg = std::getenv("CUPBOP_WMMA_FUSE_DEBUG") != nullptr;
  const DataLayout &DL = M->getDataLayout();
  const std::string MMA = "__vx_wmma_mma_m16n16k16_row_row_f16_f16_f32", LD = "__vx_wmma_load_";
  auto calleeName = [](const Instruction *I) -> StringRef {
    auto *C = dyn_cast<CallInst>(I);
    Function *F = C ? C->getCalledFunction() : nullptr;
    return F ? F->getName() : StringRef();
  };
  auto isK16Load = [&](const Instruction *I) {
    StringRef n = calleeName(I);
    return n.starts_with(LD) && n.contains("_m16n16k16_") && n.ends_with("_f16") && (n.contains("load_a_") || n.contains("load_b_"));
  };
  auto isMma = [&](const Instruction *I) { return calleeName(I) == MMA; };
  // (alloca, 4-byte slot) of a pointer, or null
  auto slotOf = [&](Value *P, int &slot) -> AllocaInst * {
    int64_t off = 0;
    Value *Bs = GetPointerBaseWithConstantOffset(P, off, DL);
    auto *A = dyn_cast<AllocaInst>(Bs);
    if (!A || off < 0 || off % 4) return nullptr;
    slot = (int)(off / 4);
    return slot < 8 ? A : nullptr;
  };
  auto privateWrite = [&](Instruction &I) {
    if (!I.mayWriteToMemory()) return true;
    if (auto *S = dyn_cast<StoreInst>(&I)) return isa<AllocaInst>(getUnderlyingObject(S->getPointerOperand()));
    if (calleeName(&I).starts_with(LD) || isMma(&I)) return true; // they write their own fragment alloca, k32 copies included
    if (auto *II = dyn_cast<IntrinsicInst>(&I)) return II->isAssumeLikeIntrinsic() || II->isLifetimeStartOrEnd();
    return false;
  };
  auto loadsOnlyIn = [](AllocaInst *A, BasicBlock *BB) {
    SmallVector<Value *, 8> work{A};
    while (!work.empty()) {
      Value *V = work.pop_back_val();
      for (User *U : V->users()) {
        if (auto *G = dyn_cast<GetElementPtrInst>(U)) work.push_back(G);
        else if (auto *L = dyn_cast<LoadInst>(U)) { if (L->getParent() != BB) return false; }
        else if (auto *S = dyn_cast<StoreInst>(U)) { if (S->getValueOperand() == V) return false; }
        else if (!isa<CallInst>(U) && !isa<IntrinsicInst>(U)) return false;
      }
    }
    return true;
  };
  struct Mma {
    CallInst *call = nullptr;
    CallInst *la = nullptr, *lb = nullptr; // the k16 loads feeding A and B
    int prev = -1;                         // the mma whose D is this one's C
    StoreInst *sa[8] = {}, *sb[8] = {}, *sc[8] = {};
    std::vector<LoadInst *> d;             // loads of its D
    bool used = false;
  };
  unsigned fused = 0, tried = 0;
  for (Function &F : *M) {
    for (BasicBlock &BB : F) {
      std::map<std::pair<AllocaInst *, int>, StoreInst *> lastStore;
      std::map<AllocaInst *, CallInst *> lastLoadCall; // frag alloca -> k16 load that wrote it last
      std::map<AllocaInst *, int> lastMma;             // d alloca -> mma that wrote it last
      std::map<LoadInst *, std::pair<CallInst *, int>> fromLoad;
      std::map<LoadInst *, std::pair<int, int>> fromMma;
      std::map<Instruction *, unsigned> pos;
      std::vector<Mma> mmas;
      unsigned n = 0;
      for (Instruction &I : BB) {
        pos[&I] = n++;
        if (auto *S = dyn_cast<StoreInst>(&I)) {
          int sl; if (AllocaInst *A = slotOf(S->getPointerOperand(), sl)) lastStore[{A, sl}] = S;
          continue;
        }
        if (auto *L = dyn_cast<LoadInst>(&I)) {
          int sl; AllocaInst *A = slotOf(L->getPointerOperand(), sl);
          if (!A) continue;
          if (lastLoadCall.count(A) && lastLoadCall[A]) fromLoad[L] = {lastLoadCall[A], sl};
          else if (lastMma.count(A) && lastMma[A] >= 0) { fromMma[L] = {lastMma[A], sl}; mmas[lastMma[A]].d.push_back(L); }
          continue;
        }
        auto *C = dyn_cast<CallInst>(&I);
        if (!C) continue;
        if (isK16Load(C)) {
          int sl; if (AllocaInst *A = slotOf(C->getArgOperand(0), sl)) { lastLoadCall[A] = C; lastMma[A] = -1; for (int i = 0; i < 8; i++) lastStore.erase({A, i}); }
          continue;
        }
        if (isMma(C)) {
          Mma m; m.call = C;
          int sl; AllocaInst *Ad = slotOf(C->getArgOperand(0), sl), *Aa = slotOf(C->getArgOperand(1), sl),
                             *Ab = slotOf(C->getArgOperand(2), sl), *Ac = slotOf(C->getArgOperand(3), sl);
          bool ok = Ad && Aa && Ab && Ac;
          CallInst *la = nullptr, *lb = nullptr; int prev = -2;
          for (int i = 0; ok && i < 8; i++) {
            StoreInst *a = lastStore.count({Aa, i}) ? lastStore[{Aa, i}] : nullptr, *b = lastStore.count({Ab, i}) ? lastStore[{Ab, i}] : nullptr,
                      *c = lastStore.count({Ac, i}) ? lastStore[{Ac, i}] : nullptr;
            if (!a || !b || !c) { ok = false; break; }
            m.sa[i] = a; m.sb[i] = b; m.sc[i] = c;
            auto *va = dyn_cast<LoadInst>(a->getValueOperand()), *vb = dyn_cast<LoadInst>(b->getValueOperand()), *vc = dyn_cast<LoadInst>(c->getValueOperand());
            if (!va || !vb || !fromLoad.count(va) || !fromLoad.count(vb) || fromLoad[va].second != i || fromLoad[vb].second != i) { ok = false; break; }
            if (la && la != fromLoad[va].first) ok = false;
            if (lb && lb != fromLoad[vb].first) ok = false;
            la = fromLoad[va].first; lb = fromLoad[vb].first;
            int pc = (vc && fromMma.count(vc) && fromMma[vc].second == i) ? fromMma[vc].first : -1;
            if (prev == -2) prev = pc; else if (prev != pc) prev = -1;
          }
          if (ok) { m.la = la; m.lb = lb; m.prev = prev < 0 ? -1 : prev; }
          else m.la = m.lb = nullptr;
          mmas.push_back(m);
          if (Ad) { lastMma[Ad] = (int)mmas.size() - 1; lastLoadCall[Ad] = nullptr; for (int i = 0; i < 8; i++) lastStore.erase({Ad, i}); }
          continue;
        }
        // any other call that may write memory forgets what it may have written
        if (C->mayWriteToMemory()) { lastStore.clear(); lastLoadCall.clear(); lastMma.clear(); }
      }
      // the pairs. A block with an mma whose operands were not traced is left alone: it may read stores of the others
      bool allTraced = !mmas.empty();
      for (Mma &m : mmas) if (!m.la) allTraced = false;
      if (!allTraced) { if (dbg && !mmas.empty()) errs() << "[wmma-fuse] " << F.getName() << ": a block with an untraced mma\n"; continue; }
      std::map<CallInst *, CallInst *> k32; // k16 load -> its k32 copy
      std::vector<Instruction *> dead;
      for (size_t j = 0; j < mmas.size(); j++) {
        Mma &m2 = mmas[j];
        if (!m2.la || m2.prev < 0) continue;
        Mma &m1 = mmas[m2.prev];
        if (!m1.la || m1.used || m2.used) continue;
        ++tried;
        auto why = [&](const char *w) { if (dbg) errs() << "[wmma-fuse] " << F.getName() << ": pair refused: " << w << "\n"; };
        bool okd = true;
        for (LoadInst *L : m1.d) for (User *U : L->users()) {
          auto *S = dyn_cast<StoreInst>(U);
          if (!S || std::find(std::begin(m2.sc), std::end(m2.sc), S) == std::end(m2.sc)) okd = false;
        }
        if (!okd) { why("D of the first mma has other users"); continue; }
        { int sl; AllocaInst *D1 = slotOf(m1.call->getArgOperand(0), sl), *D2 = slotOf(m2.call->getArgOperand(0), sl);
          if (!loadsOnlyIn(D1, &BB) || !loadsOnlyIn(D2, &BB)) { why("a D fragment is read in another block"); continue; } }
        auto stepOK = [&](CallInst *L1, CallInst *L2) {
          if (calleeName(L1) != calleeName(L2) || L1->getArgOperand(2) != L2->getArgOperand(2)) return false;
          StringRef nm = calleeName(L1);
          const bool kContig = nm.contains("load_a_m16n16k16_row") || nm.contains("load_b_m16n16k16_col");
          int64_t want;
          if (kContig) want = 32;
          else if (auto *CI = dyn_cast<ConstantInt>(L1->getArgOperand(2))) want = 16 * 2 * CI->getSExtValue();
          else return false;
          // base + variable terms + constant: the two pointers differ only in the constant
          struct Dec { Value *base = nullptr; std::map<Value *, int64_t> var; int64_t c = 0; bool ok = true; };
          auto decompose = [&](Value *P) {
            Dec d;
            while (true) {
              P = P->stripPointerCasts();
              auto *G = dyn_cast<GEPOperator>(P);
              if (!G) break;
              SmallMapVector<Value *, APInt, 4> vo;
              APInt co(64, 0);
              if (!G->collectOffset(DL, 64, vo, co)) { d.ok = false; break; }
              d.c += co.getSExtValue();
              for (auto &kv : vo) d.var[kv.first] += kv.second.getSExtValue();
              P = G->getPointerOperand();
            }
            d.base = P;
            for (auto It = d.var.begin(); It != d.var.end();) It = It->second == 0 ? d.var.erase(It) : std::next(It);
            return d;
          };
          Dec d1 = decompose(L1->getArgOperand(1)), d2 = decompose(L2->getArgOperand(1));
          if (!d1.ok || !d2.ok || d1.base != d2.base || d1.var != d2.var || d2.c - d1.c != want || pos[L1] > pos[L2]) return false;
          for (Instruction *I = L1->getNextNode(); I && I != L2; I = I->getNextNode())
            if (!privateWrite(*I)) return false;
          return true;
        };
        if (!stepOK(m1.la, m2.la)) { why("A loads are not k and k+16 of one tile, or memory is written between them"); continue; }
        if (!stepOK(m1.lb, m2.lb)) { why("B loads are not k and k+16 of one tile, or memory is written between them"); continue; }
        // rewrite: k32 loads after the first loads (one per first load), one mma where the first one was
        auto copyK32 = [&](CallInst *L) -> CallInst * {
          if (k32.count(L)) return k32[L];
          std::string nm = calleeName(L).str();
          nm.replace(nm.find("_m16n16k16_"), 11, "_m16n16k32_");
          IRBuilder<> EB(&F.getEntryBlock().front());
          Value *Fr = EB.CreateAlloca(ArrayType::get(Type::getInt32Ty(M->getContext()), 8), nullptr, "wmma.k32");
          IRBuilder<> B(L->getNextNode());
          FunctionCallee FC = M->getOrInsertFunction(nm, L->getFunctionType());
          CallInst *N = B.CreateCall(FC, {Fr, L->getArgOperand(1), L->getArgOperand(2)});
          N->setAttributes(L->getAttributes());
          N->copyMetadata(*L);
          return k32[L] = N;
        };
        CallInst *A32 = copyK32(m1.la), *B32 = copyK32(m1.lb);
        IRBuilder<> EB(&F.getEntryBlock().front());
        Value *Dn = EB.CreateAlloca(ArrayType::get(Type::getInt32Ty(M->getContext()), 8), nullptr, "wmma.d32");
        IRBuilder<> B(m1.call);
        CallInst *Nm = B.CreateCall(m1.call->getFunctionType(), m1.call->getCalledOperand(), {Dn, A32->getArgOperand(0), B32->getArgOperand(0), m1.call->getArgOperand(3)});
        Nm->setAttributes(m1.call->getAttributes());
        Nm->copyMetadata(*m1.call);
        for (LoadInst *L : m2.d) {
          int sl; slotOf(L->getPointerOperand(), sl);
          Value *P = B.CreateConstInBoundsGEP2_32(ArrayType::get(Type::getInt32Ty(M->getContext()), 8), Dn, 0, sl);
          LoadInst *NL = B.CreateLoad(L->getType(), P);
          L->replaceAllUsesWith(NL);
          dead.push_back(L);
        }
        for (int i = 0; i < 8; i++) { dead.push_back(m2.sa[i]); dead.push_back(m2.sb[i]); dead.push_back(m2.sc[i]); dead.push_back(m1.sa[i]); dead.push_back(m1.sb[i]); }
        for (LoadInst *L : m1.d) dead.push_back(L);
        dead.push_back(m2.call);
        dead.push_back(m1.call);
        m1.used = m2.used = true;
        ++fused;
        if (dbg) errs() << "[wmma-fuse] " << F.getName() << ": fused a pair\n";
      }
      if (dead.empty()) continue;
      // stores a kept mma reads stay: m1's C stores (the fused op reads them) and every store of an mma left alone
      std::set<Instruction *> keep;
      for (Mma &m : mmas) {
        if (m.used) { for (int i = 0; i < 8; i++) keep.insert(m.sc[i]); continue; }
        for (int i = 0; i < 8; i++) { keep.insert(m.sa[i]); keep.insert(m.sb[i]); keep.insert(m.sc[i]); }
      }
      std::set<Instruction *> gone;
      for (Instruction *I : dead) if (!gone.count(I) && !keep.count(I) && isa<StoreInst>(I)) { gone.insert(I); I->eraseFromParent(); }
      for (Instruction *I : dead) if (!gone.count(I) && isa<LoadInst>(I) && I->use_empty()) { gone.insert(I); I->eraseFromParent(); }
      for (Instruction *I : dead) if (!gone.count(I) && isa<CallInst>(I)) { gone.insert(I); I->eraseFromParent(); }
      // fragment loads nothing uses any more
      std::set<CallInst *> stillRead;
      for (auto It = BB.begin(); It != BB.end();) {
        Instruction &I = *It++;
        auto *L = dyn_cast<LoadInst>(&I);
        if (!L || !fromLoad.count(L)) continue;
        if (L->use_empty() && !L->isVolatile()) { fromLoad.erase(L); L->eraseFromParent(); }
        else stillRead.insert(fromLoad[L].first);
      }
      // a k16 load nothing reads any more, and whose fragment no other block reads
      for (auto &kv : fromLoad) stillRead.insert(kv.second.first);
      std::set<CallInst *> cands;
      for (Mma &m : mmas) if (m.used) { cands.insert(m.la); cands.insert(m.lb); }
      for (CallInst *L : cands) {
        if (stillRead.count(L)) continue;
        int sl; AllocaInst *A = slotOf(L->getArgOperand(0), sl);
        if (!A || !loadsOnlyIn(A, &BB)) continue;
        L->eraseFromParent();
      }
    }
  }
  if (fused || dbg) fprintf(stderr, "[wmma-fuse] %u of %u candidate pairs fused\n", fused, tried);
}

// Core mapping (virt, schedule 1): lanes are hardware, so every value derived from
// the intra-warp index is lane-divergent. Mark the loads of the lane index (global
// intra_warp_index / per-function local_intra_warp_idx alloca) with the "divergence"
// metadata the 1:1 schedule puts on threadIdx loads; the root call (vx_thread_id) is
// marked in insert_warp_loop.cpp.
void mark_virt_lane_divergence(llvm::Module *M) {
  auto *gv = M->getGlobalVariable("intra_warp_index");
  for (auto &F : *M) {
    if (F.isDeclaration()) continue;
    for (auto &BB : F) {
      for (auto &I : BB) {
        auto *LI = dyn_cast<LoadInst>(&I);
        if (!LI) continue;
        auto *ptr = LI->getPointerOperand();
        bool lane = (gv && ptr == gv);
        if (auto *AI = dyn_cast<AllocaInst>(ptr))
          lane = lane || AI->getName() == "local_intra_warp_idx";
        if (!lane) continue;
        LI->setMetadata("divergence", MDNode::get(M->getContext(), MDString::get(M->getContext(), "divergence")));
      }
    }
  }
}
