# ADR 026: The event loop keeps the switch's accounting

Status: accepted and implemented 2026-10-19; native clock tried and reverted 2026-10-20. Amends ADR 013 D1.

## Context

* A same-core pipe round trip costs nemoOS 15,320 kernel instructions and
  native Linux 8,948 (ktrace, TCG `-icount`). Native's own scheduler is
  4,072 of them (46%).
* nemoOS runs two schedulers.
  * Its run queue decides (ADR 013 D0): 4,221 instructions with the rqop
    engine.
  * Linux's class operations account (D1): 2,429. Of these, PSI is 1,173,
    `update_curr`, `set_next` and `put_prev` 777, and `update_rq_clock` 205.
  * Together that is 6,650 against native's 4,072.
* The accounting is reached through the rqop engine (1,054), which exists
  only to call CPS-transformed Linux with a continuation.
* `update_curr` (6.18) does more than its name says:
  * the task's `exec_start` and `sum_exec_runtime`;
  * the thread group's runtime, when a CPU timer runs;
  * the cgroup's CPU time;
  * schedstats;
  * `vruntime` and the deadline;
  * the fair server's runtime and CFS bandwidth;
  * the reschedule decision.

## Options

1. **Compile Linux's accounting natively** (an exception to ADR 003, by a
   source annotation). The accounting is eleven functions whose static call
   closure is 1,360 functions: warnings, printk, CFS bandwidth throttling
   and tracing reach mm, block and net. Native code cannot call that closure
   without a synchronous bridge (ADR 004). Not viable.
2. **One Linux-side entry for a switch's accounting** (a patch in
   kernel/sched, CPS-transformed). It does `put_prev`, `set_next`, the PSI
   switch and the clock in one call. Only the engine's steps go.
3. **Support accounts the common case natively.** This is the decision.

## Decision

* **The case.** A fair task with all of the following:
  * in the root task group;
  * no CFS bandwidth on its run queue;
  * no running thread-group CPU timer;
  * schedstats off.
* **What Support writes.** At that task's switch-out and switch-in, Support
  writes what Linux's class operations would write, in native C:
  * `exec_start`, `sum_exec_runtime` and `prev_sum_exec_runtime`;
  * `vruntime`, by the task's `inv_weight` as `calc_delta_fair` does;
  * the deadline, as `update_deadline` renews it;
  * `cfs_rq->curr`;
  * the run queue's clock, as `update_rq_clock` advances it;
  * the fair server's runtime while that server is active (D9).
* **What stays Linux's call.**
  * PSI.
  * The cgroup's CPU time, for a task outside the root cgroup.
  * Every other class, a grouped task, and any task outside the case:
    their class operations, as today.
* **Linux's own paths stay correct.** The tick, `task_sched_runtime`,
  `sched_setattr` and a cgroup move read the same fields and compute from
  `exec_start` as before.
* **How it lands.**
  * Behind one switch (`NEMO_SWITCH_ACCOUNTING`), so both paths can be
    compared on one image.
  * It becomes the default only after LTP's sched, cgroup and timer tests
    pass with it.
* **No Linux source change.**

## Consequences

* **Expected gain.** About 12% of a pipe round trip:
  * accounting 777 -> about 150;
  * clock 205 -> about 50;
  * engine 1,054 -> about 250.
* **D1 changes.** "nemoOS writes none of them" no longer holds for the case
  above. Scheduling is what nemoOS brings in (ADR 008), and this is the
  accounting of its own decisions.
* **Maintenance.** The fields' meaning follows fair.c's `update_curr`,
  `update_se`, `update_deadline` and `set_next_entity`. These change between
  Linux releases, and each upgrade has to check them against Support's copy.
  The case's conditions keep that copy small; every rarer case stays
  Linux's.
* **Still open.** The run queue's own cost (4,221) is not touched here.

## Implemented (2026-10-19)

* **Scope as built.**
  * Support writes:
    * `update_curr`, for a task leaving its CPU and for a previous task put
      at a switch-in;
    * `put_prev_entity`;
    * `set_next_entity`;
    * the idle task's `set_next`, which is its start time when there is no
      SMT.
  * Still Linux's calls:
    * the run queue's clock: `sched_clock`'s state is private to
      kernel/time/sched_clock.c;
    * PSI;
    * the idle task's `put_prev`, which takes idle time off the fair server.
* **The fair server's bits.** They are read on every check, from the word
  after `flags`: bit 4 must be set and bit 5 clear. A check computed once at
  boot can see a CPU whose server is not yet initialised.
* **Measured**, against the same image without it:

  | | before | after |
  |---|---|---|
  | same-core pipe round trip, instructions (TCG) | 15,479 | 14,599 (-5.7%) |
  | 200 µs timer sleep, instructions | 12,051 | 11,913 (-1.1%) |
  | same-core pipe round trip (HVF, 3 boots) | 1.27 µs | 1.19 µs (native 0.85 µs) |
  | ping-pong, 4 pairs | 1.43 µs | 1.32 µs (native 0.95 µs) |
  | tpool 16/4/0 | 1.40 M jobs/s | 1.48 M jobs/s |

  * The gain is half the estimate: the clock and PSI stay CPS calls, so the
    rqop engine's steps around them stay too.
* **LTP default scenario.** Pass 1,969, fail 54, broken 21. Only the
  /tmp-dependent acl tests differ from the image without it, and there is
  no oops, stall or allocation error.
* **The clock stays a CPS call.** Tried natively 2026-10-20 with a patch
  exporting `sched_clock`'s latch: `update_rq_clock` 205 -> 184
  instructions, a pipe round trip -0.4%, inside the spread of one image
  measured twice (about 1%). A clock update is about 50 instructions a
  call, CPS or native. Not worth a second change to generic Linux C, so
  reverted.
* **docs/worklog.md P22** has the measurements.
