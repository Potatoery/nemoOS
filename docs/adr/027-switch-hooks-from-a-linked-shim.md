# ADR 027: The replaced switch's Linux hooks run from a linked shim

Status: accepted 2026-10-25 (commits f2abb6f and b847d55)

## Context

* nemoOS's switch (Support's run-queue operations and the event loop's
  dispatch) replaces `context_switch` and arm64's `__switch_to`. Those run
  hooks that are inlines of Linux's headers, or static functions of
  `arch/arm64/kernel/process.c`:
  * `prepare_task_switch`: perf, `rseq_preempt`.
  * `context_switch`: `membarrier_switch_mm`, `switch_mm_cid`.
  * `__switch_to`: hardware breakpoints, SSBS, CNTKCTL_EL1, POR_EL0, GCS,
    MTE, SCTLR_EL1's per-thread bits, TPIDRRO_EL0, a `dsb ish`.
  * `finish_task_switch`: perf, the block plug's cached time.
* Without them, perf, rseq, membarrier, mm_cid and PR_TSC_SIGSEGV break
  where LTP does not look (P29, P32).

## Decision

1. **The hooks are in `tools/linux-shim/nemo-switch-hooks.c`, compiled with
   Linux's headers.** `nemo_switch_hooks(rq, prev, next)` runs them in
   Linux's order, calling the inlines and the global functions as Linux has
   them.
2. **`process.c`'s static helpers are written into the shim as Linux has
   them.** These are ssbs, cntkctl, POE and GCS: Linux exports no way to
   reach them.
   * Where Linux reads `current`, the shim reads `prev`. nemoOS installs a
     task on a core apart from running Linux as it, so `current` there may
     be either task.
3. **What is per CPU follows only a switch made on rq's own CPU.**
   * This covers perf's contexts, the concurrency IDs and the registers.
   * The membarrier state is synced from `next`'s mm whatever ran before,
     since nemoOS keeps no `active_mm` to compare.
   * The FP/SIMD state stays with nemoOS: it is saved where a task leaves
     its core.
4. **`scripts/kernel/cps_lto_ld.sh` compiles the shim and links it into
   vmlinux.o.**
   * It uses the command kbuild recorded for `kernel/sched/core.o`, as
     `gen_linux_offsets.sh` compiles the offsets.
   * The pass transforms the shim with the kernel (ADR 003).
   * Support's run-queue operations call `nemo_switch_hooks` after PSI.
5. **An inline the switch needs is added to the shim, never copied into
   Support.**
   * This is build configuration under ADR 006, not a change to Linux's
     tree.

## Alternatives

* **Copy into Support through offsets.** Every copy is Linux's logic
  restated against offsets; `switch_mm_cid` alone makes that untenable.
* **Patch Linux to export the helpers.** This is a change to generic Linux
  code (ADR 006 §3.6).
* **Call `__switch_to` itself.** It ends in `cpu_switch_to`, which changes
  the machine stack.

## Consequences

* Measured against the switch without them:
  * four threads on four CPUs have mm_cid 0-3, where they had -1;
  * rseq aborts 250 in 2 s, as native, where there was 1;
  * membarrier IPIs 10,000 of 10,000, where there were 0;
  * task-clock equals CPU time;
  * beside a PR_TSC_SIGSEGV task, another reads the counter 20 times in
    129 ns (native 103), where it took 1,752.
* A pinned pipe round trip costs 13,426 -> 13,786 kernel instructions.
* The LTP default scenario has no new failure.
