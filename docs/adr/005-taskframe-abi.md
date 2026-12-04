# ADR 005: The TaskFrame ABI and the verifier gate

Status: accepted 2026-08-27; its call protocol (heap TaskFrames, arguments in memory) was superseded 2026-09-28 by ADR 015.

## 2. Context

The Full LTO build stopped in `ipsccp` with a fatal `TypeSize` diagnostic that suggested a scalable-vector problem, but the LTO archive held no scalable IR type. The LLVM verifier, run directly after NemoCPSPass, reports the producer-side faults instead: invalid `getelementptr` indices in calls to variadic functions such as `_printk`, `seq_printf`, `snprintf`, and `sscanf`, and `llvm.va_start` operations left inside newly created non-variadic `void(TaskFrame *)` CPS functions. Local tests miss the fault because `_printk` is an unresolved declaration there; Full LTO resolves the definition and uses the callee's fixed frame type for every call arity.

## 3. Decision

### 3.1. Canonical variadic frame layout

The base `TaskFrame` header is 48 bytes:

```text
+0   handler
+8   parent_job
+16  state
+24  virtual_task_struct
+40  yield_val / aggregate return pointer
```

Every variadic function frame adds one static field immediately after the base header:

```text
+48  vararg_payload pointer
+56  first fixed argument
...  remaining fixed arguments and compiler-owned local slots
...  16-byte-aligned trailing variadic payload
```

Non-variadic frames keep this layout, with the first fixed argument at byte 48. No variadic actual argument may be addressed as a non-existent `FrameTy` field.

Superseded by ADR 015: the call protocol — a heap frame allocated per call, arguments and results stored in memory, entry and return through the trampoline — is replaced by arguments and results in registers and frames pushed on the task's own kernel stack, because every value in memory at every call cost 8-10 ns per CPS call against 1-2 ns native (ADR 015, measured on HVF).

### 3.2. AAPCS64 `va_list` lowering

A transformed function's signature carries only the frame, so `llvm.va_start` must not survive the transformation. For AArch64, NemoCPSPass initializes the five-field AAPCS64 `va_list` as a stack-only cursor:

- `stack = frame->vararg_payload`
- `gr_top = null`
- `vr_top = null`
- `gr_offs = 0`
- `vr_offs = 0`

`llvm.va_end` becomes a no-op. Targets other than AArch64 receive a clear compile-time diagnostic until their native `va_list` lowering is implemented.

### 3.3. Scalable layout policy

The build uses a fixed-size AArch64 TaskFrame ABI with SVE disabled. If a scalable type reaches a frame, the compiler stops with an explicit `scalable frame layout is unsupported` diagnostic. Silent conversion to a fixed byte array is forbidden because it changes type semantics and cannot guarantee allocation safety.

### 3.4. Immediate verifier gate and single pass point

NemoCPSPass runs once at the Full LTO early extension point; the explicit `nemo-cps-pass` pipeline name remains available for isolated tests. Whenever the pass modifies a module, `verifyModule` runs before control returns to LLVM, so a verifier failure is attributed to NemoCPSPass immediately and cannot surface later as an optimizer crash. Optimization remains enabled; no `-O0` workaround is introduced.

### 3.5. Runtime entry and logging boundary

The Support target is linked after the transformed Linux Full LTO object and is the trusted CPS runtime boundary; its CPS-facing functions obey the TaskFrame ABI and are not inputs to the Linux transformation domain. Support never calls a CPS-transformed Linux symbol using its former C signature: `memblock_add` is entered with an explicit frame.

Superseded by ADR 015: the per-call entry boundary — `enqueue_task_global` installing `nemo_dispatch_cps_frame` as the event callback, the bounded assembly frame entering `nemo_trampoline`, and the `_printk` bridge reading `vararg_payload` at byte 48 and the format at byte 56 — is replaced by direct entry into the callee and direct return into the parent's continuation, with the trampoline only where the event loop installs a context.

## 4. Verification Requirements

Every change to the frame ABI must pass all of the following:

1. Existing semantic-equivalence and state-machine runtime tests.
2. An AArch64 variadic definition called with at least two different optional argument counts.
3. `nemo-cps-pass -> verify -> ipsccp -> verify` on that variadic module.
4. A scalable-frame test that confirms the explicit fail-fast contract.
5. A clean `scripts/kernel/build_cps_kernel_clean.sh` Full LTO build without `-O0`.

## 5. Consequences

- Full LTO sees the same ABI as isolated tests because resolved and unresolved variadic callees share the payload convention.
- LLVM optimization failures can no longer mask malformed NemoCPS output.
- Scalable-vector support remains an explicit future ABI extension instead of a silent semantic substitution.
