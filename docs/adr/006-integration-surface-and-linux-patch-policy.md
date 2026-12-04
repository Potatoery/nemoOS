# ADR 006: Where integration goes; zero changes to generic Linux C

Status: accepted 2026-08-28 and implemented: the one change to the Linux tree is the
patch in `scripts/linux-patches`.

## 2. Context

The universal CPS image transforms the Linux kernel as one Full LTO module and
executes it through nemoOS's `TaskFrame` dispatcher. The defects this
exposes sit at that boundary:

1. A fixed 256-byte child allocation does not cover large callee frames.
2. A function's transformed identity cannot always be mapped back to its source
   function type during direct and indirect call lowering.
3. Aggregate return storage shared `yield_val` with nested scalar calls,
   allowing an inner call to overwrite the aggregate destination pointer.
4. Linux assumes native scheduler, per-CPU, runtime text-patching, and assembly
   call boundaries that do not exist unchanged in the nemoOS execution model.

Diagnostic edits made while locating those faults — temporary workqueue
tracing in generic Linux code — showed the need for an explicit Linux patch
budget (3.6) rather than treating every debugging edit as an architectural
dependency.

## 3. Decision

### 3.1. Universal transformation remains absolute

All functions in the transformation domain use one CPS ABI. No leaf/non-leaf
classifier, blocking API list, bridge wrapper ABI, or address-taken exception
is reintroduced.

Superseded by ADR 015: the ABI's signature takes arguments and a resumed call's
result in registers, with frames on the task's stack.

Native code outside the transformation domain may exist only as an explicit
platform boundary. Its externally visible Linux-facing symbol must still be a
CPS handler; any native implementation is private and uses the `__pi_` prefix.

### 3.2. Frame allocation follows the source function type

NemoCPSPass records both the original `FunctionType` and the final
`DataLayout`-derived frame size for every transformed function.

- A direct call allocates the recorded frame size of its transformed callee.
- A direct call that already refers to a transformed function is mapped back to
  its original function before consulting transformation metadata.
- An unresolved indirect call allocates at least the largest frame among
  transformed functions with the same source function type.
- The 256-byte slab size remains a minimum bucket, not a frame-size guarantee.

This rule prevents both direct and VTable/function-pointer calls from writing
past a child frame while preserving a uniform CPS ABI.

### 3.3. Aggregate return ownership is independent of `yield_val`

For aggregate-returning functions, the incoming return-storage pointer is
copied from the TaskFrame header into a dedicated compiler-owned frame slot at
entry. The return path reloads that slot. Tests cover a nested scalar call
followed by an aggregate return.

Superseded by ADR 021: a return's result is passed in r0 only; `yield_val`
remains the place only for a result that crosses the event loop.

### 3.4. What nemoOS replaces — superseded

The list that stood here (virtual kthreads; virtualized stop, park, affinity
and wait; slab, hash-table, ioremap, timer, sysfs and IRQ services in
Support) described patches, not a boundary. It is superseded by ADR 008:
nemoOS brings in only the parts of Linux it replaces, and everything else is
Linux's own code, CPS-transformed.

### 3.5. Linux initcall layout belongs to the nemoOS linker

The final image linker script retains and orders Linux initcall sections:

```text
early -> 0 -> 1 -> 2 -> 3 -> 4 -> 5 -> rootfs -> 6 -> 7 -> end
```

Console initcalls are retained separately. This is an image-composition
concern, implemented in the nemoOS linker script rather than by modifying
Linux `init/main.c`.

### 3.6. Linux patch budget

The default rule is **zero changes to generic Linux C subsystems**. Integration
must first be implemented in NemoCPSPass, Support, the nemoOS linker script, or
build configuration. The pass is loaded by the nemoOS build — `KCFLAGS` for
clang, `scripts/kernel/cps_lto_ld.sh` for the LTO link — not by a line in Linux's
`Makefile`. Support's boundary adapters are `nemo_cps_*`, and NemoCPSPass routes
Linux's calls to them (`getNativeBoundaryAdapter`).

A Linux source change is permitted only when all of the following hold:

1. The behavior is an inline or assembly-time contract that cannot be
   intercepted at link or runtime.
2. The change is isolated to the architecture boundary.
3. It preserves the corresponding native Linux semantic result.
4. The reason and removal condition are recorded here.
5. Diagnostic-only edits are removed before the change set is finalized.

The audited Linux delta against the tree's base commit (v6.18.40, re-audited
2026-09-23):

| File | Classification | Decision |
| --- | --- | --- |
| `arch/arm64/include/asm/memory.h` | `MIN_THREAD_SHIFT` from the build directory's `include/generated/nemo_thread_shift.h`, 14 without it (ADR 025) | Keep while nemoOS's task stacks are smaller than arm64's. An inline constant in an architecture header; a native build directory has no header and builds 16 KB from the same tree. It is `scripts/linux-patches/0001`, applied by the build scripts, not committed to the submodule. |

## 4. Consequences

- A direct or indirect callee's frame is sized from the pass's record, not
  from the 256-byte slab bucket.
- Aggregate returns remain valid across nested CPS calls.
- Linux's generic subsystems remain upstream-shaped; nemoOS owns scheduler and
  memory behavior at explicit Support boundaries.
- The architecture patch is visible, bounded, and removable rather than hidden
  among debugging edits.
