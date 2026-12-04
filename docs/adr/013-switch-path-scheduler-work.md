# ADR 013: How much of Linux's scheduler a switch runs

Status: accepted 2026-09-27 (decisions in §5; amended §6–§12; D1 amended by ADR 026). Amends ADR 009 decision 8. The idle loop is ADR 032, CPU cgroups ADR 033, pressure stall information ADR 034, NUMA placement ADR 035.

## 1. Context

ADR 009 decision 8 makes Linux's run queues describe each CPU: a switch runs
Linux's own `dequeue_task`, `put_prev_task`/`set_next_task`,
`update_rq_clock` and, on a wake-up, `activate_task`, through the
`nemo_rqop` engine. The event loop, not `pick_next_task`, chooses what
runs.

Measured 2026-09-27 on a one-core pipe ping-pong (HVF; frames counted with
per-step counters, time with `cntvct` accumulated in the kernel):

| | per round trip |
|---|---|
| time | 3.98 µs, of which the six run-queue operations take 1.57 µs (40%) |
| frames | 257, of which 104 are allocated inside run-queue operations |
| instructions (TCG `-icount`) | 53,600; native Linux does the whole round trip in 6,900 |

Of the 104 frames, CFS enqueue and dequeue are 48, `set_next_task` 12,
`update_rq_clock` 26 and locks 12. What nemoOS adds is the pass through
idle: a block switches the task out to idle and the next dispatch switches
idle out, two class operations, one clock update and one lock pair, about
10 frames. The cost is the CFS work itself, run as CPS code, the largest
single item left in a round trip.

## 2. Constraints

* Zero changes to generic Linux C (ADR 006). `enqueue_task_fair` and
  `dequeue_task_fair` do the tree update and the accounting (`update_curr`,
  PELT) together. Neither half can be called alone.
* Linux's own paths change a queued task's scheduling in place:
  `set_user_nice`, `__sched_setscheduler`, `sched_setaffinity` →
  `move_queued_task`, cgroup moves. All of them dequeue and re-enqueue a
  task whose `on_rq` says it is queued. A task that is marked queued but
  is not in the tree corrupts the rb-tree on the first of them.

## 3. Options

1. **Switch prev → next directly.** When a task blocks and the core already
   has the next frame, make one switch without the idle interlude, as
   `__schedule` does. Within §8. Saves about 10 of 257 frames (4%). The
   race to handle is a wake-up of the blocked task before the switch
   completes, which native Linux handles with `on_cpu` (`ttwu` waits or
   queues on the wake list).
2. **Keep only the state Linux reads.** Do not keep tasks in the CFS tree
   on the switch path: keep `on_rq`, `nr_running`, `curr`/`on_cpu`, and
   account runtime (`update_curr`) at block and tick. Every Linux path in
   §2 that dequeues or enqueues a queued task becomes a Support boundary.
   The upper bound is most of the 40%. It reverses §8's premise that
   Linux's scheduler runs unmodified, and the boundary surface is large.
3. **Make the CFS code cheaper, not less.** Every CPS-transformed function
   executes 2–4 times native's instructions (`__update_load_avg_cfs_rq`
   610 against 152). Reducing that in the pass (docs/worklog.md P4) shrinks this path along with everything else, with no
   change to §8.

## 4. Recommendation

Do 3 first. It is general, it needs no decision against §8, and its result
bounds what 2 would be worth. Do 1 when the switch path is next changed.
Decide 2 only if, after 3, the switch path is still the largest item, and
then with the boundary list of §2 enumerated.

## 5. Decision (2026-09-27)

The event loop is what schedules. Under §8 the switch has lost only its
mechanical half: the scheduler bookkeeping, most of what a Linux switch
costs, is still done, twice per block and as CPS code.

* **D0.** A runnable task is a frame in the event loop's queues and nowhere
  else: Linux never sees it queued (`on_rq` 0, `TASK_RUNNING`). A running
  task is its CPU's `rq->curr`/`donor` with `on_cpu` set and its entity as
  `cfs_rq->curr`, not in the tree. A blocked task's continuation is parked.
  Linux's policy paths that dequeue and re-enqueue a queued task
  (`__sched_setscheduler`, `set_user_nice`, `__do_set_cpus_allowed`) then
  find it not queued and only reweight; for the running task they
  `put_prev_task`/`set_next_task` it, which with it off the tree only sets
  and clears `cfs_rq->curr`.
* **D1.** Runtime is Linux's own accounting. The event loop's dispatch runs
  `set_next_task`, and a task leaving its CPU runs its class's
  `update_curr` and `put_prev_task`; the tick's `update_curr` sees
  `cfs_rq->curr`. So `sum_exec_runtime`, the thread group's CPU time (what
  process CPU timers fire on), cgroup time and the nice-weighted
  `se.vruntime` are all Linux's. nemoOS writes none of them. Amended by
  ADR 026: Support writes the common case's switch accounting natively, so
  this holds only outside that case.
* **D2.** The event loop orders runnable tasks fairly by weight: per core,
  real-time tasks first by priority, then normal tasks by `se.vruntime`,
  which D1 has Linux compute from nice. A task placed on a core starts no
  lower than that core's minimum less one slice, as `place_entity` does,
  so a long sleeper cannot starve the others. The tick asks for a switch
  when the running task has run a slice past the lowest queued.
* **D3.** Affinity is kept where the event loop places and dispatches.
* **D4.** Linux's load balancer has nothing to move and is not relied on;
  the event loop balances: a wake-up prefers an idle allowed core, and an
  idle core takes from another core's queue. Amended by §12: busy cores
  balance by pulling from the most loaded core every 64 ms, and a switch
  pins a migration-disabled task to its CPU.
* **D5.** `rq->nr_running` is written from the event loop's own counts.
* **D6.** Accepted when the full LTP under HVF has no new failures and no
  FATAL, oops or stall, and the P7 benchmarks are measured against native;
  the target is a one-core futex round trip within 2x native's.
* **D7.** Built beside the §8 engine behind one switch, compared on the same
  image, and the §8 engine removed once this is accepted.

Stages: (1) D0, D1, D5 with the existing FIFO queues; (2) D2, D3, D4;
(3) the §8 engine removed.

## 6. Amendment (2026-09-29): a blocking switch-out switches to the next task

A task that blocks on a core whose event loop would run that core's first
queued task next -- the inbox, which the loop takes first, empty; the first
task another task, last on this CPU, allowed here -- switches the run queue
straight to it inside the switch-out, under the one lock, as `__schedule`'s
`pick_next_task` and `context_switch` do: `put_prev_task(prev, next)` and
`set_next_task(next)`, with no idle task in between and no second lock,
clock update or switch-in. The task is taken from the queue; once the
blocked task is parked, `__schedule` puts its continuation in this core's
inbox, and its dispatch starts no switch-in, since it is already `curr`. It
is not dispatched from `__schedule` itself: that may run inside a trap from
EL0, and a chain started there would return to EL0 on the trap's stack.
Anything else -- a yield or a preemption, whose task may still come first,
a first task last on another CPU, nothing queued -- switches to idle as
before. One-core ping-pong: 18,900 to 17,000 instructions per round trip.

## 7. Amendment (2026-09-30): lag kept across a sleep, and wake-up preemption

Measured with `tools/bench/programs/wakelat.c` (futex wake to the woken thread
running, HVF, 4 cores): a woken task queued behind a running task waited
for the next 4 ms tick, whatever the load -- p50 3.2–6.4 ms where native
Linux has 1–3 µs, and tpool 4 workers/1 producer p99 ≤1.05 ms against
native's ≤8 µs. Nothing preempted on a wake-up: Linux's
`check_preempt_wakeup_fair` runs only from `wakeup_preempt` after an
enqueue, and under D0 no task is enqueued.

**D2, amended.** A task that blocks keeps its lag, as EEVDF's
`update_entity_lag` and `place_entity` keep it: the floor of its core when
it blocks is recorded (`thread.cpu_context.x23`, unused by nemoOS's switch),
and when it is placed its key against the new core's floor is what it was
against that one, bounded to within one base slice of the floor either way,
as `place_entity` bounds the lag. D2 as first written credited every sleep
with a slice -- the sleeper credit CFS had and EEVDF dropped -- which with
wake-up preemption made nearly every woken task preempt.

**D8.** A wake-up preempts as EEVDF would decide it. Each core's run queue
keeps Linux's `sum_w_vruntime` and `sum_weight` for its queued fair tasks
(against the floor), and each switch records, for the task it picks, the
time, its key, its virtual deadline, its weight and when its slice
protection ends (`set_protect_slice` under `RUN_TO_PARITY`: its deadline,
at most a base slice). A woken task preempts the task running on a core
when `pick_eevdf` over that core would take it: it is eligible and first
in the queue, and the running task, its key advanced by the time it has
run, is not eligible or is past its protection, and no eligible queued task
has an earlier deadline. The woken task's deadline is its key plus a slice,
as `place_entity` sets it. Preemption is `TIF_NEED_RESCHED` and, for
another core, Linux's own `arch_smp_send_reschedule`. A real-time woken
task, or a queue of more than 32, is left to the tick.

**D4, amended.** A wake-up goes to an idle allowed core, the one it last ran
on first, then any; else to the core it last ran on, then this one, when it
would preempt there, its key taken as it would be placed there; else as
before. `select_task_rq_fair` also looks no further than `prev_cpu` and
this CPU before `select_idle_sibling`. Looking at every core for one to
preempt would also serve a woken task whose own two cores run protected
tasks (wakelat 1 pair + 4 spinners, p50 6.4 ms to 3 µs), but it cost
migrations in hackbench `-pipe` g=4 and tpool 4/4/0, and is not done.

Measured against the build before (HVF, 4 cores, alternating images, best of
9; wakelat quantiles are bucket upper bounds):

| | before | after | native |
|---|---|---|---|
| wakelat 4 pairs, p50 / p99 | 6.4 ms / 6.4 ms | 1 µs / 2 µs | 3 µs / 6–9 µs |
| wakelat 8 pairs, p50 / p99 | 6.4 ms / 6.4 ms | 1 µs / 2 µs | 1–3 µs / 10–11 µs |
| tpool 4/1/0 jobs/s, p99 | 1.70 M, ≤1.05 ms | 1.25 M, ≤2 µs | 1.08 M, ≤8 µs |
| tpool 4/4/0 jobs/s | 2.88 M | 2.52 M | 2.86 M |
| tpool 16/4/0 jobs/s | 2.17 M | 1.66 M | 1.37 M |
| hackbench thread g=1 / 4 / 10 (s) | 0.131 / 0.427 / 1.068 | 0.143 / 0.429 / 1.086 | 0.140 / 0.303 / 0.772 |
| hackbench -pipe thread g=1 / 4 / 10 (s) | 0.075 / 0.227 / 0.580 | 0.085 / 0.228 / 0.593 | 0.155 / 0.265 / 0.519 |

The throughput given up is what the wait bought: a producer that is never
preempted batches its wake-ups. Still at the tick: a woken task whose last
core and waker's core both run a task within its protected slice, with
more runnable tasks than cores (wakelat 4 pairs + 4 spinners, 2 pairs +
6 spinners). Full LTP under HVF:
the same per-test results as before (1,526 tests, 1,231 pass), no FATAL,
oops or stall.

## 8. Amendment (2026-10-07): lag against the average, the fair server, and the source run queue

LTP's default scenario found three defects in §7 and D0.

**D2, amended again: lag against the average.** §7 keyed a blocked task's lag
against its core's floor, the key of the last task taken. Linux keeps it
against the weighted average of the run queue, `avg_vruntime` (V), the curr
counted: `update_entity_lag` records `vlag = V - v` bounded by a slice and a
tick at the task's weight, and `place_entity` places it at `V - vlag`, the
lag inflated by `(W + w) / W`. With two tasks taking turns the floor follows
the one that keeps running, so a sleeper woke level with it, was never
eligible to preempt, and waited for the tick (LTP starvation, a parent
signalled 1,000,000 times by a child pinned to its CPU, ran out its time).
The lag is V less the key, recorded when the task blocks
(`thread.cpu_context.x23`; x24 says whether it is a lag, a task never
placed, or one placed and not blocked since), and V is computed from the
queue's sums and the curr's pick line (`nemo_runq_avg`). A task
made runnable without blocking keeps its key, carried to another core's V if
it moves, as `migrate_task_rq_fair` keeps lag. Amended by section 11: a move
takes a bounded lag, placed at the joining core's V less the lag. The lag is
taken after the switch-out's `update_curr`, as `dequeue_entity` takes it:
taken before, the vruntime was up to a tick stale, every sleeper looked owed
that much.

**D9: the fair server.** Under D0 a real-time task always sorts first, so a
SCHED_FIFO task that never sleeps took its core from every fair task for
good: ksoftirqd, the RCU kthreads, the shell that started it (LTP
sched_football did not finish). Linux 6.18 gives fair tasks a deadline
server (`fair_server_init`: 50 ms in each 1 s, deferred until fair work has
waited the period less the runtime). Each core's run queue does the same:
when fair tasks have waited 950 ms behind real-time ones -- since the core
last ran a fair task, or since one joined a queue that had none -- they
run ahead of them for 50 ms
(`nemo_fair_served`; the tick preempts the real-time task, and the queue
gives up its first fair task in place of its first real-time one). A fair
wake-up never preempts a real-time task (§7's test read a real-time curr's
vruntime as a key).
The idle task is not fair work: every switch-out names it on the way to the
next task, so counting it restarted the wait whenever one real-time task
preempted another (under TCG, constantly). A core that really idles has an
empty queue, and the wait starts again when the first fair task joins it.
While the server runs, the queue gives up its first fair task rather than
its first entry, so §6's switch to the next task and an idle core's steal
decide from the entry the queue gives up (`nemo_runq_next_at`); deciding
from the first entry could set another CPU's `cfs_rq->curr` and leave it
there (`WARN_ON_ONCE` in `set_next_entity` and `put_prev_entity`) or take
a task the core may not run.

**D0, amended: the source run queue.** A task moving to another core is still
its old CPU's until `set_task_cpu`; `task_rq_lock`, which
`__sched_setscheduler` and every change to a task's scheduling take, locks
that CPU's run queue. The switch-in locked the source only when Linux had the
task queued, which it never has, so a class change on another CPU
slipped between this core's `set_next_task` and the task's `put_prev_task`
and left `cfs_rq->curr` set (`WARN_ON_ONCE` in `set_next_entity` and
`put_prev_entity`). The switch-in holds both run queues for every move, as
`move_queued_task` does; `deactivate_task` still runs only for a task Linux
has queued.

## 9. Amendment (2026-10-07): real-time tasks across cores

D2 ordered real-time tasks within each core's queue only, so a
SCHED_FIFO task ran on one core while higher-priority real-time tasks
waited on others. Linux keeps the highest-priority real-time tasks
running across CPUs; the event loop keeps the same rules.

**D10.** A real-time task
* goes, when woken or new and no core it may run on idles, to the core
  running the lowest priority it preempts, the core it last ran on and then
  this one first among equals (`select_task_rq_rt`, `find_lowest_rq`), and
  preempts it at once rather than at the next tick (`wakeup_preempt_rt`);
* preempted, goes the same way to a core it preempts (`push_rt_task`), or
  back to the head of its priority on its own core, as a SCHED_FIFO task
  preempted stays at the head of its list;
* waiting behind a priority at least its own is taken by a core about to
  run something it comes before (`pull_rt_task`): the event loop's pick
  looks at the queues that hold real-time tasks (`nemo_rt_overload`, as
  `rto_mask`), and §6's switch to the next task gives way to that pick
  when such a task waits;
* runs after the others of its priority queued before it: a heap keeps no
  order among equal keys, so equal priorities are ordered by when they
  joined (FIFO, as each `rt_prio_array` list is).
A core's priority for these is its curr's (as `cpupri`), the idle task's
when it idles, and above every real-time task while its fair server runs,
as the deadline server is in Linux.

Measured: LTP sched_football (four offense, four defense and eight
crazy-fan SCHED_FIFO threads on four CPUs; the offense must never run)
failed 4 runs in 16 under TCG, where native Linux passes 16 in 16; with
D10, 24 runs in 24 under TCG.

## 10. Amendment (2026-10-08): a preemption switches to the next task, and idle cores wake only for work they may take

LTP starvation (a child pinned with its parent to one CPU signals the
parent 1,000,000 times) took 2.8x native's time under HVF and timed out
under TCG: too many switches, each with its own locked switch-in.
Measured with `/proc/stat ctxt` over 200,000 rounds on four cores:
600,000 switches against native's 400,000, at 2.0 µs each against 0.78 µs;
on one core the same run took 1.35x native's time, the path cost alone.

**§6, extended to a preemption.** A fair task that is preempted or yields
goes back on its core's queue at its key. When what that queue gives up next
comes before it, the switch-out switches to that task under the one lock, as
for a task that blocks, instead of going through the idle task: two
switches, each with its own locked switch-in, became one. A real-time task
still goes through the queue, since push may send it to another core (D10).
Measured on starvation: 3 switches a round to 2, native's count.

**Idle cores.** An idle core leaves its wait when it has work
(`nemo_core_has_work`), and every enqueue sends an event to all cores.
Another core's queue is work only when its first task may run on the idle
core, as `nemo_runq_steal` decides; each queue keeps, under its lock, the
cores its first task may run on (`top_cores`), so an idle core reads one
word and follows no frame that may be gone.

Measured: starvation, four cores, HVF, the host loaded alike: 200,000
rounds in 2.7–3.4 s before, 0.58–0.62 s after; the whole test 15.6 s to
3.0 s.

**prev == next.** `__schedule` called without blocking -- a `sched_yield`,
a preemption -- when nothing else may run on the core (its run queue, inbox
and event queue empty, no real-time task elsewhere for it to pull, the task
still its run queue's curr and allowed there) returns to the task at once,
as Linux's pick does when it picks prev: no switch-out, queue, dispatch and
switch-in. LTP shm_test calls `sched_yield` once per byte; under TCG it
took 837 s, 37 s after.

## 11. Amendment (2026-10-17): a task that moves takes a bounded lag

Reason: keys of two cores are not one scale. A queue's floor is the key it
last gave up, and stays behind the core's running task by as much as that
task has run since, so a key carried across by the two floors or the two
averages -- the steal's `key - floor(victim) + floor(here)`, a wake-up onto
another core, ADR 035 D1's move of a preempted fair task keeping its key -- is
unbounded in both directions: placed at the leaving core's average a task
arrived ahead of the joining core's tasks, placed below its floor it
arrived behind them and, as the lowest key there, took the core at every
tick until its key caught up.

**D2, amended: a move takes a bounded lag.**

* A fair task that leaves a core's queue for another's without blocking
  takes its lag as `migrate_task_rq_fair`'s dequeue does
  (`update_entity_lag`, `nemo_moving_lag`), against the leaving core's
  average with its running task and the task each counted once, bounded by
  a slice and a tick in the task's virtual time as a blocking task's is.
* The task is placed on the joining core at that core's average less the
  lag, as `place_entity` places it (`nemo_key_at_lag`).
* This holds for the steal, for a wake-up onto another core, and for ADR 035 D1's
  move; a grouped task moving between cores is placed afresh at its level's
  average.

**Measured** on the two wakelat settings above (`tools/bench/programs/wakelat.c`,
2 pairs and 6 spinners), 10 runs per boot, the kernels alternating, 3 boots
each:

* waits of 2 s or more reported (`[NEMO-ANOM] run queue`): 8 per boot (the
  report limit) before, none after; longest wake-up 0.41-13.1 s before,
  25.6 ms or less after -- native's longest in the same runs is 25.6 ms.
* **LTP default scenario** (HVF, 4 cores): the same counts as `full-preinline`
  (pass 1,975, fail 44, broken 25); only the two acl tests that depend on
  the state of /tmp differ. No oops, warning, stall or allocation error.

**Not changed: wake-ups locked to the tick.** With 2 pairs and 6 spinners,
about half the runs still wait for the tick at every wake-up, before and
after (12 and 14 of 30): every wake-up then finds the curr of both cores it
may go to inside its protected slice, both picked at the tick that also ran
the woken task (docs/worklog.md P18).

## 12. Amendment (2026-10-20): busy cores balance; a switch pins a migration-disabled task (amends D4)

* **D4, amended: busy cores balance.** Every 64 ms (Linux's busy interval
  for four CPUs: 4 ms times busy_factor 16), checked on the way out of an
  interrupt, a core pulls from the core whose queued fair weight, averaged
  per tick (a 1/8 step, as PELT smooths load), is the most, when that is
  past 117% of its own (imbalance_pct): half the difference, at most 32
  tasks (sysctl_sched_nr_migrate), none cache hot (task_hot),
  migration-disabled or grouped. A moved task takes its lag, as a steal
  does (§11). Judged on the instantaneous weight instead, hackbench g4 was
  5-15% slower.
* **A switch pins a migration-disabled task.** At both switch points, a
  task leaving its CPU inside `migrate_disable()` gets
  `cpus_ptr = cpumask_of(task_cpu)`, as `__schedule`'s
  `migrate_disable_switch` does; `migrate_enable` gives it back. Without
  it an idle core stole such a task and `set_task_cpu` warned and faulted.

**Measured** (docs/worklog.md P23): before, with every core
busy, wake-ups stayed on the waker's core -- LTP msgstress01 had 700 tasks
on one core and 20 on each other, each waiting 2 s; 32.6 s, now 14.9 s
(native 15.2 s). wakelat 2 pairs + 6 spinners no longer locks to the tick
(7/18 runs before, 0/18 after); hackbench g10 3-10% faster, g4 unchanged.
