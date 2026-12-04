# ADR 020: `current` is read from sp_el0, as Linux reads it

Status: accepted 2026-10-17; the LTP scenario passes.

## Context

Linux reads `current` with `mrs sp_el0` (`get_current()`). Rewriting
that asm (`rewriteCurrentAndPerCPU`) loads the frame's
`virtual_task_struct` instead, so every frame must carry its task and
every call copies it:

```
ldr  x9, [x0, #0x18]      // own task
...
stur x9, [x0, #-0x48]     // the child's task
```

That is two of the eleven memory operations a CPS call and its return
cost. They run on every call; native has none. nemoOS keeps sp_el0 as
Linux does, wherever Linux code runs (ADR 016):
* the trampoline installs the task it dispatches (`support.c`, the
  `installed` check);
* a trap from EL0 sets it (`nemo_el0_enter`);
* the switch paths and boot set it (`boot.S`, `support.c`).

## Decision

1. The pass leaves `mrs sp_el0` alone. `current` is Linux's own again.
2. A frame's `virtual_task_struct` is written only where nemoOS reads
   it: when the frame is handed to anything but its parent.
   * **A wait point.** The suspending function writes its own frame's
     task (from sp_el0) before it parks.
   * **A heap frame** (`nemo_cps_heap_call`, `nemo_call_frame`).
     Support writes it.
   * **A frame Support makes** (EL0 roots, kthreads, timers, work
     items). Support writes it.
3. A direct call on the task's stack does not write the child's task
   and does not read its own.

Readers keep their meaning. The trampoline and the event loop dispatch
only frames that came to them by one of the three ways above. A parent
resumed by its child's return does not read its task: the child's
return goes straight to the parent's handler, with no trampoline.

## Alternatives

* **Read `current` from the frame** (`rewriteCurrentAndPerCPU`): every
  call copies the task, two of the eleven memory operations a call and
  its return cost.

## Consequences

* Two memory operations fewer per call.
* `current` costs an `mrs` instead of a load, as on native.
* The invariant moves: wherever transformed code runs, sp_el0 is the
  task whose frames it is running.
  * It holds for EL0 traps, the trampoline and the switch.
  * Each path that enters transformed code has to be shown to keep it:
    IRQ chains (the interrupted task), softirq, the idle task's chains
    and boot (`init_task`).
  * A path that breaks it gives a wrong `current`. Such a path is a bug
    at the boundary, not in the pass.
* Every change of a core's current goes through `nemo_set_current()`,
  which writes sp_el0 with it: five places — the EL0 entry, the
  dispatcher, a task leaving its core, the event loop's idle, and the
  end of an interrupt. Support's run-queue operations and interrupt
  chains run as the core's current task (`nemo_core_ctx[].current`); a
  change there without sp_el0 would count a chain's preemption in
  another task's `thread_info`.
* `slab_free_frame` tests a frame's `on_stack`, not its address against
  `task->stack`. Whoever places a frame writes `on_stack`: the pass's
  push, `nemo_frame_below`, the EL0 roots, and the idle-stack run-queue
  operation. Heap frames have it zeroed.
* `nemo_slab_free_block` clears +20 (the `on_stack` word), not +24; in
  a cgroup group node +20 is the upper half of the parent pointer. The
  pt_regs copies are freed through it too.
* A debugging check, built in on request (`NEMO_CPS_CHECK_CURRENT=1`),
  compares sp_el0 with `frame->virtual_task_struct` wherever the latter
  is written. It catches the paths above before they are trusted.

## Measured

* A 64 KiB tmpfs write makes about 1070 calls; the two task copies run
  on each of them.
* Kernel instructions per operation (`tools/bench/host/tcg_instruction_trace.py`), against
  the pre-inlined kernel:

  | operation | before | after |
  |---|---|---|
  | getppid | 559 | 548 |
  | tmpfs write | 126.5 K | 126.1 K |
  | fork | 1.35 M | 1.23 M |
  | pipe | 23.46 K | 23.45 K |

  In tmpfs, loads and stores fell by 1771 per write; the `mrs` that
  replaces the loads is an instruction too, so the total barely moves.
  Where `current` was what kept a call (getppid's `__task_pid_nr_ns`),
  the function is one state of 25 instructions.
* An audit build compared the frame's task with sp_el0 at all 11405
  reads of `current` in the kernel and reported what it found from idle.
  In a hackbench and syscall workload it
  found 130 differences, all at `preempt_count()` reads in
  `queued_spin_lock_slowpath`; with every change of a core's current
  going through `nemo_set_current()`, the same workload shows no
  difference. Under the LTP default scenario (`full-chk3`, HVF,
  4 cores) it reports nothing: every one of the 11405 reads, across the
  2549 tests, saw sp_el0 equal to the frame's task. The results match
  `full-preinline`'s, except `acl_inherit01` and `acl_other01`, which are
  broken in `full-preinline` and pass here (the /tmp-full flake). The
  controllers suite passes with no difference from `full-preinline`.
