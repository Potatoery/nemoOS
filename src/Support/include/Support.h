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

#pragma once

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "generated/nemo_linux_offsets.h"

// The CPS calling convention. Every transformed Linux function is
// void f(struct TaskFrame *); its arguments start at +48.
struct TaskFrame {
    void (*handler)(void *);
    void *parent_job;
    int32_t state;
    // 1 when on its own task's stack; beside state, so one store writes both.
    int32_t on_stack;
    void *virtual_task_struct;
    // The state to retry a call from if its heap frame cannot be had (nemo_cps_heap_call).
    int32_t retry_state;
    int64_t yield_val;
};

// A tail call from a handler that takes a returning child's result in r0
// to one that takes only its frame: musttail needs one prototype on
// both sides, and the callee ignores x1.
#define NEMO_TAIL_FRAME_ONLY(fn, frame) \
    ((void (*)(struct TaskFrame *, int64_t))(void *)(fn))((frame), 0)

// The runtime every boundary file uses (support.c).
void *slab_alloc_frame(unsigned long size);
void slab_free_frame(void *frame);
// A frame for a call made from `below`, the lowest live frame of its chain,
// for the same task: on the task's stack under it when there is room, else
// on the heap. Freed with slab_free_frame either way.
void *nemo_frame_below(const struct TaskFrame *below, unsigned long size);
// A frame for a call of `handler` returning to `parent` (NULL: the chain's
// first), on the heap or under `below` on its task's stack; a heap frame of a
// transformed function returns through a bridge that frees it (support.c).
struct TaskFrame *nemo_call_frame(const void *handler, unsigned long size,
                                  struct TaskFrame *parent, void *task);
struct TaskFrame *nemo_call_frame_below(const struct TaskFrame *below,
                                        const void *handler, unsigned long size,
                                        struct TaskFrame *parent);
unsigned long nemo_cps_frame_bytes(const void *handler, unsigned long floor);
void nemo_trampoline(struct TaskFrame *frame);
void enqueue_task_global(void *frame);

// Per-core dispatch state, one cache line per core: current is
// the task a core's code runs as, written on every CPS call; installed is
// what sp_el0 holds.
struct nemo_core_ctx {
    void *current;
    void *installed;
    // EL0 boundary (el0.c, boot.S), one line per core: task at EL0, trap's task, its return, loop sp.
    void *el0_task;
    void *el0_sync_task;
    void *el0_sync_ret;
    void *el0_sp;
    // The event loop's stack while it dispatches a frame (boot.S nemo_dispatch_cps_frame).
    void *bridge_sp;
    // Installed user address space, one being switched to, and the TTBR0 (support.c).
    void *user_mm;
    void *mm_switch_pending;
    uint64_t installed_ttbr0;
    // A run-queue operation is running here (support.c nemo_rqop_*).
    volatile uint32_t rqop_busy;
    // This core waits for work (support.c nemo_cpu_idle).
    volatile uint32_t idling;
    // The continuation a blocking switch-out switched this core to (nemo_switch_take_next).
    void *switch_next;
    // The top of the event loop's stack, which a secondary's entry takes (boot.S).
    void *stack_top;
} __attribute__((aligned(128)));
#include "nemo_core_ctx.h"
_Static_assert(sizeof(struct nemo_core_ctx) == 1 << NEMO_CORE_CTX_SHIFT, "core ctx line");
_Static_assert(__builtin_offsetof(struct nemo_core_ctx, el0_task) == NEMO_CORE_CTX_EL0_TASK, "el0_task");
_Static_assert(__builtin_offsetof(struct nemo_core_ctx, el0_sp) == NEMO_CORE_CTX_EL0_SP, "el0_sp");
_Static_assert(__builtin_offsetof(struct nemo_core_ctx, bridge_sp) == NEMO_CORE_CTX_BRIDGE_SP, "bridge_sp");
_Static_assert(__builtin_offsetof(struct nemo_core_ctx, stack_top) == NEMO_CORE_CTX_STACK_TOP, "stack_top");
// Per-core inbox: the owner runs one frame from it; 0 when empty.
int nemo_inbox_run(int core);
void enqueue_task_here(void *frame);
// Whether a core has been brought up as a Linux CPU.
int nemo_core_is_up(int core);
void nemo_core_down_wait(int core);
void nemo_secondary_linux_start(int core);
// The event loop's wait for work, as Linux's idle loop.
void nemo_cpu_idle(int core);
void _printk_sync(const char *fmt, ...);

static inline __attribute((always_inline)) void nop(void) {
    asm volatile("nop");
}

static inline __attribute((always_inline)) uint32_t mmio_read(uintptr_t addr) {
    return *(volatile uint32_t *)addr;
}

static inline __attribute((always_inline)) void mmio_write(uintptr_t addr, uint32_t val) {
    *(volatile uint32_t *)addr = val;
}

uintptr_t nemo_uart_base_address(void);
long nemo_write_user_buffer(const void *user_buffer, unsigned long count);
long nemo_read_user_buffer(void *user_buffer, unsigned long count);
void nemo_dump_user_translation(uintptr_t address);
int nemo_handle_kernel_page_fault(uintptr_t address, uint64_t esr, void *regs);

#define NEMO_STR(x) #x
#define NEMO_XSTR(x) NEMO_STR(x)

// Assembly that loads this CPU's per-CPU offset into reg, from the register
// Linux keeps it in: TPIDR_EL1, or TPIDR_EL2 once a CPU with VHE runs the
// kernel at EL2. The alternative is Linux's (__kern_my_cpu_offset), applied
// by Linux; until then both registers hold the offset (cpu_copy_el2).
#define NEMO_MRS_CPU_OFFSET(reg)                                         \
    "771: mrs " reg ", tpidr_el1\n772:\n"                                \
    ".pushsection .altinstructions, \"a\"\n"                             \
    ".word 771b - ., 773f - .\n"                                         \
    ".hword " NEMO_XSTR(NEMO_ARM64_HAS_VIRT_HOST_EXTN) "\n"               \
    ".byte 772b - 771b, 774f - 773f\n"                                   \
    ".popsection\n.subsection 1\n"                                       \
    "773: mrs " reg ", tpidr_el2\n774:\n.previous\n"

static inline __attribute((always_inline)) uintptr_t nemo_my_cpu_offset(void) {
    uintptr_t offset;
    asm volatile(NEMO_MRS_CPU_OFFSET("%0") : "=r" (offset));
    return offset;
}

// This core's index: the number Linux gave its CPU, below NR_CPUS. MPIDR
// does not give it: DynamIQ cores (Cortex-A55, A76 and later) put the core in
// Aff1 and leave Aff0 0. Each core's entry (boot.S) stores the number in its
// copy of a per-CPU variable, read as Linux reads its own.
extern uint32_t nemo_core_index;
static inline __attribute((always_inline)) uint32_t get_core_id(void) {
    return *(volatile uint32_t *)((uintptr_t)&nemo_core_index +
                                  nemo_my_cpu_offset());
}

// Triggers a hardware SEV (Send Event) instruction for multicore bootstrap synchronization
static inline __attribute((always_inline)) void send_event_multicore(void) {
    asm volatile("sev");
}

// LLVM atomic built-in bindings for lock-free ITC (Acquire/Release semantics)
static inline __attribute((always_inline)) uint32_t atomic_load_32(volatile uint32_t *addr) {
    return __atomic_load_n(addr, __ATOMIC_ACQUIRE);
}

static inline __attribute((always_inline)) void atomic_store_32(volatile uint32_t *addr, uint32_t val) {
    __atomic_store_n(addr, val, __ATOMIC_RELEASE);
}

static inline __attribute((always_inline)) int32_t atomic_load_int32(volatile int32_t *addr) {
    return __atomic_load_n(addr, __ATOMIC_ACQUIRE);
}

static inline __attribute((always_inline)) void atomic_store_int32(volatile int32_t *addr, int32_t val) {
    __atomic_store_n(addr, val, __ATOMIC_RELEASE);
}

static inline __attribute((always_inline)) bool atomic_compare_and_swap_int32(volatile int32_t *addr, int32_t *expected, int32_t desired) {
    return __atomic_compare_exchange_n(addr, expected, desired, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}

typedef void (*event_handler_t)(void *context);

typedef struct {
    event_handler_t handler;
    void *context;
    uint8_t priority;
} event_t;

// The rings carry generic callbacks, and only the boot event that starts
// Linux (Kernel.swift) is one: tasks and chains go through the inboxes and
// run queues. 65,536 slots a core were 6 MB of the image's .bss.
#define EVENT_POOL_SIZE 64

// A core's event ring and its indices (the event loop's queue), one 128-byte
// line per core: cores that enqueue to one another's rings share nothing with
// a third.
struct nemo_core_queue { int32_t head, tail; } __attribute__((aligned(128)));

// A core's ring as the event loop takes it: its slots and the two indices.
// `pool` is NULL for a CPU never brought up. One call gives all three, since
// the loop looks at every core's ring when it has nothing to run.
struct nemo_ring { event_t *pool; int32_t *head; int32_t *tail; };
struct nemo_ring get_core_ring(int core);

static inline int get_core_event_pool_size(void) {
    return EVENT_POOL_SIZE;
}

// Mask IRQ and FIQ, returning the previous DAIF. The per-core event ring is a
// single-producer design, but dispatch_gic_irq runs on the same core as the
// event loop and its chain enqueues too: an interrupt between a producer's
// load and store of tail leaves both writing one slot. Serialising the
// producer against its own interrupts restores the premise without a lock;
// the consumer is already a compare-exchange.
static inline __attribute((always_inline)) uint64_t nemo_irq_save(void) {
    uint64_t flags;
    __asm__ volatile("mrs %0, daif\n\tmsr daifset, #3"
                     : "=r"(flags) :: "memory");
    return flags;
}

// The restore writes nothing when DAIF is as it was saved, and the immediate
// form when only IRQ and FIQ differ: under HVF `msr daif, xN` costs 5-9 ns,
// `msr daifclr` or `daifset` 1-3 ns, and a pipe round trip made 17 of the
// first.
#define NEMO_DAIF_DA 0x300UL
#define NEMO_DAIF_IF 0xc0UL
static inline __attribute((always_inline)) void nemo_irq_restore(uint64_t flags) {
    uint64_t now;
    __asm__ volatile("mrs %0, daif" : "=r"(now));
    uint64_t diff = now ^ flags;
    if (!(diff & (NEMO_DAIF_DA | NEMO_DAIF_IF)))
        return;
    if (!(diff & NEMO_DAIF_DA) && !(flags & NEMO_DAIF_IF))
        __asm__ volatile("msr daifclr, #3" ::: "memory");
    else if (!(diff & NEMO_DAIF_DA) && (flags & NEMO_DAIF_IF) == NEMO_DAIF_IF)
        __asm__ volatile("msr daifset, #3" ::: "memory");
    else
        __asm__ volatile("msr daif, %0" :: "r"(flags) : "memory");
}


// One past the highest CPU Linux has brought up.
int get_max_cores(void);

// Dynamic Physical Memory Bounds Resolution prototypes
uint8_t* get_free_ram_start(void);
int posix_memalign(void **result, size_t alignment, size_t size);

// Advanced Linux Semantic Translation Support
void* nemo_get_current_ctx(void);
void set_core_current_ctx(uint32_t core_id, void* ctx);

typedef struct {
    volatile uint32_t lock;
} spinlock_t;

void enqueue_event_bridge(event_handler_t handler, void *context);
int nemo_runq_run(int core);
int nemo_runq_steal(int core);
