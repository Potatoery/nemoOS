# ADR 001: An event-loop kernel

Status: accepted 2026-07-28; decision 5 added 2026-12-04. How a call and a
return use the frame is ADR 015; what stays Linux's is ADR 008.

## Context

* A conventional kernel gives every task its own kernel stack. A task that
  blocks keeps that stack, and the registers saved on it, until it is woken.
* nemoOS wants the state of a task to be a value the kernel owns, so that any
  core can run it and a blocked task holds only what it needs.

## Decision

1. **Each core runs one loop**: take the next piece of work from its queue and
   dispatch it. The loop has no scheduler policy of its own; ADR 013 gives it
   Linux's.
2. **A unit of work is a `TaskFrame`**: a handler and its context (ADR 005).
   A blocked task is a frame waiting for its wake-up, not a thread parked on
   a stack.
3. **Any core may run any frame.** A core with nothing to run takes work from
   another core's queue.
4. **The loop and the drivers are Embedded Swift; boot, the vectors and the
   boundary to Linux are C and assembly** (`src/Application`, `src/Support`).
   The per-core event queue (`EventQueue`) is a `~Copyable` ring
   buffer: its owner enqueues with interrupts masked, and the owner and the
   cores that steal dequeue with a compare-and-swap on the head.
5. **"Stackless" means that a blocked task holds no parked native call
   stack, and nothing more.** Transformed functions pass control by tail
   call, so the machine stack does not grow with a chain, and a wait returns
   to the loop. A task still has stack memory: its frames are pushed on its
   kernel stack (ADR 015), which holds only frames (ADR 025: 8 KB per task
   against arm64's 16 KB, a deeper chain continuing in a segment or on the
   heap). Native code (Linux's assembly) and exceptions use the machine stack
   as before.

## Alternatives

* **A preemptive scheduler with a stack per task.** It keeps a blocked task's
  state in registers and stack memory that only the task can interpret, which
  is what this decision avoids.

## Consequences

* Linux's code has to run as frames. ADR 002 and ADR 003 transform it; ADR 015
  puts a call's frame on the task's own stack.
* Everything the loop does not replace stays Linux's code (ADR 008).
