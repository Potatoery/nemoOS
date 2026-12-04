// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Jeongcheol, Kim
#include "llvm/Passes/PassBuilder.h"
#include "llvm/Plugins/PassPlugin.h"
#include "llvm/ADT/StringSet.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/Analysis/ValueTracking.h"
#include "llvm/ADT/BitVector.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/InlineAsm.h"
#include "llvm/IR/IntrinsicInst.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/DataLayout.h"
#include "llvm/IR/DebugInfoMetadata.h"
#include "llvm/IR/ValueMap.h"
#include "llvm/IR/Verifier.h"
#include "llvm/IR/Dominators.h"
#include "llvm/Support/ErrorHandling.h"
#include "llvm/Transforms/Utils/Local.h"
#include "llvm/Transforms/Utils/PromoteMemToReg.h"
#include "llvm/Transforms/Utils/BasicBlockUtils.h"
#include "llvm/Transforms/Utils/Cloning.h"
#include "llvm/Analysis/InlineCost.h"
#include "llvm/Analysis/LoopInfo.h"
#include "llvm/Analysis/CFG.h"
#include "llvm/Transforms/Utils/ModuleUtils.h"
#include "llvm/Transforms/IPO/AlwaysInliner.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/SmallSet.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/TargetParser/Triple.h"
#include <memory>
#include <vector>
#include <set>
#include <string>
#include <map>
#include <algorithm>

using namespace llvm;

// The pass inlines small callees, so Linux's noinline is dropped. A function
// compiled -O0 (CFLAGS_x.o := -O0, as jitterentropy does) is optnone, which
// the verifier accepts only together with noinline, and it is never inlined.
static void allowInlining(Module &M) {
  for (Function &F : M) {
    if (F.hasOptNone()) continue;
    F.removeFnAttr(Attribute::NoInline);
    F.removeFnAttr("noinline");
  }
}

// LLVM's own inliner refuses a callee that needs target features its caller
// lacks; the pass's inlining must too. A kernel object built
// -mgeneral-regs-only (raid6's neon.c wrappers) must not receive NEON code
// from another object, which instruction selection then cannot lower.
static bool targetFeaturesAllow(const Function &Caller, const Function &Callee) {
  auto enabled = [](const Function &F) {
    SmallVector<StringRef, 16> Parts;
    StringRef(F.getFnAttribute("target-features").getValueAsString())
        .split(Parts, ',', -1, false);
    std::set<std::string> On;
    for (StringRef P : Parts)
      if (P.starts_with("+")) On.insert(P.drop_front().str());
    return On;
  };
  std::set<std::string> Have = enabled(Caller);
  for (const std::string &Need : enabled(Callee))
    if (!Have.count(Need)) return false;
  return true;
}

// LLVM 23 keeps module-scope assembly as fragments with target properties,
// not one string; the pass only asks whether a label is already defined.
static std::string moduleInlineAsmText(Module &M) {
#if LLVM_VERSION_MAJOR >= 23
  std::string Text;
  for (const auto &Fragment : M.getModuleInlineAsm()) Text += Fragment.Asm;
  return Text;
#else
  return M.getModuleInlineAsm();
#endif
}

namespace {

// What one function's transformation carries between its steps: the new CPS
// function, its entry dispatch, the yield points cut so far and their
// continuations, and the frame type under construction.
struct CpsContext {
  Function *FCps;
  SmallVector<CallInst *, 8> YieldPoints;
  SmallVector<BasicBlock *, 8> ContBlocks;
  StructType *FrameTy;
  Value *FrameArg;
  SmallVector<CallInst *, 4> AggCalls;
  SmallVector<CallInst *, 4> YieldPointsToDemote;
  size_t NumArgs;
  size_t NumAllocas;
  bool IsVarArg;
  FunctionType *OriginalType;
  uint64_t FrameSize;
  SwitchInst *SI;
  // Register ABI only: each argument passed in a register,
  // as the PHI at the original entry that merges the register entry with the
  // entry from memory; null for an argument passed in the frame.
  SmallVector<PHINode *, 8> RegArgs;
  // Yield points reached only through the original entry, where RegArgs are
  // in scope.
  SmallPtrSet<CallInst *, 8> InEntryRegion;
};

// Every transformed function is void f(frame, r0..r6); the frame's state
// word says how it was entered: NemoStateRegEntry for a direct call from
// transformed code (arguments that fit a register in r0..r6, the rest in
// the frame), 0 for a fresh frame from memory, k > 0 for the resume after
// the k-th call with its result in r0. Instructions this pass builds carry
// no debug location, which the verifier rejects on a call that may be
// inlined, so each takes the location of the instruction before it.
static void attachMissingDebugLocs(Function &F) {
  DISubprogram *SP = F.getSubprogram();
  if (!SP) return;
  DebugLoc Last = DILocation::get(F.getContext(), SP->getLine(), 0, SP);
  for (Instruction &I : instructions(F)) {
    if (I.getDebugLoc()) Last = I.getDebugLoc();
    else I.setDebugLoc(Last);
  }
}

// Nine slots, s0..s8, ahead of the frame in every transformed
// function's prototype, under preserve_none: x20-x28, with the frame and
// r0..r6 left in x0-x7.
static constexpr unsigned NemoSlots = 9;
// The frame stack: a direct call pushes the callee's frame on the stack its
// caller's frame is on -- the task's own kernel stack, below its pt_regs --
// and a return pops it. On-stack means inside the task's stack, a test on
// the address alone; anything else (a frame Support made, one past the
// stack's end, a task without a stack) is a heap frame, whose callees' frames
// come from the heap too. The geometry comes from the build's offsets.
struct FrameStackGeometry {
  // offsetof(struct task_struct, stack)
  uint64_t TaskStackOffset = 0;
  // THREAD_SIZE, the stack's size and alignment
  uint64_t ThreadSize = 0;
};
// Kept free at the stack's lowest end: Linux's STACK_END_MAGIC is there.
static constexpr uint64_t NemoStackMargin = 256;
// The frame stack's geometry from the build's offsets; without
// NEMO_TASK_STACK_OFFSET and NEMO_THREAD_SIZE, or a THREAD_SIZE that is not
// a power of two, the on-stack test cannot be made and the pass stops.
static FrameStackGeometry frameStackGeometry() {
  FrameStackGeometry G;
  const char *O = getenv("NEMO_TASK_STACK_OFFSET");
  const char *T = getenv("NEMO_THREAD_SIZE");
  if (!O || !T || StringRef(O).getAsInteger(10, G.TaskStackOffset) ||
      StringRef(T).getAsInteger(10, G.ThreadSize) ||
      !isPowerOf2_64(G.ThreadSize))
    report_fatal_error("NemoCPSPass: the frame stack needs "
                       "NEMO_TASK_STACK_OFFSET and NEMO_THREAD_SIZE");
  return G;
}
static constexpr unsigned NemoRegArgs = 7;
static constexpr uint32_t NemoStateRegEntry = 0xffffffffu;
static bool isRegisterArg(Type *Ty, unsigned Index) {
  return Index < NemoRegArgs &&
         (Ty->isPointerTy() ||
          (Ty->isIntegerTy() && Ty->getIntegerBitWidth() <= 64));
}

// The constants of one run of the transformation over a module, made before the
// first function is transformed.
struct TransformEnv {
  Module &M;
  LLVMContext &Ctx;
  const DataLayout &DL;
  StructType *TFType = nullptr;
  Type *I64Ty = nullptr;
  unsigned NSlots = 0;
  // Where the frame is among a transformed function's arguments.
  unsigned SlotBase = 0;
  FunctionType *CPSFuncType = nullptr;
  FrameStackGeometry Stack;
  FunctionCallee HeapCall, AllocResumeCall;
  DenseSet<Function *> CPSRequiredSet;
  explicit TransformEnv(Module &M)
      : M(M), Ctx(M.getContext()), DL(M.getDataLayout()) {}
};

// What the steps of one function's frame and code build up for the steps after
// them: the new function, its entry blocks, its yield points, the values that
// cross them and the frame type that holds them.
struct FrameWork {
  Function *F;
  Function *FCps = nullptr;
  Value *FrameArg = nullptr;
  BasicBlock *EntryBB = nullptr, *SwitchBlock = nullptr, *MemEntryBB = nullptr;
  SwitchInst *SI = nullptr;
  SmallVector<PHINode *, 8> RegArgs;
  BasicBlock::iterator AllocaPoint;
  SmallVector<CallInst *, 8> YieldPoints;
  SmallVector<BasicBlock *, 8> ContBlocks;
  SmallPtrSet<CallInst *, 8> InEntryRegion;
  DenseSet<Instruction *> Crossing;
  SmallVector<Instruction *, 32> Values;
  SmallVector<CallInst *, 4> YieldPointsToDemote;
  SmallVector<AllocaInst *, 16> Allocas;
  SmallVector<unsigned, 16> AllocaField;
  SmallVector<Type *, 16> LocalTypes;
  unsigned NumAllocaFields = 0;
  SmallVector<CallInst *, 4> AggCalls;
  SmallVector<Type *, 8> ArgTypes;
  bool IsVarArg = false;
  unsigned AggregateReturnSlotIndex = 0;
  StructType *FrameTy = nullptr;
  uint64_t FrameSize = 0;
  explicit FrameWork(Function *F) : F(F) {}
};

// The pass. run() is a list of steps, each a member function: the boundary
// and native-symbol steps, inlining, then per function its frame and its
// state machine, then the module-wide steps.
struct NemoCPSPass : public PassInfoMixin<NemoCPSPass> {
  // What this instance runs: all of it, or one of its two halves with
  // LLVM's inliner between them (llvmGetPassPluginInfo below). Boundary
  // splits Support's boundary functions from Linux's and exports what
  // Support calls; Transform makes every function a state machine.
  enum Stage { Whole, Boundary, Transform };
  Stage S;

  NemoCPSPass(Stage S = Whole) : S(S) {
    errs() << "[NemoCPS] PLUGIN LOADED (LLVM " LLVM_VERSION_STRING ")\n";
    errs().flush();
  }

  SmallVector<Function *, 16> CPSRequiredFunctions;
  unsigned SunkValues = 0, AtDefValues = 0, InlineUaccessSites = 0;
  unsigned RematValues = 0;

  // Which values a function keeps in its slots, and where. S[k] holds what
  // slot k passes -- set from the argument at a state's entry, at the
  // value's definition when kept in slot k, from Save[k] on a resumption
  // through Support -- and is promoted to registers once the function is
  // finished. In[k] is what slot k came in with, which a return gives back;
  // Save[k], a frame field, is what a call that may come back through
  // Support or the heap passed: such a call flags its state (SlotResumeFlag)
  // and the flagged state reloads S from Save before going on.
  static constexpr uint32_t SlotResumeFlag = 0x40000000u;
  // One function's slot plan: the per-slot S allocas and the In/Save frame
  // fields that carry a kept slot across entry, return and resumption.
  struct SlotPlan {
    bool On = false;
    AllocaInst *S[9] = {}, *InA[9] = {}, *SaveA[9] = {};
    int InF[9] = {-1, -1, -1, -1, -1, -1, -1, -1, -1};
    int SaveF[9] = {-1, -1, -1, -1, -1, -1, -1, -1, -1};
    bool Assigned[9] = {};
    BasicBlock *MemEntry = nullptr;
  };
  // Keyed by the transformed function
  DenseMap<Function *, SlotPlan> SlotPlans;
  unsigned SlottedFunctions = 0, SlottedValues = 0;
  // Counted per kind when NEMO_CPS_SPILL_STATS is set
  std::map<std::string, unsigned> SpillKinds;

  // What the steps that build one function's states share: the states counted
  // so far, the ones that re-enter once Support has a frame, and the kept slots.
  struct StateWork {
    TransformEnv &Env;
    Function *F;
    CpsContext &CtxData;
    Function *FCps;
    Value *FrameArg;
    SwitchInst *SI;
    SlotPlan *Plan = nullptr;
    unsigned StateID = 1;
    // States of their own, after every resume state, for the calls that
    // re-enter once Support has their frame (nemo_cps_alloc_resume).
    unsigned AllocStateNext;
    SmallVector<std::pair<unsigned, BasicBlock *>, 4> AllocResumes;
    StateWork(TransformEnv &Env, Function *F, CpsContext &CtxData)
        : Env(Env), F(F), CtxData(CtxData), FCps(CtxData.FCps),
          FrameArg(CtxData.FrameArg), SI(CtxData.SI),
          AllocStateNext(CtxData.YieldPoints.size() + 1) {}
    // A state that may come back through Support or the heap, flagged.
    Value *Flagged(IRBuilder<> &B, Value *St) {
      if (!Plan) return St;
      return B.CreateOr(St, B.getInt32(SlotResumeFlag));
    }
    // Writes the kept slots into their Save frame fields, for a state that
    // may come back through Support or the heap.
    void SaveSlots(IRBuilder<> &B) {
      if (!Plan) return;
      for (unsigned k = 0; k < Env.NSlots; ++k)
        B.CreateStore(B.CreateLoad(Env.I64Ty, Plan->S[k]),
                      B.CreateConstInBoundsGEP1_64(Type::getInt8Ty(Env.Ctx), FrameArg,
                                                   Plan->SaveF[k]));
    }
  };

  // What the steps that lower one call share: what it enters, the size of the
  // callee's frame, where that frame is and what is passed to it.
  struct CallWork {
    CallInst *CI;
    BasicBlock *ContBB;
    BasicBlock *BB;
    IRBuilder<> Builder;
    // What the call enters, and whether with registers.
    Value *CalleeVal = nullptr;
    Value *OwnTask = nullptr;
    Function *Callee = nullptr;
    Function *CalleeKey = nullptr;
    Value *CalleeCps = nullptr;
    StructType *CalleeFrameTy = nullptr;
    bool CalleeIsVarArg = false;
    unsigned CalleeFixedArgs = 0;
    bool RegCall = false;
    // The callee's frame and a variadic call's payload after it.
    uint64_t FixedFrameSize = 0, PayloadBase = 0, PayloadCursor = 0;
    uint64_t FrameSize = 0, ExactSize = 0, PayloadLen = 0;
    SmallVector<uint64_t, 8> VarArgOffsets;
    bool DynVarArg = false;
    // A heap frame comes from Support with its parent already written: this
    // frame, or a bridge that frees it when it returns.
    FunctionCallee AllocFunc;
    BasicBlock *AllocSuccessBB = nullptr, *AllocFailBB = nullptr;
    Value *ChildFrame = nullptr;
    // The child's parent: this frame for one pushed on the stack, what
    // Support wrote for a heap frame.
    Value *ChildParent = nullptr;
    BasicBlock *HeapOkBB = nullptr;
    Value *HeapParent = nullptr;
    // Whether the child may be on this task's stack (the push path).
    bool MayPush = false;
    BasicBlock *PushPred = nullptr;
    bool StackIndirect = false;
    Value *IndirectCps = nullptr;
    // The heap path of a call that re-enters once Support has its frame.
    BasicBlock *ResumedBB = nullptr;
    Value *ResumedChild = nullptr, *ResumedCallee = nullptr,
          *ResumedIndirect = nullptr;
    SmallVector<Value *, 6> ResumedArgs;
    bool IsAggRet = false;
    Value *GEP = nullptr;
    unsigned FixedArgBase = 0;
    SmallVector<Value *, 8> CallArgs;
    CallWork(TransformEnv &Env, StateWork &SW, size_t idx)
        : CI(SW.CtxData.YieldPoints[idx]), ContBB(SW.CtxData.ContBlocks[idx]),
          BB(CI->getParent()), Builder(Env.Ctx) {
      BB->getTerminator()->eraseFromParent();
      Builder.SetInsertPoint(BB);
    }
  };


  // A value every state can compute again needs no place of its own in the
  // frame: address arithmetic or a cast (a constant-index GEP, a cast, a
  // binop with a constant) of a value each state has -- a constant, the
  // frame, a static alloca -- or one kept anyway (`p->a`, `p->b`, `p->c`
  // across a call keep p, not three addresses). Recomputing from a kept
  // value too only on NEMO_CPS_REMAT=kept, which trades the store for a
  // reload of the base at every use and measured no better; NEMO_CPS_REMAT_KINDS narrows the shapes.
  static bool rematerialisable(Value *V, Value *FrameArg,
                               const SmallPtrSetImpl<Instruction *> &Kept,
                               unsigned Depth = 0) {
    if (Depth > 6) return false;
    if (isa<Constant>(V) || V == FrameArg) return true;
    if (auto *AI = dyn_cast<AllocaInst>(V)) return AI->isStaticAlloca();
    auto *I = dyn_cast<Instruction>(V);
    if (!I) return false;
    static const bool FromKept = [] {
      const char *E = getenv("NEMO_CPS_REMAT");
      return E && StringRef(E) == "kept";
    }();
    if (Depth > 0 && Kept.count(I)) return FromKept;
    static const StringSet<> Kinds = [] {
      StringSet<> K;
      SmallVector<StringRef, 8> Parts;
      StringRef(getenv("NEMO_CPS_REMAT_KINDS") ? getenv("NEMO_CPS_REMAT_KINDS")
                                               : "gep,cast,binop")
          .split(Parts, ',', -1, false);
      for (StringRef P : Parts) K.insert(P.trim());
      return K;
    }();
    bool Shape = false;
    if (auto *G = dyn_cast<GetElementPtrInst>(I))
      Shape = Kinds.contains("gep") && G->hasAllConstantIndices();
    else if (isa<CastInst>(I))
      Shape = Kinds.contains("cast") ||
              Kinds.contains((Twine("c:") + I->getOpcodeName()).str());
    else if (isa<BinaryOperator>(I))
      Shape = Kinds.contains("binop") &&
              (isa<Constant>(I->getOperand(0)) || isa<Constant>(I->getOperand(1)));
    if (!Shape) return false;
    for (Value *Op : I->operands())
      if (!rematerialisable(Op, FrameArg, Kept, Depth + 1)) return false;
    return true;
  }
  // A copy of V's computation before Where, down to its roots and to the
  // values kept in the frame, which are reloaded there as any use is.
  static Value *rematerialise(Value *V, Instruction *Where,
                              const SmallPtrSetImpl<Instruction *> &Kept) {
    auto *I = dyn_cast<Instruction>(V);
    if (!I || isa<AllocaInst>(I) || Kept.count(I)) return V;
    Instruction *C = I->clone();
    for (unsigned k = 0; k < C->getNumOperands(); ++k)
      C->setOperand(k, rematerialise(C->getOperand(k), Where, Kept));
    C->insertBefore(Where->getIterator());
    C->setName(I->getName() + ".remat");
    return C;
  }
  DenseMap<Function *, CpsContext> CpsMap;
  DenseMap<Function *, Function *> OriginalForCpsFunction;
  DenseMap<Function *, bool> RecursionCache;

  // What the nemoOS boundary reads, kept external and in compiler.used;
  // Full LTO internalises what vmlinux.o does not export, and a missing name
  // stops the build (a silent miss is how three hooks were lost to inlining).
  // Functions: task release, lazy-TLB mm, CPU start, uaccess fault, RCU and
  // idle, the replaced switch's run-queue operations, the reschedule IPI.
  // Variables: secondary_data, __cpu_logical_map, psci_conduit (__cpu_up's
  // idle-task hand-off), cpu_release_addr (smp_spin_table_cpu_init), early_boot_irqs_disabled (interrupts for tasks only after start_kernel).
  bool exportForBoundary(Module &M) {
    static const char *const Names[] = {
        "put_task_stack",
        "put_task_struct_rcu_user",
        "__mmdrop",
        "secondary_start_kernel",
        "cpuhp_online_idle",
        "do_mem_abort",
        "fixup_exception",
        "rcu_note_context_switch",
        "ct_idle_enter",
        "ct_idle_exit",
        "raw_spin_rq_lock_nested",
        "double_rq_lock",
        "update_rq_clock",
        "activate_task",
        "deactivate_task",
        "dequeue_task",
        "set_task_cpu",
        "post_init_entity_util_avg",
        "splice_balance_callbacks",
        "balance_callbacks",
        "arch_smp_send_reschedule",
    };
    if (!M.getFunction("start_kernel")) return false;
    bool Modified = false;
    for (const char *Name : Names) {
      Function *F = M.getFunction(Name);
      if (!F || F->isDeclaration())
        report_fatal_error(Twine("NemoCPSPass: boundary function ") + Name +
                           " is not defined in the kernel module");
      F->setLinkage(GlobalValue::ExternalLinkage);
      F->setVisibility(GlobalValue::HiddenVisibility);
      appendToCompilerUsed(M, {F});
      Modified = true;
    }
    static const char *const Variables[] = {
        "secondary_data",
        "__cpu_logical_map",
        "psci_conduit",
        "cpu_release_addr",
        "early_boot_irqs_disabled",
    };
    for (const char *Name : Variables) {
      GlobalVariable *G = M.getNamedGlobal(Name);
      if (!G || G->isDeclaration())
        report_fatal_error(Twine("NemoCPSPass: boundary variable ") + Name +
                           " is not defined in the kernel module");
      G->setLinkage(GlobalValue::ExternalLinkage);
      G->setVisibility(GlobalValue::HiddenVisibility);
      appendToCompilerUsed(M, {G});
      Modified = true;
    }
    errs() << "[NemoCPS] exported " << (sizeof(Names) / sizeof(Names[0]))
           << " Linux functions for the nemoOS boundary\n";
    return Modified;
  }

  // A call whose body is a few instructions (local_daif_mask, a field-return
  // helper) costs far more as a CPS call -- a frame, a header, a return through
  // the parent's handler -- than the body, so such calls and calls of a function
  // with few call sites (the syscall entry chain) are inlined before the
  // transformation, in rounds so a chain merges whole. A few-callers pick is
  // never inlined into itself through another; the function stays, kept in
  // llvm.used so no pass or link drops it. Limits: NEMO_CPS_INLINE_LIMIT, _FEW_*.
  bool inlineSmallCallees(Module &M) {
    unsigned Limit = 12, FewCallers = 1, FewSize = 150, Rounds = 3;
    if (const char *E = getenv("NEMO_CPS_INLINE_LIMIT")) StringRef(E).getAsInteger(10, Limit);
    if (const char *E = getenv("NEMO_CPS_INLINE_FEW_CALLERS")) StringRef(E).getAsInteger(10, FewCallers);
    if (const char *E = getenv("NEMO_CPS_INLINE_FEW_SIZE")) StringRef(E).getAsInteger(10, FewSize);
    if (!Limit) return false;
    auto size = [&](Function *G, unsigned Cap) {
      unsigned N = 0;
      for (BasicBlock &B : *G)
        for (Instruction &I : B)
          if (!isa<DbgInfoIntrinsic>(&I) && ++N > Cap) return N;
      return N;
    };
    auto viable = [&](Function *G) {
      return G && !G->isDeclaration() && !G->isVarArg() && !G->isIntrinsic() &&
             !G->hasFnAttribute(Attribute::Naked) &&
             isInlineViable(*G).isSuccess();
    };
    SetVector<Function *> Inlined;
    unsigned Done = 0, DoneFew = 0;
    for (unsigned Round = 0; Round < Rounds; ++Round) {
      DenseMap<Function *, unsigned> Callers;
      for (Function &F : M)
        for (BasicBlock &B : F)
          for (Instruction &I : B)
            if (auto *CB = dyn_cast<CallBase>(&I))
              if (Function *G = CB->getCalledFunction()) ++Callers[G];
      DenseMap<Function *, int> Pick;
      auto pick = [&](Function *G) {
        auto It = Pick.find(G);
        if (It != Pick.end()) return It->second;
        int P = -1;
        if (viable(G)) {
          unsigned N = size(G, std::max(Limit, FewSize));
          if (N <= Limit) P = 1;
          else if (FewCallers && Callers.lookup(G) <= FewCallers && N <= FewSize) P = 2;
        }
        Pick[G] = P;
        return P;
      };
      SmallVector<std::pair<CallBase *, int>, 256> Sites;
      for (Function &F : M) {
        if (F.isDeclaration()) continue;
        for (BasicBlock &B : F)
          for (Instruction &I : B)
            if (auto *CB = dyn_cast<CallBase>(&I)) {
              Function *G = CB->getCalledFunction();
              if (G && G != &F && !CB->isInlineAsm() && isa<CallInst>(CB) &&
                  !cast<CallInst>(CB)->isMustTailCall() &&
                  CB->getFunctionType() == G->getFunctionType() &&
                  targetFeaturesAllow(F, *G)) {
                int P = pick(G);
                if (P > 0) Sites.push_back({CB, P});
              }
            }
      }
      unsigned ThisRound = 0;
      for (auto &[CB, P] : Sites) {
        Function *G = CB->getCalledFunction();
        InlineFunctionInfo IFI;
        if (InlineFunction(*CB, IFI).isSuccess()) {
          Inlined.insert(G);
          ++Done;
          ++ThisRound;
          if (P == 2) ++DoneFew;
        }
      }
      if (!ThisRound) break;
    }
    if (getenv("NEMO_CPS_INLINE_LIST"))
      for (Function *G : Inlined) errs() << "[NemoCPS] inlined " << G->getName() << "\n";
    if (!Inlined.empty()) {
      SmallVector<GlobalValue *, 64> Keep(Inlined.begin(), Inlined.end());
      appendToUsed(M, Keep);
    }
    errs() << "[NemoCPS] inlined " << Done << " calls of " << Inlined.size()
           << " functions (" << DoneFew << " for few callers; limit " << Limit
           << ", few " << FewCallers << "/" << FewSize << "), each kept\n";
    return Done != 0;
  }

  // Splits a function Support replaces: the Linux implementation keeps its
  // body under ImplementationName, and a fresh external declaration under
  // PublicName is what transformed code calls -- Support defines it with the
  // CPS ABI. The marker metadata keeps collectNativeDeclarations from making
  // the name native: an input defines it too (the Linux object it came from),
  // when that runs after the split.
  bool splitSupportBoundary(Module &M, StringRef PublicName,
                            StringRef ImplementationName,
                            bool PreserveImplementation) {
    Function *Implementation = M.getFunction(PublicName);
    if (!Implementation || Implementation->isDeclaration() ||
        M.getFunction(ImplementationName))
      return false;

    Implementation->setName(ImplementationName);
    Function *Boundary = Function::Create(
        Implementation->getFunctionType(), GlobalValue::ExternalLinkage,
        PublicName, M);
    Boundary->setCallingConv(Implementation->getCallingConv());
    Boundary->setAttributes(Implementation->getAttributes());
    Boundary->setVisibility(GlobalValue::HiddenVisibility);
    Boundary->setMetadata("nemocps.support_boundary",
                          MDNode::get(M.getContext(), {}));
    Implementation->replaceAllUsesWith(Boundary);

    if (PreserveImplementation)
      appendToCompilerUsed(M, {Implementation});

    errs() << "[NemoCPS] Split Linux implementation "
           << ImplementationName << " from Support boundary "
           << PublicName << "\n";
    return true;
  }


  // Every function with a body is transformed, unless it already carries the
  // CPS signature or a CPS version of it exists; the list is rebuilt each run.
  void classifyFunctions(Module &M) {
    CPSRequiredFunctions.clear();
    for (Function &F : M) {
      if (F.isDeclaration()) continue;
      if (F.getMetadata("nemocps.cps_sig")) continue;
      if (M.getFunction(F.getName().str() + "_cps")) continue;
      CPSRequiredFunctions.push_back(&F);
    }
  }

  // The frame header every transformed frame starts with: handler, parent
  // frame, state word, task, retry state, result.
  StructType *getOrCreateTaskFrameType(Module &M) {
    LLVMContext &Ctx = M.getContext();
    StructType *ST = StructType::getTypeByName(Ctx, "struct.TaskFrame");
    if (ST) return ST;

    Type *PtrTy = PointerType::getUnqual(Ctx);
    Type *I32Ty = Type::getInt32Ty(Ctx);
    Type *I64Ty = Type::getInt64Ty(Ctx);
    ST = StructType::create(Ctx, "struct.TaskFrame");
    ST->setBody({ PtrTy, PtrTy, I32Ty, PtrTy, I32Ty, I64Ty });
    return ST;
  }

  // One transformed function's frame type: the TaskFrame header, then its
  // arguments, then its locals. A variadic frame's field 1 points at the
  // dynamically sized argument payload kept after the fixed region, which
  // the lowered llvm.va_start reads.
  StructType *getOrCreateFunctionFrameType(Function *F, Module &M,
                                           const SmallVectorImpl<Type*> &ArgTypes,
                                           const SmallVectorImpl<Type*> &LocalTypes,
                                           bool IsVarArg) {
    LLVMContext &Ctx = M.getContext();
    std::string FrameName = "struct.Frame_" + F->getName().str();
    StructType *ST = StructType::getTypeByName(Ctx, FrameName);
    if (ST) return ST;

    StructType *BaseTF = getOrCreateTaskFrameType(M);
    SmallVector<Type*, 16> Fields;
    Fields.push_back(BaseTF);
    if (IsVarArg) Fields.push_back(PointerType::getUnqual(Ctx));
    for (Type *Ty : ArgTypes) Fields.push_back(Ty);
    for (Type *Ty : LocalTypes) Fields.push_back(Ty);

    ST = StructType::create(Ctx, FrameName);
    ST->setBody(Fields);
    return ST;
  }

  bool isAggregateType(Type *Ty) {
    if (!Ty) return false;
    return !Ty->isVoidTy() && !Ty->isPointerTy() && !Ty->isIntegerTy() && !Ty->isFloatingPointTy();
  }

  // A frame field type's fixed allocation size; a scalable type has none the
  // fixed frame layout could use, so it stops the pass.
  uint64_t getFixedAllocSize(const DataLayout &DL, Type *Ty, StringRef Context) {
    TypeSize TS = DL.getTypeAllocSize(Ty);
    if (TS.isScalable()) {
      report_fatal_error(Twine("NemoCPSPass: scalable frame layout is unsupported by the Phase 3 fixed TaskFrame ABI: ") + Context);
    }
    return TS.getFixedValue();
  }

  static uint64_t alignUp(uint64_t Value, uint64_t Alignment) {
    return (Value + Alignment - 1) & ~(Alignment - 1);
  }

  // Symbols the link's inputs define (scripts/kernel/cps_lto_ld.sh). A function this
  // module only declares but an input defines is native code -- Linux's
  // assembly -- and is called with the C calling convention, in place.
  StringSet<> NativeSymbols;
  bool NativeSymbolsLoaded = false;

  // Loads NEMO_NATIVE_SYMBOLS once: the file of symbols the link's inputs
  // define, each a native (assembly) function.
  void loadNativeSymbols() {
    if (NativeSymbolsLoaded) return;
    NativeSymbolsLoaded = true;
    const char *Path = getenv("NEMO_NATIVE_SYMBOLS");
    if (!Path) return;
    auto Buffer = MemoryBuffer::getFile(Path);
    if (!Buffer) return;
    SmallVector<StringRef, 0> Lines;
    (*Buffer)->getBuffer().split(Lines, '\n', -1, false);
    for (StringRef L : Lines) NativeSymbols.insert(L.trim());
    errs() << "[NemoCPS] " << NativeSymbols.size()
           << " symbols defined by the link's inputs\n";
  }

  // Fixed before the transformation starts: the pass turns each original
  // function into a declaration once its body has moved to the CPS version,
  // so "is a declaration" means native only for what was one to begin with.
  DenseSet<const Function *> NativeDeclarations;

  // The module's declarations that the link's inputs define -- native code,
  // called with the C convention in place -- minus Support's boundary names
  // and names that have a native adapter.
  void collectNativeDeclarations(Module &M) {
    for (Function &F : M)
      if (F.isDeclaration() && !F.isIntrinsic() &&
          !F.getMetadata("nemocps.support_boundary") &&
          NativeSymbols.count(F.getName()) &&
          getNativeBoundaryAdapter(F.getName()).empty()) {
        NativeDeclarations.insert(&F);
      }
    errs() << "[NemoCPS] " << NativeDeclarations.size()
           << " native functions called with the C convention\n";
  }

  bool isNativeCallee(const Function *Callee) {
    return Callee && NativeDeclarations.count(Callee);
  }

  // The native function an indirect call's target is computed from, if any.
  // Linux calls some assembly through an address it derives from the
  // function's own: __cpu_replace_ttbr1 calls idmap_cpu_replace_ttbr1 at
  // __pa_symbol() of it, on the ID map. The target is then native as surely
  // as a direct call to it is, and a TaskFrame handed to it -- or a physical
  // address dispatched as a frame's handler -- is wrong either way.
  const Function *nativeTargetOf(const Value *V, unsigned Depth = 0) {
    if (!V || Depth > 8) return nullptr;
    V = V->stripPointerCasts();
    if (auto *F = dyn_cast<Function>(V))
      return isNativeCallee(F) ? F : nullptr;
    if (auto *CE = dyn_cast<ConstantExpr>(V)) {
      if (CE->getOpcode() == Instruction::IntToPtr ||
          CE->getOpcode() == Instruction::PtrToInt)
        return nativeTargetOf(CE->getOperand(0), Depth + 1);
      if (Instruction::isBinaryOp(CE->getOpcode()))
        for (const Value *Op : CE->operands())
          if (const Function *F = nativeTargetOf(Op, Depth + 1)) return F;
      return nullptr;
    }
    if (auto *C = dyn_cast<CastInst>(V))
      return nativeTargetOf(C->getOperand(0), Depth + 1);
    if (auto *B = dyn_cast<BinaryOperator>(V))
      for (const Value *Op : B->operands())
        if (const Function *F = nativeTargetOf(Op, Depth + 1)) return F;
    return nullptr;
  }

  // The Support adapter a native Linux symbol is called through, if any:
  // Linux's assembly under its own names, which the adapters unpack from the
  // TaskFrame and call natively -- no renames in the Linux tree. Every __pi_
  // callee reached from transformed code needs an entry: the pi objects are
  // native ELF (their Makefile filters CC_FLAGS_LTO out), so a transformed
  // caller such as create_idmap hands map_range a TaskFrame, which map_range
  // then read as x1..x7 and dereferenced (tbl = 0).
  StringRef getNativeBoundaryAdapter(StringRef Name) {
    if (Name == "__arm_smccc_smc") return "nemo_cps_arm_smccc_smc";
    if (Name == "nemo_uaccess_fault_resolve") return "nemo_cps_uaccess_fault_resolve";
    if (Name == "__arm_smccc_hvc") return "nemo_cps_arm_smccc_hvc";
    if (Name == "arm_smccc_1_2_hvc") return "nemo_cps_arm_smccc_1_2_hvc";
    if (Name == "arm_smccc_1_2_smc") return "nemo_cps_arm_smccc_1_2_smc";
    if (Name == "call_on_irq_stack") return "nemo_cps_call_on_irq_stack";
    if (Name == "__arch_copy_to_user")
      return "nemo_cps_arch_copy_to_user";
    if (Name == "__arch_copy_from_user")
      return "nemo_cps_arch_copy_from_user";
    if (Name == "__arch_clear_user")
      return "nemo_cps_arch_clear_user";
    if (Name == "__pi_caches_clean_inval_pou" ||
        Name == "caches_clean_inval_pou")
      return "nemo_cps_caches_clean_inval_pou";
    if (Name == "__pi_dcache_clean_inval_poc" ||
        Name == "dcache_clean_inval_poc")
      return "nemo_cps_dcache_clean_inval_poc";
    if (Name == "__pi_dcache_inval_poc" || Name == "dcache_inval_poc")
      return "nemo_cps_dcache_inval_poc";
    if (Name == "__pi_dcache_clean_poc" || Name == "dcache_clean_poc")
      return "nemo_cps_dcache_clean_poc";
    if (Name == "__pi_dcache_clean_pop" || Name == "dcache_clean_pop")
      return "nemo_cps_dcache_clean_pop";
    if (Name == "__pi_clear_page" || Name == "clear_page")
      return "nemo_cps_clear_page";
    if (Name == "__pi_copy_page" || Name == "copy_page")
      return "nemo_cps_copy_page";
    if (Name == "__pi_map_range")
      return "nemo_cps_map_range";
    return {};
  }

  // A variadic payload slot's alignment: the type's ABI alignment clamped to
  // [8, 16], the granularity of the trailing payload's slots.
  uint64_t getVariadicSlotAlignment(const DataLayout &DL, Type *Ty) {
    uint64_t Alignment = DL.getABITypeAlign(Ty).value();
    if (Alignment < 8) Alignment = 8;
    if (Alignment > 16) Alignment = 16;
    return Alignment;
  }

  // Lowers llvm.va_start/va_end in a transformed variadic function to the
  // AAPCS64 va_list { stack, gr_top, vr_top, gr_offs, vr_offs }: the stack
  // cursor is the frame's trailing variadic payload, and zeroing the
  // register-save pointers and offsets makes the standard va_arg lowering
  // consume the stack cursor only, since all optional arguments are
  // materialized in the stack-argument representation.
  void lowerAArch64VAIntrinsics(Function *FCps, Value *FrameArg,
                                StructType *FrameTy, bool IsVarArg,
                                Module &M) {
    SmallVector<IntrinsicInst *, 8> VAStarts;
    SmallVector<IntrinsicInst *, 8> VAEnds;
    for (BasicBlock &BB : *FCps) {
      for (Instruction &I : BB) {
        auto *II = dyn_cast<IntrinsicInst>(&I);
        if (!II) continue;
        if (II->getIntrinsicID() == Intrinsic::vastart) VAStarts.push_back(II);
        if (II->getIntrinsicID() == Intrinsic::vaend) VAEnds.push_back(II);
      }
    }

    if (VAStarts.empty() && VAEnds.empty()) return;
    if (!VAStarts.empty() && !IsVarArg) {
      report_fatal_error(Twine("NemoCPSPass: llvm.va_start found in non-variadic source function ") + FCps->getName());
    }

    Triple TT(M.getTargetTriple());
    if (!TT.isAArch64()) {
      report_fatal_error(Twine("NemoCPSPass: Phase 3 variadic CPS lowering currently requires AArch64: ") + FCps->getName());
    }

    LLVMContext &Ctx = M.getContext();
    Type *PtrTy = PointerType::getUnqual(Ctx);
    Type *I8Ty = Type::getInt8Ty(Ctx);
    Type *I32Ty = Type::getInt32Ty(Ctx);

    for (IntrinsicInst *II : VAStarts) {
      IRBuilder<> Builder(II);
      Value *VAList = II->getArgOperand(0);
      Value *Payload = Builder.CreateLoad(
          PtrTy, Builder.CreateStructGEP(FrameTy, FrameArg, 1),
          "vararg_payload");

      Builder.CreateStore(Payload, VAList);
      Value *GRTop = Builder.CreateInBoundsGEP(I8Ty, VAList, Builder.getInt64(8));
      Value *VRTop = Builder.CreateInBoundsGEP(I8Ty, VAList, Builder.getInt64(16));
      Value *GROffs = Builder.CreateInBoundsGEP(I8Ty, VAList, Builder.getInt64(24));
      Value *VROffs = Builder.CreateInBoundsGEP(I8Ty, VAList, Builder.getInt64(28));
      Builder.CreateStore(ConstantPointerNull::get(cast<PointerType>(PtrTy)), GRTop);
      Builder.CreateStore(ConstantPointerNull::get(cast<PointerType>(PtrTy)), VRTop);
      Builder.CreateStore(ConstantInt::get(I32Ty, 0), GROffs);
      Builder.CreateStore(ConstantInt::get(I32Ty, 0), VROffs);
      II->eraseFromParent();
    }

    for (IntrinsicInst *II : VAEnds) II->eraseFromParent();
  }

  // Whether V is a constant or an instruction that computes one (a bitcast,
  // GEP, ptrtoint or inttoptr of constants) and can be cloned as one.
  bool canFoldToConstant(Value *V) {
    if (!V) return false;
    if (isa<Constant>(V)) return true;
    if (auto *I = dyn_cast<Instruction>(V)) {
      if (isa<BitCastInst>(I) || isa<GetElementPtrInst>(I) || isa<PtrToIntInst>(I) || isa<IntToPtrInst>(I)) {
        for (unsigned i = 0; i < I->getNumOperands(); ++i) {
          if (!canFoldToConstant(I->getOperand(i))) return false;
        }
        return true;
      }
    }
    return false;
  }

  // Whether a constant-foldable V reaches an inline-asm immediate (an 'i' or
  // 'I' constraint) through its users; such a use needs a compile-time
  // constant.
  bool isUsedByInlineAsmImmediate(Value *V) {
    if (!canFoldToConstant(V)) return false;
    std::vector<Value*> WorkList;
    std::set<Value*> Visited;
    WorkList.push_back(V);
    Visited.insert(V);
    while (!WorkList.empty()) {
      Value *Curr = WorkList.back();
      WorkList.pop_back();
      for (User *U : Curr->users()) {
        if (auto *CB = dyn_cast<CallBase>(U)) {
          if (CB->isInlineAsm()) {
            if (auto *IA = dyn_cast<InlineAsm>(CB->getCalledOperand())) {
              int ArgIdx = -1;
              for (unsigned i = 0; i < CB->arg_size(); ++i) {
                if (CB->getArgOperand(i) == Curr) {
                  ArgIdx = i; break;
                }
              }
              if (ArgIdx != -1) {
                std::string Constraints = IA->getConstraintString().str();
                if (Constraints.find('i') != std::string::npos || Constraints.find('I') != std::string::npos) return true;
              }
            }
          }
        }
        if (isa<Instruction>(U) || isa<ConstantExpr>(U)) {
          if (Visited.insert(U).second) WorkList.push_back(U);
        }
      }
    }
    return false;
  }

  // A copy of I, a constant-foldable instruction, inserted before
  // InsertBefore, its constant-foldable operands cloned recursively and
  // memoised so a shared subexpression is copied once.
  Value *cloneConstantExprInst(Instruction *I, Instruction *InsertBefore, DenseMap<Value*, Value*> &Memo) {
    if (isa<Constant>(I)) return I;
    if (Memo.count(I)) return Memo[I];
    Instruction *Cloned = I->clone();
    Cloned->insertBefore(InsertBefore->getIterator());
    for (unsigned i = 0; i < Cloned->getNumOperands(); ++i) {
      if (auto *OpInst = dyn_cast<Instruction>(Cloned->getOperand(i))) {
        if (canFoldToConstant(OpInst)) {
          Cloned->setOperand(i, cloneConstantExprInst(OpInst, Cloned, Memo));
        }
      }
    }
    Memo[I] = Cloned;
    return Cloned;
  }

  // Replaces each use of a constant-foldable instruction that is also used
  // outside its block with a copy made just before the use: a copy made for
  // one user does not dominate a user in another block and would become a
  // crossing value read before it is written, so a PHI gets one copy per
  // incoming block, as two entries for one block must see the same value.
  void cloneConstantExprUses(Function *F) {
    std::vector<Instruction*> ConstantExprInsts;
    for (BasicBlock &BB : *F) {
      for (Instruction &I : BB) {
        if (canFoldToConstant(&I)) {
          bool UsedOutside = false;
          for (User *U : I.users()) {
            if (auto *UI = dyn_cast<Instruction>(U)) {
              if (UI->getFunction() == F && UI->getParent() != &BB) {
                UsedOutside = true; break;
              }
            }
          }
          if (UsedOutside) ConstantExprInsts.push_back(&I);
        }
      }
    }
    for (Instruction *I : ConstantExprInsts) {
      std::vector<User*> Users(I->user_begin(), I->user_end());
      for (User *U : Users) {
        if (auto *UserInst = dyn_cast<Instruction>(U)) {
          if (UserInst->getFunction() != F) continue;
          if (auto *PN = dyn_cast<PHINode>(UserInst)) {
            DenseMap<BasicBlock *, Value *> PerEdge;
            for (unsigned idx = 0; idx < PN->getNumIncomingValues(); ++idx) {
              if (PN->getIncomingValue(idx) == I) {
                BasicBlock *In = PN->getIncomingBlock(idx);
                Value *&Cloned = PerEdge[In];
                if (!Cloned) {
                  DenseMap<Value*, Value*> Memo;
                  Cloned = cloneConstantExprInst(I, In->getTerminator(), Memo);
                }
                PN->setIncomingValue(idx, Cloned);
              }
            }
          } else {
            DenseMap<Value*, Value*> Memo;
            UserInst->replaceUsesOfWith(I, cloneConstantExprInst(I, UserInst, Memo));
          }
        }
      }
    }
  }

  // Replace every use of V with a value made by Make just before the use --
  // for a PHI, once per incoming block, since a PHI with two entries for one
  // block must see the same value in both.
  static void rewriteUses(Value *V, function_ref<bool(Instruction *)> Filter,
                          function_ref<Value *(IRBuilder<> &)> Make) {
    DenseMap<std::pair<PHINode *, BasicBlock *>, Value *> PerEdge;
    for (Use &U : make_early_inc_range(V->uses())) {
      auto *UI = dyn_cast<Instruction>(U.getUser());
      if (!UI || !Filter(UI)) continue;
      if (auto *PN = dyn_cast<PHINode>(UI)) {
        BasicBlock *In = PN->getIncomingBlock(U);
        Value *&R = PerEdge[{PN, In}];
        if (!R) { IRBuilder<> B(In->getTerminator()); R = Make(B); }
        U.set(R);
      } else {
        IRBuilder<> B(UI);
        U.set(Make(B));
      }
    }
  }

  // Which values must live in the frame: each continuation is entered from the
  // dispatch switch, so a value stays in a register exactly when its definition
  // dominates its uses in that cut CFG (each yield's edge cut, its continuation
  // a switch case for the asking). A crossing value gets a slot stored before
  // each crossed call it dominates and after which it is used -- never one in a
  // deeper loop -- not after its definition (NEMO_CPS_SINK_SPILLS=0 keeps that);
  // a use in the definition's own state keeps the SSA value, any other reloads per PHI edge, and a value is stored at its definition when a reload is reachable without a call between or a reached call does not dominate it.
  void demoteSunk(Function *F, SwitchInst *SI,
                  const SmallVectorImpl<CallInst *> &YieldPoints,
                  const SmallVectorImpl<BasicBlock *> &ContBlocks,
                  const SmallVectorImpl<Instruction *> &Values,
                  BasicBlock::iterator AllocaPoint, unsigned &Sunk,
                  unsigned &AtDef) {
    LLVMContext &Ctx = F->getContext();
    SmallVector<std::pair<BasicBlock *, Instruction *>, 8> Cut;
    for (size_t i = 0; i < YieldPoints.size(); ++i) {
      BasicBlock *CB = YieldPoints[i]->getParent();
      Instruction *Br = CB->getTerminator();
      Br->removeFromParent();
      new UnreachableInst(Ctx, CB);
      Cut.push_back({CB, Br});
      SI->addCase(ConstantInt::get(Type::getInt32Ty(Ctx), 0x7fff0000 + i), ContBlocks[i]);
    }
    struct Plan {
      SmallVector<Use *, 4> Reload;
      SmallVector<CallInst *, 4> StoreAt;
      bool AtDef = false;
    };
    DenseMap<Instruction *, Plan> Plans;
    {
      DominatorTree DTc(*F);
      for (Instruction *I : Values) {
        Plan &P = Plans[I];
        for (Use &U : I->uses()) {
          auto *UI = dyn_cast<Instruction>(U.getUser());
          if (!UI || UI->getFunction() != F) continue;
          if (!DTc.dominates(I, U)) P.Reload.push_back(&U);
        }
        for (Use *U : P.Reload) {
          auto *UI = cast<Instruction>(U->getUser());
          BasicBlock *UB = UI->getParent();
          if (auto *PN = dyn_cast<PHINode>(UI)) UB = PN->getIncomingBlock(*U);
          if (isPotentiallyReachable(I->getParent(), UB, nullptr, &DTc, nullptr)) {
            P.AtDef = true;
            break;
          }
        }
        if (!P.AtDef)
          for (CallInst *Y : YieldPoints) {
            bool Reached = Y->getParent() == I->getParent()
                               ? I->comesBefore(Y)
                               : isPotentiallyReachable(I->getParent(),
                                                        Y->getParent(), nullptr,
                                                        &DTc, nullptr);
            if (!Reached) continue;
            if (!DTc.dominates(I, Y)) { P.AtDef = true; P.StoreAt.clear(); break; }
            P.StoreAt.push_back(Y);
          }
      }
    }
    for (size_t i = 0; i < YieldPoints.size(); ++i)
      SI->removeCase(SI->findCaseValue(ConstantInt::get(Type::getInt32Ty(Ctx), 0x7fff0000 + i)));
    for (auto &[CB, Br] : Cut) {
      CB->getTerminator()->eraseFromParent();
      Br->insertInto(CB, CB->end());
    }
    DominatorTree DT(*F);
    LoopInfo LI(DT);
    DenseMap<CallInst *, size_t> YieldIndex;
    for (size_t i = 0; i < YieldPoints.size(); ++i) YieldIndex[YieldPoints[i]] = i;
    for (Instruction *I : Values) {
      Plan &P = Plans[I];
      if (!P.AtDef) {
        SmallVector<CallInst *, 4> Live;
        unsigned DefDepth = LI.getLoopDepth(I->getParent());
        for (CallInst *Y : P.StoreAt) {
          BasicBlock *Cont = ContBlocks[YieldIndex[Y]];
          bool Used = false;
          for (Use *U : P.Reload) {
            auto *UI = cast<Instruction>(U->getUser());
            BasicBlock *UB = UI->getParent();
            if (auto *PN = dyn_cast<PHINode>(UI)) UB = PN->getIncomingBlock(*U);
            if (isPotentiallyReachable(Cont, UB, nullptr, &DT, &LI)) { Used = true; break; }
          }
          if (!Used) continue;
          if (LI.getLoopDepth(Y->getParent()) > DefDepth) { P.AtDef = true; break; }
          Live.push_back(Y);
        }
        if (!P.AtDef) P.StoreAt = Live;
      }
      AllocaInst *Slot = new AllocaInst(I->getType(), F->getParent()->getDataLayout().getAllocaAddrSpace(),
                                        nullptr, I->getName() + ".sunk", AllocaPoint);
      if (P.AtDef) {
        ++AtDef;
        BasicBlock::iterator It = std::next(I->getIterator());
        if (isa<PHINode>(I)) It = I->getParent()->getFirstInsertionPt();
        new StoreInst(I, Slot, It);
      } else {
        ++Sunk;
        for (CallInst *Y : P.StoreAt) new StoreInst(I, Slot, Y->getIterator());
      }
      DenseMap<std::pair<PHINode *, BasicBlock *>, Value *> PerEdge;
      for (Use *U : P.Reload) {
        auto *UI = cast<Instruction>(U->getUser());
        if (auto *PN = dyn_cast<PHINode>(UI)) {
          BasicBlock *In = PN->getIncomingBlock(*U);
          Value *&L = PerEdge[{PN, In}];
          if (!L) L = new LoadInst(I->getType(), Slot, I->getName() + ".reload",
                                   In->getTerminator()->getIterator());
          U->set(L);
        } else {
          U->set(new LoadInst(I->getType(), Slot, I->getName() + ".reload",
                              UI->getIterator()));
        }
      }
    }
  }

  // The values that must live in the frame: each continuation is entered from
  // the dispatch switch, so a value crosses a state exactly when its
  // definition does not dominate all its uses in the cut CFG (each yield's
  // edge cut, its continuation a switch case, then restored). Also marks the
  // yield points reachable only from the original entry, where the
  // register-argument PHIs are in scope.
  DenseSet<Instruction *> valuesCrossingStates(Function *F, SwitchInst *SI,
                                               const SmallVectorImpl<CallInst *> &YieldPoints,
                                               const SmallVectorImpl<BasicBlock *> &ContBlocks,
                                               BasicBlock *EntryBB = nullptr,
                                               SmallPtrSetImpl<CallInst *> *InEntry = nullptr) {
    LLVMContext &Ctx = F->getContext();
    SmallVector<std::pair<BasicBlock *, Instruction *>, 8> Cut;
    for (size_t i = 0; i < YieldPoints.size(); ++i) {
      BasicBlock *CB = YieldPoints[i]->getParent();
      Instruction *Br = CB->getTerminator();
      Br->removeFromParent();
      new UnreachableInst(Ctx, CB);
      Cut.push_back({CB, Br});
      SI->addCase(ConstantInt::get(Type::getInt32Ty(Ctx), 0x7fff0000 + i), ContBlocks[i]);
    }
    DominatorTree DT(*F);
    if (EntryBB && InEntry)
      for (CallInst *CI : YieldPoints)
        if (DT.dominates(EntryBB, CI->getParent())) InEntry->insert(CI);
    DenseSet<Instruction *> Need;
    DenseMap<CallInst *, BasicBlock *> ContOf;
    for (size_t i = 0; i < YieldPoints.size(); ++i) ContOf[YieldPoints[i]] = ContBlocks[i];
    for (BasicBlock &BB : *F) {
      if (&BB == SI->getParent()) continue;
      for (Instruction &I : BB) {
        if (isa<AllocaInst>(&I) || I.getType()->isVoidTy() || !I.getType()->isFirstClassType()) continue;
        if (isa<CallBrInst>(&I)) continue;
        auto *CI = dyn_cast<CallInst>(&I);
        auto It = CI ? ContOf.find(CI) : ContOf.end();
        for (Use &U : I.uses()) {
          auto *UI = dyn_cast<Instruction>(U.getUser());
          if (!UI || UI->getFunction() != F) continue;
          bool Ok;
          if (It != ContOf.end()) {
            BasicBlock *UB = UI->getParent();
            if (auto *PN = dyn_cast<PHINode>(UI)) UB = PN->getIncomingBlock(U);
            Ok = DT.dominates(It->second, UB);
          } else {
            Ok = DT.dominates(&I, U);
          }
          if (!Ok) { Need.insert(&I); break; }
        }
      }
    }
    for (size_t i = 0; i < YieldPoints.size(); ++i)
      SI->removeCase(SI->findCaseValue(ConstantInt::get(Type::getInt32Ty(Ctx), 0x7fff0000 + i)));
    for (auto &[CB, Br] : Cut) {
      CB->getTerminator()->eraseFromParent();
      Br->insertInto(CB, CB->end());
    }
    return Need;
  }

  // A transformed function's frame: its contents, in 16-byte steps. It used
  // to be 256 bytes at least, the smallest slab class of when frames came
  // from the heap; on the task's stack that made a chain of small
  // functions 256 bytes a call, and chains blocked 6-10 KB deep.
  static uint64_t frameBytes(uint64_t Contents) { return alignTo(Contents, 16); }

  // The frame a call pushes for its callee. A callee this module does not
  // transform may be nemoOS's own code, which uses a frame past what its
  // prototype says and keeps the 256 bytes its frames always had.
  static uint64_t pushBytes(uint64_t Contents, bool Transformed) {
    uint64_t B = frameBytes(Contents);
    return Transformed || B >= 256 ? B : 256;
  }

  // Where each static alloca lives, by block, read from the lifetime
  // markers before they are removed, so frameFields can share one frame
  // field between allocas never live in one block -- without that, a
  // function that inlined twenty handlers (el0t_64_sync_handler) had a
  // 3 KB frame. Keyed by what noteAllocaLifetimes read, and a ValueMap
  // drops a deleted key's entry, so a plain pointer key would name a
  // new instruction placed where an erased one was, changing the layout.
  struct LiveCache {
    // Live blocks per marked alloca; an unmarked or escaping one is absent and shares with nothing.
    ValueMap<AllocaInst *, BitVector> Alloca;
    // Each instruction's block index as read; keyed by Value because a call's uses are replaced by its result's register argument.
    ValueMap<const Value *, unsigned> Orig;
  };
  // Behind a pointer because a ValueMap cannot be copied and a pass is.
  std::shared_ptr<LiveCache> Cache = std::make_shared<LiveCache>();
  // Records into Cache the blocks each static alloca with lifetime markers
  // lives in, from a dataflow over the markers. An alloca whose address
  // escapes -- stored into another object, or through a PHI, a select or a
  // ptrtoint -- or is used in a block its markers do not cover is left out,
  // so frameFields never shares its field with another alloca's.
  void noteAllocaLifetimes(Function *F) {
    Cache->Alloca.clear();
    Cache->Orig.clear();
    DenseMap<const BasicBlock *, unsigned> BI;
    unsigned NB = 0;
    for (BasicBlock &BB : *F) {
      for (Instruction &I : BB) Cache->Orig[&I] = NB;
      BI[&BB] = NB++;
    }
    DenseMap<AllocaInst *, unsigned> AI;
    SmallVector<AllocaInst *, 16> As;
    for (Instruction &I : instructions(*F))
      if (auto *A = dyn_cast<AllocaInst>(&I); A && isa<ConstantInt>(A->getArraySize())) {
        AI[A] = As.size();
        As.push_back(A);
      }
    if (As.size() < 2) return;
    const unsigned K = As.size();
    std::vector<SmallVector<std::pair<unsigned, bool>, 4>> Events(NB);
    BitVector Marked(K);
    for (BasicBlock &BB : *F)
      for (Instruction &I : BB)
        if (auto *II = dyn_cast<IntrinsicInst>(&I)) {
          Intrinsic::ID ID = II->getIntrinsicID();
          if (ID != Intrinsic::lifetime_start && ID != Intrinsic::lifetime_end) continue;
          auto *A = dyn_cast<AllocaInst>(
              getUnderlyingObject(II->getArgOperand(II->arg_size() - 1)));
          if (!A || !AI.count(A)) continue;
          Events[BI[&BB]].push_back({AI[A], ID == Intrinsic::lifetime_start});
          Marked.set(AI[A]);
        }
    std::vector<BitVector> Out(NB, BitVector(K)), Any(NB, BitVector(K));
    for (bool Changed = true; Changed;) {
      Changed = false;
      for (BasicBlock &BB : *F) {
        unsigned b = BI[&BB];
        BitVector S(K);
        for (BasicBlock *P : predecessors(&BB)) S |= Out[BI[P]];
        BitVector A2 = S;
        for (auto &[a, Start] : Events[b]) {
          if (Start) { S.set(a); A2.set(a); } else S.reset(a);
        }
        Any[b] |= A2;
        if (S != Out[b]) { Out[b] = S; Changed = true; }
      }
    }
    for (unsigned a = 0; a < K; ++a) {
      if (!Marked.test(a)) continue;
      BitVector Live(NB);
      for (unsigned b = 0; b < NB; ++b)
        if (Any[b].test(a)) Live.set(b);
      bool Ok = true;
      SmallVector<const Value *, 8> Work{As[a]};
      SmallPtrSet<const Value *, 16> Seen;
      while (Ok && !Work.empty()) {
        const Value *V = Work.pop_back_val();
        if (!Seen.insert(V).second) continue;
        for (const User *U : V->users()) {
          auto *I = dyn_cast<Instruction>(U);
          if (!I) { Ok = false; break; }
          if (auto *II = dyn_cast<IntrinsicInst>(I))
            if (II->isLifetimeStartOrEnd()) continue;
          if (isa<GetElementPtrInst>(I) || isa<BitCastInst>(I) ||
              isa<AddrSpaceCastInst>(I)) {
            Work.push_back(I);
            continue;
          }
          if (!Live.test(BI[I->getParent()])) {
            Ok = false;
            break;
          }
          if (auto *SI = dyn_cast<StoreInst>(I)) {
            if (SI->getValueOperand() == V) Ok = false;
          } else if (isa<PHINode>(I) || isa<SelectInst>(I) ||
                     isa<PtrToIntInst>(I)) {
            Ok = false;
          }
        }
      }
      if (Ok) Cache->Alloca[As[a]] = std::move(Live);
    }
  }

  // Each alloca's live blocks in the function as it is now, after the
  // splits at calls. One with lifetime markers is live in a block holding an
  // instruction from a block its markers said it lived in, or holding none
  // from before. One used only by loads and stores of it -- the pass's own
  // spill slots -- or passed to calls that do not capture it, is live from
  // a block that writes it to one that reads it, a call doing either. Any
  // other is missing: it shares with nothing.
  DenseMap<AllocaInst *, BitVector> currentAllocaLive(ArrayRef<AllocaInst *> Allocas) {
    DenseMap<AllocaInst *, BitVector> Live;
    if (Allocas.empty()) return Live;
    Function *F = Allocas.front()->getFunction();
    DenseMap<const BasicBlock *, unsigned> BI;
    SmallVector<BasicBlock *, 64> Blocks;
    for (BasicBlock &BB : *F) { BI[&BB] = Blocks.size(); Blocks.push_back(&BB); }
    const unsigned NB = Blocks.size();
    for (AllocaInst *A : Allocas) {
      BitVector L(NB);
      if (auto It = Cache->Alloca.find(A); It != Cache->Alloca.end()) {
        for (unsigned b = 0; b < NB; ++b) {
          bool Mapped = false, In = false;
          for (Instruction &I : *Blocks[b])
            if (auto O = Cache->Orig.find(&I); O != Cache->Orig.end()) {
              Mapped = true;
              In |= O->second < It->second.size() && It->second.test(O->second);
            }
          if (In || !Mapped) L.set(b);
        }
        Live[A] = std::move(L);
        continue;
      }
      BitVector Writes(NB), Reads(NB);
      bool Ok = true;
      SmallVector<Value *, 8> Ptrs{A};
      SmallPtrSet<Value *, 16> SeenPtr;
      while (Ok && !Ptrs.empty()) {
        Value *V = Ptrs.pop_back_val();
        if (!SeenPtr.insert(V).second) continue;
        for (Use &UU : V->uses()) {
          auto *I = dyn_cast<Instruction>(UU.getUser());
          if (!I) { Ok = false; break; }
          unsigned b = BI[I->getParent()];
          if (auto *SI = dyn_cast<StoreInst>(I); SI && UU.getOperandNo() == 1) {
            Writes.set(b);
          } else if (isa<LoadInst>(I)) {
            Reads.set(b);
          } else if (isa<GetElementPtrInst>(I) || isa<BitCastInst>(I)) {
            Ptrs.push_back(I);
          } else if (auto *CB = dyn_cast<CallBase>(I);
                     CB && CB->isArgOperand(&UU) &&
                     CB->doesNotCapture(CB->getArgOperandNo(&UU))) {
            Writes.set(b);
            Reads.set(b);
          } else {
            Ok = false;
            break;
          }
        }
      }
      if (!Ok || Writes.none()) continue;
      BitVector Fwd = Writes, Bwd = Reads;
      SmallVector<unsigned, 32> Work;
      for (unsigned b : Writes.set_bits()) Work.push_back(b);
      while (!Work.empty()) {
        unsigned b = Work.pop_back_val();
        for (BasicBlock *S : successors(Blocks[b]))
          if (!Fwd.test(BI[S])) { Fwd.set(BI[S]); Work.push_back(BI[S]); }
      }
      for (unsigned b : Reads.set_bits()) Work.push_back(b);
      while (!Work.empty()) {
        unsigned b = Work.pop_back_val();
        for (BasicBlock *P : predecessors(Blocks[b]))
          if (!Bwd.test(BI[P])) { Bwd.set(BI[P]); Work.push_back(BI[P]); }
      }
      Fwd &= Bwd;
      Fwd |= Writes;
      Fwd |= Reads;
      Live[A] = std::move(Fwd);
    }
    return Live;
  }

  // The frame's fields for its static allocas: allocas that are never live
  // in one block share a field, sized and aligned for the largest; any other
  // has its own, of its own type. Field[i] is Allocas[i]'s field among them.
  SmallVector<Type *, 16> frameFields(ArrayRef<AllocaInst *> Allocas,
                                      const DataLayout &DL,
                                      SmallVectorImpl<unsigned> &Field) {
    Field.clear();
    if (Allocas.empty()) return {};
    LLVMContext &Ctx = Allocas.front()->getContext();
    struct Part { uint64_t Size; uint64_t Al; SmallVector<AllocaInst *, 4> M; Type *Ty; };
    SmallVector<Part, 16> Parts;
    Field.assign(Allocas.size(), 0);
    SmallVector<unsigned, 16> Order;
    for (unsigned i = 0; i < Allocas.size(); ++i) Order.push_back(i);
    auto SizeOf = [&](AllocaInst *A) {
      uint64_t N = cast<ConstantInt>(A->getArraySize())->getZExtValue();
      return getFixedAllocSize(DL, A->getAllocatedType(), A->getName()) * N;
    };
    std::stable_sort(Order.begin(), Order.end(), [&](unsigned x, unsigned y) {
      return SizeOf(Allocas[x]) > SizeOf(Allocas[y]);
    });
    DenseMap<AllocaInst *, BitVector> Live = currentAllocaLive(Allocas);
    auto Disjoint = [&](AllocaInst *A, AllocaInst *B) {
      auto IA = Live.find(A), IB = Live.find(B);
      return IA != Live.end() && IB != Live.end() &&
             !IA->second.anyCommon(IB->second);
    };
    for (unsigned i : Order) {
      AllocaInst *A = Allocas[i];
      uint64_t Size = SizeOf(A), Al = A->getAlign().value();
      int P = -1;
      if (Live.count(A) && Al <= 16)
        for (unsigned p = 0; p < Parts.size() && P < 0; ++p) {
          if (Parts[p].Ty) continue;
          bool Fits = true;
          for (AllocaInst *B : Parts[p].M) Fits &= Disjoint(A, B);
          if (Fits) P = p;
        }
      if (P < 0) {
        Parts.push_back({Size, Al, {}, nullptr});
        P = Parts.size() - 1;
        if (!Live.count(A) || Al > 16) {
          uint64_t N = cast<ConstantInt>(A->getArraySize())->getZExtValue();
          Parts[P].Ty = N == 1 ? A->getAllocatedType()
                               : ArrayType::get(A->getAllocatedType(), N);
        }
      }
      Parts[P].Size = std::max(Parts[P].Size, Size);
      Parts[P].Al = std::max(Parts[P].Al, Al);
      Parts[P].M.push_back(A);
      Field[i] = P;
    }
    if (const char *D = getenv("NEMO_CPS_DUMP"); D && Allocas.front()->getFunction()->getName() == (Twine(D) + "_cps").str())
      for (unsigned i = 0; i < Allocas.size(); ++i)
        errs() << "[NemoCPS-FIELD] " << *Allocas[i]->getAllocatedType() << " size "
               << SizeOf(Allocas[i]) << " markers " << Cache->Alloca.count(Allocas[i])
               << " live " << Live.count(Allocas[i]) << " part " << Field[i] << "\n";
    SmallVector<Type *, 16> Types;
    for (Part &Pt : Parts) {
      if (Pt.Ty) { Types.push_back(Pt.Ty); continue; }
      uint64_t Unit = Pt.Al > 8 ? 16 : 8;
      Type *U = Type::getIntNTy(Ctx, Unit * 8);
      Types.push_back(ArrayType::get(U, std::max<uint64_t>(1, alignTo(Pt.Size, Unit) / Unit)));
    }
    return Types;
  }

  // Erases the lifetime markers after noteAllocaLifetimes has read their
  // ranges into Cache: the state machine splits blocks at every call, so
  // the marked ranges no longer hold, and liveness is re-derived by
  // currentAllocaLive instead.
  void removeLifetimeIntrinsics(Function *F) {
    SmallVector<Instruction*, 8> ToRemove;
    for (BasicBlock &BB : *F) {
      for (Instruction &I : BB) {
        if (auto *II = dyn_cast<IntrinsicInst>(&I)) {
          if (II->getIntrinsicID() == Intrinsic::lifetime_start || II->getIntrinsicID() == Intrinsic::lifetime_end) {
            ToRemove.push_back(II);
          }
        }
      }
    }
    for (auto *I : ToRemove) I->eraseFromParent();
  }

  // Current is Linux's own read of sp_el0, and a frame's task is
  // written only where nemoOS reads it.
  // The running task, as Linux's get_current() reads it.
  static Value *spEl0(IRBuilder<> &B) {
    PointerType *Ptr = PointerType::getUnqual(B.getContext());
    InlineAsm *Mrs = InlineAsm::get(FunctionType::get(Ptr, false),
                                    "mrs $0, sp_el0", "=r", false);
    return B.CreateCall(FunctionType::get(Ptr, false), Mrs, {}, "sp_el0");
  }


  // Points Linux's inline-asm accesses of the current task at the frame's
  // task field instead: a read of sp_el0 (get_current) stays Linux's own,
  // a write is nemoOS's to make and is dropped, the rest load the frame's
  // task. Sites are collected first because the audit below splits blocks.
  void rewriteCurrentAndPerCPU(Function *F, Value *FrameArg, StructType *TFType) {
    LLVMContext &Ctx = F->getContext();
    std::vector<CallInst *> Sites;
    for (BasicBlock &BB : *F)
      for (Instruction &I : BB)
        if (auto *CI = dyn_cast<CallInst>(&I))
          if (auto *IA = dyn_cast<InlineAsm>(CI->getCalledOperand()))
            if (IA->getAsmString().contains("sp_el0") ||
                IA->getAsmString().contains("current")) {
              if (!CI->getType()->isVoidTy() &&
                  IA->getAsmString().contains("sp_el0") &&
                  IA->getAsmString().contains("mrs"))
                continue;
              Sites.push_back(CI);
            }
    std::vector<Instruction *> ToErase;
    for (CallInst *CI : Sites) {
      IRBuilder<> Builder(CI);
      Value *Load = Builder.CreateLoad(PointerType::getUnqual(Ctx), Builder.CreateStructGEP(TFType, FrameArg, 3), "current_task");
      Value *CastVal = Load;
      if (CI->getType()->isIntegerTy()) CastVal = Builder.CreatePtrToInt(Load, CI->getType());
      CI->replaceAllUsesWith(CastVal);
      ToErase.push_back(CI);
    }
    for (Instruction *I : ToErase) I->eraseFromParent();
  }

  // Parses an inline user access's __ex_table entry -- type 2,
  // EX_TYPE_UACCESS_ERR_ZERO: .long insn, .long fixup, .short type, .short
  // data, then the error and zero registers' numbers in data. Returns the
  // operand number of the error register (nonzero when the fixup ran), -1
  // for wzr/xzr (no error register), -2 for an asm that is not such a site.
  static int inlineUaccessErrOperand(const InlineAsm *IA) {
    StringRef S = IA->getAsmString();
    size_t T = S.find("__ex_table");
    if (T == StringRef::npos) return -2;
    size_t Ty = S.find(".short", T);
    if (Ty == StringRef::npos) return -2;
    StringRef Rest = S.substr(Ty + 6).ltrim(" \t");
    if (!Rest.starts_with("(2)")) return -2;
    size_t Reg = Rest.find(".L__gpr_num_");
    if (Reg == StringRef::npos) return -1;
    StringRef R = Rest.substr(Reg + 12);
    if (!R.consume_front("${")) return -1;
    unsigned N = 0;
    if (R.consumeInteger(10, N)) return -1;
    return (int)N;
  }

  // Turns each inline user access into a point the state machine can wait
  // at: its fault may need do_mem_abort to sleep, which an exception taken
  // in the middle of a step cannot do, so the access gets a block of its
  // own and its fault exit calls nemo_uaccess_fault_resolve -- an ordinary
  // call, a child that may sleep -- re-entering the access when it says
  // to. An asm goto gets one exit edge per label (each PHI there gives up
  // its entry for the access); a plain asm tests its error output.
  unsigned instrumentInlineUaccess(Function *F, Module &M) {
    LLVMContext &Ctx = F->getContext();
    Type *I64 = Type::getInt64Ty(Ctx);
    SmallVector<CallBase *, 16> Sites;
    for (BasicBlock &BB : *F)
      for (Instruction &I : BB)
        if (auto *CB = dyn_cast<CallBase>(&I))
          if (CB->isInlineAsm())
            if (inlineUaccessErrOperand(
                    cast<InlineAsm>(CB->getCalledOperand())) != -2)
              Sites.push_back(CB);
    if (Sites.empty()) return 0;
    FunctionCallee Resolve = M.getOrInsertFunction(
        "nemo_uaccess_fault_resolve", FunctionType::get(I64, false));
    unsigned Done = 0;
    for (CallBase *CB : Sites) {
      auto *IA = cast<InlineAsm>(CB->getCalledOperand());
      int ErrOp = inlineUaccessErrOperand(IA);
      BasicBlock *Access = CB->getParent();
      if (&Access->front() != CB || Access->isEntryBlock())
        Access = Access->splitBasicBlock(CB, "uaccess");
      auto emitResolve = [&](BasicBlock *Exit, BasicBlock *Next) {
        IRBuilder<> B(Exit);
        Value *Again = B.CreateICmpNE(B.CreateCall(Resolve), ConstantInt::get(I64, 0));
        B.CreateCondBr(Again, Access, Next);
      };
      if (auto *CBI = dyn_cast<CallBrInst>(CB)) {
        for (unsigned i = 0; i < CBI->getNumIndirectDests(); ++i) {
          BasicBlock *D = CBI->getIndirectDest(i);
          BasicBlock *Exit = BasicBlock::Create(Ctx, "uaccess.fault", F, D);
          emitResolve(Exit, D);
          for (PHINode &PN : D->phis()) {
            Value *V = PN.getIncomingValueForBlock(Access);
            PN.removeIncomingValue(Access, /*DeletePHIIfEmpty=*/false);
            PN.addIncoming(V, Exit);
          }
          CBI->setIndirectDest(i, Exit);
        }
        ++Done;
        continue;
      }
      unsigned Outputs = 0;
      for (const InlineAsm::ConstraintInfo &C : IA->ParseConstraints())
        if (C.Type == InlineAsm::isOutput) ++Outputs;
      if (ErrOp < 0 || (unsigned)ErrOp >= Outputs) {
        errs() << "[NemoCPS] inline uaccess in " << F->getName()
               << ": no error output to test; left as is\n";
        continue;
      }
      BasicBlock *Cont = Access->splitBasicBlock(CB->getNextNode(), "uaccess.done");
      Access->getTerminator()->eraseFromParent();
      IRBuilder<> B(Access);
      Value *Err = CB->getType()->isStructTy()
                       ? B.CreateExtractValue(CB, (unsigned)ErrOp)
                       : (Value *)CB;
      if (!Err->getType()->isIntegerTy()) {
        B.CreateBr(Cont);
        continue;
      }
      BasicBlock *Exit = BasicBlock::Create(Ctx, "uaccess.fault", F, Cont);
      B.CreateCondBr(B.CreateICmpNE(Err, ConstantInt::get(Err->getType(), 0)),
                     Exit, Cont);
      emitResolve(Exit, Cont);
      ++Done;
    }
    return Done;
  }

  // Routes each non-void callbr's default edge through a landing block
  // that spills the result to an alloca: the result is valid only on the
  // fallthrough path (indirect destinations never use it), and blocks are
  // split at yield points later, which would break dominance. All uses then
  // read the spill -- a PHI once per incoming block, as a load before the
  // PHI would not dominate it.
  void splitCallBrEdges(Function *F) {
    SmallVector<CallBrInst*, 8> CallBrs;
    for (BasicBlock &BB : *F) {
      if (auto *CBI = dyn_cast<CallBrInst>(BB.getTerminator())) {
        if (!CBI->getType()->isVoidTy()) CallBrs.push_back(CBI);
      }
    }
    for (CallBrInst *CBI : CallBrs) {
      BasicBlock *DefaultDest = CBI->getDefaultDest();
      BasicBlock *StoreBB = BasicBlock::Create(F->getContext(), CBI->getName() + ".landing", F, DefaultDest);
      IRBuilder<> StoreBuilder(StoreBB);

      AllocaInst *SpillAlloca = nullptr;
      if (!CBI->getType()->isVoidTy()) {
        IRBuilder<> AllocaBuilder(&F->getEntryBlock(), F->getEntryBlock().getFirstInsertionPt());
        SpillAlloca = AllocaBuilder.CreateAlloca(CBI->getType(), nullptr, CBI->getName() + ".callbr_spill");
        StoreBuilder.CreateStore(CBI, SpillAlloca);
      }

      StoreBuilder.CreateBr(DefaultDest);
      for (PHINode &PN : DefaultDest->phis()) {
        int idx = PN.getBasicBlockIndex(CBI->getParent());
        if (idx != -1) PN.setIncomingBlock(idx, StoreBB);
      }
      CBI->setDefaultDest(StoreBB);

      if (SpillAlloca) {
        SmallVector<User*, 8> Users(CBI->user_begin(), CBI->user_end());
        for (User *U : Users) {
          if (auto *UI = dyn_cast<Instruction>(U)) {
            if (UI->getParent() == StoreBB) continue;

            if (auto *PN = dyn_cast<PHINode>(UI)) {
              for (unsigned op = 0; op < PN->getNumIncomingValues(); ++op) {
                if (PN->getIncomingValue(op) == CBI) {
                  BasicBlock *IncomingBB = PN->getIncomingBlock(op);
                  if (IncomingBB == CBI->getParent()) continue;
                  IRBuilder<> LoadBuilder(IncomingBB, IncomingBB->getTerminator()->getIterator());
                  Value *Load = LoadBuilder.CreateLoad(CBI->getType(), SpillAlloca, CBI->getName() + ".callbr_reload");
                  PN->setIncomingValue(op, Load);
                }
              }
            } else {
              IRBuilder<> LoadBuilder(UI);
              UI->replaceUsesOfWith(CBI, LoadBuilder.CreateLoad(CBI->getType(), SpillAlloca, CBI->getName() + ".callbr_reload"));
            }
          }
        }
      }
    }
  }

  // The exception vectors are hardware entry, which nemoOS brings in. Linux's
  // C writes VBAR_EL1 only where Spectre-BHB picks a CPU's vectors
  // (this_cpu_set_vectors, inlined into spectre_bhb_enable_mitigation as each
  // file is compiled, so there is no function to split). Each such write
  // becomes a call to Support's nemo_vbar_el1_write, which installs nemoOS's
  // vectors of the kind Linux chose; Linux's choice and its record stay its own.
  bool routeVbarWrites(Module &M) {
    LLVMContext &Ctx = M.getContext();
    SmallVector<CallInst *, 4> Writes;
    for (Function &F : M)
      for (Instruction &I : instructions(F))
        if (auto *CI = dyn_cast<CallInst>(&I))
          if (auto *IA = dyn_cast<InlineAsm>(CI->getCalledOperand()))
            if (IA->getAsmString().trim().starts_with_insensitive(
                    "msr vbar_el1,") &&
                CI->arg_size() == 1)
              Writes.push_back(CI);
    if (Writes.empty())
      return false;
    Function *Write = M.getFunction("nemo_vbar_el1_write");
    if (!Write) {
      Write = Function::Create(
          FunctionType::get(Type::getVoidTy(Ctx), {Type::getInt64Ty(Ctx)},
                            false),
          GlobalValue::ExternalLinkage, "nemo_vbar_el1_write", M);
      Write->setMetadata("nemocps.support_boundary", MDNode::get(Ctx, {}));
    }
    for (CallInst *CI : Writes) {
      IRBuilder<> B(CI);
      Value *V = CI->getArgOperand(0);
      if (V->getType()->isPointerTy())
        V = B.CreatePtrToInt(V, Type::getInt64Ty(Ctx));
      else if (V->getType() != Type::getInt64Ty(Ctx))
        V = B.CreateZExtOrTrunc(V, Type::getInt64Ty(Ctx));
      B.CreateCall(Write, {V});
      errs() << "[NemoCPS] VBAR_EL1 write in " << CI->getFunction()->getName()
             << " routed to Support\n";
      CI->eraseFromParent();
    }
    return true;
  }

  // The boundary with Support: each function Support replaces becomes a
  // declaration Support defines, the ones Support calls being exported.
  // Scheduling and waking are replaced only at their core (__schedule,
  // try_to_wake_up), their Linux callers staying Linux's. CPU start, stop
  // and idle are hardware entry, the core already in the event loop: PSCI
  // CPU_ON hands over a frame, a dead core is parked in the loop rather than
  // powered off, head.S's spin-table pen does not exist here, and idle is the event loop.
  bool prepareBoundary(Module &M) {
    bool Changed = false;
    Changed |= splitSupportBoundary(
        M, "wake_up_new_task", "__nemo_linux_wake_up_new_task_impl", false);
    if (M.getFunction("start_kernel") &&
        !splitSupportBoundary(M, "__schedule", "__nemo_linux___schedule_impl",
                              false))
      report_fatal_error("NemoCPSPass: __schedule not found");
    if (M.getFunction("start_kernel") &&
        !splitSupportBoundary(M, "cpu_psci_cpu_boot",
                              "__nemo_linux_cpu_psci_cpu_boot_impl", false))
      report_fatal_error("NemoCPSPass: cpu_psci_cpu_boot not found");
    if (M.getFunction("start_kernel") &&
        !splitSupportBoundary(M, "cpu_psci_cpu_kill",
                              "__nemo_linux_cpu_psci_cpu_kill_impl", false))
      report_fatal_error("NemoCPSPass: cpu_psci_cpu_kill not found");
    if (M.getFunction("start_kernel") &&
        (!splitSupportBoundary(M, "smp_spin_table_cpu_prepare",
                               "__nemo_linux_smp_spin_table_cpu_prepare_impl", false) ||
         !splitSupportBoundary(M, "smp_spin_table_cpu_boot",
                               "__nemo_linux_smp_spin_table_cpu_boot_impl", false)))
      report_fatal_error("NemoCPSPass: smp_spin_table_cpu_prepare/boot not found");
    Changed |= splitSupportBoundary(
        M, "do_task_dead", "__nemo_linux_do_task_dead_impl", false);
    if (M.getFunction("start_kernel") &&
        !splitSupportBoundary(M, "cpu_startup_entry",
                              "__nemo_linux_cpu_startup_entry_impl", false))
      report_fatal_error("NemoCPSPass: cpu_startup_entry not found");
    if (M.getFunction("start_kernel") &&
        !splitSupportBoundary(M, "try_to_wake_up",
                              "__nemo_linux_try_to_wake_up_impl", false))
      report_fatal_error("NemoCPSPass: try_to_wake_up not found");
    if (M.getFunction("start_kernel"))
      Changed |= routeVbarWrites(M);
    Changed |= exportForBoundary(M);
    return Changed;
  }


  // The module is one of the vDSO's: it runs in user space and is not transformed.
  static bool isVdsoModule(Module &M) {
    std::string SrcFile = M.getSourceFileName();
    return SrcFile.find("vdso") != std::string::npos ||
           SrcFile.find("vgettimeofday") != std::string::npos ||
           SrcFile.find("vgetrandom") != std::string::npos;
  }

  // Runs the stage's first half: reading what Linux defines natively and, for
  // the Boundary half, splitting Support's functions off. False when the stage
  // ends there.
  bool prepareStages(Module &M, bool &Modified) {
    if (S == Whole) {
      loadNativeSymbols();
      collectNativeDeclarations(M);
      allowInlining(M);
    }
    if (S != Transform)
      Modified |= prepareBoundary(M);
    if (S == Boundary)
      return false;
    if (S == Transform) {
      loadNativeSymbols();
      collectNativeDeclarations(M);
      allowInlining(M);
    }
    return true;
  }

  // Support functions Linux can reach through a pointer: an indirect call
  // may enter one of these instead of a transformed function.
  void reportAddressTakenDeclarations(Module &M) {
    for (Function &F : M)
      if (F.isDeclaration() && !F.isIntrinsic() && F.hasAddressTaken())
        errs() << "[NemoCPS] address-taken declaration " << F.getName() << "\n";
  }

  // The prototype, the frame stack and Support's entry points every transformed
  // function is built against, made in the order the module's declarations come.
  TransformEnv beginTransformation(Module &M) {
    TransformEnv Env(M);
    LLVMContext &Ctx = Env.Ctx;
    Env.TFType = getOrCreateTaskFrameType(M);
    Type *TFPtrType = PointerType::getUnqual(Ctx);
    Env.I64Ty = Type::getInt64Ty(Ctx);
    Env.NSlots = NemoSlots;
    Env.SlotBase = Env.NSlots;
    SmallVector<Type *, 17> CPSParams(Env.NSlots, Env.I64Ty);
    CPSParams.push_back(TFPtrType);
    CPSParams.append(7, Env.I64Ty);
    Env.CPSFuncType = FunctionType::get(Type::getVoidTy(Ctx), CPSParams, false);
    errs() << "[NemoCPS] register ABI (ADR 015 stage A)\n";
    Env.Stack = frameStackGeometry();
    errs() << "[NemoCPS] frames on the task stack (ADR 015 stage B)\n";
    Env.HeapCall = M.getOrInsertFunction("nemo_cps_heap_call", Env.CPSFuncType);
    Env.AllocResumeCall =
        M.getOrInsertFunction("nemo_cps_alloc_resume", Env.CPSFuncType);
    CpsMap.clear();
    OriginalForCpsFunction.clear();
    Env.CPSRequiredSet = DenseSet<Function *>(CPSRequiredFunctions.begin(),
                                              CPSRequiredFunctions.end());
    return Env;
  }

  // The arguments of a CPS call: the caller's slots passed on as it received
  // them, then the frame and the registers. A return gives back the value
  // each kept slot came in with.
  SmallVector<Value *, 17> withSlots(TransformEnv &Env, IRBuilder<> &B, Function *Fn, ArrayRef<Value *> Abi, bool Return = false) {
    auto &Ctx = Env.Ctx;
    auto &I64Ty = Env.I64Ty;
    auto &NSlots = Env.NSlots;
    auto &SlotBase = Env.SlotBase;
    SmallVector<Value *, 17> V;
    auto It = SlotPlans.find(Fn);
    for (unsigned i = 0; i < NSlots; ++i) {
      if (It == SlotPlans.end() || !It->second.On) {
        V.push_back(Fn->getArg(i));
        continue;
      }
      SlotPlan &P = It->second;
      if (Return && P.Assigned[i])
        V.push_back(B.CreateLoad(I64Ty, B.CreateConstInBoundsGEP1_64(
                                            Type::getInt8Ty(Ctx), Fn->getArg(SlotBase),
                                            P.InF[i])));
      else
        V.push_back(B.CreateLoad(I64Ty, P.S[i]));
    }
    V.append(Abi.begin(), Abi.end());
    return V;
  }

  // Creates the function the original becomes: its attributes minus the
  // ones a state machine breaks, its blocks moved in, its debug intrinsics
  // dropped. The frame argument is marked 16-byte aligned -- a push places
  // a frame at a multiple of 16 below its parent and Support's frames come
  // from 16-byte classes or the stack -- so a push needs no masking.
  Function * createCpsFunction(TransformEnv &Env, Function *F) {
    auto &M = Env.M;
    auto &Ctx = Env.Ctx;
    auto &SlotBase = Env.SlotBase;
    auto &CPSFuncType = Env.CPSFuncType;
    std::string CpsName = F->getName().str() + "_cps";
    Function *FCps = M.getFunction(CpsName);
    if (!FCps) FCps = Function::Create(CPSFuncType, F->getLinkage(), CpsName, &M);
    else FCps->setLinkage(F->getLinkage());

    AttrBuilder AB(Ctx, F->getAttributes().getFnAttrs());
    AB.removeAttribute(Attribute::AllocSize);
    AB.removeAttribute(Attribute::Memory); 
    FCps->setAttributes(AttributeList::get(Ctx, AttributeList::FunctionIndex, AB));
    FCps->addParamAttr(SlotBase, Attribute::getWithAlignment(Ctx, Align(16)));

    if (!FCps->hasLocalLinkage()) FCps->setVisibility(GlobalValue::HiddenVisibility);

    SmallVector<BasicBlock *, 16> Blocks;
    for (BasicBlock &BB : *F) Blocks.push_back(&BB);
    for (BasicBlock *BB : Blocks) {
      BB->removeFromParent(); BB->insertInto(FCps);
    }

    SmallVector<Instruction*, 16> DbgInsts;
    for (BasicBlock &BB : *FCps) {
      for (Instruction &I : BB) {
        if (isa<DbgInfoIntrinsic>(&I)) DbgInsts.push_back(&I);
      }
    }
    for (Instruction *I : DbgInsts) I->eraseFromParent();
    return FCps;
  }

  // Builds the three ways into a function -- register entry, entry from
  // memory (state 0), and a resume state -- the first two meeting at the
  // original entry in one PHI per register argument (the memory side's
  // loads need the frame type, filled in once the frame's slots are). The
  // register entry, how most calls arrive, and state 0 are tested first on
  // their own, so the switch holds only resume states and its default is
  // unreachable (no range check, no last comparison); -1, the only negative state, is a sign test.
  void buildEntryDispatch(TransformEnv &Env, FrameWork &FW) {
    auto &Ctx = Env.Ctx;
    auto &TFType = Env.TFType;
    auto &SlotBase = Env.SlotBase;
    auto &F = FW.F;
    auto &FCps = FW.FCps;
    auto &FrameArg = FW.FrameArg;
    BasicBlock *EntryBB = &FCps->getEntryBlock();
    BasicBlock *SwitchBlock = BasicBlock::Create(Ctx, "cps_entry", FCps, EntryBB);
    IRBuilder<> SwitchBuilder(SwitchBlock);
    Value *StateVal = SwitchBuilder.CreateLoad(Type::getInt32Ty(Ctx), SwitchBuilder.CreateStructGEP(TFType, FrameArg, 2), "state");
    SwitchInst *SI = SwitchBuilder.CreateSwitch(StateVal, EntryBB);

    SmallVector<PHINode *, 8> RegArgs;
    BasicBlock *MemEntryBB =
        BasicBlock::Create(Ctx, "cps_mem_entry", FCps, EntryBB);
    BasicBlock *RegEntryBB =
        BasicBlock::Create(Ctx, "cps_reg_entry", FCps, EntryBB);
    BasicBlock *ResumeBB = BasicBlock::Create(Ctx, "cps_resume", FCps, EntryBB);
    BasicBlock *StatesBB = BasicBlock::Create(Ctx, "cps_states", FCps, EntryBB);
    BasicBlock *NoStateBB = BasicBlock::Create(Ctx, "cps_no_state", FCps, EntryBB);
    new UnreachableInst(Ctx, NoStateBB);
    SI->setDefaultDest(NoStateBB);
    SI->removeFromParent();
    SI->insertInto(StatesBB, StatesBB->end());
    IRBuilder<> ZB(ResumeBB);
    ZB.CreateCondBr(ZB.CreateICmpEQ(StateVal, ZB.getInt32(0)), MemEntryBB,
                    StatesBB);
    IRBuilder<> EB(SwitchBlock);
    EB.CreateCondBr(
        EB.CreateICmpSLT(StateVal, ConstantInt::get(Type::getInt32Ty(Ctx), 0)),
        RegEntryBB, ResumeBB);
    IRBuilder<> RB(RegEntryBB);
    unsigned Index = 0;
    for (Argument &OldArg : F->args()) {
      PHINode *PN = nullptr;
      if (isRegisterArg(OldArg.getType(), Index)) {
        Value *R = FCps->getArg(SlotBase + 1 + Index);
        if (OldArg.getType()->isPointerTy())
          R = RB.CreateIntToPtr(R, OldArg.getType());
        else
          R = RB.CreateTrunc(R, OldArg.getType());
        PN = PHINode::Create(OldArg.getType(), 2, OldArg.getName(),
                             EntryBB->begin());
        PN->addIncoming(R, RegEntryBB);
        PN->addIncoming(PoisonValue::get(OldArg.getType()), MemEntryBB);
        OldArg.replaceAllUsesWith(PN);
      }
      RegArgs.push_back(PN);
      ++Index;
    }
    RB.CreateBr(EntryBB);
    BranchInst::Create(EntryBB, MemEntryBB);
    FW.EntryBB = EntryBB;
    FW.SwitchBlock = SwitchBlock;
    FW.SI = SI;
    FW.RegArgs = RegArgs;
    FW.MemEntryBB = MemEntryBB;
  }

  // Makes the code after every call that enters transformed code a block of
  // its own, entered by its resume state.
  void splitAtYieldPoints(FrameWork &FW) {
    auto &FCps = FW.FCps;
    SmallVector<CallInst *, 8> YieldPoints;
    for (BasicBlock &BB : *FCps) {
      for (Instruction &I : BB) {
        if (auto *CI = dyn_cast<CallInst>(&I)) {
          if (CI->isInlineAsm() || isa<IntrinsicInst>(CI)) continue;
          Function *Callee = CI->getCalledFunction();
          if (Callee && Callee->isIntrinsic()) continue;
          if (isUsedByInlineAsmImmediate(CI)) continue;
          if (isNativeCallee(Callee)) continue;
          if (!Callee) {
            if (const Function *T = nativeTargetOf(CI->getCalledOperand())) {
              errs() << "[NemoCPS] native indirect call to " << T->getName()
                     << " in " << FCps->getName() << "\n";
              continue;
            }
          }
          YieldPoints.push_back(CI);
        }
      }
    }

    SmallVector<BasicBlock *, 8> ContBlocks;
    for (CallInst *CI : YieldPoints) {
      BasicBlock *BB = CI->getParent();
      ContBlocks.push_back(BB->splitBasicBlock(CI->getNextNode(), BB->getName() + ".cont"));
    }
    FW.YieldPoints = YieldPoints;
    FW.ContBlocks = ContBlocks;
  }

  // Collects the values live across a yield point, in program order (the
  // order of demotion is the order of the frame's slots, and the build must
  // be reproducible). A PHI stays a PHI -- none of its incoming edges is
  // cut, as a yield point's block branches only to its continuation -- and
  // is demoted like any value, stored once after its block's PHIs;
  // DemotePHIToStack would not do, its slot being the incoming value
  // rewritten on every edge, so a later use would read the next iteration's.
  void collectValuesToSpill(FrameWork &FW) {
    auto &FCps = FW.FCps;
    auto &YieldPoints = FW.YieldPoints;
    auto &Crossing = FW.Crossing;
    SmallVector<Instruction *, 32> Values;
    for (BasicBlock &BB : *FCps)
      for (Instruction &I : BB)
        if (Crossing.count(&I) &&
            !(isa<CallInst>(&I) &&
              std::find(YieldPoints.begin(), YieldPoints.end(),
                        cast<CallInst>(&I)) != YieldPoints.end()))
          Values.push_back(&I);
    FW.Values = Values;
  }

  // Takes out of Values those every state can compute again after the call
  // instead of keeping in the frame (NEMO_CPS_REMAT=0 keeps them, =kept
  // also computes from kept values). Decided against the values that stay,
  // so a recomputed value never makes one cross that did not; one recomputed
  // from another recomputed value is copied down to what stays, and a PHI
  // with two entries for one block gets one copy, as both must see it.
  void rematerialiseValues(FrameWork &FW) {
    auto &F = FW.F;
    auto &FCps = FW.FCps;
    auto &FrameArg = FW.FrameArg;
    auto &Values = FW.Values;
    static const bool Remat = [] {
      const char *E = getenv("NEMO_CPS_REMAT");
      return !E || StringRef(E) != "0";
    }();
    if (Remat) {
      SmallPtrSet<Instruction *, 32> Kept(Values.begin(), Values.end());
      SmallVector<Instruction *, 32> Again;
      static const StringSet<> Skip = [] {
        StringSet<> K;
        SmallVector<StringRef, 8> Parts;
        if (const char *E = getenv("NEMO_CPS_REMAT_SKIP"))
          StringRef(E).split(Parts, ',', -1, false);
        for (StringRef P : Parts) K.insert(P.trim());
        return K;
      }();
      if (!Skip.contains(F->getName()))
        for (Instruction *I : Values)
          if (!isa<PHINode>(I) && rematerialisable(I, FrameArg, Kept))
            Again.push_back(I);
      for (Instruction *I : Again) Kept.erase(I);
      for (Instruction *I : Again) {
        SmallVector<Use *, 8> Far;
        for (Use &U : I->uses())
          if (auto *UI = dyn_cast<Instruction>(U.getUser()))
            if (UI->getParent() != I->getParent() || isa<PHINode>(UI))
              Far.push_back(&U);
        DenseMap<std::pair<PHINode *, BasicBlock *>, Value *> PerEdge;
        for (Use *U : Far) {
          auto *UI = cast<Instruction>(U->getUser());
          if (auto *PN = dyn_cast<PHINode>(UI)) {
            BasicBlock *In = PN->getIncomingBlock(*U);
            Value *&C = PerEdge[{PN, In}];
            if (!C) C = rematerialise(I, In->getTerminator(), Kept);
            U->set(C);
          } else {
            U->set(rematerialise(I, UI, Kept));
          }
        }
        ++RematValues;
        if (getenv("NEMO_CPS_REMAT_LIST") && isa<CastInst>(I)) {
          errs() << "[NemoCPS] remat cast in " << FCps->getName() << ": ";
          I->print(errs());
          errs() << " <- ";
          I->getOperand(0)->print(errs());
          errs() << "\n";
        }
      }
      SmallVector<Instruction *, 32> Stay;
      for (Instruction *I : Values)
        if (Kept.count(I)) Stay.push_back(I);
      Values.swap(Stay);
    }
  }

  // Counts what the spilled values are, for NEMO_CPS_SPILL_STATS.
  void countSpillKinds(FrameWork &FW) {
    auto &FCps = FW.FCps;
    auto &FrameArg = FW.FrameArg;
    auto &Values = FW.Values;
    if (getenv("NEMO_CPS_SPILL_STATS"))
      for (Instruction *I : Values) {
        std::string K = I->getOpcodeName();
        if (auto *L = dyn_cast<LoadInst>(I)) {
          Value *P = L->getPointerOperand()->stripPointerCasts();
          K += isa<GlobalValue>(P) ? ".global" : P == FrameArg ? ".frame" : isa<Argument>(P) ? ".arg" : "";
        }
        if (isa<PHINode>(I) && I->getParent() == &FCps->getEntryBlock()) K += ".entry";
        if (isa<CallInst>(I)) K += cast<CallInst>(I)->isInlineAsm() ? ".asm" : ".call";
        ++SpillKinds[K];
      }
  }

  // Moves the most-read crossing values from the frame to the s0..s8 slots
  // (NEMO_CPS_SLOTS_KEPT, at most 9), only in a function whose every yield
  // enters a transformed function directly, and only a value with
  // NEMO_CPS_SLOTS_MINUSES far uses -- one read costs a store and a load in
  // the frame and again as a slot; off by default, the kept values measured
  // gained less than the reloads and dispatch they cost. A candidate is
  // stored at its definition, read from the slot past it; a fresh entry keeps what the slots came in with, a retry what was kept.
  void keepValuesInSlots(TransformEnv &Env, FrameWork &FW) {
    auto &Ctx = Env.Ctx;
    auto &I64Ty = Env.I64Ty;
    auto &NSlots = Env.NSlots;
    auto &CPSRequiredSet = Env.CPSRequiredSet;
    auto &FCps = FW.FCps;
    auto &EntryBB = FW.EntryBB;
    auto &SwitchBlock = FW.SwitchBlock;
    auto &MemEntryBB = FW.MemEntryBB;
    auto &AllocaPoint = FW.AllocaPoint;
    auto &YieldPoints = FW.YieldPoints;
    auto &Values = FW.Values;
    static const unsigned MaxKept = [] {
      const char *E = getenv("NEMO_CPS_SLOTS_KEPT");
      unsigned N = 0;
      if (E) StringRef(E).getAsInteger(10, N);
      return std::min(N, 9u);
    }();
    if (MaxKept && !YieldPoints.empty()) {
      bool AllDirect = !YieldPoints.empty();
      for (CallInst *Y : YieldPoints) {
        Function *G = Y->getCalledFunction();
        if (!G || G->isVarArg() || !CPSRequiredSet.count(G) ||
            Y->getFunctionType() != G->getFunctionType()) {
          AllDirect = false;
          break;
        }
      }
      SmallVector<std::pair<unsigned, Instruction *>, 16> Cand;
      if (AllDirect)
        for (Instruction *I : Values) {
          Type *T = I->getType();
          if (!(T->isPointerTy() ||
                (T->isIntegerTy() && T->getIntegerBitWidth() <= 64)))
            continue;
          unsigned Far = 0;
          for (Use &U : I->uses())
            if (auto *UI = dyn_cast<Instruction>(U.getUser()))
              if (UI->getParent() != I->getParent() || isa<PHINode>(UI)) ++Far;
          static const unsigned MinFar = [] {
            const char *E = getenv("NEMO_CPS_SLOTS_MINUSES");
            unsigned N = 2;
            if (E) StringRef(E).getAsInteger(10, N);
            return N;
          }();
          if (Far >= MinFar) Cand.push_back({Far, I});
        }
      std::stable_sort(Cand.begin(), Cand.end(),
                       [](auto &A, auto &B) { return A.first > B.first; });
      if (Cand.size() > MaxKept) Cand.resize(MaxKept);
      {
        SlotPlan &P = SlotPlans[FCps];
        P.On = true;
        P.MemEntry = MemEntryBB;
        if (!Cand.empty()) ++SlottedFunctions;
        IRBuilder<> AB(&*AllocaPoint);
        for (unsigned k = 0; k < NSlots; ++k) {
          P.S[k] = AB.CreateAlloca(I64Ty, nullptr, "slot" + Twine(k));
          P.S[k]->setMetadata("nemocps.slotvar", MDNode::get(Ctx, {}));
          P.SaveA[k] = AB.CreateAlloca(I64Ty, nullptr, "slot_save" + Twine(k));
        }
        IRBuilder<> EB(SwitchBlock->getTerminator());
        for (unsigned k = 0; k < NSlots; ++k)
          EB.CreateStore(FCps->getArg(k), P.S[k]);
        SmallPtrSet<Instruction *, 16> Moved;
        for (unsigned j = 0; j < Cand.size(); ++j) {
          Instruction *I = Cand[j].second;
          P.Assigned[j] = true;
          P.InA[j] = AB.CreateAlloca(I64Ty, nullptr, "slot_in" + Twine(j));
          ++SlottedValues;
          Moved.insert(I);
          SmallVector<Use *, 8> Far;
          for (Use &U : I->uses())
            if (auto *UI = dyn_cast<Instruction>(U.getUser()))
              if (UI->getParent() != I->getParent() || isa<PHINode>(UI))
                Far.push_back(&U);
          Type *T = I->getType();
          auto fromSlot = [&](IRBuilder<> &B) -> Value * {
            Value *L = B.CreateLoad(I64Ty, P.S[j], I->getName() + ".slot");
            return T->isPointerTy() ? B.CreateIntToPtr(L, T)
                                    : B.CreateTrunc(L, T);
          };
          DenseMap<std::pair<PHINode *, BasicBlock *>, Value *> PerEdge;
          for (Use *U : Far) {
            auto *UI = cast<Instruction>(U->getUser());
            if (auto *PN = dyn_cast<PHINode>(UI)) {
              BasicBlock *In = PN->getIncomingBlock(*U);
              Value *&L = PerEdge[{PN, In}];
              if (!L) { IRBuilder<> B(In->getTerminator()); L = fromSlot(B); }
              U->set(L);
            } else {
              IRBuilder<> B(UI);
              U->set(fromSlot(B));
            }
          }
          BasicBlock::iterator At = std::next(I->getIterator());
          if (isa<PHINode>(I)) At = I->getParent()->getFirstInsertionPt();
          IRBuilder<> DB(I->getParent(), At);
          DB.CreateStore(T->isPointerTy() ? DB.CreatePtrToInt(I, I64Ty)
                                          : DB.CreateZExt(I, I64Ty),
                         P.S[j]);
        }
        IRBuilder<> FB(&*EntryBB->getFirstInsertionPt());
        for (unsigned j = 0; j < Cand.size(); ++j)
          FB.CreateStore(FB.CreateLoad(I64Ty, P.S[j]), P.InA[j]);
        SmallVector<Instruction *, 32> Rest;
        for (Instruction *I : Values)
          if (!Moved.count(I)) Rest.push_back(I);
        Values.swap(Rest);
      }
    }
  }

  // Stores the values that still cross a call in frame slots, so a
  // continuation entered from the dispatch finds them in the frame. The
  // sunk placement -- before each call they cross, not after their
  // definition -- is demoteSunk's; NEMO_CPS_SINK_SPILLS=0 demotes at the
  // definition, as DemoteRegToStack does.
  void spillValues(FrameWork &FW) {
    auto &FCps = FW.FCps;
    auto &SI = FW.SI;
    auto &AllocaPoint = FW.AllocaPoint;
    auto &YieldPoints = FW.YieldPoints;
    auto &ContBlocks = FW.ContBlocks;
    auto &Values = FW.Values;
    static const bool Sink = [] {
      const char *E = getenv("NEMO_CPS_SINK_SPILLS");
      return !E || StringRef(E) != "0";
    }();
    if (Sink && !Values.empty()) {
      demoteSunk(FCps, SI, YieldPoints, ContBlocks, Values, AllocaPoint,
                 SunkValues, AtDefValues);
    } else {
      for (Instruction *I : Values) DemoteRegToStack(*I, false, AllocaPoint);
    }
  }

  // Chooses the frame type: what a state entered from the dispatch cannot
  // recompute must be in the frame -- the arguments (a fresh entry from
  // memory has nothing else), the allocas, each aggregate call's result,
  // an aggregate return's slot, and the results of demoted yield points.
  void layoutFrame(TransformEnv &Env, FrameWork &FW) {
    auto &M = Env.M;
    auto &Ctx = Env.Ctx;
    auto &DL = Env.DL;
    auto &F = FW.F;
    auto &FCps = FW.FCps;
    auto &YieldPoints = FW.YieldPoints;
    auto &Crossing = FW.Crossing;
    SmallVector<CallInst *, 4> YieldPointsToDemote;
    for (CallInst *CI : YieldPoints)
      if (Crossing.count(CI)) YieldPointsToDemote.push_back(CI);

    SmallVector<AllocaInst *, 16> Allocas;
    for (BasicBlock &BB : *FCps) {
      for (Instruction &I : BB) {
        if (auto *AI = dyn_cast<AllocaInst>(&I)) {
          if (AI->getMetadata("nemocps.slotvar")) continue;
          if (isa<ConstantInt>(AI->getArraySize())) Allocas.push_back(AI);
        }
      }
    }
    SmallVector<unsigned, 16> AllocaField;
    SmallVector<Type *, 16> LocalTypes = frameFields(Allocas, DL, AllocaField);
    const unsigned NumAllocaFields = LocalTypes.size();

    SmallVector<CallInst *, 4> AggCalls;
    for (BasicBlock &BB : *FCps) {
      for (Instruction &I : BB) {
        if (auto *CI = dyn_cast<CallInst>(&I)) {
          if (isAggregateType(CI->getType())) {
            AggCalls.push_back(CI);
            LocalTypes.push_back(CI->getType());
          }
        }
      }
    }

    SmallVector<Type *, 8> ArgTypes;
    for (Argument &Arg : F->args()) ArgTypes.push_back(Arg.getType());
    bool IsVarArg = F->isVarArg();

    for (CallInst *CI : YieldPointsToDemote) LocalTypes.push_back(CI->getType());

    unsigned AggregateReturnSlotIndex = 0;
    if (isAggregateType(F->getReturnType())) {
      AggregateReturnSlotIndex = 1 + (IsVarArg ? 1 : 0) +
                                 ArgTypes.size() + LocalTypes.size();
      LocalTypes.push_back(Type::getInt64Ty(Ctx));
    }

    StructType *FrameTy = getOrCreateFunctionFrameType(F, M, ArgTypes,
                                                        LocalTypes, IsVarArg);

    uint64_t FrameSize = frameBytes(getFixedAllocSize(DL, FrameTy, F->getName()));
    errs() << "[NemoCPS-Telemetry]     * CPS Target: " << F->getName() << " (Slab Frame allocation size = " << FrameSize << ")\n";
    FW.YieldPointsToDemote = YieldPointsToDemote;
    FW.Allocas = Allocas;
    FW.AllocaField = AllocaField;
    FW.LocalTypes = LocalTypes;
    FW.NumAllocaFields = NumAllocaFields;
    FW.AggCalls = AggCalls;
    FW.ArgTypes = ArgTypes;
    FW.IsVarArg = IsVarArg;
    FW.AggregateReturnSlotIndex = AggregateReturnSlotIndex;
    FW.FrameTy = FrameTy;
    FW.FrameSize = FrameSize;
  }

  // Makes the arguments and allocas fields of the frame: every use of an
  // original argument or alloca becomes a load or GEP of the frame, a
  // memory entry reads the register arguments back out of it, and the
  // slot plan's In/Save fields learn their offsets here.
  void bindFrameFields(TransformEnv &Env, FrameWork &FW) {
    auto &Ctx = Env.Ctx;
    auto &DL = Env.DL;
    auto &TFType = Env.TFType;
    auto &F = FW.F;
    auto &FCps = FW.FCps;
    auto &FrameArg = FW.FrameArg;
    auto &EntryBB = FW.EntryBB;
    auto &MemEntryBB = FW.MemEntryBB;
    auto &RegArgs = FW.RegArgs;
    auto &Allocas = FW.Allocas;
    auto &AllocaField = FW.AllocaField;
    auto &ArgTypes = FW.ArgTypes;
    auto &IsVarArg = FW.IsVarArg;
    auto &AggregateReturnSlotIndex = FW.AggregateReturnSlotIndex;
    auto &FrameTy = FW.FrameTy;
    if (AggregateReturnSlotIndex) {
      IRBuilder<> EntryBuilder(&*EntryBB->getFirstInsertionPt());
      Value *ReturnSlot = EntryBuilder.CreateLoad(
          Type::getInt64Ty(Ctx),
          EntryBuilder.CreateStructGEP(TFType, FrameArg, 5));
      EntryBuilder.CreateStore(
          ReturnSlot,
          EntryBuilder.CreateStructGEP(FrameTy, FrameArg,
                                       AggregateReturnSlotIndex));
    }

    {
      IRBuilder<> MB(MemEntryBB->getTerminator());
      for (unsigned i = 0; i < RegArgs.size(); ++i)
        if (PHINode *PN = RegArgs[i])
          PN->setIncomingValueForBlock(
              MemEntryBB,
              MB.CreateLoad(PN->getType(),
                            MB.CreateStructGEP(FrameTy, FrameArg,
                                               1 + (IsVarArg ? 1 : 0) + i)));
    }

    unsigned ArgIdx = 0;
    for (Argument &OldArg : F->args()) {
      unsigned FieldIdx = 1 + (IsVarArg ? 1 : 0) + ArgIdx;
      rewriteUses(&OldArg, [&](Instruction *UI) { return UI->getFunction() == FCps; },
                  [&](IRBuilder<> &B) {
                    return B.CreateLoad(OldArg.getType(),
                                        B.CreateStructGEP(FrameTy, FrameArg, FieldIdx));
                  });
      ArgIdx++;
    }

    unsigned AllocIdx = 0;
    for (AllocaInst *AI : Allocas) {
      unsigned FieldIdx = 1 + (IsVarArg ? 1 : 0) + ArgTypes.size() + AllocaField[AllocIdx];
      if (auto It = SlotPlans.find(FCps); It != SlotPlans.end()) {
        int Off = (int)DL.getStructLayout(FrameTy)->getElementOffset(FieldIdx);
        for (unsigned k = 0; k < 9; ++k) {
          if (It->second.InA[k] == AI) It->second.InF[k] = Off;
          if (It->second.SaveA[k] == AI) It->second.SaveF[k] = Off;
        }
      }
      rewriteUses(AI, [](Instruction *) { return true; },
                  [&](IRBuilder<> &B) { return B.CreateStructGEP(FrameTy, FrameArg, FieldIdx); });
      AI->eraseFromParent();
      AllocIdx++;
    }
  }

  // Makes every return enter the parent's handler directly, with the
  // result in r0, the only place a transformed parent and Support's
  // handlers read it; an aggregate result is stored through the frame's
  // return slot first. A frame on its task's stack was placed under its
  // parent -- the same task's -- so there is nothing to install and
  // nothing to free; a heap frame's parent is a bridge (nemo_call_frame)
  // that frees it and resumes the real parent through the trampoline.
  void lowerReturns(TransformEnv &Env, FrameWork &FW) {
    auto &Ctx = Env.Ctx;
    auto &DL = Env.DL;
    auto &TFType = Env.TFType;
    auto &I64Ty = Env.I64Ty;
    auto &CPSFuncType = Env.CPSFuncType;
    auto &FCps = FW.FCps;
    auto &FrameArg = FW.FrameArg;
    auto &AggregateReturnSlotIndex = FW.AggregateReturnSlotIndex;
    auto &FrameTy = FW.FrameTy;
    SmallVector<ReturnInst *, 4> Returns;
    for (BasicBlock &BB : *FCps) {
      for (Instruction &I : BB) {
        if (auto *RI = dyn_cast<ReturnInst>(&I)) Returns.push_back(RI);
      }
    }

    for (ReturnInst *RI : Returns) {
      IRBuilder<> RetBuilder(RI);
      Value *RetVal = RI->getReturnValue();
      Value *CastRetVal = nullptr;

      Type *IntPtrTy = DL.getIntPtrType(Ctx);

      if (RetVal) {
        if (RetVal->getType()->isPointerTy()) {
          CastRetVal = RetBuilder.CreatePtrToInt(RetVal, Type::getInt64Ty(Ctx)); 
        } else if (RetVal->getType()->isIntegerTy()) {
          CastRetVal = RetBuilder.CreateZExtOrTrunc(RetVal, Type::getInt64Ty(Ctx));
        } else if (isAggregateType(RetVal->getType())) {
          Value *ReturnSlot = RetBuilder.CreateLoad(
              Type::getInt64Ty(Ctx),
              RetBuilder.CreateStructGEP(FrameTy, FrameArg,
                                         AggregateReturnSlotIndex));
          Value *RetPtr = RetBuilder.CreateIntToPtr(
              ReturnSlot, PointerType::getUnqual(Ctx));
          RetBuilder.CreateStore(RetVal, RetPtr);
        }
      }

      Value *ParentJob = RetBuilder.CreateLoad(PointerType::getUnqual(Ctx), RetBuilder.CreateStructGEP(TFType, FrameArg, 1));

      SmallVector<Value *, 8> Args(8, PoisonValue::get(I64Ty));
      Value *ParentHandler = RetBuilder.CreateLoad(
          PointerType::getUnqual(Ctx),
          RetBuilder.CreateStructGEP(TFType, ParentJob, 0));
      Args[0] = ParentJob;
      if (CastRetVal) Args[1] = CastRetVal;
      RetBuilder.CreateCall(CPSFuncType, ParentHandler, withSlots(Env, RetBuilder, FCps, Args, true))
          ->setTailCallKind(CallInst::TCK_MustTail);
      RetBuilder.CreateRetVoid();
      RI->eraseFromParent();
    }
  }

  // Whether a call's first NArgs arguments all go in registers: the heap
  // path that re-enters once Support has the frame (nemo_cps_alloc_resume)
  // passes them in x1..x6 and the callee in x7, so more than six arguments
  // or one that is not a register argument cannot take that path.
  bool canAllocResume(CallWork &CW, unsigned NArgs) {
    auto &CI = CW.CI;
    if (NArgs > NemoRegArgs - 1) return false;
    for (unsigned i = 0; i < NArgs; ++i)
      if (!isRegisterArg(CI->getArgOperand(i)->getType(), i)) return false;
    return true;
  }

  // The arguments of nemo_cps_heap_frame: how much to allocate, this
  // frame (Support writes it as the child's parent), and the callee.
  SmallVector<Value *, 3> allocArgs(StateWork &SW, CallWork &CW, Value *Size) {
    auto &FrameArg = SW.FrameArg;
    auto &CalleeCps = CW.CalleeCps;
    return {Size, FrameArg, CalleeCps};
  }

  // Where a variadic callee's payload starts: past the callee's actual
  // frame, which for a callee this module only declares is known only from
  // its stamp (the eight bytes before its entry) and is never less than the
  // prototype's static size; 16-aligned.
  Value * dynPayloadBase(TransformEnv &Env, CallWork &CW, IRBuilder<> &B) {
    auto &Ctx = Env.Ctx;
    auto &I64Ty = Env.I64Ty;
    auto &CalleeCps = CW.CalleeCps;
    auto &PayloadBase = CW.PayloadBase;
    Value *St = B.CreateLoad(
        I64Ty, B.CreateConstGEP1_64(Type::getInt8Ty(Ctx), CalleeCps,
                                    (uint64_t)-8));
    Value *Stamped = B.CreateSelect(
        B.CreateICmpEQ(B.CreateLShr(St, 32),
                       ConstantInt::get(I64Ty, 0x4e435053)),
        B.CreateAnd(St, ConstantInt::get(I64Ty, 0xffffffffULL)),
        ConstantInt::get(I64Ty, 0));
    Value *Static = ConstantInt::get(I64Ty, PayloadBase);
    Value *Max = B.CreateSelect(B.CreateICmpUGT(Stamped, Static), Stamped, Static);
    return B.CreateAnd(B.CreateAdd(Max, ConstantInt::get(I64Ty, 15)),
                       ConstantInt::get(I64Ty, ~15ULL));
  }

  // The size of the frame to allocate for the callee: the fixed size, or,
  // for a variadic callee whose frame size is only stamped, the payload
  // base plus the payload's length, computed at run time.
  Value * allocSize(TransformEnv &Env, CallWork &CW, IRBuilder<> &B) {
    auto &I64Ty = Env.I64Ty;
    auto &FrameSize = CW.FrameSize;
    auto &DynVarArg = CW.DynVarArg;
    auto &PayloadLen = CW.PayloadLen;
    if (!DynVarArg) return ConstantInt::get(I64Ty, FrameSize);
    return B.CreateAdd(dynPayloadBase(Env, CW, B), ConstantInt::get(I64Ty, PayloadLen));
  }

  // Takes the child's frame through Support (nemo_cps_alloc_resume) and
  // comes back to a state of its own: Support allocates the frame, leaves
  // the callee at +0 and the arguments at +48.., and re-enters this
  // function at a fresh state with the frame in r0, which reads them back
  // before the call writes its header and slots. Retry state, alloc size
  // and saved slots go in the TaskFrame's fields; register arguments are
  // stored to the frame first, for a retry from memory.
  void emitAllocResume(TransformEnv &Env, StateWork &SW, CallWork &CW, IRBuilder<> &HB, unsigned NArgs) {
    auto &Ctx = Env.Ctx;
    auto &TFType = Env.TFType;
    auto &I64Ty = Env.I64Ty;
    auto &SlotBase = Env.SlotBase;
    auto &AllocResumeCall = Env.AllocResumeCall;
    auto &CtxData = SW.CtxData;
    auto &FCps = SW.FCps;
    auto &FrameArg = SW.FrameArg;
    auto &AllocStateNext = SW.AllocStateNext;
    auto &AllocResumes = SW.AllocResumes;
    auto &CI = CW.CI;
    auto &CalleeCps = CW.CalleeCps;
    auto &AllocSuccessBB = CW.AllocSuccessBB;
    auto &IndirectCps = CW.IndirectCps;
    auto &ResumedBB = CW.ResumedBB;
    auto &ResumedChild = CW.ResumedChild;
    auto &ResumedCallee = CW.ResumedCallee;
    auto &ResumedIndirect = CW.ResumedIndirect;
    auto &ResumedArgs = CW.ResumedArgs;
    Value *Retry;
    if (CtxData.InEntryRegion.count(CI)) {
      for (unsigned i = 0; i < CtxData.RegArgs.size(); ++i)
        if (PHINode *A = CtxData.RegArgs[i])
          HB.CreateStore(A, HB.CreateStructGEP(
                                CtxData.FrameTy, FrameArg,
                                1 + (CtxData.IsVarArg ? 1 : 0) + i));
      Retry = HB.getInt32(0);
    } else {
      Retry = HB.CreateLoad(Type::getInt32Ty(Ctx),
                            HB.CreateStructGEP(TFType, FrameArg, 2));
    }
    unsigned AllocState = AllocStateNext++;
    SW.SaveSlots(HB);
    HB.CreateStore(SW.Flagged(HB, Retry), HB.CreateStructGEP(TFType, FrameArg, 4));
    HB.CreateStore(allocSize(Env, CW, HB),
                   HB.CreateStructGEP(TFType, FrameArg, 5));
    HB.CreateStore(SW.Flagged(HB, HB.getInt32(AllocState)),
                   HB.CreateStructGEP(TFType, FrameArg, 2));
    SmallVector<Value *, 8> HArgs(8, PoisonValue::get(I64Ty));
    HArgs[0] = FrameArg;
    for (unsigned i = 0; i < NArgs; ++i) {
      Value *A = CI->getArgOperand(i);
      HArgs[1 + i] = A->getType()->isPointerTy()
                         ? HB.CreatePtrToInt(A, I64Ty)
                         : HB.CreateZExt(A, I64Ty);
    }
    HArgs[7] = HB.CreatePtrToInt(CalleeCps, I64Ty);
    HB.CreateCall(AllocResumeCall, withSlots(Env, HB, FCps, HArgs))
        ->setTailCallKind(CallInst::TCK_MustTail);
    HB.CreateRetVoid();

    ResumedBB = BasicBlock::Create(Ctx, "alloc_resumed", FCps);
    AllocResumes.push_back({AllocState, ResumedBB});
    IRBuilder<> RB(ResumedBB);
    ResumedChild = RB.CreateIntToPtr(FCps->getArg(SlotBase + 1),
                                     PointerType::getUnqual(Ctx));
    for (unsigned i = 0; i < NArgs; ++i) {
      Type *Ty = CI->getArgOperand(i)->getType();
      Value *W = RB.CreateLoad(
          I64Ty, RB.CreateConstGEP1_64(Type::getInt8Ty(Ctx),
                                       ResumedChild, 48 + 8 * i));
      ResumedArgs.push_back(Ty->isPointerTy()
                                ? RB.CreateIntToPtr(W, Ty)
                                : RB.CreateTrunc(W, Ty));
    }
    ResumedCallee = RB.CreateLoad(PointerType::getUnqual(Ctx),
                                  ResumedChild);
    if (IndirectCps) {
      BasicBlock *StampBB = BasicBlock::Create(Ctx, "alloc_resumed_stamp", FCps);
      BasicBlock *KnownBB = BasicBlock::Create(Ctx, "alloc_resumed_known", FCps);
      RB.CreateCondBr(
          RB.CreateICmpUGT(RB.CreatePtrToInt(ResumedCallee, I64Ty),
                           ConstantInt::get(I64Ty, 4096)),
          StampBB, KnownBB);
      IRBuilder<> SB(StampBB);
      Value *St = SB.CreateLoad(
          I64Ty, SB.CreateConstGEP1_64(Type::getInt8Ty(Ctx),
                                       ResumedCallee, (uint64_t)-8));
      Value *IsCps = SB.CreateICmpEQ(SB.CreateLShr(St, 32),
                                     ConstantInt::get(I64Ty, 0x4e435053));
      SB.CreateBr(KnownBB);
      RB.SetInsertPoint(KnownBB);
      PHINode *K = RB.CreatePHI(Type::getInt1Ty(Ctx), 2);
      K->addIncoming(IsCps, StampBB);
      K->addIncoming(RB.getFalse(), ResumedBB);
      ResumedIndirect = K;
    }
    RB.CreateBr(AllocSuccessBB);
    ResumedBB = RB.GetInsertBlock();
  }

  // Decides what a call enters: a transformed callee whose prototype the
  // call agrees with is entered with its arguments in registers; anything
  // else -- Support's functions, a native adapter, an indirect target --
  // from memory, with a frame shaped from the call's own prototype. The
  // task the child inherits is read before any of the child's header is
  // written: between two of those stores the backend could not pair them.
  void resolveCallee(TransformEnv &Env, StateWork &SW, CallWork &CW) {
    auto &M = Env.M;
    auto &Ctx = Env.Ctx;
    auto &FCps = SW.FCps;
    auto &CI = CW.CI;
    auto &Builder = CW.Builder;
    auto &CalleeVal = CW.CalleeVal;
    auto &OwnTask = CW.OwnTask;
    auto &Callee = CW.Callee;
    auto &CalleeKey = CW.CalleeKey;
    auto &CalleeCps = CW.CalleeCps;
    auto &CalleeFrameTy = CW.CalleeFrameTy;
    auto &CalleeIsVarArg = CW.CalleeIsVarArg;
    auto &CalleeFixedArgs = CW.CalleeFixedArgs;
    auto &RegCall = CW.RegCall;
    CalleeVal = CI->getCalledOperand();
    OwnTask = spEl0(Builder);
    Callee = dyn_cast<Function>(CalleeVal);
    CalleeKey = Callee;
    if (Callee && !CpsMap.count(Callee)) {
      auto OriginalIt = OriginalForCpsFunction.find(Callee);
      if (OriginalIt != OriginalForCpsFunction.end())
        CalleeKey = OriginalIt->second;
    }
    CalleeFixedArgs = CI->arg_size();

    if (CalleeKey && CpsMap.count(CalleeKey)) {
      RegCall = CI->getFunctionType() ==
                CpsMap[CalleeKey].OriginalType;
      CalleeCps = CpsMap[CalleeKey].FCps;
      CalleeFrameTy = CpsMap[CalleeKey].FrameTy;
      CalleeIsVarArg = CpsMap[CalleeKey].IsVarArg;
      CalleeFixedArgs = CpsMap[CalleeKey].NumArgs;
    } else {
      if (Callee) {
        StringRef AdapterName =
            getNativeBoundaryAdapter(Callee->getName());
        if (AdapterName.empty()) {
          CalleeCps = Callee;
        } else {
          CalleeCps =
              M.getOrInsertFunction(
                   AdapterName, Type::getVoidTy(Ctx),
                   PointerType::getUnqual(Ctx))
                  .getCallee();
        }
      } else {
        CalleeCps = CalleeVal;
      }
      SmallVector<Type*, 8> Fields;
      Fields.push_back(getOrCreateTaskFrameType(M));
      FunctionType *CallTy = CI->getFunctionType();
      CalleeIsVarArg = CallTy->isVarArg();
      CalleeFixedArgs = CalleeIsVarArg ? CallTy->getNumParams()
                                        : CI->arg_size();
      if (CalleeIsVarArg) Fields.push_back(PointerType::getUnqual(Ctx));
      for (unsigned i = 0; i < CalleeFixedArgs; ++i)
        Fields.push_back(CI->getArgOperand(i)->getType());
      CalleeFrameTy = StructType::get(Ctx, Fields);
    }
  }

  // The callee's frame size, and where a variadic call's payload goes:
  // past the fixed part, each optional argument aligned and sized by the
  // data layout. A variadic callee this module only declares -- in a
  // loadable module, the kernel's printk -- has a frame size known only
  // from its stamp, so its payload goes after the stamped frame, placed
  // there at run time, not after the prototype's.
  void sizeCalleeFrame(TransformEnv &Env, CallWork &CW) {
    auto &DL = Env.DL;
    auto &CI = CW.CI;
    auto &Callee = CW.Callee;
    auto &CalleeKey = CW.CalleeKey;
    auto &CalleeFrameTy = CW.CalleeFrameTy;
    auto &CalleeIsVarArg = CW.CalleeIsVarArg;
    auto &CalleeFixedArgs = CW.CalleeFixedArgs;
    auto &FixedFrameSize = CW.FixedFrameSize;
    auto &PayloadBase = CW.PayloadBase;
    auto &PayloadCursor = CW.PayloadCursor;
    auto &VarArgOffsets = CW.VarArgOffsets;
    auto &FrameSize = CW.FrameSize;
    auto &ExactSize = CW.ExactSize;
    auto &DynVarArg = CW.DynVarArg;
    auto &PayloadLen = CW.PayloadLen;
    FixedFrameSize = getFixedAllocSize(
        DL, CalleeFrameTy,
        Callee ? Callee->getName() : StringRef("indirect callee"));
    if (!Callee && CalleeIsVarArg) {
      FunctionType *CallTy = CI->getFunctionType();
      for (const auto &Entry : CpsMap) {
        if (Entry.second.OriginalType == CallTy) {
          FixedFrameSize =
              std::max(FixedFrameSize, Entry.second.FrameSize);
        }
      }
    }
    PayloadBase = alignUp(FixedFrameSize, 16);
    PayloadCursor = PayloadBase;
    if (CalleeIsVarArg) {
      for (unsigned i = CalleeFixedArgs; i < CI->arg_size(); ++i) {
        Type *ArgTy = CI->getArgOperand(i)->getType();
        uint64_t ArgSize = getFixedAllocSize(DL, ArgTy, "variadic argument");
        PayloadCursor = alignUp(PayloadCursor,
                                getVariadicSlotAlignment(DL, ArgTy));
        VarArgOffsets.push_back(PayloadCursor);
        PayloadCursor += alignUp(ArgSize, 8);
      }
    }

    FrameSize = CalleeIsVarArg ? PayloadCursor : FixedFrameSize;
    ExactSize = FrameSize;
    FrameSize = pushBytes(FrameSize, Callee && CalleeKey && CpsMap.count(CalleeKey));
    DynVarArg = CalleeIsVarArg && Callee &&
                     !(CalleeKey && CpsMap.count(CalleeKey));
    PayloadLen = PayloadCursor - PayloadBase;
  }

  // Tests an indirect call's target for the stamp a transformed function
  // carries, reading the eight bytes before it (a null or low target is
  // known not to be stamped): when all the call's arguments go in
  // registers, a stamped target is entered with registers and anything
  // else -- Support's -- from memory. Only in that case, because a caller
  // and a callee that disagree about the prototype still agree about
  // integers and pointers going in registers.
  void classifyIndirectTarget(TransformEnv &Env, StateWork &SW, CallWork &CW) {
    auto &Ctx = Env.Ctx;
    auto &I64Ty = Env.I64Ty;
    auto &FCps = SW.FCps;
    auto &CI = CW.CI;
    auto &Builder = CW.Builder;
    auto &CalleeVal = CW.CalleeVal;
    auto &Callee = CW.Callee;
    auto &CalleeIsVarArg = CW.CalleeIsVarArg;
    auto &CalleeFixedArgs = CW.CalleeFixedArgs;
    auto &IndirectCps = CW.IndirectCps;
    if (!Callee && !CalleeIsVarArg && CalleeFixedArgs <= NemoRegArgs) {
      bool AllReg = true;
      for (unsigned i = 0; i < CalleeFixedArgs; ++i)
        AllReg &= isRegisterArg(CI->getArgOperand(i)->getType(), i);
      if (AllReg) {
        BasicBlock *Pre = Builder.GetInsertBlock();
        BasicBlock *StampBB = BasicBlock::Create(Ctx, "call_stamp", FCps);
        BasicBlock *KnownBB = BasicBlock::Create(Ctx, "call_known", FCps);
        Builder.CreateCondBr(
            Builder.CreateICmpUGT(Builder.CreatePtrToInt(CalleeVal, I64Ty),
                                  ConstantInt::get(I64Ty, 4096)),
            StampBB, KnownBB);
        IRBuilder<> SB(StampBB);
        Value *St = SB.CreateLoad(
            I64Ty, SB.CreateConstGEP1_64(Type::getInt8Ty(Ctx), CalleeVal,
                                         (uint64_t)-8));
        Value *IsCps = SB.CreateICmpEQ(SB.CreateLShr(St, 32),
                                       ConstantInt::get(I64Ty, 0x4e435053));
        SB.CreateBr(KnownBB);
        Builder.SetInsertPoint(KnownBB);
        PHINode *PN = Builder.CreatePHI(Type::getInt1Ty(Ctx), 2, "indirect_cps");
        PN->addIncoming(IsCps, StampBB);
        PN->addIncoming(Builder.getFalse(), Pre);
        IndirectCps = PN;
      }
    }
  }

  // Places the child's frame below this one on the task's stack, or from the heap:
  // the stack path needs this frame on its task's stack (its on_stack flag) and room
  // above the margin, its offset in the THREAD_SIZE-aligned stack being at least the
  // callee's size plus it. The size is known here when this module transforms the
  // callee, read from its stamp otherwise. The heap paths go through Support, never a
  // native call, which would give this function a native frame at every entry of every
  // state, and they store this frame's task and save its slots for the event loop.
  void pushOrHeapFrame(TransformEnv &Env, StateWork &SW, CallWork &CW) {
    auto &Ctx = Env.Ctx;
    auto &DL = Env.DL;
    auto &TFType = Env.TFType;
    auto &I64Ty = Env.I64Ty;
    auto &Stack = Env.Stack;
    auto &HeapCall = Env.HeapCall;
    auto &CtxData = SW.CtxData;
    auto &FCps = SW.FCps;
    auto &FrameArg = SW.FrameArg;
    auto &StateID = SW.StateID;
    auto &CI = CW.CI;
    auto &Builder = CW.Builder;
    auto &CalleeVal = CW.CalleeVal;
    auto &OwnTask = CW.OwnTask;
    auto &Callee = CW.Callee;
    auto &CalleeKey = CW.CalleeKey;
    auto &CalleeCps = CW.CalleeCps;
    auto &CalleeFrameTy = CW.CalleeFrameTy;
    auto &CalleeIsVarArg = CW.CalleeIsVarArg;
    auto &CalleeFixedArgs = CW.CalleeFixedArgs;
    auto &RegCall = CW.RegCall;
    auto &FrameSize = CW.FrameSize;
    auto &ExactSize = CW.ExactSize;
    auto &AllocFunc = CW.AllocFunc;
    auto &AllocSuccessBB = CW.AllocSuccessBB;
    auto &AllocFailBB = CW.AllocFailBB;
    auto &ChildFrame = CW.ChildFrame;
    auto &ChildParent = CW.ChildParent;
    auto &HeapOkBB = CW.HeapOkBB;
    auto &HeapParent = CW.HeapParent;
    auto &MayPush = CW.MayPush;
    auto &PushPred = CW.PushPred;
    auto &IndirectCps = CW.IndirectCps;
    auto &ResumedBB = CW.ResumedBB;
    auto &ResumedChild = CW.ResumedChild;
    auto &ResumedCallee = CW.ResumedCallee;
    auto &ResumedIndirect = CW.ResumedIndirect;
    auto &ResumedArgs = CW.ResumedArgs;
    uint64_t Align = std::max<uint64_t>(
        16, DL.getABITypeAlign(CalleeFrameTy).value());
    BasicBlock *HeapBB = BasicBlock::Create(Ctx, "push_heap", FCps);
    BasicBlock *PushBB = BasicBlock::Create(Ctx, "push_stack", FCps);
    PushPred = PushBB;
    Value *Push;
    bool KnownSize = Callee && CalleeKey && CpsMap.count(CalleeKey);
    if (RegCall) {
      Push = ConstantInt::get(I64Ty, alignUp(ExactSize, Align));
    } else if (KnownSize) {
      Push = ConstantInt::get(I64Ty, alignUp(FrameSize, Align));
    } else {
      Value *Target = Callee ? CalleeCps : CalleeVal;
      BasicBlock *SizedBB = BasicBlock::Create(Ctx, "push_sized", FCps);
      Builder.CreateCondBr(
          Builder.CreateICmpUGT(Builder.CreatePtrToInt(Target, I64Ty),
                                ConstantInt::get(I64Ty, 4096)),
          SizedBB, HeapBB);
      Builder.SetInsertPoint(SizedBB);
      Value *Stamp = Builder.CreateLoad(
          I64Ty, Builder.CreateConstGEP1_64(Type::getInt8Ty(Ctx), Target,
                                            (uint64_t)-8));
      Value *Stamped = Builder.CreateSelect(
          Builder.CreateICmpEQ(Builder.CreateLShr(Stamp, 32),
                               ConstantInt::get(I64Ty, 0x4e435053)),
          Builder.CreateAnd(Stamp, ConstantInt::get(I64Ty, 0xffffffffULL)),
          ConstantInt::get(I64Ty, 0));
      Value *Static = ConstantInt::get(I64Ty, alignUp(FrameSize, Align));
      Push = Builder.CreateAnd(
          Builder.CreateAdd(
              Builder.CreateSelect(Builder.CreateIsNotNull(Stamped), Stamped, Static),
              ConstantInt::get(I64Ty, Align - 1)),
          ConstantInt::get(I64Ty, ~(Align - 1)));
    }
    BasicBlock *OnStackBB = BasicBlock::Create(Ctx, "push_on_stack", FCps);
    Builder.CreateCondBr(
        Builder.CreateIsNull(Builder.CreateLoad(
            Type::getInt32Ty(Ctx), Builder.CreateConstInBoundsGEP1_64(Type::getInt8Ty(Ctx), FrameArg, 20))),
        HeapBB, OnStackBB);
    Builder.SetInsertPoint(OnStackBB);
    Value *Off = Builder.CreateAnd(Builder.CreatePtrToInt(FrameArg, I64Ty),
                                   ConstantInt::get(I64Ty, Stack.ThreadSize - 1));
    Value *Need = Builder.CreateAdd(Push, ConstantInt::get(I64Ty, NemoStackMargin));
    Builder.CreateCondBr(Builder.CreateICmpUGE(Off, Need), PushBB, HeapBB);
    IRBuilder<> PB(PushBB);
    Value *Below = PB.CreateSub(PB.CreatePtrToInt(FrameArg, I64Ty), Push);
    if (Align > 16)
      Below = PB.CreateAnd(Below, ConstantInt::get(I64Ty, ~(Align - 1)));
    Value *Pushed = PB.CreateIntToPtr(Below, PointerType::getUnqual(Ctx),
                                      "stack_frame");
    PB.CreateStore(PB.getInt32(1), PB.CreateConstInBoundsGEP1_64(Type::getInt8Ty(Ctx), Pushed, 20));
    PB.CreateBr(AllocSuccessBB);
    IRBuilder<> HB(HeapBB);
    MayPush = true;
    HB.CreateStore(OwnTask, HB.CreateStructGEP(TFType, FrameArg, 3));
    SW.SaveSlots(HB);
    bool TailHeap = RegCall && !CalleeIsVarArg &&
                    !isAggregateType(CI->getType());
    for (unsigned i = 0; i < CalleeFixedArgs && TailHeap; ++i)
      TailHeap = isRegisterArg(CI->getArgOperand(i)->getType(), i);
    Value *Heap = nullptr;
    if (TailHeap) {
      Value *Retry;
      if (CtxData.InEntryRegion.count(CI)) {
        for (unsigned i = 0; i < CtxData.RegArgs.size(); ++i)
          if (PHINode *A = CtxData.RegArgs[i])
            HB.CreateStore(A, HB.CreateStructGEP(
                                  CtxData.FrameTy, FrameArg,
                                  1 + (CtxData.IsVarArg ? 1 : 0) + i));
        Retry = HB.getInt32(0);
      } else {
        Retry = HB.CreateLoad(Type::getInt32Ty(Ctx),
                              HB.CreateStructGEP(TFType, FrameArg, 2));
      }
      HB.CreateStore(SW.Flagged(HB, Retry), HB.CreateStructGEP(TFType, FrameArg, 4));
      HB.CreateStore(CalleeCps, HB.CreateStructGEP(TFType, FrameArg, 5));
      HB.CreateStore(SW.Flagged(HB, HB.getInt32(StateID)),
                     HB.CreateStructGEP(TFType, FrameArg, 2));
      SmallVector<Value *, 8> HArgs(8, PoisonValue::get(I64Ty));
      HArgs[0] = FrameArg;
      for (unsigned i = 0; i < CalleeFixedArgs; ++i) {
        Value *A = CI->getArgOperand(i);
        HArgs[1 + i] = A->getType()->isPointerTy()
                           ? HB.CreatePtrToInt(A, I64Ty)
                           : HB.CreateZExt(A, I64Ty);
      }
      HB.CreateCall(HeapCall, withSlots(Env, HB, FCps, HArgs))->setTailCallKind(CallInst::TCK_MustTail);
      HB.CreateRetVoid();
    }
    bool AllocResume =
        !TailHeap && canAllocResume(CW, CI->arg_size()) &&
        (CalleeIsVarArg ? Callee != nullptr
                        : CI->arg_size() == CalleeFixedArgs);
    if (AllocResume) {
      emitAllocResume(Env, SW, CW, HB, CI->arg_size());
    } else if (!TailHeap) {
      Heap = HB.CreateCall(AllocFunc,
                           allocArgs(SW, CW, ConstantInt::get(I64Ty, FrameSize)),
                           "heap_frame");
      HeapOkBB = BasicBlock::Create(Ctx, "heap_frame_ok", FCps);
      HB.CreateCondBr(HB.CreateIsNull(Heap), AllocFailBB, HeapOkBB);
      IRBuilder<> OKB(HeapOkBB);
      HeapParent = OKB.CreateLoad(PointerType::getUnqual(Ctx),
                                  OKB.CreateStructGEP(TFType, Heap, 1));
      OKB.CreateBr(AllocSuccessBB);
    }
    Builder.SetInsertPoint(AllocSuccessBB);
    PHINode *PN = Builder.CreatePHI(PointerType::getUnqual(Ctx), 2, "child_frame");
    PN->addIncoming(Pushed, PushBB);
    if (Heap) PN->addIncoming(Heap, HeapOkBB);
    ChildFrame = PN;
    PHINode *PP = Builder.CreatePHI(PointerType::getUnqual(Ctx), 3, "child_parent");
    PP->addIncoming(FrameArg, PushBB);
    if (Heap) PP->addIncoming(HeapParent, HeapOkBB);
    ChildParent = PP;
    if (ResumedBB) {
      PN->addIncoming(ResumedChild, ResumedBB);
      {
        IRBuilder<> RP(ResumedBB->getTerminator());
        PP->addIncoming(RP.CreateLoad(PointerType::getUnqual(Ctx),
                                      RP.CreateStructGEP(TFType, ResumedChild, 1)),
                        ResumedBB);
      }
      for (unsigned i = 0; i < CI->arg_size(); ++i) {
        Value *A = CI->getArgOperand(i);
        PHINode *P = Builder.CreatePHI(A->getType(), 2);
        P->addIncoming(A, PushBB);
        P->addIncoming(ResumedArgs[i], ResumedBB);
        CI->setArgOperand(i, P);
      }
      if (!isa<Constant>(CalleeCps)) {
        PHINode *P = Builder.CreatePHI(CalleeCps->getType(), 2);
        P->addIncoming(CalleeCps, PushBB);
        P->addIncoming(ResumedCallee, ResumedBB);
        CalleeCps = P;
      }
      if (IndirectCps) {
        PHINode *P = Builder.CreatePHI(Type::getInt1Ty(Ctx), 2);
        P->addIncoming(IndirectCps, PushBB);
        P->addIncoming(ResumedIndirect, ResumedBB);
        IndirectCps = P;
      }
      PHINode *T = Builder.CreatePHI(OwnTask->getType(), 2);
      T->addIncoming(OwnTask, PushBB);
      IRBuilder<> RT(ResumedBB->getTerminator());
      T->addIncoming(spEl0(RT), ResumedBB);
      OwnTask = T;
    }
  }

  // An allocation that failed is retried on this core, through
  // enqueue_task_here: the call can be anywhere in Linux code, including a
  // section that must not change CPU. The retry enters from memory, so
  // register arguments go to their frame slots and the state is set to 0,
  // and it comes back through the event loop without the slots, so those
  // are saved and the state flagged.
  void emitAllocFail(TransformEnv &Env, StateWork &SW, CallWork &CW) {
    auto &M = Env.M;
    auto &Ctx = Env.Ctx;
    auto &TFType = Env.TFType;
    auto &CtxData = SW.CtxData;
    auto &FrameArg = SW.FrameArg;
    auto &Plan = SW.Plan;
    auto &CI = CW.CI;
    auto &AllocFailBB = CW.AllocFailBB;
    IRBuilder<> FailBuilder(AllocFailBB);
    if (CtxData.InEntryRegion.count(CI)) {
      for (unsigned i = 0; i < CtxData.RegArgs.size(); ++i)
        if (PHINode *PN = CtxData.RegArgs[i])
          FailBuilder.CreateStore(
              PN, FailBuilder.CreateStructGEP(
                      CtxData.FrameTy, FrameArg,
                      1 + (CtxData.IsVarArg ? 1 : 0) + i));
      FailBuilder.CreateStore(FailBuilder.getInt32(0),
                              FailBuilder.CreateStructGEP(TFType, FrameArg, 2));
    }
    if (Plan) {
      SW.SaveSlots(FailBuilder);
      Value *StP = FailBuilder.CreateStructGEP(TFType, FrameArg, 2);
      FailBuilder.CreateStore(
          SW.Flagged(FailBuilder, FailBuilder.CreateLoad(Type::getInt32Ty(Ctx), StP)), StP);
    }
    FunctionCallee EnqueueSelf = M.getOrInsertFunction("enqueue_task_here", Type::getVoidTy(Ctx), PointerType::getUnqual(Ctx));
    FailBuilder.CreateCall(EnqueueSelf, {FrameArg});
    FailBuilder.CreateRetVoid(); 
  }

  // Writes the child frame's header: handler, parent, state, task, result.
  // The child's task is written for a heap child and any child of
  // Support's or through a pointer, and into this frame too, which Support
  // may resume; a register call of a transformed callee on this stack
  // leaves it out, that child being entered and returned from directly.
  // yield_val carries only an aggregate result's address, so a register
  // call of a scalar-returning callee leaves that out too.
  void writeChildHeader(TransformEnv &Env, StateWork &SW, CallWork &CW) {
    auto &Ctx = Env.Ctx;
    auto &TFType = Env.TFType;
    auto &CtxData = SW.CtxData;
    auto &FrameArg = SW.FrameArg;
    auto &CI = CW.CI;
    auto &Builder = CW.Builder;
    auto &OwnTask = CW.OwnTask;
    auto &CalleeCps = CW.CalleeCps;
    auto &RegCall = CW.RegCall;
    auto &ChildFrame = CW.ChildFrame;
    auto &ChildParent = CW.ChildParent;
    auto &HeapOkBB = CW.HeapOkBB;
    auto &MayPush = CW.MayPush;
    auto &IndirectCps = CW.IndirectCps;
    auto &ResumedBB = CW.ResumedBB;
    auto &ResumedChild = CW.ResumedChild;
    auto &IsAggRet = CW.IsAggRet;
    auto &GEP = CW.GEP;
    IsAggRet = isAggregateType(CI->getType());
    if (IsAggRet) {
      auto it = std::find(CtxData.AggCalls.begin(), CtxData.AggCalls.end(), CI);
      unsigned aggIdx = std::distance(CtxData.AggCalls.begin(), it);
      unsigned StartIdx = 1 + (CtxData.IsVarArg ? 1 : 0) +
                          CtxData.NumArgs + CtxData.NumAllocas;
      GEP = Builder.CreateStructGEP(CtxData.FrameTy, FrameArg, StartIdx + aggIdx);
    }

    Builder.CreateStore(CalleeCps, Builder.CreateStructGEP(TFType, ChildFrame, 0));
    if (!ChildParent)
      ChildParent = Builder.CreateLoad(
          PointerType::getUnqual(Ctx),
          Builder.CreateStructGEP(TFType, ChildFrame, 1));
    Builder.CreateStore(ChildParent, Builder.CreateStructGEP(TFType, ChildFrame, 1));
    Value *ChildState = Builder.getInt32(RegCall ? NemoStateRegEntry : 0);
    if (IndirectCps)
      ChildState = Builder.CreateSelect(IndirectCps,
                                        Builder.getInt32(NemoStateRegEntry),
                                        Builder.getInt32(0));
    Builder.CreateStore(ChildState, Builder.CreateStructGEP(TFType, ChildFrame, 2));
    if (!RegCall) {
      Builder.CreateStore(OwnTask, Builder.CreateStructGEP(TFType, ChildFrame, 3));
      Builder.CreateStore(OwnTask, Builder.CreateStructGEP(TFType, FrameArg, 3));
    } else if (MayPush) {
      if (HeapOkBB) {
        IRBuilder<> HT(HeapOkBB->getTerminator());
        HT.CreateStore(OwnTask, HT.CreateStructGEP(TFType, cast<PHINode>(ChildFrame)->getIncomingValueForBlock(HeapOkBB), 3));
      }
      if (ResumedBB) {
        IRBuilder<> RT2(ResumedBB->getTerminator());
        RT2.CreateStore(spEl0(RT2), RT2.CreateStructGEP(TFType, ResumedChild, 3));
      }
    } else {
      Builder.CreateStore(OwnTask, Builder.CreateStructGEP(TFType, ChildFrame, 3));
    }
    if (IsAggRet) {
      Builder.CreateStore(Builder.CreatePtrToInt(GEP, Type::getInt64Ty(Ctx)), Builder.CreateStructGEP(TFType, ChildFrame, 5));
    } else if (!RegCall) {
      Builder.CreateStore(Builder.getInt64(0), Builder.CreateStructGEP(TFType, ChildFrame, 5));
    }
  }

  // Passes the arguments: in registers for a register call, else stored
  // in the child's frame at their field indices. An indirect call with
  // register arguments does both, conditionally: registers for a stamped
  // transformed target, slots as well for Support's. A variadic call's
  // optional arguments go in the payload past the callee's frame, which
  // the child's frame field 1 points at.
  void passCallArguments(TransformEnv &Env, StateWork &SW, CallWork &CW) {
    auto &Ctx = Env.Ctx;
    auto &DL = Env.DL;
    auto &I64Ty = Env.I64Ty;
    auto &FCps = SW.FCps;
    auto &CI = CW.CI;
    auto &Builder = CW.Builder;
    auto &CalleeFrameTy = CW.CalleeFrameTy;
    auto &CalleeIsVarArg = CW.CalleeIsVarArg;
    auto &CalleeFixedArgs = CW.CalleeFixedArgs;
    auto &RegCall = CW.RegCall;
    auto &PayloadBase = CW.PayloadBase;
    auto &VarArgOffsets = CW.VarArgOffsets;
    auto &DynVarArg = CW.DynVarArg;
    auto &ChildFrame = CW.ChildFrame;
    auto &IndirectCps = CW.IndirectCps;
    auto &FixedArgBase = CW.FixedArgBase;
    auto &CallArgs = CW.CallArgs;
    FixedArgBase = 1 + (CalleeIsVarArg ? 1 : 0);
    CallArgs.assign(8, PoisonValue::get(I64Ty));
    CallArgs[0] = ChildFrame;
    if (IndirectCps) {
      BasicBlock *SlotsBB = BasicBlock::Create(Ctx, "call_slots", FCps);
      BasicBlock *GoBB = BasicBlock::Create(Ctx, "call_go", FCps);
      Builder.CreateCondBr(IndirectCps, GoBB, SlotsBB);
      IRBuilder<> SL(SlotsBB);
      for (unsigned i = 0; i < CalleeFixedArgs; ++i)
        SL.CreateStore(CI->getArgOperand(i),
                       SL.CreateStructGEP(CalleeFrameTy, ChildFrame,
                                          FixedArgBase + i));
      SL.CreateBr(GoBB);
      Builder.SetInsertPoint(GoBB);
      for (unsigned i = 0; i < CalleeFixedArgs; ++i) {
        Value *A = CI->getArgOperand(i);
        CallArgs[1 + i] = A->getType()->isPointerTy()
                              ? Builder.CreatePtrToInt(A, I64Ty)
                              : Builder.CreateZExt(A, I64Ty);
      }
    }
    for (unsigned i = 0; i < CalleeFixedArgs && !IndirectCps; ++i) {
      Value *A = CI->getArgOperand(i);
      if (RegCall && isRegisterArg(A->getType(), i)) {
        CallArgs[1 + i] = A->getType()->isPointerTy()
                              ? Builder.CreatePtrToInt(A, I64Ty)
                              : Builder.CreateZExt(A, I64Ty);
        continue;
      }
      Builder.CreateStore(
          CI->getArgOperand(i),
          Builder.CreateStructGEP(CalleeFrameTy, ChildFrame,
                                  FixedArgBase + i));
    }

    if (CalleeIsVarArg) {
      Value *Base = DynVarArg ? dynPayloadBase(Env, CW, Builder)
                              : static_cast<Value *>(Builder.getInt64(PayloadBase));
      Value *Payload = Builder.CreateInBoundsGEP(
          Type::getInt8Ty(Ctx), ChildFrame, Base, "vararg_payload");
      Builder.CreateStore(
          Payload, Builder.CreateStructGEP(CalleeFrameTy, ChildFrame, 1));

      for (unsigned i = CalleeFixedArgs; i < CI->arg_size(); ++i) {
        unsigned PayloadIdx = i - CalleeFixedArgs;
        Type *ArgTy = CI->getArgOperand(i)->getType();
        Value *ArgSlot = Builder.CreateInBoundsGEP(
            Type::getInt8Ty(Ctx), Payload,
            Builder.getInt64(VarArgOffsets[PayloadIdx] - PayloadBase));
        StoreInst *Store = Builder.CreateStore(CI->getArgOperand(i), ArgSlot);
        Store->setAlignment(DL.getABITypeAlign(ArgTy));
      }
    }
  }

  // Records the state to resume at and enters the callee directly, with a
  // must-tail call: the child's task is the caller's, whose context is
  // installed, so the trampoline's check would pass, and a callee entered
  // from memory ignores the registers. A call of Support's, through a
  // pointer, or with a possible heap child may come back through the event
  // loop without the slots, so those are saved and the state flagged
  // (SlotResumeFlag); via a pointer only Support's target loses them.
  void enterCallee(TransformEnv &Env, StateWork &SW, CallWork &CW) {
    auto &Ctx = Env.Ctx;
    auto &TFType = Env.TFType;
    auto &CPSFuncType = Env.CPSFuncType;
    auto &FCps = SW.FCps;
    auto &FrameArg = SW.FrameArg;
    auto &Plan = SW.Plan;
    auto &StateID = SW.StateID;
    auto &Builder = CW.Builder;
    auto &CalleeCps = CW.CalleeCps;
    auto &RegCall = CW.RegCall;
    auto &ChildFrame = CW.ChildFrame;
    auto &PushPred = CW.PushPred;
    auto &IndirectCps = CW.IndirectCps;
    auto &CallArgs = CW.CallArgs;
    {
      Value *St = Builder.getInt32(StateID);
      if (Plan && !RegCall && IndirectCps) {
        BasicBlock *SaveBB = BasicBlock::Create(Ctx, "slot_save", FCps);
        BasicBlock *GoOn = BasicBlock::Create(Ctx, "slot_saved", FCps);
        Builder.CreateCondBr(IndirectCps, GoOn, SaveBB);
        IRBuilder<> SB(SaveBB);
        SW.SaveSlots(SB);
        SB.CreateBr(GoOn);
        Builder.SetInsertPoint(GoOn);
        St = Builder.CreateSelect(IndirectCps, St,
                                  Builder.getInt32(StateID | SlotResumeFlag));
      } else if (Plan && !RegCall) {
        SW.SaveSlots(Builder);
        St = Builder.getInt32(StateID | SlotResumeFlag);
      }
      else if (Plan && PushPred && isa<PHINode>(ChildFrame)) {
        PHINode *CF = cast<PHINode>(ChildFrame);
        BasicBlock *Merge = CF->getParent();
        PHINode *OnHeap = PHINode::Create(Builder.getInt1Ty(), CF->getNumIncomingValues(),
                                          "child_on_heap");
        OnHeap->insertBefore(Merge->getFirstNonPHIIt());
        for (unsigned q = 0; q < CF->getNumIncomingValues(); ++q) {
          BasicBlock *In = CF->getIncomingBlock(q);
          OnHeap->addIncoming(Builder.getInt1(In != PushPred), In);
        }
        St = Builder.CreateSelect(OnHeap, Builder.getInt32(StateID | SlotResumeFlag), St);
      }
      Builder.CreateStore(St, Builder.CreateStructGEP(TFType, FrameArg, 2));
    }
    CallInst *TCall =
        Builder.CreateCall(CPSFuncType, CalleeCps, withSlots(Env, Builder, FCps, CallArgs));
    TCall->setTailCallKind(CallInst::TCK_MustTail);
    Builder.CreateRetVoid();
  }

  // The code after a call: its result from r0 (yield_val), or from this
  // frame for an aggregate result; a demoted yield point's result is also
  // stored to its frame slot, for uses outside its continuation.
  void resumeAfterCall(TransformEnv &Env, StateWork &SW, CallWork &CW) {
    auto &SlotBase = Env.SlotBase;
    auto &CtxData = SW.CtxData;
    auto &FCps = SW.FCps;
    auto &FrameArg = SW.FrameArg;
    auto &StateID = SW.StateID;
    auto &CI = CW.CI;
    auto &ContBB = CW.ContBB;
    auto &IsAggRet = CW.IsAggRet;
    IRBuilder<> ContBuilder(&*ContBB->getFirstInsertionPt());
    if (!CI->getType()->isVoidTy()) {
      Value *CastVal = nullptr;
      if (IsAggRet) {
        auto it = std::find(CtxData.AggCalls.begin(), CtxData.AggCalls.end(), CI);
        unsigned aggIdx = std::distance(CtxData.AggCalls.begin(), it);
        unsigned StartIdx = 1 + (CtxData.IsVarArg ? 1 : 0) +
                            CtxData.NumArgs + CtxData.NumAllocas;
        CastVal = ContBuilder.CreateLoad(CI->getType(), ContBuilder.CreateStructGEP(CtxData.FrameTy, FrameArg, StartIdx + aggIdx));
      } else {
        Value *YieldVal = FCps->getArg(SlotBase + 1);
        CastVal = YieldVal;
        if (CI->getType()->isPointerTy()) {
          CastVal = ContBuilder.CreateIntToPtr(YieldVal, CI->getType());
        } else if (CI->getType()->isIntegerTy()) {
          CastVal = ContBuilder.CreateZExtOrTrunc(YieldVal, CI->getType());
        }
      }

      auto itDemote = std::find(CtxData.YieldPointsToDemote.begin(), CtxData.YieldPointsToDemote.end(), CI);
      if (itDemote != CtxData.YieldPointsToDemote.end()) {
        unsigned slotIdx = 1 + (CtxData.IsVarArg ? 1 : 0) +
                           CtxData.NumArgs + CtxData.NumAllocas +
                           CtxData.AggCalls.size() +
                           std::distance(CtxData.YieldPointsToDemote.begin(),
                                         itDemote);
        ContBuilder.CreateStore(CastVal, ContBuilder.CreateStructGEP(CtxData.FrameTy, FrameArg, slotIdx));

        rewriteUses(CI, [&](Instruction *UI) { return UI->getParent() != ContBB; },
                    [&](IRBuilder<> &B) {
                      return B.CreateLoad(CI->getType(),
                                          B.CreateStructGEP(CtxData.FrameTy, FrameArg, slotIdx));
                    });
      }
      CI->replaceAllUsesWith(CastVal);
    }
    CI->eraseFromParent();
    StateID++;
  }

  // Finds the child's frame: pushed on the task stack for a register call or an
  // indirect one, through Support's heap paths otherwise; a heap frame comes with its
  // parent already written, this frame or a bridge (nemo_call_frame) that frees it when
  // the child returns. An indirect call's frame is the larger of the prototype's and the
  // target's stamp, and Support's callees free their frame before resuming their caller,
  // so theirs can be pushed too. A variadic call (printk) never pushes: a native
  // allocation would give the function a native frame for a call usually on an error path.
  void allocateChildFrame(TransformEnv &Env, StateWork &SW, CallWork &CW) {
    auto &M = Env.M;
    auto &Ctx = Env.Ctx;
    auto &FCps = SW.FCps;
    auto &CI = CW.CI;
    auto &Builder = CW.Builder;
    auto &OwnTask = CW.OwnTask;
    auto &Callee = CW.Callee;
    auto &CalleeIsVarArg = CW.CalleeIsVarArg;
    auto &RegCall = CW.RegCall;
    auto &AllocFunc = CW.AllocFunc;
    auto &AllocSuccessBB = CW.AllocSuccessBB;
    auto &AllocFailBB = CW.AllocFailBB;
    auto &ChildFrame = CW.ChildFrame;
    auto &StackIndirect = CW.StackIndirect;
    auto &ResumedBB = CW.ResumedBB;
    auto &ResumedChild = CW.ResumedChild;
    auto &ResumedArgs = CW.ResumedArgs;
    AllocFunc =
        M.getOrInsertFunction("nemo_cps_heap_frame",
                              PointerType::getUnqual(Ctx),
                              Type::getInt64Ty(Ctx),
                              PointerType::getUnqual(Ctx),
                              PointerType::getUnqual(Ctx));
    AllocSuccessBB = BasicBlock::Create(Ctx, "alloc_success", FCps);
    AllocFailBB = BasicBlock::Create(Ctx, "alloc_fail", FCps);
    StackIndirect = !RegCall && !CalleeIsVarArg;
    classifyIndirectTarget(Env, SW, CW);
    if (RegCall || StackIndirect) {
      pushOrHeapFrame(Env, SW, CW);
    } else if (CalleeIsVarArg && Callee && canAllocResume(CW, CI->arg_size())) {
      emitAllocResume(Env, SW, CW, Builder, CI->arg_size());
      Builder.SetInsertPoint(AllocSuccessBB);
      ChildFrame = ResumedChild;
      for (unsigned i = 0; i < CI->arg_size(); ++i)
        CI->setArgOperand(i, ResumedArgs[i]);
      IRBuilder<> RT(ResumedBB->getTerminator());
      OwnTask = spEl0(RT);
    } else {
      ChildFrame = Builder.CreateCall(
          AllocFunc, allocArgs(SW, CW, allocSize(Env, CW, Builder)),
          "child_frame");
      Builder.CreateCondBr(Builder.CreateIsNull(ChildFrame), AllocFailBB, AllocSuccessBB);
    }
  }

  // Turns one call into the state machine's transfer to its callee and the
  // state that resumes after it: what the call enters and the callee's
  // frame size first, then the frame, the failure path, the child's
  // header, its arguments, the entry, and finally the continuation.
  void lowerYieldPoint(TransformEnv &Env, StateWork &SW, size_t idx) {
    CallWork CW(Env, SW, idx);
    resolveCallee(Env, SW, CW);
    sizeCalleeFrame(Env, CW);
    allocateChildFrame(Env, SW, CW);
    emitAllocFail(Env, SW, CW);
    if (!(CW.RegCall || CW.StackIndirect))
      CW.Builder.SetInsertPoint(CW.AllocSuccessBB);
    writeChildHeader(Env, SW, CW);
    passCallArguments(Env, SW, CW);
    enterCallee(Env, SW, CW);
    resumeAfterCall(Env, SW, CW);
  }

  // Adds the resume states to the dispatch switch: continuation i is
  // entered at state i+1, and each alloc-resume state where Support
  // re-enters the function once it has the frame.
  void addResumeCases(TransformEnv &Env, StateWork &SW) {
    auto &Ctx = Env.Ctx;
    auto &CtxData = SW.CtxData;
    auto &SI = SW.SI;
    auto &AllocResumes = SW.AllocResumes;
    for (unsigned i = 0; i < CtxData.ContBlocks.size(); ++i) {
      SI->addCase(ConstantInt::get(Type::getInt32Ty(Ctx), i + 1), CtxData.ContBlocks[i]);
    }
    for (auto &[State, BB] : AllocResumes)
      SI->addCase(ConstantInt::get(Type::getInt32Ty(Ctx), State), BB);
  }

  // A state flagged by SlotResumeFlag reloads the kept slots from the
  // frame before going on as its unflagged self; the flag is tested once,
  // before the switch. A flagged 0 is a retry from memory, whose fresh
  // entry puts back the slots it came in with (the In fields) again --
  // they were kept the first time.
  void reloadSlotsOnResume(TransformEnv &Env, StateWork &SW) {
    auto &Ctx = Env.Ctx;
    auto &I64Ty = Env.I64Ty;
    auto &NSlots = Env.NSlots;
    auto &FCps = SW.FCps;
    auto &FrameArg = SW.FrameArg;
    auto &SI = SW.SI;
    auto &Plan = SW.Plan;
    BasicBlock *Sw = SI->getParent();
    BasicBlock *Tested = Sw->splitBasicBlock(SI->getIterator(), "slot_dispatch");
    Sw->getTerminator()->eraseFromParent();
    BasicBlock *R = BasicBlock::Create(Ctx, "slot_reload", FCps);
    IRBuilder<> TB(Sw);
    Value *St = SI->getCondition();
    TB.CreateCondBr(TB.CreateICmpNE(TB.CreateAnd(St, TB.getInt32(SlotResumeFlag)),
                                    TB.getInt32(0)),
                    R, Tested);
    IRBuilder<> RB2(R);
    for (unsigned k = 0; k < NSlots; ++k)
      RB2.CreateStore(RB2.CreateLoad(I64Ty, RB2.CreateConstInBoundsGEP1_64(
                                                Type::getInt8Ty(Ctx), FrameArg,
                                                Plan->SaveF[k])),
                      Plan->S[k]);
    Value *Clear = RB2.CreateAnd(St, RB2.getInt32(~SlotResumeFlag));
    if (Plan->MemEntry) {
      BasicBlock *Again = BasicBlock::Create(Ctx, "slot_retry", FCps);
      RB2.CreateCondBr(RB2.CreateICmpEQ(Clear, RB2.getInt32(0)), Again, Tested);
      IRBuilder<> AB2(Again);
      for (unsigned k = 0; k < NSlots; ++k)
        if (Plan->Assigned[k])
          AB2.CreateStore(AB2.CreateLoad(I64Ty, AB2.CreateConstInBoundsGEP1_64(
                                                    Type::getInt8Ty(Ctx), FrameArg,
                                                    Plan->InF[k])),
                          Plan->S[k]);
      AB2.CreateBr(Plan->MemEntry);
    } else {
      RB2.CreateBr(Tested);
    }
    IRBuilder<> DB2(Tested, Tested->begin());
    PHINode *SP = DB2.CreatePHI(Type::getInt32Ty(Ctx), 2, "state_unflagged");
    SP->addIncoming(St, Sw);
    SP->addIncoming(Clear, R);
    SI->setCondition(SP);
    SmallVector<AllocaInst *, 9> Promote;
    for (unsigned k = 0; k < NSlots; ++k) Promote.push_back(Plan->S[k]);
    DominatorTree DTp(*FCps);
    PromoteMemToReg(Promote, DTp);
  }

  // Gives the state machine the original's name and debug info, and stamps
  // its frame size in the eight bytes before the entry, "NCPS" in the high
  // half: nemoOS's own C code enters Linux functions too and had no other
  // way to learn the size -- it guessed 256 or 1024, and a function whose
  // frame is larger spilled into the next slab block. nemo_cps_frame_bytes
  // reads the stamp from the handler pointer alone.
  void finishTransformedFunction(TransformEnv &Env, StateWork &SW) {
    auto &Ctx = Env.Ctx;
    auto &F = SW.F;
    auto &CtxData = SW.CtxData;
    auto &FCps = SW.FCps;
    std::string OrigName = F->getName().str();
    if (DISubprogram *SP = F->getSubprogram()) FCps->setSubprogram(SP);
    attachMissingDebugLocs(*FCps);

    MDNode *MD = MDNode::get(Ctx, MDString::get(Ctx, "transformed"));
    FCps->setMetadata("nemocps.cps_sig", MD);

    F->replaceAllUsesWith(FCps);
    F->eraseFromParent();
    FCps->setName(OrigName);

    FCps->setPrefixData(ConstantInt::get(
        Type::getInt64Ty(Ctx),
        (uint64_t(0x4e435053) << 32) | (CtxData.FrameSize & 0xffffffffULL)));
    if (const char *D = getenv("NEMO_CPS_DUMP"); D && FCps->getName() == D) {
      errs() << "[NemoCPS-DUMP-BEGIN]\n"; CtxData.FrameTy->print(errs()); errs() << "\n"; FCps->print(errs()); errs() << "[NemoCPS-DUMP-END]\n";
    }
  }

  // Prints what the transformation did to the module.
  void reportTransformation() {
    errs() << "[NemoCPS] inline user accesses made wait points: "
           << InlineUaccessSites << "\n";
    if (SunkValues || AtDefValues)
      for (auto &[K, N] : SpillKinds)
        errs() << "[NemoCPS] spilled kind " << K << ": " << N << "\n";
      errs() << "[NemoCPS] kept in slots: " << SlottedValues << " values in "
             << SlottedFunctions << " functions\n";
      errs() << "[NemoCPS] computed again instead of spilled: " << RematValues
             << "\n";
      errs() << "[NemoCPS] spills: " << SunkValues
             << " values stored before the calls they cross, " << AtDefValues
             << " at their definitions\n";
  }

  // A declaration called only as a CPS function takes the CPS prototype.
  void redeclareCpsCallees(TransformEnv &Env) {
    auto &M = Env.M;
    auto &CPSFuncType = Env.CPSFuncType;
    for (Function &F : make_early_inc_range(M)) {
      if (!F.isDeclaration() || F.isIntrinsic() || F.use_empty() ||
          F.getFunctionType() == CPSFuncType)
        continue;
      bool CpsCall = false, OtherCall = false;
      for (User *U : F.users())
        if (auto *CB = dyn_cast<CallBase>(U)) {
          if (CB->getCalledOperand() != &F) continue;
          (CB->getFunctionType() == CPSFuncType ? CpsCall : OtherCall) = true;
        }
      if (!CpsCall || OtherCall) continue;
      Function *NF = Function::Create(CPSFuncType, F.getLinkage(),
                                      F.getAddressSpace(), "", &M);
      NF->takeName(&F);
      NF->setVisibility(F.getVisibility());
      NF->setDSOLocal(F.isDSOLocal());
      F.replaceAllUsesWith(NF);
      F.eraseFromParent();
    }
  }

  // Gives the CPS prototype's functions and every call of one preserve_none.
  void markPreserveNone(TransformEnv &Env) {
    auto &M = Env.M;
    auto &CPSFuncType = Env.CPSFuncType;
    for (Function &F : M)
      if (F.getFunctionType() == CPSFuncType)
        F.setCallingConv(CallingConv::PreserveNone);
    for (Function &F : M)
      for (BasicBlock &B : F)
        for (Instruction &I : B)
          if (auto *CB = dyn_cast<CallBase>(&I))
            if (CB->getFunctionType() == CPSFuncType)
              CB->setCallingConv(CallingConv::PreserveNone);
  }

  // Declarations are dso_local, as Linux's own are.
  void markDeclarationsDsoLocal(TransformEnv &Env) {
    auto &M = Env.M;
    for (Function &F : M)
      if (F.isDeclaration() && !F.isIntrinsic() && !F.hasExternalWeakLinkage())
        F.setDSOLocal(true);
  }

  // Exports nemoOS's runtime to loadable modules, as EXPORT_SYMBOL would,
  // by appending .export_symbol entries to the module's inline asm.
  // Functions only: a declared variable is one the linker script defines
  // (a section's bounds), not nemoOS's to export. And everything the pass
  // itself may make a module call, whether or not this link happened to --
  // the runtime and the boundary adapters.
  void exportRuntimeToModules(TransformEnv &Env) {
    auto &M = Env.M;
    std::string Existing = moduleInlineAsmText(M);
    std::string Asm;
    unsigned Exported = 0;
    auto Export = [&](GlobalValue &G) {
      if (!G.isDeclaration() || G.use_empty()) return;
      if (auto *F = dyn_cast<Function>(&G); F && F->isIntrinsic()) return;
      StringRef Name = G.getName();
      if (Name.empty() || Name.contains('.') || Name.starts_with("llvm.") ||
          Name.starts_with("__export_symbol_") || NativeSymbols.count(Name))
        return;
      std::string Label = "__export_symbol_" + Name.str();
      if (Existing.find(Label + ":") != std::string::npos) return;
      Asm += ".section \".export_symbol\",\"a\"\n" + Label +
             ":\n.asciz \"\"\n.ascii \"\\0\"\n.balign 8\n.quad " + Name.str() +
             "\n.previous\n";
      ++Exported;
    };
    for (Function &F : M) Export(F);
    static const char *const Runtime[] = {
        "nemo_trampoline", "nemo_cps_heap_call", "nemo_cps_alloc_resume",
        "nemo_cps_heap_frame", "slab_alloc_frame", "slab_free_frame",
        "enqueue_task_here", "nemo_cps_arch_clear_user",
        "nemo_cps_arch_copy_from_user", "nemo_cps_arch_copy_to_user",
        "nemo_cps_arm_smccc_1_2_hvc", "nemo_cps_arm_smccc_1_2_smc",
        "nemo_cps_arm_smccc_hvc", "nemo_cps_arm_smccc_smc",
        "nemo_cps_caches_clean_inval_pou", "nemo_cps_call_on_irq_stack",
        "nemo_cps_clear_page", "nemo_cps_copy_page",
        "nemo_cps_dcache_clean_inval_poc", "nemo_cps_dcache_clean_poc",
        "nemo_cps_dcache_clean_pop", "nemo_cps_dcache_inval_poc",
        "nemo_cps_map_range", "nemo_cps_uaccess_fault_resolve"};
    for (const char *Name : Runtime) {
      std::string Label = std::string("__export_symbol_") + Name;
      if (Asm.find(Label + ":") != std::string::npos ||
          Existing.find(Label + ":") != std::string::npos)
        continue;
      Asm += ".section \".export_symbol\",\"a\"\n" + Label +
             ":\n.asciz \"\"\n.ascii \"\\0\"\n.balign 8\n.quad " + Name +
             "\n.previous\n";
      ++Exported;
    }
    if (!Asm.empty()) M.appendModuleInlineAsm(Asm);
    errs() << "[NemoCPS] " << Exported
           << " of nemoOS's symbols exported to loadable modules\n";
  }

  // Fails the build when the transformed module is not valid IR.
  void verifyTransformedModule(TransformEnv &Env) {
    auto &M = Env.M;
    if (verifyModule(M, nullptr)) {
      unsigned Broken = 0;
      for (Function &G : M)
        if (!G.isDeclaration() && verifyFunction(G, nullptr) && Broken++ < 20) {
          errs() << "[NemoCPS] verifier rejects " << G.getName() << ":\n";
          verifyFunction(G, &errs());
          if (Broken == 1) { errs() << "[NemoCPS-IR-BEGIN]\n"; G.print(errs()); errs() << "[NemoCPS-IR-END]\n"; }
        }
      errs() << "[NemoCPS] " << Broken << " functions rejected\n";
    }
    if (verifyModule(M, &errs())) {
      report_fatal_error("NemoCPSPass: verifier rejected the Phase 3 CPS module immediately after transformation");
    }
  }

  // Phase 1 of one function: its frame, and its code moved into the new function.
  void transformFrame(TransformEnv &Env, Function *F) {
    FrameWork FW(F);
    FW.FCps = createCpsFunction(Env, F);
    FW.FrameArg = FW.FCps->getArg(Env.SlotBase);
    FW.FrameArg->setName("frame");
    InlineUaccessSites += instrumentInlineUaccess(FW.FCps, Env.M);
    splitCallBrEdges(FW.FCps);
    buildEntryDispatch(Env, FW);
    noteAllocaLifetimes(FW.FCps);
    removeLifetimeIntrinsics(FW.FCps);
    rewriteCurrentAndPerCPU(FW.FCps, FW.FrameArg, Env.TFType);
    FW.AllocaPoint = FW.FCps->getEntryBlock().getFirstInsertionPt();
    splitAtYieldPoints(FW);
    cloneConstantExprUses(FW.FCps);
    FW.Crossing = valuesCrossingStates(FW.FCps, FW.SI, FW.YieldPoints,
                                       FW.ContBlocks, FW.EntryBB,
                                       &FW.InEntryRegion);
    collectValuesToSpill(FW);
    rematerialiseValues(FW);
    countSpillKinds(FW);
    keepValuesInSlots(Env, FW);
    spillValues(FW);
    layoutFrame(Env, FW);
    bindFrameFields(Env, FW);
    lowerAArch64VAIntrinsics(FW.FCps, FW.FrameArg, FW.FrameTy, FW.IsVarArg, Env.M);
    lowerReturns(Env, FW);
    CpsMap[F] = {FW.FCps, FW.YieldPoints, FW.ContBlocks, FW.FrameTy,
                 FW.FrameArg, FW.AggCalls, FW.YieldPointsToDemote,
                 FW.ArgTypes.size(), FW.NumAllocaFields, FW.IsVarArg,
                 F->getFunctionType(), FW.FrameSize, FW.SI, FW.RegArgs,
                 FW.InEntryRegion};
    OriginalForCpsFunction[FW.FCps] = F;
  }

  // Phase 2 of one function: the state machine and the calls it makes.
  void buildStateMachine(TransformEnv &Env, Function *F) {
    StateWork SW(Env, F, CpsMap[F]);
    if (auto It = SlotPlans.find(SW.FCps); It != SlotPlans.end() && It->second.On)
      SW.Plan = &It->second;
    for (size_t idx = 0; idx < SW.CtxData.YieldPoints.size(); ++idx)
      lowerYieldPoint(Env, SW, idx);
    addResumeCases(Env, SW);
    if (SW.Plan)
      reloadSlotsOnResume(Env, SW);
    finishTransformedFunction(Env, SW);
  }

  // The transformation: every function Linux reaches that can wait becomes a
  // state machine. Phase 1 gives each a frame and moves its code, phase 2 builds
  // its states and the calls between them, and the module is then checked.
  // SLUB's bulk entry points are left to Linux: routing its slab through
  // nemoOS's allocator would replace Linux's memory management with ours.
  PreservedAnalyses run(Module &M, ModuleAnalysisManager &AM) {
    bool Modified = false;
    RecursionCache.clear();
    if (isVdsoModule(M))
      return PreservedAnalyses::all();
    errs() << "[NemoCPS v2] Running High-Performance State Machine Transformation...\n";
    if (!prepareStages(M, Modified))
      return Modified ? PreservedAnalyses::none() : PreservedAnalyses::all();
    Modified |= inlineSmallCallees(M);
    classifyFunctions(M);
    reportAddressTakenDeclarations(M);
    errs() << "[NemoCPS-Telemetry]   - Reachability complete. Total CPSRequired TargetFunctions: " << CPSRequiredFunctions.size() << "\n";
    TransformEnv Env = beginTransformation(M);
    for (Function *F : CPSRequiredFunctions)
      transformFrame(Env, F);
    for (Function *F : CPSRequiredFunctions) {
      buildStateMachine(Env, F);
      Modified = true;
    }
    reportTransformation();
    redeclareCpsCallees(Env);
    markPreserveNone(Env);
    errs() << "[NemoCPS] slots: " << Env.NSlots << " (ADR 024 stage 1)\n";
    markDeclarationsDsoLocal(Env);
    if (getenv("NEMO_EXPORT_RUNTIME"))
      exportRuntimeToModules(Env);
    if (Modified)
      verifyTransformedModule(Env);
    return Modified ? PreservedAnalyses::none() : PreservedAnalyses::all();
  }

};
// namespace
}

// The pass plugin's entry point: registers the pipeline element
// "nemo-cps-pass" (the whole pass) and, in the full-LTO pipeline, the two
// halves with LLVM's inliner between them, before the transformation, as
// native LTO inlines: a call native inlines across files is otherwise a
// CPS call, and what the inliner does to code already transformed is
// little. NEMO_CPS_PREINLINE=0 runs the pass whole, without it, for
// comparison and debugging.
extern "C" LLVM_ATTRIBUTE_WEAK ::llvm::PassPluginLibraryInfo llvmGetPassPluginInfo() {
  return {LLVM_PLUGIN_API_VERSION, "NemoCPSPass", LLVM_VERSION_STRING,
          [](PassBuilder &PB) {
            PB.registerPipelineParsingCallback(
                [](StringRef Name, ModulePassManager &MPM, ArrayRef<PassBuilder::PipelineElement>) {
                  if (Name == "nemo-cps-pass") { MPM.addPass(NemoCPSPass()); return true; }
                  return false;
                });
            PB.registerFullLinkTimeOptimizationEarlyEPCallback([&PB](ModulePassManager &MPM, OptimizationLevel Level) {
              if (const char *E = getenv("NEMO_CPS_PREINLINE"); !E || *E != '0') {
                MPM.addPass(NemoCPSPass(NemoCPSPass::Boundary));
                MPM.addPass(PB.buildInlinerPipeline(Level, ThinOrFullLTOPhase::FullLTOPostLink));
                MPM.addPass(NemoCPSPass(NemoCPSPass::Transform));
              } else {
                MPM.addPass(NemoCPSPass());
              }
            });
          }};
}
