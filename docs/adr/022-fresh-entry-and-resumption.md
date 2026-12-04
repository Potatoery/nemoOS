# ADR 022: A fresh call and a resumption enter at different points

Status: proposed 2026-10-14

## Context

A transformed function has one entry. Its first instructions read the
frame's state to learn how it was entered (ADR 015):
* `NemoStateRegEntry` (-1): a direct call, with the arguments in
  registers;
* 0: a fresh frame from memory;
* k: resumed after its k-th call.

A direct call stores -1 for the callee to read back at entry. A return
enters the parent the same way, and the parent walks a comparison chain
to its continuation. So every call costs a load and a branch at entry,
and every return a load and a chain of compares.

## Decision

Each transformed function `f` gets two entry points.

1. **`f`, the fresh entry.**
   * Arguments arrive in registers, and the state is not read.
   * Direct calls, and indirect calls from transformed code (function
     pointers point to `f`), enter here.
   * The caller still writes the child's header, but not its state: the
     callee writes its own state before its first call or wait point.
2. **`f.resume`, the resumption entry.**
   * It reads the state and dispatches: 0 for a frame from memory, k
     for a continuation.
   * A frame's `handler` is `f.resume`.
   * A child's return, the trampoline and the event loop enter here.
3. **Support finds `f.resume` from `f`.** The frame-size stamp before
   `f` (the "NCPS" word, ADR 018) gains the offset of `f.resume`.
   * `nemo_call_frame` and the other Support constructors of a frame for
     a function pointer set `handler` to it.
   * A frame Support makes for a Linux function (state 0) enters at
     `f.resume`.
4. **The resumption dispatch** is a jump table on the state, not a
   chain of compares, once a function has more than four continuations.

In IR, `f.resume` is a function of its own whose body is the dispatch
and the continuations. The fresh path stays in `f`. Both share the frame
layout. A value crossing a call is in the frame either way.

## Consequences

* A fresh call loses its state load and branch.
* A resumption reaches its continuation in one indirect jump instead of
  a compare chain.
* The code grows by one function per transformed function: a little
  more text and a second symbol.
* Every reader of the stamp (the trampoline's handler check, frame
  sizing, modules) learns the new field. The stamp is versioned, so a
  stale module is refused rather than misread.
* An indirect call through a pointer still enters `f`, the fresh entry.
  What changes is where its frame's `handler` points.

## Measured

* Under HVF, `hvf_profile.py`: function entries take 8-18% of nemoOS's
  kernel samples, against 1-3% of native's.
* `tcg_instruction_trace.py`: function-start executions per operation, and
  instructions.
* LTP default scenario; `tools/modules/pass-link-test`.

## Order

After ADR 023 and 024.
* What this saves per call is the state load at entry, a load the
  caller's store forwards, and a branch.
* Two entry points duplicate every block reachable from both, and the
  measurements show nemoOS's time is sensitive to code layout.
* ADR 023 and 024 aim at the spills.
