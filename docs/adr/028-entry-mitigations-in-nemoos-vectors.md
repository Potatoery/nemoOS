# ADR 028: Linux's entry mitigations run in nemoOS's vectors

Status: accepted 2026-11-01 (commit 53892f2)

## Context

* Linux mitigates part of Spectre and Meltdown in `entry.S`, which nemoOS
  replaces (ADR 008):
  * Spectre-BHB: vector variants that run a branch loop, `clearbhb` or a
    firmware call before the first indirect branch from EL0;
  * KPTI: trampoline vectors and an exit that switch TTBR1 between
    `tramp_pg_dir` and `swapper_pg_dir`;
  * Spectre-v4 on CPUs without SSBS: a firmware call on every entry and
    exit (`apply_ssbd`);
  * MTE: the asynchronous tag-check fault EL0 caused is noticed at entry
    and cleared at exit.
* Linux picks per CPU. In this tree (6.18.40) `spectre_bhb_enable_mitigation`
  does not read `mitigations=off` or `nospectre_bhb`, so on a CPU with a BHB
  means (Cortex-A76 and later; QEMU `cortex-a76`, `cortex-a710`) it installs
  its own vector table in `VBAR_EL1` regardless of the command line. nemoOS
  then stopped in `start_kernel`, on every such CPU.
* `this_cpu_set_vectors`, which writes `VBAR_EL1`, is static and inlined into
  `spectre_bhb_enable_mitigation` when its file is compiled: there is no
  function left to split at the boundary.

## Decision

1. **A write of `VBAR_EL1` in Linux's C is a call to Support.** In its
   boundary stage the pass replaces each `msr vbar_el1` inline assembly with
   a call to `nemo_vbar_el1_write`, as it already treats `sp_el0` as
   `current`. Support installs nemoOS's table of the slot Linux chose (one
   of the three 2 KB slots of `__bp_harden_el1_vectors`). Linux's choice and
   its record of it (`this_cpu_vector`) stay its own.
2. **The variants are assembled from Linux's macros in
   `tools/linux-shim/nemo-vectors.S`** (ADR 027's shim, with entry.S's
   recorded command). Linux's alternatives patch them as they patch
   `entry.S`: the loop count, the firmware conduit, the capabilities. What
   `entry.S` keeps in local macros (`tramp_map_kernel`, `apply_ssbd`,
   `check_mte_async_tcf`) is written into the shim as Linux has it.
3. **nemoOS's trampoline takes the place Linux maps.** `linker.ld` puts it
   first between `__entry_tramp_text_start` and `__entry_tramp_text_end`, in
   the order of `enum arm64_bp_harden_el1_vectors`, so `TRAMP_VALIAS + 2 KB *
   slot` -- Linux's `this_cpu_vector` under KPTI -- names nemoOS's table, and
   Linux's `map_entry_trampoline` maps it. Linux's own trampoline follows,
   unmapped; only its `ret_to_user` enters it, which nemoOS does not run.
   nemoOS's return to EL0 leaves through the trampoline under Linux's
   `ARM64_UNMAP_KERNEL_AT_EL0` alternative, as `kernel_exit` does.
4. **The per-task entry and exit work is called from `nemo_el0_trap` and
   `nemo_el0_leave`** (the shim's `nemo_el0_entry_work`,
   `nemo_el0_exit_work`): the SSBD firmware call and the MTE fault check
   and clear.

## Alternatives

* **Boot with `mitigations=off` where Linux selects a variant.** It does not
  stop BHB in this tree, and it would leave real CPUs unmitigated.
* **Split `this_cpu_set_vectors` by name.** It is inlined before the pass
  runs; making it `noinline` is a change to generic Linux code (ADR 006).
* **Restore nemoOS's `VBAR_EL1` after Linux writes it.** That repairs Linux's
  effect afterwards, and an exception in between enters Linux's vectors.
* **Run Linux's `entry.S` vectors.** They lead to `kernel_entry`, which
  assumes Linux's stack and context model, not the event loop's.

## Consequences

* nemoOS boots where Linux selects a BHB variant (Cortex-A76 and later), and
  the isolation `kpti=1` asks for is real.
* The firmware and `clearbhb` BHB slots, and SSBD's firmware call on each
  entry and exit, are Linux's sequences but have not run: no QEMU CPU selects
  them.
* The shim carries copies of `entry.S`'s local macros. A Linux update that
  changes them changes nothing nemoOS links against, so it has to be
  followed by reading `entry.S`; `linker.ld` asserts that the trampoline
  comes first and fits the pages Linux maps.
* The pass finds one boundary by instruction (`msr vbar_el1`), not by
  function: an inline write Linux adds elsewhere is routed the same way.

## Measured

* On QEMU `cortex-a76`, LTP's syscalls give the same result as the native
  kernel for all 1,526 tests.
* Under HVF, the full scenario with `kpti=1` differs from the default only in
  a test known to fail on `/tmp` space.
* `/sys/devices/system/cpu/vulnerabilities` reads as on the native kernel on
  every CPU tried: HVF, `cortex-a76`, `max`, and Cortex-A72 under TF-A.
