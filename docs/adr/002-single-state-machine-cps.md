# ADR 002: Every function becomes one state machine on a TaskFrame

Status: accepted; the call protocol was superseded 2026-09-28 by ADR 015, the
leaf-selection logic by ADR 003. "Stackless" in this record means what
ADR 001 decision 5 says.

Superseded by ADR 003 (2026-09-23): every function is transformed into the
same state-machine ABI, so the pass contains no leaf selection; the former
dynamic-leaf identification and ThinLTO call-graph determination are gone.

## 1. Context and Problem Statement

### 1.1 Structural Limitations of the Existing Implementation (NemoCPS v1)
NemoCPS v1 selected only the blocking functions and physically cut the CFG
(`splitBasicBlock`, `CodeExtractor`, `CloneBasicBlock`). That caused:

* SSA collapse at the split points: hand-tracked `DemotePHIToStack`,
  `SSAUpdater` and `LiveOuts` became tangled and crashed the LLVM Verifier at
  compile time.
* A dual ABI: separating synchronous from asynchronous (`.cps`) functions and
  generating a Bridge Wrapper caused stack occupancy and double enqueueing at
  runtime.
* Per-core state: a per-core static arena caused use-after-free under work
  stealing and made cross-core freeing impossible.

### 1.2 The Runtime Reality of NemoOS
* Stackless dispatch: NemoOS's CPU cores build no stack and run only the
  `while true { dispatch(queue.dequeue()) }` loop.
* Fully symmetric stateless execution: events and task frames belong to the
  system-wide lock-free pool, not to any particular core.

---

## 2. Core Design Principles (nemois 4 Principles)

1. Root Cause Resolution: abolish the sync/async discrimination (`isBlockingAPI`,
   Dynamic Dict) and transform every C function into one state machine.
2. Stability: remove `CodeExtractor` and function fragment cloning entirely,
   blocking LLVM SSA verification errors at the source.
3. Efficiency: task frames are issued and reclaimed in O(1) from the symmetric
   lock-free slab.
4. Readability & Predictability: unify the signatures of all transformed
   functions into a single ABI.

---

## 3. Detailed Architecture Design

### 3.1 Single State-Machine Transformation

Instead of splitting a function into multiple `.continuation_xxx` fragment
functions, function F is restructured into a `switch (frame->state)` within a
single function. The state machine inside a function is what ADR 015 keeps.

Superseded by ADR 015: the enqueue-and-yield protocol around it -- a heap
TaskFrame per call, arguments and results in memory, the callee enqueued and
the parent re-enqueued on return -- costs about 8-10 ns per call against 1-2
ns for a native call; ADR 015 keeps the single ABI but passes arguments and a
resumed call's result in registers, pushes frames on the task's own stack, and
enters callee and parent directly.

**Values that go in the frame (revised 2026-09-27).** A transformed function
returns once per call, and the next state starts anew in the dispatch switch,
so register values cannot cross states. The only values that go in the frame
are, in the CFG that has become the state machine, the values whose definition
does not dominate their use. Everything else stays an SSA value (a register).

* PHI nodes stay PHI nodes. The only cut edge is the one to the continuation,
  and the continuation has no PHI nodes.
* Arguments are read from the frame's argument slots each time they are used.

An earlier rule demoted every value used outside a block and all PHI nodes to
the frame, so even functions without calls spilled every local through memory
(`valuesCrossingStates` in `NemoCPSPass.cpp`).

**Storage location (revised 2026-09-30).** A value that goes in the frame is
stored not right after its definition but right before the call it crosses
(`demoteSunk` in `NemoCPSPass.cpp`). A use in the same state as the definition
still uses the SSA value; only a use in a different state reads the slot. The
store happens right after the definition when a use that reads from the slot
is reachable without crossing a call, when a definition in the same state
reaches but does not dominate a call (a loop header also entered from a later
state), or when the crossed call sits in a deeper loop than the definition.
On every path the store happens at the first call after the definition, in
front of any use that reads from the slot. Of the kernel's 100,207 crossing
values, 43,470 moved to in front of a call. HVF 4-core hackbench thread g=10
-4% (1.111 -> 1.066 s). `NEMO_CPS_SINK_SPILLS=0` selects the previous behavior.

### 3.2 Indirect Calls and Frame Sizes

* Function pointers held in structs (e.g. `file_operations`) are all the
  single ABI, so an indirect call follows the same protocol as a direct one
  (call protocol superseded by ADR 015).
* When the callee's frame size is unknown at the call site (indirect call),
  allocate the maximum frame size among the transformed functions of the same
  function type.
* The frame size the pass computed for each function is recorded in the image
  (the 8 bytes before the function entry point, `"NCPS"` | size). Untransformed
  nemoOS code that creates a frame for a Linux function must read this value
  (`nemo_cps_frame_bytes`). Guessing the size overwrites the next block.

### 3.4 Virtualization of Linux Hardware Dependencies (current, get_cpu)

1. TaskFrame-based virtual context (Primary): the current macro does not read
   a hardware register (`sp_el0`) but maps to the currently dispatched frame's
   `virtual_task_struct` pointer.
2. UP (Uniprocessor) virtualization view (Fallback): from Linux's viewpoint the
   CPU appears as a single core (ID=0), the physical parallelism distributed
   underneath by the symmetric event loop and work stealing;
   `smp_processor_id()` and `get_cpu()` are simplified at the IR level to
   return the constant 0, removing lock contention and per-CPU memory
   allocations.

### 3.5 Symmetric Lock-Free Frame Slab Pool

* Alloc: a frame comes in O(1) from the fixed-size-class slab pool.
* Ownership transfer: the core that takes the frame acquires ownership
  (zero-copy).
* Free: the block returns to the pool in O(1) lock-free fashion when its
  chain ends.
(A call's frame itself is superseded by ADR 015: it is pushed on the task's
own stack; the slab serves the frames Support makes.)

---

## 4. LLVM Pass Transformation Pipeline (NemoCPSPass v2)

[Whole kernel source (.c)] ->(Full LTO)-> [single LLVM module], then:

1. Current/Per-CPU Rewriter (hardware-dependent macros -> frame fields)
3. State Identifier & Frame Builder (states at the call sites, the Frame struct)
4. Single-Function Switch Restructuring (one switch-case per function, CFG not cut)
5. Uniform Frame Alloc/Free & Enqueue Injection (the Slab Allocator and
   `enqueue_task` at call sites) -- superseded by ADR 015: a call enters the
   callee directly and a return enters the parent directly.

---

## 5. Improvements over the Previous Approach

* LLVM Verifier stability: v1's CFG splitting crashed the verifier
  (`DemotePHI`, `SSAUpdater`); v2 keeps the switch branches inside a single
  function.
* Dispatch overhead: v1 paid a C stack and a nested bridge wrapper; v2's event
  loop dispatches the frame directly.
* Multi-core safety: v1's per-core arena was a use-after-free risk under
  stealing; the symmetric lock-free slab has no per-core arena.
* Build pipeline: v1 required a two-pass taint text dictionary extraction; v2
  transforms all functions in a single module with Full LTO.
* Pass size: a regularized state-machine transformer of roughly 300~400 lines
  instead of the CFG cloning and patching logic.
