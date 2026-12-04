# ADR 034: The event loop keeps pressure stall information

Status: accepted.

`CONFIG_PSI` off leaves `/proc/pressure` and the cgroup `*.pressure` files
nonexistent, and systemd-oomd and the other PSI users with nothing to read.
Linux keeps a task's PSI states in the scheduler core: `psi_enqueue` in
`enqueue_task`, `psi_dequeue` in `dequeue_task`, `psi_sched_switch` in
`__schedule`, and `psi_ttwu_dequeue` in a migrating wake-up. Under ADR 013 D0 the
event loop calls none of these, so with `CONFIG_PSI` on and nothing else,
PSI would count nothing a task does.

* **Keep PSI off and document it.** Every user of PSI breaks.
* **Have the event loop's equivalents do the core's PSI part.** Chosen.

**D1. The event loop keeps PSI where the core it replaces did.** Each
equivalent calls Linux's `psi_task_change` or `psi_task_switch` under the
run-queue lock of the task's CPU, as Linux's do; that lock also serializes
the per-CPU PSI state's other writers, `psi_memstall_enter` and the tick.

* **Switch.** A switch-out or switch-in calls `psi_task_switch(prev, next,
  sleep)` when `prev` and `next` differ. `sleep` is true only for a task
  that blocks or exits. A task that is preempted, yields or is throttled
  (ADR 033 D2) stays runnable, as it stays on a run queue in Linux.
* **Migration.** A switch-in that moves a task from another CPU clears its
  states there before `set_task_cpu` and sets them here after it. That is
  `psi_dequeue` and then `psi_enqueue(ENQUEUE_MIGRATED)`.
* **New task.** `wake_up_new_task` sets `TSK_RUNNING`.
* **Wake-up.** A parked task woken, or one that withdraws its own park
  after its switch-out slept it, goes through an operation
  (`NEMO_RQ_PSI_WAKE`) before it is queued. The operation takes its CPU's
  lock and does `psi_enqueue`'s wake-up: it clears `TSK_IOWAIT`, sets
  `TSK_RUNNING`, and sets `TSK_MEMSTALL_RUNNING` for a memory stall. The
  last two are read from its PSI states, which `psi_task_switch` set from
  its `in_iowait` and `in_memstall` as it went to sleep.

**Cost.** The wake-up is the only place this adds work the event loop did
not pay before -- the wake-up path is otherwise lock-free, and native Linux
takes the same lock on every wake-up. With `psi=0` or without
`CONFIG_PSI`, none of it runs.

**Measured** under HVF, four CPUs, against native built with the same
configuration:

* **CPU pressure.** Two spinners pinned to one CPU for ten seconds give
  `cpu` "some" `total` +10001 ms and `avg10` 55.61 (native: +10004 ms,
  55.60); a syncing writer's `io` pressure is 2 ms (native 3 ms).
* **Correctness.** The cgroup `*.pressure` files exist and no
  inconsistent-state report appears.
* **Cost.** Over hackbench's twelve configurations, PSI makes nemoOS 6.7%
  slower (geometric mean, 1.01 to 1.17), against 3.0% for native; the
  difference is the wake-up's lock operation.
