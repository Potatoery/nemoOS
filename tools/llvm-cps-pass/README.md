# NemoCPSPass

An LLVM pass plugin that turns every function of Linux into a state machine
with one calling convention, so that a task that waits leaves frames for
nemoOS's event loop instead of a parked thread. Why nemoOS does this is in
`docs/adr/` (003, 015, 024); this file says what the pass does and how its
source is laid out.

## Where it runs

Linux is built with full LTO. `scripts/kernel/cps_lto_ld.sh` is the `LD` of
that build: it runs `ld.lld` with `--load-pass-plugin`, so the pass sees all of
`vmlinux.o` as one module. Each loadable module is linked by itself the same
way. The pass is registered twice (`llvmGetPassPluginInfo`, the end of the
source file):

* as the pipeline element `nemo-cps-pass`, which runs it whole;
* in the full-LTO pipeline, as two halves with LLVM's own inliner between them
  (ADR 019): `Boundary`, then the inliner, then `Transform`.
  `NEMO_CPS_PREINLINE=0` runs it whole instead, for comparison.

## What a transformed function is

Every function becomes `void f(s0..s8, frame, r0..r6)`, `preserve_none`. `s0..s8`
are the slots (ADR 024: values that cross a call stay in registers and are
passed on), `frame` is the function's `TaskFrame` and `r0..r6` are arguments
(or a callee's result). The frame starts with a header (`struct.TaskFrame`:
handler, parent frame, state, task, retry state, result) followed by what the
function keeps across calls. The `state` word says how the function was entered:

| state | entry |
|---|---|
| `0xffffffff` | a direct call from transformed code, arguments in registers |
| `0` | a fresh frame from memory: Support, an indirect call, a retry |
| `k > 0` | the resume after the k-th call, its result in `r0` |

The function starts with a dispatch on that word (`buildEntryDispatch`), so the
register entry is tested first and the resume states are a `switch`. Every
call that enters transformed code is a **yield point**: the block after it is
entered from the dispatch, never by falling through, and what is live across
it is in the frame (or recomputed, or kept in a slot). A call pushes the
callee's frame below its own on the task's stack and enters the callee
directly; a return enters the parent's handler directly. The event loop takes
a chain only where it waits.

The eight bytes before a transformed function's entry are its stamp: `"NCPS"`
in the high half and the frame size in the low half, which is how Support and
indirect calls learn a callee's frame size (`nemo_cps_frame_bytes`).

## Phases

`NemoCPSPass::run` is a short list; each step is a member function.

| Step | Function | What it does |
|---|---|---|
| Boundary | `prepareBoundary` | Exports the Linux functions Support calls, splits off those Support replaces, routes `VBAR_EL1` writes to nemoOS's vectors |
| Native symbols | `loadNativeSymbols`, `collectNativeDeclarations` | A function the module only declares but a link input defines is Linux's assembly: called natively, never transformed |
| Inlining | `inlineSmallCallees` | Tiny callees and callees with few callers are inlined into their callers before transformation |
| Choosing | `classifyFunctions` | Every function with a body is transformed |
| Setup | `beginTransformation` | The CPS prototype, the frame stack's geometry, Support's entry points |
| Phase 1, per function | `transformFrame` | Its frame and its code, below |
| Phase 2, per function | `buildStateMachine` | Its states and the calls between them, below |
| Module | `redeclareCpsCallees`, `markPreserveNone`, `markDeclarationsDsoLocal`, `exportRuntimeToModules`, `verifyTransformedModule` | The module as a whole |

**Phase 1** (`transformFrame`) makes the new function and decides what is in its
frame:

1. `createCpsFunction` moves the blocks into the new function.
2. `buildEntryDispatch` builds the three entries.
3. `splitAtYieldPoints` cuts the code after every call that enters transformed code.
4. `valuesCrossingStates` finds the values live across a yield point. Of these,
   `rematerialiseValues` drops those a state can compute again (address
   arithmetic and casts of a kept value), `keepValuesInSlots` moves the most
   read to slots (off by default, ADR 038) and `spillValues` stores the rest,
   before the calls they cross rather than after their definition.
5. `layoutFrame` and `bindFrameFields` choose the frame type, sharing space
   between allocas that are never live in one block (`noteAllocaLifetimes`),
   and make arguments and allocas fields of the frame.
6. `lowerReturns` makes every return enter the parent's handler directly.

**Phase 2** (`buildStateMachine`) lowers each yield point (`lowerYieldPoint`):

1. `resolveCallee`: a transformed callee is entered with registers; Support's
   functions and an indirect call's target from memory, an indirect target
   being tested for the stamp (`classifyIndirectTarget`).
2. `sizeCalleeFrame`: the callee's frame size, and where a variadic call's
   arguments go after it.
3. `allocateChildFrame`: the frame is pushed on the task's stack when this
   frame is on it and the callee's fits (`pushOrHeapFrame`); otherwise it comes
   from Support's heap path, which allocates it and re-enters this function at a
   state of its own (`emitAllocResume`), so no transformed function ever makes
   a native call for a frame. `emitAllocFail` retries on this core.
4. `writeChildHeader`, `passCallArguments`, `enterCallee`: the child's header,
   its arguments (registers or frame), the state to resume at, and the call.
5. `resumeAfterCall`: the result, from `r0` or the frame.

`addResumeCases` adds the states to the dispatch, `reloadSlotsOnResume` handles
the slots a wait point saved, and `finishTransformedFunction` gives the new
function the original's name and stamps its frame size.

## Environment

Set by `scripts/kernel/cps_lto_ld.sh`; the pass stops without the first two.

| Variable | Meaning |
|---|---|
| `NEMO_TASK_STACK_OFFSET`, `NEMO_THREAD_SIZE` | `offsetof(task_struct, stack)` and `THREAD_SIZE`, from the build's offsets |
| `NEMO_NATIVE_SYMBOLS` | a file of the symbols the link's inputs define |
| `NEMO_EXPORT_RUNTIME` | export nemoOS's runtime symbols so loadable modules can call them |

Switches for comparison and debugging, all optional:

| Variable | Default | Meaning |
|---|---|---|
| `NEMO_CPS_PREINLINE` | on | `0` runs the pass whole, without LLVM's inliner between its halves |
| `NEMO_CPS_INLINE_LIMIT` | 12 | largest body (IR instructions) inlined anywhere; `0` inlines nothing |
| `NEMO_CPS_INLINE_FEW_CALLERS`, `NEMO_CPS_INLINE_FEW_SIZE` | 1, 150 | most call sites and largest body of a function inlined for having few callers |
| `NEMO_CPS_INLINE_LIST` | off | print each inlined function |
| `NEMO_CPS_REMAT` | on | `0` keeps every value in the frame; `kept` recomputes from kept values too |
| `NEMO_CPS_REMAT_KINDS`, `NEMO_CPS_REMAT_SKIP`, `NEMO_CPS_REMAT_LIST` | | narrow, exclude (by function) and list the recomputed values |
| `NEMO_CPS_SINK_SPILLS` | on | `0` stores each spilled value after its definition |
| `NEMO_CPS_SLOTS_KEPT` | 0 | values kept in slots per function, at most 9 (ADR 038) |
| `NEMO_CPS_SLOTS_MINUSES` | 2 | reads a value needs to be worth a slot |
| `NEMO_CPS_SPILL_STATS` | off | count the spilled values by kind |
| `NEMO_CPS_DUMP` | | print the frame type and IR of this function |

## Building and checking a change

```sh
cmake --build tools/llvm-cps-pass/build
touch linux/kernel/panic.c        # kbuild does not notice a changed plugin
./scripts/kernel/build_cps_kernel.sh --no-modules
```

The build prints `[NemoCPS]` lines: how many functions were inlined,
transformed, spilled, kept in slots. A change that must not alter the result,
such as moving code between functions, is checked by relinking: the script says
`Reproduced the object that was already in the tree` when `vmlinux.o` is
byte-identical. The link is deterministic, so a changed object means a changed
transformation.

## Rules for changing it

The pass is the place for a boundary fix (ADR 008): nothing here renames a
Linux function, rewrites its behaviour by name, or repairs Linux's state. A
function the pass treats specially is one nemoOS replaces (the boundary list
in `exportForBoundary`) or one Linux wrote in assembly.
