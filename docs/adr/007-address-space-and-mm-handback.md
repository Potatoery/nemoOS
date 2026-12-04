# ADR 007: Linux owns memory management; nemoOS moves into TTBR1

Status: accepted. mm handback decided 2026-09-16 and executed; D1 accepted,
executed 2026-09-25 by the mechanism of ADR 010.

## 1. Context

nemoOS and the CPS-transformed Linux are one image at EL1. The mm overrides
nemoOS carried broke Linux contracts (`vmalloc` alignment, `set_memory_*`,
`find_vm_area`) and worked around a `totalram_pages` of zero and a
`swapper_pg_dir` nothing walked.

**TTBR0** is the register arm64 gives to user address spaces and Linux
rewrites on every `switch_mm`; while the image ran identity mapped there, a
fresh process pgd unmapped the running kernel, its heap and its exception
vectors in one instruction.

## 2. Decision

**M. Linux's mm is Linux's.** Every mm override is deleted, not switched
off, and none comes back. nemoOS keeps only its own frame arena
(`NEMO_HEAP_BYTES`), reserved so Linux's buddy allocator never owns the same
pages. Superseded by ADR 010: the arena is part of the image's `.bss`,
reserved with `_text .. _end`; the separate memblock reservation is gone.
nemoOS code must not free, reclaim or rewrite Linux mm objects (pages,
slabs, `mm_struct`, `cred`, `signal`, `task_struct`) — Linux's own teardown
does that.

**D1. nemoOS moves into TTBR1.** The image runs from its high alias, so
TTBR0 belongs to the current user process alone, `switch_mm` is correct as
written, and everything that polices a shared TTBR0 — the `reserved_pg_dir`
entry copy on every TTBR0 write, the lazy-TLB guards, the "is this mm still
installed" checks — is deleted.

## 3. Consequences

* The override surface is scheduling only (ADR 008).
* Superseded by ADR 010: the image runs in TTBR1, so the TTBR0 entry copy is
  removed and no root written to TTBR0 carries nemoOS's entries.
* A defect exposed by the handback is fixed at the integration boundary (the
  pass, the linker scripts, the boundary code of ADR 008), never by
  restoring an mm shadow.
