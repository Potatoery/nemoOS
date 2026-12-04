# Work log (P1–P61)

nemoOS's measurements and investigations are recorded in date order. Each entry records the method, the numbers, the result and what remains, and
the measurement environment is also recorded per entry. Decisions are in the ADRs. Names like `full73q` in the text are only the names of the local
runs at the time, and the logs are not kept. The numbers needed for comparison are recorded in the entries.

### P1. Scheduler work on the switch path (switch cost), 2026-09-27

- **Breakdown (2026-09-27, 1 core ping-pong, frames per round trip):**

  | op (2 per round trip) | frames | main items |
  |---|---|---|
  | WAKE | 38 | `activate_task` 24, `update_rq_clock` 8, lock/unlock 4 |
  | SWITCH_OUT | 40 | `dequeue_task` 24, `update_rq_clock` 8, switch to idle 4, lock/unlock 4 |
  | SWITCH_IN | 28 | `set_next_task(t)` 12, `update_rq_clock` 10, `put_prev(idle)` 2, lock/unlock 4 |

  CFS enqueue/dequeue, `set_next_task`, clock updates are also what native's `__schedule` and
  `try_to_wake_up` do. What nemoOS does beyond native is the switch via idle (blocked
  task → idle → next task). That adds two class ops, one clock update, and one lock
  pair per round trip, about 10 frames.
- **Problem:** the event loop already knows "who is runnable and on which core", yet
  every switch runs all of Linux's CFS work in CPS. 40% of the round-trip frames come
  from here. Two things can be done step by step.
  - **Step 1 (within ADR 009 decision 8):** when the next task is ready, SWITCH_OUT and
    SWITCH_IN are merged into a single switch (prev → next). Same shape as native.
    The effect is about 10/257, i.e. 4%.
  - **Step 2 (ADR 009 decision 8 revised):** the plan below.
- **Plan:** for Linux's run queue, keep in sync only what Linux **reads**. What is needed is
  `on_rq`, `nr_running`, `curr`, `on_cpu`, load, and exec-time statistics. Split by target:
  - `on_rq`, `curr`, `on_cpu` are needed at every switch. Cheap field writes, so no CPS call.
  - Accounting such as vruntime, load average (PELT), `sum_exec_runtime` is updated in one batch
    at tick or block time.
  - `put_prev_task`/`set_next_task` are the state that Linux's selection logic (`pick_next_task`) writes.
    As long as the event loop does the selection instead, what these two must guarantee has to
    be redefined first.
- **Rule compliance:** ADR 009 decision 8 must be revised. Decision 8 is the decision that
  "Linux's run queue describes the CPU". The description is kept in sync at observation time
  instead of at every switch. In "nemoOS brings in only what it replaces" (ADR 008),
  scheduling is an area nemoOS replaces, so this is consistent with the principle.
- **First step:** break down the frame counts per rqop op and per step (temporary counters). Among them,
  check what LTP requires (`sched_*`, `/proc` statistics, `nice`).
- **Expected effect:** the cap is 40% of the ping-pong frames. However, if CFS enqueue/dequeue
  is left as is, the gain stays at step-1 level. To gain more, the accounting itself must be taken out of the switch path.
- **Verified in time (2026-09-27, HVF, 1 core, accumulated `cntvct`):** of the 3.98 µs ping-pong round trip,
  the 6 run queue ops are **1.57 µs (40%)**. About 0.26 µs per op. User time is 0.16 µs,
  and the syscall return path via the event loop is 0.11 µs. The time share of run queue ops is
  similar to the instruction share (about 34%), so there is no specially expensive instruction.
  The amount of CFS work itself, CPS-transformed, is the cost. **The largest remaining single item.**
- **Risk:** paths where Linux-side decisions read run queue state, such as load balancing, `sched_getaffinity`,
  and cgroup accounting. Check with each LTP suite.

### P2. Memory of blocked tasks (stack), 2026-09-27

- **Problem:** 16 KB of VMAP stack is allocated per task, and nemoOS uses only about 330 B (`pt_regs`)
  of it. Chain frames are stacked separately from the stack. Of the measured chain depths, 98.9% are within 16 KB
  and the maximum is 45.8 KB.
- **Plan:** make the task stack allocation a boundary. Add to the pass's `splitSupportBoundary`
  `alloc_thread_stack_node`/`free_thread_stack`, and have Support provide a small region holding only `pt_regs`
  and what Linux reads from the stack area. What Linux reads is `end_of_stack`'s
  `STACK_END_MAGIC`, `task_pt_regs`, stack range checks (`object_is_on_stack`,
  `/proc/<pid>/stack`), etc.
- **Rule compliance:** the execution model (the stack) is what nemoOS replaced, so it is within ADR 008's scope.
  Adding the boundary is the same approach as `try_to_wake_up`. `THREAD_SIZE` is fixed in the arch
  headers (`MIN_THREAD_SHIFT` 14), so configuration alone cannot shrink it. Without modifying Linux C,
  the boundary is the only way.
- **First step:** exhaustively survey where Linux reads and writes the task stack area.
  Write the ADR draft from that list.
- **Expected effect:** from 16 KB to under 1 KB per blocked task (frames excluded). With 1000
  sleepers, about 15 MB; for a server handling tens of thousands of connections, hundreds of MB.
- **Risk:** debug paths that assume the stack range. KASAN and stackleak are off in the current
  config (`linux/.cps/.config`).

### P3. Preemption at call boundaries (time budget), 2026-09-27

- **Problem:** while a long-running kernel chain holds the core, other chains on the same core
  wait. There is no guarddog from ADR 001 §4.1.
- **Plan:** switch Linux's preemption model to `CONFIG_PREEMPT_LAZY` (or `PREEMPT`). Then
  Linux itself creates a preemption point at every `preempt_enable()`, and in CPS that point
  becomes a yield that parks the chain. nemoOS only has to check on EL1 IRQ return and in the trampoline whether `need_resched`
  matters.
- **Rule compliance:** a build configuration change (allowed by ADR 006).
- **Expected effect:** not throughput but latency. When a chain uses the CPU for a long time,
  the wakeup latency of other tasks.
- **First step:** build a latency-measuring benchmark (a long CPU-bound chain in the kernel and a short
  ping-pong on the same core), and compare LTP before and after the config change.

### P4. CPS cost per call, 2026-09-27

- **Status:** about 16 ns per call. Of the causes, the confirmed one is the allocator's
  interrupt masking; removing it improved 6–10% (`bba36b1`).
- **Instruction count measurement (2026-09-27):** running QEMU TCG with `-icount shift=0` makes
  1 ns of guest time equal to 1 instruction, so the ping-pong's elapsed time is the number of
  executed instructions. Both kernels on cortex-a57, 1 core. Per-function distribution from `-d exec,nochain` logs
  under the same conditions (idle loop excluded with `-dfilter`, as the difference between the 1000-iteration and 6000-iteration windows).

  | | nemoOS | native |
  |---|---|---|
  | instructions per round trip | 78,800 | 6,900 (**11.4x**) |
  | time for 1 round trip on HVF | 4.22 µs | 0.80 µs (5.3x) |

  nemoOS's instruction breakdown (75,900 for 1 round trip):

  | part | instructions | share |
  |---|---|---|
  | `nemo_trampoline` (passed 462 times) | 15,564 | 20.5% |
  | `slab_alloc_frame` | 13,812 | 18.2% |
  | `slab_free_frame` | 9,249 | 12.2% |
  | header zero-fill (`__pi_memset_generic`) | 6,091 | 8.0% |
  | magazine push/pop | 5,120 | 6.8% |
  | run queue op engine, dispatch | about 4,000 | 5% |
  | **protocol runtime total** | **about 52,500** | **69%** |
  | Linux function bodies | about 23,400 | 31% (3.4x native's total) |

  Per call: about 87, about 46, and about 60 instructions for allocation, free, and the trampoline. The same Linux function
  once CPS-transformed takes 2–4x the instructions (`anon_pipe_read` 1,326 vs 367,
  `__update_load_avg_cfs_rq` 610 vs 152).
- **Interpretation:** the problem is the instruction count, not memory stall. nemoOS executes 11x
  the instructions yet takes only 5x the time, so IPC is about 2x native's (the protocol code
  is simple and predicts well). However, cutting instructions does not cut time proportionally. Removing the trampoline stack frame cut 10%
  of instructions and 1% of time; inlining the header zero-fill cut 8% of instructions but left time unchanged.
- **Plan:**
  1. Try cutting the per-call protocol instructions all at once. Make allocation and free one
     restartable region including the header record, move the counters and bucket computation to
     constants at the call site, and minimize the trampoline check. The goal: about 190 down to about 50.
     Partial removal had only a weak effect, so do it all at once and check the time effect.
  2. Reduce the instruction increase (2–4x) of CPS-transformed bodies in the pass. Targets are
     state saves, unnecessary frame stores, and state dispatch. Start by disassembling a few
     functions and comparing them against native.
  3. A per-chain arena kept in registers (needs an ADR) is judged after the result of 1.
- **Result of 1 (`e46f99a`):** made allocation and free one assembly region and removed the trampoline counter.
  Instructions went 78,800 → 53,600 (−32%), time fell syscall −5%, ping-pong −6~9%. Protocol
  instructions are cheap per instruction. The next gain is not instructions but **the amount of work done** (P1's
  CFS work).
- **Operation costs measured on HVF (in kernel, averaged over 1,000,000 runs):** `mrs cntvct` 0.23 ns, `isb`+`cntvct`
  8.8 ns, `mrs cntpct` 772 ns (traps to the hypervisor; must not be used on hot paths), interrupt
  mask+restore 4.1 ns, `ldaxr`/`stlxr` 3.4 ns, `dmb ish` 0.34 ns, `msr sp_el0`/`tpidr_el0`
  0.23 ns. alloc+free is 2.1 ns (C version 5.0, masking version 9.0).

- **Result of 2 (`8367461`):** the pass now keeps only values that cross states in the frame (ADR 002 revised).
  Previously, values used outside blocks and all PHIs were demoted into the frame. Function code shrank,
  (`__update_load_avg_cfs_rq` 258 → 168 lines, native 136) and the image went 17.5 → 16.5 MB.
  Ping-pong round-trip instructions went 53,600 → 52,000 (−3%), HVF time 1 core 198.6 → 185.5 ms
  (−7%), 4 pairs 228 → 214 ms, syscall ×1 0.72 → 0.69 s, fork 0.28 → 0.26 s.
  - **Correction:** the `8367461` commit message and the earlier revision of this document said "23,300 instructions, 77 ms"
    That value was measured on a build with a uaccess bug. On that build the ping-pong's
    `read` did not block and failed immediately with `-EFAULT`; the benchmark did not check the return value,
    so it ended without a real round trip. The bug was fixed in `5338e3c` (the uaccess adapter's retry state
    was not initialized). The benchmark now also fails and ends on transfers other than 1 byte.
- **Trampoline inlining at call/return sites (reverted after measuring):** the pass put the
  trampoline's fast-path check and a direct branch at every call and return site. Image 16.5 → 24.4 MB (+47%) with ping-pong
  instructions −9%, time −2~3%, syscall −3%. No gain, so it was not kept.
- **Remaining floor cost: one syscall (2026-09-27, `tools/bench/programs/syscall_cost.c`, `getppid`):**

  | | nemoOS | native |
  |---|---|---|
  | HVF time | 230 ns | 64 ns |
  | instruction count (TCG icount) | 3,758 | 264 |

  Breakdown (3,844): trampoline 986 (about 30 passes), alloc/free about 1,030, register/FP copy 295,
  trampoline slow path 120, Support's EL0 path about 300, Linux body about 1,100. One syscall is
  about 15 CPS calls, with about 130 protocol instructions per call. Here the instruction count
  difference mostly explains the time difference (about 730 cycles at IPC 4–5).
- **Next:** the per-call protocol, above all the trampoline. Returns have one site per function,
  so the pass inlines the fast path at return sites, and calls branch directly when the callee is
  fixed. The earlier call-side-only attempt gave image +30% for 2–4%, but now that bodies have shrunk the protocol share
  has grown, so measure again. EL0 entry/return is P6.

- **Time breakdown of one syscall (2026-09-27, HVF, `syscall_cost`, 236 ns):** EL0 entry (Support)
  12 ns, return (Support, via the event loop) 34 ns, user (`svc`/`eret` including the hardware switch) 32 ns,
  Linux body (CPS) about 158 ns (67%). native is 64 ns in total.
- **Limit assessment:** even if all per-call protocol were removed, from one syscall (about 15 CPS calls)
  about 32 ns of alloc/free and about 30 ns of trampoline would go away, leaving about 175 ns (2.7x native). The rest
  is header/argument saves at the call site and loads via the frame, i.e. the cost of the CPS model itself. Therefore
  **exceeding native in per-call throughput is not possible in this model.** Where the event loop
  can win is waits and switches, not calls. Wakeup to an idle core is already 2.5x faster
  (ring). Memory per blocked task (P2) and switch cost (P1) are the targets.

### P5. Judgment criteria: concurrency workloads, 2026-09-27

The measurements so far were low-concurrency cases. The workloads the event loop must win are taken
as the criteria.

| benchmark | metric | pass criterion |
|---|---|---|
| sleepers N (1k, 10k) | memory per blocked task | smaller than native (after P2) |
| wake chain of N tasks waking each other | wakeups/s, wakeup latency | at least native |
| N connections over epoll (loopback) | requests/s, p99 latency | at least native |
| existing: syscall, fork, ping-pong | throughput | no regression |

**Baseline (2026-09-27, HVF, 4 cores, best of 3, `tools/bench/programs/event_loop_concurrency.c`):**

| workload | nemoOS | native | comparison |
|---|---|---|---|
| ring 100 tasks, 1 token (per hop) | 2.35 µs | 5.15 µs | nemoOS 2.2x |
| ring 1000 tasks, 1 token | 2.50 µs | 5.28 µs | nemoOS 2.1x |
| ring 1000 tasks, 4 tokens | 0.70 µs | 1.47 µs | nemoOS 2.1x |
| ring 1000 tasks, 64 tokens (cores saturated) | 0.32 µs | 0.10 µs | native 3.2x |
| epoll 100 connections, 4 clients | 458k req/s | 1,708k req/s | native 3.7x |
| epoll 1000 connections, 4 clients | 468k req/s | 2,191k req/s | native 4.7x |
| epoll 1000 connections, 16 clients | 423k req/s | 1,788k req/s | native 4.2x |

**After `8367461` + `5338e3c` (2026-09-27, same conditions):**

| workload | nemoOS | native | comparison |
|---|---|---|---|
| ring 100 tasks, 1 token (per hop) | 1.99 µs | 5.15 µs | nemoOS 2.6x |
| ring 1000 tasks, 1 token | 2.13 µs | 5.28 µs | nemoOS 2.5x |
| ring 1000 tasks, 4 tokens | 0.68 µs | 1.47 µs | nemoOS 2.2x |
| ring 1000 tasks, 64 tokens (cores saturated) | 0.27 µs | 0.10 µs | native 2.7x |
| epoll 100 connections, 4 clients | 525k req/s | 1,708k req/s | native 3.3x |
| epoll 1000 connections, 4 clients | 561k req/s | 2,191k req/s | native 3.9x |
| epoll 1000 connections, 16 clients | 504k req/s | 1,788k req/s | native 3.5x |
| pipe ping-pong 1 core (round trip) | 3.71 µs | 0.8 µs | native 4.6x (previously 5.0x) |

Where nemoOS wins is when a wakeup crosses to an idle core. native must send an IPI and wake
from WFI, and on HVF this cost is large. On real hardware the difference will shrink. Where it
loses is when cores are saturated and the per-call cost is the throughput. An epoll server has far
more syscalls than wakeups, so the per-call cost shows up directly.

All are kept in `tools/bench/`, loaded via `INITRAMFS_EXTRA`, and measured on HVF the same way
as native. The final judgment is made on real hardware.

### P6. FP/SIMD copy on EL0 entry/return (newly found), 2026-09-27

- **Problem:** on every trap, the FP/SIMD registers (512 B) are copied to the task and `TIF_FOREIGN_FPSTATE`
  is set. On every return they are copied back into the registers (`src/Support/el0.c`, `nemo_el0_trap`
  `nemo_el0_return`). native does not touch the FP state on syscalls. Linux's lazy FP
  mechanism (`fpsimd_last_state`, `fpsimd_bind_task_to_cpu`, `TIF_FOREIGN_FPSTATE`) does nothing
  when returning to the same task on the same core.
- **Plan:** nemoOS also uses Linux's mechanism as is. The state becomes foreign only when the
  chain moves to another core or another task entered EL0 in between. The premise that Support
  and CPS Linux do not use FP registers (`-mgeneral-regs-only`) must be verified.
- **Magnitude:** per round trip, `__pi_memcpy_generic` 1,166 instructions and `fpsimd_restore_current_state` 335
  instructions. In time this is within the 12 ns entry and 34 ns return per syscall.
  The return via the event loop is necessary. If a syscall finished inside the trap entered EL0
  on the spot, exceptions would nest on every syscall (`src/Support/el0.c`, `nemo_el0_resume`
  comment). What can be reduced is the queue detour and the FP copy, together about 8% of a syscall.
- **Note (things that had no effect):** trampoline instruction count reduction (2%), direct branch at call sites (2–4%,
  image +30%, so reverted), header zero-fill inline (no measured effect). Return
  branch prediction was not the cause (`ret` and `br` measured the same on the host).

### P7. Judgment: wait/switch-heavy workloads and blocking, 2026-09-27

Added futex ping-pong, fan-out, and sleep to `tools/bench/programs/event_loop_concurrency.c` and measured on HVF, best of 3.

**4 cores:**

| workload | nemoOS | native | comparison |
|---|---|---|---|
| futex ping-pong 1 pair (round trip) | 1.25 µs | 10.18 µs | **nemoOS 8.1x** |
| futex ping-pong 4 pairs | 4.37 µs | 0.74 µs | native 5.9x |
| futex ping-pong 16 pairs | 17.9 µs | 5.7 µs | native 3.1x |
| futex ping-pong 64 pairs | 72.9 µs | 24.7 µs | native 2.9x |
| fan-out 16 waiters (per round) | 14.9 µs | 28.3 µs | **nemoOS 1.9x** |
| fan-out 128 waiters | 102 µs | 79 µs | native 1.3x |
| fan-out 1000 waiters | 797 µs | 457 µs | native 1.7x |
| ring 1000 tasks, 1 token (hop) | 2.12 µs | 6.61 µs | **nemoOS 3.1x** |
| ring 4 tokens | 0.61 µs | 1.47 µs | **nemoOS 2.4x** |
| ring 16 tokens | 0.34 µs | 0.36 µs | nemoOS 1.08x |
| ring 64 tokens | 0.28 µs | 0.12 µs | native 2.3x |
| epoll 1000 connections, 4 clients | 527k req/s | 1,927k req/s | native 3.7x |
| sleep (nanosleep 50 µs–1 ms) | tick granularity | tick granularity | same (neither has high-res timers, oversleep 3–4 ms) |

**1 core (no cross-core wakeup, the cost of block/wakeup/switch itself):**

| workload | nemoOS | native | comparison |
|---|---|---|---|
| futex ping-pong 1 pair | 3.64 µs | 0.70 µs | native 5.2x |
| futex ping-pong 4 pairs | 14.9 µs | 3.5 µs | native 4.2x |
| fan-out 16 waiters | 25.3 µs | 7.3 µs | native 3.5x |
| ring 100 tasks, 1 token | 1.89 µs | 0.60 µs | native 3.2x |

**native `idle=poll` control:** futex 1 pair stays at 10.2 µs. arm64 Linux does not skip the IPI
even when the idle core is polling (no `TIF_POLLING_NRFLAG`). On HVF the IPI (GIC SGI write)
traps all the way into QEMU, so native's cross-core wakeup is heavily inflated.

**Conclusion:**
1. **Concurrency workloads heavy on waits/switches:** when the number of runnable tasks is below the core count, wakeup
   going to an idle core is where nemoOS wins (1.1–8x). When cores are saturated, native wins (2–6x).
   The crossover is about 4 tokens per core on the ring.
2. **Blocking itself:** nemoOS is at a disadvantage. One block/wakeup/switch costs 3–5x native.
   All of the gain on 4 cores comes from cross-core wakeups without an IPI (the core's inbox and WFE).
3. **Caution:** the size of that gain is largely because HVF makes IPIs expensive. On real hardware, native's
   cross-core wakeup is expected to drop from several µs to the 1–2 µs range, and then the gain will
   shrink or flip. Real-hardware measurement is a condition of the judgment.
4. **To gain on blocking:** the cost of the switch path (P1, ADR 013) must be reduced. Of the ping-pong time,
   40% is that path's CFS work.

### P8. Application-level judgment: wait-heavy multithreaded workloads, 2026-09-28

Judgment is based on the throughput and latency of the whole workload, not the speed of individual operations. HVF, 4 cores,
ADR 013 step 2 (`0da273b`) image, best of 3. `tools/bench/guest/hackbench_tpool.sh`.

**hackbench** (the standard scheduler benchmark included in LTP, groups of 20 senders + 20 receivers, 2000 loops,
run time):

| mode | group 1 (40 tasks) | group 4 (160) | group 10 (400) |
|---|---|---|---|
| socket, threads | 0.320 vs 0.140 s (native 2.3x faster) | 1.221 vs 0.303 s (4.0x) | 3.044 vs 0.772 s (3.9x) |
| socket, processes | 0.308 vs 0.127 s (2.4x) | 1.168 vs 0.298 s (3.9x) | 2.925 vs 0.785 s (3.7x) |
| pipe, threads | 0.197 vs 0.155 s (1.3x) | 0.756 vs 0.265 s (2.9x) | 1.902 vs 0.519 s (3.7x) |
| pipe, processes | 0.188 vs 0.151 s (1.3x) | 0.713 vs 0.246 s (2.9x) | 1.799 vs 0.532 s (3.4x) |

**Thread pool** (`tools/bench/programs/tpool.c`: the threads of one process, one work queue protected by a futex mutex,
workers wait on a condvar; jobs per second):

| workers / producers / job time | nemoOS | native | comparison |
|---|---|---|---|
| 4 / 1 / 0 µs | 802,688 | 1,077,580 | native 1.34x |
| 4 / 4 / 0 µs | 1,134,870 | 2,863,816 | native 2.52x |
| 16 / 4 / 0 µs | 944,611 | 1,373,688 | native 1.45x |
| 4 / 4 / 20 µs | 174,563 | 181,852 | native 1.04x |
| 16 / 4 / 20 µs | 177,789 | 189,890 | native 1.07x |
| 64 / 8 / 5 µs | 519,175 | 687,842 | native 1.32x |

Latency (from submit to job start, upper bound of the log2 buckets): at 16 / 4 / 0 µs, p99 is nemoOS 16 µs, native 262 µs.
At 4 / 1 / 0 µs, nemoOS 4.2 ms, native 8 µs. In configurations with job time the producer never rests, so the queue
fills and latency becomes queue wait time, which is not comparable.

**Judgment:** on HVF, the throughput of wait-heavy multithreaded workloads is higher on native in every configuration
(hackbench 1.3–4.0x, thread pool 1.04–2.5x). The more compute-bound the job, the smaller the difference (at 20 µs jobs
4–7%); the larger the kernel-path (syscall, block, switch) share, the larger it gets. This difference comes from the per-call
CPS cost and the switch cost broken down in the earlier sections. The final judgment is made on real hardware with the same benchmarks.

### P9. CPS calling convention v3 (ADR 015) measurement, 2026-09-28

With the same method (HVF, 4 cores, best of 3, tools/bench/guest/hackbench_tpool.sh), on the same Support, only the pass
mode was changed and measured.

| configuration | hackbench thread g=10 | process g=10 | pipe thread g=10 | tpool 4/4/0 µs | tpool 16/4/0 µs |
|---|---|---|---|---|---|
| existing convention | 3.07 s | 2.99 s | 1.93 s | 1,124,697 | 931,897 |
| step A: registers, direct return | 2.63 | 2.57 | 1.65 | 1,202,758 | 989,543 |
| step B: task stack frames | 2.11 | 2.09 | 1.47 | 1,349,944 | 1,108,054 |
| native | 0.77 | 0.79 | 0.52 | 2,863,816 | 1,373,688 |

* Most of step B's gain came from putting the frames of indirect calls on the stack. When only direct calls were put on the stack,
  socket hackbench was 2.51 s (everything under indirect calls like `sock->ops->sendmsg` was on the heap).
* The variant that replaced the heap path with a tail call to Support, removing the native prologue, was
  slower instead (2.82 s), because every call under an indirect call took that path.
* The variant that also put the frames of Support functions called by name (uaccess adapters, etc.) on the stack made
  no difference (2.12 s).
* Full LTP: step A and step B both match the baseline (ADR 013 step 2) test by test (1231 pass,
  17 fail, 9 broken, 269 conf). FATAL, Oops, ANOM are 0.

**Judgment:** for wait-heavy workloads the gap to native narrowed (hackbench 3.4–4.0x → 2.7–2.8x,
thread pool 2.55x → 2.12x) but still does not reach native.

### P10. Call path and the EL0 boundary, per-core cache lines, 2026-09-28

One-core pipe ping-pong, TCG icount, instructions per round trip (native 6,930):

| Step | Instructions | Notes |
|---|---|---|
| P9 baseline | 29,190 | |
| Support calls and Support function frames on the stack too | 26,400 | |
| All calls entered directly | 25,480 | |
| switch-in op onto the idle stack | 23,650 | |
| heap-path tail calls, return-task comparison removed | 21,490 | |
| EL0 return copy removed | 20,820 | commit d483a58 |
| EL0 entry copy removed | 20,180 | |
| Smaller header store, stack flag, entry check | 18,820 | |

HVF, 4 cores, best of 3 runs:

| Image | hackbench thread g=10 | pipe thread g=10 | tpool 4/4/0 | tpool 16/4/0 |
|---|---|---|---|---|
| d483a58 | 1.84 s | 1.34 s | 1,421,286 | 1,203,453 |
| All instruction-count changes | 2.14 | 1.53 | 1,294,579 | 1,114,275 |
| + EL0 state moved to per-core lines | 1.68 | 1.10 | 1,686,239 | 1,345,572 |
| + remaining per-core data and counters too | **1.63** | **1.03** | **1,804,661** | **1,467,250** |
| native | 0.77 | 0.52 | 2,863,816 | 1,373,688 |

* The instruction-count reductions had almost no effect on HVF time. The gain came from moving what several cores wrote onto one cache line
  the per-core arrays (`kernel_sp_backup`, `nemo_cps_bridge_sp`, `nemo_el0_task`, the event queue, both ends of the inbox,
  uaccess state, run-queue op flags, address-space state, global counters) to one 128 B line per core.
  M-series cache lines are 128 B, so 64 B alignment was not enough.
* The path returning straight from the trap to EL0 (when the event loop has nothing to do) only paid off after the false sharing was removed
  (tpool 4/1/0: 1,080,000 → 1,190,000).
* lazy FP (applying Linux's `TIF_FOREIGN_FPSTATE` rule at the boundary) saved and restored the same number of times in the ping-pong,
  so there was no gain and it was reverted.
* Configurations faster than native: hackbench pipe g=1 (1.36x), tpool 16/4/0 (1.07x), 4/1/0 (1.10x),
  4/4/20 (1.02x). Slower configurations: hackbench g=4·10 (1.5–2.2x), tpool 4/4/0 (1.6x).
* The full LTP run matches the baseline.

### P11. Switch coalescing, EL0 return, lazy FP, 2026-09-29

HVF, 4 cores, best of 3 runs, vs native:

| Configuration | P10 end (vH) | a11e119 | native | Comparison |
|---|---|---|---|---|
| hackbench pipe g=1 | 0.111 s | 0.086 s | 0.151 s | 1.76x faster |
| hackbench pipe thread g=10 | 1.03 s | 0.77 s | 0.52 s | 1.48x slower |
| hackbench thread g=10 | 1.63 s | 1.37 s | 0.77 s | 1.78x slower |
| tpool 16/4/0 µs | 1,467,250 | 1,746,618 | 1,373,688 | 1.27x faster |
| tpool 4/1/0 µs | 1,189,142 | 1,424,264 | 1,077,580 | 1.32x faster |
| tpool 4/4/0 µs | 1,804,661 | 2,286,089 | 2,863,816 | 1.25x slower |

One-core ping-pong round trip (TCG): 18,500 → 14,980 instructions (native 6,930).

* The biggest share was keeping the EL0 return out of the event loop (a syscall that ends inside the trap is independent of the run
  queue, and a chain resumed after a block is independent in that dispatch), and keeping the FP state in registers per Linux's
  `TIF_FOREIGN_FPSTATE` rule (ADR 016).
* Kernel instructions in the hackbench section (TCG, pipe g=1): 214M → 167M, native 65M. About 60% of the remaining excess is
  the CPS-convention cost inside transformed Linux functions (one `el0_svc` accounts for 14.8M of the excess, of which about 26% is the state branch at resume,
  about 40% at call sites).
* Two attempts to cut the resume branch were reverted for lack of gain: a jump table (slightly more instructions), a continuation function per short state
  (same instruction count, image +20%).
* Single-core hackbench is 1.8–2.5x native; with few tasks on 4 cores nemoOS is faster (cross-core
  scaling is better than native's). When all cores are busy, the difference is the per-core CPU cost.

### P12. Inlining small functions, 2026-09-29

Calls to functions whose body is 12 IR instructions or fewer were inlined into the caller before the transform (ADR 003 §5). The original
functions remain, transformed. 2,171 functions, 12,565 sites.

| HVF 4 cores, best of 3 runs | before inlining (7ab8de6) | inlined | native | vs native |
|---|---|---|---|---|
| hackbench pipe g=1 (process) | 0.082 s | 0.083 s | 0.151 s | 1.82x faster |
| hackbench thread g=10 | 1.27 s | 1.23 s | 0.77 s | 1.59x slower |
| hackbench pipe thread g=10 | 0.72 s | 0.72 s | 0.52 s | 1.39x slower |
| tpool 16/4/0 µs | 1,841,227 | 1,954,874 | 1,373,688 | 1.42x faster |
| tpool 4/1/0 µs | 1,502,239 | 1,587,672 | 1,077,580 | 1.47x faster |
| tpool 4/4/0 µs | 2,420,036 | 2,600,602 | 2,863,816 | 1.10x slower |

One-core ping-pong round trip (TCG): 14,520 → 13,560 instructions (native 6,930). LTP 1231 pass, same as before inlining,
fpsimd_state_check 0.

* The first build produced an `elf_core_dump` Oops in abort01 (core dump). The cause was not the inlining but the pass's
  constant-expression cloning (`cloneConstantExprUses`): all uses within one function shared a single clone, and
  the clone was placed ahead of the first use and did not dominate the uses in other blocks. Once demoted to a value crossing states,
  it was read before it was stored. When `task_user_regset_view` was inlined, the GEP of `&user_aarch64_view` being used in several
  blocks exposed it. Fixed by creating the clone per use (per incoming block for PHIs).

### P13. Call-cost breakdown and a header-shrinking plan, 2026-09-29

The 13,528 kernel instructions of one ping-pong round trip were classified per instruction (TCG exec log, difference between the 100th and 600th
runs / 500).

| Category | Instructions/round trip |
|---|---|
| Body of the transformed Linux code | 6,620 |
| Support and native code | 5,318 |
| Native stack frames inside transformed functions (callee-saved register save/restore) | 856 |
| Call/return branches | 260 |
| `on_stack` loads (about 80 at calls, about 134 at returns) | 214 |
| Child-frame alignment `and` | 102 |
| Stack-space check `and` | 80 |
| Header constants (state −1 and `on_stack` 1) | 80 |

Transformed-function entries: 214 per round trip; stack pushes: about 80.

The 856 native frames come from the rare heap paths. Indirect calls, calls that name a Support function,
and memory-entry calls' heap paths call `slab_alloc_frame` and `enqueue_task_here` natively, so
the callee-saved registers are saved at every state entry of that function and restored on every exit
(`anon_pipe_read` 206, `anon_pipe_write` 108, `invoke_syscall` 88). Register-direct calls are
already tail calls into Support (`nemo_cps_heap_call`), so they do not have this cost.

Order (largest gain and smallest change surface first):

1. **All heap paths become tail calls.** The call site tail-calls Support with the arguments left in registers, and Support
   allocates a frame and re-enters the caller in its new state (call after allocation). The child
   frame goes in the caller's `yield_val`. Only calls whose arguments do not fit in 7 registers stay as they
   are now. Expected: about 700 instructions per round trip (5%).
2. **Cleanup in the pass.** Announce 16-byte alignment for the frame arguments to remove the `and`, and keep the register-entry
   check out of the state branch's binary search as a sign-bit test. Expected: 1–3 instructions per call.
3. **Task field in the header.** Read `current` from `sp_el0` exactly as Linux does (the dispatch already
   installs it), and do not copy the task at every call. Where Support reads the frame's task is where the
   frame leaves transformed code (parking, enqueue); there it is filled with the core's current task.
   First confirm in a verification build that the two values are always equal. Expected: 1–2 instructions per call.
4. **`on_stack` in the header.** Per the original design of ADR 015 §2.3, placing every chain on a `THREAD_SIZE`-aligned
   segment lets the space check alone decide the push, and freeing a heap (segment) frame is taken over by a
   bridge frame placed in the parent slot of the segment's first frame, so the return check disappears. Expected:
   2 instructions each at call and return. The biggest job: changing all of Support's frame-creation paths.

Result (1 and 2 and variadic calls included; HVF 4 cores, best of 3 runs, range of two measured values):

| Configuration | after inlining (13f197c) | this time | native | vs native |
|---|---|---|---|---|
| hackbench pipe process g=1 | 0.083 s | 0.078 s | 0.151 s | 1.94x faster |
| hackbench thread g=10 | 1.23 s | 1.145–1.165 s | 0.772 s | 1.48–1.51x slower |
| hackbench pipe thread g=10 | 0.72 s | 0.650–0.653 s | 0.519 s | 1.25x slower |
| tpool 16/4/0 µs | 1,954,874 | 2,136,809–2,241,525 | 1,373,688 | 1.56–1.63x faster |
| tpool 4/1/0 µs | 1,587,672 | 1,670,100–1,677,281 | 1,077,580 | 1.55x faster |
| tpool 4/4/0 µs | 2,600,602 | 2,774,042–2,795,358 | 2,863,816 | 1.02–1.03x slower |

One-core ping-pong round trip (TCG): 13,560 → 12,773 instructions.

* Transformed functions calling native `slab_alloc_frame` dropped from 3,935 to 697. What remains are
  calls whose arguments exceed 6 registers or are not integer/pointer. `invoke_syscall` uses a native stack because of Linux's
  variable-size alloca in `add_random_kstack_offset`.
* A variant forcing the header into two pair stores (128-bit store, opaque child address) cut the round trip
  by 126 instructions, but on HVF tpool 16/4/0 slowed from 2.2M to 1.9M. Do not judge by instruction count
  alone.
* Removing the remaining header fields (task, `on_stack`) — items 3 and 4 — changes Support's frame-lifetime rules (who frees a heap
  frame, where `current` is read), so they wait until the decision is made.

### P14. Composition of the excess over native, and plan, 2026-09-29

The same ping-pong round trip was compared function by function in the two kernels (nemoOS 12,371, native 6,895 instructions/round trip).

| Cause | Excess (instructions/round trip) |
|---|---|
| Support's switch/dispatch/EL0 boundary (nemoOS 4,173, native's entry/switch code about 870) | about +3,300 |
| Call cost of the transformed code (state branch 1,435, call site 1,167, return 197; native call cost estimated 600) | about +2,200 |
| Body (frame-memory access for values passed across calls, etc., estimated) | about +1,300 |
| CFS selection that nemoOS does not perform (`pick_next_entity` etc.) | about −1,300 |

* Switch operation: per block, `nemo_rqop` calls 6 Linux scheduler functions, and `nemo_rqop_step` runs
  14 times per round trip at 81 instructions per entry (native frame about 15, triple `switch` about 28, preparing the next call about 40).
* Resume branches: `anon_pipe_read` 246, `anon_pipe_write` 156, `_copy_from_iter` 84 (jump table,
  11–14 instructions per resume), `_copy_to_iter` 56 — 38% of the total 1,435.

Plan (all carried out):

1. **Step functions for the switch operation.** Give each step a function and, before the call, set the operation frame's handler to the next
   step, so the return of the Linux function goes straight into that step. The child frame sits below the operation
   with only an alignment check; transformed functions are entered via registers and the result comes back in x1. Heap paths are
   tail calls into Support. The step functions are gathered in `.text.nemo_rqop` so the trampoline recognizes them by address range.
   Expected: 650–800 instructions per round trip.
2. **Resume-point offset.** When calling, store the offset of the resume block within the function instead of the state number, and entry
   goes straight there via `adr`+`add`+`br` (0 means memory entry, negative means register entry). Expected: about 400 instructions per round trip.
3. **Switch sequence as C that the pass transforms.** Write the switch operation as plain C functions and put them into Linux's LTO module
   (input to cps_lto_ld.sh) so the pass transforms them. The per-call cost becomes the same as calls within Linux.
   A build-structure decision, so record it in an ADR. Keep whichever compares better with the result of 1.

P14 result (2026-09-29, HVF 4 cores, best of 3 runs, range of two measurements):

| Step | Ping-pong round-trip instructions | hackbench thread g=10 | tpool 16/4/0 µs |
|---|---|---|---|
| start (ef5a4c8) | 12,773 | 1.145–1.165 s | 2,140,000–2,240,000 |
| 1. Step-function switch operation (0dda68f) | 12,177 | 1.137–1.139 s | 2,220,000–2,520,000 |
| 2a. Memory entry pre-judged, switch default unreachable | 12,052 | 1.140–1.145 s | 2,110,000–2,160,000 |

* 1: the whole switch operation (steps, child-frame placement, next-task selection) went from about 1,460 instructions per round trip to about
  900 instructions. One step is about 38 instructions including the register-entry call.
* 2a: resume branch 1,435 → 1,156 instructions. Resume of a jump-table function is 11 → 8.5 instructions
  (`anon_pipe_read`). The time difference is within the noise.
* 2b (only jump-table functions branch by resume address): resume 8.5–13 → about 6 instructions, but at the call site
  producing the offset costs 1 more instruction, so on paper about 110 instructions per round trip (0.9%).
* 3 (switch sequence transformed by the pass): the difference remaining after 1 is about 15 instructions per call × 12, and
  calling Support's next-task selection requires splitting the operation in two (2 more boundary calls, about 70 instructions), so the net saving is
  about 100 instructions per round trip (0.8%).
* getrusage04 is inherently flaky in this environment: run 30 times in the same boot and both vA1 and vA2 fail 18–19 times
  (stime jumps by 10 ms at a time).

### P15. Support hot paths and the return path, plan, 2026-09-29

fd56102 baseline ping-pong round trip 12,032 instructions (native 6,895). Support's dispatch about 1,190, EL0 boundary
about 1,070 (native about 590) instructions.

A. Support hot-path cleanup (no design change):
   1. The handler-address check of `nemo_trampoline_direct` (21 times × 9 instructions per round trip) becomes a single range comparison.
   2. `slab_free_frame` (15 times per round trip, 10 of them stack frames with nothing to do): filter out stack frames
      before the call and eliminate the call.
   3. `nemo_dispatch_cps_frame_in_context` (6 times × 57 instructions) and `nemo_el0_trap` (4 times × 77 instructions):
      split the common path into a front part without callee-saved register saves.
   4. `nemo_record_mm_installed`, duplicate checks at the start and end of the switch operation.
   Expected: 500–600 instructions per round trip.
B. Removing the `on_stack` check on the return path (ADR 015 revision): put a bridge record in the parent slot of every heap frame;
   the bridge frees the frame. Return enters the parent's handler directly (5 → 3 instructions).
   The rule that a Support function frees its own frame and resumes the parent becomes "the side that returns through the frame
   frees it". Expected: about 270 instructions per round trip.

P15 result (2026-09-29):

| Step | Ping-pong round-trip instructions |
|---|---|
| start (fd56102) | 12,052 |
| A1 trampoline handler check in one pass, A2 stack-frame free call omitted, A3 EL0 trap entered directly | 11,763 |
| A4 the two frames of the address-space switch on the task stack | 11,495 |
| A5 direct resume of `__schedule`, `try_to_wake_up` | 11,402 |
| B return always to the parent, heap frames freed by the bridge | 11,242 |

HVF 4 cores, alternating with the baseline (fd56102) 3 times each, best of 9 (host background load 6–10):

| Configuration | fd56102 | this time | native |
|---|---|---|---|
| hackbench thread g=10 | 1.181 s | 1.180 s | 0.772 s |
| hackbench pipe thread g=10 | 0.688 s | 0.650 s | 0.519 s |
| tpool 16/4/0 µs | 1,930,633 | 2,158,240 | 1,373,688 |
| tpool 4/1/0 µs | 1,589,600 | 1,708,323 | 1,077,580 |
| tpool 4/4/0 µs | 2,759,640 | 2,796,624 | 2,863,816 |

* A3: every EL0 trap went through the trampoline and `nemo_dispatch_cps_frame_in_context` (the trap entry
  clears `installed`). The trapping task's address space and TLS are already this core's, so only `sp_el0` is
  installed before entering directly.
* One defect that appeared when A4 was added was caught in B's verification: the record frame's header was written before its lower
  slot was fixed (`nemo_call_frame_below` reads the lower frame's task). While the stack's previous value
  was the same task it stayed hidden; fixed by swapping the order.
* During this verification, for an hour and a half another workload ran on the host (`prometheus-probe`, 8 of them at 100% CPU each),
  so the HVF times from that window were discarded (the same image took 2.65 s instead of 1.14 s). The TCG instruction count is unaffected.
* LTP: 1230 pass (only the flaky getrusage04 differs), FATAL·Oops 0.

### P16. Plan, 2026-09-30

9dee6a6 baseline ping-pong round-trip kernel instructions 10,735 (transformed Linux 7,683: body 5,140, resume branch 1,163, call
site 1,162, return 219; Support about 3,770).

1. Inlining scope: functions with only a few call sites (the syscall entry chain `el0t_64_sync_handler` →
   `el0_svc` → `do_el0_svc` → `invoke_syscall`) and hot calls in the execution profile.
2. Turn off `CONFIG_RANDOMIZE_KSTACK_OFFSET` (build config): the variable-size alloca in `add_random_kstack_offset`
   gives `invoke_syscall` a native frame. In nemoOS that alloca moves the event loop's native stack, not the task stack,
   so the feature has no effect (the default is off too: `_DEFAULT`
   unset).
3. Support: `nemo_call_frame_below`'s stack check via `on_stack` and alignment, `__schedule`,
   `nemo_el0_trap`, the uaccess adapters, `nemo_record_mm_installed`, `nemo_rqop_start`.
4. Jump-table functions resume by address (P14's 2b).
5. Research: a calling convention that keeps values passed across calls in registers instead of frame memory.

P16 result (2026-09-30):

| Step | Ping-pong round-trip instructions | Image |
|---|---|---|
| start (9dee6a6) | 11,242 | 20.5 MB |
| 2 `RANDOMIZE_KSTACK_OFFSET` off, 3a Support's stack check via `on_stack` and alignment, small-function inlining redone | 11,054 | 20.5 MB |
| 1 inline also functions with a single caller (≤150 IR instructions) | 10,756 | 22.9 MB |
| 5 spill stores moved ahead of calls that overflow the registers | 10,668 | 22.8 MB |

HVF 4 cores, alternating with the baseline 3 times each, best of 9:

| Configuration | 9dee6a6 | this time | native | vs native |
|---|---|---|---|---|
| hackbench pipe process g=10 | 0.627 s | 0.575 s | 0.532 s | 1.08x slower |
| hackbench pipe thread g=10 | 0.641 s | 0.581 s | 0.519 s | 1.12x slower |
| hackbench process g=10 | 1.114 s | 1.057 s | 0.785 s | 1.35x slower |
| hackbench thread g=10 | 1.134 s | 1.066 s | 0.772 s | 1.38x slower |
| hackbench thread g=4 | 0.454 s | 0.429 s | 0.303 s | 1.42x slower |
| tpool 16/4/0 µs | 2,218,425 | 2,211,520 | 1,373,688 | 1.61x faster |
| tpool 4/1/0 µs | 1,724,944 | 1,720,650 | 1,077,580 | 1.60x faster |
| tpool 4/4/0 µs | 2,851,367 | 2,788,141 | 2,863,816 | 1.03x slower |

* 2: this option can only be turned off under `CONFIG_EXPERT`, and EXPERT enables `DEBUG_KERNEL`. Because of that,
  the default-on `DEBUG_MISC` and `RCU_TRACE` are turned off. The only remaining real difference is that `BPF_WARN_ONCE` becomes an actual
  warning (`scripts/kernel/build_cps_kernel_clean.sh`).
* 1: the limit of inlining even with many callers (3·150 instructions) had the fewest instructions (10,667), but the image
  grew 49% and tpool 16/4/0 on HVF got 19% slower. Since tpool was also 10% better in TCG instruction count, this is
  read as an instruction-cache effect. Chose 1·150 instructions (tpool 16/4/0 −5%, median of 12 runs).
* 4 (jump-table functions resume by address): after 2a resume is 8.5 instructions, address branching 6, but per call
  building the resume-block address costs 1 more instruction, so across the 44 call·resume pairs of these functions the net saving is about
  66 instructions per round trip (0.6%). To put an address in the state field (32 bits), the header layout would have to change or the block
  address difference would have to be produced with inline asm, so it was not done.
* The first version of 5 had a defect. Ahead of calls reachable within the same state but not dominated (calls inside a loop also entered
  from a later state), the store was missing. `vsnprintf` read a NULL after `format_decode`.
  In the second version, storing the SSA value ahead of those calls made the verifier reject 20 functions.
  In the current rule, when such a call exists the value is stored right after its definition.

**Research: a calling convention that keeps values passed across calls in registers.** In 9dee6a6's ping-pong round trip, the CPS call structure's
cost is resume branch 1,163, call site 1,162, return 219, frame-slot access 645 (loads 284, stores 361;
a lower bound counted by following the frame pointer through register copies) — about 3,190 instructions. The same number of calls (95)
costs about 570 instructions natively, so the cap that could be eliminated by changing the convention is about 2,600 instructions per round trip (24%).

To keep values in callee-saved registers, the parent's registers must be intact when the child returns. In CPS
calls, if the child blocks, the parent resumes later on another core after other chains have run, so
the registers are not preserved. There are only two ways.
- Calls that do not block use native `bl`/`ret`; only when blocking are the registers and SP saved to the task to
  cross cores. Since the frame is already on the task stack, this is the thread model with a stack per task,
  namely Linux's model. This is the decision to revert ADR 001–003 (the stackless event loop, the transformation of every
  function).
- The other way, transforming only functions that can block and leaving the rest native, is the leaf distinction ADR 003 forbids.

What remains within CPS is reducing the number of calls themselves (inlining) and the spill placement (5). This round was
those two, together taking the round trip from 11,242 → 10,668 instructions.

### P17. Plan, 2026-09-30

P16's "unless the calling convention changes, hackbench g=10 is 1.1–1.4x native" came from the breakdown of a single pipe path and is
retracted.

1. **The socket path.** hackbench configurations without `-pipe` use UNIX sockets and come out at 1.35–1.38x native,
   much worse than the structurally identical pipe (1.08–1.12x). Adding a socket mode to the ping-pong and comparing function by function
   with native, the way the pipe was compared, tells whether the per-call cost is the same as the pipe's (call-count difference) or different (path
   cost). If it is path cost, apply the verified remedy.
2. **Tail latency.** tpool p99 is 16x better than native at 16/4/0 and 32x at 4/4/0, but at 4/1/0 it is
   128x worse (≤1.05 ms vs ≤8 µs). Using the tool that measures the wake-up latency distribution per load (`tools/bench/programs/wakelat.c`),
   compare with native and find the cause of 4/1/0's reversal.

### P17. Result (1) the socket path, 2026-09-30

Conclusion: the socket gap is the model tax itself, and the pipe gap is small because a scheduling advantage masks the tax.

* **Path cost is the same.** One ping-pong pair was split function by function under TCG icount (vG13, instructions per round trip).

  | | pipe | socket | socket − pipe |
  |---|---|---|---|
  | nemoOS | 11,276 | 15,371 | +4,095 |
  | native | 6,914 | 10,792 | +3,878 |
  | Ratio | 1.63 | 1.42 | 1.06 |

  The extra work a socket adds is 1.06x native's. The ratio of a large state machine is the same too. `unix_stream_read_generic` 1,720 vs 721,
  `unix_stream_sendmsg` 962 vs 354, 2.4–2.7x, and the pipe's `anon_pipe_read` 966 vs 367 (2.6x) is the same. Even in HVF single-core steady state,
  pipe 1.059 vs 0.762 µs (1.39x), socket 1.391 vs 1.037 µs (1.34x), so
  the socket is not worse.
* **The hackbench socket gap exists even on 1 HVF core** (at g=1/4/10: 1.58/1.66/1.51x; pipe 1.18/1.24/1.28x).
  So multi-core contention is not the cause.
* **The switch count is what separates them** (HVF 4-core hackbench thread, `/proc/stat ctxt`).

  | | nemoOS | native |
  |---|---|---|
  | pipe g=1 / g=4 | 73–93k / 116–134k | 280k / 582k |
  | socket g=1 / g=4 | 85k / 62k | 87k / 197k |

  With pipes, native wakes and switches on every write. nemoOS switches 3–4x less, masking the 1.6x-per-instruction tax.
  With sockets, native also batches writes into the buffer, so switches are few. The advantage therefore disappears and the path ratio (1.34–1.42)
  becomes the hackbench ratio (1.35–1.38) unchanged.
* The way to close the socket gap is therefore the ratio of the CPS functions themselves (large state machines 2.4–2.7x). There is no socket-specific remedy.
* Side finding: nemoOS's switches did not increment `rq->nr_switches`, so `/proc/stat`'s `ctxt` was 0.
  Like `nr_running` (D5), increment it in the switch step when curr changes, as `__schedule` does.

### P17. Results (2): tail latency, 2026-09-30

`wakelat` (futex wake-up → the woken thread running, HVF 4 cores) showed a single cause. **Wake-ups do
not preempt.** Linux's `check_preempt_wakeup_fair` is called only in `wakeup_preempt` after enqueue,
In ADR 013 D0 the task is not enqueued. So a task placed behind the running task, regardless of
load, waited for the next tick (4 ms) (p50 3.2–6.4 ms, native 1–3 µs). tpool 4/1/0's p99 ≤1.05 ms had the same
cause.

The remedy is ADR 013 §7. The trial and error is recorded alongside.

* Protecting the slice by time alone either protects nothing (it restarts at every pick) or does not engage at all (no protection:
  latency is at native level but hackbench is 4–6x native). EEVDF's judgment is **eligibility**, not time.
  `pick_eevdf` applies protection only when curr is eligible (key ≤ weighted average). So Linux's
  `sum_w_vruntime`/`sum_weight` were put on the run queue.
* Still, half of tpool was no-work. The cause was that 82% of woken tasks preempted. Measurement showed the woken
  key was almost always floor − slice (the clamp lower bound) and `se.vlag` was 0. D2's original placement rule counted sleep time
  as lag, a CFS-style sleeper credit. Preserving the lag at block time (relative to floor), as EEVDF does,
  and tying both to one slice, tpool 4/4/0 went 1.29 M → 2.50 M and 16/4/0 1.00 M → 1.64 M.
* Fixed a bug where the preemption decision at the placement stage computed the woken task's key at the scale of the core before the move
  (`nemo_placed_key`).
* Searching all cores for a preemption target makes even one pair between spinners (1 pair + 4 spinners) p50 3 µs. But
  the migration cost made hackbench `-pipe` g=4 10% and tpool 4/4/0 11% worse, so it was not adopted.
  Like `select_task_rq_fair`, only prev and this CPU are considered.

| | before (vE3) | after (vG13) | native |
|---|---|---|---|
| wakelat 4 pairs p50 / p99 | 6.4 ms / 6.4 ms | 1 µs / 2 µs | 3 µs / 6–9 µs |
| wakelat 8 pairs p50 / p99 | 6.4 ms / 6.4 ms | 1 µs / 2 µs | 1–3 µs / 10–11 µs |
| tpool 4/1/0 jobs/s, p99 | 1.70 M, ≤1.05 ms | 1.25 M, ≤2 µs | 1.08 M, ≤8 µs |
| tpool 4/4/0 jobs/s | 2.88 M | 2.52 M | 2.86 M |
| tpool 16/4/0 jobs/s | 2.17 M | 1.66 M | 1.37 M |
| hackbench thread g=1/4/10 | 0.131/0.427/1.068 | 0.143/0.429/1.086 | 0.140/0.303/0.772 |
| hackbench -pipe thread g=1/4/10 | 0.075/0.227/0.580 | 0.085/0.228/0.593 | 0.155/0.265/0.519 |

The lost throughput was paid for with waiting. A producer that is not preempted batches the wake-ups and handles them at once (4/1/0 1.70 M vs
native 1.08 M). The remaining tick wait is a single case: when runnable tasks outnumber cores and both candidate cores of the woken task
are inside the protection window (4 pairs+4 spinners, 2 pairs+6 spinners). In this case native is mostly µs. The waker is often ahead of the average and
ineligible, but this was not confirmed. The full LTP is the same as before per test
(1,526, pass 1,231). There are no FATALs, oopses, or stalls.

### P18. Remeasurement of wait/resume-heavy workloads and the remaining cost, 2026-10-17 (cps-abi-v4)

Conditions: HVF 4 cores, `tools/bench/guest/latbench.sh`. There are three kernels.

* native-LTO
* vFIX: ADR 020–023
* vS1f: current default, ADR 024 stage 1 1a

The numbers are medians from 4 boots each, alternating the three kernels; the wakelat quantiles are bucket caps.

**1. A switch on the same core is not cheaper.** pingpong 1 pair was pinned to CPU 0 (`taskset 1`). Each round trip has block 2,
wake-up 2, switch 2, and no idle exit or IPI.

| round trip | native | nemoOS | ratio |
|---|---|---|---|
| pipe | 0.85 µs | 1.38 µs | 1.63 |
| socket | 1.10 µs | 1.94 µs | 1.76 |

It matches the TCG instruction-count ratio (ktrace pipe round trip 1.72x). The execution model itself does not make block·wake-up·switch cheaper than
native.

**2. The gain comes from placement and preemption (ADR 013).**

| | native | vS1f |
|---|---|---|
| pingpong 1 pair, unpinned | 10.56 µs | 3.14 µs (0.30x) |
| sockpong 1 pair | 11.25 µs | 4.83 µs (0.43x) |
| hackbench `-pipe` process g=1 | 0.085 s | 0.050 s (0.59x) |
| tpool 4/4/0 p50 / p99 | 295 µs / 2.1 ms | 8 µs / 131 µs |
| tpool 16/4/0 p99 | 393 µs | 16 µs |
| wakelat 4 pairs p99 / p99.9 | 8 / 28 µs | 5 / 18 µs |

* **The 1-pair pingpong is a placement difference.**
  * native's unpinned round trip (10.56 µs) is 12x the pinned round trip (0.85 µs). The two processes are on different cores and
    pay an idle (WFI) exit at every wake-up.
  * The cost of waking an idle core is the same in both kernels (wakelat 1 pair, no spinner, p50 8–9 µs).
  * nemoOS's unpinned round trip is 2.3x the pinned one. Most round trips are handled without an idle exit.
  * In this case the gain comes from placement, not the execution model. HVF's expensive WFI exit inflates its size, so on real hardware it
    would be smaller (not measured).
  * Which mechanism changes the placement (steal from idle cores, ADR 013 D4) was not counted separately.
* **tpool's tail.** native's p99 ≤2.1 ms looks like waiting for the running task's slice (default 0.75 ms,
  2.25 ms across 4 CPUs; not confirmed). nemoOS stays at µs thanks to wake-up preemption (D8) and idle-core-first placement (D4).

**3. When all cores are busy, 1.'s ratio remains as is.**

| | native | vS1f | ratio |
|---|---|---|---|
| pingpong 4 pairs / 16 pairs (round trip) | 1.00 / 4.46 µs | 1.71 / 6.78 µs | 1.70 / 1.52 |
| sockpong 4 pairs | 1.30 µs | 2.47 µs | 1.91 |
| hackbench process g=4 / g=10 | 0.179 / 0.467 s | 0.250 / 0.682 s | 1.40 / 1.46 |
| hackbench `-pipe` process g=10 | 0.316 s | 0.408 s | 1.29 |
| tpool 4/4/0, 4/1/0, 16/4/0 jobs/s | 2.73, 1.09, 1.27 M | 2.42, 0.98, 1.38 M | 0.89, 0.90, 1.08 |

**4. Defect: starvation under overload.** The result when runnable tasks outnumber cores and spinners are spinning (wakelat 2 pairs+6 spinners,
4 pairs+4 spinners).

* In the measurements above (two configurations × 7 runs: 3 in one boot and 4 across alternating boots, 14 per kernel):
  * vS1f: 4 runs had max 102–410 ms, 2 runs had p50 ≥3.2 ms.
  * vFIX: max ≤51 ms.
  * native: max ≤25.6 ms, p50 always µs.
* Repeating the same two configurations 10 times in one boot reproduced it on vFIX too:

  ```
  [NEMO-ANOM] run queue 3: task kworker/3:0 pid 33 waited 38383 ms
  [NEMO-ANOM] run queue 3: task ksoftirqd/3 pid 32 waited 38387 ms
  [NEMO-ANOM] run queue 3: task wakelat pid 344 waited 76798 ms
  ```

  A kthread bound to CPU 3 did not run for 38 s. This is not a regression of ADR 024 1a. It was a scheduler
  defect that existed before then.
* **Where the decision is made.** Tick preemption of a busy task is decided by `nemo_runq_owes`. The running task's key
  (`nemo_task_vkey`: `se.vruntime` plus a per-task correction) must lead the queue's first task's key by at least the default slice
  to preempt. A bound kthread cannot be rescued by steal, so this comparison was false for tens of seconds.
* **Cause.** The key of a task moved across cores did not fit the destination core's reference.
  * Instrumentation (the running task's and the queue-first task's keys, the path that last set the key) shows the starved side was the running
    task. Its key grew normally at real-time rate, but started 3–19 s, up to 53 s, behind the queue's keys.
    With the lowest key it was picked again every tick and monopolized the core until it caught up.
  * Each core has a different key reference. floor is the last key that core took, so it lags the real average (V) by as much as the running task has
    progressed.
  * Steal from an idle core shifted the key by the floor difference (`key − floor(victim) + floor(here)`). So
    a task placed near V on the victim arrived 17.7 s ahead of the new core's tasks, or a task placed below floor
    arrived tens of seconds late.
  * Two more unlocked move paths existed. When an unblocked task woke on another core
    (`key + V(core) − V(last)`), and a preempted task that Linux ordered to move (moved with its key unchanged).
* **Fix** (`support.c`).
  * Like Linux's `migrate_task_rq_fair`, a fair task moved across cores without blocking takes a lag relative to the departing core's average
    (counting the running task and itself once each) (`nemo_moving_lag`). That lag is clamped with the same limit as at block time
    (slice + tick), and the task is placed at the entering core's average minus that amount
    (`nemo_key_at_lag`, `place_entity`).
  * steal, wake-up on another core, and requested moves all use the same rule. A task in a group, when moved,
    is placed anew at that stage's average.
* **Result** (the same two configurations 10 times in one boot, 3 boots each alternating before/after the fix):

  | | waits ≥2 s reported | max | runs in which 2 pairs+6 spinners waited for the tick |
  |---|---|---|---|
  | before the fix (vS1f) | 8 per boot (report cap) | 0.41–13.1 s | 12 of 30 runs |
  | after the fix | 0 | ≤25.6 ms | 14 of 30 runs |

* **Remaining: wake-ups locked to the tick.** With 2 pairs+6 spinners, even after the fix, in nearly half the runs all wake-ups waited for the tick
  (p50 = p99 ≤6.4 ms).
  * Counting the reasons wake-up preemption was refused, in those runs it was almost always "the current task is inside the slice protection
    window".
  * A thread about to sleep is picked at the tick, runs, and soon sleeps again. The waker wakes it 50 µs later. At that point both candidate cores
    (the last core and the waker's core) have their current tasks just picked at that tick, inside the protection window. So they wait until the next
    tick, and the same phase repeats.
  * Linux also does not preempt a current task inside the protection window (`pick_eevdf`'s `protect_slice`). Why native
    does not fall into this phase is still unknown. Placement (`wake_affine`) or a difference in the tick preemption decision is suspected.
    nemoOS's tick preemption happens when the key leads the queue's first key by the default slice, while Linux's happens when protection ends.
  * This is separate from that defect, and its frequency was the same before and after the fix.

**5. ADR 020–024 are indistinguishable in wall-clock time.**

* vFIX and vS1f show no difference in measurements from 4 alternating boots:
  * pingpong 3.18 vs 3.14 µs;
  * pinned 1.39 vs 1.38 µs;
  * hackbench g=10 0.674 vs 0.682 s.
* The first comparison, 3 runs in one boot, made vS1f look 17% faster, but that was boot-to-boot variance.
* The instruction-count reduction (tmpfs −4%, fork −3%) is smaller than these benchmarks' noise.

**6. Composition of the remaining cost.** Instructions per operation, measured with ktrace (vS1f vs native-LTO). pipe is `ktrace_guest.py`'s
1 round trip, and the fork cost of that process is amortized into it.

| pipe round trip | native | nemoOS | delta |
|---|---|---|---|
| switch path | 4,221 (`__schedule` 466, scheduler 3,755) | 8,726 (Support run queue 4,069, Linux scheduler 2,814, frame·dispatch 1,843) | +4,505 |
| EL0 entry·return (4 syscalls) | 1,946 | 3,885 | +1,940 |
| Linux body (mm, vfs, misc) | 7,451 | 10,780 | +3,329 |
| total | 13,618 | 23,391 | +9,773 |

* **Wait·resume path.** 2/3 of the delta is nemoOS's own code (the switch path and the EL0 boundary). The CPS-transformed Linux body is
  1/3.
* **getppid** (301 vs 568). The Support code at the EL0 boundary is about 365, and native's entry·return is about 165.
* **tmpfs** (84.5 K vs 120.5 K).
  * The CPS protocol accounts for 15.2 K (12.6%):
    * entry state branch 4,141;
    * stack headroom check 3,824;
    * child header 1,841;
    * return's parent·handler load 1,729;
    * `br` 1,563;
    * own-state save 1,135;
    * branch to the callee 952.
  * The remaining ~21 K is body bloat: values that pass through frames, and optimizations that cannot cross a state boundary.

**7. What can be reduced further.** The effects are estimates derived from the measurements above.

| candidate | current cost | estimate |
|---|---|---|
| A. Put run-queue call children on the stack. The heap path written for the rare `NEMO_RQ_CALL` case runs on every pipe round trip | `nemo_rq_call_heap` 368, `nemo_cps_heap_frame` 201, slab alloc·free about 390 | −0.7 K per round trip |
| B. Merge the dispatch layers | trampoline_direct 257, dispatch_cps_frame_in_context 189, event_dispatch 163, trampoline 138, cps_call 149, dispatch_cps_frame 76, inbox_run 54 | −0.4–0.5 K |
| C. Merge the switch stages (ADR 013, design needed) | `nemo_rq_out_*`·lock·clock stage about 1.3 K, run-queue bookkeeping (note_pick, placed_key, core_preemptible, push/take) about 1.15 K | −0.5–1 K |
| D. EL0 boundary | two root frames written anew at every trap, `nemo_cps_call` 18, limbo·throttle·local-work check 34 | −60–80, getppid 1.89 → about 1.65x per syscall |
| E. CPS protocol. ADR 022 (new entries skip the state branch), check stack headroom per subtree instead of per call | in tmpfs state branch 4.1 K, check 3.8 K | tmpfs −about 5 K (−4%) |
| F. Body bloat | tmpfs about 21 K | not achieved with ADR 023 and ADR 038. The remaining path is LLVM's calling convention and register allocation (ADR 024 stage 2) |

* Combining A–D brings the pipe round trip from 23.4 K to about 21 K (1.72x → about 1.5x).
* With this structure, reaching native level is difficult. The frame protocol and Support's switch path set the floor.
* As 1.–3. show, the wall clock of wait·resume workloads is decided by placement and preemption policy more than by instruction count.
* 4.'s starvation was root-caused and fixed. Wake-ups locked to the tick remain an open task.

**8. Native comparison again after the starvation fix** (8225a45, 5 alternating boots each with native-LTO, median, max is the worst of 5)

* **Tail latency: there is a gain under contention.**

  | | native | nemoOS |
  |---|---|---|
  | tpool 4/4/0 p50 / p99 | 66 µs / 2.1 ms (1.0–2.1 ms) | 8 µs / 66 µs (66–131 µs) |
  | tpool 16/4/0 p99 | 524 µs (131 µs–2.1 ms) | 16 µs (16–16 µs) |
  | wakelat 8 pairs p99.9 | 6.4 ms (58 µs–6.4 ms) | 42 µs (41–57 µs) |
  | wakelat 4 pairs+4 spinners p99.9 | 6.4 ms (39 µs–6.4 ms) | 36 µs (27 µs–6.4 ms) |

  * native's tail is in the ms range of waiting for the running task's slice.
  * nemoOS stays at µs thanks to wake-up preemption and idle-core-first placement (ADR 013 D8, D4).
* **Tail latency: otherwise the same.**
  * wakelat's p50·p99 is the same within 1 µs in all configurations. The worst values are the same too (4 pairs 6.4 ms, 8 pairs 25.6 ms).
  * 2.'s "wakelat 4 pairs p99 / p99.9 8 / 28 µs vs 5 / 18 µs" did not reproduce (this time 2 / 16 vs 3 / 16 µs).
    It was boot variance on the native side, and it is retracted.
  * The tick-wait mode of 2 pairs+6 spinners occurred in 1 of 5 runs in this measurement. native had 0.
* **Concurrency (throughput).**

  | | native | nemoOS | ratio |
  |---|---|---|---|
  | pingpong 1 pair (round trip) | 10.46 µs | 3.14 µs | 0.30 |
  | hackbench `-pipe` g=1 / g=4 / g=10 | 0.082 / 0.176 / 0.300 s | 0.047 / 0.150 / 0.393 s | 0.57 / 0.85 / 1.31 |
  | hackbench process g=1 / g=4 / g=10 | 0.077 / 0.164 / 0.440 s | 0.080 / 0.243 / 0.681 s | 1.04 / 1.48 / 1.55 |
  | pingpong 4 pairs / 16 pairs (round trip) | 0.96 / 4.74 µs | 1.66 / 6.44 µs | 1.74 / 1.36 |
  | pipe / socket round trip pinned to one core | 0.85 / 1.09 µs | 1.38 / 1.97 µs | 1.63 / 1.80 |
  | tpool 4/1/0, 4/4/0, 16/4/0 jobs/s | 1.07, 2.85, 1.38 M | 1.00, 2.42, 1.42 M | 0.93, 0.85, 1.03 |
  | tpool with work (5–20 µs) | | | 0.97–1.02 |

  * While concurrency is low and idle cores exist, it is faster thanks to placement.
  * When all cores are busy with switches, the switch path's ratio (1.3–1.9) remains as is.
  * With µs-scale work per job, they are the same.
* The starvation fix did not change the position relative to native. What changed is that the second-scale tails caused by starvation are gone.

**9. Is the tail-latency gain real: comparison with native's scheduler knobs**

* **Question.** If native's ms tail comes from an adjustable policy value, the gain is a difference of defaults, not of structure.
* **Method.**
  * `linux/.native-dbg`: a build with the same config as native-LTO but only `DEBUG_FS` enabled.
  * In the same boot, the same load was measured in three modes: defaults, slice protection off (`NO_RUN_TO_PARITY`), default
    slice 0.1 ms (the default is 2.1 ms).
  * Booted 3 times each, alternating with nemoOS (8225a45). The script is `knobs.sh` (for measurement, not committed).
* **Result** (median, parentheses are the range of the 3 runs)

  | | native default | native protection off | native slice 0.1 ms | nemoOS |
  |---|---|---|---|---|
  | tpool 16/4/0 p99 | 2.1 ms (16 µs–2.1 ms) | 16 µs | 66 µs | 16 µs |
  | tpool 16/4/0 jobs/s | 1.51 M | 1.26 M | 1.31 M | 1.40 M |
  | tpool 4/4/0 p50 / p99 | 66 µs / 2.1 ms | 66 µs / 2.1 ms | 66 µs / 2.1 ms | 8 µs / 262 µs (66 µs–1.0 ms) |
  | tpool 4/4/0 jobs/s | 2.21 M | 2.90 M | 2.75 M | 2.03 M |
  | wakelat 8 pairs p99.9 | 6.4 ms | 6.4 ms | 3.2 ms | 47 µs |
  | wakelat 4 pairs+4 spinners p99.9 | 6.4 ms | 6.4 ms | 6.4 ms | 47 µs |
  | wakelat 2 pairs+6 spinners p50 / p99 | 1 / 7 µs | 1 / 3 µs | 1 / 13 µs | 6.4 / 6.4 ms (tick-locked mode) |
  | hackbench process / `-pipe` g=10 | 0.445 / 0.299 s | 0.447 / 0.317 s | 0.433 / 0.281 s | 0.685 / 0.401 s |

* **Verdict.**
  * **tpool 16/4/0's p99 can be matched with a knob.** native reaches the same 16 µs with protection off. At that point
    throughput is 17% below default. nemoOS gets the same tail with 7% lower throughput than default. At the same tail,
    only 11% higher throughput is the gain.
  * **tpool 4/4/0 and wakelat p99.9 cannot be matched with a knob.** All three modes keep an ms tail. nemoOS's
    µs tail comes from placement (ADR 013 D4: pick a core where the woken task can preempt, and let idle cores take it).
    However, 4/4/0's throughput is 8% below native default and 30% below native with protection off.
  * **2 pairs+6 spinners is where nemoOS is worse.** The tick-locked mode appeared in all three boots of this measurement.
  * Throughput (hackbench, pingpong) does not change much with any knob. nemoOS is 1.3–1.7x slower.
* **Conclusion.**
  * Part of the tail-latency gain (16/4/0) is a difference of policy values. Part (4/4/0, wakelat p99.9) cannot be
    obtained with native's knobs.
  * The source of the latter is not CPS or the event-loop execution model but nemoOS's scheduler placement rules. The same rules
    could in principle be put into Linux's `select_task_rq_fair` too.
  * What the execution model itself gives is a per-switch cost (1.6–1.8x), not a gain.

### P19. model-wins: where the event-loop kernel wins, 2026-10-18

The purpose of the branch `model-wins` is to keep the original idea (ADR 001) while adding every means by which the model can win. Existing
ADRs allowed bypassing as long as they did not harm the original idea.

**What was added**

| means | commit | what changed |
|---|---|---|
| a tool that measures where it wins | 01067c1 | `sleepers.c` (kernel memory of blocked threads, lifetime of one thread), `winbench.sh` |
| idle-core polling | 01067c1, this commit | looks for work for 100 µs before WFI. During that time the core still appears idle to placement and receives no wake-up IPI (`idling` 3) |
| CPS frame shrinking | 0469d99 | removed the 256 B floor, and locals that are not simultaneously live and spill slots now share slots |
| wake-up PSI accounting on the stack | 646fb43 | per slab-frame round trip 9.3 → 0.3. Interrupts are masked before placing the accounting (fixes the fcntl36 overwrite) |
| reuse of the wake-up placement computation | 646fb43 | the placement key and the preemption decision for the same core are computed only once |
| stack segments | this commit | from the call that overflowed the stack downward, everything continues to pile onto one `THREAD_SIZE`-aligned segment. Managed with per-core caches and a locked depot |
| 8 KB task stacks | this commit | `scripts/linux-patches/0001`. The build directory's header sets `THREAD_SHIFT`, and the native build keeps 16 KB |
| removal of duplicate wrappers | this commit | the four places that wrapped the register-self-preserving `nemo_dispatch_cps_frame` in `nemo_cps_call` |

**Not done:**

| means | reason |
|---|---|
| direct execution of non-waitable functions (bypassing ADR 003) | even with optimistic judgment, 5–14% of executed instructions, gain 2–5%. Not worth keeping two ABIs and thunks (measurement code is 0469d99) |
| work items as events | a blocking work item needs a task, and non-blocking work is already what Linux's WQ_BH does. The workqueue concurrency management would have to be rewritten |
| merging the dispatch layers and switch stages | each is around 1% of a round trip. Most of it is semantic processing (affinity, locking, accounting), so there is little left to cut |
| restructuring entry·return | getppid is about 6%, the pipe round trip about 1%. The entry asm would have to be rewritten. It remains an open task |

**Results** (5 alternating boots each with native-LTO, median, HVF 4 cores)

| | native | model-wins | |
|---|---|---|---|
| kernel stack of one blocked thread | 16,384 B | 8,192 B | 0.50x |
| create·terminate·reap of one thread | 22.5–27.9 µs | 8.4–9.2 µs | 0.33–0.37x |
| cross-core wake-up p50 / p99 | 8 / 13 µs | 2 / 3 µs | |
| wakelat 8 pairs p99.9 | 1.6 ms | 26 µs | |
| tpool 4/1/0 throughput, p99 | 1.10 M, 16 µs | 1.33 M, 4 µs | 1.21x |
| tpool 4/4/0 throughput, p99 | 2.65 M, 2.1 ms | 2.50 M, 66 µs | 0.94x |
| tpool 16/4/0 throughput, p99 | 1.29 M, 1.0 ms | 1.39 M, 16 µs | 1.08x |
| pingpong 1 pair, sockpong 1 pair | 10.46, 10.99 µs | 3.04, 3.54 µs | 0.29, 0.32x |
| hackbench `-pipe` g=1 / g=4 | 0.087 / 0.164 s | 0.046 / 0.148 s | 0.53 / 0.90x |
| pipe / socket round trip pinned to one core | 0.85 / 1.10 µs | 1.27 / 1.78 µs | 1.50 / 1.61x |
| pingpong 4 pairs / 16 pairs | 0.95 / 4.45 µs | 1.44 / 5.88 µs | 1.51 / 1.32x |
| hackbench process g=4 / g=10 | 0.174 / 0.448 s | 0.252 / 0.674 s | 1.45 / 1.50x |
| waking and reaping 1,000 threads | 2.4 µs/thread | 3.7 µs/thread | 1.55x |

* **What was gained.** Cross-core wake-up latency, tail latency under contention, thread lifetime cost, kernel memory of blocked threads.
  * The first three come from the event loop's operation (polling, placement onto a preemptible core, steal by idle cores).
  * The memory comes from the CPS model. A blocked chain is only frames, and an overflowing chain continues onto a segment.
* **What was not gained.** The cost of a same-core switch and throughput when all cores are busy. Still 1.3–1.6x.
  * The share the model can eliminate (register saving and stack swap) is 0.7% of a round trip. The CPS call tax is levied on Linux's code
    in its entirety (the investigation after P18 §9).
  * As long as the original idea of CPS-transforming all of Linux is kept, no means remains to beat native on these two.
* **Remaining defect.** In 2 pairs+6 spinners, tick-locked runs were 2 of 5 (native 0, P18 §4). Reaping woken threads all at once
  is also 1.2–1.6x slower.
* **LTP baseline scenario** (final kernel, 8 KB stacks). pass 1,977, fail 44, broken 23. `full-preinline` is 1,975/44/25. Only the acl tests that vary with /tmp
  differ, and there are no oopses or warnings. It was also run separately with the 8 KB kernel that uses stack segments the most, and the result was the same.

### P20. Why it loses on embedded, why the advantages show less, the cap of scheduler replacement, 2026-10-19

Conditions: HVF 4 cores, 3 alternating boots each with native-LTO. Instruction counts were measured with ktrace (TCG `-icount`, CPU 1). The measurement
kernel (high-resolution timers) was not committed.

**1. Timer wake-ups cannot be measured with the current config.**

* Both kernels have `HZ=250` and no `HIGH_RES_TIMERS`. The values came from the KUnit default config and were never chosen deliberately.
* Requesting a 1 ms period with `tools/bench/programs/cyclic.c` (cyclictest's measurement), both kernels wake on average 3.5–3.6 ms late.
* Measured again with high-resolution timers enabled (SCHED_FIFO 99, one per core, median of 3 runs, µs).

  | period, load | native avg / p99.9 / max | nemoOS avg / p99.9 / max |
  |---|---|---|
  | 1 ms, EL0 spinner 8 | 1.1 / 30 / 134 | 1.7 / 52 / 96 |
  | 1 ms, syscall spinner 8 | 1.1 / 36 / 85 | 1.6 / 33 / 801 |
  | 1 ms, pipe pair 4 | 1.1 / 21 / 433 | 1.9 / 26 / 53 |
  | 250 µs, EL0 spinner 8 | 0.8 / 11 / 82 | 2.3 / 48 / 8,744 |
  | 250 µs, pipe pair 4 | 0.8 / 8 / 131 | 1.7 / 47 / 106 |

* The average is 0.5–1.5 µs slower for nemoOS. This matches the instruction count of the timer path in 4. below (2.3x).
* The max cannot be judged in this environment.
  * In some runs, both kernels show all four CPUs' maxima at several ms together. The whole VM appears to have paused.
  * Such runs occurred in 2 of 3 for nemoOS and 1 for native at 250 µs·EL0 spinner.
  * With no load, both kernels wake 0.3–0.5 ms late. That is the cost of waking an idle vCPU on HVF.

**2. Size.**

| | native-LTO | nemoOS |
|---|---|---|
| `.text` | 11.9 MB (shared functions) | 32.0 MB (2.68x, function median 2.43x) |
| `.bss` | 0.5 MB | 44.5 MB |

* Most of `.bss` is nemoOS's static area: frame heap 32 MB (recorded peak usage 1.0 MiB), event ring 6 MB, stack segments
  2 MB, run queue 1.25 MB.
* The gain of saving 8 KB per blocked thread breaks even with the static increase (about 64 MB) at about 8,000 threads. Embedded systems have
  a few hundred threads.

**3. Power.**

* While the guest idled for 30 s, the host CPU used by QEMU was native 0.81, 0.76 s, nemoOS 0.90, 1.02 s.
* Idle polling spins only when finishing work and entering idle. That is where the cost in periodic work comes from. For 1 sleep of 200 µs, polling is
  217 K instructions (100 µs). With 1 kHz periodic work, each core spends 10% on polling.

**4. Instruction-count breakdown.**

| | getppid | pipe round trip (same core) | 200 µs timer sleep |
|---|---|---|---|
| native | 292 | 8,948 | 7,615 |
| nemoOS | 557 (1.91x) | 15,320 (1.71x) | 17,586 (2.31x, excluding 217 K polling) |

| composition of the pipe round trip | native | nemoOS |
|---|---|---|
| Linux scheduler (core, PELT, PSI) | 4,072 (2,521, 957, 594) | 2,429 (1,145, 111, 1,173) |
| nemoOS run queue: engine that calls the Linux scheduler, policy | — | 1,054, 3,167 |
| EL0 entry·return | 1,347 | 2,540 |
| wait queue | 222 | 402 |
| frame·dispatch | — | 1,130 |
| Linux body | 3,307 | 4,596 (1.39x) |

* Even in native, the scheduler is 46% of the pipe round trip and 49% of the timer sleep.
* nemoOS's scheduling is duplicated (6,650 vs 4,072). The event loop picks (ADR 013 D0), and Linux does the accounting
  (D1).
* In the timer sleep, frame·dispatch is 5,085. The frames of the IRQ chain and the wake-up come from the heap (slab).

**5. The cap when replacing the Linux scheduler.** Replacement is consistent with ADR 008 (what nemoOS brings in is scheduling) and conflicts with ADR 006 (no changes to Linux C
). The assumptions of the estimate are as follows.

* Accounting (run time, vruntime, cgroup time) is 300 instructions.
* A "light policy" is 1,000 instructions. PELT and PSI are not included.

| stage | pipe round trip | ratio | timer sleep | ratio |
|---|---|---|---|---|
| current | 15,320 | 1.71 | 17,586 | 2.31 |
| A. remove the Linux scheduler and the engine that calls it, keep accounting only | 12,137 | 1.36 | 12,564 | 1.65 |
| B. A + light policy | 9,970 | 1.11 | 11,915 | 1.56 |
| C. B + EL0 boundary at native level (Support) | 8,777 | 0.98 | — | — |
| C'. B + IRQ-path frames on the stack (Support) | — | — | 7,960 | 1.05 |

* A is the room opened directly by a Linux source change: 21% in a same-core switch, 29% in a timer wake-up.
* To reach parity with native, Support-side work (EL0 boundary, IRQ frames) is also needed.
* The margin over native comes from B's policy not doing PELT and PSI. native can also turn some of them off by config, so it is not the model's
  gain.
* The cost CPS adds to the body (+1,289) and frame dispatch (+1,130) mostly do not shrink.
* P19's "no means remains to beat native in a same-core switch" is a verdict under the no-Linux-C-changes rule (ADR 006).

**6. Wake-ups locked to the tick.**

* Linux 6.18, in the tick's `update_curr`, picks again when protection has ended and the queue is not empty (`fair.c` line 1324).
* `nemo_runq_owes` preempts only when the current task leads the queue's first task by the default slice (2.1 ms at 4 cores).
* Tried changing it to preempt whenever the key leads once protection has ended (not committed). Ran with FORCE=1, together with ktrace.

  | | locked runs | starvation | tpool 4/4/0 p99 |
  |---|---|---|---|
  | existing | 7 of 13 runs | 1 run | 32 µs |
  | changed rule | 2 of 15 runs | 0 runs | 65 µs |

* It improved but did not disappear. Why native does not fall into this phase is still unknown.

**7. Newly observed defects.**

* **Starvation.** In 2 pairs+6 spinners with the high-resolution-timer kernel, the tasks on run queue 0 waited 256–384 s.
  * 1 of about 25 runs this time. A run executed together with ktrace.
  * The waiting tasks' keys equal the queue's floor.
* **icount stall (not a defect, a correction).** There were a few times when ktrace failed to start measuring on TCG `-icount`.
  * The kernel had not hung. The guest could not find `/guest/ktrace_guest.py`. All four vCPUs were in the idle loop.
  * ktrace used the shared `build/initramfs.cpio.gz`, and the concurrently running `run_ltp_suite.sh` rebuilt that image with different additional files
    again.
  * Now ktrace and the HVF tools build their own initramfs in the working directory (`tools/bench/host/bench_initramfs.py`).
* **Build reproducibility.** `build_cps_kernel.sh` exported `NEMO_REAL_LD` after the offset stage.
  * So the first make's config sync recorded the first `ld.lld` version in PATH, and `vmlinux.o` varied with the shell's PATH.
  * The fixed script reproduces the verified `vmlinux.o` (d2f2d137) unchanged even with the Swift toolchain at the front of PATH.

### P21. Support-side improvements: IRQ chain on stack segments, adaptive polling, static region, 2026-10-19

Of the nemoOS-side costs found in P20, what could be cut without changing Linux was cut. Real-time latency and power were
measured on 4 HVF cores, 3 boots each alternating with native-LTO; instruction counts with ktrace (TCG `-icount`).

**1. IRQ chain on stack segments.**

* The IRQ order frame was a slab frame, so every call below it used heap frames. `irq_enter`, the handler, hrtimer
  expiry, its wake-up, `irq_exit`, and softirq all did.
* Now `dispatch_gic_irq` takes a segment from the core cache, puts the order frame on top, and the steps stack below it.
  When done it returns the segment. If none is available, the slab is used.

| 200 µs timer sleep, 1 time (polling excluded) | native | previous | IRQ segment |
|---|---|---|---|
| total | 7,615 | 17,586 (2.31x) | 11,911 (1.56x) |
| frame heap | — | 5,085 | 1,512 |
| runqueue engine (incl. heap frames) | — | 2,956 | 1,247 |

* The pipe round trip is unchanged (15,320 → 15,361).
* Wake-up latency of the real-time thread (SCHED_FIFO 99, µs, median of mean / p99.9 / max):

  | period, load | native | previous (vHRT) | this |
  |---|---|---|---|
  | 1 ms, 8 EL0 spinners | 5.9 / 1,082 / 10,227 | 1.0 / 29 / 104 | 0.9 / 14 / 63 |
  | 1 ms, 8 syscall spinners | 0.9 / 33 / 81 | 1.2 / 15 / 103 | 1.0 / 13 / 61 |
  | 1 ms, 4 pipe pairs | 1.2 / 20 / 2,466 | 1.5 / 17 / 85 | 1.2 / 22 / 105 |
  | 250 µs, 8 EL0 spinners | 0.7 / 6 / 82 | 0.9 / 10 / 90 | 0.9 / 9 / 97 |
  | 250 µs, 4 pipe pairs | 0.8 / 8 / 131 | 1.4 / 8 / 96 | 1.1 / 9 / 79 |

  * Under load the mean is within 0.2–0.4 µs of native. p99.9 and max are comparable or better.
  * native's two 1 ms rows include runs in which the whole VM stalled.

**2. Adaptive polling window.**

* Per core the polling window adapts like Linux's haltpoll governor.
  * An idle period longer than the window but at most 100 µs doubles the window (from 10 µs when 0).
  * An idle period longer than 100 µs halves the window (to 0 below 10 µs).
* Instruction count of one 200 µs timer sleep (polling included) went from 234.7 K to 12.7 K. native is 7.6 K.
* Host CPU time QEMU used while a 1 kHz periodic thread ran per core for 30 s:
  * native 6.06, 6.54 s
  * fixed window 19.29, 20.07 s
  * adaptive window 7.41, 7.41 s
* pingpong with 1 pair (unpinned) went from 3.03 to 2.30 µs.
* The price: an idle core with only periodic work pays HVF's WFI exit like native. At a 250 µs period with no load, the mean is
  previous 54 µs, this 94 µs, native 84 µs.

**3. Static region.**

* The frame heap was cut from 32 MiB to 16 MiB.
  * Peak usage in the LTP baseline scenario was 4–8 MiB, reached in `cgroup_fj_stress_cpu`.
  * The event loop's cgroup nodes are allocated from this heap and reused when freed.
* The event ring went from 65,536 to 64 slots per core. The only user of the ring is the single boot event that starts Linux.
* `.bss` went from 44.5 MB to 21.5 MB.
* Frame heap, event ring depth, and the count of stack segments outside the depot are reported on a `[NEMO-ARENA]` line each time usage doubles.
* At first the segment-use count was tallied in a shared atomic variable on every take and return. Every core hit that cache line on every IRQ, so socket
  hackbench slowed by 17%. Now the count is taken when the depot is refilled.

**4. tick rule: tested and reverted.**

* Like Linux 6.18, the rule of preempting once the protection window ends if the queue's first task has fallen behind was tested. A variant judging
  only once per jiffy was also tested.
* The runs coinciding with the tick differed from measurement to measurement.
  * In the first measurement, 7 of 13 dropped to 2 of 15.
  * In the next two measurements, the existing kernel had 1 of 6 and 0, the jiffy variant 0 of 6, and the final combination with the rule added
    2 of 6.
* Socket throughput dropped 2–5%. So it was reverted; the coincidence remains an open task.
* The earlier verdict blaming this rule for the socket regression (14%) was wrong. It was the shared counter of 3. that went into the same variant.
  Each change was separated and re-measured.

**5. Final vs previous** (HVF, 3 boots each alternating, median of 6 samples)

| | previous | this |
|---|---|---|
| hackbench socket g=10 / g=4 | 0.669 / 0.254 s | 0.685 / 0.258 s |
| hackbench `-pipe` g=10 | 0.386 s | 0.371 s |
| pingpong 1 pair | 3.03 µs | 2.30 µs |
| sockpong 4 pairs | 2.02 µs | 2.05 µs |
| tpool 4/4/0 throughput, p99 | 2.57 M, 33 µs | 2.57 M, 33 µs |

**6. The EL0 boundary is deferred.**

* For one getppid, Support's C code is about 205 instructions. The 83 `nemo_el0_trap` are
  11 blocks, each passed once without a branch.
* The CPS-transformed Linux entry is 161; native is 91.
* The share left to trim is 60–80 per syscall, 2% of the pipe round trip.
* The appearance that the FP save ran on every getppid was a profiling misattribution. In boot.S the fast return path attached after the FP save function
  has no symbol, so it was attributed to that function.

**7. LTP baseline scenario** (final kernel, high-resolution timers)

* The result is pass 1,967, fail 44 + 10, broken 23. The previous baseline `full-poll2` (no high-resolution timers) is 1,977/44/23.
* All 10 additional failures are sleep-precision tests (nanosleep01, clock_nanosleep02, futex_wait05, prctl09, poll02,
  select02, pselect01, pselect01_64, epoll_wait02, epoll_pwait03).
  * Blame the cost of waking an idle vCPU on HVF (the median of a 1 ms sleep is 1.59 ms).
  * The native high-resolution-timer kernel also fails all 10 the same way.
* Otherwise only the acl tests that fluctuate with /tmp differ.
* Restarts, RCU stalls, allocation errors, oops: 0.
* The frame heap report reached 2 MiB.

### P22. Implementing ADR 026: fair-task switch accounting in Support, 2026-10-19

* **What.** Fair tasks with nice 0 in the root task group do not call Linux's class operations on a switch. Instead Support
  writes the same fields in native C (`nemo_acct_*`).
  * Target conditions: no CFS bandwidth, fair server inactive, no entities on the queue, no thread-group CPU timers, root cgroup.
  * Replaced: `update_curr`, `put_prev_entity`, `set_next_entity`, and idle's `set_next`.
  * Still calling Linux: clock update (`update_rq_clock`), PSI, idle's `put_prev` (fair server's idle-time deduction).
* **Defect of the first implementation.** The fair-server bit position check was computed once and cached in a global.
  * Reading a core not yet initialized early in boot latched "wrong", so the native path was never used (the instruction count only
    rose 2.5%).
  * Now the bit of the runqueue in question is read every time.
* **Instruction counts** (ktrace, TCG `-icount`):

  | | previous | this |
  |---|---|---|
  | pipe round trip (same core) | 15,479 | 14,599 (−5.7%) |
  | of which the `update_curr` family (Linux → Support) | 459 | 98 |
  | 200 µs timer sleep | 12,051 | 11,913 (−1.1%) |

  * Falls short of the ADR's estimate (−12%).
  * Clock update (205) and PSI (1,155) remained Linux calls, so most of the runqueue engine's steps remained too.
  * Linux's `sched_clock` state (`cd`) is not visible from outside, so it was not moved to native.
* **Wall clock** (HVF, 3 boots each alternating, median):

  | | previous | this | native (P19) |
  |---|---|---|---|
  | pipe / socket round trip pinned to one core | 1.27 / 1.73 µs | 1.19 / 1.67 µs | 0.85 / 1.10 µs |
  | pingpong 4 pairs | 1.43 µs | 1.32 µs | 0.95 µs |
  | tpool 16/4/0 throughput | 1.40 M | 1.48 M | 1.29 M |
  | hackbench `-pipe` g=4 / g=10 | 0.16 / 0.38 s | 0.14 / 0.36 s | — |
  | hackbench socket g=10 | 0.67 s | 0.67 s | 0.45 s |

* **LTP baseline.**
  * The native high-resolution-timer kernel (`full-native-hrt`) panicked in cpuhotplug02 ("Attempted to kill the idle
    task!"). Turning a CPU off via PSCI on HVF failed, so only 2,386 of 2,549 ran.
  * Over those 2,386, the only difference between the nemoOS final kernel (`full-final`) and native is the 2 acl tests that fluctuate with /tmp.
    * nemoOS: pass 1,897, fail 52, broken 22
    * native: pass 1,899, fail 52, broken 20
* **LTP** (this kernel).
  * The result is pass 1,969, fail 54, broken 21.
  * The only difference from `full-final` is the 2 acl tests that fluctuate with /tmp.
  * Restarts, RCU stalls, allocation errors, oops: 0.

* **Reading the clock natively** (attempted 2026-10-20, reverted).
  * Method: a patch having `kernel/time/sched_clock.c` export `cd`'s latch, read data, and read function as constant pointers
    (`scripts/linux-patches/0002`), and Support did `update_rq_clock` natively (latch read, `cntvct`,
    mult/shift, `clock_task`, PELT clock).
  * Result (TCG, pipe round-trip instruction count):

    | image | run 1 | run 2 |
    |---|---|---|
    | committed kernel (vACCT) | 14,599 | 14,596 |
    | kernel rebuilt from the same source | 14,705 | 14,553 |
    | native clock | 14,544 | — |

  * `update_rq_clock` went 205 → 184. Whether the clock update runs in CPS or natively, it costs about 50 instructions per call, and
    the reduction (−0.4%) lies within the measurement range of the same source (14,553–14,705, about 1%). ADR 026's estimate "205 → about 50"
    was wrong.
  * Not worth adding a second patch to generic Linux C, so it was reverted.
  * `vmlinux.o` built twice from the same source differs in the size of 193 functions. The cause (LTO or a pass) is not yet confirmed. Image
    hashes cannot decide "whether the state returned to the same", and instruction-count comparisons must treat build-to-build ±1% as noise.

### P23. Remaining tasks: starvation, tick coincidence, EL0 boundary, 2026-10-20

**1. The cause of the starvation was imbalance among busy cores.**

* In every full LTP run, msgstress01 emitted "waiting over 2 s" reports up to the cap (8). The reported task's key was
  equal to the floor.
* An ordering problem among tasks with equal keys was suspected first, but instrumentation showed otherwise.
  * Entries with equal keys: 0.
  * "key = floor" is an illusion: the report stamps it after popping that task and raising the floor.
* The real cause: one core's queue held 560–770 and each of the other three held 10–50. The starved task was eligible on all
  four cores.
  * When all cores are busy, a woken task goes to the waker's core. Stealing by an idle core does not happen because there is no idle core.
  * Linux fixes such imbalance with periodic load balancing. ADR 013 D4 brought that role into the event loop, but distribution among
    busy cores was missing.
* **Fix** (`nemo_runq_balance`). Once per Linux busy-CPU interval (4 CPUs: 4 ms × busy_factor 16 = 64 ms), judged on the interrupt return
  path.
  * The comparison target is the queue weight's average, refreshed by 1/8 each tick (corresponding to PELT's smoothing).
  * If the heaviest core exceeds 117% of its own load (the MC domain's `imbalance_pct`), it pulls up to 32 tasks
    (`sysctl_sched_nr_migrate`), up to half the difference.
  * Tasks that ran within 0.5 ms (`task_hot`), tasks in migrate_disable state, and grouped tasks are not moved. A moved
    task carries a lag like a stolen one.
  * The first variant, judging by instantaneous queue length, slowed hackbench g4 by 5–15%. The variant judging by the average has the same g4 median.

**2. A task in migrate_disable state was moved to another core.**

* One diagnostic run panicked. On a task that idle core 2 had pulled via steal, `set_task_cpu`'s
  `WARN_ON_ONCE(is_migration_disabled(p))` fired, followed by a NULL dereference → "Attempted to kill the idle task".
* Linux's `__schedule` calls `migrate_disable_switch` at the switch to narrow such a task's `cpus_ptr` to that one CPU.
  nemoOS's switch path (`nemo_rq_out_switched`, `nemo_rq_in_switched`) was missing this.
* **Fix** (`nemo_migrate_disable_switch`). The same thing at both switch points, before setting `on_cpu` to 0.
  * `__do_set_cpus_allowed` with `SCA_MIGRATE_DISABLE` changes only `cpus_ptr` in every class.
  * `mm_set_cpus_allowed` widens nothing in this case.
  * The undo side is Linux's own `migrate_enable`.

**3. Results** (HVF, 4 cores, two images booted 3 times each alternating. Baseline vMDS is the variant with only 2., vBAL3 the one with up to 1.):

| | vMDS | vBAL3 | native |
|---|---|---|---|
| msgstress01 elapsed time | 32.6 s | 14.9 s | 15.2 s |
| msgstress01 "waiting over 2 s" reports | 8 (at the cap) | 0 | — |
| wakelat 2 pairs + 6 spinners, runs coinciding with the tick | 7 of 18 | 0 of 18 | — |
| hackbench `-pipe` g=10 | 0.377–0.380 s | 0.340–0.347 s | — |
| hackbench socket g=10 | 0.690–0.696 s | 0.674–0.675 s | — |
| hackbench g=4 (socket / pipe) median | 0.252 / 0.149 s | 0.253 / 0.148 s | — |
| tpool, pingpong | — | within ±2% | — |

* The first variant (instantaneous-value judgment) and the next one (with `task_hot`·117% added) also had 0/18 coincidences. In both, g=4 was 5–15% slower.
* **LTP baseline scenario** (vBAL3). pass 1,965, fail 54, broken 25.
  * The only difference from the previous kernel (`full-acct`) is the 4 acl tests that fluctuate with /tmp.
  * Restarts, RCU stalls, allocation errors, oops: 0.
  * 5 "waiting over 2 s" reports from msgstress01 remained. They were spread evenly across the four cores, max 3.8 s.
  * In a full run this test spawns far more processes than in a standalone run (pids in the 8,000–9,000 range). Hundreds per core
    run at tick granularity as fair waits, unlike the earlier pile-up on one core.

**4. Why the tick coincidence disappears** (sched trace on native).

* On native, each pair (sleeper and waker) shares one CPU.
  * When the sleeper sleeps, the waker on the same CPU runs; 50 µs later when it wakes, the sleeper preempts the waker on the spot.
  * 987 of 1,000 were within 20 µs.
* The waker is a task that never idles, so its vruntime is ahead of the average (not eligible). `pick_eevdf` protects only an eligible curr,
  so slice protection does not apply.
* The runs where nemoOS coincides with the tick have sleeper and waker on different cores and the curr of both candidate cores inside the protection
  window — a placement that distribution among busy cores broke up.

**5. EL0 boundary: not changed.** One getppid (TCG instruction count, nemoOS 564 vs native 292):

| | nemoOS | native |
|---|---|---|
| vector entry/exit (assembly) | 125 | 153 |
| Linux's syscall path (CPS) | 196 | about 135 |
| Support's C code | 235 | — |

* The Linux-side difference (about 60) is the cost of `do_el0_svc` calling `__arm64_sys_getppid` and returning. It is the tax the pass levies on every call
  (P18).
* `el0t_64_sync_handler` (72) equals the sum of native's `el0t_64_sync_handler`, `el0_svc`, and erratum/daif handling (about 73),
  which matches.
* The Support side is branchless saves and frame preparation.
  * Even merging the three return-decision functions (`nemo_core_has_local_work`, `nemo_task_throttled`, `nemo_limbo_poll`) into one stays within 15
    instructions.
  * Removing `nemo_cps_call`'s register preservation would require changing the calling convention.
  * Both together are under 0.3% of the pipe round trip, not a reason to change the boundary's structure.

### P24. Re-compared with native; the defect where real-time wake-ups waited for the tick, 2026-10-20

Measured on 4 HVF cores, 3 boots each alternating with native-LTO (high-resolution timers). The table values are medians.

**1. Throughput and latency** (nemoOS is vBAL3. Measured alternating with vRTF3 from after the real-time fix, all items were within the noise range):

| | native | nemoOS | |
|---|---|---|---|
| kernel stack of one blocked thread | 16,384 B | 8,189 B | 0.50x |
| create·exit·reap of one thread (1,000 / 10,000) | 26.6 / 22.2 µs | 9.5 / 8.5 µs | 0.36 / 0.38x |
| cross-core wake-up p50 / p99 | 8 / 13 µs | 2 / 4 µs | |
| wakelat 8 pairs p99 | 12 µs | 4 µs | |
| wakelat 2 pairs + 6 spinners p50 / p99 | 3 / 9.5 µs | 1 / 3 µs | coincidence 0/18 vs 0/18 |
| pingpong 1 pair / sockpong 1 pair | 11.1 / 11.3 µs | 2.4 / 3.7 µs | 0.21 / 0.33x |
| tpool 4/1/0, 16/4/0 throughput | 1.16, 1.22 M | 1.25, 1.46 M | 1.07, 1.19x |
| tpool 4/4/0 throughput | 2.57 M | 2.48 M | 0.97x |
| hackbench `-pipe` g=1 / g=4 / g=10 | 0.099 / 0.171 / 0.317 s | 0.048 / 0.160 / 0.336 s | 0.48 / 0.94 / 1.06x |
| pipe / socket round trip pinned to one core | 0.88 / 1.10 µs | 1.26 / 1.63 µs | 1.43 / 1.48x |
| pingpong 4 pairs / sockpong 4 pairs | 1.02 / 1.30 µs | 1.35 / 2.01 µs | 1.32 / 1.55x |
| hackbench socket g=4 / g=10 | 0.181 / 0.461 s | 0.259 / 0.683 s | 1.43 / 1.48x |
| 4 periodic tasks at 1 ms, host CPU time over 30 s | 6.77–7.14 s | 6.91–7.40 s | |

* hackbench `-pipe` g=10 was 1.19x with the kernel from before busy-core distribution (P23) (vMDS, 0.377 s), and is now 1.06x.
* Same-core switch (pinned round trip) and socket hackbench are still 1.4–1.5x.

**2. Real-time wake-ups waited for the tick.**

* Measurement: cyclic, SCHED_FIFO 99, 8 spinners of load. nemoOS had a max latency of about 4 ms (one tick) about 1 in 3 runs. native had 0.
* Runqueue instrumentation showed the real-time task waiting one tick on the runqueue. There were three paths where the preemption request was lost.
  1. **`__schedule`'s "leave-as-is" verdict.** After seeing the queue as empty, it cleared `TIF_NEED_RESCHED`.
     * Per-core event-ring instrumentation: an EL1 interrupt arriving between the verdict and the clear woke the real-time task. That interrupt
       saw the flag already set, skipped as "already requested", and the flag was then cleared.
     * Fix: clear the flag first, then look at the queue behind a fence. Linux makes this verdict inside the lock the waker holds.
  2. **Wake-up while the core is between tasks.** `rq->curr` was the idle task.
     * No task was there to receive the preemption request, and the core ran a continuation from the inbox (checked before the runqueue).
     * Fix: when inserting a task, if the queue's first task is real-time and preempts that task, request a yield
       (`nemo_pick_yields_to_rt`).
  3. **EL0 return resumed from the event loop.** It reached `eret` with interrupts enabled.
     * Fix: like `ret_to_user`'s final check, mask interrupts and re-check the return-work flags.
* Result (3 runs each alternating with native, median of max latency):

  | period, load | native mean / p99.9 / max | nemoOS mean / p99.9 / max |
  |---|---|---|
  | 1 ms, 8 EL0 spinners | 1.2 / 42 / 78 µs | 1.6 / 62 / 118 µs |
  | 1 ms, 8 syscall spinners | 1.1 / 35 / 53 µs | 1.5 / 43 / 107 µs |
  | 1 ms, 4 pipe pairs | 1.2 / 26 / 507 µs | 1.7 / 54 / 81 µs |
  | 250 µs, 8 EL0 spinners | 1.0 / 46 / 93 µs | 1.2 / 52 / 113 µs |
  | 250 µs, 8 syscall spinners | 1.0 / 41 / 93 µs | 1.2 / 43 / 112 µs |

  * The about-4 ms max disappeared.
  * A max over 1 ms remains, rarely one each, in both kernels (native 8.2 ms, nemoOS 14.8 ms). Not runqueue waiting but a run in which the whole VM
    stalled, it is judged.
  * Throughput, pipe, and wake-up benchmarks did not change.

**3. Rare starvation is still open.**

* Once during post-fix real-time measurement, a set of fair tasks (cyclic, two kworkers) in core 2's queue waited 121–131 s.
* With the same code it appeared once in 20 boots. Judged to be the same kind as the starvation of P20 §7 (about 1 in 85).
* Instrumentation to catch in-progress starvation was built. On interrupt return, every 1 s the longest-waiting entry is reported, and past 2 s
  that core's curr, key, `owes` verdict, and accounting fields are dumped. It did not appear in 12 boots.

### P25. Cause of the rare starvation, socket cost, same-core direct path tested, comment cleanup, 2026-10-20

**1. Rare starvation: another core's counter read ahead, wrapping the elapsed time to 768 s.**

* Symptom: while one spinner held a core, the fair tasks in the queue waited for minutes.
  * Seen today: LTP `starvation`'s 350 s, cyclic's 126 s
  * Previous record: P20 §7's 256–384 s, about 1 in 85
* A woken task is placed at the core's weighted average minus its lag (`nemo_key_at_lag`). To the average, that core's curr key is added
  by the time elapsed since the pick (`nemo_runq_avg`).
* That time was computed as `(nemo_runq_now() - at)`, where `at` is the value the target core recorded with its own counter.
  * On HVF the counter offset differs per vCPU, so about once per boot the target core's `at` was read 1–3 ticks ahead.
  * The unsigned difference wrapped to near 2^64 and, going through ×10^9 / 24 MHz, became about 768 s.
  * The tasks woken at that time were placed that far ahead in key and waited until the spinner caught up.
* Instrumentation evidence:
  * Directly caught the average of a 33-task queue sitting 23.3 s ahead of the floor. 768 s / 33 = 23.3 s.
  * Negative intervals occurred once per boot, 1–3 ticks each.
* Fix:
  * `nemo_ns_since` clamps negative intervals to 0.
  * `nemo_ticks_ns` converts by dividing first, so it cannot overflow even beyond 768 s.
  * Applied to every interval that reads another core's record (placement average, wake-up preemption, group tick verdict, fair server's wait).
  * After the fix, 0 placement anomalies under the same load.

**2. Why sockets are slow** (ktrace, same-core Unix stream round trip)

| | native | nemoOS |
|---|---|---|
| total | 12,943 | 20,945 |
| nemoOS's own (runqueue 4,755, EL0 1,895, dispatch 1,223, frames 480) | — | 8,104 |
| Linux scheduler | 5,347 | 2,703 |
| Linux socket·allocation | 3,588 | 6,352 |

* The ratio (1.62x) is the same as pipe (1.63x). There is no socket-only defect.
* The 77% increase in socket code is concentrated in frequently called functions. `unix_stream_read_generic` 2.06x, `unix_stream_sendmsg` 2.5x,
  `consume_skb` 4.4x. `kfree`, `kmem_cache_free`, `prepare_to_wait`, which are rarely called, are 1.0–1.1x.
  It is the frame cost charged on every call, a constant of ADR 003.
* What can be cut is nemoOS's own share. The scheduling total (nemoOS 4,755 + Linux 2,703) is 2,111 above native's 5,347.

**3. Same-core direct path: tested and reverted.**

* Design:
  * For a WF_SYNC wake-up ("the waker will sleep soon") with the queue and inbox empty, the woken task is placed in the core's handoff slot instead of the heap;
    the waker's switch-out takes it from that slot.
  * Every other check of the queue counts that slot as part of the queue (`nemo_runq_len`). Otherwise it is moved to the heap first.
* Instruction count: socket round trip 21,005 → 19,456 (−7.4%), pipe 14,886 → 14,821.
* Wall clock (HVF, 3 runs each alternating):

  | variant | pinned sock round trip | pinned pipe round trip | multi-pair pingpong |
  |---|---|---|---|
  | no core restriction | −4% | 0 | +4–7% |
  | only when the woken task had been running on that core | −4.5% | 0 | +5% |
  | and visible to idle cores | +2% | +2% | +4–8% |

* The gain was only 4% on a single pinned sock and a loss with multiple pairs. Not worth keeping one more piece of state outside the queue, so it was reverted.
* Found on the way:
  * Support's `try_to_wake_up` was recorded as taking its argument in an 8-byte slot.
  * The pass builds the callee frame according to the argument types, so `wake_flags` is at +60, not +64.
  * The current code reads only +48 and +56 correctly; if the third argument ever needs to be read, it must be read through a typed struct.

**4. LTP baseline scenario** (this section's kernel).

* The result is pass 1,966, fail 54, broken 24.
* The only differences from the run right after the real-time fix (`full-rtf`) are the acl tests that fluctuate with /tmp and `starvation`, which passed again.
* Restarts, RCU stalls, allocation errors, oops: 0.

**5. Comment cleanup.** `support.c`, `el0.c`, `Support.h`, `Kernel.swift` were cleaned up.

* Comments only above declarations, 7 lines or fewer.
* Comments inside function bodies were moved to the header only when they carried a reason; the write-ups of finished investigations (the ADR 014·017 history, blocks that sat above
  no declaration at all) were deleted. `support.c` went from 8,314 lines to 7,067.
* The hashes of `support.c.o`, `el0.c.o`, `boot.S.o` without debug info are the same as before the cleanup. The code did not change.

### P26. Against native again: use cases and trade-offs, 2026-10-20

The current kernel (`da382a6`) and native-LTO (high-resolution timer) were booted alternately, 3 times each, on 4 HVF cores. Values are medians,
ratios are nemoOS/native (lower is better for time, higher for throughput).

**1. Where nemoOS is ahead**

| | native | nemoOS | ratio |
|---|---|---|---|
| pipe round trip between cores (perf.py) | 12.6 µs | 2.75 µs | 0.22 |
| pingpong 1 pair / sockpong 1 pair | 10.6 / 11.1 µs | 2.17 / 3.70 µs | 0.20 / 0.33 |
| cross-core wake-up p50 / p99 | 8 / 19 µs | 2 / 9 µs | |
| wakelat 8 pairs p99, 4 pairs + 4 spinners p99 | 11, 8 µs | 3, 3 µs | |
| tpool 4/1/0, 16/4/0 throughput | 1.13, 1.25 M/s | 1.27, 1.38 M/s | 1.13, 1.10 |
| hackbench `-pipe` g=1 (process / thread) | 0.082 / 0.102 s | 0.048 / 0.051 s | 0.59 / 0.50 |
| per-thread create·terminate·reap (1,000 / 10,000 threads) | 28.8 / 22.3 µs | 10.1 / 7.6 µs | 0.35 / 0.34 |
| kernel stack of a blocked thread, KernelStack right after boot | 16 KB, 960 kB | 8 KB, 464 kB | 0.50, 0.48 |
| page fault (256 MB, per page) | 0.217 µs | 0.178 µs | 0.82 |
| SCHED_OTHER 1 ms period, 8 spinners max latency | 7.0 ms | 3.9 ms | |

**2. Where they are on par**

* Real-time (SCHED_FIFO 99) wake-up:
  * Under load, the mean is 0.1–0.3 µs longer than native (native 1.0–1.3 µs, nemoOS 1.2–1.6 µs).
  * p99.9 is at the same level (native 37–45 µs, nemoOS 36–53 µs), and the max is lower in several rows.
* hackbench `-pipe` g=4: 0.93x. tpool 4/4/0: 0.94x. getppid: 1.06x.
* Boot 1.64 vs 1.58 s. Host CPU time over 30 s idle 0.90 vs 0.85 s.
* LTP default scenario: identical results on the common tests (P22, P25).

**3. Where nemoOS trails**

| | native | nemoOS | ratio |
|---|---|---|---|
| pipe / socket round trip pinned to one core | 0.88 / 1.11 µs | 1.26 / 1.68 µs | 1.44 / 1.50 |
| pingpong 4 pairs / sockpong 4 pairs | 0.97 / 1.37 µs | 1.34 / 1.98 µs | 1.38 / 1.44 |
| hackbench socket g=4 / g=10 (process) | 0.174 / 0.463 s | 0.253 / 0.692 s | 1.45 / 1.49 |
| hackbench `-pipe` g=10 | 0.305 s | 0.337 s | 1.10 |
| read+write one pair (dd bs=1) | 180 ns | 210 ns | 1.16 |
| fork+wait / fork+exec | 181 / 305 µs | 224 / 371 µs | 1.24 / 1.22 |
| tmpfs write throughput | 8,797 MB/s | 5,357 MB/s | 0.61 |
| 1 ms-period tasks 4, 30 s host CPU (excluding boot) | 3.2–3.7 s | 3.6–4.0 s | about 1.1 |
| usable memory (MemAvailable) | 1,288 MB | 1,246 MB | −42 MB |

**4. Kernel instruction counts** (ktrace, TCG, per operation)

| operation | native | nemoOS | ratio | nemoOS's own share | frame·segment share |
|---|---|---|---|---|---|
| getppid | 296 | 564 | 1.90 | 66% | 0% |
| read+write | 925 | 1,731 | 1.87 | 46% | 0% |
| pipe round trip | 9,484 | 14,798 | 1.56 | 49% | 1% |
| sock round trip | 14,865 | 20,518 | 1.38 | 41% | 2.5% |
| 200 µs sleep | 7,323 | 12,314 | 1.68 | 47% | 7% |
| page fault | 578 | 1,343 | 2.32 | 7% | 0% |
| tmpfs 64 KB write | 82,160 | 129,346 | 1.57 | 7% | 4.9% |
| fork+exit+wait | 983,292 | 1,077,808 | 1.10 | 7% | 2.1% |

* They fall into two categories.
  * In switch- and syscall-heavy operations, nemoOS's own code (run queue, boundary, dispatch) is 41–66%.
  * In Linux-work-heavy operations (faults, tmpfs, fork) it is 7%, and the rest of the difference is the CPS call cost attached to Linux code
    (ADR 003).
* Instruction count does not always set the time. A page fault takes 2.32x the instructions for 0.82x the time. On HVF, fault time is
  dominated by stage-2 handling and memory 0-fill.
* tmpfs's frame·segment share (about 6,300 per write) is mostly deep chains crossing the 8 KB boundary taking
  and returning segments (`nemo_segment_take` 1,226, bridge 1,160, heap frames 2,751).

**5. Where it is used**

* **Work where cross-core messaging and hand-offs set the latency**: IPC between threads and processes, RPC proxies, actor runtimes, producers and
  worker thread pools. With spare cores available, wake-ups are 3–5x faster and tail latency 3–4x shorter.
* **Many short-lived threads**: servers with a thread per connection, fork-join, a thread per request. Create·reap is 3x cheaper, and
  the kernel stack of a blocked thread is half.
* **Soft real-time on a loaded multicore**: real-time wake-ups match native, and a fair task's max latency is half.
* **Where it does not fit**:
  * Throughput-bound work with all cores busy (socket hackbench 1.45–1.49x)
  * Ping-pong within one core (1.44–1.50x)
  * Single-threaded work with very frequent syscalls
  * File I/O throughput (tmpfs 0.61x)
  * Shells and builds with frequent fork (1.22x)
  * Devices with very little memory (42 MB static footprint)

**6. Representative benchmarks for validation**

* Scheduler latency: schbench, `perf bench sched messaging` (hackbench), `perf bench sched pipe`
* Real-time: cyclictest from rt-tests (the current cyclic is the same measurement)
* IPC: lat_pipe·lat_unix from lmbench, sockperf and netperf TCP_RR (loopback)
* Thread lifetime: will-it-scale's thread-creation family
* File I/O: fio (tmpfs)

**7. Improvement candidates** (in the order the data points to)

1. The switch path within one core: the scheduling total is about 2,100 higher per round trip than native (P25).
2. Segment churn in deep chains: keeping the segment attached until the chain returns to EL0 is about 5% on tmpfs writes.
3. The EL0 boundary: 66% of getppid is nemoOS's share, but the reducible share without changing the structure is small (P23).
4. CPS call cost: a constant of ADR 003. It stays unless the principle changes.

### P27. Any share left that a structural change can reduce, 2026-10-20

With the P26 kernel, ktrace was collected block by block (`KTRACE_ALL`), and instruction and entry counts were tallied per function. Linux functions are
those defined in `vmlinux.o`; the rest is nemoOS's code.

**1. Decomposition of the difference** (per operation, kernel instruction count, vs native)

| | pipe round trip | sock round trip | tmpfs 64 KB | page fault | getppid |
|---|---|---|---|---|---|
| total (native → nemoOS) | 9,535 → 15,411 | 15,089 → 21,298 | 84,162 → 130,648 | 838 → 1,251 | 292 → 563 |
| scheduling | +1,797 | +1,029 | 0 | 0 | 0 |
| EL0 boundary·dispatch | +2,134 | +1,935 | +300 | +23 | +271 |
| CPS (runtime + call cost of Linux code) | +1,943 | +3,241 | +46,105 | +385 | 0 |

* If scheduling·boundary were as cheap as native, the cap would be pipe 1.13x, sock 1.14x, getppid 1.00x.
* If the CPS cost were also gone, all would be 1.00x.
* For faults and tmpfs, the CPS cost is almost all of the difference.

**2. Structure of the CPS call cost**

* Regression over 489 functions: added instructions = 1.7 × entries + 28.9 × call sites (R² 0.75).
  * The cost attaches at every call site.
  * It does not attach to functions that make no calls (191) (−359).
  * So directly executing functions that cannot wait (an ADR 003 bypass) gains almost nothing.
* One native call becomes 2 entries in nemoOS: once into the callee, once back at the caller on return.
* Breakdown of one call site (`mod_memcg_lruvec_state`'s `__css_rstat_updated` call, an executed block):

  | step | instructions | reducible by structure? |
  |---|---|---|
  | entry on return and the `state` compare chain | about 7 | yes: split the function at each return point and store the next code address in the frame |
  | saving and restoring live values | about 8 | no: intrinsic to the model that the callee may wait |
  | stack headroom check | about 5 | partly: hoisted to once at function entry |
  | recording the child frame header and arguments | about 8 | partly: the handler is used only when waiting |
  | return jump (parent, handler read) | 3 | no |

  * Total about 31 (native about 10), matching the regression's +29.
  * The structurally reducible share is estimated at about 10–12 per call (estimate; must be confirmed with a prototype).

**3. Structure of scheduling** (pipe round trip)

* nemoOS 5,760, native 3,965.
* PSI is 1,322 vs 593. Not touched: a user-side decision.
* The rqop engine step is 1,469. It is the brokerage cost of calling Linux's class operations, clock, and PSI as continuations.
* PELT load tracking, present only in native, is about 800.

**4. Remaining structural-change candidates and expected gains**

| candidate | relation to the principle | expected |
|---|---|---|
| Pass call convention: split return points, hoist the headroom check, defer handler recording | ADR 003 kept, a major pass change (needs an ADR) | 10–12 per call: fault −10%, tmpfs −9%, sock −7%, pipe −6% |
| One scheduler: engine steps as native code in Support, the remaining Linux calls (clock, PSI) in one batch | only partly without a Linux change. ADR 026 option 2 is a kernel/sched patch | cap pipe −9.5%, realistically −5% |
| Return to EL0 directly at switch-in: without going through the event-loop dispatch | Support structural change | cap pipe −7%, realistically −3–4% |
| Segment retention: until the chain returns to EL0 | Support change | tmpfs −5% |

* Even with all four, about 1.35x remains for pipe, about 1.25x for sock, about 1.35x for tmpfs.
* What remains is the per-call save·restore of live values, PSI's CPS calls, and the entry code of Linux as transformed by CPS.
  It cannot be reduced within the principle (ADR 003) and the decision to keep PSI (ADR 034).
* The biggest candidate is the pass's call convention. It spans all of Linux's code and does not change the principle.

### P28. Experimental branch (model-wins-exp): shaving off even the small shares, 2026-10-21

Branch `model-wins-exp` (branched off model-wins `adf22f2`). Measurements on 4 HVF cores, booting the images alternately
and taking the median; instruction counts were measured with ktrace.

**0. Correction of the measurement tool**

* ktrace counted a block's length as "until the next branch". QEMU ends a block ahead of blocks with many `msr`s,
  and that was counted twice. Now the translated block size is read from QEMU's `in_asm` log (`f8aeac5`).
* Some of the P26–P27 numbers were overstated: getppid 581 → 478, pipe 14,756 → 13,616. The conclusions of the ratios are unchanged.

**1. What was committed**

| commit | change | result |
|---|---|---|
| `bda98ad` | indirect calls stack only the target's stamp size (previously: the largest among the same type, 1,744 B) | tmpfs −7%, sleep −3.9% (instructions) |
| `229e6c9`, `932c6ae` | the next task after a switch goes to the core's slot instead of the inbox, the slot on the inbox owner's list | no getppid·rw regression |
| `6aa545e` | the cores the queue's first task may run on, as one mask | instruction count reduced |
| `667a69b` | rqop tries and releases `rq->__lock` directly | pipe −2.0% (instructions) |
| `a9a3b56` | the Linux calls of idle entry·exit from a core-private block | sleep −8.2% (instructions) |
| `61c00eb`, `7a3aef5` | the `call_on_irq_stack` callback placed under the caller, entering the interrupt step directly | sleep −4.4% (instructions) |
| `6568cd0` | **the system call's chain on a stack segment instead of the vmalloc stack** | fork −14%, same-core pipe pair −16%, socket ping-pong −24%, hackbench −4–12%, tmpfs +8%; getppid +2% |
| `fb743c4` | queue take reads a cached value instead of CNTFRQ | — |
| `918afa8` | immediate form instead of `msr daif, xN` (not written when the value is unchanged) | register forms per round trip 17.2 → 9.7 (native 10.4), pinned pipe about −5% |
| `4f8c499` | the EL0 return does not reload the FP state already in registers | FPSR·FPCR writes and q loads same as native; wall clock within noise |
| `d20b011` | weight and counter conversion by multiplication instead of division | divisions per round trip 21.7 → 11.4 (native 1.4); wall clock within noise |

**2. Cost of the vmalloc stack** (the basis of `6568cd0`)

* After `bda98ad`, fork was +9% on HVF although the instruction count was the same (906k vs 910k).
  * In samples (hvf_profile), `unmap_page_range` went 11% → 19%, and inside it the instructions writing to the frame piled up.
  * Cause: as indirect-call frames shrank, the child exit chain no longer spilled into the `.bss` segment and stayed on the task stack.
* The task stack is a 4 KB page of vmalloc (arm64 forces `VMAP_STACK`).
  The segment pool lies inside the image's block mapping.
* Running all system call chains on segments took fork 89 → 74 µs and pipe 2.84 → 2.55 µs.
* User-space experiments (VA/PA aliasing, 4 KB vs huge pages) could not isolate the cause.
* Implementation:
  * One trap segment per core. Taking and returning costs two ordinary accesses.
  * Behind it is the per-core cache. 4 reserves for interrupts are kept, and the depot is refilled only while the lock is free.
  * If nothing is left, the task stack is used.
  * A task that dies inside the chain returns its segments through the return frames.
* With no reserve, when every trap used a segment, a blocked system call held all 256 of the pool and hackbench pipe was +4–12%.
  Raising it to 1,024 changed nothing.

**3. Cost of instructions on HVF** (measured inside the kernel, ps)

| instruction | cost |
|---|---|
| `mrs` (MPIDR, TPIDR, SP_EL0, CNTVCT, DAIF, TTBR0), `msr sp_el0/tpidr_el0` | about 0 (hidden in the pipeline) |
| `msr daifset/daifclr #imm` | 800–3,100 |
| `msr daif, xN` | 4,700–9,300 |
| `msr fpcr`, `msr fpsr` | 2,800–3,000 |
| `mrs cntfrq_el0` | 3,500 |
| `isb` | 8,400–11,900 |
| `dmb ish` | 400 |

* Linux's counter reads come with an `isb`, costing about 12 ns. nemoOS's counter reads, 13 per round trip, have no `isb` and are cheap.

**4. Tried and reverted**

* **Cache-hot check on stealing from an idle core** (like newidle's `can_migrate_task`).
  * Cross-core ping-pong 1.96 µs → 987 µs, fork 223 → 873 µs: worse.
  * The woken task waits in the busy core's queue until the tick.
  * The idle core taking it right away is why this model wins on latency.
* **Wake-up's default core set to the previous core instead of the waking core.**
  * hackbench's cross-core migrations at g4 were 14x native, and the source was mostly this default
    (at g10, the breakdown was about 21,000, 8,000, 4,000 for the waking core, a preemptable core, and steal).
  * But changing it made hackbench g4 worse, 0.23 → 0.50 s.

**5. Standing vs native** (EXP16, HVF; LTP ran at the same time)

| | nemoOS | native |
|---|---|---|
| cross-core pipe round trip | 2.2 µs | 11.2 µs |
| wake-up latency p99 | 3 µs | 17 µs |
| thread lifetime | 3.4 µs | 21.9 µs |
| page fault | 0.33 µs | 0.41 µs |
| same-core pipe / sock | 1.18 / 1.66 µs | 0.96 / 1.27 µs |
| hackbench sock g10 | 0.84 s | 0.52 s |
| 1-byte read+write | 233 ns | 191 ns |

* The hackbench gap is the CPS call cost of the socket code (`unix_stream_*`, `kfree`, `sock_wfree` at 2–3x).
  * On HVF, spinlock contention is small (nemoOS 0.8%, native 1.9%).
  * The large spin seen on TCG (13.5M vs 0.85M) is inflated by the round-robin vCPU scheduling stalling the lock holder.
* Per-function instruction comparisons are blurred by inlining differences. Example: nemoOS's `__arm64_sys_read` contains `ksys_read`.
* LTP default scenario (the `6568cd0` image, vs model-wins): pass 1,966 → 1,968, broken 24 → 22, fail 54 → 54.
  No new failures.

### P29. Linux hooks the replaced switch missed, 2026-10-21

Once in about 6 full LTP runs, in `perf_event_open01`, at `kernel/events/core.c:300` and `:2527`
the `WARN_ON_ONCE` fired (the test passed). Tracing the cause showed that, with nemoOS replacing `context_switch`,
it was missing the four hooks inside it.

| hook | symptom when missing | check (competitor pinned to the same CPU, HVF) | before fix | after fix | native |
|---|---|---|---|---|---|
| `perf_event_task_sched_out/_in` | the task's perf context stays on the CPU it left | compare own task-clock with CPU time over 2 s | 500 of 500 ms (CPU 197) | 195 (CPU 196) | — |
| `rseq_preempt` | a preempted rseq critical section is not aborted | abort count over 2 s | 1 | 250 | 250 |
| `membarrier_switch_mm` | `rq->membarrier_state` not updated, so GLOBAL_EXPEDITED skips that CPU | registered process running on CPU 2, 10,000 calls | IPI 0 | IPI 10,000 | — |
| `blk_plug_invalidate_ts` | the timestamp cached in the plug outlives the time the CPU was away | — | — | — | — |

* The inline set (rseq, membarrier, plug) is handled in `nemo_rq_*_switched`, where the switch records other per-task state.
* perf's two functions are called in the rqop step after PSI. That step runs only while the static key `perf_sched_events` is enabled.
* Cost: pinned-core pipe round trip 13,426 → 13,494 instructions.
* What remains is `switch_mm_cid` (`SCHED_MM_CID=y`).
  * It is sched.h's big inline managing the `mm_cid` that rseq shows userspace.
  * Without it, that value can be wrong. Not measured yet.
* LTP did not catch this class of defect. The perf and membarrier tests only look at return values.

### P30. Pass call-convention prototype: split return points, 2026-10-21

Follow-up on P27's pick of the largest structurally reducible share. The entry check on return and the `state` branch were removed.
Left on branch `exp-split-resume`; not adopted.

* **Method.**
  * The function is duplicated whole for each state k. A copy's entry checks only whether the state's base ID is k, and,
    after reloading the slot, goes straight to k's continuation. Other states `musttail` into the original function.
  * Blocks unreachable from k's continuation are deleted.
  * k's call sites write the copy into the handler together with the state.
  * This way, heap retries and handlers left over from earlier calls also continue exactly into the original function.
* **Code generation is as intended.** Example: `anon_pipe_read.resume13` goes straight to the real work after 4 entry checks.
* **Results** (vs the shim kernel, ktrace instruction counts, 3 HVF boots):

  | cap (instructions) | split states | kernel text | pipe | sock | tmpfs | HVF wall clock |
  |---|---|---|---|---|---|---|
  | 32 | 31,759 / 139,484 | +6% | −0.3% | −1.7% | −0.2% | no change |
  | 128 | 89,181 / 139,484 | +46% | −0.1% | −1.7% | −1.0% | no change |

* **Reason.**
  * Hot continuations are large. The over-cap ones average 240 (cap 32) · 423 (cap 128) instructions.
    so they are not split. In a pipe round trip, only about 10 took a split entry.
  * Even splitting everything saves only about 6 instructions per return (about 100 per round trip → about 4% of instructions).
  * In these experiments, the instruction count was almost unrelated to HVF time.
    * Divisions 21.7 → 11.4 per round trip, double FP load removal: neither changed the time.
    * What did set the time was serializing instructions (`msr daif`, `isb`) and memory stalls (the vmalloc stack).
* **Conclusion.** The remaining gain in the pass's call convention cannot be had without growing the code size a lot, and
  does not show up in wall clock. The source of the remaining gap is P28 §5 (CPS cost of the socket code, the scheduler path).

### P31. Real-use milestone, step 1: real applications, 2026-10-25

The user set "real-use level" as the milestone. The five steps are done in order:
real applications → long runs and stress → boundary-semantics review → lifting the 4-core limit and easing security.

* **Environment.**
  * Debian trixie image `build/debian-apps.img` (`scripts/image/build_debian_apps.sh`, not committed to git). Uses glibc and systemd.
  * HVF, 4 cores, 2 GB. Kernels: the shim image (EXP28) and native.
  * Both kernels were booted alternately, 3 times each; the table values are medians (`scripts/run/run_apps_bench.sh`, `tools/bench/apps/appsum.py`).
* **Results** (ratios are nemoOS/native; higher is better for throughput, lower for time):

  | item | native | nemoOS | ratio |
  |---|---|---|---|
  | nginx 512 B, keep-alive (wrk) | 450,820 req/s | 414,362 | 0.92 |
  | nginx 64 KB | 204,757 req/s | 221,337 | 1.08 |
  | nginx 64 KB p99 | 20.1 ms | 3.8 ms | 0.19 |
  | nginx new connection per request (ab) | 70,625 req/s | 65,157 | 0.92 |
  | redis 1 connection SET / GET | 43,057 / 50,063 | 129,618 / 134,409 | 3.01 / 2.68 |
  | redis 50 connections SET / GET | 394,477 / 390,625 | 300,752 / 300,300 | 0.76 / 0.77 |
  | pgbench TPC-B, 8 clients | 22,308 tps | 24,214 | 1.09 |
  | pgbench select | 303,149 tps | 279,118 | 0.92 |
  | SQLite insert 200,000 + select | 0.166 s | 0.192 s | 1.15 |
  | sysbench threads, 64 threads | 2,641 ev/s | 9,747 | 3.69 |
  | sysbench mutex | 0.131 s | 0.131 s | 1.00 |
  | sysbench fileio rndrw, ext4 | 34,441 ops/s | 19,950 | 0.58 |
  | kernel build tinyconfig, gcc -j4 | 22.5 s | 22.9 s | 1.02 |

* **Reading.**
  * Where nemoOS wins is per-connection round-trip latency, thread wake-up, and tail latency.
    redis 1 connection 3x, sysbench threads 3.7x, nginx 64 KB's p99 is 1/5.
  * Where it loses is throughput. redis 50 connections 0.76, 512 B requests 0.92, select 0.92.
  * File I/O at 0.58 is the largest gap.
  * Compiling and PostgreSQL writes are on par with native.
* **Breakdown of the file I/O gap (0.58).**
  * Measured separately with a load on an Alpine guest: random 16 KB reads·writes at 3:2 on ext4, fsync every 100 (`ktrace_guest.py fileio`).
  * Throughput was native 85,000 ops/s, nemoOS 62,000 (0.73).
  * Kernel instructions per operation: 11,378 vs 16,142 (1.42x).
  * Of the 4,764 difference, nemoOS's own code accounts for 1,348.
    The rest is spread across the CPS-transformed Linux page cache, ext4, block layer, and virtio functions at 30–100% each.
  * The cause is P27's per-call-site cost. Not a single defect.
  * The difference between sysbench's 0.58 and this 0.73 comes from fsync waits (the jbd2 kernel thread and completion interrupts).
  * hvf_profile hangs when a disk is attached, because the QEMU monitor does not answer register reads. Native is the same. So this load was measured with ktrace only.
* **Found along the way.**
  * The Linux tree contains nemoOS changes that are not upstream.
    * `arch/arm64/kernel/setup.c`'s `NEMOTRACE` output and `nemo_scan_ok`
    * the top-level `Makefile`'s `KBUILD_CFLAGS += -fno-discard-value-names` (clang-only, so gcc builds fail)
  * The tree was imported in one shot without history, so the full extent is known only by diffing against upstream 6.18.40. Covered in step 3.

### P32. Real-world milestone stages 2·3: stress tests and boundary-semantics check, 2026-10-25

**Stage 2: stress and soak**(`tools/bench/apps/stress.sh`, `soak.sh`)

* Ran the stress test 3 times. Each run was as follows.
  * Allocated memory until it ran out, invoking the OOM killer repeatedly. Each allocating process ran in its own systemd unit.
  * Spawned and killed 4,000 processes.
  * Created and released 4,000 blocked threads.
  * Checked throughout whether redis still responded.
* nemoOS results: OOM 27 times, 4,079 processes, 4,001 threads, all normal. redis responded the whole time and nemoOS errors were 0. MemAvailable went 1.88 → 1.89 GB; kernel stacks stayed constant at 696 KB.
* native stalled at the process stage.
  * systemd's TasksMax is 15% of threads-max, and threads-max is set by the stack size.
  * Hence the caps differ: native (16 KB stack) 2,414, nemoOS (8 KB) 4,829.
  * Both kernels stop exactly at the cap with EAGAIN. Confirmed by forking repeatedly in Python (pids.events `max 1`).
* The 24-hour continuous run (alternating appbench and stress) started at 2026-10-25 19:06 with the EXP28 image.
  * Through round 4 (13 min): 0 errors, memory steady.
  * It stalled in round 5. The cause was the test environment.
    * nginx access.log had grown to 2.5 GB, filling the root filesystem to 99% (86 MB left).
    * redis, on receiving SIGTERM, failed its pre-exit save with ENOSPC and refused to exit ("Error trying to save the DB, can't exit").
    * Debian's unit has `TimeoutStopSec=0`, so `systemctl stop redis-server` waited 16 hours.
  * Meanwhile the kernel was alive. The console responded and dmesg showed no nemoOS errors. redis also did its periodic save at 21:30.
  * Why the output appeared to stop at 13 min: soak.sh's grep and sed were holding output in their buffers.
  * Fixes:
    * real_apps.sh truncates access.log whenever it stops nginx.
    * soak.sh now prints line by line and records disk usage each round.
  * The run was restarted.

**Stage 3: semantics check of the paths nemoOS replaces**

On the paths nemoOS replaces — `context_switch`·`__switch_to`·EL0 entry and return·idle — each thing Linux does there was checked one by one.
LTP caught none of the defects below.

| Item | Where Linux does it | nemoOS before the fix | Test | Result |
|---|---|---|---|---|
| perf task context, rseq, membarrier, mm_cid | prepare/finish_task_switch, context_switch | none | P29 | fixed in the shim |
| hardware breakpoints, SSBS, cntkctl, POE, GCS, MTE, SCTLR, TPIDRRO, dsb ish | `__switch_to` | none | read a counter next to a PR_SET_TSC task 20 times: 1,752 ns → 129 ns (native 103) | added to the shim |
| ptrace watchpoints | perf events | worked via the perf fix | SIGTRAP stop | normal both before and after the fix |
| single step (MDSCR_EL1.SS) | ret_to_user, kernel_entry | none | 1 → 1,810 (native 1,810) | handled in `nemo_el0_leave`, `nemo_el0_trap` |
| user register scrubbing | kernel_entry `clear_gp_regs` | none | — | x2~x29 zeroed on EL0 entry |
| idle time, idle tick | do_idle | only calls `ct_idle_*` | /proc/stat idle: 1,602 ticks in 4 s (native 1,601) | no difference (NO_HZ_IDLE is off in this config) |
| PSTATE.DIT | kernel_entry | none | a module reading the DIT value while handling a /proc read: 0 → 1 (native 1) | first instruction on EL0 entry left as nop, with Linux's alternatives entry patched onto it. On ARM64_HAS_DIT CPUs Linux rewrites it to `msr DIT, #1` |
| MTE, PAC, SSBD, KPTI | entry.S | none | — | irrelevant on this hardware/config (absent on Apple M, mitigations=off) |

* The pieces of `__switch_to` that `process.c` keeps static (ssbs, cntkctl, POE, GCS) were moved to the shim as Linux code, verbatim.
  Where Linux reads `current` was changed to `prev`. nemoOS separates putting a task on a core from running Linux as that task.

### P33. Linux tree audit, 2026-10-26

**Tree audit**

* nemoOS changes already present in the first commit (Makefile):
  * HOSTCC/HOSTCXX wrapped in ccache, whitespace cleanup
  * `-fpass-plugin=/home/Potatoery/…/NemoCPSPass.so` (removed in the later d90b123ab and 25b91632b)
  * `-fno-discard-value-names`
* Added by later commits: in `arch/arm64/kernel/setup.c`, `setup_machine_fdt`, 3 lines of NEMOTRACE `pr_info` (933d1204a "NEEDED FIX? NEED TO CHECK").
* Action taken: the two files were reverted to the content of b0f70212b (d765c5125). The committed tree now differs from b0f70212b in 0 files.
  The remaining change is the single `scripts/linux-patches/0001` (THREAD_SHIFT) that the build applies.
* The pass uses value names only in diagnostic output and in the names of new values (`.remat`, `.reload`, etc.). Removing `-fno-discard-value-names` therefore does not change the transformation result.

**Full LTP (default scenario, HVF, 4 cores)**

| Image | What changed | Result | vs full-exp28 |
|---|---|---|---|
| vEXP32 | tree restored | 2,549: pass 1,969, conf 482, fail 53, brok 22, warn 23 | 5 acl brok → pass (depends on /tmp ENOSPC), otherwise identical |
| vEXP33 | + PSTATE.DIT | identical to vEXP32 test by test | — |

* Both runs had 0 Oops, BUG, WARNING, RCU stalls.
* The 24-hour continuous run was restarted with vEXP33 (`apps-soak2-nemo-1`).

### P34. Lost wake-up found by the continuous run, and context-switch counts, 2026-10-26

**Symptom**: in round 23 of the vEXP33 continuous run (82 min after start), pgbench did not finish for over 40 min (`-T 20`).

* postgres backend 1908 was "idle in transaction" (ClientRead). The last query was `INSERT INTO pgbench_history`, finished 3 ms after pgbench started.
* The other 7 backends were waiting on 1908's row lock.
* All 4 pgbench threads were in ppoll waiting for POLLIN on their 2 sockets each.
* Duplicated pgbench's fd 3 (the connection to 1908) with pidfd_getfd to check.
  * FIONREAD was 22 bytes. Exactly the size of the INSERT response (CommandComplete 16 + ReadyForQuery 6).
  * poll returned POLLIN immediately.
* But thread 1905, waiting on that fd, had been asleep since the start. libpq's receive buffer still held the previous response (`UPDATE 1`).
* Waking it with STOP/CONT, pgbench read the response and exited normally. The data had arrived but the wake-up was lost.
* The queue values from `ss` cannot be trusted. In this config UNIX_DIAG is off, so they always show 0.

**Cause**: `nemo_wake_task` (nemoOS's `try_to_wake_up`) read `->__state` without a barrier.

* Linux's `try_to_wake_up` puts `smp_mb__after_spinlock` before reading the state. This orders the waker's CONDITION=1 (for poll, `pwq->triggered = 1`) before the state read.
* This pairs with the sleeper's `set_current_state` barrier.
* Without the barrier, ARM's store buffer makes the following possible.
  * Waker: reads state 0 (awake) while triggered=1 is not yet visible, and does nothing.
  * Sleeper: stores state 1, reads triggered=0 after the barrier, and sleeps.
* Fix: a seq_cst barrier before reading the state.

**Reproduction test** (`tools/bench/apps/pollwake.c`): thread pairs exchange 1 byte over a socketpair, polling before each receive.

| Image | Duration | Result |
|---|---|---|
| vEXP33 (pre-fix) | 16 pairs, 30 min | no hang (threads outnumber CPUs, so they hardly sleep) |
| vEXP33 (pre-fix) | 2 pairs·4 pairs, 11 min | in round 12 (4 pairs), pair 0 hung with 1 byte in the queue |
| vEXP35 (post-fix) | 2 pairs·4 pairs, 60 min (30 min × 2 boots) | all 60 rounds hang-free |

* The barrier's cost is not visible. Exchanges per minute, 2-pair basis: 43.1M pre-fix, 44.7M and 52.9M post-fix.

**Context-switch count**: in the same investigation, `/proc/<pid>/sched`'s nr_switches was seen to be 0.

* nemoOS, while replacing `__schedule`, missed `++*switch_count` (the task's nvcsw/nivcsw). rq->nr_switches (`/proc/stat` ctxt) was being counted.
* Fix: at the same place (`nemo_rq_out_switched`, `nemo_rq_in_switched`), increment the departing task's counter. schedule calls made to sleep count as nvcsw; preemption·yield as nivcsw.

| getrusage | vEXP33 | vEXP35 | native |
|---|---|---|---|
| sleep 1 ms × 200: nvcsw / nivcsw | 0 / 0 | 200 / 2 | 200 / 3 |
| 2 busy processes on 1 core, 1.5 s: nvcsw / nivcsw | 0 / 0 | 0 / 190 | 0 / 189 |

**Full LTP (vEXP35, both fixes included)**: of 2,549, only 5 acl tests differ from vEXP33 (pass → brok).

* The reason is the same as in full-exp28. Creating a test device file in /tmp hit ENOSPC (`Failed to create test_dev.img: ENOSPC`).
* Oops, BUG, WARNING: 0.
* The 24-hour continuous run was restarted with vEXP35 (`apps-soak3-nemo-1`).

### P35. Frame overwrite in the continuous run: an interrupt overwrote a run-queue op, 2026-10-30

**Symptom**: even after fixing the lost wake-up (vEXP35), the 24-hour continuous run ended in a kernel panic. Five times, including the diagnostic builds.

| Run | Image | Time stalled | Location |
|---|---|---|---|
| soak3 | vEXP35 | 19.6 h, round 326 | read 0x1ffffffff from an overwritten `wait_for_common_io` frame, right after a freezer.c:97 warning |
| soakd | vDIAG37 | 7.2 h | EL1 user-access faults nested past the limit |
| soake | vDIAG41 | 23.3 h | `nemo_runq_note_top`: the task field of the group queue's first frame was 0x39 |
| soakf | vDIAG41 | 10.2 h | `nemo_runq_note_top`: the same field was 0x27 |
| soakg | vDIAG42 | 13.0 h | `schedule_timeout` returned into a `wait_for_common_io` frame whose handler was a struct page pointer |

* All of them happened right after the redis 50-connection test, in the phase of starting and initializing postgres, on the core where a postgres process was running.
* soak3 and soakg are the same location. In the trap segment, the `wait_for_common_io` frame is at 0x1630 and its child `schedule_timeout` at 0x1540. When this chain was resumed, 0x1630 had already been overwritten.
* In soak3, what overwrote that location was **another syscall of the same task (54530)**. The frame of `read(signalfd)` → `signalfd_read_iter` → `dequeue_signal` → `__dequeue_signal` was at 0x1630.
  * A single-threaded task cannot be in another syscall while asleep in fsync.
  * Therefore fsync's sleeping continuation was concluded to have been **enqueued twice**. One enqueue returned normally and finished fsync; the task went back to EL0 and started the next syscall in the same segment. The late second enqueue read that segment as the old frame.

**Cause**: `nemo_rqop_finish` re-enabled interrupts and cleared `rqop_busy` before reading the op frame's fields.

* The PSI_WAKE op and the SWITCH_IN op started from idle are both placed in **the single slot at the top of that core's idle task stack** (`nemo_rqop_start`).
* When an interrupt chain wakes a task, `nemo_wake_runnable` checks whether `rqop_busy` is 0 and starts a PSI_WAKE op. This op is also placed in the same slot.
* So if an interrupt arrives before the finishing op reads its fields, the following sequence happens.
  1. The interrupt's op overwrites this op.
  2. The interrupt's op runs to completion and enqueues its own continuation.
  3. Back in the original op, the overwritten `op->op` (PSI_WAKE) and `op->resume` are read, and the same continuation is enqueued **once more**.
  4. The original op's continuation (the woken task, or the switch-in target) disappears.
* Disassembly confirmed the order: `msr daif` (interrupts on) → `str wzr` (busy cleared) → six loads of op fields. The same in every build that had the defect.
* A disk I/O completion interrupt waking a postgres asleep in fsync is exactly this path. Hence it only happened in the postgres initialization phase (createdb, pgbench -i's fsync).
* `nemo_rqop_start` was already guarding against the same hazard: it masks interrupts before placing the op. Only the finishing side was missing it.

**Fix**: `nemo_rqop_finish` reads all the op's fields with interrupts masked, and frees the op if it is a heap op. Then it clears busy and re-enables interrupts.

**Verification**: the danger window was deliberately widened for comparison. When finishing an op in the idle slot, interrupts are enabled and then about 1 µs is waited.

| Image | What changed | Result |
|---|---|---|
| vPROOF1 | pre-fix order, wait, then compare fields against the initial values | already overwritten during boot: 8 of the first 7,983, about 1.6% of the ops watched afterwards. Both SWITCH_IN overwritten by PSI_WAKE (0→5) and PSI_WAKE by PSI_WAKE (5→5) |
| vREPRO1 | pre-fix order, only wait | hung during boot: no output for 100 s with CPU at 390%. Consistent with a lost continuation |
| vFIX1D | post-fix order, same wait after enabling interrupts | 126 rounds (24 min) of starting and initializing postgres, nothing abnormal |

**On the diagnostics**: the two diagnostic builds since vDIAG43 each finished 24 h without a crash (382 and 380 rounds). The diagnostics watched only enqueue and dequeue, and this defect arises at the end of an op whose frame is outside the queue. So they did not catch it.

**Full LTP (vFIX1, fixed build without diagnostics)**: of 2,549, only 6 acl tests differ from vEXP35.

* 5 are brok → pass, 1 is pass → brok. Either way the reason for brok is the same as in P34 (`Failed to create test_dev.img: ENOSPC`).
* Oops, BUG, WARNING: 0.
* The 24-hour continuous run was restarted on two machines with vFIX1 (`apps-soaks-nemo-1`, `apps-soakt-nemo-1`).

**24-hour continuous run (vFIX1)**: both machines ran to completion.

| Run | Uptime | Rounds | Errors | Oops·BUG·WARNING | MemAvailable first round → last | Slab |
|---|---|---|---|---|---|---|
| soaks | 86,488 s | 384 | 0 | 0 | 1,869,584 → 1,854,028 kB | 29,880 → 33,864 kB |
| soakt | 86,414 s | 388 | 0 | 0 | 1,879,504 → 1,873,408 kB | 33,708 → 36,564 kB |

* The redis 50-connection throughput averaged 260,779 and 255,599 rps respectively.

### P36. Stage 5: 8 cores, more than 3 GB of memory, mitigations on, 2026-11-01

**8 cores**: the three places that derived the core number as `MPIDR Aff0 & 3` (boot-time primary-core detection, secondary-core stacks, frame-cache asm) now use `Aff0`. `kernel_stacks` holds `MAX_CORES` entries. Previously, in a `CORES=8` build, cores 4–7 shared the stacks and caches of cores 0–3.

* Cores beyond `MAX_CORES` are already rejected by `cpu_boot` (`CPU4: failed to boot: -22`, confirmed by booting a 4-core build with `-smp 6`). On spin-table boards, once boot completes all cores are released from `.Lsecondary_wait`, so such a core is stopped before it grabs a stack.
* Only `Aff0` is used for the core number. On CPUs that split clusters by `Aff1` (big.LITTLE etc.), the cores of the two clusters collide. On virt, `Aff1` is 0.

**Defect: no boot with 3 GB of RAM or more**: nemoOS's UART alias sat in L1 slot 2 of `swapper_pg_dir`. At VA_BITS 39 this slot is the linear map of the RAM 2–3 GB range. With 3 GB or more of RAM the two share the slot, and the kernel stalled in `start_kernel` without printing anything. The slot was moved to the last slot of the linear map (slot 255). Linux only uses this slot once RAM exceeds 255 GB.

| Guest memory | Before | After |
|---|---|---|
| 2 GB | boots | boots |
| 3 GB | stalled in `start_kernel` | boots |
| 4 GB | hang | boots |
| 8 GB | — | boots |

**kirk dying on 8 cores**: at 8 cores·2 GB, both kernels end the run with kirk killed by the OOM killer in `oom01`.

* The process writing memory after the test child dies is one that LTP put OOM protection (-1000) on. So the only thing left that can be killed is kirk.
* Lowering kirk to -999 changes nothing. So the harness got a `MEM` knob and 8 cores are run with 4 GB.
* At 4 GB too, the same happened in `oom01`–`05` (native: 01, nemoOS: 04) and `memcg_stress` (nemoOS; with 4 cores it was native). The comparison excluded these tests from both kernels equally.

**8-core LTP (4 GB, HVF), compared with native**:

| Range | Tests both kernels ran | Tests with differing results |
|---|---|---|
| syscalls – early controllers | 1,942 | one `accept03` (nemoOS pass, native skip). The 4-core nemoOS run has also printed skip on the console once, so this is judged to vary from run to run |
| controllers – watchqueue | 608 | none. The cpuhotplug02–07 tests that only nemoOS ran were pass 4, conf 2 |

* native panics in `cpuhotplug02` with a BUG in `cpu_die` (HVF's PSCI CPU_OFF returns; already recorded). So native excluded cpuhotplug.
* nemoOS had 0 Oops, BUG, WARNING.
* For the earlier ranges, kirk failed to leave a JSON at the end, so they were compared by the per-test status printed on the console.

**4-core regression (UART slot and core-number fix, `full-mem1`)**: of 2,549, only one test differs from `full-fix1`: `acl_user_obj01` (fail → pass). 0 errors.

**Boot with mitigations enabled**: the result of booting native on HVF (Apple M, implementer 0x61) without `mitigations=off`.

| Item | Result | What entry.S needs |
|---|---|---|
| meltdown | Not affected | no KPTI trampoline |
| spectre_v2 | Mitigation: CSV2, but not BHB | BHB is detected but no means (ClearBHB, loop targets, firmware) exists. `VBAR_EL1` is not changed |
| spec_store_bypass | Vulnerable | neither SSBS nor firmware is present. no `apply_ssbd` |
| spectre_v1 | `__user` pointer sanitization | it is C code |

* Booting nemoOS with the same arguments, the 19 entries of `/sys/devices/system/cpu/vulnerabilities` differ from native by not a single line.
* Full LTP (4 cores, mitigations on) vs `full-mem1`: only 2 acl tests changed, pass → fail. The reason is the same as in P34 (`test_dev.img: ENOSPC`). 0 errors, and the run time went from 7,668 s to 7,761 s.
* Therefore on HVF, even with mitigations on, nemoOS's vector has nothing extra to do. ADR 009's "BHB rewrites `VBAR_EL1`" only happens on CPUs that have a BHB mechanism.
* The harness default remains `mitigations=off`. With `MITIGATIONS=` (empty) it boots with Linux's default.

### P37. Stage 5: entry.S's mitigations in the nemoOS vector, 2026-11-01

The last row of the P32 table ("MTE, PAC, SSBD, KPTI: irrelevant on this hardware/config") held only on HVF, with `mitigations=off`. The 4 mitigations Linux performs in `entry.S` were put into the nemoOS vector. What Linux picks per CPU is followed as is.

| Mitigation | Where Linux does it | Where nemoOS does it |
|---|---|---|
| Spectre-BHB | the loop in `tramp_ventry`/`__bp_harden_el1_vectors`, `clearbhb`, firmware call | the pass rewrites Linux C's `msr vbar_el1` into a call to `nemo_vbar_el1_write`. Support installs the nemoOS table (`nemo_bhb_vectors`) of the slot Linux chose |
| KPTI | `tramp_vectors`, `tramp_exit` | `linker.ld` places the nemoOS trampoline at the very start of `__entry_tramp_text_start`. Linux maps it at `TRAMP_VALIAS` and `this_cpu_vector` points at that table. The EL0 return exits through the trampoline under the `ARM64_UNMAP_KERNEL_AT_EL0` alternative |
| SSBD firmware call | `apply_ssbd` | in `nemo_el0_trap`, `nemo_el0_leave` via the shim's `nemo_el0_entry_work`/`exit_work` |
| MTE async tag fault | `check_mte_async_tcf`, `clear_mte_async_tcf` | same as above |

* The table and trampoline are assembled in `tools/linux-shim/nemo-vectors.S` with Linux's macros, from the instructions kbuild recorded in `entry.o` (`cps_lto_ld.sh`). So Linux's alternatives patch in the loop count and the firmware conduit just as in `entry.S`. That the loop count was changed to 24 on A76 was confirmed in memory.
* What `entry.S` keeps as local macros (`tramp_map_kernel`, `apply_ssbd`, `check_mte_async_tcf`) was moved to the shim as Linux code, verbatim.

**Two defects found**

* **Hang in `start_kernel` on CPUs after Cortex-A76.** In this tree (6.18.40), `spectre_bhb_enable_mitigation` uses `mitigations=off` and `nospectre_bhb` only in messages. On CPUs with a BHB mechanism it always writes Linux's table to `VBAR_EL1`. native also prints "disabled by command-line option" and the result is "CSV2, BHB". `this_cpu_set_vectors` is static and inlined at compile time, so there is no function to split by name. Therefore the pass finds it by instruction (3 places).
* **No output at all with `-cpu max`.** With FEAT_S1PIE, permissions come from the index built from PTE bits 54/53/51/6. The hand-written UART alias descriptor lacked `PTE_WRITE` (bit 51), so the moment `__cpu_setup` enabled PIE it became read-only. The descriptor is generated by nemo-offsets from Linux's definitions.
* Previously, even with `kpti=1`, nemoOS returned to EL0 with the kernel still mapped. The isolation was silently off.

**Tests**

| Environment | Result |
|---|---|
| A76 (TCG), boot | "CSV2, BHB". EL0 exceptions enter at `nemo_bhb_vectors`+0x400 |
| A76 (TCG), `kpti=1` | EL0 exceptions enter at `TRAMP_VALIAS`+0x400 |
| A72 + TF-A v2.12.0 (SMC conduit) | boot, 2 cores. "Branch predictor hardening, BHB", SSB Not affected. Same as native |
| `-cpu max` (MTE, PIE) | boots. A program triggering an async tag fault gets SIGSEGV (rc=139), same as native |
| HVF 4-core full LTP, default mitigations (`full-vec2`) | of 2,549, only 3 differ from P36's `full-mitig` (acl, varying with /tmp ENOSPC). 0 errors, 7,888 s |
| HVF 4-core full LTP, `kpti=1` (`full-kpti2`) | only one differs from `full-vec2`: `acl_other01`. 0 errors, 7,822 s |
| A76 (TCG) syscalls, compared with native | all 1,526 results identical (pass 1,288, conf 203, fail 26, brok 9). 0 errors. 3,366 s → 3,499 s |

* TF-A was built from the official v2.12.0 sources in `build/tf-a` with `PLAT=qemu DYNAMIC_WORKAROUND_CVE_2018_3639=1`. Not committed to git.

**Paths not tested**

* BHB's firmware slot and the `clearbhb` slot: no QEMU CPU makes Linux choose them.
* SSBD's per-entry/exit firmware call: A76 is the only CPU TF-A supports dynamically, and QEMU's A76 has SSBS, so Linux uses the hardware path.
* Both are assembled verbatim from Linux's sequence, but have never been executed.

**Other**

* The harness default is Linux's default mitigations (since P36, `a1f3f4d`). `MITIGATIONS=mitigations=off` compares against older runs.
* `build_ltp_modules.sh` uses the LLVM clang that the plugin links against, the ld.lld of the same major version, and gmake. `~/.zshenv` put the Swift toolchain at the front of PATH and was picking up the clang that rejects plugins.

### P38. Stage 5: removal of QEMU-era code, core number as Linux's CPU number, 2026-11-01

**QEMU-era code removal (`bffafdb`, 299 lines deleted)**

* Things nobody called anymore: `jump_to_el0`, `jump_to_runaway_el0` and their user stack, `flush_tlb_all`, `flush_cache_range`, `flush_icache_all`, fixed 54/62.5 MHz counter frequency, `trigger_svc`, the queue's `count` field, `user_task_terminated`, `raw_byte_copy`.
* Test: the 1,526 HVF syscall results are all identical to `full-vec2`. A76 (TCG) 9/9 pass.

**Core number (`d3e242b`)**

* Previously, per-core queues and the frame cache were selected by MPIDR's Aff0. DynamIQ cores (Cortex-A55, post-A76, Neoverse) put the core number in Aff1 and leave Aff0 at 0. QEMU virt + GICv3 also has Aff1=1 from CPU 16 on. Such cores collide on the same number.
* Now the core number is the number Linux assigned to that CPU. nemoOS's per-CPU variable `nemo_core_index` is read from `TPIDR_EL1` (the way Linux reads its own per-CPU data). The boot CPU is the template's 0, secondaries store `secondary_data.task->cpu` at entry.
* The boot CPU sets `TPIDR_EL1` to `__per_cpu_offset[0]` directly (`head.S`'s `init_cpu_task`).
* Per the boot protocol, secondaries are held by the firmware (PSCI, spin table) until Linux calls them. So the MPIDR check at entry, `.Lsecondary_wait`, and `kernel_boot_complete` had nothing left to do and were removed.

| Environment | Result |
|---|---|
| HVF 4 cores, 10 tests (clone01, execve01, fork01, getcpu01, kill02, mmap01, pipe01, sched_setaffinity01, sched_getaffinity01, futex_wake04) | all pass, 0 errors |
| HVF 20 cores, `gic-version=3`, the same 10 | all pass. CPUs 16-19 are MPIDR 0x100-0x103. The `taskset` process ran on CPUs 0, 3, 16, 19 |
| A76 (TCG) 2 cores | the same 10 pass, 0 errors |
| HVF 4-core full LTP (`full-core1`) | of 2,549, only 2 differ from `full-vec2` (acl, /tmp ENOSPC). 0 errors, 7,705 s |

### P39. Stage 5: CPUs booted at EL2 (VHE), boot-CPU hotplug, 2026-11-01

**EL2 boot (`3658b1c`)**

* nemoOS's entry called `init_kernel_el` but not `finalise_el2`. `head.S` calls it from `__primary_switched` and `__secondary_switched`. On a CPU booted at EL2, this function finishes the EL2 kernel setup (SVE, SME, GCS, MPAM), and if VHE is present moves the kernel to EL2.
* Check: on A76 (TCG) with `virtualization=on`, native detected "Virtualization Host Extensions" and ran at EL2. nemoOS stayed at EL1. Both passed the tests, so it did not show in the results alone.
* Now both entries call `finalise_el2` at the same point (after placing the stack and the per-CPU offset).
* Under VHE, Linux puts the per-CPU offset in `TPIDR_EL2`. Every place nemoOS reads the offset (`get_core_id`, frame cache, `set_irq_regs`, `this_cpu_vector` on the KPTI return) reads it via Linux's alternative (`ARM64_HAS_VIRT_HOST_EXTN`). C defines it as `NEMO_MRS_CPU_OFFSET`; asm in the single place `nemo_cpu_offset`. In the image's `.altinstructions` this cpucap entry covered 3,017 functions, 7,071 sites, and included nemoOS code.
* Because Support.h includes the generated offset header, the Swift target's importer also gets `include/` (Package.swift).
* This config has no SVE and no SME. Of the differences from skipping `finalise_el2_state`, only the VHE one was observed.

**Boot-CPU hotplug (`98faa0a`)**

* `cpu_psci_cpu_boot` rejected CPU 0. When cpuhotplug04 took CPU 0 down, it could not come back up ("CPU0: failed to boot: -22"). native brings it back up. The same happened in the full 4-core run, but was masked because cpuhotplug04 returned 0.
* With 2 cores, cpuhotplug06 broke because of this. With no CPU 0, CPU 1 was the last one and could not be offlined (-EBUSY). It surfaced during the VHE tests, and was the same in the pre-change images.
* Core 0 also rests in `nemo_core_down_wait` in the event loop like the other cores, and comes back in. Only the rejection condition was removed.

| Environment | Result |
|---|---|
| A76 (TCG) `virtualization=on`, 2 cores, 9 tests | VHE detected (same as native), 15/15 |
| `-cpu max` `virtualization=on`, GICv3, 2 cores | VHE detected, 15/15 |
| cpuhotplug: HVF 2 cores, HVF 4 cores, A76 EL2 | all three pass 5, conf 2 (same as native). CPU 0 comes back up |
| A76 (EL1), 10 tests | all pass, 0 errors |
| HVF 4-core full LTP (`full-vhe2`) | of 2,549, only 1 differs from `full-core1` (acl, /tmp ENOSPC). 0 errors, 7,745 s |

### P40. Step 5: automatic core count (ADR 029), building an arbitrary Linux tree, upstream 7.3 port, 2026-11-08

**Core count and core state (`b21cb86`, `dfa825a`)**

* Core state is collected into `struct nemo_core`. The boot CPU is a static copy; the rest are copies from Linux's per-CPU area. The table is `nemo_cores[NR_CPUS]`, and the cpumask is NR_CPUS bits. The core count is however many Linux found; nemoOS does not set it.
* Full 6.18 run: of 2,549, 1 differed from before (flaky).
* The build works from any Linux tree via `NEMO_LINUX` (the offsets header is generated from the tree, 22 unused offsets removed).

**Upstream 7.3.1 port (`1553956`, `5a3ea3b`)**

* Things 7.x required on the nemoOS side:
  * arm64 has no PREEMPT_NONE (PREEMPT_LAZY is fixed). Because `PREEMPT_COUNT=y`, Support code that takes the rq lock must also raise the preempt count (this was the cause of exec EFAULT).
  * Reschedule requests also use `TIF_NEED_RESCHED_LAZY` (bit 2). `nemo_clear_resched` must clear both (the cause of the hang in `Run /init`).
  * `raw_spin_rq_unlock` became inline, so it was removed from the pass's boundary list. The rseq/mm_cid hook names changed, so version conditions were added in the shim.
  * In 7.x `task_tick_fair` checks `se->on_rq` and calls `update_curr` only when it is set. A task running in D0 has on_rq=0, so its vruntime did not grow at tick and a busy thread would not give up the CPU (`dirtyc0w_shmem` hang; the thread that ran for over 20 s had vruntime 0). When an interrupt hits, accounting uses ADR 026's native `update_curr` (rq lock without preempt count: in the EL0 trap `sp_el0` is the user stack).
* Subset (13): 7.3 13/13, 6.18 13/13.

**Full 7.3 run (`full73b`, HVF 4 cores, 36,000 s budget)**

nemoOS stopped in `cpuhotplug` and burned its whole budget. Native died in `controllers` when kirk (python3) was killed by out-of-memory, and ended there (cpuhotplug was excluded because native 7.3 panics on its own `cpu_die` BUG). Neither run produced a final JSON, so per-test comparison was impossible and only per-suite totals were compared.

| Suite | nemoOS 7.3 (pass/fail/broken/skip) | native 7.3 |
|---|---|---|
| syscalls | 12227 / 59 / 14 / 447 | 12223 / 91 / 12 / 447 |
| fs | 123 / 1 / 4 / 6 | 144 / 1 / 1 / 5 |
| fs_perms_simple, dio, mm, syscalls-ipc, irq, math, nptl, containers, fs_bind | same | same |
| sched | 15 / 2 / 2 / 1 | 24 / 2 / 0 / 1 |
| pty | 50 / 0 / 0 / 12 | 59 / 0 / 0 / 12 |
| controllers | 1132 / 12 / 1 / 169 | aborted (OOM) |
| hugetlb, commands | 242/0/1/13, 229/4/2/20 | aborted |
| cpuhotplug | hung in cpuhotplug02 | 7.3 native also panics |

* The executed test names were the same on both sides from syscalls through fs_bind (syscalls 1,526, fs 73, mm 72, etc.). The differing totals fs(−21), sched(−9), pty(−9) are still unexplained. fs's 3 broken and sched's 2 broken are more numerous only on nemoOS.
* Anomalies in this run: 7 RCU stalls, `kworker/1:1` waiting 323,893 ms (both in the `cfs_bandwidth01` window).

**`cfs_bandwidth01` breaks only on 7.3 (reproduced standalone; 6.18 passes)**

* Symptom: `fair.c:6987`'s `WARN_ON_ONCE(p->throttled || !list_empty(&p->throttle_node))`, then one CPU never got out of `nemo_rq_finish`/`_raw_spin_unlock_irqrestore` and RCU stalled. The test went broken at 9 min 1 s.
* Cause (from code reading, not yet confirmed in a debugger): in 7.x, `set_next_task_fair` calls `account_cfs_rq_runtime`, and when that returns a throttle it queues `task_throttle_setup_work` on the next task (`fair.c:15553`). In 6.18 this happened in `pick_task_fair`, which the event loop never calls (ADR 033 D2: the throttle is applied by the event loop on the EL0 return). In 7.x nemoOS calls `set_next_task` as is, so Linux's `throttle_cfs_rq_work` runs once more. That work calls `dequeue_task_fair` on a D0 task that was never in the queue and puts it in Linux's limbo. This duplicates nemoOS's own limbo, and at release Linux puts it into the tree with `enqueue_task_fair`.
* Attempt 1, cancel the queued work with `task_work_cancel` after the switch finished: `fair.c:6987` and the livelock disappeared, but in 4 of 8 runs `swapper` oops'd while manipulating the cfs tree inside an interrupt (`__rb_insert_augmented`, `__rb_erase_color`). In the dump after the panic, one `cfs_bandwidth01` task had `p->on_rq=0`, `se.on_rq=1`. That is the trace of it entering the tree via `enqueue_task_fair` from Linux's limbo. The work is also queued by `sched_move_task` (cgroup move) through its `set_next_task_fair`, besides the switch, so cancelling at the tail of the switch only prevents some of it. Reverted.
* Attempt 2, leave the new task's `sched_throttle_work.next` NULL in `wake_up_new_task` (`nemo_throttle_is_ours`). `task_has_throttle_work` becomes true so `task_throttle_setup_work` queues no work on any path. 7.3 `cfs_bandwidth01` 10/10 passed (oops 0, `fair.c:6987` 0), 7.3 subset 14/14, 6.18 subset 14/14 and `cfs_bandwidth01` 3/3.
* This approach writes one Linux field at creation time. Whether it falls under the "no code that repairs Linux state" rule needs a decision (to be decided in the ADR 030 draft).
* Remaining: during boot from `kdevtmpfs`, `fair.c:6772` (`put_prev_entity`'s `h_curr != prev`) WARNING fired about once in 10. It looks like a race between the last `NEMO_SWITCH_ACCOUNTING` shortcut (does not set `h_curr`) and the class path mixing, and is not yet confirmed. The cause of the `cpuhotplug02` hang is also unknown.

**Limitations**

* Tick accounting only covers fair tasks with nice 0 and outside a cgroup. Tasks with nice≠0, or under a cgroup, are not accounted by tick in 7.x.
* For 6.18, only the subset (13) was rerun after the tick accounting change, and the 6.18 kernel with `raw_spin_rq_unlock` removed from the pass was not rebuilt.

### P41. LLVM 23 and 7.3 re-verification, 2026-11-20

**Build and pass changes (`2cbc6b6`)**

* Homebrew LLVM became 23.1.5, so the pass plugin was rebuilt. The API change was in one place (`Module::getModuleInlineAsm` now returns a list of fragments).
* Two pass defects exposed by the new drivers: for `optnone` functions it stripped the `noinline` attribute, which broke `jitterentropy_rng.o`, and it inlined even when the callee's target features were not present in the caller (NEON code in a `-mgeneral-regs-only` wrapper), which killed `raid6_pq.o`'s ISel. Both were fixed in the pass.
* `boot.S`'s `add #NEMO_TASK_FPSIMD_OFFSET` (6880) exceeded the 12-bit constant limit (4095), so it was split in two. The linker script gained the boundaries of `.noinstr.text`, `.data..once`, and the thermal governor table.
* The bundled lld (21) from Swift cannot read LLVM 23 bitcode, so the Makefile links with Homebrew lld.

**7.3 rebuilt with LLVM 23 and the new pass**

* Subset 14/14, `cfs_bandwidth01` 10/10 (oops, `NEMO-BUG`, RCU stall 0). The `cpuhotplug` suite finished in 19 s: passed 5, TCONF 2 (`sar`, no `/usr/src/linux`), failed 0.
* The earlier hang in `cpuhotplug02` appears to have been the influence of the broken `cfs_bandwidth01`'s leftover stalled `kworker` and RCU stall. It did not reproduce with this image. The full run's ordering condition (`cfs_bandwidth01` followed by `cpuhotplug`) is recreated by `full73d` below.

**Cause and fix of the `fair.c:6772` WARNING (`614e6e3`)**

* In 7.x the `cfs_rq` holds the running entity twice. `curr` (set by `set_next_task_fair`, cleared by `put_prev_task_fair`) and `h_curr` (set by `set_next_entity`, cleared by `put_prev_entity`, warning if they diverge). The switch's native accounting (ADR 026) used only `curr`.
* Whether to use native accounting is decided separately at switch-in and switch-out. If another task enters the same runqueue in between, the other side exits via the class path with `h_curr` empty and the warning fires. That was what occasionally appeared during boot.
* 7.3 boots 30 times each, alternating: previous image 13, fixed image 0 (Oops 0 in both). 6.18 has no `h_curr`, so `NEMO_CFS_RQ_H_CURR_OFFSET` is created only in 7.x. 6.18 subset 14/14.

**Full 7.3 run (`full73d`, HVF 4 cores, `h_curr`-fixed image, 2 h 13 min)**

* It ran to the end and has a final JSON (2,612 tests). Sub-results: passed 18,019, failed 79, broken 22, skip 860. Restarts 0, RCU stall 0, Oops·panic·`NEMO-BUG` 0. The previous run (`full73b`) burned its budget in `cpuhotplug`, but this time `cfs_bandwidth01` ran first and the `cpuhotplug` after it also passed (including `cpuhotplug02`).
* `NEMO-ANOM` 8 occurrences: `msgstress01` waited 2.0~2.7 s in the runqueue.
* 72 tests have failures or broken. Among them are the sleep-precision tests known to also fail on native because waking an idle vCPU under HVF takes 0.3~1 ms (`nanosleep01`, `poll02`, `select02`, `pselect01`, `pselect01_64`, `futex_wait05`, `prctl09`, `epoll_pwait03`). Whether the rest are due to nemoOS can only be told by comparing against a full native run.
* Native comparison (`full73n`, same conditions, `controllers` and `cpuhotplug` excluded: native 7.3 has kirk die of out-of-memory in the former and panics on `cpu_die`'s BUG in the latter): sub-results passed 16,902, failed 75, broken 20, skip 689. Of the 2,196 common tests, only `nice05` and `timer_settime01` differ in verdict (both passed on native, broken on nemoOS). The pass·fail of the sleep-precision tests varies run to run on both sides.

**Found but not yet fixed**

* **7.x's tick does not account running tasks that native accounting does not cover.** A task running in D0 has `se.on_rq` and `p->on_rq` at 0, so both 7.x's `task_tick_fair` (with `se->on_rq` set it calls `entity_tick`) and `task_sched_runtime` (with `task_on_rq_queued` it calls `update_curr`) skip it. `nemo_tick_account` handles only tasks with nice 0, in the root cgroup, with no timers.
  * Symptom 1, nice: with 3 CPU-bound tasks pinned to one CPU, the nice 0 ones finish at the same time (9.84, 9.85, 9.85 s) while the nice 5 ones finish one by one (9.86, 10.02, 10.18 s). Native 7.3 finishes all 3 at the same time (10.30~10.32 s) even under load. LTP `nice05` is broken on timeout.
  * Symptom 2, CPU time timers: when the thread group's CPU timer is armed, the shortcut cannot be taken and accounting stops, so the timer never fires. LTP `timer_settime01` hung on the `CLOCK_PROCESS_CPUTIME_ID` item and timed out (in 6.18 `task_tick_fair`'s `on_rq` check does not gate `entity_tick`, so there is no effect).
  * Fix (7.x only): on the EL0 return (`nemo_el0_resume`) of the task that entered via an EL0 interrupt, and at the last step of the EL1 interrupt chain, run the `NEMO_RQ_TICK` operation. Under the rq lock, call `update_rq_clock` and the class's `update_curr`. It is the same call the switch makes when leaving a task, and it writes no Linux field. Calling `task_sched_runtime` first was tried, but it only returns because `p->on_rq=0`. Calling it directly from the tick hook is unsafe because `sp_el0` is the user stack.
  * Limited to tasks in the root cgroup without bandwidth. Extending it to cgroup tasks produced an Oops in 2 of 10 `cfs_bandwidth01` runs where `_raw_spin_lock_irqsave` grabbed a garbage address. After the limit, all 20 runs passed (oops, warn, rcu 0).
  * Result: `timer_settime01` passed. The 7.3 full run (`full73f`) differs from `full73d` in the verdict of only this one test among the same 2,549 (broken to passed). Failed sub-results grew from 79 to 123, but the increase is sub-failures of the sleep-precision tests, which fail to about the same degree on native and vary a lot run to run. 6.18 subset 14/14.
  * The remaining `nice05` and the cause of vruntime not increasing were identified and fixed in P42.
  * Tick accounting for tasks under a cgroup is still absent. As the Oops above shows, that path must be designed together with D0's group handling. The design change of aligning the `on_rq` of a running task in D0 with Linux's semantics (ADR 013 revision) is the root fix.
* **`52920fa` (setting the new task's `sched_throttle_work.next` to NULL) is close to a rule violation.** It substitutes a value into a Linux field to suppress Linux's behavior. The root cause is that a task running in D0 has `on_rq=0` while 7.x's `set_next_task_fair` queues throttle work on that task, dequeuing a task that was not in the queue. Same root as the nice problem above, so it is decided together in ADR 030.
* **5 fs ACL tests are intermittently broken only on nemoOS 7.3** (`test_dev.img` creation failed with ENOSPC within 0.03 s). Of the 103 `fs sched pty` tests, only these 5 differ, and the pass-count difference 36 (227 vs 191) equals these 5's sub-pass count. Rerunning the same 77 tests passes. The fs difference (−21) in the previous full run (`full73b`) was also these tests. The cause is unknown.
* The sched(−9) and pty(−9) differences did not appear in this comparison (all 103 tests the same).

**Mistakes during the runs (record)**

* The harness mistakes an echo for completion if `RAW_CMD` contains `ZZ63DONE` literally. This came from the shell evaluating `$((7*9))` inside double quotes first.
* `build_ltp_modules.sh`, when not given `LTP_MODULES_OUT`, made the 7.3 modules overwrite `build/ltp-modules` for 6.18. It surfaced in the 6.18 tests as "version magic '7.3.1-dirty' should be '6.18.40…'". The 7.3 modules were moved to `build/ltp-modules-7.3`, and the 6.18 modules were rebuilt back in place. In the meantime the 7.3 tests ran with the old modules of 11/3.
* The test script's `pkill` killed the running full run (`full73c`). It was discarded and rerun with the `h_curr`-fixed image as `full73d`.

### P42. Why vruntime did not advance in 7.x, generalization of the shortcut accounting, replacement decision for group tasks, 2026-11-21

**Why vruntime did not advance**

* Measurement: with a nice 5 task pinned to one CPU, reading `/proc/PID/sched` every 1 s shows `se.vruntime` standing at 0.070583 while only `sum_exec_runtime` grows (for nice 0 the two are equal). `nr_switches` is 250 per second. Values temporarily printed at the TICK step (`sum` growing by 10 ms each, `vr` fixed at 73792, `curr`=`h_curr`=`se`, `inv_weight` 12820798, all normal) showed that only the amount `update_curr` adds to vruntime was 0.
* Cause: 7.x's `calc_delta_fair` reads not `se->load` but `se->h_load.weight`. That field is written only by `reweight_eevdf`, which `enqueue_task_fair`, `set_next_task_fair`, and `task_tick_fair` call only when `on_rq`. A D0 task is not queued in Linux, so the value stays 0, and `(delta * NICE_0_LOAD) / 0` makes AArch64's `udiv` return 0. 6.18, which computes with `se->load`, is not affected.
* Nice 0 root tasks were masked because the shortcut accounting (ADR 026) added to vruntime directly. Every task that falls out of the shortcut accounting is affected: those with non-zero nice, those with the thread group CPU timer armed (confirmed with `ulimit -t`: vruntime fixed at 0.0619, 250 switches per second), those under a cgroup.

**Fix (common to 7.x and 6.18)**

* The nice 0 condition was removed from the shortcut accounting, and virtual time is computed with `nemo_vdelta` (multiply by `ns * NICE_0_LOAD / weight`, the reciprocal of weight. The rule `nemo_pick_vns` already uses). The deadline is the same way: `vr + vdelta(slice)`.
* The `account_group_exec_runtime` for when the thread group CPU timer is armed is now done directly by the shortcut accounting (atomically added to `signal->cputimer.cputime_atomic.sum_exec_runtime`. Offsets `NEMO_SIGNAL_CPUTIMER_EXEC_OFFSET`, `NEMO_TASK_SIGHAND_OFFSET`). Same kind as the cpuacct charging already replicated. The `timers_active` exclusion condition was removed.
* The TICK step (P41) now happens only when a fair server is running or an entity is in the Linux tree. That path's `update_curr` cannot raise vruntime because `h_load` is 0, but it does raise `sum_exec_runtime`, so the CPU timer fires. The comment was updated to match.
* Result: nice 5's vruntime now grows by 3.06x (1048576/343040) and the unnecessary switches disappeared (from 250 per second to 1). 3 nice 5 tasks pinned to one CPU finish at the same time (10.63, 10.64, 10.64 s. Previously the 3rd was late). The CPU ratio of nice 0 vs nice 5 is 3.06:1 in all of nemoOS 7.3, nemoOS 6.18, native 7.3, native 6.18 (5278 vs 1727, 5280 vs 1727, 5279 vs 1728, 5278 vs 1729 ms). LTP `nice05` passed.
* 51 CPU-time-related tests (`timer_*`, `setitimer*`, `getitimer*`, `clock_gettime*`, `getrusage*`, `times*`, `setrlimit*`, `alarm*`, `nice*`, `setpriority*`, etc.): 7.3 passed 298, 6.18 passed 303, fail·broken 0, skip 9 (`timer_create01`, `timer_create03`).

**Replacement decision for group tasks (confirmed on 6.18; in 7.3 the same cause was masked)**

* Symptom: with one cgroup (`cpu.weight` 400) and one root task pinned to one CPU, native is 4:1 (5601 vs 1404 ms) but nemoOS 6.18 was 1:1 (3523 vs 3483). `cpu.weight` 10000 is native 6932 vs 73, nemoOS 6.18 3524 vs 3485. Groups lighter than the root task (25) and two groups (100 and 400) were correct. That is, a group heavier than the root task could not exceed 50%.
* Cause: at switch-out `nemo_switch_take_next` was given a `self_key` that, for a group task, was the task's own `se.vruntime` (the key range inside the group), while the comparison target was a root-level key. `nemo_runq_owes` correctly judged by the root node key and said "keep running", but (temporary instrumentation: group key 102809326 vs root task key 387451772) after the forced replacement the selection picked the root task with the wrong range's key. In 6.18 the group task's vruntime rose 1:1 so the root task was picked; in 7.3 vruntime stayed near 0 because of `h_load`, so "keep running" always happened by accident and was correct.
* Fix: if the previous task belongs to a group, the top-level node's key (the value `nemo_group_leave` just charged) is used as `self_key`.
* Result (nemoOS 6.18): 25 is 1404 vs 5605, 400 is 5607 vs 1401, 10000 is 6939 vs 70 (native 6932 vs 73). nemoOS 7.3: 1404 vs 5601, 5584 vs 1401, 6748 vs 73, two groups 1401 vs 5604.

**Confirmed in the test environment**

* In the 7.3 full run, `kill11`, `sigtimedwait01`, `sigwaitinfo01` took up to 324 s (LTP's test limit 5 min 24 s) and are broken. The daytime baseline run (`full73f`) is the same (`bind06` 185 s, `nice05` 327 s), and native 7.3 is the same. Because busybox `sh -c` spawns the tests with `SIGQUIT` ignored (`SigIgn` 0x4. Run directly it is 0), `kill(SIGQUIT)` does not enqueue the signal. So output being absent for minutes is not a hang.
* The intermittent ENOSPC in the ACL tests (could not create `test_dev.img`) also appears in the same form in native runs (`cmp3-native`, `full-base-native`, `full73n`). It is a guest tmpfs limit, not a nemoOS defect.

**Verification**

* 7.3 full run (`full73q`, final code, HVF 4 cores, about 2 h): passed 17,760, failed 123, broken 21, skip 860. Restarts, RCU stall, allocation errors, Oops, `NEMO-BUG` 0. Among the same 2,549 as `full73f`, the verdicts changed only for `nice05` (broken to passed) and `inode01` (skip to passed); the rest differ only in sub-result counts within the same verdict (sleep-precision tests).
* 6.18 full run (`full618a`, final code): passed 17,587, failed 123, broken 24, skip 863. Restarts, RCU stall, allocation errors, Oops, `NEMO-BUG` 0. Compared with the 6.18 run of 11/1 (`full-vhe2`: passed 17,667, failed 88, broken 23, skip 863), none of the same 2,549 tests changed verdict. The ones with different sub-result counts are the sleep-precision tests (`nanosleep01`, `poll02`, `select02`, etc.) and tests whose counts vary run to run.

**Mistakes along the way**

* Misread `kill11`'s 324 s as a duration of 1.004 s, and read each iteration of the `kill*` repeats taking 2 min each as passed rather than hit `timeout` (there was no `Passed:` line in the output, which was not checked). Because of that, a test-environment timeout that was already present in the baseline run was reported as a regression and hours were spent on it.
* `pkill -f lldb` may have also terminated one of the Swift toolchain's lldb-related processes.

**Remaining**

* The class path for tasks under a cgroup still has `h_load` 0 so `se->vruntime` stands still. The order is set by the event loop's own group tree, so it does not affect the results of the tests above, but since it is a value Linux reads, the design of aligning the `on_rq` of a running task in D0 with Linux's semantics (ADR 013 revision, ADR 030) is the root fix. Same root as `52920fa`.

### P44. Idle time accounts as 0, 2026-11-26

* Observation: the idle column of `/proc/stat` did not advance on any core: idle time was accounted as 0.
* Fixed (2026-11-29). `nemo_cpu_idle` now waits in `wfi` with `tick_nohz_idle_enter/exit` called around it. Since both functions enable IRQs internally, it is called via `nemo_run_as_idle` which does not mask IRQs, and placed outside `ct_idle_*` (the same order as Linux's `do_idle`). Tick stopping is not done. That is done separately because the design where all work is woken by IPI comes first.
* Measurement (QEMU virt, new config, `NO_HZ_IDLE=y`, 4 cores, idle 10 s): the sum of the idle column went 0 to 0, before the fix, and 1733 to 5516 (+3783, 94% of the expected about 4,000) after, and all 4 cores increased. Boot verification passed. Host CPU was low regardless of the fix (HVF processes summing to about 3%, TCG about 26%). So the cause was accounting, not "spinning at idle".


### P45. Configs split into profiles, first build of arm64-defconfig-based virt, 2026-11-29

arm64 defconfig has far more options enabled (`=y/=m` 4630 vs 1131) than virt's previous config (hand-picked for KUnit). Four things surfaced while building it for the first time. The first two are config and linker script, the last two are pass defects.

* Debug info: the defconfig has `DEBUG_INFO=y`. Calls created by the pass have no debug location, so the verifier rejected 294,265 of them ("inlinable calls inside functions with debug info must have `!dbg`"). At first `cps_requirements.config` was given `DEBUG_INFO_NONE` to avoid this. That was a workaround, so it was removed. In functions transformed by the pass, instructions without a location get the previous instruction's location (or the function's line if none) attached (`attachMissingDebugLocs`). With that, the full LTO link with `DEBUG_INFO=y` finished without verifier errors (full rebuild 44 min, `vmlinux.o` from 220 MB to 943 MB). Whether the contents of the debug info (local variable locations etc.) are correct in CPS frames was not verified. It is not used for boot or operation.
* Linker script: the sections for kexec, hibernate, the ACPI probe table, and mmuoff data that the defconfig enables were not in `linker.ld`, so 10 symbols were undefined. Sections were added with the same boundaries as Linux arm64's `vmlinux.lds.S`.
* Name check: `classifyFunctions` skipped functions whose name contains `_cps` as already transformed. A function like `am65_cpsw_*` that accidentally has `_cps` in its name called a CPS-transformed callee with the old signature untransformed, which is undefined behavior, so LTO erased the body as `unreachable` (9 functions of size 0). At boot 5.3 s in, an initcall stub executed an undefined instruction and died. The name check was removed. Transformed functions are distinguished by `nemocps.cps_sig`.
* Indirect call frames: the frame size of an indirect call was taken as the maximum frame among all CPS functions of the same function type. Pointers are opaque, so `int f(struct X *)` is all one `i32 (ptr)`. Because of the i.MX8 clock driver `imx8mq_clocks_probe` (10,272 bytes) built in by the new config, all indirect calls of that type took a 10 KB frame. It did not fit in the 8 KB stack so it always went to the heap, and the 16 MiB frame heap was exhausted during `apt install`, repeating the same allocation failure endlessly (log 150 MB). The stack path already reads the target's stamp when executing it; only the heap path used `max(stamp, call-site size)`. The max loop was kept only for variadic indirect calls (because that argument's slot lies behind the target frame). The rest use the prototype and the stamp.
* Measurement: before the fix, with the same disk and the same command, the previous-config kernel's `apt-get install` succeeded and the new-config kernel exhausted its heap. After the fix, `apt-get install curl ca-certificates` succeeded on the new-config kernel and got an HTTPS 200.
* kbuild does not tell the modules that the plugin changed. 1423 modules remained as outputs of the previous pass, so the `.ko` files were deleted and relinked.
* The Debian image had no modules for this kernel. `scripts/install_debian_modules.sh` writes 1423 `.ko`, `modules.order`, and, made from `vmlinux.o`'s `.modinfo`, the `modules.builtin(.modinfo)`, into the image's `/usr/lib/modules/<release>` and runs `depmod` in the guest (23 s). `modprobe` must not mistake built-in drivers (squashfs, loop, ext4) for missing modules, which is why `modules.builtin` is needed. Rerunning replaces that release's directory. With debug info on, 1424 `.ko` total 1.2 GB and did not fit in the 1 GiB image (`No space left on device`). The script strips them with `llvm-strip --strip-debug` before packing (434 MB used). `CONFIG_DUMMY=m`, `SECURITY_YAMA`, `SECURITY_LOCKDOWN_LSM` were put in `features.config`, and `dummy`, `veth`, `virtio_gpu` load. The LSM list is capability, landlock, lockdown, yama, apparmor.
* Boot verification does not catch this. It only looks up to the shell prompt, and the heap only fills under a load that creates many processes. This image was verified on the Debian image with `apt install`, nginx, redis, postgres (`pgbench`).


### P46. Debian and Ubuntu images: usable right after first boot, 2026-11-30

The Debian image was minbase plus only 8 packages, so it had no DHCP client and booted with `enp0s1` DOWN. `systemd-networkd` was present but off and unconfigured. It was changed into a usable image, and Ubuntu was added the same way.

* Builder: `build_debian_rootfs.sh` was generalized to `build_rootfs.sh [debian|ubuntu]`. Each distro has `scripts/<distro>-rootfs.lock` (suite, mirror, packages, apt sources), and the common fragment executed in the guest is `debian_guest_commands.sh`. The app image builder uses the same fragment. Ubuntu is 26.04 LTS (resolute), mirror ports.ubuntu.com.
* First boot: `systemd-networkd` brings the wired link up via DHCP and `systemd-resolved` takes DNS. `networkd-wait-online` is disabled (so boots without a NIC do not wait). apt sources gained updates and security (Ubuntu also universe), and `curl`, `ca-certificates`, `nano`, `iputils-ping` were added. The images are 2 GiB, of which Debian uses 234 MB and Ubuntu 213 MB (excluding modules).
* Measurement (QEMU virt, new kernel): both images report `is-system-running` as `running` with no failed units. 8 s after boot `enp0s1` is up at 10.0.2.15 and DNS is 10.0.2.3. `apt-get update` and `install`, HTTPS 200, and `modprobe dummy` all work. Usage after module installation is 636 MB for Debian, 689 MB for Ubuntu.
* Things that came up when building Ubuntu for the first time. Ubuntu's `.deb`s have zstd-compressed parts, so without `zstd` in the Alpine guest debootstrap cannot unpack `base-files` (it only reports `tar failed`. At first `tar` was suspected, but adding `zstd` fixed it). The guest console accepts only up to 4095 chars of input and discards the rest. At first a single long command line got its end cut off, and even when split into lines the later lines piled up in the same buffer while the earlier line ran, so they got cut again in the app image (about 4000 chars). Guest commands are now written to a file and passed via disk, with only one line on the console (`head -c N /dev/vdX > /tmp/guest.sh; sh /tmp/guest.sh`) (`rootfs_run`). The builder's run waited until the budget time. It ends at the `ROOTFS-WRITTEN` marker the guest writes. Because `run_ltp_suite.sh` allows only one QEMU at a time, builds cannot run in parallel.
* `install_debian_modules.sh` was renamed to `install_rootfs_modules.sh [debian|ubuntu]`.
* Not done: `openssh-server`, a regular user account with `sudo`, locale, `man-db` were not added. root auto-logs in on the serial console without a password. These are not images for distribution.


### P47. From an empty directory to boot following only the README, 2026-11-30

Checked whether the README guides a person all the way to boot. In a fresh clone (`/Volumes/Workspace/nemoOS-clean`, the committed state of this repo), only the README's commands were run in order. All artifacts and caches (`TMPDIR`, `XDG_CACHE_HOME`) were kept inside that directory. The only thing changed outside it was `~/.swiftpm/security`, which SwiftPM touches; Homebrew and global git config were untouched.

* With the old README, boot did not work. `git clone` came without submodules so `linux/` and `ltp/` were empty, and the submodule URLs are SSH. `make build-qemu` calls the Alpine rootfs builder first, which stopped at `no native kernel` (`build_native_kernel.sh`). That step was only in the assistants' notes file. The LTP example also needed `build_ltp_modules.sh` first, which was missing. Debian and Ubuntu had neither build nor boot instructions. Apple Silicon, Swift 6.4, disk and time, downloads (`elf.h` is a 3rd-party gist) were also not written down.
* Fixed. The README was rewritten from a person's perspective (what is needed, fetching, per-step times, boot, LTP, on failure), and reasons were moved to `docs/building.md`. The notes file was left with only the rules. Boot scripts were not committed, so that was fixed too — a fresh clone did not have them.
* Measured (M4, HVF): fetch 52 s, 2.1 GB. setup 8 s. kernel 44 min 43 s (`vmlinux.o` 943 MB, 1424 modules). native kernel 17 min 10 s. `make build-qemu` 4 min 1 s. Debian image 54 s and modules 33 s, Ubuntu 3 min 40 s, app image 1 min 23 s, LTP modules 48 s. The directory was 25 GB at the end (of which linux 15 GB, build 9.3 GB).
* Boot: Alpine (`make run-qemu`, TCG) reached `nemoOS-user#` in 46 s; this image's `uname -r` is `6.18.40-gd765c51255eb-dirty`. Debian, Ubuntu, and app images auto-login via `boot_*.sh`, verified up to `enp0s1` 10.0.2.15, and the prompt appears within 2~3 s. One LTP `getpid01` passed in 34 s.
* Not verified: cloning with the SSH URL `--recurse-submodules` (this environment's SSH agent is empty), running the new README once more from the start, the full LTP on the Alpine image.
* `nemoOS_qemu.bin` built from the same source in 2 places had the same size (99,762,000 bytes) but different hashes. The cause was not investigated.


### P48. 2 links of the same input produce different kernels, 2026-11-30

In P47, the `nemoOS_qemu.bin` built from the same source in 2 places had different hashes. Investigated.

* The image side is deterministic. Running `make build-qemu` twice in the same tree gives byte-identical results. The image contains neither build time nor absolute paths (`uname -v` is `# SMP`).
* The difference comes from the link of `vmlinux.o`. Running the same command twice with the same input (`vmlinux.a`) gives sizes differing by 1,480 bytes and 138 symbols with different sizes. Linking twice with lld alone, without the pass, gives byte-identical results. The nondeterminism is in the pass.
* Confirmed with the pass's own log. Across 6 links of the same input, 230 of 70,549 functions had different frame sizes. Most were large functions with many locals (`start_kernel` had 5 different sizes), differing by up to 272 bytes in 16-byte units. Dumping two `start_kernel`s showed 84 and 77 frame fields: the judgment of sharing one field between locals with non-overlapping lifetimes differed.
* Not uninitialized heap memory (with `MallocPreScribble` on, the two runs still differed from each other). The pass's pointer key sets and maps have no iteration-order dependence.
* Cause: `OrigBlock` and `AllocaLive` used the instruction addresses from when the function was read as keys, and the pass kept looking up the same maps after deleting instructions and creating new ones. When the allocator places a new instruction in the slot of a deleted one, the stale entry becomes the new instruction's answer, changing the liveness judgment and the frame layout.
* Fixed. Both maps were changed to `ValueMap` (entries are removed when the key is destroyed). `ValueMap` is not copyable and the pass is copied, so it is held behind a `shared_ptr`. Linking twice with the same input now gives byte-identical results and 0 differing lines in the frame-size log (before the fix: 144~260 lines).


### P49. Completed what P47 could not verify, 2026-11-30

What P47 wrote as "not verified" was done with a fresh clone and the kernel of the fixed pass (P48).

* SSH-URL clone: `git clone --recurse-submodules git@github.com:Nemois-git/nemoOS.git` took 1 min 2 s and 2.1 GB, bringing submodules and boot scripts too.
* `setup_macos_toolchain.sh` only configured the pass plugin, so `configure` and the native build stopped without `NemoCPSPass.dylib`.
* The `nemoOS_qemu.bin` hash difference is P48 (pass nondeterminism, fixed).
* Kernel and modules were rebuilt with the fixed pass (10 min 46 s, only the pass change relinked). Alpine boot verification and Debian, Ubuntu (DHCP, `apt install`, HTTPS 200, `modprobe dummy`) passed. No BUG and no WARN.
* The Alpine image's full LTP default scenario (`SUITES=default`, 4 cores, HVF) was run in two parts, executing all 28 suites. 2,278 tests: passed 1,855, skipped for environment reasons (returncode 32) 362, the other 61 (unique tests). Restarts, RCU stalls, allocation failures, BUG, WARN: 0. Running those 61 under the native kernel (`linux-virt/.native`) in the same conditions, all 61 failed with the same returncode. There is no failure unique to nemoOS. 10 of them are the already-known HVF sleep-precision tests.
* 2 things encountered while running. First, `sigtimedwait01` and `sigwaitinfo01` do not finish under kirk (native Linux is the same). Run directly, they hit LTP's 30 s timeout as TBROK. `rt_sigtimedwait01`, which uses the same header but calls the syscall directly, passes, so it looks like a difference in the rootfs's libc (musl) wrapper. They were added to the harness's skip list. Second, the memory cgroup tests in `controllers` cause an OOM in the 2 GB guest, killing kirk's python. Since the suite does not run after that, the remaining 14 were run separately.
* Not done: the real device, running the new README from start to finish once more.



### P50. Scripts run on macOS and Linux, 2026-11-30

README steps 1·2 blocked on Linux. 24 scripts and the `Makefile` assumed macOS (`#!/bin/zsh` in 16, `brew --prefix`, `NemoCPSPass.dylib`, `stat -f`, `mkfile`, `sysctl`, `hdiutil`, `accel=hvf`).

* Usage was checked first. There are no dead scripts. `*-rootfs.lock` is read by `build_rootfs.sh` as `$DISTRO-rootfs.lock`, and the 4 `scripts/kernel/config/*.config` are all read by `configure_linux_kernel.sh`. Only `count_linux_overrides.sh` is not in the build path, and ADR 008 cites it as the basis for "mm override 0" (still 0 today). Exposed via `./nemo check`.
* Host differences were gathered in one place, `scripts/lib/platform.sh`. The LLVM that built the pass is read from the plugin's CMake cache (`LLVM_DIR`) (previously `otool -L`), along with `ld.lld` of the same major version, GNU make 4, the hypervisor (HVF, KVM, else TCG), `stat`, `sha256`, `tar`, and the memory-pressure check. 22 scripts were rewritten to be bash 3.2 compatible.
* `setup_macos_toolchain.sh` was renamed to `setup_toolchain.sh` (Homebrew or apt). The compatibility headers like `elf.h` for macOS are built only on macOS.
* An entry point `./nemo` (`setup`, `build`, `run`, `rootfs`, `ltp`, `kernel`, `native`, `image`, `check`, `doctor`) was created. The existing scripts remain as parts under it.
* That behavior on macOS did not change was confirmed byte for byte.
  * `configure_linux_kernel.sh virt`'s `.config` is identical to the old zsh script's and differs from the tree's `.cps/.config` in 0 lines.
  * The 16 LTP modules (8 through the pass, 8 normal) are byte-identical between the old and new scripts. Comparing via a different output path differs because the path is embedded.
  * `vmlinux.o` was fully LTO-linked from scratch again with the new script. Identical to the existing object (`1dfe74e0…`, 938,337,024 bytes). However, `make build-qemu` post-processes `vmlinux.o` in place with `llvm-objcopy --set-section-alignment`, so the file right after the link (943,202,200 bytes) must be compared after that post-processing.
  * `make build-qemu` rebuilt `nemoOS_qemu.bin` identical to the existing one (`26398570…`).
  * The text produced by the Debian, Ubuntu guest script (`debian_guest_commands.sh`) is byte-identical between the old zsh and the new bash. LTP `getpid01` passed, and Ubuntu 26.04 booted up to root auto-login.
* Measurement: the memory of the full LTO link was first recorded as the max RSS of `/usr/bin/time -l` (7.07 GB), but that was wrong. macOS compresses memory and swaps it out, so it does not show in RSS. Polling lld with `footprint` every 10 s gives a max of 36 GB (system swap 12 GB in use), and it took 670~936 s. On Linux without compression (RAM 15 GiB, disk swap 16 GB), the OOM killer killed lld (at the moment of death RAM 10.9 GB and swap 14.6 GB, 25.5 GB total). The sum of RAM and swap the link needs is 36 GB or more. On this host `build/` is 21 GB (CPS 6.0 GB, native 6.9 GB, images etc.), so building in the guest itself needs 25 GB or more of disk.
* On the first Linux run received (x86_64, not Debian·Ubuntu), `./nemo setup` stopped without asking, saying installation was unsupported. Fixed. It now first checks commands, headers (tries compiling `elf.h`, `openssl/evp.h`, `libelf.h` with LLVM's clang), LLVM 22 or newer (found via `llvm-config`, and whether `ld.lld` of the same major as clang exists), and passes if all are present. It installs only when something is missing and apt exists; otherwise it names what is missing. On the Mac, the three cases — `llvm-config` and header paths adjusted via PATH, CPATH to pass, one header missing, an lld of a different version — were verified. In the process, a defect surfaced where, when no lld sits next to LLVM, any `ld.lld` on PATH (a different major from the Swift toolchain) was symlinked into `build/bin`; it was fixed to accept only the same major.
* Not done: the full run on a Linux host (including whether `setup_toolchain.sh`'s apt path finds the LLVM 22·23 packages).


### P51. The pass hit a ValueMap assert when replacing a call result with a register argument, 2026-11-30

On Linux, the module link of `pdr_interface.o` (`ld.lld -r`, pass loaded) died with the `Invalid RAUW on key of ValueMap<>` assert (`Error 134`).

* The stack pointed at the cause. `NemoCPSPass::run` calls `Value::replaceAllUsesWith`, and `ValueMapCallbackVH<const Instruction*, unsigned>::allUsesReplacedWith` compiled into the plugin asserts. The plugin's `CMAKE_BUILD_TYPE` is empty, so there is no `-DNDEBUG` and asserts are on (on the Mac too).
* Cause: `Orig` (`ValueMap<const Instruction *, unsigned>`, added in `1152ad5`) uses all of the function's instructions as keys. In the v3 ABI the call result is received as a register argument (`FCps->getArg(SlotBase + 1)`). If the result is i64, `CreateZExtOrTrunc` does not create a new instruction because the type is the same and returns that `Argument`, and `CI->replaceAllUsesWith(CastVal)` replaces the key (`Instruction`) with the `Argument`. A ValueMap keyed on `Instruction` rejects that replacement. This was narrowed down by reading the source; the stack is inlined and has no line numbers.
* The explanation first formed (a cache remained after the pass and later GVN touched it) was refuted by the second stack. It is the pass's own replacement.
* Reproduced on the Mac. The Mac's modules were just built before `1152ad5` and did not go through this path. Deleting the tree's `pdr_interface.o` and rebuilding with the same `make` died with the same stack. Not a host difference.
* Fix: `Orig`'s key was changed to `const Value *`. `isa<const Value>` is always true so it cannot assert, and the original intent — entries disappear when the key is destroyed — is preserved. Disabling only the assert with `-DNDEBUG` was not done because it turns the same problem into a silent malfunction.
* Verified (macOS): `pdr_interface.o` passes after the fix and the result is the same as what succeeded before the fix (`79f17f5d…`). The full LTO relink of `vmlinux.o` is byte-identical to the pre-fix plugin's result (`6b4ec7d2…`, 943,202,200 bytes). The 16 LTP modules (8 CPS, 8 native) build.
* Not done: rebuilding all ~1400 modules, verification on Linux. `./nemo build` skips a step whose main output (`vmlinux.o`) of the failed step remains, so after a failure use `./nemo build --force` or `./nemo clean`.


### P52. The image boots as a UEFI application (step 1 of ADR 030), 2026-12-01

QEMU `virt`'s edk2 (AAVMF) loads `nemoOS_qemu.bin` as an EFI application, and nemoOS starts through Linux's EFI stub.

* Investigation: the image already contained Linux's PE header (`vmlinux.o`'s `.head.text`, 64 KB), but at file offset 0x10000. 0x0 was nemoOS's 64-byte header, and the PE offset (0x3c) was 0, so the firmware could not read it. Also `support.c` defined 7 things like `__efistub_primary_entry`, `__efistub__text` as dummy variables with value 0, masking the entry point and image range that the stub reads.
* Fix (Support and linker script only, no Linux-side changes)
  * `boot.S`: code0 became `ccmp x18, #0, #0xd, pl` (MZ), the PE offset (0x3c) was set to `.Lpe_header`, and the PE header and section table (`.text`, `.data`) with the same fields as efi-header.S were written from 0x40. The entry label was changed to the global `nemo_primary_start`.
  * The entry records the MMU state (same order as head.S's `record_mmu_state`, BE entry included). If it is on, `mmu_enabled_at_boot` is used, and the idmap text and `.text.boot` that would run with the MMU off are cleaned to PoC, then it goes to `init_kernel_el`. If off, same as before (table invalidation).
  * `linker.ld`: `.pecoff_edata_padding` (0x200 alignment), the two boundaries of `.text.boot`, and the stub symbols of image-vars.h (`__efistub_primary_entry` as `nemo_primary_start`) were `PROVIDE`d.
  * `support.c`: the 7 dummies were deleted.
* Verification (QEMU edk2, `-cpu cortex-a57`, TCG)
  * Direct boot (`-kernel`): reaches `nemoOS-user#` as before (no regression). Boots via DT (`efi: UEFI not found`).
  * UEFI, `EFI/BOOT/BOOTAA64.EFI`, no arguments: boots via ACPI (`efi: EFI v2.7 by EDK II`, RSDP/XSDT, SPCR console, ACPI's PSCI, GICv2m). With no root, it stops at `VFS: Unable to mount root fs`.
  * UEFI, `-machine virt,acpi=off`: boots via DT (`psci: probing ... from DT`). Stops at the same point.
  * From the UEFI shell, `nemoos.efi initrd=initramfs.cpio.gz rdinit=/init mitigations=off`: the stub loads the initrd (the `INITRD=` entry, 238356K) and goes via `Run /init` to `nemoOS-user#`.
  * The assumption that the stub is not transformed (ADR 030 decision 2) is confirmed by the stub actually executing.
* Things learned from the environment
  * On this Mac, `make build-qemu`'s default `NEMO_LINUX=linux` points at the stale `linux/.cps/vmlinux.o` (84 MB). The current kernel is in `build/linux-virt`, so it was specified as `NEMO_LINUX=$PWD/build/linux-virt`.
  * Host disk free space was in the 2 GB range, so copying to a 600 MB ESP image once produced `No space left on device`. The initramfs is 244 MB, so the ESP needs 400 MB or more.
  * The previous version's claim, based on `.cps/.config`, that ACPI and NVMe are off was a stale artifact being read. The current `build/linux-virt` has `ACPI=y`.
* Not done: boot via GRUB, MBR partition ESP, the U-Boot path, direct confirmation of the load address (whether the stub moves it to a 2 MB-aligned position), EFI runtime services (efivars, reset, poweroff), a real machine. The leftover copy of the Linux header in the image (64 KB at 0x10000) is unused.


### P53. UEFI boot load address, runtime services, GPT and MBR disks, 2026-12-01

Continued verifying the items P52 listed as not done, none of which was blocked. All QEMU edk2, `-cpu cortex-a57`.

* The Debian image was booted from the UEFI shell with `nemoos.efi root=/dev/vda init=/lib/systemd/systemd ...`. What was verified at the prompt:
  * Load address: `/proc/iomem`'s `Kernel code` is `a7c00000-ad1a7fff`. That is not the address the firmware loaded the PE at but the position the stub moved it to with 2 MB alignment (0xa7c00000), and nemoOS runs correctly there.
  * Runtime services: `Remapping and enabling EFI services`, `efivars: Registered efivars operations`. Mounted efivarfs and listed `Boot0000-...` (GetNextVariableName). `rtc-efi` set the system clock from EFI time (GetTime). All are the result of firmware code executing inside Linux calls on top of the event loop.
  * Shutdown: `poweroff -f` ended QEMU with `Power down`. On this machine PSCI is registered, so it powers off via PSCI. EFI ResetSystem was not run separately.
* `scripts/image/build_boot_image.sh` was used. The system partition (FAT32, written by the host with mtools) and the root partition (the ROOTFS image as is) are wrapped as GPT or MBR. GPT writes the protective MBR, primary and backup headers·entry tables, and CRC32 directly (recomputing the header CRC to confirm the match); MBR marks the system partition as 0xEF. The root is specified with `root=PARTUUID=`. The system partition also contains GRUB's `grub.cfg` and U-Boot's `extlinux/extlinux.conf`. The image skips zero-filled chunks and is about 877 MB.
* The GPT image and the MBR image were each started from the UEFI shell (without GRUB, `startup.nsh` calls the stub) and booted up to the Ubuntu root (`ubuntu-root.img`). In both cases the kernel command line's PARTUUID appears as vda2 in `/dev/disk/by-partuuid` (GPT: partition GUID, MBR: `6a7ab56f-02` form), the system partition is vda1, and `poweroff -f` ends with `Power down`.
* Not done: boot via GRUB (arm64 EFI binary of GRUB does not exist yet), the U-Boot path, a real machine, EFI ResetSystem, an image with initramfs (NVMe root), a cloud profile with cloud-init, qcow2/vhd conversion, removal of the Linux header copy left in the image (64 KB).


### P54. GRUB, U-Boot, the cloud image and its tests, 2026-12-01

Implemented decisions 6~8 of ADR 030 and ran every test that works on the host. QEMU virt (HVF, M4), edk2 20240912, and Debian's U-Boot 2025.01.

* GRUB: Debian trixie's `grub-efi-arm64-unsigned` 2.12-9+deb13u4 ships a monolithic image (2.85 MB, prefix `/EFI/debian`) that `./nemo setup` takes (`scripts/locks/grub-efi.lock` pins package and binary by hash). It is unpacked with `ar` and `tar`, so nothing is installed or executed. The config is read from `EFI/debian/grub.cfg`. U-Boot is pinned the same way in `scripts/locks/uboot-qemu.lock` and used for tests only.
* `./nemo disk [gpt|mbr] [cloud|ubuntu]` creates the disk, `./nemo run disk` boots it (`BOOT=uboot`, `DISK=nvme`), and `./nemo test boot|cloud` tests it. `./nemo rootfs cloud` builds the cloud root. `FORMATS="qcow2 vpc"` also writes the converted formats (vhd is fixed-size).
* The cloud profile (`scripts/locks/cloud-rootfs.lock`) inherits `ubuntu-rootfs.lock` unchanged (successor) and adds cloud-init, openssh-server, sudo, cloud-guest-utils (growpart), and initramfs-tools via apt. Test conveniences (root auto-login, empty password, prompt) are reverted, machine-id and host keys are left empty, and fstab is `LABEL=cloud`. The initramfs (30 MB) is built by initramfs-tools in the guest booted with the nemoOS kernel (`update-initramfs` runs on top of nemoOS).
* Boot test (Ubuntu test disk, virtio): all 4 combinations of UEFI and U-Boot with GPT and MBR passed (prompt, `root=PARTUUID=` on the kernel command line, `Power down`).
  * U-Boot loads nemoOS via GRUB through its own EFI loader (`efi: EFI v2.10 by Das U-Boot`). It is a different UEFI implementation from edk2.
  * U-Boot's extlinux path reads `extlinux.conf` (the partition is selected by GPT's legacy-bootable attribute or MBR's active flag) and loads the kernel, but stalls at `Did not find a cmdline Flattened Device Tree`. The board environment must supply `fdt_addr`. ADR 030 was updated accordingly (the path nemoOS depends on is EFI).
* Cloud test (NoCloud seed CIDATA, disk 1 GiB larger than the image, SSH key): 11 checks (cloud-init finished, the seed's hostname, sudo, root locked, machine-id and SSH host keys created at boot, PARTUUID root, root partition fills the disk, system running, no console auto-login). Passed: UEFI/virtio, UEFI/NVMe (initramfs loads the nvme module), U-Boot/virtio, UEFI/virtio/MBR. Failed: U-Boot/NVMe — this U-Boot build's distro boot does not scan NVMe, so it does not find the disk (not a nemoOS problem). The first attempt failed 2 checks because the image had no `sudo`, so it was added to the package list.
* Things learned along the way
  * The test driver killed only the child, leaving QEMU behind, and the leftover QEMU made the next build refuse. `scripts/run/console_script.py` kills the whole process group.
  * macOS has no `setsid`, so `set -m` is used.
* Not done: booting a kernel with NVMe built in (`=y`) (this Mac needs 36 GB for the link, so the kernel was not rebuilt; the current kernel has NVMe as `=m`, so the NVMe test goes through initramfs), booting the qcow2 and vhd images themselves, signature verification of the stage 1 (debootstrap) packages (the Alpine guest has no Ubuntu keyring), EFI ResetSystem, a real cloud instance, Secure Boot (out of scope).


### P55. A kernel with NVMe built in boots from an NVMe root without initramfs, 2026-12-01

Of the items P54 listed as not done, booting a `BLK_DEV_NVME=y` kernel was verified. On macOS, with `NEMO_LINUX=build/linux-virt`, `configure_linux_kernel.sh virt` and `build_cps_kernel.sh` were run (`.config` has `NVME_CORE=y`, `BLK_DEV_NVME=y`), and the full LTO link finished using swap (`vmlinux.o` 902 MB, contents changed). Then `make build-qemu`, module reinstallation, and a cloud root rebuild (`./nemo rootfs cloud`) were run.

* The cloud disk without initramfs (`INITRD= ... build_boot_image.sh`) was tested with `DISK=nvme`. The log has no `INITRD=` entry; the kernel probes `nvme nvme0` at 0.04 s, finds `nvme0n1: p1 p2`, and at 0.056 s prints `EXT4-fs (nvme0n1p2): mounted`. All 11 checks passed.
* The rest, rerun with the same kernel, also passed: the 4 Ubuntu test disks (UEFI, U-Boot × GPT, MBR), and the cloud disk on UEFI/virtio, UEFI/NVMe (with initramfs), U-Boot/virtio.
* Not done (carried over from P54): booting qcow2 and vhd themselves, signature verification of the debootstrap-stage packages, EFI ResetSystem, a real cloud instance, U-Boot/NVMe (that U-Boot build's distro boot does not scan NVMe), the same tests on a Linux host.


### P56. nemoOS boots on official Linux 6.18.40 with Ubuntu's kernel config, 2026-12-02

The nemoOS-side changes are the BTF field condition in `module.h` (`#if 1`), `lib/earlycpio.c`'s `EXPORT_SYMBOL_GPL(find_cpio_data)`, and a few lines in arm64 `setup.c` and `process.c`. The official tree was fetched as a worktree into `build/linux-official` (`git fetch --depth=1 ... tag v6.18.40`), `scripts/linux-patches` was applied, and it was tested. The switch of the submodule itself has not been done yet.

* Config: starting from Ubuntu 26.04's arm64 generic config (`linux-buildinfo-7.0.0-44`, for Linux 7.0.14, pinned by hash in `scripts/locks/ubuntu-kernel-config.lock`), `cps_requirements.config`, `ubuntu_exclusions.config`, and `rootdev.config` are layered on (`configure_linux_kernel.sh generic`). No line failed to apply. 8,117 modules, 3,924 built in (previously 1,273 and 3,357). `ubuntu_exclusions.config` disables distro-only inputs (module signing certificate, BTF), debug info, shadow call stacks, UBSAN, `PREEMPT_DYNAMIC`, `NO_HZ_FULL`.
* Core build: `build_cps_kernel.sh --no-modules` (added this time) takes `vmlinux.o` through the NemoCPS pass (190 MB with debug info off, previously 945 MB). The image link failed because `linker.ld` had no boundaries for `__dyndbg_classes` and `__dyndbg` (the Ubuntu config's `DYNAMIC_DEBUG`); adding them fixed it.
* Boot stalled in `init_encrypted` (`ENCRYPTED_KEYS=y`). Narrowed down in the following order.
  1. `initcall_debug` found the last initcall. Skipping it reaches `Run /init`, but `/init` produces no output, and `rdinit=/bin/sh` shows no start message either.
  2. vCPUs were sampled through the QEMU monitor (`info registers -a`, PC converted with `llvm-symbolizer`). 3 CPUs were in `nemo_cpu_idle`; one CPU was at EL0 with the low 12 bits of PC always `0xde8`. The entry point of the initramfs's `ld-musl-aarch64.so.1` is `0x69de8`. It never got past the first instruction.
  3. The initial hypothesis `HZ=1000` (timer storm) was refuted: `HZ=250` stalled at the same point.
  4. Among the options not in the existing config and only in Ubuntu's, `ARM64_SW_TTBR0_PAN` was suspicious. This software PAN switches TTBR0 on entry and exit in `entry.S`, but nemoOS's vectors do not (confirmed in the source that there is no TTBR0 handling). It is documented that TTBR0 is left pointing at an empty table when returning to user mode.
* Fix: `cps_requirements.config` got `# CONFIG_ARM64_SW_TTBR0_PAN is not set` added (hardware PAN `ARM64_PAN` stays enabled). With the same config (`HZ=1000`, no blacklist), `nemoOS-user#` appears after 6.6 s. The `init_encrypted` stall had the same cause (UMH's `modprobe` stalled at the same entry point).
* Not done: adding TTBR0 handling to nemoOS's entry and exit to support software PAN (CPUs without hardware PAN would lose user-access protection), building the 8,117 modules, making rootfs modules and an initramfs with the new kernel, UEFI and cloud tests, LTP, the submodule switch, verification on a Linux host.


### P57. The official tree and the Ubuntu config became the default of `./nemo build`, 2026-12-02

The `linux/` submodule was switched to kernel.org stable `v6.18.40` (`221fc2f4d`) (`.gitmodules`: kernel.org, `shallow`; kernel.org accepts a shallow fetch of a single SHA, 276 MB). `./nemo build` configures the `generic` board (Ubuntu config + `cps_requirements.config`, `ubuntu_exclusions.config`, `boot_drivers.config`). P56's experiment was verified end to end on the real path.

* Build (M4, 16 GB): CPS kernel + 8,352 modules about 50 min, native kernel + modules about 25 min, image link 25 s. The core full-LTO link took 342 s. Link memory: `ld.lld` peak RSS 8.3 GiB, peak `footprint` 20 GB (system swap barely grew). The previous config (with debug info) had a 36 GB footprint. README's requirement was changed to RAM+swap 24 GB. Modules are 1,054 MB (no debug info); the build tree is `.cps` 4.8 GB, `.native` 3.4 GB.
* The first module build failed in `kernel/gen_kheaders.sh` (`IKHEADERS=m`) with `tar: Option --sort=name is not supported`. It is a macOS bsdtar problem; `gnu-tar` was put on the PATH of `nemo_use_gnu_sed` and `./nemo setup` installs it (the feature was not removed from the settings).
* With the new kernel, `./nemo rootfs` failed quietly (`debootstrap: not found`). The guest log's `TLS: server certificate not trusted` was because the clock read 1970. The cause was Ubuntu's `RTC_DRV_PL031=m` (on the UEFI path this was masked by the built-in `rtc-efi` supplying the time). `boot_drivers.config` (the new name of the former `rootdev.config`) got `RTC_DRV_PL031=y` added.
* Tests (QEMU, HVF, edk2 and U-Boot): all 4 boot combinations (UEFI, U-Boot × GPT, MBR; Ubuntu test disk) passed. The 11 cloud checks passed on UEFI/virtio, UEFI/NVMe (with initramfs), UEFI/NVMe (no initramfs), **UEFI/virtio-scsi (no initramfs)**, U-Boot/virtio, UEFI/virtio/MBR (`boot_disk.sh` gained `DISK=scsi`). The cloud initramfs is 103 MB (initramfs-tools' `MODULES=most` carries the new module set).
* Not done: iSCSI boot (OCI's boot-volume attachment method; an iBFT is present: `open-iscsi` and the initramfs network config do not exist yet), LTP baseline comparison, verification on a Linux host, software PAN support, cleanup of `build/linux-virt` (the fork-based tree).


### P58. The cloud image finds its iSCSI boot volume through the iBFT (OCI), 2026-12-02

On Oracle Cloud (A1) the first image stalled at `(initramfs)`. What was read from that instance's `(initramfs)` shell: no disk controller on PCI (virtio-GPU, xHCI, Mellanox ConnectX VF, 24 empty PCIe root ports); `/sys/block` held only `loop*` and `zram0`, and no SCSI host was visible to `lsblk` either. The console's boot-volume attachment was iSCSI, and `/sys/firmware/acpi/tables` contained `iBFT`. Only the firmware could read that disk, to load GRUB and the kernel; the kernel could see nothing (the initial guess of a missing virtio-scsi driver was a wrong hypothesis: if a virtio-scsi device existed, `0x0008` would have to appear on the virtio bus even without a driver, and it did not). At this point the kernel had `ISCSI_*`, `SCSI_VIRTIO`, `HOTPLUG_PCI_PCIE` disabled.

* Kernel: the Ubuntu config keeps `ISCSI_TCP`, `SCSI_ISCSI_ATTRS`, `ISCSI_IBFT` as modules and `SCSI_VIRTIO` and `HOTPLUG_PCI_PCIE` built in (since P56).
* Image: `open-iscsi` was added to the cloud profile. Ubuntu's initramfs script (`scripts/local-top/iscsi`) reads NIC and target from the iBFT via the command-line `iscsi_auto` and logs in with `iscsistart -b`; if `iscsi_auto_skip_initramfs_networking` is set, machines without an iBFT skip network setup. Both arguments were added to the default command line of `build_boot_image.sh`. There is no cloud-specific code.
* Verification (QEMU): the initramfs contains `iscsistart`, `iscsi_tcp`, `libiscsi`, `libiscsi_tcp`, `scsi_transport_iscsi`, `iscsi_ibft`, `mlx5_core`, and the initiator name. On QEMU without an iBFT, boot is neither delayed nor broken (all 11 cloud checks passed).
* Not done: the iBFT path in real operation (QEMU's edk2 has no iBFT: it can only be verified on OCI), an initiator test against a local iSCSI target, whether `iscsid` takes over the session after boot.


### P59. Package sources were written as `UNAVAILABLE` (found on OCI), 2026-12-02

On OCI the first boot succeeded (iSCSI path, P58) and `sudo apt update` returned 404 from every repository. The suite in the sources list was `UNAVAILABLE`, `UNAVAILABLE-updates`, `UNAVAILABLE-security`. Reproduced on QEMU with the same image (not an OCI problem). Cause: on first boot cloud-init writes `/etc/apt/sources.list.d/ubuntu.sources` from a template, asks the `lsb_release` command for the release name, and writes `UNAVAILABLE` when the image lacks that command. `/etc/lsb-release` (`base-files`) contained `DISTRIB_CODENAME=resolute`. The cloud profile installed with `--no-install-recommends`, so `lsb-release` was missing.

* Fix: `scripts/locks/cloud-rootfs.lock`'s `CLOUD_PACKAGES` gained `lsb-release`.
* Test: 3 checks were added to `test_cloud_image.sh` (sources use the release name, no `UNAVAILABLE`, `apt-get update` runs without errors). On the pre-fix image 3 failed (`0`, `2`, `8`); after the fix all pass. For debugging, a `RUN="command"` env var (runs one command and exits) was added.
* Why this defect went unnoticed in tests until now: the tests never ran `apt` even once.
* Not done: time synchronization (NTP) configuration, verification of OCI's real instance-metadata features (e.g. iscsid's session takeover).


### P60. When a call chain exceeds the limit, only that task is killed, 2026-12-02

A module that recurses inside the kernel to a set depth (`tools/modules/stack-depth-test`) was used to measure how far nemoOS's call chains go (QEMU, HVF, 4 cores). The same source was built for the CPS kernel and for the native kernel and booted into the same initramfs.

* Native Linux (16 KB stack): depth 100 gives a correct total; 200, 400, 1000, 10000 all end in `Kernel panic - not syncing: kernel stack overflow`.
* nemoOS: 100, 1000, 10000, 30000 all gave a correct total (at depth 30,000: `[NEMO-ARENA] frame heap: 4096 KiB`). At depth 60,000 and above the frame heap (`NEMO_HEAP_BYTES`, 16 MiB, static) ran out and the guest hung.
* How it hung: when a chain could not get a frame, the call stubs (`nemo_cps_heap_call`, `nemo_cps_alloc_resume`) retried the caller on the same core (`enqueue_task_here`), and interrupts (`dispatch_gic_irq`) also could not get a frame from the same pool and emitted `[NEMO-FATAL] ... failed to allocate CPS frame` 830,000 lines in 3 minutes. It was a storm, not a panic, which made the cause hard to read.

What was fixed (`src/Support/support.c`):

* **Per-chain limit.** The sum of over-the-stack frames (segment and heap frames) is appended by the chain into the bridge frame's spare 8 bytes (+56) (`nemo_chain_weight`). When the sum reaches `NEMO_CHAIN_BUDGET` (half the heap, 8 MiB), a chain that requests a frame gets `nemo_cps_starved_frame` to start Linux's `make_task_dead(SIGKILL)` as the child of that call. The chain's frames and segments are returned by `do_task_dead` through the same path as when any other task dies.
* **Interrupt reserve.** Task chains cannot use the last 2 MiB of the heap (`NEMO_HEAP_RESERVE`) (the allocator sees `nemo_chain_alloc` and stops the bump pointer there). The last 16 of the segment depot (`NEMO_SEGMENT_FLOOR`) are also not taken by over-the-stack task chains. Interrupt chains and chains that kill tasks use the reserve.
* **Sizing.** `NEMO_HEAP_MIB` and `NEMO_SEGMENTS` can be changed with `-D`. Sizing them proportionally to RAM at boot was not done. The heap and the depot are part of the image, so their sizes are fixed at link time; setting them at boot would require reserving memory in Linux's mm (ADR 007).

The first, wrong design found during diagnosis was corrected. At first it was "kill chains deeper than 2048 frames", but although the culprit died (`do_task_dead pid 95 freed 49449 frames`), the shallow chain's pid 1 (the shell) kept starving as `starved retry pid 1 depth 7`. The cause: the allocator returns freed frames only to their own size class (the object-allocator comment in `support.c` notes it deliberately did not do the opposite), and the culprit's 320-byte frames filled the heap. If a chain stops at the cap before the heap is exhausted, the remainder is left without a size class, so the cap was made per-chain.

Test: `./nemo test stack` (`scripts/test/test_stack_depth.sh`). nemoOS is run at depths 100, 1000, 10000, 20000 and the totals are checked, and it is verified that after the depth-4,000,000 `insmod` exits with status 137 the console, creation of 300 processes, and a file-tree walk still run, and that there is no `[NEMO-FATAL]` and no panic. `CONTROL=1` verifies that the native kernel is fine at depth 100 and hits the above panic at 200. 6 consecutive runs, all 12 checks passed. LTP smoke: 0 failures, `allocerr=0`.

Found while building the test:

* Console output interleaves. At the moment one core writes `Killed` and the prompt, another core writes the `[NEMO-ARENA]` report directly to the UART, so the characters interleave (`[NKEMiO-lAlReEdNA]`) and the driver waiting for the prompt stalled. `scripts/run/console_script.py` sends an empty line if no prompt appears within 20 s, to get a fresh prompt. The interleaving itself was not fixed.
* A task that dies during module init leaves the module in `COMING`, so an `insmod` with the same name waits for it to finish. Same behavior as Linux's oops.
* `_printk_sync` output does not remain in `dmesg`.

LTP, the default scenario on the HVF guest (4 cores, solo runs), the image before this change against the image with it:

* The kirk totals are the same: 2583 passed, 0 failed, 0 broken in both. Neither shows `frame heap exhausted`, a restart, an RCU stall or an allocation error, and the high-water marks match (256 of 256 segments, a 2 MiB heap).
* `./nemo ltp` had been starting the guest under TCG because it did not pass the machine and CPU the script needs; it now does. A first suspected regression in `sendmsg03` (2.6 s against 150 s) is bimodal: the image before the change takes 143 s alone too.
* `mtest05` (`mmstress`) fails in both images (`fail`, rc 1). Before the change it failed in 0.2 to 0.3 s in both of its full runs. With the change it did so in one full run, and in four others `mmstress` ran 30 minutes (1,827 s) before failing, with all four cores busy in EL0. In the 30-minute run the scheduler's own `[NEMO-ANOM]` line reports one `mmstress` task of rank 1 that waited 1,827,345 ms on run queue 2. Runs of both images also contain rank-1 tasks that waited 2 to 15 s (`msgstress01`, `exit_group01`), so the starvation exists without this change; whether the change makes the long case more frequent (4 of 5 against 0 of 2) is not established, and the code it touches (frame allocation) is not on that path: no run printed a starved frame. 400 consecutive `mmstress` runs started directly on a fresh boot of the new image all failed in under 2 s; the long case appears when kirk is the parent of each run (a loop of `kirk --run-pattern ^mtest05$`). The cause is the group level's placement, found and fixed in P61.

Not done: measuring the performance impact (over-the-stack calls add a few reads of `nemo_chain_weight`), handling the case where the chain exceeding the limit is the sum of several tasks rather than one task (it just retries).

### P61. A task placed in a cgroup's level waited behind one whose key lay below the level's floor, 2026-12-03

Symptom (P60): in a `mmstress` run one thread waited seconds to 30 minutes for a core while the other three cores spun in EL0. A loop of `kirk --run-suite mm --run-pattern ^mtest05$` on a fresh boot reproduces it within minutes (`[NEMO-ANOM]` lines with waits of 2.5 to 98 s, six in one 769 s run).

Method: lldb on the QEMU gdb stub of a stalled guest, reading each core's run queue, its group nodes and the keys of the tasks; then temporary trace points (not kept) on a placement below the level's floor, on a floor jump, and on a node's creation.

* In the stalled guest (core 1) the running `mmstress` main had key `1e8ef187d4`; the group node's floor, and the key of the waiting thread (new, `vruntime` 0), were `2b81b971ed`: 55.6 s ahead of the main. Nothing else was queued there. The main called `sched_yield` about 40 million times in 20 s, and each time it came back first.
* A level's heap orders by key alone (`nemo_runq_before`), and `sched_yield` moves no key, so a task below the floor is picked again and again until its key has run up to the floor. A task placed at the floor waits that long.
* The trace points show the condition: `nemo_group_insert` re-queues a task whose key is 1.2 to 36 s below the level's floor, with the level empty, and `[NEMO-ANOM]` waits of 3 to 57 s follow in the same runs. Floor jumps of 1 to 6 s alone are normal (a task that ran that long and came back). That the floor was raised past the running task's key by another core taking an entry (steal) while it ran is what the pattern shows, but it was not isolated.
* The cause is an asymmetry. The root level places a woken or new task against the average that counts the running task (`nemo_key_at_lag`, `nemo_runq_avg` with its curr), and the preemption test of a group level counts it (`nemo_group_preemptible`); `nemo_group_insert` placed a task, and a node in its parent, at the level's average without it, which is the floor when the level is empty.

Change (`src/Support/support.c`, no behaviour added elsewhere): `nemo_lv_add_curr` is the curr arithmetic that `nemo_group_preemptible` had inline, taken out; `nemo_lv_avg_curr` is a level's average with the entity running under it counted. `nemo_group_insert` places a task in its group's level and a node in its parent's level against it.

Result (HVF guest, 4 cores):

* The `mtest05` kirk loop: 228 runs, each 0 to 1 s, up to pid 15,781 with no `[NEMO-ANOM]`, `[NEMO-FATAL]` or Oops. Before the change the same loop printed `[NEMO-ANOM]` lines with waits of 2.5 to 57 s within its first 1,900 pids.
* `./nemo test stack`: all checks passed.
* LTP, the default scenario: totals up to `fs_bind` 2583 passed, 0 failed, 0 broken, 0 skipped, as before the change; no `frame heap exhausted`, restart, RCU stall or allocation error; the frame heap high-water is 2048 KiB. `mtest05` fails in 0.13 s (rc 1, as before). The only `[NEMO-ANOM]` lines are two `offense` tasks of `sched_football`, real-time (rank 0) tasks that wait 4.9 s for the length of the test, which passes.
* The full run then ended in `controllers` at its 5,400 s budget, inside `memcg_stress`, which had started at 4,022 s. That test sleeps 15 minutes twice by design (`RUN_TIME`, `TST_TIMEOUT=2100`), so it needs 30 minutes alone; run alone with a 2,700 s budget on the image with this change it passes in 30 m 2 s (2 passed, no `[NEMO-ANOM]`, no failure). It had been taken for a hang because kirk prints a test's output only when the test ends and the 420 s runs that were tried first could not have finished.

* The whole default scenario, run to its end with a 16,000 s budget (the image with this change): it finished in 7,522 s (125 min; `memcg_stress` is 30 of them). Kirk totals 20,115 passed, 95 failed, 109 broken, 575 skipped, 354 warnings. No `[NEMO-FATAL]`, Oops, panic, restart, RCU stall or allocation error; `cpuhotplug` (where the earlier 7.3 run hung) ran through. `[NEMO-ANOM]`: seven lines, five of them the real-time `sched_football` tasks and two `msgstress01` (rank 1, 2.8 and 4.9 s), which P60 already found in the image before this change.
* `controllers`, the suite that builds the group nodes this change touches, was run alone on the image before the change and compared test by test with its part of that full run: 347 tests, the same result in each, and the same sums but one (12 failed, 7 broken, 53 skipped, 317 warnings sub-results; the failed are one each of the 12 `cpuset_*` tests, the broken are `cgroup`, `memcontrol02` and the five `cpuacct_*`). The one sum that differs is the passed sub-results of `cgroup_xattr`, 3,507 against 3,474. That count moves from run to run: run alone, three times each, it is 647, 674, 656 before the change and 638, 683, 638 with it.
* `./nemo ltp full` took 5,400 s as its budget and "up to 90 min" as its time, which ended the full run in `controllers`; they are 10,800 s and "about 2 h" now.

Which raised the floor past the running task was measured afterwards (2026-12-03), on the fixed image with a temporary trace, reverted: each placement into a level whose running task is a task of that level logged the level's floor against that task's key, with who raised the floor last (the stealing core, or a core taking its own) and how the running task's key stood against the floor when it was taken. The loop was `kirk --run-suite mm --run-pattern ^mtest05$` run 200 and 150 times on 4 cores, with no `NEMO-ANOM` and a steady 2.7 s per run.

* The floor was more than 1 ms above the running task's key at 3,279 of 22,579 placements (14.5%) in the first loop; 3,072 of them had a floor last raised by a core taking its own queue's first task and 207 by a steal. In the second loop, 3,232 of 19,024, 160 of them by a steal. The inference that a steal does it is therefore true of about 6% of the cases, not of the stall.
* Gaps seen were from 0.1 s to 104 s; the 44.8 s ones were repeated placements into one state (the same gap on consecutive placements); with the average counting the running task they placed no task above it.
* Of 69 logged cases (the first 40 of each kind, not all), in 60 the running task had been taken with its own key below the floor, by about the size of the gap. The floor is the key of the last task taken and only rises; a task queued below it (a woken task placed at the average less its lag, or a task requeued with the key it left with, `sched_yield` not moving it) is taken without raising it. A running task below the floor is the usual state of the level, as an entity below `min_vruntime` is in Linux, and what went wrong was the placement not counting it.
* Not done: a case with the floor raised past a task that was taken at the floor, the only one a steal could cause; none was separated out of the logged ones.

### P62. Tasks of a cgroup stayed on one core while others were idle, 2026-12-03

Symptom: in the full run of P61, `hackbench01` printed `[NEMO-ANOM]` lines for tasks that waited about 2 s on a run queue while other cores were idle. `msgstress01` printed the same in the full run (2.8 and 4.9 s).

Method: the report of a long wait (`nemo_runq_note_wait`) was extended with what every core was doing at that moment (its queue length, the level it last took from, and how long it had been idle: `idle_since`, `idle_last_ticks`, `idle_ended`), then the `hackbench01` run was repeated until a wait showed.

* An idle core had ended its idle a few milliseconds before, not seconds. A lost wake-up of an idle core (the first hypothesis) is therefore not the cause; that hypothesis was refuted by this data.
* The waiting tasks were tasks of an autogroup or a cgroup, which sit in a group node's level and not in the root heap. The busy-core balance (`nemo_runq_balance`, every 64 ms) moved only root entries (tasks of no group), and an idle core steals from the root heap of the busiest queue. A group's tasks could be taken by neither, so a group that began on one core stayed there while the others went idle.

Two attempts failed before the change that was kept: taking the first entry of a group's level (13 s waits remained, the entry taken was the one about to run), and a different placement of a forked task (worse, and removed together with the per-share load array it needed).

Change (`src/Support/support.c`): `nemo_runq_balance` calls `nemo_runq_balance_tasks` (the earlier body, unchanged) and `nemo_runq_balance_groups`. For each other core, for each of its group nodes at the root, the group's weight on that core (`sum_w`) is compared with the same group's weight on this core (`nemo_gnode_find`, plus what is running of it). If the difference is within 2 nice-0 tasks or the imbalance percentage `NEMO_BALANCE_IMBALANCE_PCT`, nothing moves. Otherwise tasks are taken from the end of the group's level (the ones that would wait longest), skipping those that are hot, pinned or disallowed here, until half the difference has moved, and pushed to this core's root queue. `nemo_group_detach` removes a node left empty and re-weights the group on that core (`nemo_gnode_reweight`: a group's `shares` split by load).

Result (HVF guest, 4 cores): `hackbench01` runs without a wait above the report threshold; `./nemo test stack` passes.

Limits:

* A group inside a group (nested) is not balanced; only a group whose node is at the root is.
* `memcg_stress` consumes all memory by design and the global OOM killer then kills kirk (exit 137). It is skipped (`SKIP_TESTS` in `scripts/run/run_ltp_suite.sh`), which also takes 30 minutes from the full run.
* `mtest05` fails with rc 1 in 0.13 s: the guest's libc is musl, whose `sbrk` returns ENOMEM for a nonzero increment, which the test treats as a failure. It is not nemoOS.
* `msgstress01`'s slow runs follow the host timer: HVF sleeps of 1 ms take 1.6 to 1.8 ms, and the native kernel in the same guest shows the same.
- The full default scenario on the tree after P62 (2026-12-04, HVF, 4 cores, `memcg_stress` skipped): 95 min (23:44 to 01:19). Kirk totals 20,170 passed, 104 failed, 113 broken, 575 skipped, 357 warnings. No `[NEMO-FATAL]`, Oops, panic, restart, RCU stall or allocation error. `[NEMO-ANOM]`: 48 lines, all `sched_football`'s real-time `offense`/`defense` tasks waiting about 5 s, as in P61.

### P63. The 189 tests that did not pass, against the native kernel, 2026-12-04

The 91 failed and 98 broken tests of that run (kirk status `fail` and `brok`, 189 tests) were run again in the same guest on the native kernel (`linux/.native`), in six groups of 32 (one command line of all 189 names, 2,300 characters, left the guest's shell waiting for the rest of the line).

* 172 fail or break on the native kernel too. They are the guest's, not nemoOS's.
* 16 pass or skip natively but failed in the full run: `acl_*` (4), `dio06` and `memcg_*` (11). Alone on nemoOS they give the native result (pass; `conf` for `memcg_*`), so what failed them was the state earlier tests had left.
* One differs: `starvation`.

Two causes among the 172 were in this tree's configuration and not in the guest:

* **vfat mounts: about 70 tests, `mount(/dev/loop0, ..., vfat) failed: EINVAL`.** The kernel's console says `FAT-fs (loop0): IO charset iso8859-1 not found`. `FAT_DEFAULT_IOCHARSET` is `iso8859-1` and `NLS_ISO8859_1` was `=m`, which an initramfs with no modules cannot load. `scripts/kernel/config/boot_drivers.config` now has `CONFIG_NLS_ISO8859_1=y`. After it, of the 189, 107 no longer fail (95 pass, 12 `conf`) and 82 still do; every one of those 82 but `starvation` fails on the native kernel too.
* **LTP's modules: about 10 tests, `insmod` exit 8 (ENOEXEC).** The kernel logged `version magic '6.18.40-gd765c51255eb-dirty ...' should be '6.18.40-dirty ...'`. `build/ltp-modules` had been built on 2026-11-30 for an older Linux commit; `./nemo ltp` rebuilt them only when the directory was missing. It now compares each set's `vermagic` with `linux/.<kind>/include/config/kernel.release` (`ltp_modules_stale` in `nemo`).

What remains is outside nemoOS and is the same on the native kernel: musl (`sched_setscheduler` returns ENOSYS in `time-schedule01`, `trace_sched01`; `sbrk` in `mtest05`, `sbrk01`, `shmt09`), LTP's cpuset scripts not on `PATH` (12 `cpuset_*`, rc 127), cgroup v1 test scripts (`cpuacct_*`, "Config has exceeded buffer size?"), and the guest's user space (`useradd`, `unshare`, `ldd`).

**`starvation` is the difference.** It pins a parent and a child to one CPU; the child calls `kill(parent, SIGUSR1)` in a loop and the parent must handle a million signals. The native kernel passes in 99 s. On nemoOS the run under kirk ended at its 445 s timeout.

Timing 20,000 / 100,000 / 300,000 signals (the test's `-l`): native 1.9 / 9.6 / 28.7 s; nemoOS 2.6 / 13.0 / 38.3 s from the console's session, so about 7.7 thousand signals a second against 10.5 thousand, and 1,000,000 take 128 s against a runtime of 121 s, so run directly it ends with `TFAIL: Scheduler starvation reproduced`. In a session of its own (`setsid`) 100,000 signals took 131.8 s against 12.7 s in the console's session: 10 times slower, with a task group of two tasks.

**What decides it, measured.** A test program of our own (freestanding aarch64, a shared-memory log of each `kill` and each handler run; not kept) with the parent and child on CPU 0, 20,000 signals:

* native: one `kill` per handler run. The parent preempts at the wake-up; a cycle is 56 µs, nearly all of it the parent's handler, `sigreturn` and `nanosleep`. About 1 cycle in 100 is long (about 1,800 kills), when the parent's lag is used up. 1.78 s in the console's session, 1.81 s in a `setsid` session. `base_slice_ns` from 0.2 to 50 ms, `RUN_TO_PARITY`, `PREEMPT_SHORT` and `NEXT_BUDDY` change nothing; `NO_WAKEUP_PREEMPTION` makes it 61 s. So it is the wake-up check that preempts, not slice protection.
* nemoOS, console's session (root group): one `kill` per handler run too; 2.55 s.
* nemoOS, `setsid` (parent and child in an autogroup): 660 kills per handler run; 31.3 s.

A temporary print of the keys at each wake-up check shows the difference. In the root group the child's key is ahead of the parent's by what it ran (child 30,000, average 27,648, parent 25,296 virtual ns), so the child is not eligible and the parent preempts. In the autogroup the child's key and the parent's are both the level's floor (0 and 0, with 28 to 33 µs run), so both are eligible and the child is kept while its slice is protected: 537 and 2,053 µs of protection left, alternating, 1.3 ms on average, as long as the 1.4 ms cycle.

The child's key does not move because `nemo_lv_add_curr` reads a task running directly under a group level as `nemo_task_vkey(cur)`, `se.vruntime` as of its last accounting. The event loop accounts a task only when it leaves the core (a wake-up does not touch a run queue and the tick does not account a grouped task), so it stands still while the task runs. The root branch (`p->vkey + nemo_pick_vns(p, ran_ns)`) and the group-node branch (`cn->key + ran_ns * 1024 / cw`) of the same function both add `ran_ns`. This replaces what this entry said first, that a later check for the queued parent is missing: a `kill` while the signal is still pending sends nothing (`legacy_queue`), so no later check is made on native either.

Applied (`nemo_lv_add_curr`): for the group level, `*ck = k0 + ran_ns * 1024u / *cw` and `*cdk = nemo_task_dkey(cur, k0)` with `k0 = nemo_task_vkey(cur)`. 20,000 signals in a `setsid` session: 31.3 s to 3.29 s (console's 2.57 s, native 1.81 s), and the decision is "preempt" at every wake-up. `starvation -l 300000`: `setsid` about 395 s (from 131.8 s per 100,000) to 50.7 s; console's session 39.0 s; native 28.7 s.

That does not make `starvation` pass. It ends with TFAIL when 1,000,000 signals take longer than its runtime, which it sets from the CPU's speed (125 s here, 121 s on the native kernel). At 5.9 thousand signals a second a `setsid` session needs about 169 s, the console's session at 7.7 thousand 130 s, native at 10.5 thousand 99 s. What is left is the cost of a signal round trip, 1.45 times native's with two switches in it, and a grouped switch costing about 30% more per signal than a root-group one. Under kirk the test now ends after 162 s with TFAIL (runtime 124 s) where it ended at its 449 s timeout; the `sched` suite is 11 pass and 3 fail (`time-schedule01` and `trace_sched01` fail on the native kernel too), the smoke test and the stack test pass, no restart, no RCU stall.

### P64. What a task in a group costs per switch, and a new task's deadline, 2026-12-04

Kernel instructions per operation (`tools/bench/host/tcg_instruction_trace.py`, 300 round trips, one pipe round trip is two switches), the same operation in the root group (`pipe`) and in a session of its own (`pipeag`, new in `ktrace_guest.py`):

| | pipe | pipeag |
|---|---|---|
| instructions per round trip | 23,961 | 29,421 (+5,460, +23%) |

The extra instructions, by function, sum to about 5,100 in four parts:

* **About 2,200: the switch goes through idle.** A task blocking, or preempted by a woken one, takes the queue's next task without the idle task between (`nemo_switch_take_next`). For a group's node it returns NULL (its comment says so) and the switch is two locked operations, SWITCH_OUT to idle and SWITCH_IN, with `put_prev_task_idle` and another `psi_task_switch` (+600) in between: `nemo_rq_in_*` run 110 instructions per round trip against 0.4. `nemo_switch_take_next` now takes the node's first task, and when what comes next is the node the running task itself belongs to, compares the two one level down (the task's key against the node's first entry, as the group has been charged and the task accounted by then): `pipeag` 29,421 to 27,031 instructions per round trip (`pipe` 23,796), both switches direct. Taking the node alone had left the preempting switch refused, the node key test being 0 against 0.
* **About 2,000: the group's own bookkeeping.** `nemo_gnode_reweight` 482, `nemo_runq_note_top` +369, `nemo_gnode_get` 342, `nemo_group_preemptible` 211, `nemo_group_leave` +176, `nemo_lv_avg_curr` 142, `nemo_note_pick` +151, `nemo_runq_push_at` +145, `nemo_runq_take_at` +101.
* **About 1,300: Linux's class operations.** The switch's own accounting (`nemo_acct_native`) covers the root group only, so `update_curr`, `update_se`, `set_next_task_fair`, `set_next_entity`, `put_prev_task_fair`, `put_prev_entity` run as CPS code (+1,570, less the 111 of `nemo_acct_update_curr`).
* The rest: `update_rq_clock` +238 and the steps of the switch chain.

**A new task's deadline.** The child of a `setsid` test showed `deadline - vruntime` of 722 ms at its start, the parent's 716 ms, both ending at the same absolute deadline (723.1 ms); it fell as the vruntime rose, reached 0.9 ms at n=12000 and from there is a slice (2 ms). `__sched_fork` sets `vruntime` to 0 and leaves `deadline` as the parent's. Linux's `place_entity` (ENQUEUE_INITIAL) then sets `deadline = vruntime + vslice / 2`; nemoOS's NEW step skips `activate_task` with the event loop (`nemo_rq_new_activate`), and nothing else writes `se.deadline` for a task that has not run (only `nemo_acct_update_curr`, at `vruntime >= deadline`). So for a new task the deadline is the parent's absolute deadline until its own vruntime reaches it, as long as a shell has run: its first 700 ms of CPU time. In that time `nemo_note_pick` reads `p->dkey` and `protect_until` from it (`wdkey >= cur_dkey`, the test that keeps the running task, never holds), and `nemo_acct_update_curr` finds no deadline passed. Fixed: `nemo_rq_new_init` sets `se.deadline = se.vruntime + vslice / 2` for a new task.

What is left of the 3,200 instructions (+13%) is the group's bookkeeping (about 2,000) and Linux's class operations (about 1,300), a design cost and not a defect; not touched.

**Full default scenario on this tree** (e66ded1 plus the two changes above; 95 min): passed 22,425, failed 56, broken 26, skipped 802, warnings 353 (the run before the vfat and module fixes: 20,170 / 104 / 113 / 575 / 357). Per test against that run: 0 regressions, 96 fixed, 93 still fail or break (all of them failed before; the environment causes of P63, the 16 that depend on the order, and `starvation`). No `NEMO-FATAL`, Oops, panic, restart or RCU stall; the six `NEMO-ANOM` entries are `sched_football`'s `offense` and `defense`, which wait about 5 s by design. `starvation` is `brok` here at 352 s: the test's runtime comes from a calibration loop that took a fifth of the time it takes in the `sched` suite run alone (28 s runtime against 124 s), so it is killed at a limit no speed of ours reaches; alone it ends at 162 s with TFAIL.
