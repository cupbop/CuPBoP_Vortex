// lodot.cpp (2026-12-02): lo-dot, a tl.dot that Triton lowers with FMAs (fp32 IEEE and every dot that does not reach the TCU) in
// register-sized groups. Measurements: experiments/cc27/fp32dot (prototype scripts/fmagroup.py, the same rewrite on the IR text).
//
// Triton's FMA lowering (FMADotUtility) loads all of a thread's operands of one k step of the dot from shared memory first, then
// computes each accumulator's chain acc = fmuladd(a[m][k], b[k][n], acc) over all k, one accumulator after the other. That order
// reaches the RISC-V instruction selector as it is: the 64x64x32 tile of 4 warps keeps 384 operands and 32 accumulators live against
// 32 float registers, and 384 hoisted shared-memory addresses against the integer ones, and spills them (4.0 instructions per FMA in
// the loop where a hand-written kernel takes 1.9).
//
// The rewrite of a basic block (all conditions must hold, else the block is left as it is):
//  1. chains: fmuladd/fma on float whose accumulator is the previous fmuladd of the block, each link used once (by the next one);
//  2. operand loads: simple loads of float from addrspace(3) whose only users are those calls, as multiplicands;
//  3. legality: from the first operand load to the last call nothing writes memory or has side effects, so a load can move down to
//     its first use and be issued again for a later group: the shared memory it reads does not change in between. The order of
//     each chain is kept (no reassociation), so the results are bit-identical;
//  4. profitability: the accumulators and operands of one k step take more float registers than a register-sized group can hold
//     (see Shape below); otherwise the block already fits and the rewrite only costs (experiments/cc27/fp32dot KB trial);
//  5. the chains form a grid (rows: same multiplicand A sequence, columns: same B sequence); groups of gr x gc chains with
//     gr*gc + gr + gc <= LO_DOT_REGS (26 of the 32 float registers), the shape with the fewest loads per FMA;
//  6. new order: per group, k outer and the group's chains inner, each operand loaded right before its first use in the group and
//     issued again (a clone) in a later group that uses it. The loads are made volatile: otherwise GVN forwards a reissued load to the
//     first one (the value then lives across the groups) and the machine scheduler clusters loads of adjacent words at the first of
//     them; a volatile load is neither forwarded nor moved across another, and is still one flw;
//  7. operand addresses: base + constant; a constant beyond the 12-bit immediate takes a pointer of its own, hoisted out of the loop
//     and spilled. As lo-saddr (lopass.cpp) for mma kernels: one window base per 4000 bytes through ptrtoint/add/inttoptr, which
//     instcombine does not fold back, and each address an immediate offset from its window base.
// A module with a rewritten block leaves the file .cupbop-lo-dot in the working directory: examples/v3_cell.mk then compiles that
// kernel with -misched-prera-direction=bottomup (the default bidirectional pre-RA machine scheduler interleaves the groups again).
// Off: LO_DOT=0, or CUPBOP_TRITON_SKIP=lo-dot (lift_opt_driver.cpp). LO_DEBUG=1 prints each block's decision.
// Co-Authored-By: Claude Fable 5.2 <noreply@anthropic.com>
// Co-Authored-By: Claude Opus 5.5 <noreply@anthropic.com>
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/IntrinsicInst.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/PassManager.h"
#include "llvm/Passes/PassBuilder.h"
#include "llvm/Support/raw_ostream.h"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <vector>
using namespace llvm;

namespace {
int envI(const char *n, int d) { const char *e = getenv(n); return e && *e ? atoi(e) : d; }

CallInst *asFma(Value *V) {
  auto *C = dyn_cast<CallInst>(V);
  if (!C || !C->getType()->isFloatTy()) return nullptr;
  Function *F = C->getCalledFunction();
  if (!F) return nullptr;
  const Intrinsic::ID id = F->getIntrinsicID();
  return id == Intrinsic::fmuladd || id == Intrinsic::fma ? C : nullptr;
}

struct Stats { unsigned blocks = 0, groups = 0, clones = 0, windows = 0; };

// The rewrite of one block; false: left as it is (why, for LO_DEBUG)
bool rewriteBlock(BasicBlock &B, const DataLayout &DL, Stats &st, std::string &why) {
  const unsigned regs = envI("LO_DOT_REGS", 26), minN = envI("LO_DOT_MIN", 64);
  DenseMap<Instruction *, unsigned> pos;
  unsigned p = 0;
  for (Instruction &I : B) pos[&I] = p++;
  SmallVector<CallInst *, 256> fm;
  DenseSet<CallInst *> fms;
  for (Instruction &I : B) if (CallInst *C = asFma(&I)) { fm.push_back(C); fms.insert(C); }
  if (fm.size() < minN) { why = "few calls"; return false; }
  // 1. chains
  DenseMap<CallInst *, CallInst *> child;
  for (CallInst *f : fm) if (CallInst *a = asFma(f->getArgOperand(2)); a && fms.count(a)) {
    if (child.count(a)) { why = "an accumulator feeds two calls"; return false; }
    child[a] = f;
  }
  std::vector<std::vector<CallInst *>> chains;
  for (CallInst *f : fm) {
    CallInst *a = asFma(f->getArgOperand(2));
    if (a && fms.count(a)) continue;
    chains.emplace_back();
    for (CallInst *c = f;; c = child[c]) { chains.back().push_back(c); if (!child.count(c)) break; }
  }
  size_t links = 0;
  for (auto &c : chains) {
    links += c.size();
    for (size_t i = 0; i + 1 < c.size(); ++i) if (!c[i]->hasOneUse()) { why = "an inner link has other users"; return false; }
    for (CallInst *f : c) if (asFma(f->getArgOperand(0)) == f || asFma(f->getArgOperand(1)) == f) { why = "self use"; return false; }
  }
  if (links != fm.size()) { why = "calls outside the chains"; return false; }
  // 2. operand loads
  DenseSet<LoadInst *> ops;
  for (Instruction &I : B) {
    auto *L = dyn_cast<LoadInst>(&I);
    if (!L || !L->getType()->isFloatTy() || !L->isSimple() || L->getPointerAddressSpace() != 3 || L->use_empty()) continue;
    bool ok = true;
    for (Use &U : L->uses()) { auto *C = dyn_cast<CallInst>(U.getUser()); if (!C || !fms.count(C) || U.getOperandNo() > 1) { ok = false; break; } }
    if (ok) ops.insert(L);
  }
  // 3. legality over the region from the first operand load (or call) to the last call
  unsigned first = ~0u, last = 0;
  for (CallInst *f : fm) { first = std::min(first, pos[f]); last = std::max(last, pos[f]); }
  for (LoadInst *L : ops) first = std::min(first, pos[L]);
  std::vector<Instruction *> region;
  for (Instruction &I : B) if (pos[&I] >= first && pos[&I] <= last) region.push_back(&I);
  for (Instruction *I : region) {
    if (fms.count(dyn_cast<CallInst>(I)) || (isa<LoadInst>(I) && ops.count(cast<LoadInst>(I)))) continue;
    if (I->mayWriteToMemory() || I->mayHaveSideEffects() || isa<PHINode>(I) || I->isTerminator()) { why = "side effects between the operand loads and the last call"; return false; }
  }
  // 5. the grid of chains
  const size_t K = chains[0].size();
  bool sameLen = true;
  for (auto &c : chains) sameLen &= c.size() == K;
  std::map<std::vector<Value *>, unsigned> rowOf, colOf;
  std::vector<std::pair<unsigned, unsigned>> rc;
  for (auto &c : chains) {
    std::vector<Value *> a, b;
    for (CallInst *f : c) { a.push_back(f->getArgOperand(0)); b.push_back(f->getArgOperand(1)); }
    unsigned r = rowOf.emplace(a, rowOf.size()).first->second, k = colOf.emplace(b, colOf.size()).first->second;
    rc.push_back({r, k});
  }
  const unsigned R = rowOf.size(), C = colOf.size(), N = chains.size();
  std::map<std::pair<unsigned, unsigned>, unsigned> at;
  for (unsigned i = 0; i < N; ++i) at[rc[i]] = i;
  const bool grid = sameLen && at.size() == N && R * C == N;
  // Shape: the register-sized group (gr x gc accumulators and their gr + gc operands of a k step within `regs`)
  unsigned gr = 0, gc = 0;
  std::vector<std::vector<unsigned>> groups;
  if (grid) {
    double best = 1e9;
    for (unsigned r = 1; r <= R; ++r) if (R % r == 0) for (unsigned c = 1; c <= C; ++c) if (C % c == 0 && r * c + r + c <= regs) {
      const double cost = double(r + c) / (r * c) - 1e-6 * r * c;
      if (cost < best) { best = cost; gr = r; gc = c; }
    }
    if (!gr) { why = "no group fits"; return false; }
    for (unsigned r0 = 0; r0 < R; r0 += gr) for (unsigned c0 = 0; c0 < C; c0 += gc) {
      groups.emplace_back();
      for (unsigned r = r0; r < r0 + gr; ++r) for (unsigned c = c0; c < c0 + gc; ++c) groups.back().push_back(at[{r, c}]);
    }
  } else {
    const unsigned g = std::max(1u, regs / 2);
    for (unsigned i = 0; i < N; i += g) { groups.emplace_back(); for (unsigned j = i; j < std::min(N, i + g); ++j) groups.back().push_back(j); }
  }
  // 4. profitability: the whole dot already fits one register-sized group
  if (grid ? (gr == R && gc == C) : groups.size() == 1) { why = "one register-sized group holds the whole dot"; return false; }
  // partition of the rest of the region: what depends on a moved value goes behind, the rest stays in front
  DenseSet<Instruction *> moving, late;
  for (CallInst *f : fm) moving.insert(f);
  for (LoadInst *L : ops) moving.insert(L);
  std::vector<Instruction *> before, after;
  for (Instruction *I : region) {
    if (moving.count(I)) continue;
    bool dep = false;
    for (Value *O : I->operands()) if (auto *OI = dyn_cast<Instruction>(O); OI && (moving.count(OI) || late.count(OI))) dep = true;
    if (dep) { after.push_back(I); late.insert(I); } else before.push_back(I);
  }
  // 6. the new order, with clones of operand loads that a later group reads again
  std::vector<Instruction *> sched;
  DenseSet<LoadInst *> emitted;
  std::vector<LoadInst *> vol;
  for (auto &g : groups) {
    DenseMap<LoadInst *, Value *> local;
    size_t steps = 0;
    for (unsigned i : g) steps = std::max(steps, chains[i].size());
    for (size_t s = 0; s < steps; ++s) for (unsigned i : g) {
      if (s >= chains[i].size()) continue;
      CallInst *f = chains[i][s];
      for (unsigned k = 0; k < 2; ++k) {
        auto *L = dyn_cast<LoadInst>(f->getArgOperand(k));
        if (!L || !ops.count(L)) continue;
        auto it = local.find(L);
        if (it == local.end()) {
          LoadInst *use = L;
          if (emitted.count(L)) { use = cast<LoadInst>(L->clone()); use->setName(L->getName() + ".g"); ++st.clones; }
          emitted.insert(L);
          sched.push_back(use); vol.push_back(use);
          it = local.insert({L, use}).first;
        }
        f->setArgOperand(k, it->second);
      }
      sched.push_back(f);
    }
    st.groups++;
  }
  for (LoadInst *L : ops) if (!emitted.count(L)) { sched.insert(sched.begin(), L); vol.push_back(L); }   // none on a grid
  Instruction *IP = region.back()->getNextNode();
  for (Instruction *I : before) I->moveBefore(IP);
  for (Instruction *I : sched) { if (I->getParent()) I->moveBefore(IP); else I->insertBefore(IP); }
  for (Instruction *I : after) I->moveBefore(IP);
  for (LoadInst *L : vol) L->setVolatile(true);
  // 7. window bases at the start of the new order
  Instruction *W = sched.front();
  Type *I8 = Type::getInt8Ty(B.getContext()), *I64 = Type::getInt64Ty(B.getContext());
  std::map<Value *, std::vector<std::pair<int64_t, LoadInst *>>> perBase;
  for (LoadInst *L : vol) {
    Value *P = L->getPointerOperand();
    APInt off(DL.getIndexTypeSizeInBits(P->getType()), 0);
    Value *Base = P->stripAndAccumulateConstantOffsets(DL, off, /*AllowNonInbounds=*/true);
    if (isa<Constant>(Base)) continue;                                     // an absolute address: nothing to gain
    if (auto *BI = dyn_cast<Instruction>(Base); BI && BI->getParent() == &B && !isa<PHINode>(BI) && !BI->comesBefore(W)) continue;
    perBase[Base].push_back({off.getSExtValue(), L});
  }
  for (auto &[Base, v] : perBase) {
    std::sort(v.begin(), v.end(), [](auto &x, auto &y) { return x.first < y.first; });
    if (v.front().first >= -2048 && v.back().first < 2048) continue;       // one immediate window from the base already
    IRBuilder<> Q(W);
    for (size_t i = 0; i < v.size();) {
      size_t j = i;
      while (j < v.size() && v[j].first - v[i].first < 4000) ++j;
      const int64_t mid = (v[i].first + v[j - 1].first) / 2 / 8 * 8;
      Value *w = Q.CreateIntToPtr(Q.CreateAdd(Q.CreatePtrToInt(Base, I64), ConstantInt::get(I64, mid)), Base->getType(), "lo.dot.w");
      st.windows++;
      for (; i < j; ++i) {
        LoadInst *L = v[i].second;
        IRBuilder<> U(L);
        L->setOperand(L->getPointerOperandIndex(), U.CreateInBoundsGEP(I8, w, ConstantInt::get(I64, v[i].first - mid)));
      }
    }
  }
  st.blocks++;
  why = (grid ? "grid " + std::to_string(R) + "x" + std::to_string(C) + ", groups " + std::to_string(gr) + "x" + std::to_string(gc) : "no grid, groups of " + std::to_string(groups[0].size())) +
        ", " + std::to_string(N) + " chains of " + std::to_string(K) + ", " + std::to_string(ops.size()) + " operand loads, " + std::to_string(groups.size()) + " groups";
  return true;
}

struct LoDot : PassInfoMixin<LoDot> {
  PreservedAnalyses run(Module &M, ModuleAnalysisManager &) {
    const char *mark = ".cupbop-lo-dot";
    std::remove(mark);
    if (!envI("LO_DOT", 1)) return PreservedAnalyses::all();
    const bool dbg = envI("LO_DEBUG", 0);
    Stats st;
    for (Function &F : M) {
      if (F.isDeclaration()) continue;
      for (BasicBlock &B : F) {
        std::string why;
        const bool done = rewriteBlock(B, M.getDataLayout(), st, why);
        if (done || (dbg && why != "few calls")) errs() << "[lo-dot] " << F.getName().substr(0, 40) << " block " << B.getName() << ": " << (done ? "" : "left, ") << why << "\n";
      }
    }
    if (!st.blocks) return PreservedAnalyses::all();
    errs() << "[lo-dot] " << st.blocks << " blocks, " << st.groups << " groups, " << st.clones << " loads issued again, " << st.windows << " window bases\n";
    if (FILE *f = std::fopen(mark, "w")) { std::fputs("lo-dot\n", f); std::fclose(f); }
    return PreservedAnalyses::none();
  }
};
} // namespace

void loDotRegister(PassBuilder &PB) {
  PB.registerPipelineParsingCallback([](StringRef N, ModulePassManager &MPM, ArrayRef<PassBuilder::PipelineElement>) {
    if (N == "lo-dot") { MPM.addPass(LoDot()); return true; }
    return false; });
}
