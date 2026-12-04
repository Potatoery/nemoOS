# ADR 038: Values kept in registers across calls: stage 1b, measured and left off

Status: measured 2026-10-16; off by default. It is stage 1b of ADR 024, whose
stage 1a passes the slots through and is on by default.

`NEMO_CPS_SLOTS_KEPT=9` builds it.

* **What the pass does.**
  * **Which values.** In a function whose every call enters a transformed
    function directly, up to 9 crossing values read back at least twice
    are kept in slots (27412 values in 8282 functions).
  * **Slot variables.** A slot variable per slot, promoted to registers,
    passes the slots on.
  * **Fresh entry and return.** A fresh entry keeps the incoming slots
    in the frame, and a return gives them back.
* **Coming back without the slots.** Every function, slotted or not, can
  come back through the event loop: after a call of Support, after a call
  through a pointer to Support, after a heap path, and on a retry.
  * Such a call writes all nine slots to the frame and flags its state.
  * A flagged state reloads them before its continuation. The flag is
    tested once, before the dispatch.
  * A retry from memory puts the kept incoming values back.
* **Kernel instructions per operation** (`tcg_instruction_trace.py`). tmpfs is shown
  without `__rmqueue_pcplist`, the page allocator's per-cpu refill, whose
  run-to-run swing is 2.7 K:

  | operation | native | 1a | 1b |
  |---|---|---|---|
  | tmpfs write (adjusted) | 81.4 K | 118.9 K | 123.2 K |
  | fork | 0.833 M | 1.288 M | 1.257 M |
  | pipe, one CPU | 13.6 K | 23.4 K | 23.95 K |
  | getppid | 301 | 568 | 576 |

* **Why it gains nothing.** The frame's spills are cheap: a value kept
  across two calls costs a paired store at its definition and a paired
  load after each call. In a slot it costs the same, a store at entry
  and a load at the return, plus moves to keep x20-x28 for it. Every
  resumption also pays the flag test, and every call through a pointer
  pays the test of its target. What remains of the per-call cost is the
  frame header and the state dispatch (ADR 022), not the spills.
* **So stage 1b is off by default** (`NEMO_CPS_SLOTS_KEPT=0`). Stage 1a
  keeps its gain: transformed functions save no callee-saved register.
  Stage 2 (a calling convention in LLVM) is not taken, since its premise,
  that slots pay, did not hold.
