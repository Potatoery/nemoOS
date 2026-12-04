# ADR 012: A task's kernel stack holds only what Linux reads of it

Status: superseded 2026-11-26 by ADR 015 and ADR 025. Proposed 2026-09-27,
never decided.

## Decision

Map the same physical page at all four positions of a task's 16 KB virtual
kernel stack, or only its top and bottom pages: the task holds 4 or 8 KB
while Linux still reads the whole range.

Superseded by ADR 015 and ADR 025: ADR 015 puts a chain's frames on the
task's own kernel stack, the memory this proposal would have freed, and
ADR 025 sizes that stack to its frames (8 KB, overflow in segments).
