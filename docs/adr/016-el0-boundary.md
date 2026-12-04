# ADR 016: The EL0 boundary keeps Linux's own state where Linux keeps it

Status: accepted 2026-09-29.

## 1. Context

The EL0 vectors, `nemo_el0_trap` and `jump_to_el0_regs`, are the port's
`kernel_entry` and `kernel_exit` (ADR 008). They once copied a trap's
registers and FP/SIMD state through a per-core buffer, marked every task's
FP state foreign on every trap, and sent every return to EL0 through the
event loop.

## 2. Decision

1. **Registers go where Linux keeps them.** The vectors save a trap's
   registers straight into the task's `pt_regs` and, when needed, its
   `user_fpsimd_state`; the return loads them from there.
2. **FP/SIMD state follows Linux's `TIF_FOREIGN_FPSTATE` protocol.** With
   the flag clear, the task's state is live in the CPU it runs on, as
   Linux's own `kernel_entry` leaves it: the vectors do not save it, and
   Linux's `exit_to_user_mode` does not restore it. A task's chain leaving
   its core -- blocking, yielding, going back to EL0 through the queue,
   retrying -- saves a live state and sets the flag (`nemo_leave_cpu`), the
   part of `fpsimd_thread_switch` that is the port's. Only the task a core
   runs can have its state in that core's registers.
3. **nemoOS's own code does not touch FP/SIMD registers.** Support is built
   `-mgeneral-regs-only`, as Linux's kernel code is; `boot.S` names the few
   places that save and load them.
4. **Back to EL0 from the trap.** A trap whose handler reaches the return
   to EL0 before it returns -- a system call that does not wait -- goes back
   to user space from the trap itself, unless this core's inbox or event
   queue has work, which the event loop would run first. Runnable tasks in
   the run queue do not stop it: they get the core as Linux's do, when this
   task blocks or when the tick asks it to schedule (ADR 013 D2). The
   vectors restore the event loop's stack before the `eret`, so nothing
   nests.
5. **Per-core state has a cache line of its own.** The EL0 boundary's
   per-core state lives in `nemo_core_ctx`, 128 bytes per core (the line of
   the M-series cores). Superseded by ADR 029: the event queues, the inbox's
   two ends and the counters the event path bumps are fields of the core's
   one `struct nemo_core`, in Linux's per-CPU memory.

## 3. Consequences

* `tools/bench/programs/fpsimd_state_check.c` checks (2): threads keep values in all 32 SIMD
  registers across system calls, yields and futex waits on four cores.
  Marking a trapping task's state foreign while it was live lost register
  values in it; with the rule above none.

## 4. Measured

* Pipe hackbench under TCG: the old copy path was a third of the kernel's
  instructions more than native's.
* HVF, 4 cores, against native Linux: hackbench pipe g=1 1.78x faster,
  thread g=10 1.77x slower; a thread pool of 16 workers 1.21x faster.
