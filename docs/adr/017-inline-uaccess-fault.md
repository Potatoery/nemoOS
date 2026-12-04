# ADR 017: Waiting on an inline user-access fault is a CPS call

Status: accepted 2026-10-04

## 1. Context

A user-access instruction that faults is resolved by a page fault, and that
can sleep: mmap_lock, a page lock, I/O. Linux handles it on the stack it
interrupted, so it can sleep there; nemoOS cannot. An EL1 synchronous
exception runs on the core's own stack (`kernel_stacks`), in the middle of a
CPS function's step, and nothing that interrupts that step can park.

The uaccess *routines* already avoid this (`nemo_cps_uaccess`): while one
runs, the fault entry only records the fault and applies `fixup_exception`,
so the routine returns, and the adapter, a CPS function, resolves the fault
by calling `do_mem_abort` as a child that may sleep, then runs the routine
again.

User accesses *inlined* into Linux C (`__put_user_error`, `unsafe_put_user`,
`get_user`, the futex atomics) get none of this: their fault goes to
`nemo_dispatch_linux_page_fault`, which runs `do_mem_abort` synchronously.
When that yields, the step it interrupted has lost its stack, so the fault
cannot be resolved there. LTP mtest06 hits it: the signal-frame write in
`arch_do_signal_or_restart` faults while another thread holds mmap_lock.

## 2. Decision

**Every inline user access is a point where its function can wait, as every
call is.** The pass makes one, and Support's fault entry does not resolve
those faults itself.

* **Which sites.** An inline asm (`call` or `callbr`) whose string puts an
  `__ex_table` entry of type `EX_TYPE_UACCESS_ERR_ZERO` (2): a structural
  property of the instruction, not a name. In `arch/arm64/kernel/signal.c`
  there are 54 of them; every one is a single `ldtr`/`sttr` or a tag store.
* **Fault entry (Support).** When the faulting pc's exception-table entry is
  of type 2 (`search_exception_tables`), the fault entry records far, esr
  and pc in this core's pending record, applies `fixup_exception` and
  returns. The asm leaves through its fixup: an asm goto takes its error
  label; a plain asm sets its error register to -EFAULT and falls through.
* **Call site (pass).** On the fault exit of each site (the `callbr`'s
  indirect edge, or a nonzero error operand after a plain asm), the pass
  calls `nemo_uaccess_fault_resolve()`. That is an ordinary call, so the
  transformation makes it a point where the function can wait:
  * it returns 1: the site runs again;
  * it returns 0: the fixup stands, and the code goes on to the error path
    Linux wrote.
* **The adapter (Support, `nemo_cps_uaccess_fault_resolve`).** It takes the
  pending record and calls `do_mem_abort(far, esr, regs)` as a child, as
  `nemo_cps_uaccess` does, with `regs->pc` set to the faulting pc.
  * `regs->pc` unchanged on return: the fault was resolved; the result is 1.
  * `regs->pc` moved: `__do_kernel_fault` judged the fault unresolvable and
    applied the fixup; the result is 0.

  So Linux decides, not a count of retries. Under `pagefault_disable` (the
  futex atomics, `*_nofault`), `do_mem_abort` does not sleep; it fixes up, so
  the result is 0 and the caller sees -EFAULT, as in Linux.
* **What remains synchronous.** Faults at other EL1 pcs: kernel addresses,
  `EX_TYPE_KACCESS_ERR_ZERO`, anything without an entry. Those may not sleep
  in Linux either; if one yields anyway, that is a defect to report, not to
  retry. There is no retry and no per-depth completion flag.

## 3. Consequences

* An inline user access that faults costs a CPS call in place of a
  synchronous one. One that does not fault adds no work on the asm-goto
  path; the plain path adds a compare on the error operand.
* Running the site again re-executes the whole asm. Every type-2 site is one
  access instruction, or an exclusive-monitor loop (futex) that faults
  before it stores, so running it again is what Linux's own retry of the
  instruction amounts to.
* The pending record is per core: written by the fault entry, consumed by the
  next instruction of the step that faulted, on the same core with no
  dispatch in between.
* Retires the "EL1 fault retry" mitigation in ADR 008 §5.2.

## 4. Measured

2026-10-04, HVF 4 cores:

* The pass changed and reports 453 sites, none left out. An asm goto whose
  error label is also its fallthrough (`put_user` with the error ignored,
  as in `schedule_tail` and `kernel_clone`) gets its fault edge as well.
* mtest06 passes in 3 m 0 s, as native does; mtest06_2 and _3 pass; no
  `NEMO-FATAL` appears.
* syscalls + mm (`adr17-sysmm`) against `hvf-full-1004b`: the only syscalls
  changes are futex_wait05 and getrusage04, both fail -> pass, which tracks
  host load. The mm failures are all ones native shares.
