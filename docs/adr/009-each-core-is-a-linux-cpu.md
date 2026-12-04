# ADR 009: Each core is a Linux CPU

Status: accepted 2026-09-24; decision 8 superseded by ADR 013. Taking a CPU down and up and the spin-table enable method are ADR 036; a core's index and a CPU that boots at EL2 are ADR 037.

## 1. Context

The port had given Linux a uniprocessor view: before `start_kernel` it set
the possible, present, online and active masks and `nr_cpu_ids` to CPU 0,
NemoCPSPass rewrote every `smp_processor_id()` and `get_cpu()` to 0,
`smp_init` was a stub, and `sched_init` an override that set only `rq->curr`
and `rq->idle` on four run queues.

Nothing set `tpidr_el1` on cores 1 to 3. Linux's per-CPU accessors
(`this_cpu_*`, `this_rq()`, `raw_smp_processor_id()`) go through that
register, so those three cores read and wrote the static per-CPU template in
the image -- one area shared by three CPUs at once -- while core 0 used
CPU 0's. Linux assumes a CPU's per-CPU data is touched only by that CPU, with
interrupts or preemption disabled; the view broke that everywhere per-CPU
data is used (run queues, RCU's per-CPU state, `irq_stat`, softirq pending
bits, per-CPU lists). The first measured consequence was
`__sched_setscheduler` dereferencing a NULL `rq->rd`: Linux's policy code
running on run-queue state Linux never built.

Under QEMU the secondary cores are held powered off until PSCI `CPU_ON`;
they run only once Linux brings them up.

## 2. Decision

**Every core is a Linux CPU.** Linux sees as many CPUs as the device tree
describes, builds a per-CPU area, run queue and idle task for each, and each
core runs Linux code as that CPU: `tpidr_el1` holds its per-CPU offset and
`smp_processor_id()` is its number.

What nemoOS provides, and only that (ADR 008):

1. **Bringing a CPU up** (hardware entry). Linux's `smp_init` runs as
   written: `idle_threads_init`, the hotplug threads, `bringup_nonboot_cpus`,
   and `__cpu_up`, which publishes the idle task in `secondary_data.task` and
   calls the enable method's `cpu_boot`. That is the boundary: PSCI `CPU_ON`,
   as Linux's own does, with nemoOS's per-core entry (`nemo_secondary_boot`)
   in place of `head.S`'s. The core sets itself up, then does what
   `__secondary_switched` does -- `tpidr_el1` from `__per_cpu_offset[cpu]`,
   `sp_el0` the idle task -- and runs Linux's own `secondary_start_kernel`,
   which ends in `cpu_startup_entry`. The port's `cpu_startup_entry` does all
   of Linux's but the idle loop (`PF_IDLE`, `cpuhp_online_idle`) and returns
   the core to the event loop, which is its idle.
2. **Scheduling honours affinity.** A task runs only on a core in its
   `cpus_ptr`. A frame for a task that is not allowed on the dispatching core
   is handed to one that is, through a per-core queue that work stealing does
   not take from. `smpboot_thread_fn` checks it:
   `BUG_ON(td->cpu != smp_processor_id())`.
3. **A chain stays on its core between scheduling points.** Linux code moves
   between CPUs only where it can be preempted or sleeps; with
   `CONFIG_PREEMPT_NONE` that is `schedule()`. The pass's retry after a failed
   frame allocation resumes on the same core.
4. **The scheduling boundary is `__schedule`.** Every way into scheduling --
   `schedule()` with `sched_submit_work` and the workqueue's sleeping and
   running hooks, `cond_resched()`, `yield()` -- is Linux's own; the port's
   `__schedule` does what the core does for the task leaving the CPU
   (`rcu_note_context_switch`, clearing `TIF_NEED_RESCHED`, blocking a task
   that sleeps voluntarily, requeueing one that stays runnable). Linux's
   `sched_init` builds the run queues, so tick and wake-up code set
   `TIF_NEED_RESCHED`, and `cond_resched()` runs Linux's own `__schedule`.
5. **A task that leaves a core leaves it.** Once a task queues or parks its
   own continuation the core runs as its idle task, so an interrupt taken
   before the event loop resumes runs as the idle task -- not as a task
   another core may already be running, whose `preempt_count` `irq_enter`
   would then race.
6. **The idle loop keeps Linux's contract with RCU.** When the event loop
   finds nothing to run it waits between `ct_idle_enter` and `ct_idle_exit`,
   as `default_idle_call` does; with more than one CPU no grace period ends
   otherwise. It does not wake parked tasks: waking one runs `kthread()`
   past its first sleep, before its creator binds it.

Linux keeps everything else, including `sched_init`, the idle tasks and the
masks. The pass does not rewrite `smp_processor_id()`.

Linux's Spectre and Meltdown mitigations that live in `entry.S` -- vector
variants (BHB), trampoline vectors (KPTI), firmware calls on entry and exit
(SSB) -- run in nemoOS's vectors, as Linux selects them per CPU (ADR 028).
The ones in C are Linux's own.

7. **The switch keeps the rest of `context_switch`'s bookkeeping.** With
   four CPUs each of these was a hang or a crash:
   * `rq->curr` names the task running on the CPU (`do_sched_yield` calls
     `rq->donor->sched_class->yield_task`), and a switch away clears the
     previous task's entity from `cfs_rq->curr`, as `put_prev_entity` does;
   * a task that an interrupt finds running while other work waits for a CPU
     is asked to yield as `resched_curr` asks -- `TIF_NEED_RESCHED` and,
     because arm64 folds it into the preempt count, `preempt.need_resched`,
     which is what `cond_resched()` reads; `__schedule` clears both;
   * a task's continuation starts with interrupts enabled, as a task runs
     after `finish_task_switch`: the port returns from EL0 to the event loop
     without an `eret`, so nothing else unmasks them;
   * a sleeping task's continuation is kept in the task, in
     `thread.cpu_context` where `__switch_to` keeps a switched-out task's
     registers -- a table of sleepers has a size, and tasks beyond it ran
     instead of sleeping.

8. **Linux's run queues hold what Linux's would** (2026-09-25). Superseded
   by ADR 013: a runnable task is a frame in the event loop's queues and
   nowhere else, so Linux never sees it queued (ADR 013 D0); the run-queue
   operations the switch ran were the largest item of a round trip, as CPS
   code.

## 3. Consequences

* Per-CPU kernel threads (`cpuhp/N`, `ksoftirqd/N`, `migration/N`, per-CPU
  kworkers) run on their CPU.
* RCU hears from four CPUs. The scheduler's side of that contract is what
  `__schedule` does for RCU (`rcu_note_context_switch`), and the event loop's
  idle is an idle CPU to RCU.
* Where the scheduler places a task (`task_cpu`) is what it reports to Linux.
* nemoOS's own heap (the frames' backing store), written for one core, is
  under one interrupt-safe lock.
* Linux's assembly is called natively by transformed code: NemoCPSPass takes
  the functions its module declares but the link's inputs define
  (`scripts/kernel/cps_lto_ld.sh`) and leaves those calls with the C convention.
  A hand-kept list missed routines one at a time: `crc32_be_arm64_4way` was
  called with a TaskFrame.
