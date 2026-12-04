# ADR 024: Values that cross a call stay in registers

Status: stage 1a accepted and on by default 2026-10-17; stage 1b measured and off (ADR 038); stage 2 not taken

## Context

Native code keeps a value that lives across a call in a callee-saved
register (x19-x28). The callee saves the ones it uses once, in its
prologue, and restores them before `ret`. The cost is per invocation and
per register used, not per call.

A transformed function cannot do this:
* It is an ordinary AAPCS function. Its prologue saves the x19-x28 it
  uses to the machine stack, and its epilogue restores them before every
  `musttail`. At a CPS call, the registers already hold its caller's
  values again.
* A return enters the parent's handler as a fresh function entry. LLVM
  knows only (frame, r0..r6) there.

So every value live across a call is stored to the frame before the call
and loaded after it.

Two facts make a register discipline possible:

* **`preserve_none` (LLVM 19+, AArch64).** It saves no general register,
  and passes its first nine arguments in x20-x28, then x0-x7, then
  x9-x15. Checked with LLVM 22's `llc`. A function with this
  convention clobbering x19-x28 emits no save. A `musttail` between two
  such functions passes x20-x28 through.
  * Homebrew's clang 22 supports it, and so does the Swift toolchain's
    clang 21 that builds Support (`__attribute__((preserve_none))` with
    `musttail`, checked).
* **Native calls preserve them anyway.** A transformed function's native
  calls (`bl` to Linux's assembly or to Support's C) are AAPCS, whose
  callees keep x19-x28. A value in x20-x28 survives them, and LLVM knows
  it.

## Decision

### Stage 1a: the convention, slots passed through (2026-10-16), on by default (2026-10-17)

1. **Convention.** Every transformed function is `preserve_none`, with
   one prototype:

   ```
   void f(i64 s0, ..., i64 s8, ptr frame, i64 r0, ..., i64 r6)
          x20     ...  x28      x0         x1       ...  x7
   ```

   The frame and the register arguments stay where ADR 015 put them. The
   nine slots s0..s8 are x20-x28. The pass gives the prototype nine
   leading i64 slots; everything with that prototype -- definitions,
   declarations, and every call, direct or through a pointer -- becomes
   `preserve_none`, and each call and return passes on the slots its
   function received. Support's C stays transparent to the slots: the
   prototype puts frame and r0..r6 in x0-x7, where AAPCS puts a C
   function's first eight arguments, so Support's
   `void h(struct TaskFrame *, int64_t r0, ...)` receives them unchanged
   and keeps its C convention; only the declarations the pass makes for
   Support's functions take `preserve_none`, so that transformed code's
   calls of them can be `musttail`. An AAPCS function restores x19-x28
   before it returns and before a `musttail`, so it passes the slots
   through whenever it leaves by either.
2. **Slots are callee-saved, by the pass.** Each function obeys these
   rules:
   * It receives s0..s8 holding its callers' values.
   * It returns, by entering its parent's handler, with the same s0..s8
     it received.
   * It may use a slot for one of its own values that crosses its calls.
     It saves the slot's incoming value in its frame (the slot save area)
     the first time it needs the slot, and restores it before it returns.
   * A slot it does not use passes through its calls untouched, and its
     callees return it unchanged.

   This is the native discipline: a save and a restore per invocation
   and per slot used, not per call.
3. **Wait points and resumptions.** A chain that parks loses its
   registers, and a resumption through the event loop has no slots
   unless they are saved where the dispatcher can find them. The frames
   the dispatcher may resume are those that handed themselves to
   Support -- through a call of Support, a call through a pointer that
   may enter Support, or a heap path -- so at those calls a function
   stores the slots it passes into its own frame, and reloads them after
   the call; between transformed functions on the stack, the common
   case, slots stay in registers. A wait point is always in Support,
   below such a call, so the suspending function's store of s0..s8 into
   its frame's slot save area before it parks -- nine stores, at a wait
   point only -- covers it. The dispatcher (the trampoline, in assembly)
   loads x20-x28 from the save area of the frame it resumes, before it
   enters the handler, so every resumption sees the slots as a direct
   return would have left them. Only the parked frame is dispatched. Its
   parents are resumed by returns, which restore slots in the ordinary
   way.
4. **Roots and Support.** Support's functions that transformed code
   enters by `musttail` take the same prototype, with
   `__attribute__((preserve_none))`; a macro supplies s0..s8. These are
   the trampoline, `nemo_cps_heap_call`, the bridges, the run-queue
   steps, `nemo_el0_resume` and the boundary adapters.
   * A function that resumes transformed code passes s0..s8 on, or
     loads them from the save area.
   * A chain's root is a frame Support makes for a new chain. Its slots
     are meaningless, and its return goes into Support, which ignores
     them.
   * Every non-tail entry from C into transformed code needs a wrapper:
     a chain clobbers x19-x28, so a C caller that calls into a chain and
     continues after it returns goes through `nemo_cps_call(fn, frame)`,
     which saves x19-x30, calls, and restores them. The callers are the
     uaccess fixups; the kernel page-fault completion; the interrupt
     sequence; `nemo_el0_trap`; the event loop's run-queue and inbox
     dispatch; the idle chains (`nemo_run_as_idle`); the reschedule IPI
     (`nemo_send_resched_ipi`); a run-queue operation that has no parent.
     The list is not kept by hand: `tools/check_c_calls_into_cps.py`
     reads the image's disassembly and fails on any plain call of a
     function that reaches transformed code by tail calls.
5. **Stamp.** The frame-size stamp gains the slot save area's size and a
   version. A module transformed under another convention is refused
   rather than entered wrongly (ADR 018).
6. **Stage 1b: values kept in slots -- ADR 038.** In each function, the
   pass would give slots to the crossing values that are reloaded most
   often, weighted by block frequency; up to nine values get a slot, the
   rest go through the frame by ADR 023's rules, and after a call a
   slotted value is in its register and is not reloaded. Every state of a
   transformed function is a function entry, so a pass-through slot that
   register pressure forces out of its register is spilled per state, not
   per invocation as native's callee-saved registers are; slots are
   therefore assigned only to values live across calls. In the generated
   code, such a value is in its slot at the continuation, with no reload;
   a fresh entry saves only the incoming slots and the return restores
   them. Measured and left off; the decision and its measurements are
   ADR 038.
7. **On by default (2026-10-17).** The pass builds the slots by default.
   Modules are rebuilt with the kernel, as ADR 018 has it, because the
   prototype changed.

## Alternatives

* **Stage 2: a calling convention in LLVM.** Not taken. Stage 1 is
  bounded by what `preserve_none` is, and it is taken only if stage 1's
  measurements show the bound costs. A patched LLVM removes the bounds:
  a tenth slot in x19, which `preserve_none` never passes an argument in
  and AArch64 keeps for the base pointer, for a function that needs no
  base pointer (no dynamic realignment, and no VLAs with a frame on the
  machine stack) -- taken if the pass's statistics show more than nine
  crossing values at a significant share of call sites; and no frame
  record under `-fno-omit-frame-pointer`, the kernel's setting, since a
  transformed function never returns to a machine-stack caller and its
  machine frame lives within one state, omitting the x29/x30 save unless
  the state makes a native call, and then saving only x30 -- taken if
  the executed `stp x29, x30` / `ldp` measure more than a few percent of
  instructions (`tcg_instruction_trace.py`). The change would be in
  llvm-project: `CallingConv::NemoCPS` with its IR keyword and bitcode
  number; its argument assignment in `AArch64CallingConvention.td`
  (slots x19-x28, frame x0, r0-r6 x1-x7); an empty callee-saved list in
  `AArch64RegisterInfo`; the frame-record rule in `AArch64FrameLowering`;
  `musttail` checks that accept it; clang's `__attribute__((nemo_cps))`.
  The build would carry it as a patch series against a pinned LLVM
  release, with the patched clang and lld building the pass plugin, the
  kernel and Support -- Support must then be compiled by the patched
  clang, because its handlers share the convention. That is the cost:
  the build uses more than Homebrew's and Swift's compilers alone, and
  every LLVM upgrade rebases the series.
* **The transformation in the backend, after register allocation.** A
  machine pass would split each function at its calls and save only the
  callee-saved registers live there; it moves the whole transformation,
  about 2400 lines of IR work, into a forked backend, and loses LLVM's
  optimisation of the transformed IR.
* **A machine stack per task (stackful).** This contradicts the event
  loop's model, a blocked task as frames and no parked native call stack
  (ADR 001 decision 5, ADR 003, 015).

## Consequences

* Most of the spill operations per call go:
  * slotted values cost a save and a restore per invocation, not a
    store and a load per call;
  * a function with several calls gains most;
  * a leaf gains nothing and pays nothing.
* The ABI changes everywhere transformed code meets something else:
  * the pass;
  * Support's C (a prototype and an attribute on each CPS-facing
    function);
  * the trampoline's and the vectors' assembly;
  * the stamp;
  * modules, which must be rebuilt with the kernel (the rule of ADR 018).
* Wait points cost nine more stores, and every dispatch nine more loads.
  Both are rare beside calls: a wait point is a sleep or a fault.
* A slot left wrong is silent corruption of a caller's value. A
  debugging build checks each frame's slot save area against the
  registers at return.

## Measured

* Kernel instructions per operation, stage 1a against the branch head
  without slots, with `tcg_instruction_trace.py` (loads and stores per
  operation); `hvf_profile.py` and `hvf_host_counters.py` gave the
  backend share:

  | operation | without | stage 1a |
  |---|---|---|
  | tmpfs write | 125.5 K | 120.5 K |
  | fork | 1.291 M | 1.288 M |
  | pipe, one CPU | 23.34 K | 23.39 K |
  | getppid | 549 | 568 |

  tmpfs falls 4%: transformed functions save and restore no
  callee-saved register. getppid rises by the wrapper around
  `nemo_el0_trap`'s entry.
* The LTP default scenario (`full-s1f`, HVF, 4 cores) passes with the
  slots build: all 2549 tests ran, with no panic, restart, RCU stall or
  allocation error. Against `full-preinline` the only differences are
  the four acl tests that /tmp's leftovers break or not, which pass here.
  Stage 1a was also verified with `tools/modules/pass-link-test`.
* The image check: `tools/check_c_calls_into_cps.py` finds no plain call
  into a chain.
