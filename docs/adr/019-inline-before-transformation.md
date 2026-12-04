# ADR 019: Linux is inlined before it is transformed

Status: accepted 2026-10-14

## Context

The pass runs at the start of the full-LTO pipeline, before LTO's inliner,
so it sees Linux as each file's compilation left it: a call across files is
still a call there, and it becomes a CPS call: a frame header, a branch, a
return through the parent's handler, and the values crossing it spilled and
reloaded. Native LTO inlines many of these calls. LTO's inliner still runs
after the transformation, but the call inside a loop is a state machine by
then, and inlining it removes little.

The pass's own inliner covers the smallest cases only: bodies of up to 12 IR
instructions, and functions with one caller up to 150. It knows nothing of
an indirect call that inlining makes direct. In fork, `set_pte_range`
reaches `bsearch` through `cpu_has_hw_af` and `read_sanitised_ftr_reg`; every
comparison is a CPS indirect call, 156 K instructions per fork. Native
inlines the comparator.

## Decision

The pass runs in two stages, with LLVM's inliner pipeline between them
(`PassBuilder::buildInlinerPipeline`, full-LTO post-link, at the link's
optimisation level).

1. **Boundary.** Split Support's boundary functions from Linux's
   (`wake_up_new_task`, `__schedule`, `try_to_wake_up` and the rest) and
   export what Support calls. A split function is a declaration from then
   on, so no Linux body that Support replaces is inlined.
2. **LLVM's inliner**, with its cost model and its function
   simplification passes. Calls made direct by inlining are inlined in
   turn, as in native LTO. `noinline` is still Linux's here: the pass
   removes it only in the next stage, for its own inliner.
3. **Transform.** Everything that follows, unchanged. Every function is
   still transformed (ADR 003). Inlining only decides which calls remain.

The boundary's declarations are marked (`nemocps.support_boundary`). The
input objects define their names too; without the mark the transform stage
takes them for Linux's assembly and calls them natively.

## Alternatives

* **The pass whole, before LTO's inliner** — `NEMO_CPS_PREINLINE=0` still
  runs it that way, for comparison and debugging. A call across files then
  becomes a CPS call, as in the Context above.

## Measured

Kernel instructions per operation on CPU 1 (TCG `-icount`,
`tools/bench/host/tcg_instruction_trace.py`); native built with the same LTO:

| operation | before | inlined first | native |
|---|---|---|---|
| getppid | 606 | 558 | 294 |
| tmpfs, 64 KiB write | 137.5 K | 123.8 K | 84.6 K |
| fork + exit + wait | 1.59 M | 1.31 M | 0.88 M |
| pipe round trip, one CPU | 25.8 K | 23.4 K | 13.3 K |

* Closes 15-40% of the instruction gap.
* Under TCG, instructions are time: every TCG run of LTP.
* Under HVF the time barely changes (fork 255 to 247 µs; tmpfs the same);
  the code moved, and one function's entry took the time saved.
* **LTP default scenario** (HVF, 4 cores, `full-preinline`) against `full-base`:
  both runs complete all 2549 tests with no restart, panic or RCU stall. One
  result differs: `acl_user_obj01`, pass to broken. It joins `acl_mask01`,
  `acl_other01` and `acl_inherit01`, which are broken in both runs within a
  millisecond of starting: /tmp is full from `fs_racer`'s leftovers.

## Consequences

* The image grows.
* The remaining gap is the CPS call itself.
