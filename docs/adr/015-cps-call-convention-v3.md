# ADR 015: CPS calls in registers, frames on the task's stack

Status: accepted 2026-09-28; stages A and B are the build's default since
2026-09-28, full LTP unchanged against ADR 013 stage 2 (the P9
measurements in docs/worklog.md). Replaces the call protocol of
ADR 002, ADR 004 and ADR 005 (heap TaskFrames, the trampoline, arguments and
results in memory), keeping ADR 003 (every function transformed) and ADR 013
(the event loop schedules).

## 1. Context

The protocol this decision replaces kept every value in memory at every
call: a call allocated a 256-byte-or-larger heap frame, wrote a six-word
header and its arguments to it, and entered the callee through the
trampoline; a return wrote the result into the parent's frame, freed the
frame and re-entered the parent through the trampoline. Measured on HVF
against Linux built from the same tree without the pass (docs/worklog.md
P7, P8), a CPS call under it costs about 8-10 ns where a native call costs
1-2 (Measured).

## 2. Decision

1. **One ABI, in registers.** Every transformed function and every
   continuation is `void f(frame_sp, frame, a, b, ...)`: the chain's frame
   stack pointer, the frame the code belongs to, and its arguments (or, for
   a continuation, the callee's result) in registers, AAPCS64 for the rest.
   Still one ABI for everything (ADR 002, 003), just not through memory.
2. **Frames hold only what crosses a call.** A function's frame is what the
   pass already computes to cross a state (ADR 002's 2026-09-27 rule):
   address-taken locals, and the caller's continuation (function and state)
   with the caller's frame. Superseded by ADR 024: values that cross a call
   stay in registers (the slots s0..s8), with a slot save area in the frame
   at a wait point.
3. **Frames live on the chain's own frame stack.** A call pushes the callee's
   frame by moving the frame stack pointer, a return pops it. A task's frame
   stack is Linux's own task stack (`THREAD_SIZE`), below the `pt_regs` at
   its top: the memory Linux already allocates (ADR 012). Superseded by
   ADR 025: the stack is 8 KB (`THREAD_SHIFT` 13, set by the build
   directory), and a chain that goes deeper continues in a
   `THREAD_SIZE`-aligned segment from the core's cache, not in a heap
   segment linked from the stack's end; the room check, one compare at each
   push, is unchanged.
   * *Which frames are on a stack.* Exactly those inside their own task's
     stack, `frame - task->stack < THREAD_SIZE` (Support: `slab_free_frame`,
     `nemo_frame_below`); transformed code reads the header's `on_stack` --
     the former `virtual_cpu_id`, which nothing read -- written 1 by
     whoever places a frame on a stack, while a heap frame's zeroed header
     never reads as one. The `THREAD_SIZE`-aligned stack makes a stack
     frame's offset its address modulo `THREAD_SIZE`; everything else is a
     heap frame, and so are its callees' frames.
   * *Where a stack chain starts, and where interrupt and trap chains run.*
     Where the task's kernel stack is empty: a trap from EL0, and a new
     task's own function (`ret_from_fork`'s), with that first frame at the
     top of the stack, below `pt_regs`. Interrupt chains, frames Support
     makes for a task, and chains of tasks without a stack stay on the
     heap, so no two chains share a stack. Superseded by ADR 025: interrupt
     chains and a synchronous trap's chain run in stack segments from the
     core's cache (decisions 4 and 5).
4. **A call enters its callee directly; a return is a direct call of the
   caller's continuation.** No trampoline: a return calls the continuation
   its frame holds, and a context is installed only where the event loop
   dispatches a chain (ADR 013), the only place a chain can start running on
   a core; the child's task is the caller's, whose context is installed.
   * *Push.* A direct call places the callee's frame (its exact size,
     16-byte aligned) below the caller's when the caller's frame is on the
     stack and the callee's fits above a 256-byte margin (`STACK_END_MAGIC`);
     Superseded by ADR 025: with no room below, the call takes a
     `THREAD_SIZE`-aligned segment and pushes on inside it. Frames are
     16-byte aligned as the frame argument's alignment attribute says, so a
     push needs no masking; the register entry (state -1, the only negative
     state) and the entry from memory (state 0) are tested apart from the
     resume states, whose default is unreachable. An indirect call pushes
     too and enters its callee from memory, since the target may be
     Support's (the only such target from a CPS call site is `cpu_ops'`
     `cpu_boot`), its frame the larger of the prototype's and the target's
     stamp; a call of one of Support's functions by name pushes too, each
     freeing its frame before it resumes its caller.
   * *Support's own calls* go under the calling frame of the same task when
     it is on the stack (`nemo_frame_below`): the run-queue operations'
     calls into Linux, an op for its caller (a wake-up, a switch-out),
     `__schedule`'s call. A switch-in starts from the event loop as the
     core's idle task, whose stack no chain uses, so its op goes at the top
     of that stack; an op runs to its end with interrupts masked and never
     waits, so no two share it; init_task's stack is a real `THREAD_SIZE`
     stack, so the test is exact for it too.
   * *Heap paths make no native call for a frame.* Every heap path that can
     is a tail call into Support, so a transformed function needs no native
     frame: a direct register call takes `nemo_cps_heap_call`, with the
     callee in the caller's `yield_val` and the retry state in the header's
     `retry_state`; any other call whose arguments fit in six registers --
     an indirect call, a call of Support's by name, a call entered from
     memory, a variadic call (`printk`) -- takes `nemo_cps_alloc_resume`,
     which allocates the frame and re-enters the caller through its handler
     at the stored state with the frame in r0. Calls with more arguments,
     or non-integer or non-pointer arguments, still allocate natively.
   * *Pop and freeing.* Every return enters its parent's handler directly
     with the result in r0. Superseded by ADR 021: a return passes the
     result in r0 only; `yield_val` keeps a result that crosses the event
     loop. A frame on the
     stack is always under a parent of its own task, so there is nothing to
     install or free; a heap frame of a transformed function has a *bridge*
     whose handler (`nemo_cps_bridge`) frees the frame and resumes the real
     parent -- or none for a chain's first frame -- through the trampoline
     with the result, and comes from `nemo_call_frame` (Support's,
     `nemo_cps_heap_frame` for the pass's heap paths); a frame for one of
     Support's functions has its real parent, and that function frees its
     frame and resumes its caller. A frame is
     freed by what it returns through -- a stack frame by being popped, a
     heap frame by its bridge, Support's by Support -- so `slab_free_frame`
     does nothing for a stack frame, and Support code that drops a frame it
     did not make (a parked continuation of a task that exits) is right for
     both kinds.
5. **Suspension is unchanged in meaning.** A chain that blocks leaves its
   frames on its stack and its top continuation parked (ADR 013); a wake-up
   queues it, and dispatch calls the continuation. The task's context
   (which task, which CPU) belongs to the chain, not to each frame.

## 3. Stage A

The first build stage: registers and direct returns, frames still on the
heap. A transformed function is `void f(frame, r0..r6)`: a fresh entry
takes its arguments in registers, a resumed state the callee's result in
`r0`; Support enters a handler the same way (arguments from the frame's
argument slots on a fresh entry, the result from `yield_val` on a
resume). The frame header stays, so every boundary keeps its meaning; a
register entry is tested before the resume switch (`cps_resume`). The
header is laid out for the call's stores: handler and parent at 0 and 8,
the state and `on_stack` at 16 and 20, the task at 24, the retry state at
32, `yield_val` at 40. An indirect call whose arguments are all registers
enters a target that carries the pass's stamp with registers, anything
else (Support's) from memory. The two stages are separable, and each is
measured on its own (Measured).

## 4. Stage B

The second build stage: frames on the task's stack, the design of decision
3, built as the default. The build passes the pass
`offsetof(task_struct, stack)` and `THREAD_SIZE` from
`include/generated/nemo_linux_offsets.h`. Measured on the host model at
1.9 ns per call, against 3.1 for stage A and 8.3 for today's protocol
(Measured).

## 5. Alternatives

* **Every value in memory at every call** (the protocol this decision
  replaces, of ADR 002, 004 and 005): a CPS call costs about 8-10 ns
  against 1-2 ns native, and no single part of it is a large share of that
  (Measured).
* **Writing the header as two forced pair stores**: 126 fewer instructions
  per ping-pong round trip but slower on HVF, tpool 16/4/0 2.2M -> 1.9M
  jobs/s (Measured); not kept.

## 6. Consequences

* A rewrite of the pass's core and of every boundary, in one step:
  ADR 003 allows no half-transformed kernel.
* The frame stack's overflow path must be right the first time it is
  taken, which is rarely.
* The gain in the kernel was estimated, not measured: 7.1 -> 1.9 ns per
  call on the host model; the kernel's calls also carry Linux's own work.
* NemoCPSPass: call-site and return lowering, frame layout on the frame
  stack, argument and result registers, continuations, varargs and
  aggregate returns under the new ABI. The state machine inside a
  function (ADR 002) stays.
* Support: every boundary and adapter that builds or runs a frame
  (run-queue operations, uaccess, EL0 entry and exit, interrupt chains,
  fork's first frame, boot), and the frame stack's overflow segments.
* ADR 014 is removed. The magazines stay for Support's own uses.

## 7. Measured

* HVF, against Linux built from the same tree without the pass
  (docs/worklog.md P7, P8): hackbench 1.3-4.0x slower, a futex-mutex
  thread pool 1.04-2.5x slower; a one-core futex round trip 2.79 us
  against 0.70; about 208 CPS calls, 62% of the time in transformed
  Linux code, 20% in the switch path, which is transformed Linux code
  too; a CPS call costs about 8-10 ns where a native call costs 1-2. No
  single part of the protocol is a large share of it: removing the
  allocator entirely is at most 13.7% (ADR 014), and removing trampoline
  passes cut instructions 11% but not time.
* Host, the same call tree (tools/bench/cps_prototypes/call_conventions.c, M4, per call):

  | convention | ns/call |
  |---|---|
  | native calls | 0.90 |
  | today's protocol | 7.1 (8.3 in the stage runs) |
  | stage A: heap frames with registers and direct returns | 3.1 |
  | stage B: frames on a per-chain stack, values in registers, return by calling the caller's continuation | **1.9** |

* Full LTP unchanged against ADR 013 stage 2 (docs/worklog.md P9).
* HVF, tpool 16/4/0: writing the header as two forced pair stores took
  126 fewer instructions per ping-pong round trip but was slower, 2.2M ->
  1.9M jobs/s; not kept.
