# ADR 037: A core's index is Linux's number for its CPU; a CPU that boots at EL2

Status: accepted 2026-11-01. It extends ADR 009, which makes each core a Linux
CPU.

* **A core's index is Linux's number for its CPU.** nemoOS's per-core state
  -- the per-core queues, the frame caches, the core contexts -- is indexed
  by the number `__cpu_up` gave the CPU (`secondary_data.task`'s `cpu`),
  which the core's entry stores in its copy of a per-CPU variable. It was
  MPIDR's Aff0, which numbers cores only on some CPUs: DynamIQ cores
  (Cortex-A55, A76 and later; Neoverse) put the core in Aff1 and
  leave Aff0 0, and QEMU virt with GICv3 puts CPUs 16 and up in Aff1
  cluster 1. Those cores shared one index.
* **nemoOS reads the per-CPU offset where Linux keeps it**: `TPIDR_EL1`, or
  `TPIDR_EL2` on a CPU with VHE, by Linux's own alternative
  (`ARM64_HAS_VIRT_HOST_EXTN`), wherever nemoOS reads it -- the core index,
  `set_irq_regs`, the KPTI exit's `this_cpu_vector`.
* **A CPU that boots at EL2 runs `finalise_el2`** where `__primary_switched`
  and `__secondary_switched` run it. It finishes EL2's setup for the kernel
  (SVE, SME, GCS, MPAM) and, on a CPU with VHE, moves the kernel to EL2, as
  native Linux does. nemoOS's entry did not call it: on such a CPU the
  kernel ran at EL1 where Linux runs at EL2.
* **Only the boot CPU enters the image.** The boot protocol has firmware
  hold the others (PSCI, or a spin table) until Linux asks for them.
* **The boot CPU is taken down and brought up like any other** (section 4).
  `cpu_psci_cpu_boot` refused CPU 0, so once LTP's cpuhotplug04 had taken
  it down it stayed down.
