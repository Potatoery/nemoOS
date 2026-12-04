# ADR 033: CPU cgroups are the event loop's own queue tree

Status: accepted (2026-10-09); chosen over two alternatives below,
results at the end.

## Context

`CGROUP_SCHED` and `FAIR_GROUP_SCHED` are off, so the cgroup v2 cpu
controller does not exist: systemd's `CPUWeight=`/`CPUQuota=` and LTP's cpu
controller tests have nothing to act on. Turned on with the queues as they
stand, every key reads the task's own `se.vruntime`, which with groups is
relative to its group's cfs_rq: a core's flat queue orders per task, a group
of ten tasks gets ten times the CPU of a group of one, and `cpu.weight`
changes nothing. `cpu.max` counts but never stops anything, since 6.18
throttles a task through `task_throttle_setup_work` from `pick_task_fair`,
which the event loop replaces. Group entities' weights are never computed
either: their cfs_rqs hold nothing under ADR 013 D0, so `calc_group_shares` never
runs.

## Options

* **Let Linux pick** (enqueue entities, call `pick_task_fair`): reverses ADR 013 D0,
  and the 48 of 104 round-trip frames that enqueue and dequeue cost (ADR 013 §1)
  would be paid at every level of the hierarchy. Rejected.
* **One flat queue, task weights multiplied by the group shares above them**:
  no group entity to be eligible or to carry lag, a throttled group emulated
  by moving its tasks aside -- the policy approximated, not represented.
  Rejected.
* **The hierarchy as the queues' own structure.** Chosen.

## Decision

**D1. A cgroup is an entity of the event loop.** On each core a group with
runnable work there has a node: a queue level of its own -- a heap of
entries, its floor, `sum_w` and `sum_wk`, as the root queue has -- and an
entry in its parent's level, with its own key, deadline and weight, as a
group sched_entity has in its parent cfs_rq. A task's entry goes in the
level of its group (`task->sched_task_group`); a group's node is in the
level of its parent group; the root group is the core's queue itself, so a
system without cgroups runs exactly as before. The event loop takes the
first entry of the root level, and when that is a group's node, the first
of that node's level, down to a task (`pick_next_entity` walking
`group_cfs_rq`). When a task leaves its core, the run time it had is
charged to each node above it on that core, at that node's weight, and the
node's entry moves in its parent's heap (`update_curr` at each level).
Placement, lag and the EEVDF test of ADR 013 §7/§8 apply within a level, to the
level's own average. Real-time tasks stay in the root level (ADR 013 D10;
`RT_GROUP_SCHED` stays off), and so does the boot chain.

A node's weight is its group's share on this core, `calc_group_shares`'
rule: `tg->shares` times the group's runnable weight on this core over its
runnable weight on all cores, bounded below by `MIN_SHARES`. Linux estimates
those weights with PELT because a CPU cannot see the others' queues; the
event loop holds every core's queues, so it uses the weights themselves:
the node's level and the entity running under it, summed for the group in
one counter all cores add to. A node is reweighted when that weight changes
on its core (a task in or out, picked or put, as `update_cfs_group` runs at
enqueue, dequeue and `put_prev`), its lag scaled to the new weight as
`reweight_entity` scales `vlag`. A group that has just become runnable gets
its full share at once, where PELT ramps it in over about a hundred
milliseconds -- a difference from native by design.

**D2. A throttled task waits at the return to EL0.** Running out of quota
and refilling it stay Linux's (`account_cfs_rq_runtime`, `throttle_cfs_rq`
from the switch's `put_prev_task`; `distribute_cfs_runtime`,
`unthrottle_cfs_rq`), moving only `throttle_count` on the cfs_rqs, the limbo
lists staying empty. What 6.18 does with the tasks is the scheduler's:
`pick_task_fair` gives a task of a throttled hierarchy a task_work that
dequeues it onto its cfs_rq's limbo list on the way back to user space.
Under ADR 013 D0 there is nothing to dequeue, so the event loop does the same at its
own return to EL0 (`nemo_el0_resume`): a task whose cfs_rq on its CPU has
`throttle_count` above zero leaves the CPU like a blocking task, its
continuation parked in nemoOS's limbo, and is queued again as woken once
the count is zero. Whoever unthrottles -- the period timer's interrupt or
its CSD, a `cpu.max` write returning to user space, any reschedule -- is
followed by a look at the limbo. A task in the kernel is not stopped, as in
6.18.

The prev == next fast path of ADR 013 §10 skips the switch, and so `put_prev_task`'s
`check_cfs_rq_runtime`: it is not taken for a task whose cfs_rq is out of
runtime. A group alone on its CPUs is never throttled (50% of two CPUs used
both).

`SCHED_AUTOGROUP` stays off: every session would be a hidden group, and
every task would pay for a hierarchy nobody configured.

## Steps

* The configuration (`CGROUP_SCHED`, `FAIR_GROUP_SCHED`, `CFS_BANDWIDTH`)
  is on, and Linux's group code keeps `cfs_rq->curr` at every level
  balanced through the switch's `put_prev_task` and `set_next_task`.

## Results

Measured under HVF with four CPUs against the native kernel built from the
same configuration; each figure is CPU time over eight seconds of spinners
pinned as stated, and matches native within 1%.

| Test | nemoOS | native |
| --- | --- | --- |
| `cpu.weight` 100 vs 400, one CPU | 1600 / 6403 ms | 1600 / 6403 ms |
| 4 tasks vs 1, equal weight, one CPU | 3999 / 4003 ms | 4000 / 4003 ms |
| 1 task vs 4 spread over four CPUs (per-core shares) | 6398 / 25613 ms | 6400 / 25657 ms |
| nested: A, and B split 100:300, one CPU | 4002 / 999 / 2999 ms | -- (expected 4000 / 1000 / 3000) |
| `cpu.max` 20% of one CPU | 1602 ms, 90 throttled | 1600 ms, 90 |
| `cpu.max` 50%, two CPUs | 3998 ms | 3999 ms |
| `cpu.max` 150%, four CPUs | 12003 ms | 11997 ms |
| `cpu.max` 10% then `max` | 802 then 4002 of 4000 ms | 798 then 4002 ms |
| systemd `CPUWeight=` 100 / 400, `CPUQuota=30%` | 1602 / 6413, 2401 ms | 1603 / 6411, 2399 ms |

LTP `cfs_bandwidth01` passes on both. A stress that makes, weights, moves
tasks between and removes groups for a minute runs without warnings; the
cgroup sweep runs before a node is linked, at most once a second, and a
dead group's node is taken over in place.
