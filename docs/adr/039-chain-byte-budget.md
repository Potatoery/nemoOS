# ADR 039: A chain that outgrows its byte budget ends its own task

Status: accepted 2026-12-02 (commit 87e9969). It extends ADR 025, which puts a
chain that does not fit its task's stack in stack segments and heap frames.

## Decision

**A chain that outgrows its budget ends its own task** (Support, 2026-12-02).
* The bytes a chain holds beyond its task's stack, in segments and heap
  frames together, are kept in the bridge of its nearest overflow frame
  (`nemo_chain_weight`). A call whose chain has reached
  `NEMO_CHAIN_BUDGET`, half the heap, gets no frame.
* The stub that found no frame enters `nemo_cps_starved_frame`, which
  starts Linux's own `make_task_dead(SIGKILL)` as the child of that call.
  The chain's frames and segments come back through `do_task_dead`, as for
  any task that dies in a deep call.
* The heap keeps `NEMO_HEAP_RESERVE` (2 MiB) and the depot's last
  `NEMO_SEGMENT_FLOOR` (16) segments from task chains. Interrupt chains
  and the chain that ends a task draw on them.
* Why: with nothing to stop it, a chain that used the heap up left every
  other chain retrying on its core, and interrupts could not get a frame
  either: a storm of `failed to allocate CPS frame` lines, not a panic. A
  cap on depth was not enough, since the allocator returns a freed frame
  only to its own size class and a culprit's frames left none for other
  sizes; the cap is on the bytes one chain takes.
* Sizes are link-time (`-DNEMO_HEAP_MIB`, `-DNEMO_SEGMENTS`): the heap
  and the depot are part of the image, and sizing them at boot would take
  memory from Linux's mm (ADR 007).
