# ADR 035: NUMA balancing places a task where Linux asks for it

Status: accepted.

Automatic NUMA balancing moves pages -- all Linux's mm: the scan, the
hinting faults and the migration -- and tasks. A task move
(`migrate_task_to`, `migrate_swap`, through `migration_cpu_stop` and
`__migrate_swap_task` on the stopper) moves a task Linux has queued and
records any other task's destination in `p->wake_cpu`, which
`select_task_rq` reads as the CPU it last ran on.

Under ADR 013 D0 no runnable task is queued in Linux, so every move is a task
move; the event loop reads no `wake_cpu`, so the task half of the
balancing does nothing.

**D1. The event loop places a task where `wake_cpu` says.**

* **Choosing a core.** When the event loop chooses a core for a woken or
  new task (`nemo_runnable`), the core it ran on last is `wake_cpu`, as
  `select_task_rq` reads `prev_cpu`.
* **Requeueing a preempted fair task.** A preempted fair task is requeued
  on `wake_cpu`'s queue when that names another core the task may run on:
  the switch-out the stopper caused, where `__migrate_task` would have
  moved a queued task.

`set_task_cpu` keeps `wake_cpu` equal to the task's CPU at every other
time, so nothing else changes. The lag a task carries is still taken
against the queue of the CPU it ran on (`nemo_placed_key`).
`CONFIG_NUMA_BALANCING` is on.

**Measured** on two QEMU nodes, memory bound to node 1, the task starting
on node 0 and then free to run anywhere:

* Pages migrate to the task's node, 32768 of them, on both kernels as on
  native.
* Where Linux asked for the task to move, it moved (final CPU 3); the
  pages went over twice in that run. The choice stays Linux's
  (`task_numa_migrate`), made from each CPU's load, which under ADR 013 D0 counts
  only the task running there, so it can go either way.
* LTP `numa` on two nodes: 121 pass, 3 skipped, on both kernels.
