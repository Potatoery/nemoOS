# ADR 025: A task's stack is as large as its frames

Status: accepted 2026-10-18 (commits 0469d99 and 19716e8); decision 4 added 2026-10-19; decision 5 added 2026-10-21 (commit 6568cd0); decision 6 is ADR 039

## Context

* A chain's frames are on its task's kernel stack (ADR 015). A call that
  finds no room below its caller takes a heap frame, and so does every call
  under it.
* A blocked task's stack holds only its chain's frames. arm64's 16 KB
  `THREAD_SIZE` is sized for native Linux's deepest native stacks, which
  nemoOS does not run.
* A CPS frame was bigger than the native frame it replaces, so a blocked
  chain held more of its task's stack than native's. An interrupt sequence
  on a slab frame puts every call under it on a heap frame.
* A chain that overflows an 8 KB stack takes heap frames for every call
  below it.

## Decision

1. **A frame is its contents** (the pass).
   * A transformed function's frame is its contents in 16-byte steps.
   * Allocas never live in the same block share a field, as stack coloring
     shares a native frame's. Liveness comes from the lifetime markers, from
     where a slot is stored and loaded, or from calls that do not capture
     it; anything else shares with nothing.
   * A callee the module does not transform keeps 256 bytes: it may be
     nemoOS's own code, which uses a frame past its prototype.
2. **A chain that does not fit continues in a stack segment** (Support).
   * A call whose caller is on its task's stack, with no room below, takes
     a `THREAD_SIZE`-aligned segment and pushes on inside it, as the pass
     pushes on a stack. The room check, the address modulo `THREAD_SIZE`,
     is unchanged.
   * A bridge at the segment's top gives it back when the chain returns
     through it. A task that dies inside one gives it back at its death.
   * Each core caches up to 16 segments. A locked depot of 256 refills and
     drains the caches, 8 at a time. With none left, the call takes a heap
     frame.
3. **`THREAD_SHIFT` is 13 (8 KB), set by the build directory.**
   * The patch `scripts/linux-patches/0001-arm64-thread-shift-from-build-dir.patch`
     lets `arch/arm64/include/asm/memory.h` take `NEMO_THREAD_SHIFT` from
     `include/generated/nemo_thread_shift.h` when the build directory has
     one.
   * `scripts/kernel/build_cps_kernel.sh` applies it
     (`scripts/kernel/apply_linux_patches.sh`, idempotent) and writes the
     header into `linux/.cps`, so modules built there agree.
   * A native build directory has no header and keeps 16 KB, from the same
     tree. `NEMO_THREAD_SHIFT=14` builds 16 KB.
   * It is the tree's only change. ADR 006 §3.6 records it.
4. **An interrupt's chain runs in a stack segment** (Support, 2026-10-19).
   * `dispatch_gic_irq` takes a segment from the core's cache and puts the
     interrupt sequence at its top.
   * `irq_enter`, the handler and `irq_exit` are pushed under it, and
     everything they call pushes on as on a task's stack.
   * The sequence gives the segment back when it completes, on whichever
     core. The segment has no owning task. With none free, the slab.
5. **A synchronous trap's chain runs in a stack segment** (Support, 2026-10-21).
   * `nemo_el0_trap` puts the handler frame at the top of a segment. The
     return frame stays on the task's stack and gives the segment back when
     the chain returns. A task that dies inside the chain gives it back
     through that frame.
   * Each core keeps one segment for its traps. Behind it is the core's
     cache, above a reserve of four for interrupts. The depot refills it
     only when its lock is free. With none to spare, the trap stays on the
     task's stack.
   * Why: the task's stack is vmalloc'd 4 KB pages (arm64 forces
     `VMAP_STACK`), and under HVF frame stores there stall. Without the
     reserve, blocked syscalls hold all 256 segments.
6. **A chain that outgrows its budget ends its own task** is ADR 039.

## Alternatives

* **8 KB with only heap frames behind.** A chain that overflows takes heap
  frames for every call below it.
* **One lock for all segments.** Not taken.
* **Kill chains deeper than a frame count** (2048). The culprit died, but
  its frames filled the heap's size class and the shell kept starving.
* **Run the functions that cannot wait natively** (an exception to ADR 003).
  Measured with the pass's wait-reach analysis (0469d99). Not taken.

## Measured

Against native-LTO under HVF, 4 cores, kernels alternating over 5 boots:

* **Frames.** Mean 276 -> 132 bytes, largest 5,264 -> 2,576 bytes.
  `el0t_64_sync_handler` 3,136 -> 848 bytes.
* **Depth when a task blocks** (about 5 M blocks). Mean about 7.0 ->
  3.8 KB; 7 KB or more, 52% -> 0.01%.
* **Kernel stack per blocked thread** (`tools/bench/programs/sleepers.c`). 16,384 ->
  8,192 bytes.
* **A thread's life** (create, exit, reap). 0.33-0.37x native's.
* **Throughput.** Sockets 5-10% faster from the smaller frames. With
  segments, 8 KB is within ±5% of 16 KB.
* **LTP default scenario.** Pass 1,977, fail 44, broken 23, against the
  earlier run `full-preinline`'s 1,975/44/25. Only the /tmp-dependent acl tests
  differ, and there is no oops or warning.
* **Interrupts** (decision 4). A 200 µs timer sleep, polling excluded,
  17,586 -> 11,911 kernel instructions (native 7,615); its frames 5,085 ->
  1,512. A SCHED_FIFO thread's timer wake-up under load (HVF, 3 boots):
  0.9-1.2 µs on average against native's 0.7-1.2 µs, p99.9 8-22 µs against
  6-33 µs. A pipe round trip is unchanged.
* **A chain past the budget** (ADR 039; `./nemo test stack`, QEMU, HVF).
  Native Linux's 16 KB stack panics at a depth of 200. nemoOS gives a correct
  total at depths 100 to 30,000, and a chain of 4,000,000 ends with status
  137 while the console, process creation and a file-tree walk keep working,
  with no `[NEMO-FATAL]`. A budget summed over several tasks is not handled:
  it retries.

## Consequences

* **Static memory.** The segment pool is 2 MB of the image's `.bss`.
* **The patch goes** when arm64's `THREAD_SHIFT` can be set without a
  source change, or when nemoOS's stacks are arm64's size again.
