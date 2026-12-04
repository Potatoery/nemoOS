# ADR 036: A CPU goes down and comes up again; the two enable methods

Status: accepted 2026-10-07. It extends ADR 009, which makes each core a Linux
CPU.

## 1. Taking a CPU down and up again

Linux's `cpu_down` runs as written, and its dying CPU then owes, from its
idle loop, `cpuhp_report_idle_dead` -- `rcutree_report_cpu_dead`, and the
completion `takedown_cpu` waits for -- and `arch_cpu_idle_dead`, which powers
the CPU off. nemoOS's idle is the event loop, and did neither: the first CPU
taken offline held up every RCU grace period ("Offline CPU 1 blocking
current GP", LTP cpuhotplug02).

* Which core a task may run on is Linux's `is_cpu_allowed`: its cpumask,
  and while a CPU goes down or comes up, a user task only on an active CPU,
  a kernel thread bound to that CPU alone (what `KTHREAD_IS_PER_CPU` goes
  with; the flag itself is in `struct kthread`, kthread.c's own) or with
  migration disabled while it is online, any other kernel thread while it
  is online and not dying. A running task its core may no longer run is
  asked to reschedule at the tick, and leaves through placement rather
  than back onto that core's queue, as `balance_push` makes it leave:
  `balance_push` itself moves nothing here, since it moves only tasks
  Linux has queued (`task_on_rq_queued`), and under ADR 013 D0 none is.
* A task no core may run (bound to the CPU going down) runs on an active
  core, `select_fallback_rq`'s last resort. Linux also widens its cpumask
  there (`do_set_cpus_allowed`, under `p->pi_lock`) and prints "no longer
  affine"; this port's `try_to_wake_up` takes no `pi_lock`, so the task
  keeps its mask, runs elsewhere while its CPU is down, and goes back to it
  when it is up again.
* The idle of a core whose CPU Linux has taken offline reports it dead
  (`cpuhp_report_idle_dead`, run as the idle task), then does what arm64's
  `cpu_die` does short of powering off -- `cpuhp_ap_report_dead`, which
  `cpuhp_bp_sync_dead` on the CPU taking it down waits for ("CPU1 failed
  to report dead state" without it) -- gives the tasks its queue still
  holds to the cores they may run on now, and parks: interrupts masked, no
  Linux work taken (`nemo_core_down_wait`).
* `cpu_psci_cpu_kill`, split out of Linux by the pass like
  `cpu_psci_cpu_boot`, finds the core parked.
* The next `cpu_psci_cpu_boot` for a core that has run before hands the
  parked core its entry again in place of PSCI CPU_ON, which a core still
  on refuses. The core runs it itself, before it counts as up: handed to an
  active core instead, `secondary_start_kernel` ran there and gave that
  core the other CPU's per-CPU offset.
* Powering the core off would not have worked under HVF in any case: PSCI
  CPU_OFF returns there, and native Linux's `cpu_die` then BUG()s.

## 2. The other enable method

Linux's `smp_spin_table_cpu_prepare` releases a CPU into head.S's holding
pen, which this image does not have, and `smp_spin_table_cpu_boot` lets it
out. Both are split out of Linux by the pass, as `cpu_psci_cpu_boot` is:
prepare does nothing, and boot writes `nemo_secondary_boot`'s physical
address to the CPU's cpu-release-addr (Linux's own `cpu_release_addr`, read
from the device tree by `smp_spin_table_cpu_init`) when `__cpu_up` asks --
the same moment and entry as PSCI CPU_ON. A spin-table CPU cannot be taken
down (the method has no `cpu_die`).
