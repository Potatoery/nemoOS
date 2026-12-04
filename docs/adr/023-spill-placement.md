# ADR 023: Fewer values through the frame: rematerialise, and place by frequency

Status: point 1 implemented 2026-10-14, from roots only; points 2-3 open

## Context

A value live across a call goes through the frame: the caller stores it
before the call, or at its definition, and reloads it after
(`demoteSunk`). A nemoOS call costs more memory operations than a native
call, and these spills and reloads are part of that cost.

Three kinds of crossing value need no slot at all, or need it less often:

* **Values that can be computed again.** Constants and global addresses;
  addresses computed from the frame, or from a value that is itself in a
  slot (`&frame->x`, `p + k`); loads from memory the call cannot change
  (`const` data, the frame's own header).
* **Values stored at their definition.** Stored there because a reloading
  use is reached without a call, or because the call is in a deeper
  loop. Where the definition runs more often than the calls it crosses,
  the store runs on every iteration.
* **Reloads at the continuation's head.** A value is reloaded at the
  start of the continuation even when it is used only on one path after
  it.

## Decision

1. **Rematerialise.** A crossing value that is a constant, a global's
   address, a GEP of the frame or of another crossing value, or a cast
   of one is recomputed at its uses after the call. It is not stored.
2. **Place each store by frequency.** The pass takes the block
   frequencies LLVM already computes (`BlockFrequencyAnalysis`) and
   stores a value where the frequency is lower: at the definition, or
   before each call it crosses. The rule today is fixed (loop depth
   only).
3. **Reload at the use.** A reload goes to the dominator of the uses
   that need it, within the continuation, not to its head. A path that
   does not use the value does not load it.

None of these changes the ABI or the frame layout.

## Consequences

* Fewer stores and loads per call; how many is to be measured. The pass
  reports the counts per kind, so the effect is visible at build time
  as well as in `tcg_instruction_trace.py`.
* Rematerialising a GEP repeats an add after the call: an ALU
  instruction instead of a load.
* With ADR 024, this shrinks the set of values that need a slot at all.

## Measured (point 1)

* **What spills.** By kind, with `NEMO_CPS_SPILL_STATS=1`, of the
  168 K values the kernel keeps in frames:

  | kind | count |
  |---|---|
  | PHIs (most of them the entry's register arguments) | 65 K |
  | GEPs | 52 K |
  | loads | 19 K |
  | the rest | about 32 K |

* **The pass's counts for the kernel:** 54970 values stored before the
  calls they cross, 113095 stored at their definitions.
* **From roots only.** Constants, the frame and locals' addresses are
  roots. Recomputing values derived from them alone touches 6 values:
  locals' addresses are rarely what crosses a call.
* **From kept values too** (`NEMO_CPS_REMAT=kept`). This recomputes
  39523 values, mostly `p->field`, and cuts the kernel's spills from
  168 K to 128.6 K. Executed, each use reloads the base instead of the
  derived value, and the derived value's store was rarely on the hot
  path, so it is off by default.
* **Run-to-run noise.** The page allocator's per-cpu lists alone move a
  tmpfs write (`__rmqueue_pcplist`); smaller changes need repeated runs.
* **What the spills are.** The PHIs and loads that dominate are values
  live across calls in loops and values read from memory. Neither can be
  computed again; ADR 038, which would keep them in
  registers, is measured and off.
* **Verification.** The pass's counts at build time; `tcg_instruction_trace.py` loads
  and stores per operation; the LTP default scenario.
* **Debugging knobs:** `NEMO_CPS_REMAT=0`;
  `NEMO_CPS_REMAT_KINDS` (gep, cast, binop, c:<opcode>);
  `NEMO_CPS_REMAT_SKIP` (functions);
  `NEMO_CPS_REMAT_LIST`.
