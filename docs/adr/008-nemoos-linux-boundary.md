# ADR 008: nemoOS brings in only what it replaces

Status: accepted 2026-09-23. `scripts/kernel/count_linux_overrides.sh` counts 0 `--wrap`s
and shadows of Linux symbols, so the list in section 3 is what the code does.

## 1. Context

nemoOS is two things: a symmetric event-loop kernel (stackless in the sense of
ADR 001 decision 5), and Linux
CPS-transformed from **all** of its source (ADR 002, ADR 003). ADR 003 removed
the synchronous/asynchronous split because defects arise where transformed and
untransformed code meet. At this boundary the root-cause defects sat at the
patch points that had grown there: overrides, `--wrap`s, name-based pass
rewrites, guards, and code that repairs Linux's state.

## 2. Decision

**nemoOS brings in exactly the parts of Linux it replaces, through one
explicit interface. Everything else is Linux's own code, transformed, doing
its own job.**

1. **No patches.** No shadow, `--wrap`, pass rewrite, guard, substitute value
   or state fix-up exists to make Linux work. When removing one breaks
   something, the fix goes into the boundary of section 3 or into the pass,
   never back into a patch.
2. **What is replaced is replaced whole.** A replaced part keeps the
   contract Linux expects of it, including the obligations the original
   performed on the way out (for scheduling: what `finish_task_switch` does
   for a dead task).
3. **Linux creates Linux's objects.** Tasks, pids, credentials, mm: made and
   destroyed by Linux's own paths (`copy_process`, `user_mode_thread`,
   `release_task`), not assembled by nemoOS.
4. **The pass is part of nemoOS, not a patch.** Transforming every function
   and recording what the runtime needs (e.g. each function's frame size)
   is its job. Rewriting a Linux function by name is not.

## 3. What nemoOS replaces

| part | nemoOS provides | Linux keeps |
|---|---|---|
| **Execution** | the per-core event loop, the TaskFrame slab, the trampoline dispatch | everything that runs on it |
| **Scheduling** | who runs next and when: `schedule`, wake-up, the run queue, and the contract around a switch: `__switch_to`'s (current, the TLS register, the address space, marking FP/SIMD state foreign), `finish_task_switch`'s for a dead task, `schedule_tail`'s for a new one, and runtime accounting (`se.sum_exec_runtime`) | task lifetime, signals, wait queues, timers' semantics, tick-based utime/stime |
| **Hardware entry** | what `entry.S` does in assembly: the vectors saving registers in `pt_regs` order, and `eret`; IRQ delivery into the event loop; boot | everything between, in C: `el0t_64_sync_handler`, `el0t_64_irq_handler` and their `exit_to_user_mode` (syscalls, faults, signal delivery, rescheduling). User state lives in `task_pt_regs`, `thread.uw.fpsimd_state` and `thread.uw.tp_value`; there is no port-side process table (`src/Support/el0.c`) |

Memory management is not on the list (ADR 007). Syscalls are not on the
list: every EL0 syscall goes to Linux through `do_el0_svc`. This absorbs the
phase-3 "sched/mm partitioning" record; ADR 007 reversed its mm half.

## 4. Consequences

* The override count is measured against the size of section 3 by
  `scripts/kernel/count_linux_overrides.sh`.
* The boundary calls Linux through one list in NemoCPSPass
  (`exportForBoundary`): each entry stays linkable by name, and a name missing
  from the kernel module stops the build. No address pins, no `--wrap`.
* Integration placement follows ADR 006 (pass, Support, linker scripts,
  build configuration; zero changes to generic Linux C).

## 5. The boundary at symbol level

### 5.1 nemoOS replaces these; each keeps Linux's contract

| part | symbols | contract |
|---|---|---|
| scheduling | `schedule`, `schedule_preempt_disabled`, `__schedule_bug`, `sched_init`, `sched_init_smp`, `sched_init_dl_servers`, `cpu_startup_entry`, `try_to_wake_up`, `wake_up_new_task`, `do_task_dead` | `do_task_dead` drops the dead task's lazy mm reference, stack and `rcu_users` references as `finish_task_switch` does; each core holds a reference on the mm in its TTBR0, as `context_switch` does |
| scheduler API | `set_user_nice`, `sched_setscheduler_nocheck`, `set_cpus_allowed_ptr`, `wait_task_inactive`, `task_sched_runtime`, `task_cputime_adjusted`, `thread_group_cputime_adjusted` | `set_user_nice` and others are stubs returning 0 |
| hardware entry | `call_on_irq_stack`, `smp_init`, SMCCC (`__arm_smccc_*`, `arm_smccc_1_2_*`) | — |
| native arch routines | pass `getNativeBoundaryAdapter` (uaccess, cache maintenance, `clear_page`, `copy_page`, `map_range`) and the `mem*`/`str*` adapters to `__pi_*` | assembly, cannot be transformed; the adapters are the boundary |
| the pass itself | whole-module transformation, the frame-size stamp, `current`/`smp_processor_id` rewriting (ADR 002 §3.4) | — |
| address space | none: the image runs in TTBR1 and TTBR0 is the user's (ADR 010) | — |

Measured: 4,000 spawns — `mm_struct` stays at 12 (the `do_task_dead` contract
above).

### 5.2 Patches

Superseded by ADR 017: the "EL1 fault retry" mitigation listed here is retired.
