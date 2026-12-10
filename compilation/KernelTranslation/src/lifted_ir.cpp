// Lowerings for CuLifter-lifted library kernels (cuBLAS / cuDNN / CUTLASS NVVM IR). 2026-10-29.
#include "lifted_ir.h"
#include "lift_opt.h"
#include "tool.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/IntrinsicInst.h"
#include "llvm/IR/Intrinsics.h"
#include "llvm/Transforms/Utils/BasicBlockUtils.h"
#include "llvm/IR/InlineAsm.h"
#include "llvm/Support/ErrorHandling.h"
#include "llvm/IR/Operator.h"
#include "llvm/IR/PatternMatch.h"
#include "llvm/Analysis/ConstantFolding.h"
#include "llvm/Analysis/ScalarEvolution.h"
#include "llvm/Analysis/ValueTracking.h"
#include "llvm/Support/KnownBits.h"
#include "llvm/Passes/PassBuilder.h"
#include "llvm/Analysis/LoopInfo.h"
#include "llvm/IR/CFG.h"
#include "llvm/IR/Dominators.h"
#include <algorithm>
#include <cstdio>
#include <functional>
#include <memory>
#include <regex>
#include <set>
#include <vector>

using namespace llvm;

// New lifts mark the target-specific helper. For stored IR predating the
// marker, recognize CuLifter's original NVPTX implementation and its callers.
static bool isSharedWindowHelper(Function &F, StringRef op) {
  using namespace PatternMatch;
  if (!F.hasLocalLinkage() || F.isDeclaration() || F.isVarArg())
    return false;
  if (op == "resolve") {
    if (F.arg_size() != 3 || !F.getReturnType()->isIntegerTy(64) ||
        !F.getArg(0)->getType()->isIntegerTy(64) || !F.getArg(1)->getType()->isPointerTy() ||
        !F.getArg(2)->getType()->isIntegerTy(64))
      return false;
  } else if (F.arg_size() != 1 || !F.getReturnType()->isIntegerTy(32) ||
             !F.getArg(0)->getType()->isIntegerTy(32)) {
    return false;
  }
  if (F.getMetadata("culifter.shared_window"))
    return true;
  if (F.size() != 1)
    return false;
  auto &block = F.getEntryBlock();
  auto *ret = dyn_cast<ReturnInst>(block.getTerminator());
  if (!ret || !ret->getReturnValue())
    return false;
  auto *shared = F.getParent()->getNamedGlobal("shared_mem");
  if (!shared || shared->getAddressSpace() != 3)
    return false;
  for (User *use : F.users()) {
    auto *call = dyn_cast<CallBase>(use);
    if (!call || call->getCalledFunction() != &F)
      return false;
    if (op == "resolve") {
      if (call->arg_size() != 3 || !call->getArgOperand(1)->getType()->isPointerTy() ||
          call->getArgOperand(1)->stripPointerCasts() != shared)
        return false;
    } else {
      Value *base = nullptr, *ptr = nullptr;
      if (call->arg_size() != 1)
        return false;
      Value *word = call->getArgOperand(0);
      bool known = op == "hi" ? match(word, m_Trunc(m_LShr(m_Value(base), m_SpecificInt(32))))
                              : match(word, m_Trunc(m_And(m_Value(base), m_SpecificInt(0xffffff))));
      if (!known)
        return false;
      // A dynamic shared section rebases the window by a constant byte offset.
      Value *unbiased;
      if (match(base, m_Sub(m_Value(unbiased), m_ConstantInt())))
        base = unbiased;
      if (!match(base, m_PtrToInt(m_Value(ptr))) || ptr->stripPointerCasts() != shared)
        return false;
    }
  }
  if (op != "resolve")
    return block.size() == 1 && ret->getReturnValue() == F.getArg(0);
  if (block.size() != 9)
    return false;
  auto address = m_Specific(F.getArg(0));
  auto base = m_PtrToInt(m_Specific(F.getArg(1)));
  auto bias = m_Sub(m_And(base, m_SpecificInt(0xffffff)), m_Specific(F.getArg(2)));
  auto window = m_SpecificICmp(ICmpInst::ICMP_EQ, m_LShr(address, m_SpecificInt(32)),
                                m_LShr(base, m_SpecificInt(32)));
  return match(ret->getReturnValue(), m_Select(window, m_Add(address, bias), address));
}

// Preserve ordinary Vortex generic pointers. Only addresses assembled by
// lifted SWINHI carry this non-canonical high word; their low byte fields
// are the original NVIDIA rank and window-relative offset.
void lower_lifted_shared_window(Module *M) {
  constexpr uint32_t windowTag = 0xc0da5a5a;
  for (StringRef op : {"hi", "lo", "resolve"}) {
    auto *F = M->getFunction(("__culifter_shared_window_" + op).str());
    if (!F || !isSharedWindowHelper(*F, op)) continue;
    F->deleteBody();
    F->setLinkage(GlobalValue::InternalLinkage);
    F->removeFnAttr(Attribute::NoInline);
    F->addFnAttr(Attribute::AlwaysInline);
    IRBuilder<> B(BasicBlock::Create(M->getContext(), "entry", F));
    if (op != "resolve") {
      B.CreateRet(B.getInt32(op == "hi" ? windowTag : 0));
      continue;
    }
    Value *address = F->getArg(0);
    Value *hi = B.CreateLShr(address, 32);
    auto *shared = BasicBlock::Create(M->getContext(), "shared", F);
    auto *generic = BasicBlock::Create(M->getContext(), "generic", F);
    B.CreateCondBr(B.CreateICmpEQ(hi, B.getInt64(windowTag)), shared, generic);
    B.SetInsertPoint(generic);
    B.CreateRet(address);
    B.SetInsertPoint(shared);
    Value *rank = B.CreateTrunc(B.CreateLShr(address, 24), B.getInt8Ty());
    Value *offset = B.CreateSub(B.CreateAnd(address, B.getInt64(0xffffff)), F->getArg(2));
    Value *local = B.CreateGEP(B.getInt8Ty(), F->getArg(1), offset);
    auto map = M->getOrInsertFunction("__cupbop_cluster_map",
        FunctionType::get(B.getPtrTy(), {B.getPtrTy(), B.getInt32Ty()}, false));
    B.CreateRet(B.CreatePtrToInt(B.CreateCall(map, {local, B.CreateZExt(rank, B.getInt32Ty())}), B.getInt64Ty()));
  }
}

// __syncthreads_and(p) / _or(p) / _count(p) == llvm.nvvm.barrier0.{and,or,popc}(i32 p) -> i32
//
//   barrier0                                   B1: every thread is past the previous reduction's read
//   if (tid == (0,0,0)) xchg red, init         init: and -> 1, or / popc -> 0
//   barrier0                                   B2
//   atomicrmw {and, or, add} red, (p != 0)     monotonic, shared memory (Vortex local memory AMOs)
//   barrier0                                   B3
//   r = load atomic red                        and/or: 0/1, popc: count
//
// `red` is one i32 in shared memory (@__cupbop_bar_red, an addrspace(3) global that mem_share2local places in the
// CTA's shared-memory area), reused by every reduction of the kernel: B1 of the next reduction orders its
// initialisation after this one's reads. The barriers are ordinary llvm.nvvm.barrier0 calls, so the 1:1, core
// mapping and flat schedules split warp loops at them as for __syncthreads. Three barriers instead of the one
// BAR.RED: the lifted kernels use it in prologues (CUTLASS pipelines' "any k-tile left" vote).
void lower_barrier_reductions(Module *M) {
  std::vector<CallInst *> calls;
  for (auto &F : *M)
    for (auto &BB : F)
      for (auto &I : BB)
        if (auto *C = dyn_cast<CallInst>(&I))
          if (Function *Fn = C->getCalledFunction()) {
            StringRef n = Fn->getName();
            if (n == "llvm.nvvm.barrier0.and" || n == "llvm.nvvm.barrier0.or" || n == "llvm.nvvm.barrier0.popc")
              calls.push_back(C);
          }
  if (calls.empty()) return;
  LLVMContext &C = M->getContext();
  Type *I32 = Type::getInt32Ty(C);
  GlobalVariable *Red = M->getGlobalVariable("__cupbop_bar_red");
  if (!Red)
    Red = new GlobalVariable(*M, I32, false, GlobalValue::InternalLinkage, UndefValue::get(I32), "__cupbop_bar_red",
                             nullptr, GlobalValue::NotThreadLocal, 3);
  Red->setAlignment(Align(4));
  FunctionCallee Bar = M->getOrInsertFunction("llvm.nvvm.barrier0", FunctionType::get(Type::getVoidTy(C), false));
  if (auto *BF = dyn_cast<Function>(Bar.getCallee())) BF->addFnAttr(Attribute::Convergent);
  auto sreg = [&](const char *n) { return M->getOrInsertFunction(n, FunctionType::get(I32, false)); };
  FunctionCallee Tx = sreg("llvm.nvvm.read.ptx.sreg.tid.x"), Ty = sreg("llvm.nvvm.read.ptx.sreg.tid.y"),
                 Tz = sreg("llvm.nvvm.read.ptx.sreg.tid.z");
  unsigned n_and = 0, n_or = 0, n_popc = 0;
  for (CallInst *CI : calls) {
    StringRef n = CI->getCalledFunction()->getName();
    const bool isAnd = n.ends_with(".and"), isOr = n.ends_with(".or");
    (isAnd ? n_and : isOr ? n_or : n_popc)++;
    Value *P = CI->getArgOperand(0);
    IRBuilder<> B(CI);
    B.CreateCall(Bar);                                                     // B1
    Value *t = B.CreateOr(B.CreateOr(B.CreateCall(Tx), B.CreateCall(Ty)), B.CreateCall(Tz));
    Value *isT0 = B.CreateICmpEQ(t, ConstantInt::get(I32, 0), "bar_red.t0");
    Instruction *Then = SplitBlockAndInsertIfThen(isT0, CI->getIterator(), false);
    {
      // an atomic exchange, not a store: insert_warp_loop's divergence analysis marks the pointer operand of a
      // store under a divergent branch as divergent, and the shared-memory base pointer then became a per-lane
      // context copy that only slot 0 of the core mapping ever wrote (s1, trips > 1: 0xbaadf00d addresses)
      IRBuilder<> TB(Then);
      TB.CreateAtomicRMW(AtomicRMWInst::Xchg, Red, ConstantInt::get(I32, isAnd ? 1 : 0), Align(4), AtomicOrdering::Monotonic);
    }
    B.SetInsertPoint(CI);
    B.CreateCall(Bar);                                                     // B2
    Value *bit = B.CreateZExt(B.CreateICmpNE(P, Constant::getNullValue(P->getType())), I32, "bar_red.bit");
    B.CreateAtomicRMW(isAnd ? AtomicRMWInst::And : isOr ? AtomicRMWInst::Or : AtomicRMWInst::Add, Red, bit, Align(4),
                      AtomicOrdering::Monotonic);
    B.CreateCall(Bar);                                                     // B3
    LoadInst *R = B.CreateLoad(I32, Red, "bar_red");
    R->setAtomic(AtomicOrdering::Monotonic);
    R->setAlignment(Align(4));
    Value *Res = R;
    if (CI->getType() != I32) Res = B.CreateZExtOrTrunc(R, CI->getType());
    CI->replaceAllUsesWith(Res);
    CI->eraseFromParent();
  }
  fprintf(stderr, "[CuPBoP] barrier reductions lowered to barrier + shared word: %u and, %u or, %u popc\n", n_and, n_or,
          n_popc);
}

// ldmatrix / stmatrix inline asm (.m8n8 .b16, x1/x2/x4, optional .trans), the forms CuLifter emits for LDSM / STSM:
//   "ldmatrix.sync.aligned.x4.m8n8[.trans].shared.b16 {$0,$1,$2,$3}, [$4];"  "=r,=r,=r,=r,r"     (32-bit address)
//   "ldmatrix.sync.aligned.m8n8.x4[.trans].shared.b16 {...}, [$4];"          "=r,..,l,~{memory}" (64-bit address)
//   "stmatrix.sync.aligned.x4.m8n8[.trans].shared.b16 [$0], {$1,..};"        "l|r,r,..[,~{memory}]"
// -> __cupbop_ldmatrix_m8n8_b16(i32 a, i32 num, i32 trans, ptr d) / __cupbop_stmatrix_m8n8_b16(i32 a, num, trans, ptr v)
// (cudaKernelImpl_dtypes.inc). A shared pointer operand uses the same low 32 bits as CuLifter's ptrtoint form.
void lower_ldmatrix_asm(Module *M) {
  static const std::regex ld(R"(^\s*ldmatrix\.sync\.aligned\.(?:x([124])\.m8n8|m8n8\.x([124]))(\.trans)?\.shared(?:::cta)?\.b16\s*\{([^}]*)\}\s*,\s*\[\s*\$(\d+)\s*\]\s*;?\s*$)");
  static const std::regex st(R"(^\s*stmatrix\.sync\.aligned\.(?:x([124])\.m8n8|m8n8\.x([124]))(\.trans)?\.shared(?:::cta)?\.b16\s*\[\s*\$(\d+)\s*\]\s*,\s*\{([^}]*)\}\s*;?\s*$)");
  static const std::regex named(R"(^llvm\.nvvm\.(ldmatrix|stmatrix)\.sync\.aligned\.m8n8\.x([124])(\.trans)?\.b16\.p([03])$)");
  LLVMContext &C = M->getContext();
  Type *I32 = Type::getInt32Ty(C), *PtrT = PointerType::get(C, 0), *VoidT = Type::getVoidTy(C);
  auto helper = [&](const char *name) { // declared only when used: modules without these asm stay unchanged
    FunctionCallee FC = M->getOrInsertFunction(name, FunctionType::get(VoidT, {I32, I32, I32, PtrT}, false));
    if (auto *Fn = dyn_cast<Function>(FC.getCallee())) Fn->addFnAttr(Attribute::Convergent);
    return FC;
  };
  std::vector<CallInst *> calls;
  for (auto &F : M->functions())
    for (auto &BB : F)
      for (auto &I : BB)
        if (auto *CI = dyn_cast<CallInst>(&I))
          if (CI->isInlineAsm()) {
            const std::string &a = cast<InlineAsm>(CI->getCalledOperand())->getAsmString();
            if (a.find("ldmatrix") != std::string::npos || a.find("stmatrix") != std::string::npos) calls.push_back(CI);
          } else if (auto *callee = CI->getCalledFunction()) {
            StringRef name = callee->getName();
            if (name.starts_with("llvm.nvvm.ldmatrix.") || name.starts_with("llvm.nvvm.stmatrix.")) calls.push_back(CI);
          }
  unsigned nld = 0, nst = 0;
  for (CallInst *CI : calls) {
    std::smatch m;
    bool isLd, trans;
    unsigned num;
    if (CI->isInlineAsm()) {
      const std::string a = cast<InlineAsm>(CI->getCalledOperand())->getAsmString();
      isLd = std::regex_match(a, m, ld);
      if (!isLd && !std::regex_match(a, m, st)) continue; // replace_asm_call diagnoses unsupported forms
      num = std::stoi(m[1].matched ? m[1].str() : m[2].str());
      trans = m[3].matched;
      const unsigned addrOp = std::stoi(isLd ? m[5].str() : m[4].str());
      const std::string regList = (isLd ? m[4] : m[5]).str();
      SmallVector<StringRef, 4> regs;
      StringRef(regList).split(regs, ',');
      bool registerOrder = regs.size() == num;
      for (unsigned i = 0; registerOrder && i < regs.size(); ++i)
        registerOrder = regs[i].trim() == "$" + std::to_string(i + (isLd ? 0 : 1));
      if (addrOp != (isLd ? num : 0) || !registerOrder || CI->arg_size() != (isLd ? 1 : 1 + num)) {
        fprintf(stderr, "error: %s asm with unexpected operands: %s\n", isLd ? "ldmatrix" : "stmatrix", a.c_str());
        exit(1);
      }
    } else {
      const std::string name = CI->getCalledFunction()->getName().str();
      if (!std::regex_match(name, m, named)) report_fatal_error(Twine("unsupported NVVM matrix intrinsic: ") + name);
      isLd = m[1] == "ldmatrix";
      num = std::stoi(m[2]);
      trans = m[3].matched;
      if (CI->arg_size() != (isLd ? 1 : 1 + num) || !CI->getArgOperand(0)->getType()->isPointerTy() ||
          CI->getArgOperand(0)->getType()->getPointerAddressSpace() != unsigned(std::stoi(m[4])))
        report_fatal_error(Twine("unexpected NVVM matrix operands: ") + name);
    }
    const auto isFragment = [I32](Type *T) { return CastInst::isBitCastable(T, I32); };
    if (isLd) {
      Type *result = CI->getType();
      auto *fields = dyn_cast<StructType>(result);
      const bool valid = fields ? fields->getNumElements() == static_cast<unsigned>(num) &&
                                   llvm::all_of(fields->elements(), isFragment)
                                : num == 1 && isFragment(result);
      if (!valid) report_fatal_error("unsupported ldmatrix result format");
    } else {
      if (!CI->getType()->isVoidTy()) report_fatal_error("stmatrix expects no result");
      for (int i = 1; i <= num; ++i)
        if (!isFragment(CI->getArgOperand(i)->getType()))
          report_fatal_error("unsupported stmatrix fragment format");
    }
    Value *Addr = CI->getArgOperand(0);
    const auto *addressType = dyn_cast<PointerType>(Addr->getType());
    if (!Addr->getType()->isIntOrPtrTy() ||
        (addressType && addressType->getAddressSpace() != 0 && addressType->getAddressSpace() != 3))
      report_fatal_error("ldmatrix/stmatrix requires a shared address");
    IRBuilder<> B(CI);
    Value *A32 = Addr->getType()->isPointerTy() ? B.CreatePtrToInt(Addr, I32, "smem.win")
                                               : B.CreateZExtOrTrunc(Addr, I32, "smem.win");
    IRBuilder<> AB(&CI->getFunction()->getEntryBlock().front());
    AllocaInst *Buf = AB.CreateAlloca(ArrayType::get(I32, num), nullptr, isLd ? "ldsm.d" : "stsm.v");
    if (isLd) {
      B.CreateCall(helper("__cupbop_ldmatrix_m8n8_b16"), {A32, ConstantInt::get(I32, num), ConstantInt::get(I32, trans), Buf});
      Type *RT = CI->getType();
      Value *R;
      if (auto *ST = dyn_cast<StructType>(RT)) {
        R = UndefValue::get(ST);
        for (int j = 0; j < num; ++j) {
          Value *V = B.CreateLoad(I32, B.CreateConstInBoundsGEP2_32(Buf->getAllocatedType(), Buf, 0, j));
          if (ST->getElementType(j) != I32) V = B.CreateBitCast(V, ST->getElementType(j));
          R = B.CreateInsertValue(R, V, j);
        }
      } else {
        R = B.CreateLoad(I32, Buf);
        if (RT != I32) R = B.CreateBitCast(R, RT);
      }
      CI->replaceAllUsesWith(R);
      nld++;
    } else {
      for (int j = 0; j < num; ++j) {
        Value *V = CI->getArgOperand(1 + j);
        if (V->getType() != I32) V = B.CreateBitCast(V, I32);
        B.CreateStore(V, B.CreateConstInBoundsGEP2_32(Buf->getAllocatedType(), Buf, 0, j));
      }
      B.CreateCall(helper("__cupbop_stmatrix_m8n8_b16"), {A32, ConstantInt::get(I32, num), ConstantInt::get(I32, trans), Buf});
      nst++;
    }
    CI->eraseFromParent();
  }
  if (nld || nst) fprintf(stderr, "[CuPBoP] ldmatrix / stmatrix asm lowered: %u / %u\n", nld, nst);
}

// llvm.nvvm.{round,trunc,ceil,floor}[.ftz].{f,d} (CuLifter: FRND / DRND [.TRUNC/.CEIL/.FLOOR]; round = to nearest
// even, as cvt.rni) -> branch-free IR: |x| >= 2^p (p = 23 / 52, also NaN / inf) is returned as is, otherwise rint is
// (|x| + 2^p) - 2^p with x's sign and trunc goes through a 64-bit integer; ceil / floor adjust trunc by one. The
// llvm.rint/round/... intrinsics would reach the RISC-V PseudoFROUND inserter, a branch the Vortex backend rejects
// ("unimplemented divergent codegen").
void lower_nvvm_rounding(Module *M) {
  std::vector<CallInst *> calls;
  for (auto &F : M->functions())
    for (auto &BB : F)
      for (auto &I : BB)
        if (auto *CI = dyn_cast<CallInst>(&I))
          if (Function *Fn = CI->getCalledFunction()) {
            StringRef n = Fn->getName();
            if (n.starts_with("llvm.nvvm.round.") || n.starts_with("llvm.nvvm.trunc.") || n.starts_with("llvm.nvvm.ceil.") ||
                n.starts_with("llvm.nvvm.floor."))
              calls.push_back(CI);
          }
  if (calls.empty()) return;
  Type *I64 = Type::getInt64Ty(M->getContext());
  for (CallInst *CI : calls) {
    StringRef n = CI->getCalledFunction()->getName();
    Value *X = CI->getArgOperand(0);
    Type *T = X->getType();
    IRBuilder<> B(CI);
    const double two_p = T->isDoubleTy() ? 4503599627370496.0 : 8388608.0;
    Value *A = B.CreateUnaryIntrinsic(Intrinsic::fabs, X);
    Value *Big = B.CreateFCmpUGE(A, ConstantFP::get(T, two_p)); // also NaN
    Value *R;
    if (n.starts_with("llvm.nvvm.round.")) {
      Value *Rr = B.CreateFSub(B.CreateFAdd(A, ConstantFP::get(T, two_p)), ConstantFP::get(T, two_p));
      R = B.CreateBinaryIntrinsic(Intrinsic::copysign, Rr, X);
    } else {
      // |x| < 2^p here (Big selects x otherwise): the conversion is exact; inputs >= 2^p are replaced by 0 so that
      // fptosi never sees an out-of-range value
      Value *Xs = B.CreateSelect(Big, ConstantFP::get(T, 0.0), X);
      Value *Tr = B.CreateBinaryIntrinsic(Intrinsic::copysign, B.CreateSIToFP(B.CreateFPToSI(Xs, I64), T), Xs);
      if (n.starts_with("llvm.nvvm.trunc.")) R = Tr;
      else if (n.starts_with("llvm.nvvm.ceil.")) R = B.CreateSelect(B.CreateFCmpOLT(Tr, Xs), B.CreateFAdd(Tr, ConstantFP::get(T, 1.0)), Tr);
      else R = B.CreateSelect(B.CreateFCmpOGT(Tr, Xs), B.CreateFSub(Tr, ConstantFP::get(T, 1.0)), Tr);
    }
    R = B.CreateSelect(Big, X, R);
    CI->replaceAllUsesWith(R);
    CI->eraseFromParent();
  }
  fprintf(stderr, "[CuPBoP] nvvm round/trunc/ceil/floor lowered: %zu\n", calls.size());
}

// CuLifter allocates the per-thread local window as `alloca [32768 x i8] %local_mem` in every function, whatever the
// SASS frame size (CULIFTER_FIXES #9). Vortex stacks are 8 KB per thread, so a surviving 32 KB frame overflows into
// the neighbour's stack at run time (or stops the RISC-V back end: "Incomplete scavenging"). After folding the
// integer arithmetic (the lifted stack pointer is R1 = frame size - frame size + offset), every access is a
// constant offset; the alloca is shrunk to the largest accessed byte, rounded up to 16. A non-constant offset keeps
// the 32 KB array and is reported (CUPBOP_KEEP_LOCAL_MEM=1 keeps it always).
// C plan stage 2 (2026-10-29): a non-constant offset is bounded with ScalarEvolution (on the folded IR, nothing else is
// changed). CUTLASS reference / fill kernels (BlockForEach, TensorForEach, GemmComplex: 30 modules kept 32 KB) index
// a small per-thread array with a loop counter, e.g. local_mem[36 + 4 i] for i < 5: SCEV gives the AddRec's range from
// the loop's exit count. The extent is the largest signed-range maximum + access size; an unbounded range, a possibly
// negative offset or an extent beyond the array keeps the 32 KB array as before. CUPBOP_LOCAL_MEM_SCEV=0 or
// CUPBOP_UNIFORM_NOREPL=0: constant offsets only (11770fc).
void shrink_lifter_local_mem(Module *M) {
  if (std::getenv("CUPBOP_KEEP_LOCAL_MEM")) return;
  auto off_env = [](const char *n) { const char *e = std::getenv(n); return e && std::atoi(e) == 0; };
  const bool use_scev = !off_env("CUPBOP_LOCAL_MEM_SCEV") && !off_env("CUPBOP_UNIFORM_NOREPL");
  // analysis managers built on the first non-constant offset only: nothing else allocates here, so the translator's
  // heap layout (which some of its pointer-keyed containers' iteration order follows) is unchanged for other kernels
  struct Analyses {
    PassBuilder PB;
    LoopAnalysisManager LAM; FunctionAnalysisManager FAM; CGSCCAnalysisManager CGAM; ModuleAnalysisManager MAM;
    Analyses() {
      PB.registerModuleAnalyses(MAM); PB.registerCGSCCAnalyses(CGAM); PB.registerFunctionAnalyses(FAM);
      PB.registerLoopAnalyses(LAM); PB.crossRegisterProxies(LAM, FAM, CGAM, MAM);
    }
  };
  std::unique_ptr<Analyses> AN;
  unsigned scev_shrunk = 0;
  const DataLayout &DL = M->getDataLayout();
  unsigned shrunk = 0, kept = 0;
  for (auto &F : M->functions()) {
    if (F.isDeclaration()) continue;
    AllocaInst *AI = nullptr;
    for (auto &I : F.getEntryBlock())
      if (auto *A = dyn_cast<AllocaInst>(&I))
        if (A->getName() == "local_mem" && A->getAllocatedType()->isArrayTy()) { AI = A; break; }
    if (!AI) continue;
    const uint64_t full = DL.getTypeAllocSize(AI->getAllocatedType());
    // fold integer constants (the address arithmetic) in this function
    for (bool changed = true; changed;) {
      changed = false;
      for (auto &BB : F)
        for (auto It = BB.begin(); It != BB.end();) {
          Instruction *I = &*It++;
          if (!I->getType()->isIntegerTy() || isa<CallBase>(I) || isa<LoadInst>(I) || isa<PHINode>(I)) continue;
          if (Constant *K = ConstantFoldInstruction(I, DL))
            if (isa<ConstantInt>(K)) { I->replaceAllUsesWith(K); I->eraseFromParent(); changed = true; }
        }
    }
    uint64_t extent = 0;
    bool ok = true, scev_used = false;
    std::vector<std::pair<Value *, int64_t>> work{{AI, 0}};
    std::string why;
    while (!work.empty() && ok) {
      auto [V, base] = work.back();
      work.pop_back();
      for (User *U : V->users()) {
        if (auto *G = dyn_cast<GEPOperator>(U)) {
          APInt off(DL.getIndexTypeSizeInBits(G->getType()), 0);
          if (!G->accumulateConstantOffset(DL, off)) {
            // the largest offset from the alloca that this GEP can produce (ScalarEvolution)
            auto *GI = dyn_cast<GetElementPtrInst>(G);
            if (!use_scev || !GI) { ok = false; why = "non-constant offset"; break; }
            if (!AN) AN = std::make_unique<Analyses>();
            ScalarEvolution &SE = AN->FAM.getResult<ScalarEvolutionAnalysis>(F);
            const SCEV *O = SE.getMinusSCEV(SE.getSCEV(GI), SE.getSCEV(AI));
            if (isa<SCEVCouldNotCompute>(O) || !O->getType()->isIntegerTy()) { ok = false; why = "non-constant offset (no SCEV)"; break; }
            ConstantRange R = SE.getSignedRange(O);
            if (R.isFullSet() || R.getSignedMin().isNegative() || R.getSignedMax().sgt(APInt(R.getBitWidth(), full))) {
              ok = false; why = "non-constant offset (unbounded)"; break;
            }
            work.push_back({G, R.getSignedMax().getSExtValue()});
            scev_used = true;
            continue;
          }
          work.push_back({G, base + off.getSExtValue()});
        } else if (isa<BitCastOperator>(U) || isa<AddrSpaceCastOperator>(U)) {
          work.push_back({U, base});
        } else if (auto *L = dyn_cast<LoadInst>(U)) {
          extent = std::max<int64_t>(extent, base + (int64_t)DL.getTypeStoreSize(L->getType()));
        } else if (auto *S = dyn_cast<StoreInst>(U)) {
          if (S->getValueOperand() == V) { ok = false; why = "address stored"; break; }
          extent = std::max<int64_t>(extent, base + (int64_t)DL.getTypeStoreSize(S->getValueOperand()->getType()));
        } else if (auto *II = dyn_cast<IntrinsicInst>(U)) {
          if (II->isLifetimeStartOrEnd()) continue;
          auto *Len = dyn_cast<ConstantInt>(II->getNumOperands() > 2 ? II->getArgOperand(2) : nullptr);
          if ((II->getIntrinsicID() == Intrinsic::memcpy || II->getIntrinsicID() == Intrinsic::memset ||
               II->getIntrinsicID() == Intrinsic::memmove) && Len)
            extent = std::max<int64_t>(extent, base + (int64_t)Len->getZExtValue());
          else { ok = false; why = "intrinsic use"; break; }
        } else { ok = false; why = "other use"; break; }
        if (base < 0) { ok = false; why = "negative offset"; break; }
      }
    }
    if (!ok || extent > full) {
      kept++;
      fprintf(stderr, "[CuPBoP] %s: local_mem kept at %llu bytes (%s); the Vortex stack is 8 KB per thread\n",
              F.getName().str().c_str(), (unsigned long long)full, why.c_str());
      continue;
    }
    const uint64_t n = std::max<uint64_t>(16, (extent + 15) / 16 * 16);
    AI->setAllocatedType(ArrayType::get(Type::getInt8Ty(M->getContext()), n));
    shrunk++;
    if (scev_used) {
      // A window indexed with a variable offset stays memory (SROA cannot split it). The Vortex back end's divergence
      // analysis takes a load from a stack slot at a thread-uniform address for uniform, although every hardware
      // thread has its own copy: in the 1:1 schedule the BlockForEach random fills got 126 instead of 280 split/join
      // and groups of lanes one lane's values (a "divergence" metadata on the loads did not survive). Such an array
      // goes to the frame scratch (frame_alloca_to_scratch, whatever its size), where its address depends on the
      // hardware-thread number. (The 32 KB array never got that far: it overflowed the 8 KB stack.)
      AI->setMetadata("cupbop.frame_scratch", MDNode::get(M->getContext(), {}));
      scev_shrunk++;
      fprintf(stderr, "[CuPBoP] %s: local_mem %llu -> %llu bytes (non-constant offsets bounded by SCEV)\n",
              F.getName().str().c_str(), (unsigned long long)full, (unsigned long long)n);
    } else if (cupbop_debug())
      fprintf(stderr, "[CuPBoP] %s: local_mem %llu -> %llu bytes\n", F.getName().str().c_str(), (unsigned long long)full, (unsigned long long)n);
    if (AN) AN->FAM.clear(F, F.getName());
  }
  if (shrunk || kept) fprintf(stderr, "[CuPBoP] local_mem frames: %u shrunk to their accessed extent (%u with SCEV bounds), %u kept\n", shrunk, scev_shrunk, kept);
}

// llvm.nvvm.redux.sync.{add,umin,umax,min,max,and,or,xor}(i32 v, i32 membermask) (redux.sync.op.b32/.u32/.s32, sm_80+)
// -> __cupbop_redux_sync(v, mask, op): the lanes of the mask, gathered with index shuffles (any mask; the lanes in it
// are active by the PTX contract). Software, hardware warp (1:1 / core mapping with 32 hardware lanes).
void lower_redux_sync(Module *M) {
  std::vector<CallInst *> calls;
  for (auto &F : M->functions())
    for (auto &BB : F)
      for (auto &I : BB)
        if (auto *CI = dyn_cast<CallInst>(&I))
          if (Function *Fn = CI->getCalledFunction())
            if (Fn->getName().starts_with("llvm.nvvm.redux.sync.")) calls.push_back(CI);
  if (calls.empty()) return;
  LLVMContext &C = M->getContext();
  Type *I32 = Type::getInt32Ty(C);
  FunctionCallee H = M->getOrInsertFunction("__cupbop_redux_sync", FunctionType::get(I32, {I32, I32, I32}, false));
  if (auto *Fn = dyn_cast<Function>(H.getCallee())) Fn->addFnAttr(Attribute::Convergent);
  static const char *ops[] = {"add", "umin", "umax", "min", "max", "and", "or", "xor"};
  for (CallInst *CI : calls) {
    StringRef n = CI->getCalledFunction()->getName().drop_front(strlen("llvm.nvvm.redux.sync."));
    int op = -1;
    for (int i = 0; i < 8; ++i) if (n == ops[i]) op = i;
    if (op < 0 || CI->arg_size() != 2) {
      fprintf(stderr, "error: unsupported %s\n", CI->getCalledFunction()->getName().str().c_str());
      exit(1);
    }
    IRBuilder<> B(CI);
    CallInst *R = B.CreateCall(H, {CI->getArgOperand(0), CI->getArgOperand(1), ConstantInt::get(I32, op)});
    R->addFnAttr(Attribute::Convergent);
    CI->replaceAllUsesWith(R);
    CI->eraseFromParent();
  }
  fprintf(stderr, "[CuPBoP] redux.sync lowered: %zu\n", calls.size());
}

// llvm.bitreverse.i1(x) == x. InstCombine makes it from lifted predicate shuffling; the RISC-V back end cannot type-
// legalize it ("Do not know how to promote this operator!", CUTLASS 58_ada_fp8_gemm).
void fold_bitreverse_i1(Module *M) {
  std::vector<CallInst *> calls;
  for (auto &F : M->functions())
    for (auto &BB : F)
      for (auto &I : BB)
        if (auto *II = dyn_cast<IntrinsicInst>(&I))
          if (II->getIntrinsicID() == Intrinsic::bitreverse && II->getType()->isIntOrIntVectorTy(1)) calls.push_back(II);
  for (CallInst *CI : calls) { CI->replaceAllUsesWith(CI->getArgOperand(0)); CI->eraseFromParent(); }
}

// bitcast <N x i1> <-> iN (or another type of N bits) -> extract / insert element by element, element k as bit k (the
// little-endian layout of a vector of i1). Triton's NVIDIA back end writes the OR of the N booleans one thread holds as
// icmp ne (bitcast <N x i1> to iN), 0 (tl.any / tl.all, the _any_combine of Inductor's _safe_softmax); NVPTX selects it,
// the RISC-V back end of llvm-vortex goes through a stack slot and fails ("Cannot select: store ... trunc to v8i1").
// A module without such a bitcast is left as it is.
void scalarize_i1_vector_bitcasts(Module *M) {
  auto isI1Vec = [](Type *T) { auto *V = dyn_cast<FixedVectorType>(T); return V && V->getElementType()->isIntegerTy(1); };
  std::vector<BitCastInst *> casts;
  for (auto &F : M->functions())
    for (auto &BB : F)
      for (auto &I : BB)
        if (auto *C = dyn_cast<BitCastInst>(&I))
          if (isI1Vec(C->getSrcTy()) != isI1Vec(C->getDestTy())) casts.push_back(C);
  for (BitCastInst *C : casts) {
    IRBuilder<> B(C);
    Value *V = C->getOperand(0), *R;
    if (isI1Vec(C->getSrcTy())) {
      const unsigned n = cast<FixedVectorType>(C->getSrcTy())->getNumElements();
      IntegerType *IT = B.getIntNTy(n);
      Value *X = ConstantInt::get(IT, 0);
      for (unsigned k = 0; k < n; ++k) {
        Value *E = B.CreateZExt(B.CreateExtractElement(V, k), IT);
        X = B.CreateOr(X, k ? B.CreateShl(E, k) : E);
      }
      R = C->getDestTy() == IT ? X : B.CreateBitCast(X, C->getDestTy());
    } else {
      auto *DT = cast<FixedVectorType>(C->getDestTy());
      const unsigned n = DT->getNumElements();
      IntegerType *IT = B.getIntNTy(n);
      Value *X = V->getType() == IT ? V : B.CreateBitCast(V, IT);
      R = PoisonValue::get(DT);
      for (unsigned k = 0; k < n; ++k) R = B.CreateInsertElement(R, B.CreateTrunc(k ? B.CreateLShr(X, k) : X, B.getInt1Ty()), k);
    }
    C->replaceAllUsesWith(R);
    C->eraseFromParent();
  }
  if (!casts.empty()) fprintf(stderr, "[CuPBoP] i1 vector bitcasts scalarized: %zu\n", casts.size());
}

// llvm.nvvm.read.ptx.sreg.lanemask.{eq,le,lt,ge,gt} -> masks of llvm.nvvm.read.ptx.sreg.laneid (lowered later with
// the other special registers). Left in place they reach the RISC-V back end, which crashed in
// lowerGetVectorLength on the unknown intrinsic id (CUTLASS 41_fused_multi_head_attention_backward).
void lower_lanemask(Module *M) {
  std::vector<CallInst *> calls;
  for (auto &F : M->functions())
    for (auto &BB : F)
      for (auto &I : BB)
        if (auto *CI = dyn_cast<CallInst>(&I))
          if (Function *Fn = CI->getCalledFunction())
            if (Fn->getName().starts_with("llvm.nvvm.read.ptx.sreg.lanemask.")) calls.push_back(CI);
  if (calls.empty()) return;
  Type *I32 = Type::getInt32Ty(M->getContext());
  FunctionCallee Lane = M->getOrInsertFunction("llvm.nvvm.read.ptx.sreg.laneid", FunctionType::get(I32, false));
  for (CallInst *CI : calls) {
    StringRef k = CI->getCalledFunction()->getName().drop_front(strlen("llvm.nvvm.read.ptx.sreg.lanemask."));
    IRBuilder<> B(CI);
    Value *L = B.CreateCall(Lane);
    Value *Bit = B.CreateShl(ConstantInt::get(I32, 1), L);              // 1 << lane
    Value *R;
    if (k == "eq") R = Bit;
    else if (k == "lt") R = B.CreateSub(Bit, ConstantInt::get(I32, 1));
    else if (k == "le") R = B.CreateOr(B.CreateSub(Bit, ConstantInt::get(I32, 1)), Bit);
    else if (k == "gt") R = B.CreateNot(B.CreateOr(B.CreateSub(Bit, ConstantInt::get(I32, 1)), Bit));
    else if (k == "ge") R = B.CreateNot(B.CreateSub(Bit, ConstantInt::get(I32, 1)));
    else { fprintf(stderr, "error: unsupported %s\n", CI->getCalledFunction()->getName().str().c_str()); exit(1); }
    CI->replaceAllUsesWith(R);
    CI->eraseFromParent();
  }
}

// C plan (2026-10-29): CuLifter copies every kernel parameter into a per-thread byte buffer at the entry (`param_local`,
// `vx_params`: a store of each parameter at its constant-bank offset) and reads the parameters back with loads at
// constant offsets (LDC). Every thread holds the same bytes, but the buffer is an alloca: one copy per hardware thread
// in every schedule (cuDNN's tensor descriptors: 340 byte loads + byte stores at the entry, the loaded bytes spilled),
// and under the core mapping one more per logical-warp slot (insert_warp_loop replicates an alloca whose stores it
// cannot prove uniform, 805137e then makes the entry region a warp loop so that every slot's copy is written).
// Each load whose bytes lie inside one parameter's copy reads the parameter instead:
//   - a parameter passed in launch slots (pass_wide_kernel_args_by_slot, "cupbop-arg-slots"): a load of the same type
//     from the slots, i.e. from the kernel-argument buffer (read only, not written while the kernel runs);
//   - a scalar parameter: its bits (lshr + trunc, then bitcast / inttoptr to the loaded type).
// The copies and the alloca go when no load of it is left. Conditions, otherwise the alloca is left alone: it is a
// static alloca of the entry block; every use is reached through constant-offset GEPs / bitcasts and is a simple load,
// a simple store into it or a lifetime marker (no escaping pointer, call, memcpy, variable index); every store is in
// the entry block and stores a kernel argument or a load (in the entry block, from the argument pointer itself) of a
// slots argument; the stored ranges do not overlap. A load that is in the entry block before its covering store, that
// is not inside one store's range (uninitialised bytes), or whose type is not an integer / floating-point / pointer
// keeps reading the alloca (the copies stay then). Only byte-array allocas ([N x i8], the lifter's buffers) are
// considered: the typed per-argument spill slots of CUDA-source kernels (clang -O0) are left to the translator's -O3,
// so the CI examples keep their code. Runs before every schedule-specific pass; the warp-loop pass then finds
// nothing to replicate.
// By default only the core mapping (schedule 1) is rewritten: in the 1:1 schedule a few kernels lose the
// shrink-wrapped prologue and get slower (ctx_c README), so the 1:1 and flat schedules keep the 11770fc code.
// CUPBOP_PARAM_FORWARD=all (or 1): every schedule; CUPBOP_PARAM_FORWARD=0 or CUPBOP_UNIFORM_NOREPL=0: off.
// CUPBOP_PARAM_FORWARD_WHY=1: decisions.
// 2026-12-04: a parameter block whose size is a multiple of 64 bytes is typed [k x <8 x i64>] by CuLifter (cuBLASLt CUTLASS relu kernels: 448 B, k = 7; int8out: 384 B,
// k = 6). The lift optimisation's instcombine (-instcombine-maxarray-size=16) unpacks the one store of such an argument into k stores of `extractvalue` pieces, which
// were refused as "stored value is not a parameter": the buffer stayed, SROA made 64-byte vectors of it and the relu kernel's frame was 10,688 B per thread, on a
// software stack (2,304 B once forwarded). The pieces of one load of the slots are now joined into the one source that the aggregate store gives, when they are the whole
// block: element i at i x 64 bytes from the first, each once. Anything else is refused as before. In a lifted module (is_lifted_module) every parameter buffer that stays
// is reported with the reason, without CUPBOP_PARAM_FORWARD_WHY; other modules print what they printed.
// smallest value V can take, unsigned, as far as flags, masks and constants prove it (0 = nothing proved)
static uint64_t param_min(Value *V, unsigned d = 0) {
  if (auto *C = dyn_cast<ConstantInt>(V)) return C->getZExtValue();
  if (d > 8) return 0;
  if (auto *Z = dyn_cast<ZExtInst>(V)) return param_min(Z->getOperand(0), d + 1);
  if (auto *Se = dyn_cast<SelectInst>(V)) return std::min(param_min(Se->getTrueValue(), d + 1), param_min(Se->getFalseValue(), d + 1));
  if (auto *B = dyn_cast<BinaryOperator>(V)) {
    const uint64_t a = param_min(B->getOperand(0), d + 1), b = param_min(B->getOperand(1), d + 1);
    if (B->getOpcode() == Instruction::Or) return std::max(a, b);   // or never clears a bit
    if (B->getOpcode() == Instruction::Add && B->hasNoUnsignedWrap()) return a + b;
    if (B->getOpcode() == Instruction::Add) {   // no flag: x + C does not wrap when the known zero bits of x keep it below 2^w - C
      auto *C = dyn_cast<ConstantInt>(B->getOperand(1));
      if (C) { KnownBits K = computeKnownBits(B->getOperand(0), B->getModule()->getDataLayout()); APInt mx = K.getMaxValue(); bool ov = false; (void)mx.uadd_ov(C->getValue(), ov); if (!ov) return K.getMinValue().getZExtValue() + C->getZExtValue(); }
    }
  }
  return 0;
}
// CUPBOP_PARAM_DYN (p3 proposal, default 0): 1 = forward run-time indices when the range is proved, else keep the buffer; 2 = also when it is not: the index is clamped into the block.
// Clamping changes nothing in range. Out of range the source reads bytes nothing ever wrote (the block is the only store), so any value is a refinement, and the read stays in the block.
static int param_dyn_mode() {
  static const int m = [] { const char *e = std::getenv("CUPBOP_PARAM_DYN"); return e ? std::atoi(e) : 0; }();
  return m;
}
static bool param_dyn_on() { return param_dyn_mode() != 0; }
static bool param_span_on() {
  static const bool on = [] { const char *e = std::getenv("CUPBOP_PARAM_SPAN"); return e && std::atoi(e) != 0; }();
  return on;
}

void forward_param_buffer_copies(Module *M) {
  auto off_env = [](const char *n) { const char *e = std::getenv(n); return e && std::string(e) == "0"; };
  if (off_env("CUPBOP_UNIFORM_NOREPL") || off_env("CUPBOP_PARAM_FORWARD")) return;
  const char *mode = std::getenv("CUPBOP_PARAM_FORWARD");
  if (!mode || std::string(mode) == "s1") {   // default: core mapping only
    const char *sf = std::getenv("VORTEX_SCHEDULE_FLAG");
    if (!sf || std::atoi(sf) != 1) return;
  }
  const bool why = std::getenv("CUPBOP_PARAM_FORWARD_WHY") != nullptr;
  const bool lifted = is_lifted_module(M);   // asked before any buffer goes: param_local is one of the marks of a lifted module
  const DataLayout &DL = M->getDataLayout();
  LLVMContext &C = M->getContext();
  unsigned n_fwd = 0, n_kept = 0, n_removed = 0, n_partial = 0, n_skipped = 0;
  for (Function &F : *M) {
    if (F.isDeclaration() || !isKernelFunction(M, &F)) continue;
    BasicBlock &Entry = F.getEntryBlock();
    std::vector<AllocaInst *> allocas;
    for (Instruction &I : Entry)
      if (auto *A = dyn_cast<AllocaInst>(&I))
        if (A->isStaticAlloca() && A->getAllocatedType()->isArrayTy() &&
            A->getAllocatedType()->getArrayElementType()->isIntegerTy(8))
          allocas.push_back(A);   // byte buffers only: not clang -O0's per-argument spill slots of CUDA-source kernels
    for (AllocaInst *AI : allocas) {
      struct Src { int64_t off, size; StoreInst *S; Argument *slots; Value *scalar; };
      struct Piece { int64_t off; StoreInst *S; ExtractValueInst *EV; };   // one element of an unpacked [k x T] slots parameter
      std::vector<Src> srcs;
      std::vector<Piece> pieces;
      std::vector<std::pair<LoadInst *, int64_t>> loads;
      std::vector<Instruction *> markers;
      std::vector<GetElementPtrInst *> dyn;   // CUPBOP_PARAM_DYN: GEPs with a run-time index into the buffer, all their users plain loads
      std::set<GetElementPtrInst *> clampLo, clampHi;
      std::string bad;
      std::vector<std::pair<Value *, int64_t>> work{{AI, 0}};
      while (!work.empty() && bad.empty()) {
        auto [V, base] = work.back();
        work.pop_back();
        for (User *U : V->users()) {
          if (auto *G = dyn_cast<GEPOperator>(U)) {
            APInt off(DL.getIndexTypeSizeInBits(G->getType()), 0);
            if (!isa<Instruction>(G) || !G->accumulateConstantOffset(DL, off)) {
              auto *GI = dyn_cast<GetElementPtrInst>(U);
              bool plain = param_dyn_on() && GI && base == 0 && V == AI && GI->getNumIndices() == 2 && GI->getSourceElementType() == AI->getAllocatedType() && isa<ConstantInt>(GI->getOperand(1)) && cast<ConstantInt>(GI->getOperand(1))->isZero();
              if (plain) for (User *GU : GI->users()) { auto *L2 = dyn_cast<LoadInst>(GU); if (!L2 || !L2->isSimple()) plain = false; }
              if (plain) { dyn.push_back(GI); continue; }   // the proof comes below, when the block's offset is known
              bad = "non-constant GEP"; break;
            }
            work.push_back({G, base + off.getSExtValue()});
          } else if (isa<BitCastInst>(U) || isa<AddrSpaceCastInst>(U)) {
            work.push_back({U, base});
          } else if (auto *L = dyn_cast<LoadInst>(U)) {
            if (!L->isSimple()) { bad = "volatile/atomic load"; break; }
            loads.push_back({L, base});
          } else if (auto *S = dyn_cast<StoreInst>(U)) {
            if (S->getValueOperand() == V) { bad = "address stored"; break; }
            if (!S->isSimple()) { bad = "volatile/atomic store"; break; }
            if (S->getParent() != &Entry) { bad = "store outside the entry block"; break; }
            Value *X = S->getValueOperand();
            Src s{base, (int64_t)DL.getTypeStoreSize(X->getType()), S, nullptr, nullptr};
            if (auto *A = dyn_cast<Argument>(X)) {
              Type *T = A->getType();
              if (!(T->isIntegerTy() || T->isFloatingPointTy() || T->isPointerTy()) || s.size > 8) {
                bad = "stored argument of an unhandled type"; break;
              }
              s.scalar = A;
            } else if (auto *LS = dyn_cast<LoadInst>(X)) {
              auto *A = dyn_cast<Argument>(LS->getPointerOperand());
              if (!A || !LS->isSimple() || LS->getParent() != &Entry ||
                  !F.getAttributes().hasParamAttr(A->getArgNo(), "cupbop-arg-slots")) { bad = "stored value is not a parameter"; break; }
              s.slots = A;
            } else if (auto *EV = dyn_cast<ExtractValueInst>(X)) {
              // one element of a slots parameter that is an array (the unpacked store of [k x <8 x i64>]): collected, joined into one source below
              auto *LS = dyn_cast<LoadInst>(EV->getAggregateOperand());
              auto *A = LS ? dyn_cast<Argument>(LS->getPointerOperand()) : nullptr;
              if (!A || !LS->isSimple() || LS->getParent() != &Entry || !LS->getType()->isArrayTy() || EV->getNumIndices() != 1 ||
                  !F.getAttributes().hasParamAttr(A->getArgNo(), "cupbop-arg-slots")) { bad = "stored value is not a parameter"; break; }
              pieces.push_back({base, S, EV});
            } else { bad = "stored value is not a parameter"; break; }
            if (s.slots || s.scalar) srcs.push_back(s);
          } else if (auto *II = dyn_cast<IntrinsicInst>(U)) {
            if (!II->isLifetimeStartOrEnd()) { bad = "intrinsic use"; break; }
            markers.push_back(II);
          } else { bad = "other use"; break; }
          if (base < 0) { bad = "negative offset"; break; }
        }
      }
      // The unpacked block: k pieces of one load of the slots, element i stored at i x (element size) from element 0, each once and without padding, are the bytes the
      // aggregate store wrote. One source then, exactly that store's, so that everything below (the run-time index too, which needs one source) is unchanged. Its S is
      // the last of the k stores: a load of the entry block reads the slots only when every piece was stored before it.
      if (bad.empty() && !pieces.empty()) {
        std::sort(pieces.begin(), pieces.end(), [](const Piece &a, const Piece &b) { return a.off < b.off; });
        for (size_t i = 0; i < pieces.size();) {
          auto *LS = cast<LoadInst>(pieces[i].EV->getAggregateOperand());
          auto *AT = cast<ArrayType>(LS->getType());
          const uint64_t n = AT->getNumElements(), es = DL.getTypeAllocSize(AT->getElementType());
          bool ok = es > 0 && DL.getTypeStoreSize(AT->getElementType()) == es && i + n <= pieces.size();
          StoreInst *last = pieces[i].S;
          for (uint64_t k = 0; ok && k < n; ++k) {
            const Piece &p = pieces[i + k];
            ok = p.EV->getAggregateOperand() == LS && p.EV->getIndices()[0] == k && p.off == pieces[i].off + (int64_t)(k * es);
            if (ok && last->comesBefore(p.S)) last = p.S;
          }
          if (!ok) { bad = "parameter stored in pieces that are not the whole block"; break; }
          srcs.push_back({pieces[i].off, (int64_t)(n * es), last, cast<Argument>(LS->getPointerOperand()), nullptr});
          i += n;
        }
      }
      if (bad.empty() && srcs.empty()) bad = "no parameter stored";
      if (bad.empty() && !dyn.empty() && !(srcs.size() == 1 && srcs[0].slots)) bad = "run-time index, not one parameter block";
      // Range proof: the index stays inside [B, B + N). Lower end from flags and constants (param_min). Upper end: the GEP is inbounds in an alloca that ends where the block ends, so a
      // load past the end is undefined in the source program; the new GEP is not inbounds. Not proved: nothing changes.
      if (bad.empty()) for (GetElementPtrInst *GI : dyn) {
        const uint64_t lo = param_min(GI->getOperand(2)), sz = DL.getTypeAllocSize(AI->getAllocatedType());
        if (lo < (uint64_t)srcs[0].off) { if (param_dyn_mode() != 2) { bad = "run-time index, lower bound not proved"; break; } clampLo.insert(GI); }
        if (!GI->isInBounds() || sz != (uint64_t)(srcs[0].off + srcs[0].size)) { if (param_dyn_mode() != 2) { bad = "run-time index, upper bound not proved"; break; } clampHi.insert(GI); }
      }
      if (bad.empty()) {
        std::sort(srcs.begin(), srcs.end(), [](const Src &a, const Src &b) { return a.off < b.off; });
        for (size_t i = 1; i < srcs.size(); ++i)
          if (srcs[i].off < srcs[i - 1].off + srcs[i - 1].size) { bad = "overlapping stores"; break; }
      }
      if (!bad.empty()) {
        // a lifted module's parameter buffer that stays is a copy in every thread's frame (as vectors: most of the relu frame): always said, with the reason
        const bool say = why || (lifted && (!srcs.empty() || !pieces.empty() || AI->getName() == "param_local"));
        if (!srcs.empty() || say) {   // report buffers that looked like parameter copies
          n_skipped++;
          if (say) fprintf(stderr, "[param-fwd] %s: %s kept (%s)\n", F.getName().str().c_str(), AI->getName().str().c_str(), bad.c_str());
        }
        continue;
      }
      unsigned fwd = 0, kept = 0;
      for (GetElementPtrInst *GI : dyn) {   // the only initialised bytes are the block's: the same offset in the block, read in place
        IRBuilder<> B(GI);
        Value *i = B.CreateSExtOrTrunc(GI->getOperand(2), Type::getInt64Ty(C));
        if (clampLo.count(GI)) i = B.CreateBinaryIntrinsic(Intrinsic::umax, i, B.getInt64(srcs[0].off));
        if (clampHi.count(GI)) { uint64_t ls = 1; for (User *GU : GI->users()) ls = std::max<uint64_t>(ls, DL.getTypeStoreSize(GU->getType())); i = B.CreateBinaryIntrinsic(Intrinsic::umin, i, B.getInt64(srcs[0].off + srcs[0].size - ls)); }
        i = B.CreateSub(i, B.getInt64(srcs[0].off));
        Value *P = B.CreateGEP(Type::getInt8Ty(C), srcs[0].slots, i, GI->getName() + ".arg");
        GI->replaceAllUsesWith(P); GI->eraseFromParent(); fwd++;
      }
      for (auto [L, off] : loads) {
        const int64_t size = (int64_t)DL.getTypeStoreSize(L->getType());
        const Src *s = nullptr;
        for (const Src &x : srcs)
          if (off >= x.off && off + size <= x.off + x.size) { s = &x; break; }
        Type *LT = L->getType();
        const bool type_ok = LT->isIntegerTy() || LT->isFloatingPointTy() || LT->isPointerTy();
        // CUPBOP_PARAM_SPAN=1 (default 0): one wide load over several scalar parameters (SASS LDC.64 of two ints): the
        // bits of each parameter, little-endian. Every byte of the load must lie in a stored scalar; the buffer then goes.
        if (!s && type_ok && param_span_on() && size <= 8 && DL.isLittleEndian() && DL.getTypeSizeInBits(LT) == (uint64_t)size * 8) {
          std::vector<const Src *> parts;
          int64_t at = off;
          bool ok = true;
          while (at < off + size && ok) {
            const Src *p = nullptr;
            for (const Src &x : srcs)
              if (at >= x.off && at < x.off + x.size) { p = &x; break; }
            ok = p && p->scalar && !(L->getParent() == &Entry && !p->S->comesBefore(L));
            if (ok) { parts.push_back(p); at = p->off + p->size; }
          }
          if (ok) {
            IRBuilder<> B(L);
            Type *WI = IntegerType::get(C, size * 8);
            Value *R = ConstantInt::get(WI, 0);
            for (const Src *p : parts) {
              Value *X = p->scalar;
              Type *XT = X->getType();
              const unsigned xb = DL.getTypeSizeInBits(XT);
              Type *XI = IntegerType::get(C, xb);
              if (XT->isPointerTy()) X = B.CreatePtrToInt(X, XI);
              else if (!XT->isIntegerTy()) X = B.CreateBitCast(X, XI);
              const int64_t lo = std::max(p->off, off), hi = std::min(p->off + p->size, off + size);   // bytes this part gives
              if (lo > p->off) X = B.CreateLShr(X, (uint64_t)(lo - p->off) * 8);
              if ((hi - lo) * 8 < (int64_t)xb) X = B.CreateTrunc(X, IntegerType::get(C, (hi - lo) * 8));
              X = B.CreateZExtOrTrunc(X, WI);
              if (lo > off) X = B.CreateShl(X, (uint64_t)(lo - off) * 8);
              R = B.CreateOr(R, X);
            }
            if (LT->isPointerTy()) R = B.CreateIntToPtr(R, LT);
            else if (!LT->isIntegerTy()) R = B.CreateBitCast(R, LT);
            L->replaceAllUsesWith(R);
            L->eraseFromParent();
            fwd++;
            continue;
          }
        }
        if (!s || !type_ok || (L->getParent() == &Entry && !s->S->comesBefore(L)) ||
            (s->scalar && DL.getTypeSizeInBits(LT) != (uint64_t)size * 8)) {
          kept++;
          if (why) fprintf(stderr, "[param-fwd] %s: %s load at %lld (%lld bytes) kept (%s)\n", F.getName().str().c_str(),
                           AI->getName().str().c_str(), (long long)off, (long long)size,
                           !s ? "not inside one parameter" : !type_ok ? "type" : "before its store / size");
          continue;
        }
        IRBuilder<> B(L);
        const int64_t d = off - s->off;
        Value *R;
        if (s->slots) {
          Value *P = d ? B.CreateConstInBoundsGEP1_64(Type::getInt8Ty(C), s->slots, d) : (Value *)s->slots;
          LoadInst *NL = B.CreateAlignedLoad(LT, P, commonAlignment(Align(8), d), L->getName() + ".arg");
          R = NL;
        } else {
          Value *X = s->scalar;
          Type *XT = X->getType();
          const unsigned xb = DL.getTypeSizeInBits(XT);
          Type *XI = IntegerType::get(C, xb);
          if (XT->isPointerTy()) X = B.CreatePtrToInt(X, XI);
          else if (!XT->isIntegerTy()) X = B.CreateBitCast(X, XI);
          if (d) X = B.CreateLShr(X, (uint64_t)d * 8);
          Type *LI = IntegerType::get(C, size * 8);
          if (size * 8 < (int64_t)xb) X = B.CreateTrunc(X, LI);
          if (LT->isPointerTy()) X = B.CreateIntToPtr(X, LT);
          else if (!LT->isIntegerTy()) X = B.CreateBitCast(X, LT);
          R = X;
        }
        L->replaceAllUsesWith(R);
        L->eraseFromParent();
        fwd++;
      }
      n_fwd += fwd;
      n_kept += kept;
      if (kept) {
        n_partial++;
        fprintf(stderr, "[param-fwd] %s: %s: %u loads read the parameters directly, %u still read the buffer\n",
                F.getName().str().c_str(), AI->getName().str().c_str(), fwd, kept);
        continue;
      }
      // no load left: drop the copies, the address arithmetic and the alloca
      for (const Piece &p : pieces) {   // an unpacked block: the other k - 1 stores and their pieces (the last store is the source's S)
        bool is_src = false;
        for (const Src &x : srcs) is_src |= x.S == p.S;
        if (is_src) continue;
        p.S->eraseFromParent();
        if (p.EV->use_empty()) p.EV->eraseFromParent();
      }
      for (const Src &x : srcs) {
        Value *X = x.S->getValueOperand();
        x.S->eraseFromParent();
        if (auto *EV = dyn_cast<ExtractValueInst>(X)) {   // an unpacked block: the last piece, then the load of the slots
          X = EV->getAggregateOperand();
          if (EV->use_empty()) EV->eraseFromParent();
        }
        if (auto *LS = dyn_cast<LoadInst>(X))
          if (LS->use_empty()) LS->eraseFromParent();
      }
      for (Instruction *I : markers) I->eraseFromParent();
      std::vector<Instruction *> dead;
      std::function<void(Value *)> collect = [&](Value *V) {
        for (User *U : V->users()) collect(U);
        if (V != AI) dead.push_back(cast<Instruction>(V));
      };
      collect(AI);
      for (Instruction *I : dead) { if (I->use_empty()) I->eraseFromParent(); }
      if (AI->use_empty()) { AI->eraseFromParent(); n_removed++; }
      else { n_partial++; fprintf(stderr, "[param-fwd] %s: buffer has uses left after forwarding\n", F.getName().str().c_str()); }
      if (why || cupbop_debug())
        fprintf(stderr, "[param-fwd] %s: parameter buffer removed (%u loads read the parameters directly)\n",
                F.getName().str().c_str(), fwd);
    }
  }
  if (n_fwd || n_skipped || n_partial)
    fprintf(stderr, "[CuPBoP] parameter buffers: %u removed, %u partly forwarded, %u kept; %u loads read the parameters "
                    "directly, %u read a buffer\n", n_removed, n_partial, n_skipped, n_fwd, n_kept);
}

// CUPBOP_LIFT_SCALARIZE=1 (default 0, 2026-12-04): the vector loads that the translator's -O3 leaves in a lifted module -> scalar loads. CuLifter lifts LDG.128 as
// `load <4 x i32>` + extractelement. Where only the 32-bit lanes are read, -O3 makes scalar loads of it by itself (the fp32-output kernels end without any vector). Where
// instcombine reads the 16-bit halves through `bitcast <4 x i32> ... to <8 x i16>` the vector stays: the fp16-output epilogues of the cuBLASLt CUTLASS kernels, 2 such
// loads in gelu 64x64 and 4 in relu 64x64. With +xvortex the back end selects one LW per 32-bit lane anyway, but keeps the value in a register group (gprg4 / gprg8):
// 64-byte spill slots, 64-byte-aligned temporaries and a frame realigned to 64. LLVM's scalarizer<load-store> makes every lane a scalar load at its offset, with the
// alignment the offset allows; a 16-bit half is then an extractelement of `bitcast i32 to <2 x i16>`, which the -O3 of the kernel build folds to a shift.
// Run after performance_optimization (next to scalarize_i1_vector_bitcasts) and with no other pass, so that a module in which -O3 left no vector comes out byte for byte
// as without the switch (plain fp16, bf16), and a load that -O3 narrows better (LDG.64, `load <2 x i32>` -> one i64 load) is not split first. The pass takes every vector
// instruction of the module, also the wide ones SROA makes of a parameter buffer that was kept: not measured there.
// Lifted modules only: lift_scalarize_wanted has to be asked before forward_param_buffer_copies, which removes param_local, one of the marks of a lifted module.
bool lift_scalarize_wanted(Module *M) {
  const char *e = std::getenv("CUPBOP_LIFT_SCALARIZE");
  return e && std::atoi(e) != 0 && is_lifted_module(M);
}

void scalarize_lifted_vectors(Module *M) {
  auto vector_loads = [&] {
    unsigned n = 0;
    for (Function &F : *M)
      for (BasicBlock &BB : F)
        for (Instruction &I : BB) n += isa<LoadInst>(I) && I.getType()->isVectorTy();
    return n;
  };
  const unsigned before = vector_loads();
  PassBuilder PB;
  LoopAnalysisManager LAM; FunctionAnalysisManager FAM; CGSCCAnalysisManager CGAM; ModuleAnalysisManager MAM;
  PB.registerModuleAnalyses(MAM); PB.registerCGSCCAnalyses(CGAM); PB.registerFunctionAnalyses(FAM);
  PB.registerLoopAnalyses(LAM); PB.crossRegisterProxies(LAM, FAM, CGAM, MAM);
  ModulePassManager MPM;
  if (Error E = PB.parsePassPipeline(MPM, "function(scalarizer<load-store>)")) report_fatal_error(Twine("CUPBOP_LIFT_SCALARIZE: ") + toString(std::move(E)));
  MPM.run(*M, MAM);
  fprintf(stderr, "[CuPBoP] lifted vector loads scalarized (CUPBOP_LIFT_SCALARIZE): %u of %u\n", before - vector_loads(), before);
}

// CUPBOP_LIFT_FRAME (default 0, 2026-12-07): three late rewrites that shrink the stack frame of a lifted GEMM kernel, so that the per-thread stacks
// fit in local memory (CUPBOP_STACK_IN_LMEM) on a smaller machine. Value 1 = all three; a set of the letters R, P, E selects some of them.
// Why: a CUTLASS kernel keeps 32 accumulators per thread plus the addresses of a multi-stage copy pipeline; on Vortex (32 + 32 registers per thread) the
// frame is register spills. For the cuBLASLt 12.1 fp16 tile-64x64 kernel the peak is not in the K loop but in the block before it: 32 slots hold the constant 0
// that feeds the accumulator phis of the block after the loop on the edge that skips the loop, next to that block's own temporaries and to values that are
// needed only after the loop. The rewrites, in the order they are applied (K loop = the outermost loops that hold a TCU op; J = the first block behind the loop
// with two predecessors, X on the path out of the loop and Z on the path that skips it):
//   R  values defined before the loop and used only in blocks dominated by J, whose expression ends in loads from the kernel's parameter slots (read-only for
//      the whole launch), CSR reads without side effect (per-thread constants) and constants, are computed again at the top of J and the uses below J take the
//      copies. The copies are made opaque (volatile load, CSR read marked sideeffect), otherwise the -O3 of the kernel build merges them back.
//   P  two i64 phis of J that are 0 on the Z edge and are only ever OR-ed with each other below (the two halves of a packed accumulator word) become one phi:
//      the OR moves to the end of X.
//   E  the edge Z -> J gets its own block, held by an empty inline asm marked sideeffect, so that the constants of that edge are materialised there and not in Z.
// Measured on the prototype (text rewrites of the translator's output, 2026-12-04): frame 816 -> 496 bytes, bit-exact, 128x128x320 in 82,883 cycles with the
// stacks in 128 KB of local memory (84,395 with the 816-byte frame on 256 KB). Run last: every other pass has seen the module, and nothing after it re-optimises.
// Lifted modules only; like lift_scalarize_wanted, lift_frame_wanted has to be asked before forward_param_buffer_copies removes param_local.
bool lift_frame_wanted(Module *M) {
  const char *e = std::getenv("CUPBOP_LIFT_FRAME");
  return e && *e && std::strcmp(e, "0") != 0 && is_lifted_module(M);
}

static bool lift_frame_tensor_op(const Instruction &I) {
  auto *C = dyn_cast<CallInst>(&I);
  if (!C) return false;
  if (auto *IA = dyn_cast<InlineAsm>(C->getCalledOperand()))
    return StringRef(IA->getAsmString()).contains(".insn r") && StringRef(IA->getConstraintString()).contains("={f0}");
  if (const Function *F = C->getCalledFunction()) return F->getName().contains("__vx_wmma_mma") || F->getName().starts_with("lo.wmma");
  return false;
}

static const InlineAsm *lift_frame_pure_csr_read(const Instruction &I) {
  auto *C = dyn_cast<CallInst>(&I);
  if (!C) return nullptr;
  auto *IA = dyn_cast<InlineAsm>(C->getCalledOperand());
  return IA && !IA->hasSideEffects() && StringRef(IA->getAsmString()).starts_with("csrr") ? IA : nullptr;
}

void shrink_lifted_frame(Module *M) {
  std::string sel = std::getenv("CUPBOP_LIFT_FRAME") ? std::getenv("CUPBOP_LIFT_FRAME") : "";
  if (sel == "1") sel = "RPE";
  const bool doR = sel.find('R') != std::string::npos, doP = sel.find('P') != std::string::npos, doE = sel.find('E') != std::string::npos;
  LLVMContext &Ctx = M->getContext();
  for (Function &F : *M) {
    if (F.isDeclaration()) continue;
    SmallPtrSet<BasicBlock *, 8> tensor;
    for (BasicBlock &BB : F)
      for (Instruction &I : BB)
        if (lift_frame_tensor_op(I)) { tensor.insert(&BB); break; }
    if (tensor.empty()) continue;
    auto skip = [&](const char *why) { fprintf(stderr, "[CuPBoP] lifted frame (CUPBOP_LIFT_FRAME=%s): %s: left as it is (%s)\n", sel.c_str(), F.getName().str().c_str(), why); };
    DominatorTree DT(F);
    LoopInfo LI(DT);
    SmallPtrSet<BasicBlock *, 32> loop;
    for (BasicBlock *W : tensor)
      if (Loop *L = LI.getLoopFor(W)) {
        while (L->getParentLoop()) L = L->getParentLoop();
        for (BasicBlock *B : L->blocks()) loop.insert(B);
      }
    if (loop.empty()) { skip("no TCU op inside a loop"); continue; }
    // J: from the first loop exit in layout order, forward to the first block with two predecessors
    BasicBlock *J = nullptr;
    for (BasicBlock &B : F) {
      if (loop.count(&B)) continue;
      if (any_of(predecessors(&B), [&](BasicBlock *P) { return loop.count(P) != 0; })) { J = &B; break; }
    }
    while (J && pred_size(J) < 2 && succ_size(J)) J = *succ_begin(J);
    if (!J || pred_size(J) != 2) { skip("no block with two predecessors behind the K loop"); continue; }
    SmallPtrSet<BasicBlock *, 32> fromLoop(loop.begin(), loop.end());
    {
      SmallVector<BasicBlock *, 64> work(loop.begin(), loop.end());
      while (!work.empty()) {
        BasicBlock *B = work.pop_back_val();
        for (BasicBlock *S : successors(B)) if (fromLoop.insert(S).second) work.push_back(S);
      }
    }
    BasicBlock *X = nullptr, *Z = nullptr;
    for (BasicBlock *P : predecessors(J)) (fromLoop.count(P) ? X : Z) = P;
    if (!X || !Z || X == Z) { skip("the block behind the K loop has no edge that skips the loop"); continue; }
    SmallPtrSet<BasicBlock *, 32> D;   // blocks dominated by J, fixed before anything changes
    for (BasicBlock &B : F) if (DT.dominates(J, &B)) D.insert(&B);

    unsigned nValues = 0, nCloned = 0, nLoads = 0, nCsr = 0, nKept = 0, nPairs = 0;
    if (doR) {
      DenseMap<const Value *, bool> memo;
      std::function<bool(Value *)> pure, slotsPtr;
      slotsPtr = [&](Value *P) -> bool {
        if (auto *A = dyn_cast<Argument>(P)) return F.getAttributes().hasParamAttr(A->getArgNo(), "cupbop-arg-slots");
        if (auto *G = dyn_cast<GetElementPtrInst>(P)) return slotsPtr(G->getPointerOperand()) && all_of(G->indices(), [&](Use &U) { return pure(U.get()); });
        return false;
      };
      pure = [&](Value *V) -> bool {
        if (isa<Constant>(V) || isa<Argument>(V)) return true;
        auto *I = dyn_cast<Instruction>(V);
        if (!I) return false;
        auto it = memo.find(V);
        if (it != memo.end()) return it->second;
        memo[V] = false;   // a value that reaches itself (through a phi) is not recomputed
        bool r;
        if (isa<PHINode>(I) || I->isTerminator() || isa<StoreInst>(I) || isa<AllocaInst>(I) || isa<AtomicRMWInst>(I) || isa<AtomicCmpXchgInst>(I)) r = false;
        else if (auto *L = dyn_cast<LoadInst>(I)) r = !L->isVolatile() && !L->isAtomic() && slotsPtr(L->getPointerOperand());
        else if (auto *C = dyn_cast<CallBase>(I)) {
          r = false;
          if (lift_frame_pure_csr_read(*I)) r = all_of(C->args(), [&](Use &U) { return pure(U.get()); });
          else if (auto *II = dyn_cast<IntrinsicInst>(I))
            switch (II->getIntrinsicID()) {
            case Intrinsic::umin: case Intrinsic::umax: case Intrinsic::smin: case Intrinsic::smax: case Intrinsic::abs: case Intrinsic::fshl:
            case Intrinsic::fshr: case Intrinsic::ctpop: case Intrinsic::bswap: case Intrinsic::cttz: case Intrinsic::ctlz:
              r = all_of(II->args(), [&](Use &U) { return pure(U.get()); });
              break;
            default: break;
            }
        } else r = all_of(I->operands(), [&](Use &U) { return isa<BasicBlock>(U.get()) || pure(U.get()); });
        return memo[V] = r;
      };
      auto before = [&](Instruction *I) { return I && !D.count(I->getParent()) && !loop.count(I->getParent()); };   // defined before the loop
      SmallVector<Instruction *, 64> need;
      SmallPtrSet<Instruction *, 32> seen;
      for (BasicBlock &B : F) {
        if (!D.count(&B)) continue;
        for (Instruction &I : B) {
          if (&B == J && isa<PHINode>(I)) continue;   // the phis of J take their values on the edges, not below J
          for (Use &U : I.operands()) {
            auto *O = dyn_cast<Instruction>(U.get());
            if (!before(O)) continue;
            if (auto *PN = dyn_cast<PHINode>(&I); PN && !D.count(PN->getIncomingBlock(U))) continue;
            if (seen.insert(O).second) need.push_back(O);
          }
        }
      }
      DenseMap<Instruction *, Instruction *> copy;
      BasicBlock::iterator at = J->getFirstNonPHIIt();
      std::function<Value *(Value *)> remake = [&](Value *V) -> Value * {
        auto *I = dyn_cast<Instruction>(V);
        if (!before(I)) return V;
        auto it = copy.find(I);
        if (it != copy.end()) return it->second;
        Instruction *N = I->clone();
        for (Use &U : N->operands()) U.set(remake(U.get()));   // the operands' copies are inserted first
        N->insertBefore(at);
        if (I->hasName()) N->setName(I->getName() + ".rm");
        if (auto *L = dyn_cast<LoadInst>(N)) { L->setVolatile(true); ++nLoads; }
        else if (const InlineAsm *IA = lift_frame_pure_csr_read(*N)) {
          cast<CallInst>(N)->setCalledOperand(InlineAsm::get(IA->getFunctionType(), IA->getAsmString(), IA->getConstraintString(), /*hasSideEffects=*/true,
                                                              IA->isAlignStack(), IA->getDialect(), IA->canThrow()));
          ++nCsr;
        }
        ++nCloned;
        return copy[I] = N;
      };
      for (Instruction *V : need) {
        if (!pure(V)) { ++nKept; continue; }
        remake(V);
        ++nValues;
      }
      for (auto &KV : copy) {
        SmallVector<Use *, 8> uses;
        for (Use &U : KV.first->uses()) uses.push_back(&U);
        for (Use *U : uses) {
          auto *UI = dyn_cast<Instruction>(U->getUser());
          if (!UI || !D.count(UI->getParent())) continue;
          if (auto *PN = dyn_cast<PHINode>(UI)) {
            if (PN->getParent() == J || !D.count(PN->getIncomingBlock(*U))) continue;
          } else if (copy.count(UI) == 0 && UI->getParent() == J) {
            // an instruction of J itself: only those behind the copies may use them
            bool behind = false;
            for (auto It = at; It != J->end(); ++It) if (&*It == UI) { behind = true; break; }
            if (!behind) continue;
          }
          U->set(KV.second);
        }
      }
    }
    if (doP) {
      SmallVector<PHINode *, 64> zero;   // i64 phis of J that are 0 when the loop was skipped
      for (PHINode &PN : J->phis()) {
        if (!PN.getType()->isIntegerTy(64) || PN.getNumIncomingValues() != 2) continue;
        auto *C = dyn_cast<ConstantInt>(PN.getIncomingValueForBlock(Z));
        if (C && C->isZero()) zero.push_back(&PN);
      }
      DenseMap<PHINode *, PHINode *> partner;
      for (PHINode *P : zero) {
        PHINode *Q = nullptr;
        bool ok = !P->use_empty();
        for (User *U : P->users()) {
          auto *O = dyn_cast<BinaryOperator>(U);
          if (!O || O->getOpcode() != Instruction::Or) { ok = false; break; }
          auto *Other = dyn_cast<PHINode>(O->getOperand(0) == P ? O->getOperand(1) : O->getOperand(0));
          if (!Other || Other == P || !is_contained(zero, Other) || (Q && Q != Other)) { ok = false; break; }
          Q = Other;
        }
        if (ok && Q) partner[P] = Q;
      }
      for (PHINode *P : zero) {
        auto it = partner.find(P);
        if (it == partner.end()) continue;
        PHINode *Q = it->second;
        auto back = partner.find(Q);
        if (back == partner.end() || back->second != P) continue;
        partner.erase(Q);   // each pair once
        SmallVector<BinaryOperator *, 4> ors;
        bool disjoint = true;
        for (User *U : P->users()) { auto *O = cast<BinaryOperator>(U); ors.push_back(O); disjoint &= cast<PossiblyDisjointInst>(O)->isDisjoint(); }
        IRBuilder<> B(X->getTerminator());
        Value *Packed = B.CreateOr(P->getIncomingValueForBlock(X), Q->getIncomingValueForBlock(X), "lf.pk");
        if (auto *PD = dyn_cast<PossiblyDisjointInst>(Packed)) PD->setIsDisjoint(disjoint);
        PHINode *N = PHINode::Create(P->getType(), 2, "lf.pkphi", P->getIterator());
        N->addIncoming(ConstantInt::get(P->getType(), 0), Z);
        N->addIncoming(Packed, X);
        for (BinaryOperator *O : ors) { O->replaceAllUsesWith(N); O->eraseFromParent(); }
        P->eraseFromParent();
        Q->eraseFromParent();
        ++nPairs;
      }
    }
    bool edge = false;
    if (doE && count(successors(Z), J) == 1) {
      BasicBlock *E = BasicBlock::Create(Ctx, Z->getName() + ".edge." + J->getName(), &F);
      IRBuilder<> B(E);
      B.CreateCall(InlineAsm::get(FunctionType::get(Type::getVoidTy(Ctx), false), "", "", /*hasSideEffects=*/true))->setTailCall();
      B.CreateBr(J);
      Z->getTerminator()->replaceSuccessorWith(J, E);
      J->replacePhiUsesWith(Z, E);
      edge = true;
    }
    fprintf(stderr, "[CuPBoP] lifted frame (CUPBOP_LIFT_FRAME=%s): %s: join %s; R: %u values recomputed behind the K loop (%u instructions: %u parameter loads, "
                    "%u CSR reads), %u kept; P: %u accumulator pairs packed; E: %s\n", sel.c_str(), F.getName().str().c_str(), J->getName().str().c_str(),
            nValues, nCloned, nLoads, nCsr, nKept, nPairs, edge ? "edge block added" : "no edge block");
  }
}
