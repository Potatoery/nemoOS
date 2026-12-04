# ADR 004: Trampoline dispatch, no synchronous wrappers

Status: superseded 2026-09-28 by ADR 015. Accepted 2026-08-27.

## Decision

Replace every function, without exception, with a CPS function of the single
signature `void (TaskFrame*)`, generate no synchronous wrappers, and route
calls between CPS functions through `nemo_trampoline` by tail call instead of
CALL/RET.

Superseded by ADR 015: a call enters its callee directly and a return calls
the caller's continuation; there is no trampoline.
