# ADR 011: Frames are cached per core

Status: accepted 2026-09-25.

## 1. Context

Every call in CPS-transformed Linux allocates a TaskFrame and every return
frees one. Frames came from one global free list per size class, a Treiber
stack whose head every core CASes on every allocation and every free. The
event loop runs a frame on any core (ADR 001); a structure every core
writes on every call cannot scale to that.

## 2. Decision

1. **A frame is allocated from, and freed to, the cache of the core that does
   it.** Each core keeps, per size class, a magazine of free frames that only
   it touches. A full magazine is exchanged for an empty one at a shared
   depot, and an empty one for a full one, so the depot's lock is taken once
   per magazine rather than once per frame. Fresh frames still come from the
   heap in the image (ADR 010). Any core still runs any frame: a frame freed
   on one core is reused on whichever core its magazine reaches, and the
   common path -- a chain allocating and freeing on the core it runs on --
   writes nothing another core reads.
2. **The common push and pop are restartable sequences, not masked
   sections.** Interrupt chains allocate too, so a push or pop must not be
   torn by an interrupt on the same core. Each is a few instructions that
   change nothing visible before a single final store, and nemoOS's
   interrupt entry, finding the interrupted PC inside one before that
   store, resumes it from its start, where it reads the magazine again. The
   chain cannot change core in between, because an interrupt returns to the
   instruction it interrupted on the core it interrupted. Exchanging a
   magazine is rare and stays masked.
3. **Only a frame's header is zeroed.** Its arguments, state and spilled
   values are written before they are read.

## 3. Alternatives

* **One global free list per size class, a Treiber stack with a shared
   head.** Every core CASes that head on every allocation and every free
   (Measured).
* **Masking interrupts around the common push and pop.** A mask-and-restore
   pair on every operation (Measured); and interrupts do land inside these
   sequences, so without the restart a magazine tears anyway.
* **Zeroing the whole frame on allocation.** The rest of the frame is
   written before it is read, so clearing it changed no result (Measured).

## 4. Consequences

* Frames are nemoOS's own memory, cached per core (ADR 001).
* The depot bounds how much free frame memory a core can hold; a core that
  frees far more than it allocates returns magazines there.
* The figures in Measured are the baseline this is judged against, on HVF
  and later on hardware.

## Measured

* Apple M4 under QEMU's HVF (hardware virtualization, 4 vCPUs), against
  Linux built from the same tree and configuration without the pass:
  22 frames per syscall for `dd bs=1` (`read` from `/dev/zero`, `write` to
  `/dev/null`); 1 process, 1M syscalls 0.18 s native and 1.34 s nemoOS, 4
  processes 1M syscalls each 0.20 s and 13.87 s; one process retried the
  head CAS on 3% of allocations, four retried 1.7 times per allocation and
  1.6 times per free -- 75 cross-core cache-line transfers per syscall --
  and throughput fell as cores were added; under TCG the same code scaled,
  because emulation does not price a contended cache line.
* HVF: zeroing the whole frame was 15% of a one-byte syscall and 20% of a
  fork; the syscalls suite gave the same results with the rest of the frame
  poisoned (0xAA) as zeroed.
* 2026-09-26, HVF, timed in the kernel: a mask-and-restore pair is 4.5 ns,
  an allocation and free 9.0 ns with two of them against 4.4 ns without;
  with the fast paths restartable, a one-byte syscall went from 0.81 to
  0.76 s per million and a one-core pipe ping-pong from 233 to 211 ms per
  50,000 round trips; without masking and without the restart, the 4-core
  run corrupted a magazine within seconds.
