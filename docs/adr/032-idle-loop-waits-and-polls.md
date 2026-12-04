# ADR 032: An idle core waits in wfi and polls before it waits

Status: accepted 2026-10-09; the polling amendment accepted 2026-10-17. What
the idle loop does is part of the switch path of ADR 013.

## 1. An idle CPU waits in wfi and is woken with an IPI

Under QEMU TCG a `wfe` does not sleep, so idle vCPUs spun reading the busy
cores' queues. Measured on starvation, 50,000 rounds: 14.4 s on four
cores, 4.5 s on one, native 4.0 s on both.

**Decision.** As Linux's `cpu_do_idle` and `wake_up_idle_cpu`: the idle loop
waits in `wfi` with interrupts masked -- a pending one ends the wait and is
taken between waits -- and work given to an idle core comes with Linux's own
reschedule IPI (`nemo_kick_idle`, through `arch_smp_send_reschedule`): a task
queued on its run queue and a frame put in its inbox. The idle core marks
itself idling, fences, and looks for work before each wait; the producer
fences after the work's store and reads the mark, so one of the two sees the
other; the first producer to find the mark claims it, so one IPI wakes one
wait. Work no IPI reaches -- an event another core could steal, a task an
idle core could take from a busy one's queue -- waits for the tick
(`HZ_PERIODIC`, 4 ms), as on Linux it waits for load balancing. Cores that
are not Linux CPUs (not brought up, or parked) still wait in `wfe` for the
boot handshake's `sev`.

Measured: starvation, 50,000 rounds, four cores, TCG 14.4 s to 5.9 s, the
whole test passing (112 s); under HVF 1.9 s (native 1.5 s). hackbench
under HVF, twelve configurations: within ±7% of before. The full default
scenario under HVF has no test whose result changed for nemoOS's reasons;
sched_football 8 in 8 under TCG.


## 2. The idle loop polls before it waits (amends §1)

Reason: under a hypervisor both of §1's costs trap to the VMM -- the IPI
is a GIC SGI write, and so is leaving `wfi`.

**Decision.**

* **A core with nothing to run polls for work for up to 100 µs before §1's
  wait** (`nemo_idle_poll`), looking about once a microsecond with `yield`
  between looks, to stay off the cache lines busy cores write. Work found
  then is taken with no exit from `wfi`; after 100 µs the core waits in
  `wfi` as in §1, and work no IPI reaches still waits for the tick.
* **A polling core is `idling` 3**: idle to a wake-up's placement (ADR 013 D4
  queues the woken task there), not asleep to the wake-up's kick
  (`nemo_kick_idle` sends an IPI only to a core in `wfi`, `idling` 1).
  Treated as busy, a polling core was passed over and the woken task waited
  behind a busy core.

**Measured** against native-LTO, HVF, 4 cores, the kernels alternating
(native / before / after):

* wakelat 1 pair, p50 / p99: 8 / 12 µs, 8-10 / 13-15 µs, 2 / 3-4 µs.
* pipe ping-pong, 1 pair, unpinned: 10.5, 3.1-4.1, 2.9-3.0 µs.
* a thread's create, exit and reap: 26-28, 12.4-13.0, 8.3-8.5 µs.
* with polling cores `idling` 3, tpool 4/1/0's p99 is 4 µs in 8 of 8 runs
  over 5 boots (native 16 µs), and its throughput 1.21x native's.

**Costs.**

* **An idle guest** pays for polling in host CPU: QEMU's host CPU over 15 s
  was native 0.50 s, before 0.60 s, after 0.59 s; over 30 s with
  high-resolution timers, native 0.76-0.81 s and nemoOS 0.90-1.02 s.
* **Periodic work.** The poll runs each time a core goes idle after work:
  a 200 µs timer sleep polls for 100 µs (217 K instructions under TCG), so
  a 1 kHz periodic task spends about 10% of its core polling.

Native arm64 Linux 6.18 sends the reschedule IPI to a polling core too: it
has no `TIF_POLLING_NRFLAG`. docs/worklog.md P19 and P20
have the measurements.

**The window adapts (2026-10-19).** Each core's window changes as Linux's
haltpoll governor's does (`nemo_idle_adapt`): it starts at 100 µs; an idle
period longer than the window but not than 100 µs doubles it, to 10 µs
from 0; one longer than 100 µs halves it, to 0 below 10 µs. A core woken by
periodic timers stops polling between them; one woken microseconds apart
keeps its window.

**Measured** as above, and with TCG for the instructions (native / 100 µs
window / adaptive):

* host CPU, a 1 kHz SCHED_FIFO thread per core for 30 s: 6.1-6.5 s,
  19.3-20.1 s, 7.4 s.
* instructions per 200 µs timer sleep: 7.6 K, 234.7 K, 12.7 K.
* ping-pong, 1 pair, unpinned: 10.5, 3.0, 2.3 µs.

Cost: a core idling between periodic timers pays the exit from `wfi` as
native does; with a 250 µs period and no load the wake-up is 94 µs late on
average under HVF (100 µs window 54 µs, native 84 µs;
docs/worklog.md P21).
