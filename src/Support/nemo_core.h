//===----------------------------------------------------------------------===//
//
// This source file is part of the nemoOS open source project
//
// Copyright (c) 2026 Jeongcheol, Kim
// Licensed under the Apache License, Version 2.0
//
// See LICENSE for license information
// SPDX-License-Identifier: Apache-2.0
//
//===----------------------------------------------------------------------===//

#ifndef NEMO_CORE_H
#define NEMO_CORE_H

#include "Support.h"

struct nemo_magazine;
struct nemo_gnode;

// A set of cores, as many bits as Linux's NR_CPUS, a word at a time, laid
// out as Linux's cpumask is. Bits are read and changed one at a time with
// atomics; a reader of several takes each word as it finds it.
#define NEMO_CPUMASK_WORDS ((NEMO_NR_CPUS + 63) / 64)
struct nemo_cpumask { unsigned long bits[NEMO_CPUMASK_WORDS]; };
static inline bool nemo_mask_test(const unsigned long *m, unsigned int c) {
    return (__atomic_load_n(&m[c / 64], __ATOMIC_RELAXED) >> (c % 64)) & 1UL;
}
static inline void nemo_mask_set(unsigned long *m, unsigned int c) {
    __atomic_fetch_or(&m[c / 64], 1UL << (c % 64), __ATOMIC_RELAXED);
}
static inline void nemo_mask_clear(unsigned long *m, unsigned int c) {
    __atomic_fetch_and(&m[c / 64], ~(1UL << (c % 64)), __ATOMIC_RELAXED);
}

// Per-core event counts, one cache line each so counting is not itself
// shared: read with lldb (nemo_core_of(c)->perf) to see where concurrency
// is spent.
struct nemo_perf_core {
    unsigned long tramp, dispatch, slab_hit, slab_miss, depot,
        slab_free, spare0, heap_lock, heap_spin, zero_bytes,
        rq_switch, rq_migrate, rq_wake, rq_retry;
    // Per core like every event-path counter, and summed where reported.
    unsigned long schedule, schedule_yields, wake, park, park_woken,
        wake_before_park, park_withdrawn, irq_chains, irq_completed, wake_kick;
    long park_live;
} __attribute__((aligned(128)));

// A uaccess routine's state while it copies (support.c nemo_uaccess_*).
struct nemo_uaccess_state {
    volatile uint32_t active;
    // An inline access's fault, taken by nemo_uaccess_fault_resolve.
    uint32_t pending;
    uint64_t far, esr, pc;
} __attribute__((aligned(128)));   /* one line per core, written per copy */

// What each core's run queue picked last, for a wake-up's preemption test
// (nemo_wake_preempt): when, the task's key then, its weight, and when its
// slice stops being protected. Written by that core's switch
// (nemo_rq_*_switched), after set_next_task, at every pick -- a preemption at
// the tick picks the same task again, and Linux's set_next_entity sets its
// protection anew then too; read by wakers.
struct nemo_pick {
    uint64_t at, protect_until, vkey, dkey, weight;
    uint64_t vmul;      /* NICE_0_LOAD / weight, times 2^32 (nemo_pick_vns) */
    uint64_t fair;      /* a fair task: one of the run queue's entities */
    uint64_t floor;     /* the run queue's floor, copied for wakers' reads */
    int64_t prio;       /* the curr's priority, NEMO_MAX_PRIO when idle (cpupri) */
    // Picked task, its runtime then; if grouped, keys are its top node's.
    void *task;
    uint64_t exec0, grouped;
    struct nemo_gnode *leaf;
} __attribute__((aligned(128)));

// Stack segments a core keeps for itself (support.c nemo_segment_*). `trap`
// is the top of the segment kept for this core's next trap; 0 when out.
#define NEMO_SEGMENT_CACHE 16
struct nemo_segment_cache {
    uint32_t n;
    uintptr_t trap;
    uint16_t idx[NEMO_SEGMENT_CACHE];
} __attribute__((aligned(64)));

// A core's frame magazines, loaded and previous per size class (support.c
// slab_alloc_frame): 64-byte classes through 8 KiB.
#define NUM_SLAB_BUCKETS 128
struct nemo_frame_cache {
    struct nemo_magazine *loaded[NUM_SLAB_BUCKETS];
    struct nemo_magazine *prev[NUM_SLAB_BUCKETS];
} __attribute__((aligned(128)));

#define NEMO_INBOX_CELLS 8192u
struct nemo_inbox_cell {
    uint64_t seq;          /* stored minus the cell index, so zero is ready */
    void *frame;
};

// `ready` is the task a blocking switch-out handed this core's event loop,
// run before the cells (nemo_inbox_run). Only the owner writes and reads it,
// so it shares the owner's line and the hand-off takes no atomic operation.
struct nemo_inbox {
    uint64_t enq __attribute__((aligned(128)));   /* producers' line */
    uint64_t deq __attribute__((aligned(128)));   /* the owner's */
    struct TaskFrame *ready;
    struct nemo_inbox_cell cell[NEMO_INBOX_CELLS];
};

#define NEMO_RUNQ_CAP 8192u
// dkey is a fair task's virtual deadline on the key's scale (se.deadline
// against se.vruntime), which EEVDF picks by among the eligible.
struct nemo_runq_ent { uint32_t rank, w; uint64_t key, dkey; void *frame; uint64_t since; };
// sum_w and sum_wk are the weights of the queue's fair tasks and their keys
// relative to floor, weighted -- Linux's sum_weight and sum_w_vruntime, for
// the average key an entity's eligibility is judged against (avg_vruntime).
struct nemo_runq {
    volatile uint32_t lock;
    volatile uint32_t n;
    uint64_t floor;
    volatile int64_t sum_wk;
    volatile uint64_t sum_w;
    // Fair server (fair_server_init, 50 ms in 1 s): fair work waiting since; ahead of RT until.
    volatile uint64_t fair_since, fair_until;
    // Real-time tasks queued: while any are, the core is in nemo_rt_overload.
    uint32_t rt_n;
    // FIFO within an RT priority: rt_tail counts up; a preempted task joins at rt_head.
    int64_t rt_tail, rt_head;
    // Busy balancing (nemo_runq_balance), owner-written: next sample, next balance, load.
    uint64_t next_sample, next_balance;
    volatile uint64_t load_avg;
    // Cores that may run the first task, for idle cores to read without following a frame.
    struct nemo_cpumask top_cores;
    struct nemo_runq_ent heap[NEMO_RUNQ_CAP];
} __attribute__((aligned(128)));

#define NEMO_GNODE_HASH 64u
#define NEMO_FAULT_DRAIN_MAX_NEST 4u

// Everything nemoOS keeps for one core. The boot CPU's is static,
// since its event loop runs before Linux has memory or per-CPU areas; every
// other CPU's is its copy of a Linux per-CPU variable, which Linux allocates
// for each possible CPU and nemoOS first touches when that CPU comes up. ctx
// and frames come first, at the offsets boot.S and slab_alloc_frame's
// assembly use (nemo_core_ctx.h).
struct nemo_core {
    struct nemo_core_ctx ctx;
    struct nemo_frame_cache frames;
    // The event loop's ring and its indices (Kernel.swift EventQueue).
    struct nemo_core_queue queue;
    event_t event_pool[EVENT_POOL_SIZE];
    struct nemo_perf_core perf;
    struct nemo_uaccess_state uaccess;
    struct nemo_pick pick;
    struct nemo_segment_cache segments;
    // Kernel page faults drained inline: completion per nesting level, and the level.
    volatile uint32_t fault_completed[NEMO_FAULT_DRAIN_MAX_NEST + 2u];
    unsigned int fault_depth;
    struct nemo_inbox inbox;
    struct nemo_runq runq;
    // Cgroup nodes of this core's run queue (support.c nemo_gnode_*): hash, orphans, last sweep.
    struct nemo_gnode *gnodes[NEMO_GNODE_HASH];
    struct nemo_gnode *gorphans;
    uint64_t gnode_swept;
    // Idle (support.c nemo_cpu_idle): poll window; whether Linux's idle task has started here.
    uint64_t idle_window_ns;
    uint64_t idle_since;        /* counter ticks: entered the idle loop; 0 when not in it */
    uint64_t idle_last_ticks, idle_ended;  /* the last idle period's length, and when it ended */
    volatile uint32_t idle_ready;
    // Bring-up and hotplug: up as a Linux CPU, brought up before, parked, asked up.
    volatile uint32_t up, started, parked, boot_req;
    // The task the core runs as when it runs no task: its idle task.
    void *idle_task;
    // Linux's number for this CPU.
    unsigned int cpu;
    // Calls the idle path makes with interrupts masked push here (nemo_run_as_idle_masked):
    // twice THREAD_SIZE, so a THREAD_SIZE-aligned block lies in it in a per-CPU copy,
    // which Linux aligns only to a page.
    char idle_call_area[2 * NEMO_THREAD_SIZE];
    // The event loop's stack (boot.S), for every core but the boot CPU's.
    char stack[NEMO_CORE_STACK_SIZE] __attribute__((aligned(16)));
};
_Static_assert(__builtin_offsetof(struct nemo_core, ctx) == 0, "ctx first");
_Static_assert(__builtin_offsetof(struct nemo_core, frames) == NEMO_CORE_FRAMES,
               "frames after ctx");

// Every core's state by Linux's CPU number, set as each comes up (boot.S); NULL
// for one never brought up. nemo_core_limit is one past the highest set.
extern struct nemo_core *nemo_cores[NEMO_NR_CPUS];
extern volatile uint32_t nemo_core_limit;

static inline __attribute((always_inline)) struct nemo_core *nemo_core_of(unsigned int cpu) {
    return cpu < NEMO_NR_CPUS ? __atomic_load_n(&nemo_cores[cpu], __ATOMIC_ACQUIRE) : NULL;
}

// A CPU's state, made ready before it starts (support.c); NULL past NR_CPUS.
struct nemo_core *nemo_core_prepare(unsigned int cpu);

// This core's state, through a per-CPU pointer read as Linux reads its own.
extern struct nemo_core *nemo_this_core_ptr;
static inline __attribute((always_inline)) struct nemo_core *nemo_this_core(void) {
    return *(struct nemo_core *volatile *)((uintptr_t)&nemo_this_core_ptr +
                                           nemo_my_cpu_offset());
}

// The state a run queue is part of.
#define nemo_core_from_runq(q) \
    ((struct nemo_core *)((char *)(q) - __builtin_offsetof(struct nemo_core, runq)))

// The task this core runs Linux code for. Linux reads current
// from sp_el0, as its own get_current() does, so the two change together:
// a chain Support starts as the core's current task -- a run-queue
// operation, an interrupt -- sees that task as current, and no other.
static inline void nemo_set_current(unsigned int core, void *task) {
    nemo_core_of(core)->ctx.current = task;
    if (task) __asm__ volatile("msr sp_el0, %0" :: "r"(task) : "memory");
}

// One past the highest core brought up, the bound of every loop over cores.
static inline __attribute((always_inline)) unsigned int nemo_cores_end(void) {
    return __atomic_load_n(&nemo_core_limit, __ATOMIC_ACQUIRE);
}

#endif
