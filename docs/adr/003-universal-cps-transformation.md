# ADR 003: Universal CPS transformation, no exceptions

Status: accepted (amended 2026-09-29, 2026-09-30).

## 1. Context

NemoCPS v2 (ADR 003, 007) transforms the kernel's functions into state
machines. Splitting the pass's targets into functions that keep the C call
convention because they only compute and functions that become CPS state
machines (`void (TaskFrame *)`) because they can block would keep the
latency of the first kind, at two costs.

* Boundary conflicts: an indirect call through a VTable or a function
  pointer can reach either kind, so the callee's convention is decided at
  runtime. An ABI mismatch there corrupts registers and panics the kernel.
* The split itself: telling the two kinds apart exactly takes a static
  analysis in the pass (bottom-up call-graph fixed-point iteration).

## 2. Core Insight

The machine code after the CPS transformation must behave exactly as the
source before it (semantic equivalence). A transformation that does not
discriminate by target comes first; premature optimization is excluded.

## 3. Decision

### 3.1 Abolishing the Sync/Async Split
* The function classification in the pass (leaf determination, call-graph
  promotion, address-taken exclusion) is abolished.
* The pass does not statically determine whether a function is pure
  computation in order to decide whether to transform it.

### 3.2 CPS Transformation of Everything, No Exceptions
* Every function in the kernel codebase is transformed into a single state
  machine with the same `void (TaskFrame *)` ABI.
* Short functions that only compute run on the task-frame protocol too, so
  there is one call convention.

## 4. Consequences

1. Every function shares one call convention, so an indirect call or a
   function pointer cannot meet a mismatched ABI; the register corruption
   and panics the split caused do not arise.
2. Control flow and semantics are equivalent before and after the
   transformation across the whole codebase; the boundary between
   conventions does not exist.
3. The pass carries no classification heuristics or call-graph analysis, so
   its structure stays simple.
4. Every call pays the state-machine protocol, including a call to a
   one-instruction function; §5 inlines the smallest of those. Structural
   integrity and predictability come ahead of premature performance
   optimization.

## 5. Revision (2026-09-29): Inlining of Small Functions

Before the transformation, calls to functions whose body is 12 or fewer IR
instructions are inlined into the caller (NemoCPSPass `inlineSmallCallees`,
limit `NEMO_CPS_INLINE_LIMIT`; 0 disables it). Calling a function whose body
is one or two instructions, such as `local_daif_mask` or
`arch_local_irq_disable`, as a CPS call costs more in protocol overhead
than the body itself.

* **The original function remains.** An inlined function is transformed like
  every other function and added to `llvm.used`, so neither LTO nor section
  garbage collection at image link time removes it for having no callers.
  Function pointers, calls by name from Support, and calls not inlined go
  to that transformed function.
* **3.1 and 3.2 stand.** Inlining only decides which calls remain; there is
  still one call convention and no classification that decides whether to
  transform.
* A function that is not inlined can still be removed as dead code by the
  optimizations that follow, as in a native LTO build (`sk_drops_skbadd`,
  `bpf_skb_copy`, `coredump_store`).

The LTP results are the same as before inlining.

**Functions with a single caller (revised 2026-09-30).** A function with one
call site is also inlined if its body is 150 IR instructions or fewer
(`NEMO_CPS_INLINE_FEW_CALLERS`, `NEMO_CPS_INLINE_FEW_SIZE`). This merges
syscall entry chains (`el0t_64_sync_handler` → `el0_svc` → `do_el0_svc` → …)
where each step adds a call, a return and a resume. Inlining repeats up to
three times until nothing changes, so the whole chain is merged. The
original functions remain per the rule above. Widening the limit makes the
code bigger.

### Measured

* HVF 4-core (best of 3): tpool 16/4/0 µs 1,840,000 → 1,950,000 jobs/s,
  4/1/0 µs 1,500,000 → 1,590,000, 4/4/0 µs 2,420,000 → 2,600,000, hackbench
  thread g=10 1.27 → 1.23 s.
