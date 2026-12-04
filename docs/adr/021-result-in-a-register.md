# ADR 021: A return's result is passed in a register only

Status: accepted 2026-10-17; the LTP scenario passes.

## Context

A transformed function returns by entering its parent's handler with the
result in r0 (ADR 015). It also stores the result in the parent's
`yield_val`, "for Support's sake":

```
ldr  x0, [x0, #8]         // parent
ldr  x2, [x0]             // its handler
str  x1, [x0, #0x28]      // the result, again, in yield_val
br   x2
```

A transformed parent reads r0. Only Support's handlers read `yield_val`
when a transformed function returns into them: the bridge `nemo_cps_bridge`,
the run-queue operations' steps, the uaccess and alloc resumptions, and
`nemo_cps_release_return`, which relies on the result being there already.
That store runs on every return; it is one of the eleven memory operations
of a call.

## Decision

1. The pass stops storing the result in the parent's `yield_val` at a
   return.
2. Every Support function that is entered as a parent handler takes the
   result as its second argument (r0), as a transformed parent does. It
   stores the result itself where it keeps it for later: a bridge that
   frees a frame and resumes through the trampoline writes the real
   parent's `yield_val`.
3. `yield_val` stays the place for a result that crosses the event loop:
   * a frame resumed by the trampoline gets it in r0 from there;
   * a wait point's result, which Support writes.

## Alternatives

* **Keep storing the result in the parent's `yield_val` at every return.**
  It costs one store on every return, and a transformed parent reads r0
  anyway.

## Consequences

* One store fewer per return.
* Support's handlers all change prototype, from `void h(struct
  TaskFrame *)` to `void h(struct TaskFrame *, int64_t r0)`. The compiler
  checks the calls; the handlers stored as function pointers need review
  by hand.
* A Support handler that still read `yield_val` after a direct return
  would read a stale value, silently. The review greps `yield_val` in
  `support.c` and `el0.c` and lists every reader: each is a frame written
  by Support or a parent resumed through the trampoline, and none reads a
  direct return's result.
* Two Support handlers read a returning child's result in r0:
  `nemo_cps_bridge`, and `nemo_el0_child_start` (the child's pid). The
  rest only write `yield_val`, for the trampoline, which passes it in r0.
  A 1-argument tail call from these handlers goes through
  `NEMO_TAIL_FRAME_ONLY` (`Support.h`).

## Verification

* `tcg_instruction_trace.py` before and after; the LTP default scenario;
  `tools/modules/pass-link-test` (module code returns into Support's bridges).
