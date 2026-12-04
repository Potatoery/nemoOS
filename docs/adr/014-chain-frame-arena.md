# ADR 014: Frames from a per-chain arena, bumped in a register

Status: superseded 2026-11-26 by ADR 015, which puts a chain's frames on its
task's own stack instead of an arena. Proposed 2026-09-27, never decided.

## Decision

Each chain allocates its frames from its own contiguous arena, whose top
lives in x18: allocation is `sub x18, x18, size`, freeing the frame at the
top is `add`.

Superseded by ADR 015: a call pushes the callee's frame on the task's own
kernel stack and a return pops it, so there is no arena and no x18 invariant.
