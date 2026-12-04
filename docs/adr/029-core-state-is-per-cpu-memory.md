# ADR 029: A core's state is per-CPU memory, as many cores as Linux finds

Status: accepted 2026-11-04

## Context

* Per-core state was sized at build time from a fixed core count, and a
  board with more cores than the build was made for ran on as many as the
  build had.
* The state is large: about 520 KB a core (the run queue 320 KB, the inbox
  128 KB). At Linux's own bound (`NR_CPUS`, 512) that is about 270 MB of
  memory fixed at build time.
* Linux decides the number of CPUs at boot: `NR_CPUS` bounds it, the device
  tree gives the possible CPUs, and `setup_per_cpu_areas` gives each
  possible CPU its copy of every per-CPU variable, in its node, and no other.
* Sets of cores were 32-bit values, one word of a task's cpumask.

## Decision

1. **A core's state is one structure, `struct nemo_core`.** Everything nemoOS
   keeps per core goes in it.
2. **The boot CPU's is static; every other CPU's is a Linux per-CPU
   variable.** The boot CPU runs the event loop before Linux has memory or
   per-CPU areas, and `setup_per_cpu_areas` copies the template while that
   loop runs, so its state cannot move there. Linux allocates the others
   for each possible CPU; nemoOS does not touch one until Linux brings that
   CPU up, and keeps it after the CPU goes down, as Linux keeps its own.
3. **A table indexed by Linux's CPU number points at each core's structure**
   (`NR_CPUS` pointers). A CPU's entry is set when Linux first brings it
   up. A core reaches its own through a per-CPU pointer, read through the
   per-CPU offset like `nemo_core_index` (ADR 037). Loops over cores run
   to the highest CPU brought up, not to a build constant.
4. **Sets of cores are cpumasks**: `NR_CPUS` bits, read whole.
5. **The bound is Linux's `NR_CPUS`**, taken from the configuration through
   the generated offsets: one image runs on any number of cores up to it.

## Consequences

* Memory follows the board: about 520 KB for each possible CPU, in its node;
  the boot CPU's per-CPU copy of the structure goes unused.
* The pointer table and the cpumasks are small (4 KB and 64 bytes at
  `NR_CPUS` 512).
* A core's own state costs what it costs now: the per-CPU offset and one
  load. Another core's state costs one more load, through the table.
* A CPU past `NR_CPUS` is one Linux does not bring up, as on native.
